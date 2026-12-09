/* Standard handles, console and code-page calls the C runtime's start-up and string functions use, for the 64-bit
 * host. Files and handles are in host64_files.c. Strings are
 * converted for UTF-8 (65001) and treated as Latin-1 for every other code page. */
#include "host64.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)
#define STK(c, i) rd_stack((c), (i))               /* argument i >= 4 */

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_NO_UNICODE_TRANSLATION 1113
#define FILE_TYPE_UNKNOWN 0
#define FILE_TYPE_PIPE 3
#define CP_UTF8 65001u

static uint64_t rd_stack(CPU *c, int i) {
    const uint64_t *p = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8 * (uint64_t)i, 8);
    return p ? *p : 0;                              /* args 4.. sit at rsp+0x28 = return address + 8 + 4*8 */
}
static void io_error(uint32_t e) { wr_gs32(TEB64_LAST_ERROR, e); }

/* ---- standard handles: stand-ins the host recognises (a real handle table comes with the files) ---- */
static uint64_t g_std[3] = { 0x10, 0x14, 0x18 };    /* input, output, error */
static void k_GetStdHandle(CPU *c) {
    int32_t which = (int32_t)A0(c);
    int i = which == -10 ? 0 : which == -11 ? 1 : which == -12 ? 2 : -1;
    if (i < 0) { io_error(ERR_INVALID_PARAMETER); c->rax = (uint64_t)-1; return; }
    c->rax = g_std[i];
}
static void k_SetStdHandle(CPU *c) {
    int32_t which = (int32_t)A0(c);
    int i = which == -10 ? 0 : which == -11 ? 1 : which == -12 ? 2 : -1;
    if (i < 0) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    g_std[i] = A1(c);
    c->rax = 1;
}
/* GetFileType, CloseHandle, WriteFile and FlushFileBuffers live with the handle table in host64_files.c. */
/* A redirected process has no console: these fail as they do for a pipe. */
static void k_GetConsoleMode(CPU *c) { io_error(ERR_INVALID_HANDLE); c->rax = 0; }
static void k_WriteConsoleW(CPU *c) { io_error(ERR_INVALID_HANDLE); c->rax = 0; }
static void k_GetConsoleCP(CPU *c) { c->rax = 437; }
static void k_AreFileApisANSI(CPU *c) { c->rax = 1; }

