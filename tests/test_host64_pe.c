/* Maps a real x86-64 image with the lifter's import table and checks the loader against it.
 * Usage: test_host64_pe <image> <hex base>   (links the module's generated recomp_imports.c; skips without args) */
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_pe.c"
#include "../host/host64_dispatch.c"
#include <stdio.h>
#define HLE_BASE_T 0xE5E30000ull
extern const void_import64_t recomp_imports[];
extern const unsigned test_import_count;
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)
static void on_fatal(const char *m) { printf("fatal: %s\n", m); }

int main(int argc, char **argv) {
    if (argc < 3) { printf("skipped (no image)\n"); return 0; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open %s\n", argv[1]); return 1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc(n);
    CHECK(fread(buf, 1, n, f) == (size_t)n); fclose(f);
    uint64_t base = strtoull(argv[2], NULL, 16);
    void_host64_set_fatal(on_fatal);
    CHECK(void_guest64_reserve(base + (1ull << 30)) == 0);

    void_pe64_t m; const char *err = NULL;
    CHECK(void_pe64_map(buf, n, base + 0x10000, recomp_imports, test_import_count, HLE_BASE_T, 8, &m, &err) != 0);
    CHECK(err && strstr(err, "base"));
    int rc = void_pe64_map(buf, n, base, recomp_imports, test_import_count, HLE_BASE_T, 8, &m, &err);
    if (rc) { printf("map failed: %s\n", err); return 1; }
    printf("mapped base=%llx size=%llx entry=%llx imports=%u\n", (unsigned long long)m.base,
           (unsigned long long)m.size, (unsigned long long)m.entry, m.imports_bound);
    CHECK(m.imports_bound == test_import_count);
    CHECK(m.entry > m.base && m.entry < m.base + m.size);
    CHECK(!memcmp(recomp_guest_base + base, "MZ", 2));
    /* every recorded slot holds its sentinel */
    for (unsigned i = 0; i < test_import_count; i++) {
        uint64_t v; memcpy(&v, recomp_guest_base + recomp_imports[i].slot, 8);
        if (v != HLE_BASE_T + 8ull * i) { CHECK(!"sentinel"); break; }
    }
    /* a stale table is refused */
    void_vm64_decommit(base, (m.size + 0xFFF) & ~0xFFFull);
    CHECK(void_pe64_map(buf, n, base, recomp_imports, test_import_count - 1, HLE_BASE_T, 8, &m, &err) != 0);
    printf(failures ? "FAILED %d\n" : "ok\n", failures);
    return failures != 0;
}
