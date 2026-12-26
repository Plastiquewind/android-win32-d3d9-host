/* Guest threads of the 64-bit host.
 *
 * Every guest thread is a host thread, and they all run lifted code at the same time, as on Windows. Lifted code
 * touches only guest memory and its own registers; its LOCK-prefixed instructions and XCHG are real atomics
 * (cpu64.h). What the host keeps for the guest (the heap, the handle table, kernel objects, windows, COM wrappers,
 * Direct3D) is guarded by one recursive **host lock**: dispatch() takes it around every shim, and the host drops it
 * whenever it calls guest code back (void_call_guest64), so lifted code never runs holding it.
 *
 * Blocking is "wait until a predicate holds": the waiter, which holds the host lock (it is inside a shim), drops it,
 * sleeps on a condition variable and takes the lock back to test the predicate. Whatever changes guest-visible
 * synchronisation state calls void_sched64_notify(), which counts a generation and wakes the waiters; a waiter goes
 * back for the host lock only when the generation moved or its timeout ran out. The waiter reads the generation while
 * it still holds the host lock and a notifier changes state under it, so no wake-up is lost in between.
 * All guest threads blocked with no timeout in sight is reported as a deadlock.
 *
 * Host primitives: Windows (the desktop harness, which includes <windows.h> first) or POSIX threads. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
typedef CRITICAL_SECTION hmutex;
typedef CONDITION_VARIABLE hcond;
static void hm_init(hmutex *m) { InitializeCriticalSection(m); }
static void hm_lock(hmutex *m) { EnterCriticalSection(m); }
static void hm_unlock(hmutex *m) { LeaveCriticalSection(m); }
static void hc_wait(hcond *c, hmutex *m, uint64_t ms) { SleepConditionVariableCS(c, m, ms > 0xFFFFFFF0ull ? 0xFFFFFFF0u : (DWORD)ms); }
static void hc_signal(hcond *c) { WakeConditionVariable(c); }
static void hc_init(hcond *c) { InitializeConditionVariable(c); }
static uint64_t now_ms(void) { return GetTickCount64(); }
static void h_yield(void) { SwitchToThread(); }
static void h_sleep_us(uint32_t us) { Sleep((us + 999) / 1000); }
typedef struct { void (*fn)(void *); void *arg; } hstart;
static DWORD WINAPI host_main(LPVOID p) { hstart s = *(hstart *)p; free(p); s.fn(s.arg); return 0; }
static int h_spawn(void (*fn)(void *), void *arg, uint64_t stack) {
    hstart *s = (hstart *)malloc(sizeof *s);
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    HANDLE h = CreateThread(NULL, (SIZE_T)stack, host_main, s, 0x00010000 /* STACK_SIZE_PARAM_IS_A_RESERVATION */, NULL);
    if (!h) { free(s); return -1; }
    CloseHandle(h);
    return 0;
}
static void h_exit_thread(void) { ExitThread(0); }

/* The host lock itself: a slim reader/writer lock taken exclusively. */
static SRWLOCK g_hl = SRWLOCK_INIT;
static void hl_acquire(void) { AcquireSRWLockExclusive(&g_hl); }
static int hl_try(void) { return TryAcquireSRWLockExclusive(&g_hl) != 0; }
static void hl_release(void) { ReleaseSRWLockExclusive(&g_hl); }
static uintptr_t hl_self(void) { return (uintptr_t)GetCurrentThreadId() + 1; }
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
typedef pthread_mutex_t hmutex;
typedef pthread_cond_t hcond;
static void hm_init(hmutex *m) { pthread_mutex_init(m, NULL); }
static void hm_lock(hmutex *m) { pthread_mutex_lock(m); }
static void hm_unlock(hmutex *m) { pthread_mutex_unlock(m); }
static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void hc_wait(hcond *c, hmutex *m, uint64_t ms) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += (time_t)(ms / 1000); t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(c, m, &t);
}
static void hc_signal(hcond *c) { pthread_cond_signal(c); }
static void hc_init(hcond *c) {
    pthread_condattr_t a; pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
}
static void h_yield(void) { sched_yield(); }
static void h_sleep_us(uint32_t us) { struct timespec t = { us / 1000000, (long)(us % 1000000) * 1000 }; nanosleep(&t, NULL); }
typedef struct { void (*fn)(void *); void *arg; } hstart;
static void *host_main(void *p) { hstart s = *(hstart *)p; free(p); s.fn(s.arg); return NULL; }
static int h_spawn(void (*fn)(void *), void *arg, uint64_t stack) {
    hstart *s = (hstart *)malloc(sizeof *s);
    pthread_attr_t a; pthread_t t;
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    pthread_attr_init(&a); pthread_attr_setstacksize(&a, (size_t)stack); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, host_main, s)) { free(s); return -1; }
    return 0;
}
static void h_exit_thread(void) { pthread_exit(NULL); }

