/* Host-side fixture for the 64-bit host core: guest memory, dispatch, imports and host-to-guest calls.
 * Builds with any C compiler on x86-64 or ARM64 (see test_host64_core.py); needs cpu64.h on the include path. */
#define RECOMP_TLS _Thread_local
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_dispatch.c"
#include "../host/host64_teb.c"
#include "../host/host64_heap.c"
#include <setjmp.h>
#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static jmp_buf jb;
static char last_msg[512];
static void on_fatal(const char *m) { snprintf(last_msg, sizeof last_msg, "%s", m); longjmp(jb, 1); }

/* A "lifted" function at 0x1000: rax = rcx + rdx, then calls the import at sentinel 0 with rcx = rax. */
#define IMP_BASE 0xE5E30000ull
static void L_1000(CPU *c) {
    c->rax = c->rcx + c->rdx;
    c->rcx = c->rax;
    c->rsp -= 8;                                   /* push64 of the return address, as the lifter emits */
    memcpy(recomp_guest_base + c->rsp, &(uint64_t){0x1010}, 8);
    dispatch(c, IMP_BASE);
    c->rsp += 8;                                   /* ret */
}
static void L_2000(CPU *c) { c->rax = c->r9 + 1; c->rsp += 0; }   /* a leaf that returns r9 + 1 */
static void L_3000(CPU *c) { dispatch(c, IMP_BASE + 8); }          /* reaches the unimplemented import */
static const void_entry64_t table[] = { {0x1000, L_1000}, {0x2000, L_2000}, {0x3000, L_3000} };
static const void_import64_t imports[] = { {0, "KERNEL32.dll", "Double"}, {8, "kernel32.dll", "Nope"} };

static uint64_t seen_arg;
static void shim_double(CPU *c) { seen_arg = c->rcx; c->rax = c->rcx * 2; }

int main(void) {
    void_host64_set_fatal(on_fatal);

    /* window and arena */
    CHECK(void_guest64_reserve(1ull << 30) == 0);
    CHECK(void_guest64_reserve(1ull << 30) != 0);
    CHECK(void_guest64_ptr(0, 8) == recomp_guest_base);
    CHECK(void_guest64_ptr((1ull << 30) - 8, 8) != NULL);
    CHECK(void_guest64_ptr((1ull << 30) - 7, 8) == NULL);
    CHECK(void_vm64_commit(0, 0x10000, VOID64_PROT_READ | VOID64_PROT_WRITE) == 0);
    memcpy(recomp_guest_base + 0x100, "abc", 4);
    CHECK(void_vm64_commit(0, 0x10000, VOID64_PROT_READ | VOID64_PROT_WRITE) == 0);      /* recommit zeroes */
    CHECK(recomp_guest_base[0x100] == 0);
    CHECK(void_vm64_commit(0x123, 0x1000, 3) != 0);                                      /* unaligned */
    void_vm64_set_arena(0x100000, 0x400000);
    uint64_t a = void_vm64_alloc(0x1800, 0, 3), b = void_vm64_alloc(0x1000, 0x10000, 3), d = void_vm64_alloc(0x1000, 0, 3);
    CHECK(a == 0x100000 && void_vm64_size(a) == 0x2000);
    CHECK(b == 0x110000);
    CHECK(d == 0x102000);                                                                /* first fit in the gap */
    CHECK(void_vm64_free(a) == 0 && void_vm64_free(a) != 0);
    CHECK(void_vm64_alloc(0x1000, 0, 3) == 0x100000);
    CHECK(void_vm64_alloc(0x1000000, 0, 3) == 0);                                        /* larger than the arena */
    CHECK(void_vm64_free(0x100001) != 0);
    void_vm64_alloc(0x1000, 0, 3);
    recomp_guest_base[d] = 7;
    CHECK(void_vm64_free(d) == 0);

    /* dispatch, imports, host-to-guest calls */
    CHECK(void_dispatch64_add(table, 3) == 0);
    void_shim64_register("kernel32.dll", "Double", shim_double);
    CHECK(void_hle64_bind(imports, 2, IMP_BASE, 8) == 1);

    CPU c; memset(&c, 0, sizeof c);
    uint64_t stack = void_vm64_alloc(0x10000, 0, 3);
    c.rsp = stack + 0x10000 - 64;
    uint64_t sp0 = c.rsp;
    uint64_t args[2] = { 40, 2 };
    uint64_t r = void_call_guest64(&c, 0x1000, args, 2, 0);
    CHECK(seen_arg == 42);
    CHECK(r == 84);
    CHECK(c.rsp == sp0);                                                                 /* caller state restored */

    uint64_t a5[5] = { 1, 2, 3, 4, 5 };
    CHECK(void_call_guest64(&c, 0x2000, a5, 5, 0) == 5);                                 /* r9 = 4th arg, +1 */
    uint64_t sa; memcpy(&sa, recomp_guest_base, 0);                                      /* silence unused warnings */
    (void)sa;

    if (!setjmp(jb)) { void_call_guest64(&c, 0x3000, args, 0, 0); CHECK(!"unreachable"); }
    CHECK(strstr(last_msg, "unimplemented import kernel32.dll!Nope") || strstr(last_msg, "KERNEL32.dll!Nope") ||
          strstr(last_msg, "!Nope"));
    if (!setjmp(jb)) { dispatch(&c, 0x7777); CHECK(!"unreachable"); }
    CHECK(strstr(last_msg, "0x7777"));
    if (!setjmp(jb)) { recomp_todo(0x1234, "fsin"); CHECK(!"unreachable"); }
    CHECK(strstr(last_msg, "0x1234") && strstr(last_msg, "fsin"));

    /* TEB and thread record */
    void_thread64_t *t = void_thread64_create(0x40000, 77);
    CHECK(t && t->cpu && t->teb && !(t->teb & 0xFFF));
    void_thread64_enter(t);
    CHECK(void_thread64_current() == t);
    CHECK(rd_gs64(TEB64_SELF) == t->teb);
    CHECK(rd_gs64(TEB64_TID) == 77);
    CHECK(rd_gs64(TEB64_PEB) == void_peb64() && void_peb64() != 0);
    CHECK(rd_gs64(TEB64_STACK_BASE) == t->stack_base && rd_gs64(TEB64_STACK_LIMIT) == t->stack_limit);
    CHECK(t->stack_base - t->stack_limit == 0x40000);
    CHECK(((t->cpu->rsp + 8) & 15) == 0 && t->cpu->rsp < t->stack_base && t->cpu->rsp >= t->stack_base - 128);
    CHECK(t->cpu->mxcsr == 0x1F80 && t->cpu->fpu_cw == 0x027F);
    wr_gs32(TEB64_LAST_ERROR, 5);
    CHECK(rd_gs32(TEB64_LAST_ERROR) == 5);
    CHECK(void_call_guest64(t->cpu, 0x2000, a5, 5, 0) == 5);                             /* runs on the new stack */
    uint64_t tebva = t->teb, stva = t->stack_alloc;
    void_thread64_destroy(t);
    CHECK(void_thread64_current() == NULL && recomp_gs_base == NULL);
    CHECK(void_vm64_size(tebva) == 0 && void_vm64_size(stva) == 0);

    printf(failures ? "FAILED %d\n" : "ok\n", failures);
    return failures != 0;
}
