/* Dispatcher of the 64-bit host: guest address -> lifted body, import sentinels -> shims, host return address ->
 * end of a host-initiated guest call. See host64.h for the call model.
 *
 * Guest threads run lifted code in parallel, so everything dispatch() reads on its fast path is either per thread
 * (the lookup cache, the call history, hanging off CPU.host) or written once before any guest thread can read it
 * (module tables, import bindings, published with release stores). Shims run under the host lock. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TABLES 64
#define MAX_BINDS  64

typedef struct { const void_entry64_t *t; uint32_t n; } table_t;
static table_t g_tables[MAX_TABLES];
static int g_ntables;
static uint32_t g_table_gen = 1;         /* moves when a table is added: every thread's cache starts over */

typedef struct { const char *dll, *name; void_shim64_fn fn; } shim_t;
static shim_t *g_shims;
static size_t g_nshims, g_shimcap;

typedef struct { uint64_t calls, hold_ns, wait_ns; } gate_t;
typedef struct {
    uint64_t base, stride;
    uint32_t count;
    const void_import64_t *imports;
    void_shim64_fn *fns;                 /* per import: the shim, or NULL */
    uint64_t *fwd;                       /* per import without a shim: a lifted export it forwards to, or 0 */
    recomp64_site_t *fwd_site;           /* per forwarded import: {its sentinel, the export's body}, for call-site
                                          * caches; made once at bind time and never changed (NULL: not kept) */
    gate_t *gates;                       /* per import: calls and host lock times, kept with HOST64_GATES */
} bind_t;
static bind_t g_binds[MAX_BINDS];
static int g_nbinds;                     /* published with a release store after the entry is complete */

static void default_fatal(const char *msg) { fprintf(stderr, "[host64] %s\n", msg); fflush(stderr); abort(); }
static void (*g_fatal)(const char *) = default_fatal;
static void (*g_trace)(const char *, const char *);
void void_host64_set_trace(void (*fn)(const char *dll, const char *name)) { g_trace = fn; }
void void_host64_set_fatal(void (*fn)(const char *msg)) { g_fatal = fn ? fn : default_fatal; }

void void_host64_fatal(const char *msg) { g_fatal(msg); }

static void fatal(const char *fmt, uint64_t a, const char *s1, const char *s2) {
    char buf[512];
    snprintf(buf, sizeof buf, fmt, (unsigned long long)a, s1 ? s1 : "", s2 ? s2 : "");
    g_fatal(buf);
}

/* ---- per-thread state ---- */

/* A direct-mapped cache in front of the table search and the import lookup: every indirect guest call and every
 * import comes through here, and a binary search per table costs a fifth of the CPU while a game loads. It
 * remembers what an address is (a lifted body, a shim, a lifted export another module imports, or neither), so an
 * import costs one lookup. 16384 entries of 32 bytes: with 4096, the targets of a frame's draw calls evicted each
 * other and classify() took a twentieth of the main thread. One per thread, so it needs no lock. */
#define BODY_CACHE 16384                 /* 1 << 14: the hash below keeps the top 14 bits */
#define BODY_SHIFT 50
#define HIST 64
enum { K_SLOW, K_BODY, K_SHIM, K_FWD };
typedef struct {
    uint64_t va;
    void (*fn)(CPU *);
    union {
        const bind_t *b;                 /* K_SHIM, K_FWD: the import's binding (with idx) */
        const recomp64_site_t *body;     /* K_BODY: the body's entry in its module's dispatch table */
    };
    uint32_t idx, kind;
} cent_t;
_Static_assert(sizeof(void_entry64_t) == sizeof(recomp64_site_t) &&
               offsetof(void_entry64_t, fn) == offsetof(recomp64_site_t, fn), "dispatch table entries are site entries");
typedef struct dthread {
    cent_t cache[BODY_CACHE];
    uint32_t gen;
    unsigned nhist;
    uint64_t hist[HIST];                 /* the last guest call targets, newest last: what a fault report shows */
    unsigned pending;                    /* imports not yet added to g_imports */
    uint64_t cur_import;                 /* the import being called: COM thunks tell their method by it. Here and
                                          * not in TLS: a TLS read in a dlopened library goes through a resolver. */
    uint64_t calls;                      /* dispatch() and call-site misses on this thread (hits are not seen) */
} dthread_t;

