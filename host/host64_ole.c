/* COM basics, BSTRs and variants, Uniscribe, sockets and XInput for the 64-bit host. The host offers none of the
 * services behind them yet, so each call reports what the real one reports when the service is absent: COM classes
 * are not registered, the network is not ready, no controller is connected. GUIDs and BSTRs do work, since code
 * uses them without any service. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef A0
#undef A1
#undef A2
#undef A3
#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)

#define E_NOTIMPL_ 0x80004001u
#define REGDB_E_CLASSNOTREG_ 0x80040154u
#define E_INVALIDARG_ 0x80070057u
#define E_OUTOFMEMORY_ 0x8007000Eu

static void o_Zero(CPU *c) { c->rax = 0; }
static void o_NotImpl(CPU *c) { c->rax = E_NOTIMPL_; }

/* ---- ole32 ---- */
static uint64_t guid_state = 0x9E3779B97F4A7C15ull;
static uint64_t guid_next(void) {                              /* xorshift64*: unique enough for ids, not for security */
    guid_state ^= guid_state >> 12; guid_state ^= guid_state << 25; guid_state ^= guid_state >> 27;
    return guid_state * 0x2545F4914F6CDD1Dull;
}
static void o_CoCreateGuid(CPU *c) {
    uint8_t *g = (uint8_t *)void_guest64_mapped(A0(c), 16);
    if (!g) { c->rax = E_INVALIDARG_; return; }
    uint64_t a = guid_next(), b = guid_next();
    memcpy(g, &a, 8); memcpy(g + 8, &b, 8);
    g[7] = (uint8_t)((g[7] & 0x0F) | 0x40);                    /* version 4 */
    g[8] = (uint8_t)((g[8] & 0x3F) | 0x80);
    c->rax = 0;
}
static void o_StringFromGUID2(CPU *c) {                        /* guid, wchar buffer, capacity: 39 with the terminator */
    const uint8_t *g = (const uint8_t *)void_guest64_mapped(A0(c), 16);
    int cap = (int)A2(c);
    uint16_t *w = cap >= 39 ? (uint16_t *)void_guest64_mapped(A1(c), 78) : NULL;
    if (!g || !w) { c->rax = 0; return; }
    uint32_t d1; uint16_t d2, d3; memcpy(&d1, g, 4); memcpy(&d2, g + 4, 2); memcpy(&d3, g + 6, 2);
    char s[40];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    for (int i = 0; i < 39; i++) w[i] = (uint8_t)s[i];
    c->rax = 39;
}
static int hexv(int ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }
static void o_IIDFromString(CPU *c) {                          /* "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" */
    const uint16_t *w = (const uint16_t *)void_guest64_mapped(A0(c), 78);
    uint8_t *g = (uint8_t *)void_guest64_mapped(A1(c), 16);
    if (!w || !g) { c->rax = E_INVALIDARG_; return; }
    char s[39];
    for (int i = 0; i < 38; i++) { if (w[i] > 0x7F || !w[i]) { c->rax = E_INVALIDARG_ ; return; } s[i] = (char)w[i]; }
    s[38] = 0;
    static const int dash[] = { 9, 14, 19, 24 };
    if (s[0] != '{' || s[37] != '}') { c->rax = E_INVALIDARG_; return; }
    for (int i = 0; i < 4; i++) if (s[dash[i]] != '-') { c->rax = E_INVALIDARG_; return; }
    uint8_t b[16]; int n = 0;
    for (int i = 1; i < 37; i++) {
        if (i == 9 || i == 14 || i == 19 || i == 24) continue;
        int h = hexv(s[i]), l = hexv(s[i + 1]);
        if (h < 0 || l < 0) { c->rax = E_INVALIDARG_; return; }
        b[n++] = (uint8_t)(h * 16 + l); i++;
    }
    /* b is the text in order; the first three fields are little-endian in memory */
    g[0] = b[3]; g[1] = b[2]; g[2] = b[1]; g[3] = b[0]; g[4] = b[5]; g[5] = b[4]; g[6] = b[7]; g[7] = b[6];
    memcpy(g + 8, b + 8, 8);
    c->rax = 0;
}
/* A COM object made of host shims: [vtable][unused], the vtable one dynamic import sentinel per slot. */
static uint64_t make_com_object(const char *tag, const void_shim64_fn *fns, int nslots) {
    uint64_t vt = void_heap64_alloc(8ull * (uint64_t)nslots, 1), obj = void_heap64_alloc(16, 1);
    uint64_t *v = (uint64_t *)void_guest64_mapped(vt, 8ull * (uint64_t)nslots), *o = (uint64_t *)void_guest64_mapped(obj, 16);
    if (!vt || !obj || !v || !o) return 0;
    for (int i = 0; i < nslots; i++) {
        char *name = (char *)malloc(48);
        if (!name) return 0;
        snprintf(name, 48, "%s.%d", tag, i);
        void_shim64_register("hostcom", name, fns[i]);
        v[i] = void_hle64_dynamic("hostcom", name);
    }
    o[0] = vt;
    return obj;
}

