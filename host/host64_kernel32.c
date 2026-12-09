/* First batch of kernel32 for the 64-bit host: last error, TLS, heap, process and thread identity, CRT start-up
 * queries. Shims follow the Win64 convention: arguments in rcx, rdx, r8, r9 then the stack from rsp+0x28 (the return
 * address is still at rsp when a shim runs), result in rax. Windows is the specification: a failing call sets the
 * last error Windows sets. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)

#undef ERROR_INVALID_PARAMETER
#define ERROR_INVALID_PARAMETER 87
#undef ERROR_NOT_ENOUGH_MEMORY
#define ERROR_NOT_ENOUGH_MEMORY 8
#undef TLS_OUT_OF_INDEXES
#define TLS_OUT_OF_INDEXES 0xFFFFFFFFu
#undef HEAP_ZERO_MEMORY
#define HEAP_ZERO_MEMORY 8
#define PROCESS_HEAP_HANDLE 0x7FFF0001ull

static void *gp(uint64_t va, uint64_t len) { return void_guest64_mapped(va, len); }
static void set_last_error(uint32_t e) { wr_gs32(TEB64_LAST_ERROR, e); }

/* ---- last error, identity ---- */
static void k_GetLastError(CPU *c) { c->rax = rd_gs32(TEB64_LAST_ERROR); }
static void k_SetLastError(CPU *c) { wr_gs32(TEB64_LAST_ERROR, (uint32_t)A0(c)); }
static void k_GetCurrentThreadId(CPU *c) { c->rax = rd_gs32(TEB64_TID); }
static void k_GetCurrentProcessId(CPU *c) { c->rax = rd_gs32(TEB64_PID); }
static void k_GetCurrentProcess(CPU *c) { c->rax = (uint64_t)-1; }
static void k_GetCurrentThread(CPU *c) { c->rax = (uint64_t)-2; }
static void k_IsDebuggerPresent(CPU *c) { c->rax = 0; }
static void k_HeapSetInformation(CPU *c) { c->rax = 1; }  /* low-fragmentation and termination flags are accepted */
static void k_SetUnhandledExceptionFilter(CPU *c) { c->rax = 0; }
static void k_Identity(CPU *c) { c->rax = A0(c); }                 /* EncodePointer, DecodePointer */

/* ---- TLS: the 64 slots in the TEB, a process-wide allocation bitmap ---- */
static uint64_t g_tls_used;
static void k_TlsAlloc(CPU *c) {
    for (unsigned i = 0; i < 64; i++)
        if (!(g_tls_used & (1ull << i))) { g_tls_used |= 1ull << i; c->rax = i; set_last_error(0); return; }
    set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    c->rax = TLS_OUT_OF_INDEXES;
}
static void k_TlsFree(CPU *c) {
    uint32_t i = (uint32_t)A0(c);
    if (i >= 64 || !(g_tls_used & (1ull << i))) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    g_tls_used &= ~(1ull << i);
    /* Windows clears the slot in every thread; this host knows only the calling thread's TEB so far. */
    wr_gs64(TEB64_TLS_SLOTS + 8 * i, 0);
    set_last_error(0);
    c->rax = 1;
}
static void k_TlsGetValue(CPU *c) {
    uint32_t i = (uint32_t)A0(c);
    if (i >= 64) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    c->rax = rd_gs64(TEB64_TLS_SLOTS + 8 * i);
    set_last_error(0);                                              /* success even when the value is 0 */
}
static void k_TlsSetValue(CPU *c) {
    uint32_t i = (uint32_t)A0(c);
    if (i >= 64) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    wr_gs64(TEB64_TLS_SLOTS + 8 * i, A1(c));
    c->rax = 1;
}