static uint64_t g_imports;               /* imports called, all threads (added in batches) */
static dthread_t *g_main_dt;             /* the first thread's, for the heartbeat's history */

static dthread_t *dt_new(CPU *c) {
    dthread_t *d = (dthread_t *)calloc(1, sizeof *d);
    if (!d) { void_host64_fatal("out of memory for a thread's dispatch cache"); return NULL; }
    c->host = d;
    dthread_t *none = NULL;
    __atomic_compare_exchange_n(&g_main_dt, &none, d, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return d;
}
static inline dthread_t *dt_of(CPU *c) {
    dthread_t *d = (dthread_t *)c->host;
    return d ? d : dt_new(c);
}
void void_dispatch64_thread_end(CPU *c) {
    dthread_t *d = (dthread_t *)c->host;
    if (!d) return;
    if (d->pending) __atomic_fetch_add(&g_imports, d->pending, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_main_dt, __ATOMIC_ACQUIRE) == d) return;   /* kept for the heartbeat */
    c->host = NULL;
    free(d);
}
uint64_t void_dispatch64_imports(void) {
    return __atomic_load_n(&g_imports, __ATOMIC_RELAXED);
}

int void_dispatch64_add(const void_entry64_t *table, uint32_t count) {
    if (g_ntables >= MAX_TABLES) return -1;
    g_tables[g_ntables].t = table;
    g_tables[g_ntables].n = count;
    __atomic_store_n(&g_ntables, g_ntables + 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_table_gen, 1, __ATOMIC_RELEASE);
    return 0;
}

void void_shim64_register(const char *dll, const char *name, void_shim64_fn fn) {
    if (g_nshims == g_shimcap) {
        g_shimcap = g_shimcap ? g_shimcap * 2 : 256;
        g_shims = (shim_t *)realloc(g_shims, g_shimcap * sizeof *g_shims);
        if (!g_shims) abort();
    }
    g_shims[g_nshims].dll = dll;
    g_shims[g_nshims].name = name;
    g_shims[g_nshims].fn = fn;
    g_nshims++;
}

static int dll_eq(const char *a, const char *b) {         /* DLL names compare without case */
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}

int void_shim64_has_dll(const char *name) {
    for (size_t i = 0; i < g_nshims; i++) if (dll_eq(g_shims[i].dll, name)) return 1;
    return 0;
}

static void_shim64_fn find_shim(const char *dll, const char *name) {
    for (size_t i = 0; i < g_nshims; i++)
        if (dll_eq(g_shims[i].dll, dll) && !strcmp(g_shims[i].name, name)) return g_shims[i].fn;
    return NULL;
}

static uint64_t (*g_resolver)(const char *, const char *);
void void_hle64_set_resolver(uint64_t (*fn)(const char *dll, const char *name)) { g_resolver = fn; }

static void (*find_body(uint64_t target))(CPU *);
static const void_entry64_t *find_entry(uint64_t target);

int void_hle64_bind(const void_import64_t *imports, uint32_t count, uint64_t base, uint64_t stride) {
    if (g_nbinds >= MAX_BINDS || !stride) return -1;
    bind_t *b = &g_binds[g_nbinds];
    b->fns = (void_shim64_fn *)calloc(count ? count : 1, sizeof *b->fns);
    b->fwd = (uint64_t *)calloc(count ? count : 1, sizeof *b->fwd);
    b->gates = (gate_t *)calloc(count ? count : 1, sizeof *b->gates);
    b->fwd_site = (recomp64_site_t *)calloc(count ? count : 1, sizeof *b->fwd_site);
    if (!b->fns || !b->fwd || !b->gates || !b->fwd_site) return -1;
    int missing = 0;
    for (uint32_t i = 0; i < count; i++) {
        b->fns[i] = find_shim(imports[i].dll, imports[i].name);
        if (!b->fns[i] && g_resolver) b->fwd[i] = g_resolver(imports[i].dll, imports[i].name);
        if (!b->fns[i] && !b->fwd[i]) missing++;
        /* An export with no lifted body is data (a static member, a global): the importer reads through the slot, so
         * the slot holds the real address instead of a call sentinel. */
        if (b->fwd[i] && !find_body(b->fwd[i])) {
            uint64_t page = imports[i].slot & ~0xFFFull;               /* the IAT may sit in a read-only section */
            void_vm64_protect(page, 0x1000, VOID64_PROT_READ | VOID64_PROT_WRITE);
            uint64_t *slot = (uint64_t *)void_guest64_mapped(imports[i].slot, 8);
            if (slot) *slot = b->fwd[i];
            void_vm64_protect(page, 0x1000, VOID64_PROT_READ);
            b->fwd[i] = 0;
        }
        if (b->fwd[i]) { b->fwd_site[i].va = base + (uint64_t)i * stride; b->fwd_site[i].fn = find_body(b->fwd[i]); }
    }
    b->base = base; b->stride = stride; b->count = count; b->imports = imports;
    __atomic_store_n(&g_nbinds, g_nbinds + 1, __ATOMIC_RELEASE);
    return missing;
}