/* IDxDiagProvider: the game asks for display information to log and to size its settings. This host has no DxDiag
 * data, so the provider initialises and has no containers: every container lookup reports failure, as on a system
 * whose DxDiag database cannot be read. */
static uint64_t g_dxdiag_root;
static void o_ComRef(CPU *c) { c->rax = 1; }
static void o_ComQI(CPU *c) { uint64_t *pv = (uint64_t *)void_guest64_mapped(A2(c), 8); if (pv) *pv = 0; c->rax = 0x80004002u; }   /* E_NOINTERFACE */
static void o_ComFail(CPU *c) { c->rax = 0x80004005u; }                                                                       /* E_FAIL */
static void o_DxDiagGetRoot(CPU *c) {
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (!pv) { c->rax = E_INVALIDARG_; return; }
    if (!g_dxdiag_root) {
        static const void_shim64_fn fns[] = { o_ComQI, o_ComRef, o_ComRef, o_ComFail, o_ComFail, o_ComFail, o_ComFail, o_ComFail, o_ComFail };
        g_dxdiag_root = make_com_object("dxdiag_container", fns, (int)(sizeof fns / sizeof *fns));
    }
    *pv = g_dxdiag_root;
    c->rax = g_dxdiag_root ? 0 : E_OUTOFMEMORY_;
}
static uint64_t g_dxdiag;
static void o_CoCreateInstance(CPU *c) {                       /* rclsid, outer, ctx, riid, ppv(stack 4) */
    const uint64_t *arg = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 32, 8);
    uint64_t *pv = arg ? (uint64_t *)void_guest64_mapped(*arg, 8) : NULL;
    static const uint8_t dxdiag_provider[16] = { 0x71,0x80,0x5B,0xA6, 0xFE,0x3B, 0x13,0x42, 0x9A,0x5B,0x49,0x1D,0xA4,0x46,0x1C,0xA7 };
    const uint8_t *clsid = (const uint8_t *)void_guest64_mapped(A0(c), 16);
    if (pv && clsid && !memcmp(clsid, dxdiag_provider, 16)) {
        if (!g_dxdiag) {                                       /* Initialize, GetRootContainer after IUnknown */
            static const void_shim64_fn fns[] = { o_ComQI, o_ComRef, o_ComRef, o_Zero, o_DxDiagGetRoot };
            g_dxdiag = make_com_object("dxdiag_provider", fns, (int)(sizeof fns / sizeof *fns));
        }
        *pv = g_dxdiag;
        c->rax = g_dxdiag ? 0 : E_OUTOFMEMORY_;
        return;
    }
    if (pv && void_audio64_is_enumerator(clsid)) {           /* the audio endpoints (host64_audio.c) */
        *pv = void_audio64_enumerator();
        c->rax = *pv ? 0 : E_OUTOFMEMORY_;
        return;
    }
    if (pv) *pv = 0;
    c->rax = REGDB_E_CLASSNOTREG_;
}
static void o_CoTaskMemFree(CPU *c) { if (A0(c)) void_heap64_free(A0(c)); }
static void o_CoTaskMemAlloc(CPU *c) { c->rax = void_heap64_alloc(A0(c), 0); }