/* ---- environment: empty block ---- */
static uint64_t g_env;
static void k_GetEnvironmentStringsW(CPU *c) {
    if (!g_env) g_env = void_heap64_alloc(8, 1);       /* L"\0" terminated by a second L"\0" */
    c->rax = g_env;
}
static void k_FreeEnvironmentStringsW(CPU *c) { c->rax = 1; }
/* ANSI forms used by a static C runtime's start-up. */
static void k_GetStartupInfoA(CPU *c) {
    uint8_t *p = (uint8_t *)void_guest64_mapped(A0(c), 104);
    if (!p) return;
    memset(p, 0, 104);
    uint32_t cb = 104;
    memcpy(p, &cb, 4);
}
static void k_SetHandleCount(CPU *c) { c->rax = (uint32_t)A0(c); }
static void k_SetErrorMode(CPU *c) { c->rax = 0; }
static void k_GetLocaleInfoA(CPU *c) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; }     /* the runtime keeps its "C" defaults */
static void k_GetStringTypeA(CPU *c) {                           /* locale, info, src, n, dst(stack 4) */
    uint32_t info = (uint32_t)A1(c);
    int32_t n = (int32_t)A3(c);
    uint64_t src = A2(c), dst = STK(c, 4);
    if (info != 1 || !src || !dst) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    if (n < 0) {
        n = 0;
        for (;;) { const uint8_t *p = (const uint8_t *)void_guest64_mapped(src + (uint64_t)n, 1); if (!p) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; } n++; if (!*p) break; }
    }
    const uint8_t *s = (const uint8_t *)void_guest64_mapped(src, (uint64_t)n);
    uint16_t *d = (uint16_t *)void_guest64_mapped(dst, 2 * (uint64_t)n);
    if (!s || !d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    for (int32_t i = 0; i < n; i++) {
        unsigned ch = s[i];
        uint16_t t = 0;
        if (ch < 128) {
            if (isupper((int)ch)) t |= 0x001;
            if (islower((int)ch)) t |= 0x002;
            if (isdigit((int)ch)) t |= 0x004;
            if (isspace((int)ch)) t |= 0x008;
            if (ispunct((int)ch)) t |= 0x010;
            if (iscntrl((int)ch)) t |= 0x020;
            if (ch == ' ' || ch == '\t') t |= 0x040;
            if (isxdigit((int)ch)) t |= 0x080;
            if (isalpha((int)ch)) t |= 0x100;
        }
        d[i] = t;
    }
    c->rax = 1;
}
static void k_LCMapStringA(CPU *c) {                             /* locale, flags, src, n, dst(stack 4), cap(stack 5) */
    uint32_t flags = (uint32_t)A1(c);
    int32_t n = (int32_t)A3(c), dstcap = (int32_t)STK(c, 5);
    uint64_t src = A2(c), dst = STK(c, 4);
    if (!src || !n || dstcap < 0) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    if (n < 0) {
        n = 0;
        for (;;) { const uint8_t *p = (const uint8_t *)void_guest64_mapped(src + (uint64_t)n, 1); if (!p) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; } n++; if (!*p) break; }
    }
    if (!dstcap) { c->rax = (uint64_t)n; return; }
    if (dstcap < n) { io_error(ERR_INSUFFICIENT_BUFFER); c->rax = 0; return; }
    const uint8_t *s = (const uint8_t *)void_guest64_mapped(src, (uint64_t)n);
    uint8_t *d = (uint8_t *)void_guest64_mapped(dst, (uint64_t)n);
    if (!s || !d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    for (int32_t i = 0; i < n; i++)
        d[i] = s[i] >= 128 ? s[i] : (flags & 0x200) ? (uint8_t)toupper(s[i]) : (flags & 0x100) ? (uint8_t)tolower(s[i]) : s[i];
    c->rax = (uint64_t)n;
}
static void k_VectoredHandler(CPU *c) { c->rax = 1; }            /* Add/Remove: a handle that nothing ever runs */

/* ---- code pages ---- */
static void k_IsValidCodePage(CPU *c) {
    uint32_t cp = (uint32_t)A0(c);
    c->rax = cp == 437 || cp == 850 || cp == 1252 || cp == 20127 || cp == 28591 || cp == CP_UTF8;
}
static void k_GetCPInfo(CPU *c) {
    uint32_t cp = (uint32_t)A0(c);
    uint8_t *p = (uint8_t *)void_guest64_mapped(A1(c), 20);
    if (!p || !(cp == 437 || cp == 850 || cp == 1252 || cp == 20127 || cp == 28591 || cp == CP_UTF8 || cp == 0)) {
        io_error(ERR_INVALID_PARAMETER); c->rax = 0; return;
    }
    memset(p, 0, 20);
    uint32_t maxc = cp == CP_UTF8 ? 4 : 1;
    memcpy(p, &maxc, 4);
    p[4] = '?';
    c->rax = 1;
}

/* One code point from UTF-8; returns the bytes used, 0 at a malformed sequence. */
static int utf8_next(const uint8_t *s, size_t n, uint32_t *cp) {
    uint8_t b = s[0];
    if (b < 0x80) { *cp = b; return 1; }
    int len = (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
    if (!len || (size_t)len > n) return 0;
    uint32_t v = b & (0xFF >> (len + 1));
    for (int i = 1; i < len; i++) { if ((s[i] & 0xC0) != 0x80) return 0; v = (v << 6) | (s[i] & 0x3F); }
    if ((len == 2 && v < 0x80) || (len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10FFFF)) ||
        (v >= 0xD800 && v <= 0xDFFF)) return 0;
    *cp = v;
    return len;
}

