/* The window system of the 64-bit host: window classes, windows, a message queue and window procedures called back
 * into guest code, plus the cursor, metrics and the few GDI calls a game makes around its main window. Nothing here
 * draws: the host has one surface and Direct3D renders to it, so painting calls succeed and do nothing. A platform
 * backend feeds input and size changes through void_window64_post and void_window64_set_screen.
 *
 * Structure layouts are the x64 ones (WNDCLASSEX 80 bytes, MSG 48, CREATESTRUCT 80, PAINTSTRUCT 72). */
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
#define USTK(c, i) u_stack((c), (i))

#define WM_CREATE 0x0001
#define WM_DESTROY 0x0002
#define WM_MOVE 0x0003
#define WM_SIZE 0x0005
#define WM_SETTEXT 0x000C
#define WM_GETTEXT 0x000D
#define WM_GETTEXTLENGTH 0x000E
#define WM_PAINT 0x000F
#define WM_CLOSE 0x0010
#define WM_ERASEBKGND 0x0014
#define WM_SHOWWINDOW 0x0018
#define WM_NCCREATE 0x0081
#define WM_NCDESTROY 0x0082
#define WM_NCCALCSIZE 0x0083
#define WS_VISIBLE 0x10000000u
#define WS_CAPTION 0x00C00000u
#define WS_THICKFRAME 0x00040000u
#define CW_USEDEFAULT 0x80000000u
#define ERR_INVALID_WINDOW 1400
#define ERR_INVALID_PARAMETER 87
#define ERR_CLASS_EXISTS 1410
#define ERR_CLASS_DOES_NOT_EXIST 1411

static uint64_t u_stack(CPU *c, int i) {
    const uint64_t *p = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8 * (uint64_t)i, 8);
    return p ? *p : 0;
}
static void u_error(uint32_t e) { wr_gs32(TEB64_LAST_ERROR, e); }
static int32_t u_rd_i32(uint64_t va) { const int32_t *p = (const int32_t *)void_guest64_mapped(va, 4); return p ? *p : 0; }
static void u_wr_i32(uint64_t va, int32_t v) { int32_t *p = (int32_t *)void_guest64_mapped(va, 4); if (p) *p = v; }
static uint64_t u_rd_u64(uint64_t va) { const uint64_t *p = (const uint64_t *)void_guest64_mapped(va, 8); return p ? *p : 0; }
static void u_wr_u64(uint64_t va, uint64_t v) { uint64_t *p = (uint64_t *)void_guest64_mapped(va, 8); if (p) *p = v; }

/* ---- screen ---- */
static int32_t g_screen_w = 1920, g_screen_h = 1080;
void void_window64_set_screen(int32_t w, int32_t h) { g_screen_w = w; g_screen_h = h; }

/* ---- classes ---- */
#define MAX_CLASSES 64
typedef struct { char name[64]; uint64_t proc; uint32_t style; int32_t wnd_extra; uint64_t cursor, icon, brush; int used; } class_t;
static class_t u_g_class[MAX_CLASSES];

static void u_lower_copy(char *out, size_t cap, const char *in) {
    size_t i = 0;
    for (; in[i] && i + 1 < cap; i++) out[i] = (char)((in[i] >= 'A' && in[i] <= 'Z') ? in[i] + 32 : in[i]);
    out[i] = 0;
}
static int u_read_ansi(char *out, size_t cap, uint64_t va) {
    for (size_t i = 0; i + 1 < cap; i++) {
        const char *p = (const char *)void_guest64_mapped(va + i, 1);
        if (!p) return -1;
        out[i] = *p;
        if (!*p) return 0;
    }
    out[cap - 1] = 0;
    return 0;
}
static int u_read_wide(char *out, size_t cap, uint64_t va) {
    for (size_t i = 0; i + 1 < cap; i++) {
        const uint16_t *p = (const uint16_t *)void_guest64_mapped(va + 2 * i, 2);
        if (!p) return -1;
        out[i] = *p < 0x80 ? (char)*p : '?';
        if (!*p) return 0;
    }
    out[cap - 1] = 0;
    return 0;
}
/* A class name argument is a string pointer or, below 0x10000, an atom. */
static int u_class_name(char *out, size_t cap, uint64_t arg, int wide) {
    if (arg < 0x10000) {
        if (arg >= 0xC000 && arg - 0xC000 < MAX_CLASSES && u_g_class[arg - 0xC000].used) { strncpy(out, u_g_class[arg - 0xC000].name, cap); return 0; }
        return -1;
    }
    char raw[64];
    if (wide ? u_read_wide(raw, sizeof raw, arg) : u_read_ansi(raw, sizeof raw, arg)) return -1;
    u_lower_copy(out, cap, raw);
    return 0;
}
static class_t *u_find_class(const char *lname) {
    for (int i = 0; i < MAX_CLASSES; i++) if (u_g_class[i].used && !strcmp(u_g_class[i].name, lname)) return &u_g_class[i];
    return NULL;
}
static uint64_t register_class(uint64_t name_va, int wide, uint64_t proc, uint32_t style, int32_t wnd_extra,
                               uint64_t icon, uint64_t cursor, uint64_t brush) {
    char n[64];
    if (name_va < 0x10000 || u_class_name(n, sizeof n, name_va, wide)) { u_error(ERR_INVALID_PARAMETER); return 0; }
    if (u_find_class(n)) { u_error(ERR_CLASS_EXISTS); return 0; }
    for (int i = 0; i < MAX_CLASSES; i++)
        if (!u_g_class[i].used) {
            class_t *k = &u_g_class[i];
            memset(k, 0, sizeof *k);
            strncpy(k->name, n, sizeof k->name - 1);
            k->proc = proc; k->style = style; k->wnd_extra = wnd_extra; k->icon = icon; k->cursor = cursor; k->brush = brush;
            k->used = 1;
            return 0xC000u + (uint64_t)i;
        }
    u_error(8);
    return 0;
}
static void u_RegisterClassExA(CPU *c) {            /* WNDCLASSEXA */
    uint64_t p = A0(c);
    c->rax = register_class(u_rd_u64(p + 64), 0, u_rd_u64(p + 8), (uint32_t)u_rd_i32(p + 4), u_rd_i32(p + 20), u_rd_u64(p + 32),
                            u_rd_u64(p + 40), u_rd_u64(p + 48));
}
static void u_RegisterClassW(CPU *c) {              /* WNDCLASSW */
    uint64_t p = A0(c);
    c->rax = register_class(u_rd_u64(p + 64), 1, u_rd_u64(p + 8), (uint32_t)u_rd_i32(p), u_rd_i32(p + 20), u_rd_u64(p + 32),
                            u_rd_u64(p + 40), u_rd_u64(p + 48));
}
static void u_UnregisterClassA(CPU *c) {
    char n[64];
    class_t *k = u_class_name(n, sizeof n, A0(c), 0) ? NULL : u_find_class(n);
    if (!k) { u_error(ERR_CLASS_DOES_NOT_EXIST); c->rax = 0; return; }
    k->used = 0;
    c->rax = 1;
}

