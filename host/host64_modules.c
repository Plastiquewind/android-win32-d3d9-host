/* Module list of the 64-bit host and the kernel32 calls over it: GetModuleHandle*, GetModuleFileName, GetProcAddress,
 * LoadLibraryExW, FreeLibrary, RtlPcToFileHeader. A module is an image the loader mapped (void_pe64_map); an
 * import of a system DLL that the host answers has no image, only a pseudo handle. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ERROR_MOD_NOT_FOUND 126
#define ERROR_PROC_NOT_FOUND 127
#define ERROR_INVALID_PARAMETER_ 87
#define MAX_MODULES 64
#define PSEUDO_BASE 0x7FFE0000ull

typedef struct { char name[64]; char path[260]; void_pe64_t pe; int pseudo; } module_t;
static module_t g_mod[MAX_MODULES];
static int g_nmod;
static int g_exe = -1;

#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)

static int lower(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }
static void set_error_m(uint32_t e) { wr_gs32(TEB64_LAST_ERROR, e); }

/* "C:\dir\Name.DLL" -> "name.dll"; a name without an extension gets ".dll", as LoadLibrary does. */
static void normalize(char *out, size_t cap, const char *in) {
    const char *base = in;
    for (const char *p = in; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    size_t n = 0;
    int dot = 0;
    for (; *base && n + 5 < cap; base++) { if (*base == '.') dot = 1; out[n++] = (char)lower((unsigned char)*base); }
    if (!dot) { memcpy(out + n, ".dll", 4); n += 4; }
    out[n] = 0;
}

static int narrow(char *out, size_t cap, uint64_t wva) {      /* guest UTF-16 string to ASCII (non-ASCII becomes '?') */
    size_t i = 0;
    for (;; i++) {
        const uint16_t *w = (const uint16_t *)void_guest64_mapped(wva + 2 * i, 2);
        if (!w || i + 1 >= cap) return -1;
        if (!*w) break;
        out[i] = *w < 0x80 ? (char)*w : '?';
    }
    out[i] = 0;
    return 0;
}

static int cstr(char *out, size_t cap, uint64_t va) {
    for (size_t i = 0;; i++) {
        const char *p = (const char *)void_guest64_mapped(va + i, 1);
        if (!p || i + 1 >= cap) return -1;
        out[i] = *p;
        if (!*p) return 0;
    }
}

int void_modules64_add(const char *file_name, const char *path, const void_pe64_t *pe, int is_exe) {
    if (g_nmod >= MAX_MODULES) return -1;
    module_t *m = &g_mod[g_nmod];
    memset(m, 0, sizeof *m);
    normalize(m->name, sizeof m->name, file_name);
    strncpy(m->path, path ? path : file_name, sizeof m->path - 1);
    m->pe = *pe;
    if (is_exe) g_exe = g_nmod;
    return g_nmod++;
}

static module_t *by_name(const char *name) {
    char n[64];
    normalize(n, sizeof n, name);
    for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, n)) return &g_mod[i];
    return NULL;
}
static module_t *by_handle(uint64_t h) {
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].pe.base == h) return &g_mod[i];
    return NULL;
}
static module_t *by_address(uint64_t a) {
    for (int i = 0; i < g_nmod; i++) if (a >= g_mod[i].pe.base && a < g_mod[i].pe.base + g_mod[i].pe.size) return &g_mod[i];
    return NULL;
}

/* A system DLL the host answers: a stable pseudo handle per name, no image behind it. */
static uint64_t pseudo_handle(const char *name) {
    module_t *m = by_name(name);
    if (m) return m->pe.base;
    char n[64];
    normalize(n, sizeof n, name);
    if (!void_shim64_has_dll(n)) return 0;
    int k = void_modules64_add(n, n, &(void_pe64_t){0}, 0);
    if (k < 0) return 0;
    g_mod[k].pseudo = 1;
    g_mod[k].pe.base = PSEUDO_BASE + 0x10000ull * (uint64_t)k;
    g_mod[k].pe.size = 0x1000;
    return g_mod[k].pe.base;
}

static uint64_t handle_of(const char *name) {
    module_t *m = by_name(name);
    return m ? m->pe.base : pseudo_handle(name);
}

