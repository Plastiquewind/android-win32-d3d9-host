/* Fixture for the 64-bit host's heap and first kernel32 shims, called through their import sentinels. */
#define RECOMP_TLS _Thread_local
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_dispatch.c"
#include "../host/host64_teb.c"
#include "../host/host64_heap.c"
#include "../host/host64_kernel32.c"
#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

enum { I_GLE, I_SLE, I_TLSA, I_TLSS, I_TLSG, I_TLSF, I_HA, I_HF, I_HS, I_HR, I_QPC, I_CMDW, I_CMDA, I_IPF, I_EXIT, N };
static const char *names[N] = { "GetLastError", "SetLastError", "TlsAlloc", "TlsSetValue", "TlsGetValue", "TlsFree",
    "HeapAlloc", "HeapFree", "HeapSize", "HeapReAlloc", "QueryPerformanceCounter", "GetCommandLineW",
    "GetCommandLineA", "IsProcessorFeaturePresent", "ExitProcess" };
static void_import64_t imps[N];
#define BASE 0xE5E30000ull

static CPU *cpu;
static uint64_t call(int i, uint64_t a, uint64_t b, uint64_t c3, uint64_t d) {
    uint64_t args[4] = { a, b, c3, d };
    return void_call_guest64(cpu, BASE + 8ull * i, args, 4, 0);
}
static uint32_t exit_code = 0xFFFF;
static void on_exit(uint32_t code) { exit_code = code; }

int main(void) {
    CHECK(void_guest64_reserve(1ull << 32) == 0);
    void_vm64_set_arena(0x10000000, 0xF0000000);
    void_kernel32_64_register();
    for (int i = 0; i < N; i++) { imps[i].slot = 0x1000 + 8 * i; imps[i].dll = "KERNEL32.dll"; imps[i].name = names[i]; }
    CHECK(void_hle64_bind(imps, N, BASE, 8) == 0);                /* every name has a shim; DLL case ignored */
    void_process64_set_exit(on_exit);

    void_thread64_t *t = void_thread64_create(0x100000, 5);
    CHECK(t);
    void_thread64_enter(t);
    cpu = t->cpu;

    call(I_SLE, 1234, 0, 0, 0);
    CHECK(call(I_GLE, 0, 0, 0, 0) == 1234);

    uint64_t s0 = call(I_TLSA, 0, 0, 0, 0), s1 = call(I_TLSA, 0, 0, 0, 0);
    CHECK(s0 == 0 && s1 == 1);
    CHECK(call(I_TLSS, s1, 0xABCDEF0123ull, 0, 0) == 1);
    CHECK(call(I_TLSG, s1, 0, 0, 0) == 0xABCDEF0123ull && call(I_GLE, 0, 0, 0, 0) == 0);
    CHECK(call(I_TLSG, 64, 0, 0, 0) == 0 && call(I_GLE, 0, 0, 0, 0) == 87);
    CHECK(call(I_TLSF, s1, 0, 0, 0) == 1 && call(I_TLSG, s1, 0, 0, 0) == 0);
    CHECK(call(I_TLSF, s1, 0, 0, 0) == 0);                        /* freed twice */
    CHECK(call(I_TLSA, 0, 0, 0, 0) == 1);                         /* lowest free slot is reused */

    uint64_t h = 0x7FFF0001ull;
    uint64_t p = call(I_HA, h, 8, 100, 0);
    CHECK(p && !(p & 15) && call(I_HS, h, 0, p, 0) == 128);
    memset(recomp_guest_base + p, 0xAA, 128);
    CHECK(call(I_HF, h, 0, p, 0) == 1);
    uint64_t q = call(I_HA, h, 8, 100, 0);                        /* recycled and zeroed on request */
    CHECK(q == p && recomp_guest_base[q] == 0 && recomp_guest_base[q + 127] == 0);
    memset(recomp_guest_base + q, 0x5A, 100);
    uint64_t r = call(I_HR, h, 0, q, 5000);                       /* grows to another class, keeps contents */
    CHECK(r && r != q && recomp_guest_base[r] == 0x5A && recomp_guest_base[r + 99] == 0x5A);
    CHECK(call(I_HS, h, 0, r, 0) == 8192);
    uint64_t big = call(I_HA, h, 8, 1 << 20, 0);                  /* a block of its own */
    CHECK(big && call(I_HS, h, 0, big, 0) >= (1 << 20));
    CHECK(call(I_HF, h, 0, big, 0) == 1);
    CHECK(call(I_HF, h, 0, 0, 0) == 1);                           /* freeing NULL is fine */
    CHECK(call(I_HF, h, 0, 0x12345670, 0) == 0 && call(I_GLE, 0, 0, 0, 0) == 87);
    CHECK(call(I_HS, h, 0, 0x12345670, 0) == (uint64_t)-1);

    uint64_t qp = call(I_HA, h, 8, 16, 0);
    CHECK(call(I_QPC, qp, 0, 0, 0) == 1 && *(uint64_t *)(recomp_guest_base + qp) != 0);
    CHECK(call(I_QPC, 0, 0, 0, 0) == 0);

    void_process64_set_command_line("game.exe -x");
    uint64_t w = call(I_CMDW, 0, 0, 0, 0), a = call(I_CMDA, 0, 0, 0, 0);
    CHECK(w && ((uint16_t *)(recomp_guest_base + w))[5] == '.' && ((uint16_t *)(recomp_guest_base + w))[12] == 0);
    CHECK(a && !strcmp((char *)recomp_guest_base + a, "game.exe -x") && call(I_CMDW, 0, 0, 0, 0) == w);
    CHECK(call(I_IPF, 10, 0, 0, 0) == 1 && call(I_IPF, 99, 0, 0, 0) == 0);

    call(I_EXIT, 7, 0, 0, 0);
    CHECK(exit_code == 7);
    printf(failures ? "FAILED %d\n" : "ok\n", failures);
    return failures != 0;
}
