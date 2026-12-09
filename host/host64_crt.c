/* The small part of the Universal CRT, the VC runtime and OpenMP that the lifted images import from DLLs (the rest of
 * their C runtime is linked into the images themselves): start-up tables, atexit, errno, a few secure string
 * functions, qsort_s, memory block functions and OpenMP locks. C++ exception handling and RTTI entry points are
 * present only to stop with a clear message until the host implements them. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)
#define EINVAL_ 22
#define ERANGE_ 34

static uint64_t crt_rd64(uint64_t va) { uint64_t v = 0; const void *p = void_guest64_mapped(va, 8); if (p) memcpy(&v, p, 8); return v; }
static void crt_wr64(uint64_t va, uint64_t v) { void *p = void_guest64_mapped(va, 8); if (p) memcpy(p, &v, 8); }

/* ---- start-up and exit tables ---- */
static void crt_initterm(CPU *c) {                 /* void _initterm(void (**first)(void), void (**last)(void)) */
    for (uint64_t p = A0(c); p < A1(c); p += 8) {
        uint64_t fn = crt_rd64(p);
        if (fn) void_call_guest64(c, fn, NULL, 0, 0);
    }
}
static void crt_initterm_e(CPU *c) {               /* int _initterm_e(int (**first)(void), int (**last)(void)) */
    for (uint64_t p = A0(c); p < A1(c); p += 8) {
        uint64_t fn = crt_rd64(p);
        if (!fn) continue;
        uint64_t r = void_call_guest64(c, fn, NULL, 0, 0);
        if ((uint32_t)r) { c->rax = (uint32_t)r; return; }
    }
    c->rax = 0;
}

/* _onexit_table_t is { first, last, end } pointers to an array of function pointers. */
static void crt_initialize_onexit_table(CPU *c) {
    if (!A0(c)) { c->rax = (uint32_t)-1; return; }
    crt_wr64(A0(c), 0); crt_wr64(A0(c) + 8, 0); crt_wr64(A0(c) + 16, 0);
    c->rax = 0;
}
static int onexit_add(uint64_t table, uint64_t fn) {
    uint64_t first = crt_rd64(table), last = crt_rd64(table + 8), end = crt_rd64(table + 16);
    if (last == end) {
        uint64_t n = (last - first) / 8, ncap = n ? n * 2 : 32;
        uint64_t arr = void_heap64_alloc(ncap * 8, 1);
        if (!arr) return -1;
        if (n) memcpy(recomp_guest_base + arr, recomp_guest_base + first, (size_t)(n * 8));
        if (first) void_heap64_free(first);
        first = arr; last = arr + n * 8; end = arr + ncap * 8;
        crt_wr64(table, first); crt_wr64(table + 16, end);
    }
    crt_wr64(last, fn);
    crt_wr64(table + 8, last + 8);
    return 0;
}
static void crt_register_onexit_function(CPU *c) { c->rax = onexit_add(A0(c), A1(c)) ? (uint32_t)-1 : 0; }
static void run_onexit(CPU *c, uint64_t table) {
    uint64_t first = crt_rd64(table), last = crt_rd64(table + 8);
    crt_wr64(table, 0); crt_wr64(table + 8, 0); crt_wr64(table + 16, 0);
    for (uint64_t p = last; p > first;) {         /* last registered runs first */
        p -= 8;
        uint64_t fn = crt_rd64(p);
        if (fn) void_call_guest64(c, fn, NULL, 0, 0);
    }
    if (first) void_heap64_free(first);
}
static void crt_execute_onexit_table(CPU *c) { run_onexit(c, A0(c)); c->rax = 0; }
static uint64_t g_atexit_table;                    /* the process-wide table behind _crt_atexit and _cexit */
static uint64_t atexit_table(void) {
    if (!g_atexit_table) g_atexit_table = void_heap64_alloc(24, 1);
    return g_atexit_table;
}
static void crt_crt_atexit(CPU *c) { c->rax = onexit_add(atexit_table(), A0(c)) ? (uint32_t)-1 : 0; }
static void crt_cexit(CPU *c) { run_onexit(c, atexit_table()); }
static void crt_zero(CPU *c) { c->rax = 0; }       /* _configure_narrow_argv, _initialize_narrow_environment */