/* ---- shims ---- */
static void k_GetModuleHandleW(CPU *c) {
    if (!A0(c)) { c->rax = g_exe >= 0 ? g_mod[g_exe].pe.base : 0; return; }
    char n[260];
    if (narrow(n, sizeof n, A0(c))) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    c->rax = handle_of(n);
    if (!c->rax) set_error_m(ERROR_MOD_NOT_FOUND);
}
static void k_GetModuleHandleA(CPU *c) {
    if (!A0(c)) { c->rax = g_exe >= 0 ? g_mod[g_exe].pe.base : 0; return; }
    char n[260];
    if (cstr(n, sizeof n, A0(c))) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    c->rax = handle_of(n);
    if (!c->rax) set_error_m(ERROR_MOD_NOT_FOUND);
}
static void k_GetModuleHandleExW(CPU *c) {
    uint32_t flags = (uint32_t)A0(c);
    uint64_t out = c->r8, h = 0;
    if (flags & 2) {                                   /* GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS */
        module_t *m = by_address(A1(c));
        h = m ? m->pe.base : 0;
    } else if (!A1(c)) {
        h = g_exe >= 0 ? g_mod[g_exe].pe.base : 0;
    } else {
        char n[260];
        if (!narrow(n, sizeof n, A1(c))) h = handle_of(n);
    }
    if (!h) { set_error_m(ERROR_MOD_NOT_FOUND); c->rax = 0; return; }
    uint64_t *p = (uint64_t *)void_guest64_mapped(out, 8);
    if (p) *p = h;
    c->rax = 1;
}
static void k_GetModuleFileNameW(CPU *c) {
    module_t *m = A0(c) ? by_handle(A0(c)) : (g_exe >= 0 ? &g_mod[g_exe] : NULL);
    uint64_t buf = A1(c), cap = (uint32_t)A2(c);
    if (!m || !cap) { set_error_m(m ? 122 : 6); c->rax = 0; return; }
    size_t n = strlen(m->path), copy = n < cap ? n : cap - 1;
    uint16_t *w = (uint16_t *)void_guest64_mapped(buf, 2 * (copy + 1));
    if (!w) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    for (size_t i = 0; i < copy; i++) w[i] = (uint8_t)m->path[i];
    w[copy] = 0;
    if (copy < n) { set_error_m(122); }             /* ERROR_INSUFFICIENT_BUFFER, buffer truncated */
    c->rax = copy;
}
static void k_GetModuleFileNameA(CPU *c) {
    module_t *m = A0(c) ? by_handle(A0(c)) : (g_exe >= 0 ? &g_mod[g_exe] : NULL);
    uint64_t buf = A1(c), cap = (uint32_t)A2(c);
    if (!m || !cap) { set_error_m(m ? 122 : 6); c->rax = 0; return; }
    size_t n = strlen(m->path), copy = n < cap ? n : cap - 1;
    char *w = (char *)void_guest64_mapped(buf, copy + 1);
    if (!w) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    memcpy(w, m->path, copy);
    w[copy] = 0;
    if (copy < n) { set_error_m(122); }
    c->rax = copy;
}
static void k_GetProcAddress(CPU *c) {
    module_t *m = by_handle(A0(c));
    if (!m) { set_error_m(6); c->rax = 0; return; }   /* ERROR_INVALID_HANDLE */
    int by_ordinal = A1(c) < 0x10000;
    char name[256];
    if (!by_ordinal && cstr(name, sizeof name, A1(c))) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    uint64_t a = 0;
    if (!m->pseudo) a = void_pe64_export(&m->pe, by_ordinal ? NULL : name, (uint32_t)A1(c));
    else if (!by_ordinal) a = void_hle64_dynamic(m->name, name);
    if (!a) set_error_m(ERROR_PROC_NOT_FOUND);
    c->rax = a;
}
static void k_LoadLibraryExW(CPU *c) {
    char n[260];
    if (narrow(n, sizeof n, A0(c))) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    c->rax = handle_of(n);
    if (!c->rax) set_error_m(ERROR_MOD_NOT_FOUND);
}
static void k_LoadLibraryA(CPU *c) {
    char n[260];
    if (cstr(n, sizeof n, A0(c))) { set_error_m(ERROR_INVALID_PARAMETER_); c->rax = 0; return; }
    c->rax = handle_of(n);
    if (!c->rax) { fprintf(stderr, "[module] LoadLibrary(%s): not available\n", n); set_error_m(ERROR_MOD_NOT_FOUND); }
}
static void k_FreeLibrary(CPU *c) { c->rax = by_handle(A0(c)) ? 1 : 0; if (!c->rax) set_error_m(6); }
static void k_RtlPcToFileHeader(CPU *c) {
    module_t *m = by_address(A0(c));
    uint64_t *out = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (out) *out = m ? m->pe.base : 0;
    c->rax = m ? m->pe.base : 0;
}

void void_modules64_register(void) {
    static const struct { const char *name; void_shim64_fn fn; } t[] = {
        {"GetModuleHandleW", k_GetModuleHandleW}, {"GetModuleHandleA", k_GetModuleHandleA},
        {"GetModuleHandleExW", k_GetModuleHandleExW}, {"GetModuleFileNameW", k_GetModuleFileNameW}, {"GetModuleFileNameA", k_GetModuleFileNameA},
        {"GetProcAddress", k_GetProcAddress}, {"LoadLibraryExW", k_LoadLibraryExW}, {"LoadLibraryW", k_LoadLibraryExW}, {"LoadLibraryA", k_LoadLibraryA}, {"LoadLibraryExA", k_LoadLibraryA}, {"FreeLibrary", k_FreeLibrary},
        {"RtlPcToFileHeader", k_RtlPcToFileHeader},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register("kernel32.dll", t[i].name, t[i].fn);
}

/* The export resolver for imports between lifted modules: by DLL name and export name. */
uint64_t void_modules64_resolve(const char *dll, const char *name) {
    module_t *m = by_name(dll);
    return m && !m->pseudo ? void_pe64_export(&m->pe, name, 0) : 0;
}
