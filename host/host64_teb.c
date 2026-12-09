/* TEB, PEB, guest stacks and per-thread CPU of the 64-bit host. Build with -DRECOMP_TLS=_Thread_local so that
 * recomp_gs_base (gs:) belongs to the calling host thread. */
#include "host64.h"
#include <stdlib.h>
#include <string.h>

RECOMP_TLS uint8_t *recomp_gs_base;
static RECOMP_TLS void_thread64_t *g_current;
static uint64_t g_peb;

/* Registered TLS images. */
#define MAX_TLS 32
static struct { uint64_t base, start, end, zero, callbacks; } g_tls[MAX_TLS];
static unsigned g_ntls;

static uint64_t rd64g(uint64_t va) { uint64_t v = 0; const void *p = void_guest64_mapped(va, 8); if (p) memcpy(&v, p, 8); return v; }

int void_tls64_add_image(const struct void_pe64 *pe) {
    if (!pe->tls_rva || pe->tls_size < 40 || g_ntls >= MAX_TLS) return -1;
    uint64_t d = pe->base + pe->tls_rva;
    uint64_t start = rd64g(d), end = rd64g(d + 8), index_va = rd64g(d + 16), cb = rd64g(d + 24);
    uint32_t zero = 0;
    const uint32_t *z = (const uint32_t *)void_guest64_mapped(d + 32, 4);
    if (z) zero = *z;
    uint32_t *idx = (uint32_t *)void_guest64_mapped(index_va, 4);
    if (end < start || end - start > (64u << 20) || !idx) return -1;
    g_tls[g_ntls].base = pe->base; g_tls[g_ntls].start = start; g_tls[g_ntls].end = end;
    g_tls[g_ntls].zero = zero; g_tls[g_ntls].callbacks = cb;
    *idx = g_ntls;
    g_ntls++;
    return 0;
}

void void_tls64_callbacks(void_thread64_t *t, uint32_t reason) {
    for (unsigned i = 0; i < g_ntls; i++) {
        for (uint64_t cb = g_tls[i].callbacks; cb;) {
            uint64_t fn = rd64g(cb);
            if (!fn) break;
            uint64_t args[3] = { g_tls[i].base, reason, 0 };
            void_call_guest64(t->cpu, fn, args, 3, 0);
            cb += 8;
        }
    }
}
static uint32_t g_pid = 0x1000;

static void put64(uint64_t va, uint64_t v) { memcpy(recomp_guest_base + va, &v, 8); }
static void put32(uint64_t va, uint32_t v) { memcpy(recomp_guest_base + va, &v, 4); }

/* PEB->ProcessParameters (+0x20): runtime start-up code reads it, so it points at a normalised, otherwise empty
 * RTL_USER_PROCESS_PARAMETERS block (MaximumLength, Length, Flags = RTL_USER_PROC_PARAMS_NORMALIZED). */
uint64_t void_peb64(void) {
    if (!g_peb) {
        g_peb = void_vm64_alloc(PEB64_SIZE, 0, VOID64_PROT_READ | VOID64_PROT_WRITE);
        uint64_t pp = g_peb ? void_vm64_alloc(0x1000, 0, VOID64_PROT_READ | VOID64_PROT_WRITE) : 0;
        if (pp) { put32(pp, 0x440); put32(pp + 4, 0x440); put32(pp + 8, 1); put64(g_peb + 0x20, pp); }
    }
    return g_peb;
}

void_thread64_t *void_thread64_create(uint64_t stack_size, uint32_t tid) {
    uint64_t peb = void_peb64();
    if (!peb || stack_size < 0x10000) return NULL;
    void_thread64_t *t = (void_thread64_t *)calloc(1, sizeof *t);
    if (!t) return NULL;
#ifdef _MSC_VER
    t->cpu = (CPU *)_aligned_malloc(sizeof(CPU), 64);
#else
    if (posix_memalign((void **)&t->cpu, 64, sizeof(CPU))) t->cpu = NULL;
#endif
    int rw = VOID64_PROT_READ | VOID64_PROT_WRITE;
    t->stack_size = (stack_size + VOID64_PAGE - 1) & ~(VOID64_PAGE - 1);
    t->teb = void_vm64_alloc(TEB64_SIZE, 0, rw);
    t->stack_alloc = void_vm64_alloc(t->stack_size, 0, rw);
    if (!t->cpu || !t->teb || !t->stack_alloc) { void_thread64_destroy(t); return NULL; }
    t->tid = tid;
    t->stack_limit = t->stack_alloc;
    t->stack_base = t->stack_alloc + t->stack_size;

    put64(t->teb + TEB64_STACK_BASE, t->stack_base);
    put64(t->teb + TEB64_STACK_LIMIT, t->stack_limit);
    put64(t->teb + TEB64_SELF, t->teb);
    put64(t->teb + TEB64_PID, g_pid);
    put64(t->teb + TEB64_TID, tid);
    put64(t->teb + TEB64_PEB, peb);
    put64(t->teb + TEB64_DEALLOC_STACK, t->stack_alloc);
    put32(t->teb + TEB64_LAST_ERROR, 0);

    if (g_ntls) {                               /* this thread's copy of every image's TLS template */
        t->tls_array = void_heap64_alloc(8ull * g_ntls, 1);
        if (!t->tls_array) { void_thread64_destroy(t); return NULL; }
        for (unsigned i = 0; i < g_ntls; i++) {
            uint64_t raw = g_tls[i].end - g_tls[i].start, blk = void_heap64_alloc(raw + g_tls[i].zero + 16, 1);
            if (!blk) { void_thread64_destroy(t); return NULL; }
            if (raw) memcpy(recomp_guest_base + blk, recomp_guest_base + g_tls[i].start, (size_t)raw);
            put64(t->tls_array + 8ull * i, blk);
        }
        put64(t->teb + TEB64_TLS_POINTER, t->tls_array);
    }

    CPU *c = t->cpu;
    memset(c, 0, sizeof *c);
    c->mxcsr = 0x1F80;                          /* all SSE exceptions masked, round to nearest */
    fpu_init(c);
    /* As at a function entry: rsp+8 is 16-byte aligned (the return address sits at rsp), with the caller's 32 bytes
     * of shadow space above it. */
    c->rsp = t->stack_base - 64 - 8;
    return t;
}

void void_thread64_destroy(void_thread64_t *t) {
    if (!t) return;
    if (g_current == t) { g_current = NULL; recomp_gs_base = NULL; }
    if (t->tls_array) {
        for (unsigned i = 0; i < g_ntls; i++) {
            uint64_t blk = rd64g(t->tls_array + 8ull * i);
            if (blk) void_heap64_free(blk);
        }
        void_heap64_free(t->tls_array);
    }
    if (t->teb) void_vm64_free(t->teb);
    if (t->stack_alloc) void_vm64_free(t->stack_alloc);
    if (t->cpu) void_dispatch64_thread_end(t->cpu);
#ifdef _MSC_VER
    _aligned_free(t->cpu);
#else
    free(t->cpu);
#endif
    free(t);
}

void void_thread64_enter(void_thread64_t *t) {
    g_current = t;
    recomp_gs_base = recomp_guest_base + t->teb;
}

void_thread64_t *void_thread64_current(void) { return g_current; }