/* errno lives in the thread's TEB (a spare dword at 0x1F00). */
static void crt_errno(CPU *c) { c->rax = rd_gs64(TEB64_SELF) + 0x1F00; }

static void crt_invalid_parameter(CPU *c) { (void)c; }
static void crt_invalid_parameter_noreturn(CPU *c) { (void)c; void_host64_fatal("an invalid parameter reached the C runtime"); }

/* ---- secure string copies (C11 Annex K): errno-style return values ---- */
static void crt_strncpy_s(CPU *c) {                /* errno_t strncpy_s(char *dst, size_t dstsz, const char *src, size_t count) */
    uint64_t dst = A0(c), dstsz = A1(c), src = A2(c), count = A3(c);
    char *d = dstsz ? (char *)void_guest64_mapped(dst, dstsz) : NULL;
    if (!d || !dstsz) { c->rax = EINVAL_; return; }
    if (!src) { d[0] = 0; c->rax = EINVAL_; return; }
    uint64_t i = 0;
    for (; i < dstsz; i++) {
        if (i == count) { d[i] = 0; c->rax = 0; return; }        /* _TRUNCATE (-1) is a huge count: never reached first */
        const char *p = (const char *)void_guest64_mapped(src + i, 1);
        if (!p) { d[0] = 0; c->rax = EINVAL_; return; }
        d[i] = *p;
        if (!*p) { c->rax = 0; return; }
    }
    if (count == (uint64_t)-1) { d[dstsz - 1] = 0; c->rax = 80; return; }   /* STRUNCATE */
    d[0] = 0;
    c->rax = ERANGE_;
}
static void crt_wcsncpy_s(CPU *c) {
    uint64_t dst = A0(c), dstsz = A1(c), src = A2(c), count = A3(c);
    uint16_t *d = dstsz ? (uint16_t *)void_guest64_mapped(dst, 2 * dstsz) : NULL;
    if (!d || !dstsz) { c->rax = EINVAL_; return; }
    if (!src) { d[0] = 0; c->rax = EINVAL_; return; }
    uint64_t i = 0;
    for (; i < dstsz; i++) {
        if (i == count) { d[i] = 0; c->rax = 0; return; }
        const uint16_t *p = (const uint16_t *)void_guest64_mapped(src + 2 * i, 2);
        if (!p) { d[0] = 0; c->rax = EINVAL_; return; }
        d[i] = *p;
        if (!*p) { c->rax = 0; return; }
    }
    if (count == (uint64_t)-1) { d[dstsz - 1] = 0; c->rax = 80; return; }
    d[0] = 0;
    c->rax = ERANGE_;
}

/* ---- qsort_s(base, num, size, compare(context, a, b), context): heap sort in guest memory ---- */
typedef struct { CPU *c; uint8_t *base; uint64_t base_va, size, cmp, ctx; } sortctx_t;
static int sort_cmp(sortctx_t *s, uint64_t i, uint64_t j) {
    uint64_t args[3] = { s->ctx, s->base_va + i * s->size, s->base_va + j * s->size };
    return (int32_t)void_call_guest64(s->c, s->cmp, args, 3, 0);
}
static void sort_swap(sortctx_t *s, uint64_t i, uint64_t j) {
    uint8_t *a = s->base + i * s->size, *b = s->base + j * s->size;
    for (uint64_t k = 0; k < s->size; k++) { uint8_t t = a[k]; a[k] = b[k]; b[k] = t; }
}
static void sort_sift(sortctx_t *s, uint64_t root, uint64_t n) {
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && sort_cmp(s, child, child + 1) < 0) child++;
        if (sort_cmp(s, root, child) >= 0) return;
        sort_swap(s, root, child);
        root = child;
    }
}
static void crt_qsort_s(CPU *c) {
    uint64_t base = A0(c), num = A1(c), size = A2(c), cmp = A3(c);
    uint64_t ctx = crt_rd64(c->rsp + 0x28);
    if (num < 2) return;
    if (!size || !cmp || !void_guest64_mapped(base, num * size)) return;
    sortctx_t s = { c, (uint8_t *)void_guest64_mapped(base, num * size), base, size, cmp, ctx };
    for (uint64_t i = num / 2; i-- > 0;) sort_sift(&s, i, num);
    for (uint64_t end = num; end-- > 1;) { sort_swap(&s, 0, end); sort_sift(&s, 0, end); }
}

