/* Guest memory of the 64-bit host: one large reserved window, committed in pages on demand. The lifted code reaches
 * guest address `va` as recomp_guest_base + va, so a guest pointer is the same 64-bit number the guest holds. */
#include "host64.h"
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

uint8_t *recomp_guest_base;
static uint64_t g_size;
static uint64_t g_arena_lo, g_arena_hi;
static uint8_t *g_pages;             /* one bit per page: committed */

static void mark(uint64_t va, uint64_t size, int on) {
    for (uint64_t p = va / VOID64_PAGE, e = (va + size) / VOID64_PAGE; p < e; p++) {
        if (on) g_pages[p >> 3] |= (uint8_t)(1u << (p & 7)); else g_pages[p >> 3] &= (uint8_t)~(1u << (p & 7));
    }
}

typedef struct { uint64_t base, size; } region_t;
static region_t *g_regions;          /* allocations in the arena, sorted by base */
static size_t g_nregions, g_cap;

#define ROUND(x) (((x) + VOID64_PAGE - 1) & ~(VOID64_PAGE - 1))

#ifdef _WIN32
static DWORD win_prot(int p) {
    if (p & VOID64_PROT_EXEC) return (p & VOID64_PROT_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    if (p & VOID64_PROT_WRITE) return PAGE_READWRITE;
    if (p & VOID64_PROT_READ) return PAGE_READONLY;
    return PAGE_NOACCESS;
}
#else
static int posix_prot(int p) {
    return ((p & VOID64_PROT_READ) ? PROT_READ : 0) | ((p & VOID64_PROT_WRITE) ? PROT_WRITE : 0) |
           ((p & VOID64_PROT_EXEC) ? PROT_EXEC : 0);
}
#endif

int void_guest64_reserve(uint64_t size) {
    if (recomp_guest_base || !size) return -1;
    size = ROUND(size);
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
#else
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) p = NULL;
#endif
    if (!p) return -1;
    g_pages = (uint8_t *)calloc((size_t)(size / VOID64_PAGE / 8 + 1), 1);
    if (!g_pages) return -1;
    recomp_guest_base = (uint8_t *)p;
    g_size = size;
    g_arena_lo = g_arena_hi = 0;
    return 0;
}

uint64_t void_guest64_size(void) { return g_size; }

void *void_guest64_ptr(uint64_t va, uint64_t len) {
    if (!recomp_guest_base || va >= g_size || len > g_size - va) return NULL;
    return recomp_guest_base + va;
}

void *void_guest64_mapped(uint64_t va, uint64_t len) {
    if (!void_guest64_ptr(va, len ? len : 1)) return NULL;
    uint64_t first = va / VOID64_PAGE, last = (va + (len ? len : 1) - 1) / VOID64_PAGE;
    for (uint64_t p = first; p <= last; p++)
        if (!(g_pages[p >> 3] & (1u << (p & 7)))) return NULL;
    return recomp_guest_base + va;
}

static int in_window(uint64_t va, uint64_t size) {
    return recomp_guest_base && !(va & (VOID64_PAGE - 1)) && size && va < g_size && ROUND(size) <= g_size - va;
}