/* ---- oleaut32 (by ordinal): BSTR = length-prefixed UTF-16, the pointer is to the characters ---- */
static void o_SysAllocStringLen(CPU *c) {                      /* #4: copy len units from the source (may be null) */
    uint32_t n = (uint32_t)A1(c);
    uint64_t p = void_heap64_alloc(4 + 2ull * n + 2, 1);
    if (!p) { c->rax = 0; return; }
    uint8_t *h = (uint8_t *)void_guest64_ptr(p, 4 + 2ull * n + 2);
    uint32_t bytes = 2 * n;
    memcpy(h, &bytes, 4);
    const void *src = A0(c) && n ? void_guest64_mapped(A0(c), 2ull * n) : NULL;
    if (src) memcpy(h + 4, src, 2ull * n);
    c->rax = p + 4;
}
static void o_SysAllocString(CPU *c) {                         /* #2 */
    uint32_t n = 0;
    if (!A0(c)) { c->rax = 0; return; }
    for (;; n++) { const uint16_t *w = (const uint16_t *)void_guest64_mapped(A0(c) + 2ull * n, 2); if (!w || !*w) break; }
    CPU t = *c; t.rdx = n;
    o_SysAllocStringLen(&t);
    c->rax = t.rax;
}
static void o_SysFreeString(CPU *c) { if (A0(c)) void_heap64_free(A0(c) - 4); }          /* #6 */
static void o_SysStringLen(CPU *c) {                           /* #7 */
    const uint32_t *p = A0(c) ? (const uint32_t *)void_guest64_mapped(A0(c) - 4, 4) : NULL;
    c->rax = p ? *p / 2 : 0;
}
static void o_VariantInit(CPU *c) {                            /* #8: VARIANT is 24 bytes on x64 */
    void *p = void_guest64_mapped(A0(c), 24);
    if (p) memset(p, 0, 24);
}
static void o_VariantClear(CPU *c) {                           /* #9: VT_BSTR (8) owns its string; others own nothing here */
    uint8_t *p = (uint8_t *)void_guest64_mapped(A0(c), 24);
    if (!p) { c->rax = E_INVALIDARG_; return; }
    uint16_t vt; memcpy(&vt, p, 2);
    if (vt == 8) { uint64_t b; memcpy(&b, p + 8, 8); if (b) void_heap64_free(b - 4); }
    memset(p, 0, 24);
    c->rax = 0;
}

/* ---- wsock32, xinput ---- */
static void o_WsaNotReady(CPU *c) { c->rax = 10091; }          /* WSASYSNOTREADY */
static void o_SocketError(CPU *c) { c->rax = (uint32_t)-1; }
static void o_HostNotFound(CPU *c) { c->rax = 11001; }        /* WSAHOST_NOT_FOUND */
/* XInputGetState (xinput1_4 ordinal 2) for user 0: the pad a platform backend reports through void_input64_gamepad,
 * as XINPUT_STATE { DWORD packet; XINPUT_GAMEPAD { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } }. A platform
 * thread writes, a guest thread reads: one spin lock covers the few words. */
static volatile char g_pad_lock;
static struct { int present; uint32_t packet; uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } g_pad;
void void_input64_gamepad(int present, uint32_t buttons, uint32_t lt, uint32_t rt, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    #define PAD16(v) ((int16_t)((v) < -32768 ? -32768 : (v) > 32767 ? 32767 : (v)))
    #define PAD8(v) ((uint8_t)((v) < 0 ? 0 : (v) > 255 ? 255 : (v)))
    while (__atomic_test_and_set(&g_pad_lock, __ATOMIC_ACQUIRE)) {}
    int changed = g_pad.present != (present != 0) || g_pad.buttons != (uint16_t)buttons || g_pad.lt != PAD8((int32_t)lt) ||
                  g_pad.rt != PAD8((int32_t)rt) || g_pad.lx != PAD16(lx) || g_pad.ly != PAD16(ly) || g_pad.rx != PAD16(rx) || g_pad.ry != PAD16(ry);
    if (changed) {
        g_pad.present = present != 0; g_pad.buttons = (uint16_t)buttons; g_pad.lt = PAD8((int32_t)lt); g_pad.rt = PAD8((int32_t)rt);
        g_pad.lx = PAD16(lx); g_pad.ly = PAD16(ly); g_pad.rx = PAD16(rx); g_pad.ry = PAD16(ry);
        g_pad.packet++;
    }
    __atomic_clear(&g_pad_lock, __ATOMIC_RELEASE);
    #undef PAD16
    #undef PAD8
}
static void o_XInputGetState(CPU *c) {
    uint8_t *o = (uint8_t *)void_guest64_mapped(c->rdx, 16);
    if ((uint32_t)c->rcx != 0 || !o) { c->rax = (uint32_t)c->rcx > 3 ? 87 : 1167; return; }   /* ERROR_INVALID_PARAMETER / ERROR_DEVICE_NOT_CONNECTED */
    while (__atomic_test_and_set(&g_pad_lock, __ATOMIC_ACQUIRE)) {}
    int present = g_pad.present;
    uint8_t raw[16];
    memcpy(raw, &g_pad.packet, 4); memcpy(raw + 4, &g_pad.buttons, 2); raw[6] = g_pad.lt; raw[7] = g_pad.rt;
    memcpy(raw + 8, &g_pad.lx, 2); memcpy(raw + 10, &g_pad.ly, 2); memcpy(raw + 12, &g_pad.rx, 2); memcpy(raw + 14, &g_pad.ry, 2);
    __atomic_clear(&g_pad_lock, __ATOMIC_RELEASE);
    if (!present) { c->rax = 1167; return; }                       /* ERROR_DEVICE_NOT_CONNECTED */
    memcpy(o, raw, 16);
    c->rax = 0;
}