/* ---- memory block functions (the lifted code calls these through the VC runtime) ---- */
static void crt_memcpy(CPU *c) {
    uint64_t d = A0(c), s = A1(c), n = A2(c);
    if (n) {
        void *dp = void_guest64_mapped(d, n), *sp = void_guest64_mapped(s, n);
        if (!dp || !sp) { void_host64_fatal("memcpy/memmove on an unmapped guest range"); return; }
        memmove(dp, sp, (size_t)n);
    }
    c->rax = d;
}
static void crt_memset(CPU *c) {
    uint64_t d = A0(c), n = A2(c);
    if (n) {
        void *dp = void_guest64_mapped(d, n);
        if (!dp) { void_host64_fatal("memset on an unmapped guest range"); return; }
        memset(dp, (int)(uint8_t)A1(c), (size_t)n);
    }
    c->rax = d;
}
static void crt_memcmp(CPU *c) {
    uint64_t n = A2(c);
    int r = 0;
    if (n) {
        const void *a = void_guest64_mapped(A0(c), n), *b = void_guest64_mapped(A1(c), n);
        if (!a || !b) { void_host64_fatal("memcmp on an unmapped guest range"); return; }
        r = memcmp(a, b, (size_t)n);
    }
    c->rax = (uint32_t)(int32_t)(r < 0 ? -1 : r > 0 ? 1 : 0);
}
static void crt_free(CPU *c) { if (A0(c)) void_heap64_free(A0(c)); }

/* ---- C++ runtime entry points the host cannot serve yet ---- */
static void crt_unsupported_seh(CPU *c) { (void)c; void_host64_fatal("structured exception handling reached __C_specific_handler (not implemented)"); }
static void crt_unsupported_cxx(CPU *c) { (void)c; void_host64_fatal("C++ exception handling reached __CxxFrameHandler3 (not implemented)"); }
/* ---- RTTI (MSVC x64 layout): a vtable's slot -1 holds the CompleteObjectLocator; its image-relative fields lead to the
 * type descriptor and the class hierarchy (every base with its displacement). dynamic_cast finds the target among them. */
