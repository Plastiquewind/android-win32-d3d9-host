/* PE32+ (x86-64) loader of the 64-bit host. It maps an image that tools/pe_rebase.py already moved to its private
 * base (relocations applied, imports untouched) into the guest window at exactly that base, and writes an import
 * sentinel into every IAT slot the lifter listed. The sentinel for import i is base + i * stride; the dispatcher
 * turns a call through it into the registered shim (host64_dispatch.c). The lifted code was generated for that
 * base, so a mismatch is an error, not something to fix up here. */
#include "host64.h"
#include <string.h>

static uint16_t r16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t r64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

#define ERR(m) do { if (err) *err = (m); return -1; } while (0)
#define PROT_RW (VOID64_PROT_READ | VOID64_PROT_WRITE)

static int in_file(size_t size, uint64_t off, uint64_t len) { return off <= size && len <= size - off; }

/* Index of the import whose IAT slot is `slot`, or -1. The generated table is sorted by slot. */
static long find_slot(const void_import64_t *imp, uint32_t n, uint64_t slot) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (imp[m].slot < slot) lo = m + 1; else hi = m;
    }
    return lo < n && imp[lo].slot == slot ? (long)lo : -1;
}

int void_pe64_map(const uint8_t *file, size_t size, uint64_t expected_base, const void_import64_t *imports,
                  uint32_t nimports, uint64_t hle_base, uint64_t hle_stride, void_pe64_t *out, const char **err) {
    memset(out, 0, sizeof *out);
    if (size < 0x40 || file[0] != 'M' || file[1] != 'Z') ERR("not a PE file");
    uint32_t pe = r32(file + 0x3C);
    if (!in_file(size, pe, 0x18 + 0xF0) || memcmp(file + pe, "PE\0\0", 4)) ERR("no PE signature");
    if (r16(file + pe + 4) != 0x8664) ERR("not an x86-64 image");
    uint32_t nsec = r16(file + pe + 6), optsize = r16(file + pe + 0x14);
    const uint8_t *opt = file + pe + 0x18;
    if (r16(opt) != 0x20B || optsize < 0x70 + 16 * 8) ERR("not a PE32+ optional header");
    uint64_t image_base = r64(opt + 24);
    uint32_t image_size = r32(opt + 56), hdr_size = r32(opt + 60), entry = r32(opt + 16);
    uint32_t ndirs = r32(opt + 108);
    if (image_base != expected_base) ERR("image is not at the base it was lifted for (run pe_rebase.py)");
    if (!image_size || hdr_size > image_size || !in_file(size, hdr_size, 0)) ERR("bad image size");
    uint32_t sec_off = pe + 0x18 + optsize;
    if (!in_file(size, sec_off, 40ull * nsec)) ERR("section table outside the file");
    if (image_base + image_size > void_guest64_size()) ERR("image does not fit the guest window");

    if (void_vm64_commit(image_base, image_size, PROT_RW)) ERR("cannot commit the image");
    uint8_t *mem = (uint8_t *)void_guest64_ptr(image_base, image_size);
    memcpy(mem, file, hdr_size < size ? hdr_size : size);
    for (uint32_t i = 0; i < nsec; i++) {
        const uint8_t *s = file + sec_off + 40 * i;
        uint32_t vsize = r32(s + 8), va = r32(s + 12), raw_size = r32(s + 16), raw = r32(s + 20);
        if (raw_size > vsize && vsize) raw_size = vsize;           /* only VirtualSize bytes belong to the image */
        if ((uint64_t)va + (vsize > raw_size ? vsize : raw_size) > image_size) ERR("section outside the image");
        if (raw_size && !in_file(size, raw, raw_size)) ERR("section data outside the file");
        if (raw_size) memcpy(mem + va, file + raw, raw_size);
    }

    /* Imports: write a sentinel into every IAT slot, and insist that the lifter's table lists each of them. */
    if (ndirs > 1 && r32(opt + 112 + 8) && r32(opt + 112 + 12)) {
        uint32_t d = r32(opt + 112 + 8);
        for (;; d += 20) {
            if ((uint64_t)d + 20 > image_size) ERR("import directory outside the image");
            const uint8_t *desc = mem + d;
            if (!r32(desc + 12) && !r32(desc + 16)) break;
            for (uint32_t slot = r32(desc + 16);; slot += 8) {
                if ((uint64_t)slot + 8 > image_size) ERR("IAT outside the image");
                if (!r64(mem + slot)) break;
                long k = find_slot(imports, nimports, image_base + slot);
                if (k < 0) ERR("an IAT slot is missing from the lifter's import table (stale lift)");
                uint64_t sentinel = hle_base + (uint64_t)k * hle_stride;
                memcpy(mem + slot, &sentinel, 8);
                out->imports_bound++;
            }
        }
    }
    if (out->imports_bound != nimports) ERR("the lifter's import table has entries the image does not");

    for (uint32_t i = 0; i < nsec; i++) {                        /* final protections */
        const uint8_t *s = file + sec_off + 40 * i;
        uint32_t vsize = r32(s + 8), va = r32(s + 12), ch = r32(s + 36);
        uint32_t len = vsize ? vsize : r32(s + 16);
        if (!len) continue;
        int prot = VOID64_PROT_READ | ((ch & 0x80000000u) ? VOID64_PROT_WRITE : 0);
        void_vm64_protect(image_base + (va & ~0xFFFu), (len + (va & 0xFFF) + 0xFFF) & ~0xFFFull, prot);
    }
    void_vm64_protect(image_base, (hdr_size + 0xFFF) & ~0xFFFull, VOID64_PROT_READ);

    out->base = image_base;
    out->size = image_size;
    out->entry = entry ? image_base + entry : 0;
    if (ndirs > 0) { out->export_rva = r32(opt + 112); out->export_size = r32(opt + 116); }
    if (ndirs > 3) { out->pdata_rva = r32(opt + 112 + 24); out->pdata_size = r32(opt + 112 + 28); }
    if (ndirs > 9) { out->tls_rva = r32(opt + 112 + 72); out->tls_size = r32(opt + 112 + 76); }
    return 0;
}

