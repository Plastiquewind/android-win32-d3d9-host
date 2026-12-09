/* cpuid as the 64-bit host answers it: a fixed, conservative x86-64 CPU (SSE through SSE3, no SSSE3/SSE4/AVX, no
 * XSAVE), so guest code takes its baseline paths whatever the Android device is. The lifter's cpu64.h models exactly
 * these instructions; offering more would send the game into code paths that were never needed. */
#include "host64.h"

void do_cpuid(CPU *c) {
    uint32_t leaf = (uint32_t)c->rax, a = 0, b = 0, cx = 0, d = 0;
    switch (leaf) {
    case 0:                                   /* highest basic leaf and the vendor string "GenuineIntel" */
        a = 1; b = 0x756E6547; d = 0x49656E69; cx = 0x6C65746E;
        break;
    case 1:
        a = 0x000206A7;                       /* family 6 */
        b = 0x00010800;                       /* one logical processor, CLFLUSH line size 64 */
        cx = (1u << 0) | (1u << 13);          /* SSE3, CMPXCHG16B */
        d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;                                /* FPU, TSC, CX8, CMOV, MMX, FXSR, SSE, SSE2 */
    case 0x80000000u:
        a = 0x80000001u;
        break;
    case 0x80000001u:
        cx = 1u << 0;                         /* LAHF/SAHF in 64-bit mode */
        d = (1u << 11) | (1u << 20) | (1u << 29);   /* SYSCALL, NX, long mode */
        break;
    default:
        break;
    }
    c->rax = a; c->rbx = b; c->rcx = cx; c->rdx = d;
}