/* ---- windows ---- */
#define MAX_WINDOWS 256
#define HWND_BASE 0x00010000ull
#define HWND_STEP 0x20ull
typedef struct {
    int used;
    class_t *cls;
    uint64_t proc, parent, userdata, id;
    uint32_t style, exstyle;
    int32_t x, y, w, h;
    int visible;
    char title[256];
    uint8_t extra[64];
} wnd_t;
static wnd_t u_g_wnd[MAX_WINDOWS];
static volatile uint64_t g_main_hwnd;                           /* the newest top-level window: where input goes */
static volatile int g_input_attached;

static wnd_t *u_by_hwnd(uint64_t h) {
    if (h < HWND_BASE || (h - HWND_BASE) % HWND_STEP) return NULL;
    uint64_t i = (h - HWND_BASE) / HWND_STEP;
    return i < MAX_WINDOWS && u_g_wnd[i].used ? &u_g_wnd[i] : NULL;
}
static uint64_t u_hwnd_of(const wnd_t *w) { return HWND_BASE + HWND_STEP * (uint64_t)(w - u_g_wnd); }

static uint64_t u_call_proc(CPU *c, wnd_t *w, uint32_t msg, uint64_t wp, uint64_t lp) {
    uint64_t args[4] = { u_hwnd_of(w), msg, wp, lp };
    return void_call_guest64(c, w->proc, args, 4, 0);
}
static uint64_t wnd_send(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    wnd_t *w = u_by_hwnd(hwnd);
    if (!w) { u_error(ERR_INVALID_WINDOW); return 0; }
    return u_call_proc(c, w, msg, wp, lp);
}

static uint64_t create_window(CPU *c, int wide) {
    uint32_t exstyle = (uint32_t)A0(c);
    uint64_t class_arg = A1(c), name_arg = A2(c);
    uint32_t style = (uint32_t)A3(c);
    int32_t x = (int32_t)USTK(c, 4), y = (int32_t)USTK(c, 5), w = (int32_t)USTK(c, 6), h = (int32_t)USTK(c, 7);
    uint64_t parent = USTK(c, 8), menu = USTK(c, 9), inst = USTK(c, 10), param = USTK(c, 11);
    char cn[64];
    if (u_class_name(cn, sizeof cn, class_arg, wide)) { u_error(ERR_CLASS_DOES_NOT_EXIST); return 0; }
    class_t *k = u_find_class(cn);
    if (!k) { u_error(ERR_CLASS_DOES_NOT_EXIST); return 0; }
    wnd_t *win = NULL;
    for (int i = 0; i < MAX_WINDOWS && !win; i++) if (!u_g_wnd[i].used) win = &u_g_wnd[i];
    if (!win) { u_error(8); return 0; }
    memset(win, 0, sizeof *win);
    win->used = 1; win->cls = k; win->proc = k->proc; win->parent = parent; win->style = style; win->exstyle = exstyle;
    win->id = menu;
    win->x = (uint32_t)x == CW_USEDEFAULT ? 0 : x;
    win->y = (uint32_t)y == CW_USEDEFAULT ? 0 : y;
    win->w = (uint32_t)w == CW_USEDEFAULT ? 640 : w;
    win->h = (uint32_t)h == CW_USEDEFAULT ? 480 : h;
    if (name_arg >= 0x10000) {
        if (wide) { char t[256]; if (!u_read_wide(t, sizeof t, name_arg)) strncpy(win->title, t, sizeof win->title - 1); }
        else (void)u_read_ansi(win->title, sizeof win->title, name_arg);
    }
    uint64_t cs = void_heap64_alloc(80, 1);                     /* CREATESTRUCT */
    if (!cs) { win->used = 0; u_error(8); return 0; }
    u_wr_u64(cs, param); u_wr_u64(cs + 8, inst); u_wr_u64(cs + 16, menu); u_wr_u64(cs + 24, parent);
    u_wr_i32(cs + 32, win->h); u_wr_i32(cs + 36, win->w); u_wr_i32(cs + 40, win->y); u_wr_i32(cs + 44, win->x);
    u_wr_i32(cs + 48, (int32_t)style); u_wr_u64(cs + 56, name_arg); u_wr_u64(cs + 64, class_arg); u_wr_i32(cs + 72, (int32_t)exstyle);
    uint64_t h_ = u_hwnd_of(win);
    uint64_t ok = u_call_proc(c, win, WM_NCCREATE, 0, cs);
    int fail = !ok;
    if (!fail) {
        u_call_proc(c, win, WM_NCCALCSIZE, 0, 0);
        fail = (int32_t)u_call_proc(c, win, WM_CREATE, 0, cs) == -1;
    }
    void_heap64_free(cs);
    if (fail) { win->used = 0; return 0; }
    if (style & WS_VISIBLE) win->visible = 1;
    if (!parent) g_main_hwnd = h_;
    fprintf(stderr, "[window] created %llx class %s title \"%s\" parent %llx style %x\n", (unsigned long long)h_, k->name, win->title,
            (unsigned long long)parent, style);
    return h_;
}
static void u_CreateWindowExA(CPU *c) { c->rax = create_window(c, 0); }
static void u_CreateWindowExW(CPU *c) { c->rax = create_window(c, 1); }