/* ---- heap: one process heap, other heaps are views of it ---- */
static void k_GetProcessHeap(CPU *c) { c->rax = PROCESS_HEAP_HANDLE; }
static void k_HeapCreate(CPU *c) { c->rax = PROCESS_HEAP_HANDLE; }
static void k_HeapDestroy(CPU *c) { c->rax = 1; }
static void k_HeapAlloc(CPU *c) {
    uint64_t p = void_heap64_alloc(A2(c), (A1(c) & HEAP_ZERO_MEMORY) != 0);
    if (!p) set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    c->rax = p;
}
static void k_HeapFree(CPU *c) {
    if (!A2(c)) { c->rax = 1; return; }
    if (void_heap64_free(A2(c))) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    c->rax = 1;
}
static void k_HeapSize(CPU *c) {
    uint64_t n = void_heap64_size(A2(c));
    if (!n) set_last_error(ERROR_INVALID_PARAMETER);
    c->rax = n ? n : (uint64_t)-1;
}
static void k_HeapReAlloc(CPU *c) {
    uint64_t p = void_heap64_realloc(A2(c), A3(c), (A1(c) & HEAP_ZERO_MEMORY) != 0);
    if (!p) set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    c->rax = p;
}

/* ---- critical sections and fibre-local storage ----
 * CRITICAL_SECTION (40 bytes): LockCount +8 (-1 free), RecursionCount +12, OwningThread +16, changed only by these
 * shims under the host lock. Enter on a section another thread owns spins briefly, then waits on the section. */
static void k_InitializeCriticalSection(CPU *c) {
    uint8_t *p = (uint8_t *)gp(A0(c), 40);
    if (!p) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    memset(p, 0, 40);
    int32_t m1 = -1;
    memcpy(p + 8, &m1, 4);
    c->rax = 1;
}
typedef struct { uint8_t *p; uint64_t me; } cs_wait;
static int cs_free_for(void *a) {                               /* nobody holds it, or the waiter already does */
    cs_wait *w = (cs_wait *)a;
    int32_t rec; uint64_t owner;
    memcpy(&rec, w->p + 12, 4); memcpy(&owner, w->p + 16, 8);
    return rec <= 0 || owner == w->me;
}
static void cs_take(uint8_t *p, uint64_t me) {
    int32_t lock, rec; uint64_t owner = me;
    memcpy(&lock, p + 8, 4); memcpy(&rec, p + 12, 4);
    lock++; rec++;
    memcpy(p + 8, &lock, 4); memcpy(p + 12, &rec, 4); memcpy(p + 16, &owner, 8);
}
/* A section held by another thread is usually released within microseconds, so the waiter first spins with the host
 * lock dropped (as Windows spins before it sleeps), watching the owner word, and only then sleeps. */
static void cs_enter(uint8_t *p) {
    cs_wait w = { p, rd_gs32(TEB64_TID) };
    uint64_t key = (uint64_t)(uintptr_t)p;
    if (!cs_free_for(&w)) {
        int depth = void_host64_unlock_all();
        for (int i = 0; i < 4000 && __atomic_load_n((uint64_t *)(p + 16), __ATOMIC_RELAXED); i++) {
#if defined(__aarch64__)
            __asm__ __volatile__("yield");
#elif defined(__x86_64__)
            __asm__ __volatile__("pause");
#endif
        }
        void_host64_relock(depth);
        if (!cs_free_for(&w)) void_sched64_wait_keys(cs_free_for, &w, UINT64_MAX, &key, 1);
    }
    cs_take(p, w.me);
}
static int cs_leave(uint8_t *p) {                               /* returns 1 when the section became free */
    int32_t lock, rec; uint64_t owner = 0;
    memcpy(&lock, p + 8, 4); memcpy(&rec, p + 12, 4);
    if (rec <= 0) return 0;
    lock--; rec--;
    memcpy(p + 8, &lock, 4); memcpy(p + 12, &rec, 4);
    if (!rec) { memcpy(p + 16, &owner, 8); return 1; }
    return 0;
}
static void k_EnterCriticalSection(CPU *c) { uint8_t *p = (uint8_t *)gp(A0(c), 40); if (p) cs_enter(p); }
static void k_LeaveCriticalSection(CPU *c) { uint8_t *p = (uint8_t *)gp(A0(c), 40); if (p && cs_leave(p)) void_sched64_notify_key((uint64_t)(uintptr_t)p); }
static void k_TryEnterCriticalSection(CPU *c) {
    uint8_t *p = (uint8_t *)gp(A0(c), 40);
    cs_wait w = { p, rd_gs32(TEB64_TID) };
    if (!p || !cs_free_for(&w)) { c->rax = 0; return; }
    cs_take(p, w.me);
    c->rax = 1;
}
static void k_DeleteCriticalSection(CPU *c) { uint8_t *p = (uint8_t *)gp(A0(c), 40); if (p) memset(p, 0, 40); }