int void_vm64_commit(uint64_t va, uint64_t size, int prot) {
    if (!in_window(va, size)) return -1;
    size = ROUND(size);
#ifdef _WIN32
    VirtualFree(recomp_guest_base + va, size, MEM_DECOMMIT);   /* committing live pages would keep their contents */
    if (!VirtualAlloc(recomp_guest_base + va, size, MEM_COMMIT, win_prot(prot))) return -1;
    mark(va, size, 1);
    return 0;
#else
    /* A fresh anonymous mapping over the range is zero-filled, which mprotect alone would not give for pages
     * that were committed before. */
    void *p = mmap(recomp_guest_base + va, size, posix_prot(prot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) return -1;
    mark(va, size, 1);
    return 0;
#endif
}

int void_vm64_protect(uint64_t va, uint64_t size, int prot) {
    if (!in_window(va, size)) return -1;
    size = ROUND(size);
#ifdef _WIN32
    DWORD old;
    return VirtualProtect(recomp_guest_base + va, size, win_prot(prot), &old) ? 0 : -1;
#else
    return mprotect(recomp_guest_base + va, size, posix_prot(prot));
#endif
}

int void_vm64_decommit(uint64_t va, uint64_t size) {
    if (!in_window(va, size)) return -1;
    size = ROUND(size);
#ifdef _WIN32
    mark(va, size, 0);
    return VirtualFree(recomp_guest_base + va, size, MEM_DECOMMIT) ? 0 : -1;
#else
    void *p = mmap(recomp_guest_base + va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
                   -1, 0);
    if (p == MAP_FAILED) return -1;
    mark(va, size, 0);
    return 0;
#endif
}

void void_vm64_set_arena(uint64_t lo, uint64_t hi) {
    g_arena_lo = ROUND(lo);
    g_arena_hi = hi & ~(VOID64_PAGE - 1);
    if (g_arena_hi > g_size) g_arena_hi = g_size;
    g_nregions = 0;
}

static size_t first_at_or_after(uint64_t addr) {
    size_t lo = 0, hi = g_nregions;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_regions[m].base < addr) lo = m + 1; else hi = m;
    }
    return lo;
}

uint64_t void_vm64_alloc(uint64_t size, uint64_t align, int prot) {
    if (!size || g_arena_hi <= g_arena_lo) return 0;
    if (align < VOID64_PAGE) align = VOID64_PAGE;
    if (align & (align - 1)) return 0;
    size = ROUND(size);
    uint64_t cur = g_arena_lo, base = 0;
    size_t slot = 0;
    for (size_t i = 0;; i++) {            /* first fit: the gap before region i, or after the last one */
        uint64_t start = (cur + align - 1) & ~(align - 1);
        uint64_t limit = i < g_nregions ? g_regions[i].base : g_arena_hi;
        if (start >= cur && start <= limit && limit - start >= size) { base = start; slot = i; break; }
        if (i >= g_nregions) return 0;
        cur = g_regions[i].base + g_regions[i].size;
    }
    if (void_vm64_commit(base, size, prot)) return 0;
    if (g_nregions == g_cap) {
        size_t ncap = g_cap ? g_cap * 2 : 256;
        region_t *r = (region_t *)realloc(g_regions, ncap * sizeof *r);
        if (!r) { void_vm64_decommit(base, size); return 0; }
        g_regions = r;
        g_cap = ncap;
    }
    memmove(&g_regions[slot + 1], &g_regions[slot], (g_nregions - slot) * sizeof *g_regions);
    g_regions[slot].base = base;
    g_regions[slot].size = size;
    g_nregions++;
    return base;
}

int void_vm64_free(uint64_t va) {
    size_t i = first_at_or_after(va);
    if (i >= g_nregions || g_regions[i].base != va) return -1;
    void_vm64_decommit(va, g_regions[i].size);
    memmove(&g_regions[i], &g_regions[i + 1], (g_nregions - i - 1) * sizeof *g_regions);
    g_nregions--;
    return 0;
}

int void_vm64_region(uint64_t va, uint64_t *base, uint64_t *size) {
    size_t i = first_at_or_after(va);
    if (i < g_nregions && g_regions[i].base == va) { *base = va; *size = g_regions[i].size; return 0; }
    if (i == 0) return -1;
    i--;
    if (va >= g_regions[i].base + g_regions[i].size) return -1;
    *base = g_regions[i].base; *size = g_regions[i].size;
    return 0;
}

uint64_t void_vm64_size(uint64_t va) {
    size_t i = first_at_or_after(va);
    return i < g_nregions && g_regions[i].base == va ? g_regions[i].size : 0;
}