/* The host lock itself: a futex word, 0 free, 1 held, 2 held with sleepers. Shims are short, so a waiter spins a
 * little before it sleeps; a shim that blocks drops the lock first (void_sched64_wait_keys). How long it spins: a port
 * whose threads hand the lock back and forth often can raise it in port_game.h (PORT_HOST64_LOCK_SPIN, yields; a
 * futex sleep and wake costs far more than a short shim holds the lock, but spinning burns the core meanwhile), and
 * HOST64_LOCK_SPIN in userdata/env.txt overrides it for a test. */
#ifndef PORT_HOST64_LOCK_SPIN
#define PORT_HOST64_LOCK_SPIN 200
#endif
static uint32_t g_hl;
static int hl_try(void) {
    uint32_t v = 0;
    return __atomic_compare_exchange_n(&g_hl, &v, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void hl_acquire(void) {
    if (hl_try()) return;
    static int spin = -1;                                    /* the first contended acquire reads it; a race reads it twice */
    if (spin < 0) { const char *v = getenv("HOST64_LOCK_SPIN"); spin = v && *v ? atoi(v) : PORT_HOST64_LOCK_SPIN; }
    for (int i = 0; i < spin; i++) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause");
#endif
        if (__atomic_load_n(&g_hl, __ATOMIC_RELAXED) == 0 && hl_try()) return;
    }
    while (__atomic_exchange_n(&g_hl, 2, __ATOMIC_ACQUIRE) != 0)
        syscall(SYS_futex, &g_hl, FUTEX_WAIT_PRIVATE, 2, NULL, NULL, 0);
}
static void hl_release(void) {
    if (__atomic_exchange_n(&g_hl, 0, __ATOMIC_RELEASE) == 2) syscall(SYS_futex, &g_hl, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}
static uintptr_t hl_self(void) { return (uintptr_t)__builtin_thread_pointer(); }
#endif

/* ---- the host lock: recursive per thread ----
 * The owner is known by its thread pointer and the depth kept beside it, not in TLS: a TLS read in a dlopened library
 * goes through a resolver call, and every shim takes the lock. Only the owner writes either field; another thread
 * reads the owner and never finds its own pointer there. */
static uintptr_t g_hl_owner;
static int g_hl_depth;
static uint64_t g_hl_wait_ns;                  /* time spent waiting for the host lock, all threads (gates report) */
int void_host64_gates;                         /* HOST64_GATES: count shim calls and time the host lock */

uint64_t void_host64_now_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}
/* Returns the nanoseconds spent waiting when HOST64_GATES is on, else 0. */
static inline int hl_mine(uintptr_t self) { return __atomic_load_n(&g_hl_owner, __ATOMIC_RELAXED) == self; }
static inline void hl_own(uintptr_t self) { __atomic_store_n(&g_hl_owner, self, __ATOMIC_RELAXED); g_hl_depth = 1; }
static inline void hl_disown(void) { g_hl_depth = 0; __atomic_store_n(&g_hl_owner, 0, __ATOMIC_RELAXED); hl_release(); }
uint64_t void_host64_lock(void) {
    uintptr_t self = hl_self();
    if (hl_mine(self)) { g_hl_depth++; return 0; }
    if (!void_host64_gates) { hl_acquire(); hl_own(self); return 0; }
    if (hl_try()) { hl_own(self); return 0; }
    uint64_t t0 = void_host64_now_ns();
    hl_acquire();
    hl_own(self);
    uint64_t w = void_host64_now_ns() - t0;
    __atomic_fetch_add(&g_hl_wait_ns, w, __ATOMIC_RELAXED);
    return w;
}
void void_host64_unlock(void) {
    if (!hl_mine(hl_self()) || g_hl_depth <= 0) void_host64_fatal("host lock released by a thread that does not hold it");
    if (!--g_hl_depth) hl_disown();
}
int void_host64_unlock_all(void) {
    if (!hl_mine(hl_self())) return 0;
    int depth = g_hl_depth;
    hl_disown();
    return depth;
}
void void_host64_relock(int depth) {
    if (!depth) return;
    void_host64_lock();
    g_hl_depth = depth;
}
int void_host64_locked(void) { return hl_mine(hl_self()) ? g_hl_depth : 0; }
uint64_t void_host64_lock_wait_ns(void) { return __atomic_exchange_n(&g_hl_wait_ns, 0, __ATOMIC_RELAXED); }

/* ---- blocking ---- */
static hmutex g_m;                             /* guards the waiter list below; taken after the host lock */
static int g_init;
static int g_nthreads = 1;                     /* live guest threads, the main one included */
static int g_nblocked, g_ntimed;               /* threads asleep in a wait, and how many of those have a timeout */
static uint64_t g_activity;
/* Every blocked thread has a record with a condition variable of its own and the keys it waits on (the address of a
 * lock, an event's object; none: any change). A change of one key wakes only the threads waiting on it: with one
 * shared condition variable, every critical section released woke every idle worker, which tested its predicate and
 * slept again, and the main thread spent half its time in the kernel. */
typedef struct waiter {
    struct waiter *next, *prev;
    hcond cv;
    const uint64_t *keys;
    int nkeys, woken;
} waiter_t;
static waiter_t *g_waiters;                    /* under g_m */
static RECOMP_TLS waiter_t *g_my_waiter;       /* one per thread, made on its first wait */
/* How many blocked threads wait on each key bucket: a change nobody waits for skips g_m entirely. Changed and read
 * only under the host lock. */
#define WATCH_BUCKETS 256
static uint32_t g_watch[WATCH_BUCKETS], g_watch_all;
static unsigned watch_bucket(uint64_t key) { return (unsigned)((key >> 3) ^ (key >> 11) ^ (key >> 19)) & (WATCH_BUCKETS - 1); }
static void watch(const uint64_t *keys, int n, int d) {
    if (!n) { g_watch_all += (uint32_t)d; return; }
    for (int i = 0; i < n; i++) g_watch[watch_bucket(keys[i])] += (uint32_t)d;
}
int void_sched64_multi;

void void_sched64_init(void) {
    if (g_init) return;
    g_init = 1;
    hm_init(&g_m);
    void_host64_lock();                        /* the caller (the main thread) is in host code until it enters the guest */
}

/* Wakes the waiters on `key`, and those waiting on any change; every waiter when all is set. g_m held. */
static void wake(int all, uint64_t key) {
    g_activity++;
    for (waiter_t *w = g_waiters; w; w = w->next) {
        if (w->woken) continue;
        int hit = all || !w->nkeys;
        for (int i = 0; !hit && i < w->nkeys; i++) hit = w->keys[i] == key;
        if (hit) { w->woken = 1; hc_signal(&w->cv); }
    }
}
static void state_changed(void) { wake(1, 0); }   /* g_m held */
void void_sched64_notify(void) {
    if (!__atomic_load_n(&g_nblocked, __ATOMIC_RELAXED)) return;
    hm_lock(&g_m);
    wake(1, 0);
    hm_unlock(&g_m);
}

/* Let other threads run: the host lock is dropped across the yield, since the thread waited for may need it. */
void void_sched64_yield(void) {
    int depth = void_host64_unlock_all();
    h_yield();
    void_host64_relock(depth);
}
/* A short sleep without the host lock, for a thread that polls. */
void void_sched64_pause_us(uint32_t us) {
    int depth = void_host64_unlock_all();
    h_sleep_us(us);
    void_host64_relock(depth);
}
/* From a host thread that never holds the host lock (an audio callback): the waiters' keys cannot be read safely
 * there, so it always wakes them all. The caller has already published its change. */
void void_sched64_notify_async(void) {
    if (!g_init) return;
    hm_lock(&g_m);
    wake(1, 0);
    hm_unlock(&g_m);
}
void void_sched64_notify_key(uint64_t key) {
    if (!g_watch_all && !g_watch[watch_bucket(key)]) return;
    hm_lock(&g_m);
    wake(0, key);
    hm_unlock(&g_m);
}

int void_sched64_wait(int (*ready)(void *), void *arg, uint64_t timeout_ms) {
    return void_sched64_wait_keys(ready, arg, timeout_ms, NULL, 0);
}
int void_sched64_wait_keys(int (*ready)(void *), void *arg, uint64_t timeout_ms, const uint64_t *keys, int nkeys) {
    if (ready(arg)) return 1;
    if (!g_init) { if (timeout_ms) void_host64_fatal("a wait would block forever (the scheduler is not initialised)"); return 0; }
    waiter_t *w = g_my_waiter;
    if (!w) {
        w = (waiter_t *)calloc(1, sizeof *w);
        if (!w) { void_host64_fatal("out of memory for a wait"); return 0; }
        hc_init(&w->cv);
        g_my_waiter = w;
    }
    int timed = timeout_ms != UINT64_MAX;
    uint64_t deadline = timed ? now_ms() + timeout_ms : 0, idle_since = 0, seen = 0;
    watch(keys, nkeys, 1);
    for (;;) {
        if (ready(arg)) { watch(keys, nkeys, -1); return 1; }
        if (timed && now_ms() >= deadline) { watch(keys, nkeys, -1); return 0; }
        hm_lock(&g_m);                                              /* registered with the host lock still held */
        w->keys = keys; w->nkeys = nkeys; w->woken = 0;
        w->prev = NULL; w->next = g_waiters;
        if (g_waiters) g_waiters->prev = w;
        g_waiters = w;
        g_nblocked++; if (timed) g_ntimed++;
        int depth = void_host64_unlock_all();
        while (!w->woken) {                                         /* asleep until woken or time is up */
            uint64_t chunk = 5000;
            if (timed) {
                uint64_t n = now_ms();
                if (n >= deadline) break;
                if (deadline - n < chunk) chunk = deadline - n;
            }
            hc_wait(&w->cv, &g_m, chunk);
            if (!timed && !w->woken && g_nblocked == g_nthreads && !g_ntimed) {   /* every thread asleep, none timed */
                if (seen == g_activity) { if (!idle_since) idle_since = now_ms(); }
                else { seen = g_activity; idle_since = 0; }
                if (idle_since && now_ms() - idle_since >= 4000) {
                    hm_unlock(&g_m); void_host64_relock(depth);
                    void_host64_fatal("deadlock: every guest thread is waiting"); return 0;
                }
            }
        }
        if (w->prev) w->prev->next = w->next; else g_waiters = w->next;
        if (w->next) w->next->prev = w->prev;
        g_nblocked--; if (timed) g_ntimed--;
        hm_unlock(&g_m);
        void_host64_relock(depth);
    }
}

static int never(void *a) { (void)a; return 0; }
/* Sleep waits on a key nobody notifies. With no keys it would wait on any change: while one thread polled with
 * Sleep(n), every critical section the loading thread released took g_m and woke the sleeper, which slept again, and
 * the loading thread spent 40% of its time in futex calls. */
static uint64_t g_sleep_key;
void void_sched64_sleep(uint32_t ms) {
    if (!ms) { void_sched64_yield(); return; }
    const uint64_t key = (uint64_t)(uintptr_t)&g_sleep_key;
    void_sched64_wait_keys(never, NULL, ms, &key, 1);
}

/* ---- threads ---- */
struct void_hthread {
    void_thread64_t *t;
    uint64_t start, param;
    volatile int exited, suspended;
    uint32_t exit_code, tid;
    uint64_t handle;
};
static RECOMP_TLS struct void_hthread *g_self;
static uint32_t g_next_tid = 0x1100;
void (*void_sched64_thread_hook)(void_thread64_t *t, int attach);

int void_hthread_exited(const struct void_hthread *h) { return h->exited; }
uint32_t void_hthread_exit_code(const struct void_hthread *h) { return h->exit_code; }

static void thread_finish(struct void_hthread *h, uint32_t code) {   /* the host lock is held; released on return */
    if (void_sched64_thread_hook) void_sched64_thread_hook(h->t, 0);
    void_tls64_callbacks(h->t, 3);
    h->exit_code = code;
    h->exited = 1;
    void_thread64_destroy(h->t);
    h->t = NULL;
    hm_lock(&g_m);
    g_nthreads--;
    if (g_nthreads <= 1) void_sched64_multi = 0;
    state_changed();                           /* wakes the waiters, which test their predicates */
    hm_unlock(&g_m);
    void_host64_unlock_all();
}
static int is_resumed(void *a) { return !((struct void_hthread *)a)->suspended; }

static void thread_main(void *arg) {
    struct void_hthread *h = (struct void_hthread *)arg;
    void_host64_lock();                        /* host code until the entry point; void_call_guest64 drops it */
    g_self = h;
    void_thread64_enter(h->t);
    void_sched64_wait(is_resumed, h, UINT64_MAX);
    if (void_sched64_thread_hook) void_sched64_thread_hook(h->t, 1);
    void_tls64_callbacks(h->t, 2);
    uint64_t args[1] = { h->param };
    uint64_t r = void_call_guest64(h->t->cpu, h->start, args, 1, 0);
    thread_finish(h, (uint32_t)r);
}

#undef A0
#undef A1
#undef A2
#undef A3
#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)
static uint64_t s_stack(CPU *c, int i) { const uint64_t *w = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8ull * (uint64_t)i, 8); return w ? *w : 0; }
static void s_error(uint32_t e) { void_thread64_t *t = void_thread64_current(); if (t) { uint32_t v = e; memcpy(recomp_guest_base + t->teb + TEB64_LAST_ERROR, &v, 4); } }