#define DYN_BASE  0xE7000000ull
#define DYN_COUNT 4096
static void_import64_t g_dynimp[DYN_COUNT];
static uint32_t g_ndyn;

/* Called by shims (GetProcAddress, COM vtables), so under the host lock: one writer at a time. A sentinel is handed
 * out only after its entry is complete, with a release store, and a thread can call it only after seeing it. */
uint64_t void_hle64_dynamic(const char *dll, const char *name) {
    int k = -1;
    for (int i = 0; i < g_nbinds; i++) if (g_binds[i].base == DYN_BASE) k = i;
    if (k < 0) {
        if (g_nbinds >= MAX_BINDS) return 0;
        k = g_nbinds;
        g_binds[k].base = DYN_BASE; g_binds[k].stride = 8; g_binds[k].count = DYN_COUNT;
        g_binds[k].imports = g_dynimp;
        g_binds[k].fns = (void_shim64_fn *)calloc(DYN_COUNT, sizeof(void_shim64_fn));
        g_binds[k].fwd = (uint64_t *)calloc(DYN_COUNT, sizeof(uint64_t));
        g_binds[k].gates = (gate_t *)calloc(DYN_COUNT, sizeof(gate_t));
        if (!g_binds[k].fns || !g_binds[k].fwd || !g_binds[k].gates) return 0;
        __atomic_store_n(&g_nbinds, k + 1, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < g_ndyn; i++)
        if (dll_eq(g_dynimp[i].dll, dll) && !strcmp(g_dynimp[i].name, name)) return DYN_BASE + 8ull * i;
    if (g_ndyn == DYN_COUNT) return 0;
    uint32_t i = g_ndyn;
    char *d = (char *)malloc(strlen(dll) + 1), *n = (char *)malloc(strlen(name) + 1);
    if (!d || !n) return 0;
    strcpy(d, dll); strcpy(n, name);
    g_dynimp[i].dll = d; g_dynimp[i].name = n;
    g_binds[k].fns[i] = find_shim(dll, name);
    if (!g_binds[k].fns[i] && g_resolver) g_binds[k].fwd[i] = g_resolver(dll, name);
    __atomic_store_n(&g_ndyn, i + 1, __ATOMIC_RELEASE);
    return DYN_BASE + 8ull * i;
}

static int hle_lookup(uint64_t target, const bind_t **bp, uint32_t *idx) {
    int n = __atomic_load_n(&g_nbinds, __ATOMIC_ACQUIRE);
    for (int k = 0; k < n; k++) {
        const bind_t *b = &g_binds[k];
        if (target >= b->base && target < b->base + (uint64_t)b->count * b->stride) {
            *bp = b;
            *idx = (uint32_t)((target - b->base) / b->stride);
            return 1;
        }
    }
    return 0;
}

static void (*find_body(uint64_t target))(CPU *) {
    const void_entry64_t *e = find_entry(target);
    return e ? e->fn : NULL;
}

static const void_entry64_t *find_entry(uint64_t target) {
    int nt = __atomic_load_n(&g_ntables, __ATOMIC_ACQUIRE);
    for (int k = 0; k < nt; k++) {
        const void_entry64_t *t = g_tables[k].t;
        uint32_t lo = 0, hi = g_tables[k].n;
        if (!hi || target < t[0].va || target > t[hi - 1].va) continue;
        while (lo < hi) {
            uint32_t m = lo + (hi - lo) / 2;
            if (t[m].va < target) lo = m + 1; else hi = m;
        }
        if (lo < g_tables[k].n && t[lo].va == target) return &t[lo];
    }
    return NULL;
}

/* What `target` is, worked out once per thread and address. */
static void classify(cent_t *e, uint64_t target) {
    e->va = target; e->fn = NULL; e->b = NULL; e->idx = 0; e->kind = K_SLOW;
    const void_entry64_t *body = find_entry(target);
    void (*fn)(CPU *);
    if (body) { e->fn = body->fn; e->body = (const recomp64_site_t *)body; e->kind = K_BODY; return; }
    const bind_t *b;
    uint32_t i;
    if (!hle_lookup(target, &b, &i)) return;
    if (b->imports == g_dynimp && i >= __atomic_load_n(&g_ndyn, __ATOMIC_ACQUIRE)) return;
    e->b = b; e->idx = i;
    if (b->fns[i]) { e->fn = b->fns[i]; e->kind = K_SHIM; return; }
    if (b->fwd[i] && (fn = find_body(b->fwd[i]))) { e->fn = fn; e->kind = K_FWD; }
}

int void_dispatch64_history(uint64_t *out, int max) {
    void_thread64_t *t = void_thread64_current();
    const dthread_t *d = t && t->cpu && t->cpu->host ? (const dthread_t *)t->cpu->host
                                                      : __atomic_load_n(&g_main_dt, __ATOMIC_ACQUIRE);
    if (!d) return 0;
    unsigned nh = d->nhist;
    int n = (int)(nh < HIST ? nh : HIST);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = d->hist[(nh - (unsigned)n + (unsigned)i) % HIST];
    return n;
}

uint64_t void_dispatch64_import_target(CPU *c) { return c && c->host ? ((const dthread_t *)c->host)->cur_import : 0; }

static inline void count_import(dthread_t *d) {
    if (++d->pending >= 256) { __atomic_fetch_add(&g_imports, d->pending, __ATOMIC_RELAXED); d->pending = 0; }
}

static void run_shim(CPU *c, dthread_t *d, const cent_t *e, uint64_t target) {
    d->cur_import = target;
    if (!void_host64_gates) {
        void_host64_lock();
        if (g_trace) g_trace(e->b->imports[e->idx].dll, e->b->imports[e->idx].name);
        e->fn(c);
        void_host64_unlock();
    } else {
        gate_t *g = &e->b->gates[e->idx];
        uint64_t wait = void_host64_lock();
        if (g_trace) g_trace(e->b->imports[e->idx].dll, e->b->imports[e->idx].name);
        int outer = void_host64_locked() == 1;
        uint64_t t0 = outer ? void_host64_now_ns() : 0;
        e->fn(c);
        if (outer) __atomic_fetch_add(&g->hold_ns, void_host64_now_ns() - t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g->calls, 1, __ATOMIC_RELAXED);
        if (wait) __atomic_fetch_add(&g->wait_ns, wait, __ATOMIC_RELAXED);
        void_host64_unlock();
    }
    c->rsp += 8;                                             /* the shim returns for its guest caller: pop the return address */
}

static void dispatch_slow(CPU *c, uint64_t target) {
    const bind_t *b;
    uint32_t i;
    if (hle_lookup(target, &b, &i)) {
        if (!b->fns[i] && b->fwd[i]) { dispatch(c, b->fwd[i]); return; }   /* a lifted export: it returns for itself */
        fatal("unimplemented import %.0llu%s!%s", 0, b->imports[i].dll ? b->imports[i].dll : "?",
              b->imports[i].name ? b->imports[i].name : "?");
        return;
    }
    if (target == VOID64_HOST_RETURN) { c->rsp += 8; return; }
    {
        const uint64_t *ra = (const uint64_t *)void_guest64_mapped(c->rsp, 8);
        fprintf(stderr, "[stop] guest rip %llx, return address on the stack %llx\n", (unsigned long long)c->rip, ra ? (unsigned long long)*ra : 0ull);
    }
    fatal("guest control reached 0x%llx, which is neither a lifted function nor an import%.0s%.0s", target, NULL, NULL);
}

static inline cent_t *lookup(dthread_t *d, uint64_t target) {
    d->hist[d->nhist++ % HIST] = target;
    d->calls++;
    uint32_t gen = __atomic_load_n(&g_table_gen, __ATOMIC_ACQUIRE);
    if (__builtin_expect(d->gen != gen, 0)) { memset(d->cache, 0, sizeof d->cache); d->gen = gen; }
    /* Fibonacci hashing: function entries are 16-byte aligned and sentinels 8 apart, so low bits alone would leave
     * most slots unused. */
    cent_t *e = &d->cache[(size_t)((target * 0x9E3779B97F4A7C15ull) >> BODY_SHIFT)];
    if (__builtin_expect(e->va != target || !e->kind, 0)) classify(e, target);
    return e;
}

static inline void run(CPU *c, dthread_t *d, cent_t *e, uint64_t target);

/* The functions are in parentheses: a source built with RECOMP64_SITE_CACHE has dispatch() as a macro. */
void (dispatch)(CPU *c, uint64_t target) {
    dthread_t *d = dt_of(c);
    run(c, d, lookup(d, target), target);
}

/* HOST64_SITE_CACHE=0 leaves every call site's word empty, so each indirect call takes the path above (and the call
 * history of a fault report sees every call again). */
static int site_cache_enabled(void) {
    static int on = -1;
    if (on < 0) { const char *v = getenv("HOST64_SITE_CACHE"); on = !(v && v[0] == '0'); }
    return on;
}

/* A call site's word did not name `target`: run it, and remember a lifted body (or an import that forwards to one)
 * for the site. Shims are not remembered: run_shim needs the import, the lock and the gate counts each time. */
void recomp64_dispatch_miss(CPU *c, uint64_t target, const recomp64_site_t **site) {
    dthread_t *d = dt_of(c);
    cent_t *e = lookup(d, target);
    if (site_cache_enabled()) {
        const recomp64_site_t *s = e->kind == K_BODY ? e->body
                                 : e->kind == K_FWD && e->b->fwd_site ? &e->b->fwd_site[e->idx] : NULL;
        if (s && s->va == target && s->fn) __atomic_store_n(site, s, __ATOMIC_RELAXED);
    }
    run(c, d, e, target);
}

uint64_t void_dispatch64_main_calls(void) {
    const dthread_t *d = __atomic_load_n(&g_main_dt, __ATOMIC_ACQUIRE);
    return d ? d->calls : 0;
}

static inline void run(CPU *c, dthread_t *d, cent_t *e, uint64_t target) {
    switch (e->kind) {
    case K_BODY:
        e->fn(c);
        return;
    case K_FWD:                                              /* a lifted export of another module: no lock, no shim */
        count_import(d);
        if (g_trace) g_trace(e->b->imports[e->idx].dll, e->b->imports[e->idx].name);
        e->fn(c);
        return;
    case K_SHIM:
        count_import(d);
        run_shim(c, d, e, target);
        return;
    default:
        e->va = 0;                                           /* not cached: VOID64_HOST_RETURN and the fatal paths */
        dispatch_slow(c, target);
    }
}

void (dispatch_jmp)(CPU *c, uint64_t target) {
    /* A jump has no return address of its own: the callee returns to this function's caller. An import reached by
     * a jump (an IAT thunk) therefore pops the return address the original call pushed, which dispatch() does. */
    dispatch(c, target);
}

void recomp_todo(uint64_t address, const char *what) {
    fatal("untranslated instruction at 0x%llx: %s%.0s", address, what, NULL);
}

void recomp_eh_enter(uint64_t func) { (void)func; }
void recomp_eh_leave(void) {}

/* Calls guest code from the host. The host lock is dropped for the call (guest code never runs holding it) and
 * taken back after, so a shim that calls back (a window procedure, a sort comparator) keeps its lock around it. */
uint64_t void_call_guest64(CPU *c, uint64_t va, const uint64_t *args, int nargs, unsigned float_mask) {
    dthread_t *d = dt_of(c);                                  /* before the copy below, so it survives the restore */
    CPU saved = *c;
    uint64_t sp = c->rsp - 128;                               /* stay clear of the red zone of a frame we interrupt */
    int stack_args = nargs > 4 ? nargs - 4 : 0;
    sp -= 32 + 8 * (uint64_t)stack_args;                      /* shadow space and stack arguments */
    sp &= ~15ull;                                             /* aligned here, so rsp+8 is 16-byte aligned at entry */
    for (int i = 4; i < nargs; i++) memcpy(recomp_guest_base + sp + 32 + 8 * (i - 4), &args[i], 8);
    for (int i = 0; i < nargs && i < 4; i++) {
        uint64_t v = args[i];
        if (float_mask & (1u << i)) { c->xmm[i].u64[0] = v; c->xmm[i].u64[1] = 0; }
        switch (i) {
        case 0: c->rcx = v; break;
        case 1: c->rdx = v; break;
        case 2: c->r8 = v; break;
        default: c->r9 = v; break;
        }
    }
    sp -= 8;
    memcpy(recomp_guest_base + sp, &(uint64_t){VOID64_HOST_RETURN}, 8);
    c->rsp = sp;
    uint64_t cur = d->cur_import;
    int depth = void_host64_unlock_all();
    dispatch(c, va);
    void_host64_relock(depth);
    d->cur_import = cur;
    uint64_t rax = c->rax;
    *c = saved;
    return rax;
}

/* The gates report (HOST64_GATES): the busiest shims by calls, by time holding the host lock and by time waiting for
 * it, since the last report. Called by the heartbeat. */
typedef struct { const char *dll, *name; uint64_t calls, hold, wait; } gate_row_t;
static void top_rows(gate_row_t *rows, int n, int which, gate_row_t *out, int k) {
    for (int j = 0; j < k; j++) out[j].calls = out[j].hold = out[j].wait = 0, out[j].name = NULL;
    for (int i = 0; i < n; i++) {
        uint64_t v = which == 0 ? rows[i].calls : which == 1 ? rows[i].hold : rows[i].wait;
        if (!v) continue;
        int at = k;
        while (at > 0) {
            uint64_t w = which == 0 ? out[at - 1].calls : which == 1 ? out[at - 1].hold : out[at - 1].wait;
            if (out[at - 1].name && w >= v) break;
            at--;
        }
        if (at >= k) continue;
        memmove(out + at + 1, out + at, sizeof *out * (size_t)(k - at - 1));
        out[at] = rows[i];
    }
}
void void_dispatch64_gates_report(void (*log)(const char *line)) {
    int nb = __atomic_load_n(&g_nbinds, __ATOMIC_ACQUIRE), n = 0, cap = 0;
    for (int k = 0; k < nb; k++) cap += (int)g_binds[k].count;
    gate_row_t *rows = (gate_row_t *)malloc(sizeof *rows * (size_t)(cap ? cap : 1));
    if (!rows) return;
    uint64_t calls = 0, hold = 0;
    for (int k = 0; k < nb; k++) {
        bind_t *b = &g_binds[k];
        uint32_t cnt = b->imports == g_dynimp ? __atomic_load_n(&g_ndyn, __ATOMIC_ACQUIRE) : b->count;
        for (uint32_t i = 0; i < cnt; i++) {
            gate_t *g = &b->gates[i];
            gate_row_t r = { b->imports[i].dll, b->imports[i].name,
                             __atomic_exchange_n(&g->calls, 0, __ATOMIC_RELAXED),
                             __atomic_exchange_n(&g->hold_ns, 0, __ATOMIC_RELAXED),
                             __atomic_exchange_n(&g->wait_ns, 0, __ATOMIC_RELAXED) };
            if (!r.calls) continue;
            calls += r.calls; hold += r.hold;
            rows[n++] = r;
        }
    }
    char line[1024];
    snprintf(line, sizeof line, "[gates] %llu shim calls, host lock held %llu ms, waited %llu ms",
             (unsigned long long)calls, (unsigned long long)(hold / 1000000), (unsigned long long)(void_host64_lock_wait_ns() / 1000000));
    log(line);
    static const char *const what[3] = { "calls", "held ms", "waited ms" };
    for (int which = 0; which < 3; which++) {
        gate_row_t top[8];
        top_rows(rows, n, which, top, 8);
        int len = snprintf(line, sizeof line, "[gates] by %s:", what[which]);
        for (int j = 0; j < 8 && top[j].name && len < (int)sizeof line - 80; j++) {
            uint64_t v = which == 0 ? top[j].calls : which == 1 ? top[j].hold / 1000000 : top[j].wait / 1000000;
            len += snprintf(line + len, sizeof line - (size_t)len, " %s %llu", top[j].name, (unsigned long long)v);
        }
        log(line);
    }
    free(rows);
}