static uint32_t crt_rd32(uint64_t va) { uint32_t v = 0; const void *p = void_guest64_mapped(va, 4); if (p) memcpy(&v, p, 4); return v; }
static int crt_same_type(uint64_t a, uint64_t b) {         /* type descriptors: the same address, or the same decorated name */
    if (a == b) return 1;
    const char *x = (const char *)void_guest64_mapped(a + 16, 1), *y = (const char *)void_guest64_mapped(b + 16, 1);
    return x && y && !strcmp(x, y);
}
typedef struct { uint64_t base, complete, chd, bca; uint32_t nbases; } rtti_t;
static int rtti_of(uint64_t subobject, rtti_t *r) {        /* the complete object a subobject belongs to */
    uint64_t vfptr = crt_rd64(subobject);
    uint64_t col = vfptr >= 8 ? crt_rd64(vfptr - 8) : 0;
    if (!col || crt_rd32(col) != 1) return 0;               /* signature 1: the 64-bit locator */
    r->base = col - crt_rd32(col + 20);
    uint32_t cd = crt_rd32(col + 8);
    r->complete = subobject - crt_rd32(col + 4);
    if (cd) r->complete += (int64_t)(int32_t)crt_rd32(subobject - cd);
    r->chd = r->base + crt_rd32(col + 16);
    r->nbases = crt_rd32(r->chd + 8);
    r->bca = r->base + crt_rd32(r->chd + 12);
    return r->nbases > 0 && r->nbases < 4096;
}
static uint64_t rtti_base_address(const rtti_t *r, uint64_t bcd) {
    int32_t mdisp = (int32_t)crt_rd32(bcd + 8), pdisp = (int32_t)crt_rd32(bcd + 12), vdisp = (int32_t)crt_rd32(bcd + 16);
    uint64_t a = r->complete + (int64_t)mdisp;
    if (pdisp >= 0) {                                       /* a virtual base: its offset is in the vbtable */
        uint64_t vbt = crt_rd64(r->complete + (uint64_t)pdisp);
        a = r->complete + (uint64_t)pdisp + (int64_t)(int32_t)crt_rd32(vbt + (uint64_t)(int64_t)vdisp);
    }
    return a;
}
static void crt_RTDynamicCast(CPU *c) {                    /* inptr, VfDelta, SrcType, TargetType, isReference */
    uint64_t in = A0(c), target = A3(c);
    uint32_t is_ref = (uint32_t)((const uint64_t *)void_guest64_mapped(c->rsp + 8 + 32, 8) ? *(const uint64_t *)void_guest64_mapped(c->rsp + 8 + 32, 8) : 0);
    rtti_t r;
    if (!in) { c->rax = 0; return; }
    if (!rtti_of(in + (uint64_t)(int64_t)(int32_t)A1(c), &r)) { c->rax = 0; return; }
    uint64_t found = 0; int count = 0;
    for (uint32_t i = 0; i < r.nbases; i++) {
        uint64_t bcd = r.base + crt_rd32(r.bca + 4ull * i);
        if (!crt_same_type(r.base + crt_rd32(bcd), target)) continue;
        if (crt_rd32(bcd + 20) & 0x4) continue;             /* private or protected: not reachable */
        found = rtti_base_address(&r, bcd);
        count++;
    }
    if (count != 1) {                                       /* none, or ambiguous */
        if (is_ref) void_host64_fatal("dynamic_cast to a reference failed (std::bad_cast is not implemented)");
        c->rax = 0;
        return;
    }
    if (getenv("HOST64_TRACE_RTTI")) fprintf(stderr, "[rtti] cast %llx vfdelta %d src %llx tgt %llx(%s) complete %llx -> %llx\n", (unsigned long long)in, (int)A1(c), (unsigned long long)A2(c), (unsigned long long)target, (const char *)void_guest64_mapped(target + 16, 1), (unsigned long long)r.complete, (unsigned long long)found);
    c->rax = found;
}
static void crt_RTCastToVoid(CPU *c) {                     /* dynamic_cast<void*>: the complete object */
    rtti_t r;
    c->rax = A0(c) && rtti_of(A0(c), &r) ? r.complete : 0;
}
static void crt_RTtypeid(CPU *c) {                         /* typeid(*p): the complete object's type descriptor */
    rtti_t r;
    uint64_t vfptr = A0(c) ? crt_rd64(A0(c)) : 0, col = vfptr >= 8 ? crt_rd64(vfptr - 8) : 0;
    if (!col || !rtti_of(A0(c), &r)) { void_host64_fatal("typeid of a null or non-polymorphic pointer (std::bad_typeid is not implemented)"); return; }
    c->rax = r.base + crt_rd32(col + 12);
}
static void crt_terminate(CPU *c) { (void)c; void_host64_fatal("std::terminate called"); }
static void crt_purecall(CPU *c) { (void)c; void_host64_fatal("pure virtual function called"); }
static void crt_nop(CPU *c) { (void)c; }