uint64_t void_pe64_export(const void_pe64_t *m, const char *name, uint32_t ordinal) {
    if (!m->export_rva || m->export_size < 40) return 0;
    const uint8_t *img = (const uint8_t *)void_guest64_ptr(m->base, m->size);
    if (!img || (uint64_t)m->export_rva + 40 > m->size) return 0;
    const uint8_t *e = img + m->export_rva;
    uint32_t obase = r32(e + 16), nfuncs = r32(e + 20), nnames = r32(e + 24);
    uint32_t funcs = r32(e + 28), names = r32(e + 32), ords = r32(e + 36);
    if ((uint64_t)funcs + 4ull * nfuncs > m->size || (uint64_t)names + 4ull * nnames > m->size ||
        (uint64_t)ords + 2ull * nnames > m->size) return 0;
    uint32_t idx;
    if (name) {
        uint32_t lo = 0, hi = nnames;                            /* names are sorted */
        for (;;) {
            if (lo >= hi) return 0;
            uint32_t mid = lo + (hi - lo) / 2, nrva = r32(img + names + 4 * mid);
            if (nrva >= m->size) return 0;
            int cmp = strncmp(name, (const char *)img + nrva, m->size - nrva);
            if (!cmp) { idx = r16(img + ords + 2 * mid); break; }
            if (cmp < 0) hi = mid; else lo = mid + 1;
        }
    } else {
        if (ordinal < obase || ordinal - obase >= nfuncs) return 0;
        idx = ordinal - obase;
    }
    if (idx >= nfuncs) return 0;
    uint32_t rva = r32(img + funcs + 4 * idx);
    if (!rva) return 0;
    if (rva >= m->export_rva && rva < m->export_rva + m->export_size) return 0;   /* a forwarder string */
    return m->base + rva;
}