#define FLS_SLOTS 128
#define TEB64_FLS_DATA 0x17C8
static uint64_t g_fls_used[2];
static uint64_t g_fls_callback[FLS_SLOTS];
static uint64_t fls_block(void) {                /* this thread's 128 slots, allocated when first needed */
    uint64_t b = rd_gs64(TEB64_FLS_DATA);
    if (!b) { b = void_heap64_alloc(8 * FLS_SLOTS, 1); wr_gs64(TEB64_FLS_DATA, b); }
    return b;
}
static void k_FlsAlloc(CPU *c) {
    for (unsigned i = 0; i < FLS_SLOTS; i++)
        if (!(g_fls_used[i >> 6] & (1ull << (i & 63)))) {
            g_fls_used[i >> 6] |= 1ull << (i & 63);
            g_fls_callback[i] = A0(c);
            uint64_t b = fls_block();
            if (b) memset(gp(b + 8 * i, 8), 0, 8);
            set_last_error(0);
            c->rax = i;
            return;
        }
    set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    c->rax = 0xFFFFFFFFu;                         /* FLS_OUT_OF_INDEXES */
}
static int fls_ok(uint32_t i) { return i < FLS_SLOTS && (g_fls_used[i >> 6] & (1ull << (i & 63))); }
static void k_FlsFree(CPU *c) {
    uint32_t i = (uint32_t)A0(c);
    if (!fls_ok(i)) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    g_fls_used[i >> 6] &= ~(1ull << (i & 63));
    c->rax = 1;
}
static void k_FlsGetValue(CPU *c) {
    uint32_t i = (uint32_t)A0(c);
    if (!fls_ok(i)) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    uint64_t b = fls_block(), *p = b ? (uint64_t *)gp(b + 8 * i, 8) : NULL;
    c->rax = p ? *p : 0;
    set_last_error(0);
}
static void k_FlsSetValue(CPU *c) {
    uint32_t i = (uint32_t)A0(c);
    if (!fls_ok(i)) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    uint64_t b = fls_block(), *p = b ? (uint64_t *)gp(b + 8 * i, 8) : NULL;
    if (!p) { set_last_error(ERROR_NOT_ENOUGH_MEMORY); c->rax = 0; return; }
    *p = A1(c);
    c->rax = 1;
}

/* ---- condition variables and slim reader/writer locks (one guest thread at a time, so nothing ever waits) ----
 * SRWLOCK is one pointer-sized word: bit 0 = held exclusively, the rest = shared holders * 2. A lock request that
 * could only succeed by waiting stops the host with a message instead of hanging. */
static uint64_t *word(uint64_t va) { return (uint64_t *)gp(va, 8); }
typedef struct { uint64_t *w; int shared; uint64_t seen; } srw_wait;
static int srw_free(void *a) { srw_wait *x = (srw_wait *)a; return x->shared ? !(*x->w & 1) : !*x->w; }
static void srw_acquire(uint64_t *w, int shared) {
    srw_wait x = { w, shared, 0 };
    uint64_t key = (uint64_t)(uintptr_t)w;
    if (!srw_free(&x)) void_sched64_wait_keys(srw_free, &x, UINT64_MAX, &key, 1);
    if (shared) *w += 2; else *w = 1;
}
static void k_InitializeSRWLock(CPU *c) { uint64_t *w = word(A0(c)); if (w) *w = 0; }
static void k_AcquireSRWLockExclusive(CPU *c) { uint64_t *w = word(A0(c)); if (w) srw_acquire(w, 0); }
static void k_AcquireSRWLockShared(CPU *c) { uint64_t *w = word(A0(c)); if (w) srw_acquire(w, 1); }
static void k_ReleaseSRWLockExclusive(CPU *c) { uint64_t *w = word(A0(c)); if (w) { *w = 0; void_sched64_notify_key((uint64_t)(uintptr_t)w); } }
static void k_ReleaseSRWLockShared(CPU *c) { uint64_t *w = word(A0(c)); if (w && *w >= 2) { *w -= 2; void_sched64_notify_key((uint64_t)(uintptr_t)w); } }
static void k_TryAcquireSRWLockExclusive(CPU *c) {
    uint64_t *w = word(A0(c));
    c->rax = (w && !*w) ? (*w = 1, 1) : 0;
}
static void k_TryAcquireSRWLockShared(CPU *c) {
    uint64_t *w = word(A0(c));
    c->rax = (w && !(*w & 1)) ? (*w += 2, 1) : 0;
}
/* A condition variable word counts wake-ups; a sleeper waits for the count to change. Waking everyone is a legal
 * answer to a wake-one (a sleeper may always return early), so one counter serves both calls. */