static void u_DestroyWindow(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    for (int i = 0; i < MAX_WINDOWS; i++)                       /* children first */
        if (u_g_wnd[i].used && u_g_wnd[i].parent == A0(c)) { CPU tmp = *c; tmp.rcx = u_hwnd_of(&u_g_wnd[i]); u_DestroyWindow(&tmp); }
    u_call_proc(c, w, WM_DESTROY, 0, 0);
    u_call_proc(c, w, WM_NCDESTROY, 0, 0);
    w->used = 0;
    c->rax = 1;
}

static void u_ShowWindow(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w) { c->rax = 0; return; }
    int show = (int32_t)A1(c) != 0;                              /* SW_HIDE */
    c->rax = (uint64_t)w->visible;
    if (w->visible != show) { w->visible = show; u_call_proc(c, w, WM_SHOWWINDOW, (uint64_t)show, 0); }
}
static void u_UpdateWindow(CPU *c) { c->rax = u_by_hwnd(A0(c)) != NULL; }
static void u_ValidateRect(CPU *c) { c->rax = 1; }

static void u_write_rect(uint64_t va, int32_t l, int32_t t, int32_t r, int32_t b) {
    u_wr_i32(va, l); u_wr_i32(va + 4, t); u_wr_i32(va + 8, r); u_wr_i32(va + 12, b);
}
static void u_GetClientRect(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w || !void_guest64_mapped(A1(c), 16)) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    u_write_rect(A1(c), 0, 0, w->w, w->h);
    c->rax = 1;
}
static void u_GetWindowRect(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w || !void_guest64_mapped(A1(c), 16)) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    u_write_rect(A1(c), w->x, w->y, w->x + w->w, w->y + w->h);
    c->rax = 1;
}
static void u_AdjustWindowRectEx(CPU *c) {
    uint64_t r = A0(c);
    uint32_t style = (uint32_t)A1(c);
    if (!void_guest64_mapped(r, 16)) { c->rax = 0; return; }
    int32_t l = u_rd_i32(r), t = u_rd_i32(r + 4), rr = u_rd_i32(r + 8), b = u_rd_i32(r + 12);
    if ((style & WS_CAPTION) == WS_CAPTION) t -= 23;            /* classic caption height */
    if (style & WS_THICKFRAME) { l -= 4; rr += 4; t -= 4; b += 4; }
    else if (style & WS_CAPTION) { l -= 1; rr += 1; t -= 1; b += 1; }
    u_write_rect(r, l, t, rr, b);
    c->rax = 1;
}
static void u_resized(CPU *c, wnd_t *w, int moved, int sized) {
    if (moved) u_call_proc(c, w, WM_MOVE, 0, (uint64_t)(uint32_t)((uint16_t)w->x | ((uint32_t)(uint16_t)w->y << 16)));
    if (sized) u_call_proc(c, w, WM_SIZE, 0, (uint64_t)(uint32_t)((uint16_t)w->w | ((uint32_t)(uint16_t)w->h << 16)));
}
static void u_MoveWindow(CPU *c) {                              /* hwnd, x, y, w, h, repaint */
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    int moved = w->x != (int32_t)A1(c) || w->y != (int32_t)A2(c);
    int sized = w->w != (int32_t)A3(c) || w->h != (int32_t)USTK(c, 4);
    w->x = (int32_t)A1(c); w->y = (int32_t)A2(c); w->w = (int32_t)A3(c); w->h = (int32_t)USTK(c, 4);
    u_resized(c, w, moved, sized);
    c->rax = 1;
}
static void u_SetWindowPos(CPU *c) {                            /* hwnd, after, x, y, cx, cy, flags */
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    uint32_t flags = (uint32_t)USTK(c, 6);
    int moved = 0, sized = 0;
    if (!(flags & 0x2)) { int32_t nx = (int32_t)A2(c), ny = (int32_t)A3(c); moved = nx != w->x || ny != w->y; w->x = nx; w->y = ny; }   /* SWP_NOMOVE */
    if (!(flags & 0x1)) { int32_t nw = (int32_t)USTK(c, 4), nh = (int32_t)USTK(c, 5); sized = nw != w->w || nh != w->h; w->w = nw; w->h = nh; }   /* SWP_NOSIZE */
    if (flags & 0x40) w->visible = 1;                           /* SWP_SHOWWINDOW */
    if (flags & 0x80) w->visible = 0;                           /* SWP_HIDEWINDOW */
    u_resized(c, w, moved, sized);
    c->rax = 1;
}
static void u_SetWindowTextW(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    if (u_read_wide(w->title, sizeof w->title, A1(c))) w->title[0] = 0;
    c->rax = 1;
}

#define GWL_WNDPROC (-4)
#define GWL_HINSTANCE (-6)
#define GWL_HWNDPARENT (-8)
#define GWL_ID (-12)
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define GWL_USERDATA (-21)
static uint64_t get_long(wnd_t *w, int32_t idx, int wide) {
    switch (idx) {
    case GWL_WNDPROC: return w->proc;
    case GWL_STYLE: return w->style;
    case GWL_EXSTYLE: return w->exstyle;
    case GWL_USERDATA: return w->userdata;
    case GWL_ID: return w->id;
    case GWL_HWNDPARENT: return w->parent;
    case GWL_HINSTANCE: return 0;
    default:
        if (idx >= 0 && (size_t)idx + (wide ? 8u : 4u) <= sizeof w->extra) {
            uint64_t v = 0; memcpy(&v, w->extra + idx, wide ? 8 : 4); return v;
        }
        u_error(ERR_INVALID_PARAMETER);
        return 0;
    }
}
static uint64_t set_long(wnd_t *w, int32_t idx, uint64_t v, int wide) {
    uint64_t old = get_long(w, idx, wide);
    switch (idx) {
    case GWL_WNDPROC: w->proc = v; break;
    case GWL_STYLE: w->style = (uint32_t)v; break;
    case GWL_EXSTYLE: w->exstyle = (uint32_t)v; break;
    case GWL_USERDATA: w->userdata = v; break;
    case GWL_ID: w->id = v; break;
    default:
        if (idx >= 0 && (size_t)idx + (wide ? 8u : 4u) <= sizeof w->extra) memcpy(w->extra + idx, &v, wide ? 8 : 4);
    }
    return old;
}
static void u_GetActiveWindow(CPU *c) { c->rax = g_main_hwnd; }
static void u_GetDesktopWindow(CPU *c) { c->rax = 0x10; }                    /* a handle that no window of ours has */
static void u_GetWindowNone(CPU *c) { c->rax = 0; }
static void u_GetWindowThreadProcessId(CPU *c) {
    uint32_t *pid = A1(c) ? (uint32_t *)void_guest64_mapped(A1(c), 4) : NULL;
    if (pid) *pid = 1;
    c->rax = 1;
}
static void u_GetWindowLongA(CPU *c) { wnd_t *w = u_by_hwnd(A0(c)); c->rax = w ? (uint32_t)get_long(w, (int32_t)A1(c), 0) : 0; if (!w) u_error(ERR_INVALID_WINDOW); }
static void u_GetWindowLongPtrA(CPU *c) { wnd_t *w = u_by_hwnd(A0(c)); c->rax = w ? get_long(w, (int32_t)A1(c), 1) : 0; if (!w) u_error(ERR_INVALID_WINDOW); }
static void u_SetWindowLongA(CPU *c) { wnd_t *w = u_by_hwnd(A0(c)); c->rax = w ? (uint32_t)set_long(w, (int32_t)A1(c), A2(c), 0) : 0; if (!w) u_error(ERR_INVALID_WINDOW); }
static void u_SetWindowLongPtrA(CPU *c) { wnd_t *w = u_by_hwnd(A0(c)); c->rax = w ? set_long(w, (int32_t)A1(c), A2(c), 1) : 0; if (!w) u_error(ERR_INVALID_WINDOW); }