static void s_CreateThread(CPU *c) {           /* attributes, stack size, start, parameter, flags(4), thread id out(5) */
    uint64_t stack = A1(c) ? A1(c) : (1ull << 20), start = A2(c);
    uint32_t flags = (uint32_t)s_stack(c, 4);
    if (stack < 0x10000) stack = 0x10000;
    struct void_hthread *h = (struct void_hthread *)calloc(1, sizeof *h);
    if (!h || !start) { free(h); s_error(87); c->rax = 0; return; }
    h->tid = g_next_tid; g_next_tid += 4;
    h->t = void_thread64_create(stack, h->tid);
    h->start = start; h->param = A3(c);
    h->suspended = (flags & 4) != 0;           /* CREATE_SUSPENDED */
    if (!h->t) { free(h); s_error(8); c->rax = 0; return; }
    h->handle = void_handle64_new_thread(h);
    if (!h->handle) { void_thread64_destroy(h->t); free(h); c->rax = 0; return; }
    uint32_t *tid = (uint32_t *)void_guest64_mapped(s_stack(c, 5), 4);
    if (tid) *tid = h->tid;
    hm_lock(&g_m); g_nthreads++; void_sched64_multi = 1; hm_unlock(&g_m);
    uint64_t host_stack = stack * 8 > (64ull << 20) ? stack * 8 : (64ull << 20);
    if (h_spawn(thread_main, h, host_stack)) {
        hm_lock(&g_m); g_nthreads--; if (g_nthreads <= 1) void_sched64_multi = 0; hm_unlock(&g_m);
        s_error(8); c->rax = 0; return;
    }
    c->rax = h->handle;
}
static void s_ExitThread(CPU *c) {
    if (!g_self) void_host64_fatal("ExitThread on the main thread");
    thread_finish(g_self, (uint32_t)A0(c));
    h_exit_thread();
}
static void s_ResumeThread(CPU *c) {
    struct void_hthread *h = void_handle64_thread(A0(c));
    if (!h) { s_error(6); c->rax = 0xFFFFFFFFu; return; }
    c->rax = h->suspended ? 1 : 0;
    h->suspended = 0;
    void_sched64_notify();
}
static void s_SuspendThread(CPU *c) {
    struct void_hthread *h = void_handle64_thread(A0(c));
    if (!h) { s_error(6); c->rax = 0xFFFFFFFFu; return; }
    c->rax = 0;                                /* only a thread not yet started can be held, which is all that is asked */
}
static void s_GetExitCodeThread(CPU *c) {
    struct void_hthread *h = void_handle64_thread(A0(c));
    uint32_t *p = (uint32_t *)void_guest64_mapped(A1(c), 4);
    if (!h || !p) { s_error(h ? 87 : 6); c->rax = 0; return; }
    *p = h->exited ? h->exit_code : 259;       /* STILL_ACTIVE */
    c->rax = 1;
}
static void s_GetThreadId(CPU *c) {
    struct void_hthread *h = void_handle64_thread(A0(c));
    c->rax = h ? h->tid : (A0(c) == (uint64_t)-2 && void_thread64_current() ? void_thread64_current()->tid : 0);
}
static void s_Sleep(CPU *c) { void_sched64_sleep((uint32_t)A0(c)); }
static void s_SleepEx(CPU *c) { void_sched64_sleep((uint32_t)A0(c)); c->rax = 0; }
static void s_SwitchToThread(CPU *c) { c->rax = 1; void_sched64_yield(); }
static void s_One(CPU *c) { c->rax = 1; }
static void s_Zero(CPU *c) { c->rax = 0; }

void void_sched64_register(void) {
    static const struct { const char *name; void_shim64_fn fn; } t[] = {
        {"CreateThread", s_CreateThread}, {"ExitThread", s_ExitThread}, {"ResumeThread", s_ResumeThread},
        {"SuspendThread", s_SuspendThread}, {"GetExitCodeThread", s_GetExitCodeThread}, {"GetThreadId", s_GetThreadId},
        {"Sleep", s_Sleep}, {"SleepEx", s_SleepEx}, {"SwitchToThread", s_SwitchToThread},
        {"SetThreadPriority", s_One}, {"SetThreadAffinityMask", s_One}, {"GetThreadPriority", s_Zero},
        {"SetThreadPriorityBoost", s_One}, {"SetThreadDescription", s_Zero}, {"SetThreadIdealProcessor", s_Zero},
    };
    void_sched64_init();
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register("kernel32.dll", t[i].name, t[i].fn);
}