static void k_InitializeConditionVariable(CPU *c) { uint64_t *w = word(A0(c)); if (w) *w = 0; }
static void k_WakeConditionVariable(CPU *c) { uint64_t *w = word(A0(c)); if (w) { (*w)++; void_sched64_notify_key((uint64_t)(uintptr_t)w); } }
static int cv_woken(void *a) { srw_wait *x = (srw_wait *)a; return *x->w != x->seen; }
static void cv_sleep(CPU *c, int on_srw) {                      /* cv, lock, milliseconds, flags */
    uint64_t *cv = word(A0(c));
    uint32_t ms = (uint32_t)A2(c), flags = (uint32_t)A3(c);
    if (!cv) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    srw_wait x = { cv, 0, *cv };
    uint8_t *cs = on_srw ? NULL : (uint8_t *)gp(A1(c), 40);
    uint64_t *srw = on_srw ? word(A1(c)) : NULL;
    if (on_srw ? !srw : !cs) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    int shared = on_srw && (flags & 1);                         /* CONDITION_VARIABLE_LOCKMODE_SHARED */
    int32_t saved_rec = 0;
    if (on_srw) { if (shared) { if (*srw >= 2) *srw -= 2; } else *srw = 0; }
    else { memcpy(&saved_rec, cs + 12, 4); for (int32_t i = 0; i < saved_rec; i++) cs_leave(cs); }
    void_sched64_notify_key(on_srw ? (uint64_t)(uintptr_t)srw : (uint64_t)(uintptr_t)cs);
    uint64_t key = (uint64_t)(uintptr_t)cv;
    int woke = void_sched64_wait_keys(cv_woken, &x, ms == 0xFFFFFFFFu ? UINT64_MAX : ms, &key, 1);
    if (on_srw) srw_acquire(srw, shared);
    else { cs_enter(cs); for (int32_t i = 1; i < saved_rec; i++) cs_take(cs, rd_gs32(TEB64_TID)); }
    if (!woke) set_last_error(1460);                            /* ERROR_TIMEOUT */
    c->rax = woke;
}
static void k_SleepConditionVariableCS(CPU *c) { cv_sleep(c, 0); }
static void k_SleepConditionVariableSRW(CPU *c) { cv_sleep(c, 1); }

/* ---- virtual memory over the arena ----
 * A reservation is committed in full (the pages cost nothing until touched); address-space reservations inside an
 * existing allocation, commits, decommits, protection changes and queries work on page ranges of it. */