static void u_ClientToScreen(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w || !void_guest64_mapped(A1(c), 8)) { c->rax = 0; return; }
    u_wr_i32(A1(c), u_rd_i32(A1(c)) + w->x); u_wr_i32(A1(c) + 4, u_rd_i32(A1(c) + 4) + w->y);
    c->rax = 1;
}
static void u_ScreenToClient(CPU *c) {
    wnd_t *w = u_by_hwnd(A0(c));
    if (!w || !void_guest64_mapped(A1(c), 8)) { c->rax = 0; return; }
    u_wr_i32(A1(c), u_rd_i32(A1(c)) - w->x); u_wr_i32(A1(c) + 4, u_rd_i32(A1(c) + 4) - w->y);
    c->rax = 1;
}

/* ---- messages ---- */
#define QCAP 1024
typedef struct { uint64_t hwnd; uint32_t msg; uint64_t wp, lp; uint32_t time; int32_t px, py; } qmsg_t;
static qmsg_t u_g_q[QCAP];
static unsigned g_qhead, g_qtail;
/* Platform threads post while a guest thread reads: one spin lock covers the ring (it is held for a few copies). */
static volatile char g_qlock;
static void q_lock(void) { while (__atomic_test_and_set(&g_qlock, __ATOMIC_ACQUIRE)) {} }
static void q_unlock(void) { __atomic_clear(&g_qlock, __ATOMIC_RELEASE); }
int void_window64_post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    q_lock();
    if (g_qtail - g_qhead >= QCAP) { q_unlock(); return -1; }
    qmsg_t *m = &u_g_q[g_qtail++ % QCAP];
    m->hwnd = hwnd; m->msg = msg; m->wp = wp; m->lp = lp; m->time = 0; m->px = m->py = 0;
    q_unlock();
    return 0;
}
static void u_PostMessageA(CPU *c) {
    if (!u_by_hwnd(A0(c)) && A0(c)) { u_error(ERR_INVALID_WINDOW); c->rax = 0; return; }
    c->rax = void_window64_post(A0(c), (uint32_t)A1(c), A2(c), A3(c)) == 0;
}
static void u_SendMessageA(CPU *c) { c->rax = wnd_send(c, A0(c), (uint32_t)A1(c), A2(c), A3(c)); }
static int wnd_peek_locked(CPU *c, int remove);
static int wnd_peek(CPU *c, int remove) {
    q_lock();
    int found = wnd_peek_locked(c, remove);
    q_unlock();
    return found;
}
static int wnd_peek_locked(CPU *c, int remove) {
    uint64_t msgp = A0(c), hwnd = A1(c);
    uint32_t lo = (uint32_t)A2(c), hi = (uint32_t)A3(c);
    for (unsigned i = g_qhead; i != g_qtail; i++) {
        qmsg_t *m = &u_g_q[i % QCAP];
        if (hwnd && m->hwnd != hwnd) continue;
        if ((lo || hi) && (m->msg < lo || m->msg > hi)) continue;
        uint8_t *o = (uint8_t *)void_guest64_mapped(msgp, 48);
        if (!o) { u_error(ERR_INVALID_PARAMETER); return 0; }
        memset(o, 0, 48);
        memcpy(o, &m->hwnd, 8); memcpy(o + 8, &m->msg, 4); memcpy(o + 16, &m->wp, 8); memcpy(o + 24, &m->lp, 8);
        memcpy(o + 32, &m->time, 4); memcpy(o + 36, &m->px, 4); memcpy(o + 40, &m->py, 4);
        if (remove) {                                          /* close the gap in the ring */
            for (unsigned j = i; j + 1 != g_qtail; j++) u_g_q[j % QCAP] = u_g_q[(j + 1) % QCAP];
            g_qtail--;
        }
        return 1;
    }
    return 0;
}
static void u_PeekMessage(CPU *c) { c->rax = wnd_peek(c, (USTK(c, 4) & 1) != 0); }   /* PM_REMOVE */
static void u_GetMessageA(CPU *c) {
    while (!wnd_peek(c, 1)) {
        if (!g_input_attached) void_host64_fatal("GetMessage would block: no platform event source is attached yet");
        void_sched64_sleep(2);
    }
    uint8_t *o = (uint8_t *)void_guest64_mapped(A0(c), 48);
    uint32_t m; memcpy(&m, o + 8, 4);
    c->rax = m != 0x0012;                                       /* WM_QUIT ends the loop */
}
static void u_WaitMessage(CPU *c) {
    if (!g_input_attached) void_host64_fatal("WaitMessage would block: no platform event source is attached yet");
    for (;;) {
        q_lock();
        int pending = g_qtail != g_qhead;
        q_unlock();
        if (pending) break;
        void_sched64_sleep(2);
    }
    c->rax = 1;
}
static void u_TranslateMessage(CPU *c) { c->rax = 0; }          /* no WM_CHAR synthesis from key messages yet */
static void u_DispatchMessage(CPU *c) {
    const uint8_t *m = (const uint8_t *)void_guest64_mapped(A0(c), 48);
    if (!m) { c->rax = 0; return; }
    uint64_t hwnd, wp, lp; uint32_t msg;
    memcpy(&hwnd, m, 8); memcpy(&msg, m + 8, 4); memcpy(&wp, m + 16, 8); memcpy(&lp, m + 24, 8);
    wnd_t *w = u_by_hwnd(hwnd);
    c->rax = w ? u_call_proc(c, w, msg, wp, lp) : 0;
}
static void u_DefWindowProc(CPU *c) {
    uint32_t msg = (uint32_t)A1(c);
    wnd_t *w = u_by_hwnd(A0(c));
    switch (msg) {
    case WM_NCCREATE: c->rax = 1; return;
    case WM_ERASEBKGND: c->rax = 1; return;
    case WM_CLOSE: { CPU t = *c; t.rcx = A0(c); u_DestroyWindow(&t); c->rax = 0; return; }
    case WM_GETTEXTLENGTH: c->rax = w ? strlen(w->title) : 0; return;
    case WM_GETTEXT: {
        size_t cap = (size_t)A2(c);
        char *d = (w && cap) ? (char *)void_guest64_mapped(A3(c), cap) : NULL;
        if (!d) { c->rax = 0; return; }
        size_t n = strlen(w->title); if (n >= cap) n = cap - 1;
        memcpy(d, w->title, n); d[n] = 0;
        c->rax = n;
        return;
    }
    case WM_SETTEXT: if (w) u_read_ansi(w->title, sizeof w->title, A3(c)); c->rax = 1; return;
    default: c->rax = 0;
    }
}