static void k_MultiByteToWideChar(CPU *c) {
    uint32_t cp = (uint32_t)A0(c);
    int32_t srclen = (int32_t)A3(c), dstcap = (int32_t)STK(c, 5);
    uint64_t src = A2(c), dst = STK(c, 4);
    if (!src || srclen == 0 || dstcap < 0) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    if (srclen < 0) {                                          /* NUL-terminated: the terminator is converted too */
        srclen = 0;
        for (;;) { const uint8_t *p = (const uint8_t *)void_guest64_mapped(src + srclen, 1); if (!p) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; } srclen++; if (!*p) break; }
    }
    const uint8_t *s = (const uint8_t *)void_guest64_mapped(src, (uint64_t)srclen);
    if (!s) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    uint16_t *d = dstcap ? (uint16_t *)void_guest64_mapped(dst, 2 * (uint64_t)dstcap) : NULL;
    if (dstcap && !d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    int64_t out = 0;
    for (int32_t i = 0; i < srclen;) {
        uint32_t u; int used = 1;
        if (cp == CP_UTF8) { used = utf8_next(s + i, (size_t)(srclen - i), &u); if (!used) { u = 0xFFFD; used = 1; } }
        else u = s[i];
        int units = u >= 0x10000 ? 2 : 1;
        if (dstcap) {
            if (out + units > dstcap) { io_error(ERR_INSUFFICIENT_BUFFER); c->rax = 0; return; }
            if (units == 2) { u -= 0x10000; d[out] = (uint16_t)(0xD800 + (u >> 10)); d[out + 1] = (uint16_t)(0xDC00 + (u & 0x3FF)); }
            else d[out] = (uint16_t)u;
        }
        out += units; i += used;
    }
    c->rax = (uint64_t)out;
}