#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE 0x8000u
#define ERROR_INVALID_ADDRESS 487
static int prot_from_win(uint32_t p) {
    switch (p & 0xFF) {
    case 0x01: return VOID64_PROT_NONE;
    case 0x02: return VOID64_PROT_READ;
    case 0x04: case 0x08: return VOID64_PROT_READ | VOID64_PROT_WRITE;
    case 0x10: return VOID64_PROT_READ | VOID64_PROT_EXEC;
    case 0x20: return VOID64_PROT_READ | VOID64_PROT_EXEC;
    case 0x40: return VOID64_PROT_READ | VOID64_PROT_WRITE | VOID64_PROT_EXEC;
    default: return -1;
    }
}
#define PAGEDN(x) ((x) & ~(VOID64_PAGE - 1))
#define PAGEUP(x) (((x) + VOID64_PAGE - 1) & ~(VOID64_PAGE - 1))
static void k_VirtualAlloc(CPU *c) {
    uint64_t addr = A0(c), size = A1(c);
    uint32_t type = (uint32_t)A2(c), prot = (uint32_t)A3(c);
    int p = prot_from_win(prot);
    if (!size || p < 0 || !(type & (MEM_COMMIT | MEM_RESERVE))) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    if (!addr) {
        uint64_t va = void_vm64_alloc(size, 0x10000, (type & MEM_COMMIT) ? p : (VOID64_PROT_READ | VOID64_PROT_WRITE));
        if (!va) set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        c->rax = va;
        return;
    }
    uint64_t base, rsize, lo = PAGEDN(addr), hi = PAGEUP(addr + size);
    if (void_vm64_region(addr, &base, &rsize) || hi > base + rsize) { set_last_error(ERROR_INVALID_ADDRESS); c->rax = 0; return; }
    if (type & MEM_COMMIT) {                        /* already committed by the reservation: only the protection changes */
        if (void_vm64_protect(lo, hi - lo, p)) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    }
    c->rax = lo;
}
static void k_VirtualFree(CPU *c) {
    uint64_t addr = A0(c), size = A1(c), base, rsize;
    uint32_t type = (uint32_t)A2(c);
    if (void_vm64_region(addr, &base, &rsize)) { set_last_error(ERROR_INVALID_ADDRESS); c->rax = 0; return; }
    if (type & MEM_RELEASE) {
        if (size || addr != base || void_vm64_free(base)) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
        c->rax = 1;
        return;
    }
    if (type & MEM_DECOMMIT) {                      /* the pages stay reserved but lose their contents and access */
        uint64_t lo = PAGEDN(addr), hi = size ? PAGEUP(addr + size) : base + rsize;
        if (!size) lo = base;
        if (hi > base + rsize || void_vm64_decommit(lo, hi - lo)) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
        c->rax = 1;
        return;
    }
    set_last_error(ERROR_INVALID_PARAMETER);
    c->rax = 0;
}
static void k_VirtualProtect(CPU *c) {
    uint64_t addr = A0(c), size = A1(c);
    int p = prot_from_win((uint32_t)A2(c));
    uint32_t *old = (uint32_t *)gp(A3(c), 4);
    if (!size || p < 0 || !old) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    uint64_t lo = PAGEDN(addr), hi = PAGEUP(addr + size);
    if (!gp(lo, hi - lo)) { set_last_error(ERROR_INVALID_ADDRESS); c->rax = 0; return; }
    *old = 0x04;                                    /* the host does not track the previous protection per page */
    c->rax = void_vm64_protect(lo, hi - lo, p) ? 0 : 1;
    if (!c->rax) set_last_error(ERROR_INVALID_PARAMETER);
}
static void k_VirtualQuery(CPU *c) {
    uint64_t addr = A0(c);
    uint8_t *mbi = (uint8_t *)gp(A1(c), 48);
    if (!mbi || A2(c) < 48) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    memset(mbi, 0, 48);
    uint64_t page = PAGEDN(addr), base = page, size = VOID64_PAGE;
    uint32_t state = 0x10000, prot = 0x01, type = 0;            /* MEM_FREE, PAGE_NOACCESS */
    uint64_t rb, rs;
    if (void_vm64_region(addr, &rb, &rs)) { if (gp(page, 1)) { state = MEM_COMMIT; prot = 0x04; type = 0x1000000; } }
    else { base = rb; size = rb + rs - page; base = page; state = MEM_COMMIT; prot = 0x04; type = 0x20000; }
    uint64_t alloc_base = (state == 0x10000) ? 0 : (void_vm64_region(addr, &rb, &rs) ? page : rb);
    uint32_t alloc_prot = state == 0x10000 ? 0 : 0x04;
    memcpy(mbi, &base, 8); memcpy(mbi + 8, &alloc_base, 8); memcpy(mbi + 16, &alloc_prot, 4);
    memcpy(mbi + 24, &size, 8); memcpy(mbi + 32, &state, 4); memcpy(mbi + 36, &prot, 4); memcpy(mbi + 40, &type, 4);
    c->rax = 48;
}