/* ---- device contexts, painting, cursor, metrics, misc ---- */
#define DC_BASE 0x00020000ull
static void u_GetDC(CPU *c) { c->rax = DC_BASE + (A0(c) & 0xFFFF); }
static void u_ReleaseDC(CPU *c) { c->rax = 1; }
static void u_WindowFromDC(CPU *c) { c->rax = A0(c) >= DC_BASE && A0(c) < DC_BASE + 0x10000 ? (A0(c) - DC_BASE) | 0x10000 : 0; }
static void u_BeginPaint(CPU *c) {                              /* PAINTSTRUCT: hdc, fErase, rcPaint ... (72 bytes) */
    wnd_t *w = u_by_hwnd(A0(c));
    uint8_t *p = (uint8_t *)void_guest64_mapped(A1(c), 72);
    if (!w || !p) { c->rax = 0; return; }
    memset(p, 0, 72);
    uint64_t dc = DC_BASE + (A0(c) & 0xFFFF);
    memcpy(p, &dc, 8);
    int32_t r[4] = { 0, 0, w->w, w->h };
    memcpy(p + 12, r, 16);
    c->rax = dc;
}
static void u_One(CPU *c) { c->rax = 1; }
static void u_Zero(CPU *c) { c->rax = 0; }

static int32_t g_cursor_x, g_cursor_y, g_cursor_count;

/* ---- platform input: key and button state for GetKeyState / GetAsyncKeyState, and the messages a window gets ---- */
static volatile uint8_t g_keys[256];
static volatile uint32_t g_mouse_buttons;
void void_input64_attach(void) { g_input_attached = 1; }
/* The set-1 scan code of a virtual key on a US layout (what MapVirtualKey gives), and whether it is an extended key. */
static uint32_t input_scancode(uint32_t vk, uint32_t *ext) {
    static const uint8_t letters[26] = { 0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                         0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C };
    *ext = 0;
    if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
    if (vk >= '1' && vk <= '9') return vk - '1' + 2;
    if (vk == '0') return 11;
    if (vk >= 0x70 && vk <= 0x79) return vk - 0x70 + 0x3B;                 /* F1-F10 */
    switch (vk) {
    case 0x1B: return 0x01;  case 0x08: return 0x0E;  case 0x09: return 0x0F;  case 0x0D: return 0x1C;
    case 0x20: return 0x39;  case 0x10: return 0x2A;  case 0x11: return 0x1D;  case 0x12: return 0x38;
    case 0x25: *ext = 1; return 0x4B;  case 0x26: *ext = 1; return 0x48;
    case 0x27: *ext = 1; return 0x4D;  case 0x28: *ext = 1; return 0x50;
    default: return 0;
    }
}
void void_input64_key(uint32_t vk, int down) {
    if (vk >= 256) return;
    int was = g_keys[vk] != 0;
    g_keys[vk] = down ? 0x80 : 0;
    uint64_t hwnd = g_main_hwnd;
    fprintf(stderr, "[input] key %u %s to window %llx\n", vk, down ? "down" : "up", (unsigned long long)hwnd);
    if (!hwnd) return;
    uint32_t ext = 0, scan = input_scancode(vk, &ext);          /* lParam: repeat, scan code, extended bit, previous/transition */
    uint64_t lp = 1u | (uint64_t)scan << 16 | (uint64_t)ext << 24 | (uint64_t)(down ? (was ? 0x40000000u : 0u) : 0xC0000000u);
    void_window64_post(hwnd, down ? 0x100u : 0x101u, vk, lp);   /* WM_KEYDOWN / WM_KEYUP */
    if (down) {                                                 /* WM_CHAR for what TranslateMessage would produce */
        uint32_t ch = vk >= 'A' && vk <= 'Z' ? vk + 32 : (vk >= '0' && vk <= '9') || vk == 0x20 ? vk : vk == 0x0D ? 0x0D : vk == 0x1B ? 0x1B : vk == 0x08 ? 0x08 : 0;
        if (ch) void_window64_post(hwnd, 0x102u, ch, lp);
    }
}
/* The pointer in client pixels and the buttons held (bit 0 left, 1 right, 2 middle). */
void void_input64_mouse(int32_t x, int32_t y, uint32_t buttons) {
    uint64_t hwnd = g_main_hwnd;
    uint64_t lp = (uint64_t)(uint16_t)y << 16 | (uint16_t)x;
    uint32_t changed = buttons ^ g_mouse_buttons, mk = (buttons & 1 ? 1u : 0) | (buttons & 2 ? 2u : 0) | (buttons & 4 ? 0x10u : 0);
    static const uint32_t vks[3] = { 1, 2, 4 }, downs[3] = { 0x201, 0x204, 0x207 };
    int moved = x != g_cursor_x || y != g_cursor_y;
    g_cursor_x = x; g_cursor_y = y; g_mouse_buttons = buttons;
    for (int i = 0; i < 3; i++) g_keys[vks[i]] = buttons >> i & 1 ? 0x80 : 0;
    if (!hwnd) return;
    if (moved) void_window64_post(hwnd, 0x200u, mk, lp);       /* WM_MOUSEMOVE */
    for (int i = 0; i < 3; i++)
        if (changed >> i & 1) void_window64_post(hwnd, downs[i] + (buttons >> i & 1 ? 0u : 1u), mk, lp);
}
/* The pointer as a fraction of the surface (0..1 on each axis), for a platform that does not know the window's size:
 * scaled to the main window's client area, which the swap chain stretches over the whole surface. */