void void_ole64_register(void) {
    static const struct { const char *dll, *name; void_shim64_fn fn; } t[] = {
        {"ole32.dll", "CoInitialize", o_Zero}, {"ole32.dll", "CoInitializeEx", o_Zero}, {"ole32.dll", "CoUninitialize", o_Zero},
        {"ole32.dll", "PropVariantClear", o_Zero},
        {"ole32.dll", "CoCreateGuid", o_CoCreateGuid}, {"ole32.dll", "StringFromGUID2", o_StringFromGUID2},
        {"ole32.dll", "IIDFromString", o_IIDFromString}, {"ole32.dll", "CLSIDFromString", o_IIDFromString}, {"ole32.dll", "CoCreateInstance", o_CoCreateInstance},
        {"ole32.dll", "CoTaskMemFree", o_CoTaskMemFree}, {"ole32.dll", "CoTaskMemAlloc", o_CoTaskMemAlloc},
        {"oleaut32.dll", "#2", o_SysAllocString}, {"oleaut32.dll", "#4", o_SysAllocStringLen},
        {"oleaut32.dll", "#6", o_SysFreeString}, {"oleaut32.dll", "#7", o_SysStringLen},
        {"oleaut32.dll", "#8", o_VariantInit}, {"oleaut32.dll", "#9", o_VariantClear},
        {"usp10.dll", "ScriptStringAnalyse", o_NotImpl}, {"usp10.dll", "ScriptStringFree", o_Zero},
        {"usp10.dll", "ScriptStringCPtoX", o_NotImpl}, {"usp10.dll", "ScriptStringXtoCP", o_NotImpl},
        {"usp10.dll", "ScriptApplyDigitSubstitution", o_Zero},
        {"wsock32.dll", "#115", o_WsaNotReady},                /* WSAStartup */
        {"wsock32.dll", "#19", o_SocketError}, {"wsock32.dll", "#111", o_Zero}, {"wsock32.dll", "#10", o_SocketError},
        {"wsock32.dll", "#16", o_SocketError}, {"wsock32.dll", "#52", o_Zero}, {"wsock32.dll", "#51", o_Zero},
        {"wsock32.dll", "#9", o_Zero}, {"wsock32.dll", "#12", o_SocketError}, {"wsock32.dll", "#4", o_SocketError},
        {"wsock32.dll", "#3", o_SocketError}, {"wsock32.dll", "#23", o_SocketError},
        /* ws2_32: the same answers; an audio library uses sockets only for its remote profiler */
        {"ws2_32.dll", "#1", o_SocketError}, {"ws2_32.dll", "#13", o_SocketError}, {"ws2_32.dll", "#18", o_SocketError},
        {"ws2_32.dll", "#21", o_SocketError}, {"ws2_32.dll", "#22", o_SocketError}, {"ws2_32.dll", "#116", o_Zero},
        {"ws2_32.dll", "WSAIoctl", o_SocketError}, {"ws2_32.dll", "getaddrinfo", o_HostNotFound}, {"ws2_32.dll", "freeaddrinfo", o_Zero},
        {"xinput1_4.dll", "#2", o_XInputGetState},               /* XInputGetState */
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register(t[i].dll, t[i].name, t[i].fn);
}