/* ---- OpenMP locks: a flag word, changed only by these shims (under the host lock); a held lock is waited for ---- */
static int omp_free(void *a) { return crt_rd64(*(uint64_t *)a) == 0; }
static void omp_init_lock(CPU *c) { crt_wr64(A0(c), 0); }
static void omp_set_lock(CPU *c) {
    uint64_t a = A0(c), key = a;
    if (!omp_free(&a)) void_sched64_wait_keys(omp_free, &a, UINT64_MAX, &key, 1);
    crt_wr64(a, 1);
}
static void omp_unset_lock(CPU *c) { crt_wr64(A0(c), 0); void_sched64_notify_key(A0(c)); }
static void omp_test_lock(CPU *c) { if (crt_rd64(A0(c))) { c->rax = 0; return; } crt_wr64(A0(c), 1); c->rax = 1; }
/* The one unnamed OpenMP critical section: recursive, held by a thread id. */
static uint32_t g_omp_owner, g_omp_depth;
static int omp_crit_free(void *a) { (void)a; return !g_omp_owner; }
static void omp_enter_critsect(CPU *c) {
    (void)c;
    uint32_t me = void_thread64_current() ? void_thread64_current()->tid : 1;
    if (g_omp_owner == me) { g_omp_depth++; return; }
    uint64_t key = (uint64_t)(uintptr_t)&g_omp_owner;
    if (g_omp_owner) void_sched64_wait_keys(omp_crit_free, NULL, UINT64_MAX, &key, 1);
    g_omp_owner = me; g_omp_depth = 1;
}
static void omp_leave_critsect(CPU *c) {
    (void)c;
    if (g_omp_depth && !--g_omp_depth) { g_omp_owner = 0; void_sched64_notify_key((uint64_t)(uintptr_t)&g_omp_owner); }
}

void void_crt64_register(void) {
    static const char *const rt = "api-ms-win-crt-runtime-l1-1-0.dll";
    static const struct { const char *dll, *name; void_shim64_fn fn; } t[] = {
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_initterm", crt_initterm},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_initterm_e", crt_initterm_e},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_onexit_table", crt_initialize_onexit_table},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_register_onexit_function", crt_register_onexit_function},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_execute_onexit_table", crt_execute_onexit_table},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_crt_atexit", crt_crt_atexit},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_cexit", crt_cexit},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_configure_narrow_argv", crt_zero},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_narrow_environment", crt_zero},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_errno", crt_errno},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_invalid_parameter_noinfo", crt_invalid_parameter},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_invalid_parameter_noinfo_noreturn", crt_invalid_parameter_noreturn},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_seh_filter_dll", crt_zero},
        {"api-ms-win-crt-string-l1-1-0.dll", "strncpy_s", crt_strncpy_s},
        {"api-ms-win-crt-string-l1-1-0.dll", "wcsncpy_s", crt_wcsncpy_s},
        {"api-ms-win-crt-utility-l1-1-0.dll", "qsort_s", crt_qsort_s},
        {"api-ms-win-crt-heap-l1-1-0.dll", "free", crt_free},
        {"vcruntime140.dll", "memcpy", crt_memcpy}, {"vcruntime140.dll", "memmove", crt_memcpy},
        {"vcruntime140.dll", "memset", crt_memset}, {"vcruntime140.dll", "memcmp", crt_memcmp},
        {"vcruntime140.dll", "__C_specific_handler", crt_unsupported_seh},
        {"vcruntime140.dll", "__CxxFrameHandler3", crt_unsupported_cxx},
        {"vcruntime140.dll", "__RTDynamicCast", crt_RTDynamicCast}, {"vcruntime140.dll", "__RTCastToVoid", crt_RTCastToVoid},
        {"vcruntime140.dll", "__RTtypeid", crt_RTtypeid},
        {"vcruntime140.dll", "__std_terminate", crt_terminate},
        {"vcruntime140.dll", "__std_type_info_destroy_list", crt_nop},
        {"vcruntime140.dll", "_purecall", crt_purecall},
        {"vcomp140.dll", "omp_init_lock", omp_init_lock}, {"vcomp140.dll", "omp_destroy_lock", omp_unset_lock},
        {"vcomp140.dll", "omp_set_lock", omp_set_lock}, {"vcomp140.dll", "omp_unset_lock", omp_unset_lock},
        {"vcomp140.dll", "omp_test_lock", omp_test_lock},
        {"vcomp140.dll", "_vcomp_enter_critsect", omp_enter_critsect}, {"vcomp140.dll", "_vcomp_leave_critsect", omp_leave_critsect},
    };
    (void)rt;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register(t[i].dll, t[i].name, t[i].fn);
}