void void_input64_pointer(float nx, float ny, uint32_t buttons) {
    wnd_t *w = u_by_hwnd(g_main_hwnd);
    int32_t cw = w && w->w > 0 ? w->w : 0, ch = w && w->h > 0 ? w->h : 0;
    if (!cw || !ch) return;
    nx = nx < 0 ? 0 : nx > 1 ? 1 : nx;
    ny = ny < 0 ? 0 : ny > 1 ? 1 : ny;
    int32_t x = (int32_t)(nx * (float)cw), y = (int32_t)(ny * (float)ch);
    void_input64_mouse(x < cw ? x : cw - 1, y < ch ? y : ch - 1, buttons);
}
static void u_GetKeyState(CPU *c) { uint32_t vk = (uint32_t)A0(c); c->rax = vk < 256 && g_keys[vk] ? 0x8000u : 0; }
static void u_GetCursorPos(CPU *c) {
    if (!void_guest64_mapped(A0(c), 8)) { u_error(ERR_INVALID_PARAMETER); c->rax = 0; return; }
    u_wr_i32(A0(c), g_cursor_x); u_wr_i32(A0(c) + 4, g_cursor_y);
    c->rax = 1;
}
static void u_SetCursorPos(CPU *c) { g_cursor_x = (int32_t)A0(c); g_cursor_y = (int32_t)A1(c); c->rax = 1; }
static void u_ShowCursor(CPU *c) { g_cursor_count += (uint32_t)A0(c) ? 1 : -1; c->rax = (uint32_t)g_cursor_count; }
static void u_GetCursorInfo(CPU *c) {                           /* CURSORINFO: cbSize, flags, hCursor, ptScreenPos */
    uint8_t *p = (uint8_t *)void_guest64_mapped(A0(c), 24);
    if (!p) { c->rax = 0; return; }
    uint32_t flags = g_cursor_count >= 0 ? 1 : 0;
    uint64_t h = 0x30001;
    memcpy(p + 4, &flags, 4); memcpy(p + 8, &h, 8); memcpy(p + 16, &g_cursor_x, 4); memcpy(p + 20, &g_cursor_y, 4);
    c->rax = 1;
}
static void u_Handle(CPU *c) { c->rax = 0x30001; }              /* LoadCursor, LoadIcon, LoadImage, LoadBitmap, brushes */

static void u_GetSystemMetrics(CPU *c) {
    switch ((int32_t)A0(c)) {
    case 0: case 16: case 61: case 78: c->rax = (uint32_t)g_screen_w; break;   /* CXSCREEN, CXFULLSCREEN, CXMAXIMIZED, CXVIRTUALSCREEN */
    case 1: case 17: case 62: case 79: c->rax = (uint32_t)g_screen_h; break;   /* CYSCREEN, CYFULLSCREEN, CYMAXIMIZED, CYVIRTUALSCREEN */
    case 4: c->rax = 23; break;                                 /* CYCAPTION */
    case 5: case 6: c->rax = 1; break;                          /* CXBORDER, CYBORDER */
    case 7: case 8: case 32: case 33: c->rax = 4; break;        /* dialog frame, sizing frame */
    case 11: case 12: c->rax = 32; break;                       /* icon size */
    case 15: c->rax = 20; break;                                /* CYMENU */
    case 19: c->rax = 1; break;                                 /* MOUSEPRESENT */
    case 43: c->rax = 3; break;                                 /* CMOUSEBUTTONS */
    case 80: c->rax = 1; break;                                 /* CMONITORS */
    case 81: c->rax = 1; break;                                 /* SAMEDISPLAYFORMAT */
    default: c->rax = 0;
    }
}
static void u_SystemParametersInfoW(CPU *c) {
    switch ((uint32_t)A0(c)) {
    case 0x30: if (void_guest64_mapped(A2(c), 16)) u_write_rect(A2(c), 0, 0, g_screen_w, g_screen_h); c->rax = 1; break;   /* SPI_GETWORKAREA */
    case 0x10: case 0x0E: if (void_guest64_mapped(A2(c), 4)) u_wr_i32(A2(c), 0); c->rax = 1; break;   /* screensaver / ... off */
    default: c->rax = 1;
    }
}
static void u_GetDoubleClickTime(CPU *c) { c->rax = 500; }
static void u_GetKeyNameTextW(CPU *c) {
    uint16_t *d = A2(c) > 1 ? (uint16_t *)void_guest64_mapped(A1(c), 2 * A2(c)) : NULL;
    if (!d) { c->rax = 0; return; }
    d[0] = 'K'; d[1] = 'e'; d[2] = 'y'; d[3] = 0;               /* a real key-name table comes with the input layer */
    c->rax = 3;
}
static void u_MessageBox(CPU *c) {
    char t[256] = "", cap[128] = "";
    if (A1(c) && c->rip != 0) { /* the text is ANSI or wide: the shims below set a flag through rax before calling */ }
    (void)t; (void)cap;
    c->rax = 1;                                                 /* IDOK */
}
static void u_MessageBoxA(CPU *c) {
    char t[512], cap[128];
    if (u_read_ansi(t, sizeof t, A1(c))) t[0] = 0;
    if (!A2(c) || u_read_ansi(cap, sizeof cap, A2(c))) cap[0] = 0;
    fprintf(stderr, "[messagebox] %s: %s\n", cap, t);
    c->rax = 1;
}
static void u_MessageBoxW(CPU *c) {
    char t[512], cap[128];
    if (u_read_wide(t, sizeof t, A1(c))) t[0] = 0;
    if (!A2(c) || u_read_wide(cap, sizeof cap, A2(c))) cap[0] = 0;
    fprintf(stderr, "[messagebox] %s: %s\n", cap, t);
    c->rax = 1;
}
static void u_SetRect(CPU *c) {
    if (!void_guest64_mapped(A0(c), 16)) { c->rax = 0; return; }
    u_write_rect(A0(c), (int32_t)A1(c), (int32_t)A2(c), (int32_t)A3(c), (int32_t)USTK(c, 4));
    c->rax = 1;
}
static void u_PtInRect(CPU *c) {                                /* the POINT arrives packed in rdx */
    int32_t px = (int32_t)(uint32_t)A1(c), py = (int32_t)(uint32_t)(A1(c) >> 32);
    if (!void_guest64_mapped(A0(c), 16)) { c->rax = 0; return; }
    c->rax = px >= u_rd_i32(A0(c)) && px < u_rd_i32(A0(c) + 8) && py >= u_rd_i32(A0(c) + 4) && py < u_rd_i32(A0(c) + 12);
}
static void u_DrawText(CPU *c) { c->rax = 16; }                 /* the text height; nothing is drawn */