/* ---- time ---- */
static uint64_t qpc(void) {
#ifdef _WIN32
    LARGE_INTEGER v; QueryPerformanceCounter(&v); return (uint64_t)v.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
static uint64_t qpf(void) {
#ifdef _WIN32
    LARGE_INTEGER v; QueryPerformanceFrequency(&v); return (uint64_t)v.QuadPart;
#else
    return 1000000000ull;
#endif
}
static void k_QueryPerformanceCounter(CPU *c) {
    uint64_t *p = (uint64_t *)gp(A0(c), 8);
    if (!p) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    *p = qpc();
    c->rax = 1;
}
static void k_QueryPerformanceFrequency(CPU *c) {
    uint64_t *p = (uint64_t *)gp(A0(c), 8);
    if (!p) { set_last_error(ERROR_INVALID_PARAMETER); c->rax = 0; return; }
    *p = qpf();
    c->rax = 1;
}
static void k_GetSystemTimeAsFileTime(CPU *c) {
    uint64_t *p = (uint64_t *)gp(A0(c), 8);
    if (!p) return;
#ifdef _WIN32
    FILETIME ft; GetSystemTimeAsFileTime(&ft); *p = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
#else
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    *p = 116444736000000000ull + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100;
#endif
}

/* ---- system information, sleeping, singly linked lists, debug output ---- */
static void k_SetCriticalSectionSpinCount(CPU *c) { c->rax = 0; }           /* the previous spin count */
static void k_GetSystemInfo(CPU *c) {
    uint8_t *p = (uint8_t *)gp(A0(c), 48);
    if (!p) return;
    memset(p, 0, 48);
    uint16_t arch = 9;                             /* PROCESSOR_ARCHITECTURE_AMD64 */
    uint32_t page = 4096, ptype = 8664, gran = 0x10000, ncpu = 4;
    uint64_t lo = 0x10000, hi = 0x7FFFFFFEFFFFull, mask = 0xF;
    uint16_t level = 6, rev = 0x2A07;
    memcpy(p, &arch, 2); memcpy(p + 4, &page, 4); memcpy(p + 8, &lo, 8); memcpy(p + 16, &hi, 8);
    memcpy(p + 24, &mask, 8); memcpy(p + 32, &ncpu, 4); memcpy(p + 36, &ptype, 4); memcpy(p + 40, &gran, 4);
    memcpy(p + 44, &level, 2); memcpy(p + 46, &rev, 2);
}
static uint64_t tick_ms(void) { return qpc() / (qpf() / 1000); }
static void k_GetTickCount(CPU *c) { c->rax = (uint32_t)tick_ms(); }
static void k_GetTickCount64(CPU *c) { c->rax = tick_ms(); }
static void k_OutputDebugStringA(CPU *c) {
    char buf[512];
    for (size_t i = 0; i + 1 < sizeof buf; i++) {
        const char *p = (const char *)gp(A0(c) + i, 1);
        if (!p) { buf[i] = 0; break; }
        buf[i] = *p;
        if (!*p) break;
        if (i + 2 == sizeof buf) buf[i + 1] = 0;
    }
    fprintf(stderr, "[debug] %s", buf);
}
static void k_DisableThreadLibraryCalls(CPU *c) { c->rax = 1; }
/* SLIST_HEADER (16 bytes): the first word is the top entry's address, the second the depth. Entries link through
 * their first word. Without threads no ABA counter is needed. */
static void k_InterlockedPushEntrySList(CPU *c) {
    uint64_t *h = (uint64_t *)gp(A0(c), 16), *e = (uint64_t *)gp(A1(c), 8);
    if (!h || !e) { c->rax = 0; return; }
    c->rax = h[0];
    *e = h[0]; h[0] = A1(c); h[1]++;
}
static void k_InterlockedPopEntrySList(CPU *c) {
    uint64_t *h = (uint64_t *)gp(A0(c), 16);
    if (!h || !h[0]) { c->rax = 0; return; }
    uint64_t top = h[0], *e = (uint64_t *)gp(top, 8);
    h[0] = e ? *e : 0; if (h[1]) h[1]--;
    c->rax = top;
}
static void k_InterlockedFlushSList(CPU *c) {
    uint64_t *h = (uint64_t *)gp(A0(c), 16);
    if (!h) { c->rax = 0; return; }
    c->rax = h[0]; h[0] = 0; h[1] = 0;
}
static void k_QueryDepthSList(CPU *c) { uint64_t *h = (uint64_t *)gp(A0(c), 16); c->rax = h ? (uint16_t)h[1] : 0; }

/* ---- C runtime start-up queries ---- */
static void k_IsProcessorFeaturePresent(CPU *c) {
    switch ((uint32_t)A0(c)) {
    case 6: case 10: case 13: case 23: c->rax = 1; break;   /* SSE, SSE2, SSE3, __fastfail: what cpuid reports */
    default: c->rax = 0;
    }
}
static void k_InitializeSListHead(CPU *c) { void *p = gp(A0(c), 16); if (p) memset(p, 0, 16); }
static void k_GetStartupInfoW(CPU *c) {
    uint8_t *p = (uint8_t *)gp(A0(c), 104);
    if (!p) return;
    memset(p, 0, 104);
    uint32_t cb = 104;
    memcpy(p, &cb, 4);
}
static void k_GetACP(CPU *c) { c->rax = 1252; }
static void k_GetOEMCP(CPU *c) { c->rax = 437; }

static char *g_cmdline;
static uint64_t g_cmd_a, g_cmd_w;
void void_process64_set_command_line(const char *line) {
    free(g_cmdline);
    {
        const char *l = line ? line : "";
        g_cmdline = (char *)malloc(strlen(l) + 1);
        if (g_cmdline) memcpy(g_cmdline, l, strlen(l) + 1);
    }
    g_cmd_a = g_cmd_w = 0;
}
static void k_GetCommandLineA(CPU *c) {
    if (!g_cmd_a) {
        const char *s = g_cmdline ? g_cmdline : "";
        size_t n = strlen(s) + 1;
        g_cmd_a = void_heap64_alloc(n, 1);
        if (g_cmd_a) memcpy(gp(g_cmd_a, n), s, n);
    }
    c->rax = g_cmd_a;
}
static void k_GetCommandLineW(CPU *c) {
    if (!g_cmd_w) {
        const char *s = g_cmdline ? g_cmdline : "";
        size_t n = strlen(s);
        g_cmd_w = void_heap64_alloc(2 * (n + 1), 1);
        if (g_cmd_w) {
            uint16_t *w = (uint16_t *)gp(g_cmd_w, 2 * (n + 1));
            for (size_t i = 0; i < n; i++) w[i] = (uint8_t)s[i];
        }
    }
    c->rax = g_cmd_w;
}

/* ---- exit ---- */
static void default_exit(uint32_t code) { fflush(NULL); exit((int)code); }
static void (*g_exit)(uint32_t) = default_exit;
void void_process64_set_exit(void (*fn)(uint32_t code)) { g_exit = fn ? fn : default_exit; }
static void k_ExitProcess(CPU *c) { g_exit((uint32_t)A0(c)); }
static void k_TerminateProcess(CPU *c) { g_exit((uint32_t)A1(c)); c->rax = 1; }

static const struct { const char *name; void_shim64_fn fn; } k32[] = {
    {"GetLastError", k_GetLastError}, {"SetLastError", k_SetLastError},
    {"GetCurrentThreadId", k_GetCurrentThreadId}, {"GetCurrentProcessId", k_GetCurrentProcessId},
    {"GetCurrentProcess", k_GetCurrentProcess}, {"GetCurrentThread", k_GetCurrentThread},
    {"IsDebuggerPresent", k_IsDebuggerPresent}, {"HeapSetInformation", k_HeapSetInformation}, {"SetUnhandledExceptionFilter", k_SetUnhandledExceptionFilter},
    {"EncodePointer", k_Identity}, {"DecodePointer", k_Identity},
    {"TlsAlloc", k_TlsAlloc}, {"TlsFree", k_TlsFree}, {"TlsGetValue", k_TlsGetValue}, {"TlsSetValue", k_TlsSetValue},
    {"InitializeCriticalSectionEx", k_InitializeCriticalSection}, {"InitializeCriticalSectionAndSpinCount", k_InitializeCriticalSection},
    {"InitializeCriticalSection", k_InitializeCriticalSection}, {"EnterCriticalSection", k_EnterCriticalSection},
    {"LeaveCriticalSection", k_LeaveCriticalSection}, {"TryEnterCriticalSection", k_TryEnterCriticalSection},
    {"DeleteCriticalSection", k_DeleteCriticalSection},
    {"FlsAlloc", k_FlsAlloc}, {"FlsFree", k_FlsFree}, {"FlsGetValue", k_FlsGetValue}, {"FlsSetValue", k_FlsSetValue},
    {"InitializeSRWLock", k_InitializeSRWLock}, {"AcquireSRWLockExclusive", k_AcquireSRWLockExclusive},
    {"AcquireSRWLockShared", k_AcquireSRWLockShared}, {"ReleaseSRWLockExclusive", k_ReleaseSRWLockExclusive},
    {"ReleaseSRWLockShared", k_ReleaseSRWLockShared}, {"TryAcquireSRWLockExclusive", k_TryAcquireSRWLockExclusive},
    {"TryAcquireSRWLockShared", k_TryAcquireSRWLockShared},
    {"InitializeConditionVariable", k_InitializeConditionVariable}, {"WakeConditionVariable", k_WakeConditionVariable},
    {"WakeAllConditionVariable", k_WakeConditionVariable}, {"SleepConditionVariableCS", k_SleepConditionVariableCS},
    {"SleepConditionVariableSRW", k_SleepConditionVariableSRW},
    {"SetCriticalSectionSpinCount", k_SetCriticalSectionSpinCount}, {"GetSystemInfo", k_GetSystemInfo},
    {"GetTickCount", k_GetTickCount}, {"GetTickCount64", k_GetTickCount64},
    {"OutputDebugStringA", k_OutputDebugStringA}, {"DisableThreadLibraryCalls", k_DisableThreadLibraryCalls},
    {"InterlockedPushEntrySList", k_InterlockedPushEntrySList}, {"InterlockedPopEntrySList", k_InterlockedPopEntrySList},
    {"InterlockedFlushSList", k_InterlockedFlushSList}, {"QueryDepthSList", k_QueryDepthSList},
    {"VirtualAlloc", k_VirtualAlloc}, {"VirtualFree", k_VirtualFree}, {"VirtualProtect", k_VirtualProtect},
    {"VirtualQuery", k_VirtualQuery},
    {"GetProcessHeap", k_GetProcessHeap}, {"HeapCreate", k_HeapCreate}, {"HeapDestroy", k_HeapDestroy},
    {"HeapAlloc", k_HeapAlloc}, {"HeapFree", k_HeapFree}, {"HeapSize", k_HeapSize}, {"HeapReAlloc", k_HeapReAlloc},
    {"QueryPerformanceCounter", k_QueryPerformanceCounter}, {"QueryPerformanceFrequency", k_QueryPerformanceFrequency},
    {"GetSystemTimeAsFileTime", k_GetSystemTimeAsFileTime}, {"GetSystemTimePreciseAsFileTime", k_GetSystemTimeAsFileTime},
    {"IsProcessorFeaturePresent", k_IsProcessorFeaturePresent}, {"InitializeSListHead", k_InitializeSListHead},
    {"GetStartupInfoW", k_GetStartupInfoW}, {"GetACP", k_GetACP}, {"GetOEMCP", k_GetOEMCP},
    {"GetCommandLineA", k_GetCommandLineA}, {"GetCommandLineW", k_GetCommandLineW},
    {"ExitProcess", k_ExitProcess}, {"TerminateProcess", k_TerminateProcess},
};

void void_kernel32_64_register(void) {
    for (size_t i = 0; i < sizeof k32 / sizeof *k32; i++) void_shim64_register("kernel32.dll", k32[i].name, k32[i].fn);
}
