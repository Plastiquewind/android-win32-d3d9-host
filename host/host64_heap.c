/* Guest heap of the 64-bit host: power-of-two size classes recycled from 1 MiB chunks, large blocks straight from the
 * arena. Every block has a 16-byte header {class or 0 for a large block, usable size}. */
#include "host64.h"
#include <string.h>

#define HDR 16u
#define MIN_CLASS 5              /* 32-byte payloads */
#define MAX_CLASS 17             /* 128 KiB */
#define CHUNK (1ull << 20)

static uint64_t g_free[MAX_CLASS + 1];     /* head of each class's free list (guest address of the header) */
static uint64_t g_chunk, g_chunk_end;
static uint64_t g_chunks[4096];            /* every chunk's base, to tell a heap pointer from any other number */
static unsigned g_nchunks;

static uint64_t rd(uint64_t va) { uint64_t v; memcpy(&v, recomp_guest_base + va, 8); return v; }
static void wr(uint64_t va, uint64_t v) { memcpy(recomp_guest_base + va, &v, 8); }

uint64_t void_heap64_alloc(uint64_t size, int zero) {
    if (size > (1ull << 40)) return 0;
    unsigned cls = MIN_CLASS;
    while (cls <= MAX_CLASS && (1ull << cls) < size) cls++;
    uint64_t hdr, usable;
    if (cls > MAX_CLASS) {                                     /* large: its own arena block */
        uint64_t total = (size + HDR + VOID64_PAGE - 1) & ~(VOID64_PAGE - 1);
        hdr = void_vm64_alloc(total, 0, VOID64_PROT_READ | VOID64_PROT_WRITE);
        if (!hdr) return 0;
        usable = total - HDR;
        wr(hdr, 0); wr(hdr + 8, usable);
        return hdr + HDR;                                      /* fresh pages are zero */
    }
    usable = 1ull << cls;
    if (g_free[cls]) {
        hdr = g_free[cls];
        g_free[cls] = rd(hdr + HDR);                           /* next link lives in the payload */
    } else {
        uint64_t need = HDR + usable;
        if (g_chunk + need > g_chunk_end) {
            uint64_t c = void_vm64_alloc(CHUNK, 0, VOID64_PROT_READ | VOID64_PROT_WRITE);
            if (!c) return 0;
            if (g_nchunks == sizeof g_chunks / sizeof *g_chunks) { void_vm64_free(c); return 0; }
            g_chunks[g_nchunks++] = c;
            g_chunk = c; g_chunk_end = c + CHUNK;              /* the tail of the old chunk is abandoned */
        }
        hdr = g_chunk; g_chunk += need;
        wr(hdr, cls); wr(hdr + 8, usable);
    }
    if (zero) memset(recomp_guest_base + hdr + HDR, 0, (size_t)usable);
    return hdr + HDR;
}

/* A pointer is the game's own bug as often as not: never read memory before knowing it belongs to the heap. */
static int valid(uint64_t va) {
    if (va < HDR || va >= void_guest64_size()) return 0;
    for (unsigned i = 0; i < g_nchunks; i++)
        if (va - HDR >= g_chunks[i] && va < g_chunks[i] + CHUNK) {
            uint64_t cls = rd(va - HDR);
            return cls >= MIN_CLASS && cls <= MAX_CLASS && ((va - HDR - g_chunks[i]) & 15) == 0;
        }
    return void_vm64_size(va - HDR) && rd(va - HDR) == 0;              /* a large block's base */
}

int void_heap64_free(uint64_t va) {
    if (!va) return 0;
    if (!valid(va)) return -1;
    uint64_t hdr = va - HDR, cls = rd(hdr);
    if (cls == 0) return void_vm64_free(hdr);
    wr(va, g_free[cls]);
    g_free[cls] = hdr;
    return 0;
}

uint64_t void_heap64_size(uint64_t va) { return valid(va) ? rd(va - HDR + 8) : 0; }

uint64_t void_heap64_realloc(uint64_t va, uint64_t size, int zero) {
    if (!va) return void_heap64_alloc(size, zero);
    uint64_t old = void_heap64_size(va);
    if (!old) return 0;
    if (size <= old && size > old / 2) return va;              /* same class or a modest shrink: keep the block */
    uint64_t n = void_heap64_alloc(size, 0);
    if (!n) return 0;
    uint64_t keep = old < size ? old : size;
    memcpy(recomp_guest_base + n, recomp_guest_base + va, (size_t)keep);
    if (zero && size > keep) memset(recomp_guest_base + n + keep, 0, (size_t)(size - keep));
    void_heap64_free(va);
    return n;
}