static void k_WideCharToMultiByte(CPU *c) {
    uint32_t cp = (uint32_t)A0(c);
    int32_t srclen = (int32_t)A3(c), dstcap = (int32_t)STK(c, 5);
    uint64_t src = A2(c), dst = STK(c, 4), used_default = STK(c, 7);
    if (!src || srclen == 0 || dstcap < 0) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    if (srclen < 0) {
        srclen = 0;
        for (;;) { const uint16_t *p = (const uint16_t *)void_guest64_mapped(src + 2 * (uint64_t)srclen, 2); if (!p) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; } srclen++; if (!*p) break; }
    }
    const uint16_t *s = (const uint16_t *)void_guest64_mapped(src, 2 * (uint64_t)srclen);
    uint8_t *d = dstcap ? (uint8_t *)void_guest64_mapped(dst, (uint64_t)dstcap) : NULL;
    if (!s || (dstcap && !d)) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    int64_t out = 0;
    int defaulted = 0;
    for (int32_t i = 0; i < srclen; i++) {
        uint32_t u = s[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < srclen && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            u = 0x10000 + ((u - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
        }
        uint8_t tmp[4]; int n;
        if (cp == CP_UTF8) {
            if (u < 0x80) { tmp[0] = (uint8_t)u; n = 1; }
            else if (u < 0x800) { tmp[0] = (uint8_t)(0xC0 | (u >> 6)); tmp[1] = (uint8_t)(0x80 | (u & 0x3F)); n = 2; }
            else if (u < 0x10000) { tmp[0] = (uint8_t)(0xE0 | (u >> 12)); tmp[1] = (uint8_t)(0x80 | ((u >> 6) & 0x3F)); tmp[2] = (uint8_t)(0x80 | (u & 0x3F)); n = 3; }
            else { tmp[0] = (uint8_t)(0xF0 | (u >> 18)); tmp[1] = (uint8_t)(0x80 | ((u >> 12) & 0x3F)); tmp[2] = (uint8_t)(0x80 | ((u >> 6) & 0x3F)); tmp[3] = (uint8_t)(0x80 | (u & 0x3F)); n = 4; }
        } else {
            if (u > 0xFF) { tmp[0] = '?'; defaulted = 1; } else tmp[0] = (uint8_t)u;
            n = 1;
        }
        if (dstcap) {
            if (out + n > dstcap) { io_error(ERR_INSUFFICIENT_BUFFER); c->rax = 0; return; }
            memcpy(d + out, tmp, (size_t)n);
        }
        out += n;
    }
    int32_t *ud = used_default ? (int32_t *)void_guest64_mapped(used_default, 4) : NULL;
    if (ud) *ud = cp == CP_UTF8 ? 0 : defaulted;
    c->rax = (uint64_t)out;
}

/* ---- character classification and case mapping ---- */
static void k_GetStringTypeW(CPU *c) {
    uint32_t info = (uint32_t)A0(c);
    int32_t n = (int32_t)A2(c);
    uint64_t src = A1(c), dst = A3(c);
    if (info != 1 || !src || !dst) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    if (n < 0) {
        n = 0;
        for (;;) { const uint16_t *p = (const uint16_t *)void_guest64_mapped(src + 2 * (uint64_t)n, 2); if (!p) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; } n++; if (!*p) break; }
    }
    const uint16_t *s = (const uint16_t *)void_guest64_mapped(src, 2 * (uint64_t)n);
    uint16_t *d = (uint16_t *)void_guest64_mapped(dst, 2 * (uint64_t)n);
    if (!s || !d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    for (int32_t i = 0; i < n; i++) {
        wint_t ch = s[i];
        uint16_t t = 0;
        if (iswupper(ch)) t |= 0x001;
        if (iswlower(ch)) t |= 0x002;
        if (iswdigit(ch)) t |= 0x004;
        if (iswspace(ch)) t |= 0x008;
        if (iswpunct(ch)) t |= 0x010;
        if (iswcntrl(ch)) t |= 0x020;
        if (ch == ' ' || ch == '\t') t |= 0x040;
        if (iswxdigit(ch)) t |= 0x080;
        if (iswalpha(ch)) t |= 0x100;
        d[i] = t;
    }
    c->rax = 1;
}
static void k_LCMapStringW(CPU *c) {
    uint32_t flags = (uint32_t)A1(c);
    int32_t n = (int32_t)A3(c), dstcap = (int32_t)STK(c, 5);
    uint64_t src = A2(c), dst = STK(c, 4);
    if (!src || !n || dstcap < 0) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    if (n < 0) {
        n = 0;
        for (;;) { const uint16_t *p = (const uint16_t *)void_guest64_mapped(src + 2 * (uint64_t)n, 2); if (!p) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; } n++; if (!*p) break; }
    }
    if (!dstcap) { c->rax = (uint64_t)n; return; }
    if (dstcap < n) { io_error(ERR_INSUFFICIENT_BUFFER); c->rax = 0; return; }
    const uint16_t *s = (const uint16_t *)void_guest64_mapped(src, 2 * (uint64_t)n);
    uint16_t *d = (uint16_t *)void_guest64_mapped(dst, 2 * (uint64_t)n);
    if (!s || !d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    for (int32_t i = 0; i < n; i++)
        d[i] = (flags & 0x200) ? (uint16_t)towupper(s[i]) : (flags & 0x100) ? (uint16_t)towlower(s[i]) : s[i];
    c->rax = (uint64_t)n;
}

/* ---- lstr*: byte strings in guest memory (ANSI), no locale ---- */
static const char *gstr(uint64_t va, size_t *len) {
    size_t n = 0;
    for (;; n++) {
        const char *p = (const char *)void_guest64_mapped(va + n, 1);
        if (!p) return NULL;
        if (!*p) { *len = n; return (const char *)void_guest64_mapped(va, n + 1); }
    }
}
static void k_lstrlenA(CPU *c) { size_t n; c->rax = gstr(A0(c), &n) ? n : 0; }
static void k_lstrcpyA(CPU *c) {
    size_t n; const char *s = gstr(A1(c), &n);
    char *d = s ? (char *)void_guest64_mapped(A0(c), n + 1) : NULL;
    if (!s || !d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    memmove(d, s, n + 1);
    c->rax = A0(c);
}
static void k_lstrcpynA(CPU *c) {
    int32_t cap = (int32_t)A2(c);
    size_t n; const char *s = gstr(A1(c), &n);
    char *d = (s && cap > 0) ? (char *)void_guest64_mapped(A0(c), (uint64_t)cap) : NULL;
    if (!d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    size_t k = n < (size_t)cap - 1 ? n : (size_t)cap - 1;
    memmove(d, s, k);
    d[k] = 0;
    c->rax = A0(c);
}
static void k_lstrcatA(CPU *c) {
    size_t dn, sn; const char *d0 = gstr(A0(c), &dn), *s = gstr(A1(c), &sn);
    char *d = (d0 && s) ? (char *)void_guest64_mapped(A0(c), dn + sn + 1) : NULL;
    if (!d) { io_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    memmove(d + dn, s, sn + 1);
    c->rax = A0(c);
}
static int cmp_a(CPU *c, int fold) {
    size_t an, bn; const char *a = gstr(A0(c), &an), *b = gstr(A1(c), &bn);
    if (!a || !b) return 0;
    for (size_t i = 0;; i++) {
        int x = (uint8_t)a[i], y = (uint8_t)b[i];
        if (fold) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; }
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}
static void k_lstrcmpA(CPU *c) { c->rax = (uint32_t)(int32_t)cmp_a(c, 0); }
static void k_lstrcmpiA(CPU *c) { c->rax = (uint32_t)(int32_t)cmp_a(c, 1); }
/* No environment: every variable is absent (ERROR_ENVVAR_NOT_FOUND). */
static void k_GetEnvironmentVariable(CPU *c) { io_error(203); c->rax = 0; }

/* shell32: well-known folders, under a fixed profile root. The game layer can later point them at real storage. */
static const char *folder_for(uint32_t csidl) {
    switch (csidl & 0xFF) {
    case 0x05: return "C:\\Users\\player\\Documents";          /* CSIDL_PERSONAL */
    case 0x1A: return "C:\\Users\\player\\AppData\\Roaming";   /* CSIDL_APPDATA */
    case 0x1C: return "C:\\Users\\player\\AppData\\Local";     /* CSIDL_LOCAL_APPDATA */
    case 0x23: return "C:\\ProgramData";                          /* CSIDL_COMMON_APPDATA */
    case 0x28: return "C:\\Users\\player";                      /* CSIDL_PROFILE */
    case 0x26: return "C:\\Program Files";
    case 0x2A: return "C:\\Program Files (x86)";
    default: return NULL;
    }
}
static void k_SHGetFolderPathA(CPU *c) {
    const char *f = folder_for((uint32_t)A1(c));
    if (!f) { c->rax = 0x80070057u; return; }                   /* E_INVALIDARG */
    size_t n = strlen(f);
    char *d = (char *)void_guest64_mapped(STK(c, 4), n + 1);
    if (!d) { c->rax = 0x80070057u; return; }
    memcpy(d, f, n + 1);
    c->rax = 0;                                                 /* S_OK */
}

/* SHGetKnownFolderPath(rfid, flags, token, PWSTR *out): the result is CoTaskMem memory (the host heap). Folders are
 * recognised by the first dword of their id. */
static void k_SHGetKnownFolderPath(CPU *c) {
    const uint32_t *id = (const uint32_t *)void_guest64_mapped(A0(c), 16);
    uint64_t *out = (uint64_t *)void_guest64_mapped(A3(c), 8);
    if (!id || !out) { c->rax = 0x80070057u; return; }
    *out = 0;
    const char *f = NULL;
    switch (*id) {
    case 0xFDD39AD0u: f = "C:\\Users\\player\\Documents"; break;                          /* FOLDERID_Documents */
    case 0x4C5C32FFu: f = "C:\\Users\\player\\Saved Games"; break;                        /* FOLDERID_SavedGames */
    case 0x3EB685DBu: f = "C:\\Users\\player\\AppData\\Roaming"; break;                  /* FOLDERID_RoamingAppData */
    case 0xF1B32785u: f = "C:\\Users\\player\\AppData\\Local"; break;                    /* FOLDERID_LocalAppData */
    case 0x62AB5D82u: f = "C:\\ProgramData"; break;                                         /* FOLDERID_ProgramData */
    case 0x5E6C858Fu: f = "C:\\Users\\player"; break;                                     /* FOLDERID_Profile */
    default: c->rax = 0x80070002u; return;                                                    /* a folder this host does not model */
    }
    size_t n = strlen(f);
    uint64_t va = void_heap64_alloc(2 * (n + 1), 1);
    uint16_t *w = va ? (uint16_t *)void_guest64_ptr(va, 2 * (n + 1)) : NULL;
    if (!w) { c->rax = 0x8007000Eu; return; }
    for (size_t i = 0; i <= n; i++) w[i] = (uint8_t)f[i];
    *out = va;
    c->rax = 0;
}

static void k_SHGetSpecialFolderPathA(CPU *c) {                /* hwnd, path, csidl, create */
    const char *f = folder_for((uint32_t)A2(c));
    size_t n = f ? strlen(f) : 0;
    char *d = f ? (char *)void_guest64_mapped(A1(c), n + 1) : NULL;
    if (!d) { c->rax = 0; return; }
    memcpy(d, f, n + 1);
    c->rax = 1;
}

/* version.dll: no file carries version resources here, so lookups report that none exist
 * (ERROR_RESOURCE_DATA_NOT_FOUND), as for a file that has none. */
static void k_NoVersionInfo(CPU *c) { io_error(1812); c->rax = 0; }

void void_io64_register(void) {
    static const struct { const char *name; void_shim64_fn fn; } t[] = {
        {"lstrlenA", k_lstrlenA}, {"lstrcpyA", k_lstrcpyA}, {"lstrcpynA", k_lstrcpynA}, {"lstrcatA", k_lstrcatA},
        {"lstrcmpA", k_lstrcmpA}, {"lstrcmpiA", k_lstrcmpiA},
        {"GetEnvironmentVariableA", k_GetEnvironmentVariable}, {"GetEnvironmentVariableW", k_GetEnvironmentVariable},
        {"GetStdHandle", k_GetStdHandle}, {"SetStdHandle", k_SetStdHandle},
        {"GetConsoleMode", k_GetConsoleMode}, {"WriteConsoleW", k_WriteConsoleW}, {"GetConsoleCP", k_GetConsoleCP}, {"AreFileApisANSI", k_AreFileApisANSI},
        {"GetEnvironmentStringsW", k_GetEnvironmentStringsW}, {"FreeEnvironmentStringsW", k_FreeEnvironmentStringsW},
        {"GetEnvironmentStrings", k_GetEnvironmentStringsW}, {"FreeEnvironmentStringsA", k_FreeEnvironmentStringsW},
        {"GetStartupInfoA", k_GetStartupInfoA}, {"SetHandleCount", k_SetHandleCount}, {"SetErrorMode", k_SetErrorMode},
        {"GetLocaleInfoA", k_GetLocaleInfoA}, {"GetStringTypeA", k_GetStringTypeA}, {"LCMapStringA", k_LCMapStringA},
        {"AddVectoredExceptionHandler", k_VectoredHandler}, {"RemoveVectoredExceptionHandler", k_VectoredHandler},
        {"IsValidCodePage", k_IsValidCodePage}, {"GetCPInfo", k_GetCPInfo},
        {"MultiByteToWideChar", k_MultiByteToWideChar}, {"WideCharToMultiByte", k_WideCharToMultiByte},
        {"GetStringTypeW", k_GetStringTypeW}, {"LCMapStringW", k_LCMapStringW}, {"LCMapStringEx", k_LCMapStringW},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register("kernel32.dll", t[i].name, t[i].fn);
    void_shim64_register("shell32.dll", "SHGetFolderPathA", k_SHGetFolderPathA);
    void_shim64_register("shell32.dll", "SHGetSpecialFolderPathA", k_SHGetSpecialFolderPathA);
    void_shim64_register("shell32.dll", "SHGetKnownFolderPath", k_SHGetKnownFolderPath);
    static const char *ver[] = {"GetFileVersionInfoSizeA", "GetFileVersionInfoSizeW", "GetFileVersionInfoA",
        "GetFileVersionInfoW", "VerQueryValueA", "VerQueryValueW"};
    for (size_t i = 0; i < sizeof ver / sizeof *ver; i++) void_shim64_register("version.dll", ver[i], k_NoVersionInfo);
}