/* ---- gdi32: handles and measurements without drawing ---- */
static void g_GetDeviceCaps(CPU *c) {
    switch ((int32_t)A1(c)) {
    case 8: c->rax = (uint32_t)g_screen_w; break;               /* HORZRES */
    case 10: c->rax = (uint32_t)g_screen_h; break;              /* VERTRES */
    case 12: c->rax = 32; break;                                /* BITSPIXEL */
    case 14: c->rax = 1; break;                                 /* PLANES */
    case 88: case 90: c->rax = 96; break;                       /* LOGPIXELSX/Y */
    default: c->rax = 0;
    }
}
static void g_SelectObject(CPU *c) { c->rax = 0x30002; }        /* the previous object: a stock handle */
static void g_GetTextMetricsW(CPU *c) {                         /* TEXTMETRICW, 60 bytes */
    uint8_t *p = (uint8_t *)void_guest64_mapped(A1(c), 60);
    if (!p) { c->rax = 0; return; }
    memset(p, 0, 60);
    int32_t v[7] = { 16, 13, 3, 0, 4, 7, 14 };                  /* height, ascent, descent, ext. leading, int. leading, avg/max char width */
    memcpy(p, v, 28);
    int32_t weight = 400; memcpy(p + 28, &weight, 4);
    c->rax = 1;
}
static void g_GetGlyphIndicesW(CPU *c) {                        /* hdc, str, count, out, flags: glyph = code unit */
    int32_t n = (int32_t)A2(c);
    const uint16_t *s = n > 0 ? (const uint16_t *)void_guest64_mapped(A1(c), 2 * (uint64_t)n) : NULL;
    uint16_t *o = n > 0 ? (uint16_t *)void_guest64_mapped(A3(c), 2 * (uint64_t)n) : NULL;
    if (!s || !o) { c->rax = (uint32_t)-1; return; }
    memcpy(o, s, 2 * (size_t)n);
    c->rax = (uint32_t)n;
}
static void g_GetGlyphIndicesA(CPU *c) {
    int32_t n = (int32_t)A2(c);
    const uint8_t *s = n > 0 ? (const uint8_t *)void_guest64_mapped(A1(c), (uint64_t)n) : NULL;
    uint16_t *o = n > 0 ? (uint16_t *)void_guest64_mapped(A3(c), 2 * (uint64_t)n) : NULL;
    if (!s || !o) { c->rax = (uint32_t)-1; return; }
    for (int32_t i = 0; i < n; i++) o[i] = s[i];
    c->rax = (uint32_t)n;
}
static void g_Prev0(CPU *c) { c->rax = 0; }
static void g_SetBkMode(CPU *c) { c->rax = 1; }                 /* previous: OPAQUE */

/* ---- shell32 / advapi32 / ole32 odds and ends ---- */
static void a_GetUserNameA(CPU *c) {
    uint32_t *len = (uint32_t *)void_guest64_mapped(A1(c), 4);
    char *d = len ? (char *)void_guest64_mapped(A0(c), *len) : NULL;
    if (!d || *len < 7) { if (len) *len = 7; u_error(122); c->rax = 0; return; }
    memcpy(d, "player", 7);
    *len = 7;
    c->rax = 1;
}
static void a_RegOpenKeyExA(CPU *c) { c->rax = 2; }             /* ERROR_FILE_NOT_FOUND: no registry yet */
static void a_RegCreateKeyExA(CPU *c) { c->rax = 5; }           /* ERROR_ACCESS_DENIED */
static void a_RegSetValueExA(CPU *c) { c->rax = 6; }            /* ERROR_INVALID_HANDLE */
static void a_RegCloseKey(CPU *c) { c->rax = 0; }

void void_user32_64_register(void) {
    static const struct { const char *dll, *name; void_shim64_fn fn; } t[] = {
        {"user32.dll", "RegisterClassExA", u_RegisterClassExA}, {"user32.dll", "RegisterClassW", u_RegisterClassW},
        {"user32.dll", "UnregisterClassA", u_UnregisterClassA},
        {"user32.dll", "CreateWindowExA", u_CreateWindowExA}, {"user32.dll", "CreateWindowExW", u_CreateWindowExW},
        {"user32.dll", "DestroyWindow", u_DestroyWindow}, {"user32.dll", "ShowWindow", u_ShowWindow},
        {"user32.dll", "UpdateWindow", u_UpdateWindow}, {"user32.dll", "ValidateRect", u_ValidateRect},
        {"user32.dll", "GetClientRect", u_GetClientRect}, {"user32.dll", "GetWindowRect", u_GetWindowRect},
        {"user32.dll", "AdjustWindowRectEx", u_AdjustWindowRectEx}, {"user32.dll", "MoveWindow", u_MoveWindow},
        {"user32.dll", "SetWindowPos", u_SetWindowPos}, {"user32.dll", "SetWindowTextW", u_SetWindowTextW},
        {"user32.dll", "GetActiveWindow", u_GetActiveWindow}, {"user32.dll", "GetTopWindow", u_GetActiveWindow},
        {"user32.dll", "GetDesktopWindow", u_GetDesktopWindow}, {"user32.dll", "GetWindow", u_GetWindowNone},
        {"user32.dll", "GetWindowThreadProcessId", u_GetWindowThreadProcessId},
        {"user32.dll", "GetWindowLongA", u_GetWindowLongA}, {"user32.dll", "GetWindowLongPtrA", u_GetWindowLongPtrA},
        {"user32.dll", "SetWindowLongA", u_SetWindowLongA}, {"user32.dll", "SetWindowLongPtrA", u_SetWindowLongPtrA},
        {"user32.dll", "ClientToScreen", u_ClientToScreen}, {"user32.dll", "ScreenToClient", u_ScreenToClient},
        {"user32.dll", "PostMessageA", u_PostMessageA}, {"user32.dll", "SendMessageA", u_SendMessageA},
        {"user32.dll", "PeekMessageA", u_PeekMessage}, {"user32.dll", "PeekMessageW", u_PeekMessage},
        {"user32.dll", "GetMessageA", u_GetMessageA}, {"user32.dll", "WaitMessage", u_WaitMessage},
        {"user32.dll", "TranslateMessage", u_TranslateMessage}, {"user32.dll", "DispatchMessageA", u_DispatchMessage},
        {"user32.dll", "DispatchMessageW", u_DispatchMessage}, {"user32.dll", "DefWindowProcA", u_DefWindowProc},
        {"user32.dll", "GetDC", u_GetDC}, {"user32.dll", "ReleaseDC", u_ReleaseDC}, {"user32.dll", "WindowFromDC", u_WindowFromDC},
        {"user32.dll", "BeginPaint", u_BeginPaint}, {"user32.dll", "EndPaint", u_One},
        {"user32.dll", "GetCursorPos", u_GetCursorPos}, {"user32.dll", "SetCursorPos", u_SetCursorPos},
        {"user32.dll", "ShowCursor", u_ShowCursor}, {"user32.dll", "ClipCursor", u_One},
        {"user32.dll", "GetCursorInfo", u_GetCursorInfo},
        {"user32.dll", "LoadCursorA", u_Handle}, {"user32.dll", "LoadCursorW", u_Handle}, {"user32.dll", "LoadIconA", u_Handle},
        {"user32.dll", "LoadImageA", u_Handle}, {"user32.dll", "LoadBitmapW", u_Handle}, {"user32.dll", "GetSysColorBrush", u_Handle},
        {"user32.dll", "GetSystemMetrics", u_GetSystemMetrics}, {"user32.dll", "SystemParametersInfoW", u_SystemParametersInfoW},
        {"user32.dll", "GetDoubleClickTime", u_GetDoubleClickTime}, {"user32.dll", "GetKeyNameTextW", u_GetKeyNameTextW},
        {"user32.dll", "GetKeyState", u_GetKeyState}, {"user32.dll", "GetAsyncKeyState", u_GetKeyState},
        {"user32.dll", "RegisterRawInputDevices", u_One}, {"user32.dll", "GetRawInputData", u_Zero},
        {"user32.dll", "MessageBoxA", u_MessageBoxA}, {"user32.dll", "MessageBoxW", u_MessageBoxW},
        {"user32.dll", "SetRect", u_SetRect}, {"user32.dll", "PtInRect", u_PtInRect},
        {"user32.dll", "DrawTextA", u_DrawText}, {"user32.dll", "DrawTextW", u_DrawText}, {"user32.dll", "DrawTextExA", u_DrawText},
        {"user32.dll", "DrawTextExW", u_DrawText}, {"user32.dll", "FillRect", u_One}, {"user32.dll", "FrameRect", u_One},
        {"user32.dll", "DrawFocusRect", u_One}, {"user32.dll", "DrawFrameControl", u_One}, {"user32.dll", "DrawCaption", u_One},
        {"user32.dll", "DrawIconEx", u_One}, {"user32.dll", "SetLayeredWindowAttributes", u_One},
        {"gdi32.dll", "CreateCompatibleDC", u_GetDC}, {"gdi32.dll", "DeleteDC", u_One}, {"gdi32.dll", "DeleteObject", u_One},
        {"gdi32.dll", "GetDeviceCaps", g_GetDeviceCaps}, {"gdi32.dll", "CreateFontIndirectW", u_Handle},
        {"gdi32.dll", "CreateSolidBrush", u_Handle}, {"gdi32.dll", "GetStockObject", u_Handle},
        {"gdi32.dll", "SelectObject", g_SelectObject}, {"gdi32.dll", "GetObjectA", g_Prev0}, {"gdi32.dll", "GetObjectW", g_Prev0},
        {"gdi32.dll", "GetTextMetricsW", g_GetTextMetricsW}, {"gdi32.dll", "GetGlyphIndicesW", g_GetGlyphIndicesW},
        {"gdi32.dll", "GetGlyphIndicesA", g_GetGlyphIndicesA}, {"gdi32.dll", "SetBkMode", g_SetBkMode},
        {"gdi32.dll", "SetTextAlign", g_Prev0}, {"gdi32.dll", "SetTextColor", g_Prev0},
        {"gdi32.dll", "BitBlt", u_One}, {"gdi32.dll", "StretchBlt", u_One},
        {"advapi32.dll", "GetUserNameA", a_GetUserNameA}, {"advapi32.dll", "RegOpenKeyExA", a_RegOpenKeyExA},
        {"advapi32.dll", "RegCloseKey", a_RegCloseKey}, {"advapi32.dll", "RegQueryValueExA", a_RegSetValueExA},
        {"advapi32.dll", "RegEnumKeyExA", a_RegSetValueExA}, {"advapi32.dll", "RegQueryInfoKeyA", a_RegSetValueExA},
        {"advapi32.dll", "RegCreateKeyExA", a_RegCreateKeyExA}, {"advapi32.dll", "RegSetValueExA", a_RegSetValueExA},
    };
    (void)u_MessageBox;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register(t[i].dll, t[i].name, t[i].fn);
}
