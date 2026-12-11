/* The D3DX effect framework for the 64-bit host (ID3DXEffect, ID3DXEffectCompiler), on top of host64_d3dx.c.
 *
 * Stage 1, what this file does: it reads the effect source (HLSL with techniques, passes, samplers, annotations and
 * semantics) into a model of parameters, techniques and passes, and answers the whole base-effect interface from that
 * model: descriptions, handles, lookup by name and semantic, annotations, and the Set/Get calls that store values.
 * Begin/BeginPass/EndPass/End and CommitChanges succeed and apply nothing yet.
 *
 * What it does not do yet: compile the shaders of a pass (vs_3_0/ps_3_0 entries, with their literal arguments), set
 * pass render states and shader constants on the device, and read fxc binary effects. The compile step goes through
 * void_fx64_compile (declared in host64.h): the desktop runner has no HLSL compiler, the Android build uses vkd3d.
 *
 * Handles (D3DXHANDLE) are guest addresses of NUL-terminated names, one allocation per object, so a handle also works
 * as a name; a handle the model does not know is read as a name. */
#include "host64.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* HOST64_TRACE_FX, read once: getenv walks the environment, and the effect calls are per draw. */
static int fx_tracing(void) { static int v = -1; if (v < 0) v = getenv("HOST64_TRACE_FX") != NULL; return v; }

#define FX_MAX_PARAMS 512
#define FX_MAX_TECHS 64
#define FX_MAX_PASSES 16
#define FX_MAX_STATES 48
#define FX_MAX_ANN 16

enum { FXC_SCALAR = 0, FXC_VECTOR, FXC_MATRIX_ROWS, FXC_MATRIX_COLUMNS, FXC_OBJECT, FXC_STRUCT };
enum { FXT_VOID = 0, FXT_BOOL, FXT_INT, FXT_FLOAT, FXT_STRING, FXT_TEXTURE, FXT_TEXTURE1D, FXT_TEXTURE2D, FXT_TEXTURE3D,
       FXT_TEXTURECUBE, FXT_SAMPLER, FXT_SAMPLER1D, FXT_SAMPLER2D, FXT_SAMPLER3D, FXT_SAMPLERCUBE };

typedef struct fx_param fx_param;
typedef struct { char name[48]; char value[200]; } fx_state;
typedef struct { char name[48]; char text[160]; int is_string; } fx_ann;
struct fx_param {
    char name[64], semantic[48];
    int cls, type, rows, cols, elems;           /* elems 0 = not an array */
    uint32_t bytes;
    float *val;                                 /* rows*cols*max(1,elems) 4-byte values, as the application set them */
    uint64_t handle;                            /* guest name string */
    uint64_t texture;                           /* a texture parameter: what SetTexture stored */
    int touched;                                /* the game set or read a value: until then the device keeps the game's own constants */
    int has_default;                            /* the source gives it a value (`= 1000.0f;`): uploaded like a set one */
    char sampler_texture[64];                   /* a sampler: the texture parameter it reads */
    int nann; fx_ann ann[FX_MAX_ANN];
    uint64_t *elem_handles;                     /* handles of the array elements, made on first use */
    int nsstates; fx_state sstates[16];         /* a sampler: its sampler_state assignments */
};
typedef struct {
    char name[48];
    uint64_t handle;
    int nstates; fx_state states[FX_MAX_STATES];
    int nann; fx_ann ann[FX_MAX_ANN];
    char vs_entry[64], ps_entry[64], vs_profile[16], ps_profile[16], vs_args[160], ps_args[160];
    struct fx_shader_s *vs_sh, *ps_sh; int vs_done, ps_done;    /* fx_compiled's answer, looked up once */
} fx_pass;
typedef struct {
    char name[48];
    uint64_t handle;
    int npasses; fx_pass *passes;
    int nann; fx_ann ann[FX_MAX_ANN];
} fx_tech;
typedef struct { char name[64]; char *ret; char *params; char ret_sem[48]; } fx_func;
typedef struct fx_shader_s { uint8_t *code; size_t size; char key[320]; int nconst; struct { char name[64]; int regset, index, count; } *consts; uint64_t guest_code, guest_shader, device; } fx_shader;
typedef struct { char *name; char *data; size_t size; } fx_include;
typedef struct {
    char *source; size_t source_len;            /* what the game handed over */
    char *clean;                                /* the source without what only the effect framework reads */
    int nparams; fx_param *params;
    int ntechs; fx_tech *techs;
    int nfuncs; fx_func *funcs;
    int nmacros; char **macro_names, **macro_values;
    int nincludes; fx_include *includes;
    uint64_t creator;
} fx_model;
typedef struct {
    fx_model *m;
    uint64_t device;
    int current;                                /* technique index */
    int in_effect, in_pass, pass;
    fx_shader *vs, *ps;                         /* the compiled shaders of the pass in progress */
    uint32_t generation, uploaded;              /* value changes since the last constant upload */
    uint64_t manager;                           /* the ID3DXEffectStateManager the game set, which receives every state change in the device's place */
} fx_effect;

/* A state change of a pass goes to the game's ID3DXEffectStateManager when it set one (the game's own code then decides what
 * the device sees), otherwise to the device. Device slot -> manager slot. The manager's methods, in d3dx9effect.h order:
 * 3 SetTransform, 4 SetMaterial, 5 SetLight, 6 LightEnable, 7 SetRenderState, 8 SetTexture, 9 SetTextureStageState,
 * 10 SetSamplerState, 11 SetNPatchMode, 12 SetFVF, 13 SetVertexShader, 14-16 SetVertexShaderConstantF/I/B,
 * 17 SetPixelShader, 18-20 SetPixelShaderConstantF/I/B. */
static uint64_t fx_state_call(CPU *c, fx_effect *e, int device_slot, const uint64_t *av, int n) {
    static const struct { int dev, mgr; } map[] = {
        { 57, 7 }, { 69, 10 }, { 65, 8 }, { 92, 13 }, { 107, 17 }, { 94, 14 }, { 109, 18 }, { 98, 16 }, { 113, 20 }, { 96, 15 }, { 111, 19 },
    };
    if (e->manager)
        for (size_t i = 0; i < sizeof map / sizeof *map; i++)
            if (map[i].dev == device_slot) {
                if (fx_tracing()) {
                    const uint64_t *mo = (const uint64_t *)void_guest64_mapped(e->manager, 16);
                    fprintf(stderr, "[fx] manager %llx (field 8 = %llx) slot %d (%llx %llx %llx)\n", (unsigned long long)e->manager,
                            mo ? (unsigned long long)mo[1] : 0ull, map[i].mgr, n > 0 ? (unsigned long long)av[0] : 0ull,
                            n > 1 ? (unsigned long long)av[1] : 0ull, n > 2 ? (unsigned long long)av[2] : 0ull);
                }
                return tx_com(c, e->manager, map[i].mgr, av, n);
            }
    return tx_com(c, e->device, device_slot, av, n);
}

static int fx_ci(const char *a, const char *b) {
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) break;
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* ------------------------------------------------------------------------------------------------- tokens */
typedef struct { const char *s; size_t n; } fx_tok;
typedef struct { char *text; size_t len, pos; } fx_lex;

/* The text the parser reads: comments and # lines become spaces (newlines stay), so offsets match the source. */
static char *fx_strip(const char *src, size_t n) {
    char *o = (char *)malloc(n + 1);
    int bol = 1;
    memcpy(o, src, n);
    o[n] = 0;
    for (size_t i = 0; i < n;) {
        char ch = src[i];
        if (ch == '/' && i + 1 < n && src[i + 1] == '/') { while (i < n && src[i] != '\n') o[i++] = ' '; continue; }
        if (ch == '/' && i + 1 < n && src[i + 1] == '*') {
            size_t e = i + 2;
            while (e + 1 < n && !(src[e] == '*' && src[e + 1] == '/')) e++;
            e = e + 2 < n ? e + 2 : n;
            for (; i < e; i++) if (o[i] != '\n') o[i] = ' ';
            continue;
        }
        if (bol && ch == '#') {
            while (i < n && src[i] != '\n') { if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') { o[i++] = ' '; } o[i++] = ' '; }
            continue;
        }
        if (ch == '"') { i++; while (i < n && src[i] != '"') i++; if (i < n) i++; bol = 0; continue; }
        if (ch == '\n') bol = 1; else if (ch != ' ' && ch != '\t' && ch != '\r') bol = 0;
        i++;
    }
    return o;
}
static void fx_ws(fx_lex *l) { while (l->pos < l->len && isspace((unsigned char)l->text[l->pos])) l->pos++; }
static int fx_ident_ch(char c) { return isalnum((unsigned char)c) || c == '_'; }
/* Next token: identifier/number run, a string literal, or one punctuation char; n == 0 at the end. */
static fx_tok fx_next(fx_lex *l) {
    fx_tok t = { NULL, 0 };
    fx_ws(l);
    if (l->pos >= l->len) return t;
    t.s = l->text + l->pos;
    char c = l->text[l->pos];
    if (fx_ident_ch(c) || c == '.') {
        size_t i = l->pos;
        while (i < l->len && (fx_ident_ch(l->text[i]) || l->text[i] == '.')) i++;
        t.n = i - l->pos; l->pos = i; return t;
    }
    if (c == '"') {
        size_t i = l->pos + 1;
        while (i < l->len && l->text[i] != '"') i++;
        if (i < l->len) i++;
        t.n = i - l->pos; l->pos = i; return t;
    }
    t.n = 1; l->pos++;
    return t;
}
static fx_tok fx_peek(fx_lex *l) { size_t p = l->pos; fx_tok t = fx_next(l); l->pos = p; return t; }
static int fx_is(fx_tok t, const char *s) { size_t n = strlen(s); return t.n == n && !memcmp(t.s, s, n); }
static int fx_ieq(fx_tok t, const char *s) { size_t n = strlen(s); if (t.n != n) return 0; for (size_t i = 0; i < n; i++) if (tolower((unsigned char)t.s[i]) != tolower((unsigned char)s[i])) return 0; return 1; }
static void fx_copy(char *dst, size_t cap, fx_tok t) { size_t n = t.n < cap - 1 ? t.n : cap - 1; memcpy(dst, t.s, n); dst[n] = 0; }

/* The tokens up to a closing `close` at depth 0 (the opener was read), joined with single spaces, into `out`. */
static void fx_collect(fx_lex *l, char open, char close, char *out, size_t cap) {
    int depth = 1;
    size_t j = 0;
    for (;;) {
        fx_tok t = fx_next(l);
        if (!t.n) break;
        if (t.n == 1 && t.s[0] == open) depth++;
        if (t.n == 1 && t.s[0] == close && --depth == 0) break;
        if (out && j + t.n + 2 < cap) { if (j) out[j++] = ' '; memcpy(out + j, t.s, t.n); j += t.n; }
    }
    if (out) out[j] = 0;
}
static void fx_skip_braces(fx_lex *l) {        /* after the '{' */
    int depth = 1;
    while (depth) { fx_tok t = fx_next(l); if (!t.n) return; if (t.s[0] == '{' && t.n == 1) depth++; else if (t.s[0] == '}' && t.n == 1) depth--; }
}

/* `< type name = value; ... >`: after the '<'. */
static int fx_annotations(fx_lex *l, fx_ann *ann) {
    int n = 0;
    for (;;) {
        fx_tok t = fx_next(l);
        if (!t.n || fx_is(t, ">")) break;
        fx_tok name = fx_next(l);                       /* type then name */
        name = fx_next(l);
        char buf[160] = "";
        fx_tok eq = fx_next(l);
        if (fx_is(eq, "=")) {
            size_t j = 0;
            for (;;) { fx_tok v = fx_next(l); if (!v.n || fx_is(v, ";")) break; if (j + v.n + 1 < sizeof buf) { memcpy(buf + j, v.s, v.n); j += v.n; buf[j] = 0; } }
        }
        if (n < FX_MAX_ANN) {
            fx_ann *a = &ann[n++];
            fx_copy(a->name, sizeof a->name, name);
            a->is_string = buf[0] == '"';
            if (a->is_string) { size_t k = strlen(buf); if (k >= 2) { memmove(buf, buf + 1, k - 2); buf[k - 2] = 0; } }
            snprintf(a->text, sizeof a->text, "%s", buf);
        }
    }
    return n;
}

/* ------------------------------------------------------------------------------------------------- types */
static int fx_type_of(fx_tok t, int *cls, int *type, int *rows, int *cols) {
    char s[32]; fx_copy(s, sizeof s, t);
    for (char *p = s; *p; p++) *p = (char)tolower((unsigned char)*p);
    *rows = *cols = 1; *cls = FXC_SCALAR;
    if (!strcmp(s, "texture") || !strcmp(s, "texture2d")) { *cls = FXC_OBJECT; *type = FXT_TEXTURE; return 1; }
    if (!strcmp(s, "texture3d")) { *cls = FXC_OBJECT; *type = FXT_TEXTURE3D; return 1; }
    if (!strcmp(s, "texturecube")) { *cls = FXC_OBJECT; *type = FXT_TEXTURECUBE; return 1; }
    if (!strcmp(s, "sampler") || !strcmp(s, "sampler2d")) { *cls = FXC_OBJECT; *type = FXT_SAMPLER2D; return 1; }
    if (!strcmp(s, "sampler1d")) { *cls = FXC_OBJECT; *type = FXT_SAMPLER1D; return 1; }
    if (!strcmp(s, "sampler3d")) { *cls = FXC_OBJECT; *type = FXT_SAMPLER3D; return 1; }
    if (!strcmp(s, "samplercube")) { *cls = FXC_OBJECT; *type = FXT_SAMPLERCUBE; return 1; }
    if (!strcmp(s, "string")) { *cls = FXC_OBJECT; *type = FXT_STRING; return 1; }
    const char *base = NULL; int bt = 0;
    if (!strncmp(s, "float", 5)) { base = s + 5; bt = FXT_FLOAT; }
    else if (!strncmp(s, "half", 4)) { base = s + 4; bt = FXT_FLOAT; }
    else if (!strncmp(s, "double", 6)) { base = s + 6; bt = FXT_FLOAT; }
    else if (!strncmp(s, "int", 3)) { base = s + 3; bt = FXT_INT; }
    else if (!strncmp(s, "uint", 4)) { base = s + 4; bt = FXT_INT; }
    else if (!strncmp(s, "bool", 4)) { base = s + 4; bt = FXT_BOOL; }
    if (!base) return 0;
    *type = bt;
    if (!*base) return 1;
    if (isdigit((unsigned char)base[0]) && !base[1]) { *cls = FXC_VECTOR; *cols = base[0] - '0'; return *cols >= 1 && *cols <= 4; }
    if (isdigit((unsigned char)base[0]) && base[1] == 'x' && isdigit((unsigned char)base[2]) && !base[3]) {
        *cls = FXC_MATRIX_COLUMNS; *rows = base[0] - '0'; *cols = base[2] - '0';
        return *rows >= 1 && *rows <= 4 && *cols >= 1 && *cols <= 4;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------------- parse */
static uint64_t fx_name_handle(const char *name) {
    size_t n = strlen(name) + 1;
    uint64_t h = void_heap64_alloc(n, 1);
    char *p = (char *)void_guest64_mapped(h, n);
    if (p) memcpy(p, name, n);
    return h;
}

static fx_param *fx_add_param(fx_model *m, const char *name) {
    if (m->nparams >= FX_MAX_PARAMS) return NULL;
    fx_param *p = &m->params[m->nparams++];
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%s", name);
    p->handle = fx_name_handle(name);
    return p;
}
/* A parameter's default from its initializer (`= 1000.0f`, `= { 1.0f, 1.0f, 0.01f }`, `= float3(1, 1, 1)`, `= true`):
 * the numbers in order. D3DX uploads these at BeginPass. Without them a game that reads a default to scale it, or
 * never sets the parameter, gets 0: a radius of 0 and a scale of 1/0 made the ambient occlusion pass NaN, and the
 * whole lit scene came out black. */
static void fx_default(fx_param *p, const char *text, size_t n) {
    if (!p->val || p->cls == FXC_OBJECT || p->cls == FXC_STRUCT) return;
    uint32_t cap = p->bytes / 4, k = 0;
    int neg = 0;
    for (size_t i = 0; i < n && k < cap;) {
        char ch = text[i];
        if (ch == '-') { neg = 1; i++; continue; }
        if (isdigit((unsigned char)ch) || (ch == '.' && i + 1 < n && isdigit((unsigned char)text[i + 1]))) {
            char num[64]; size_t j = 0;
            while (i < n && j + 1 < sizeof num && (isalnum((unsigned char)text[i]) || text[i] == '.' ||
                   ((text[i] == '-' || text[i] == '+') && j && (num[j - 1] == 'e' || num[j - 1] == 'E')))) num[j++] = text[i++];
            num[j] = 0;
            double v = strtod(num, NULL);
            if (neg) v = -v;
            if (p->type == FXT_FLOAT) p->val[k++] = (float)v;
            else { int32_t iv = (int32_t)v; memcpy(&p->val[k++], &iv, 4); }
            neg = 0;
            continue;
        }
        if (isalpha((unsigned char)ch) || ch == '_') {
            size_t j = i;
            while (j < n && (isalnum((unsigned char)text[j]) || text[j] == '_')) j++;
            int is_true = j - i == 4 && !strncmp(text + i, "true", 4), is_false = j - i == 5 && !strncmp(text + i, "false", 5);
            if (is_true || is_false) {
                if (p->type == FXT_FLOAT) p->val[k++] = is_true ? 1.0f : 0.0f;
                else { int32_t iv = is_true; memcpy(&p->val[k++], &iv, 4); }
            }
            i = j;                                              /* a constructor's type name (float3) or a symbol */
            neg = 0;
            continue;
        }
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '(' && ch != '{') neg = 0;
        i++;
    }
    if (k) p->has_default = 1;
}
static void fx_size_param(fx_param *p) {
    uint32_t per = p->cls == FXC_OBJECT ? 0 : (uint32_t)(p->rows * p->cols);
    uint32_t n = per * (uint32_t)(p->elems ? p->elems : 1);
    p->bytes = n * 4;
    if (n) p->val = (float *)calloc(n, 4);
}

static void fx_parse_pass(fx_lex *l, fx_pass *ps) {            /* after the '{' */
    for (;;) {
        fx_tok t = fx_next(l);
        if (!t.n || fx_is(t, "}")) break;
        char name[48]; fx_copy(name, sizeof name, t);
        fx_tok eq = fx_next(l);
        if (!fx_is(eq, "=")) { continue; }
        char value[200] = "";
        size_t j = 0;
        int depth = 0;
        for (;;) {
            fx_tok v = fx_next(l);
            if (!v.n) break;
            if (v.n == 1 && (v.s[0] == '(' || v.s[0] == '{')) depth++;
            if (v.n == 1 && (v.s[0] == ')' || v.s[0] == '}')) depth--;
            if (v.n == 1 && v.s[0] == ';' && depth <= 0) break;
            if (j + v.n + 2 < sizeof value) { if (j) value[j++] = ' '; memcpy(value + j, v.s, v.n); j += v.n; value[j] = 0; }
        }
        if (!fx_ci(name, "VertexShader") || !fx_ci(name, "PixelShader")) {
            int vs = !fx_ci(name, "VertexShader");
            char profile[16] = "", entry[64] = "", args[160] = "";
            if (!strncmp(value, "compile ", 8)) {
                const char *q = value + 8;
                int k = 0; while (*q && *q != ' ' && k < 15) profile[k++] = *q++;
                profile[k] = 0;
                while (*q == ' ') q++;
                k = 0; while (*q && *q != ' ' && *q != '(' && k < 63) entry[k++] = *q++;
                entry[k] = 0;
                while (*q == ' ') q++;
                if (*q == '(') { q++; k = 0; int d = 1; while (*q && k < 159) { if (*q == '(') d++; if (*q == ')' && --d == 0) break; args[k++] = *q++; } args[k] = 0; }
            }
            snprintf(vs ? ps->vs_profile : ps->ps_profile, 16, "%s", profile);
            snprintf(vs ? ps->vs_entry : ps->ps_entry, 64, "%s", entry);
            snprintf(vs ? ps->vs_args : ps->ps_args, 160, "%s", args);
        }
        if (ps->nstates < FX_MAX_STATES) {
            fx_state *s = &ps->states[ps->nstates++];
            snprintf(s->name, sizeof s->name, "%s", name);
            snprintf(s->value, sizeof s->value, "%s", value);
        }
    }
}

static void fx_parse_technique(fx_lex *l, fx_model *m) {
    if (m->ntechs >= FX_MAX_TECHS) return;
    fx_tech *t = &m->techs[m->ntechs++];
    memset(t, 0, sizeof *t);
    fx_tok name = fx_next(l);
    if (!fx_is(name, "{") && !fx_is(name, "<")) fx_copy(t->name, sizeof t->name, name);
    t->handle = fx_name_handle(t->name);
    fx_tok b = fx_is(name, "{") || fx_is(name, "<") ? name : fx_next(l);
    if (fx_is(b, "<")) { t->nann = fx_annotations(l, t->ann); b = fx_next(l); }
    if (!fx_is(b, "{")) return;
    t->passes = (fx_pass *)calloc(FX_MAX_PASSES, sizeof(fx_pass));
    for (;;) {
        fx_tok k = fx_next(l);
        if (!k.n || fx_is(k, "}")) break;
        if (!fx_ieq(k, "pass")) continue;
        if (t->npasses >= FX_MAX_PASSES) { fx_tok x = fx_next(l); while (x.n && !fx_is(x, "{")) x = fx_next(l); fx_skip_braces(l); continue; }
        fx_pass *ps = &t->passes[t->npasses++];
        fx_tok pn = fx_next(l);
        fx_tok pb = pn;
        if (!fx_is(pn, "{") && !fx_is(pn, "<")) { fx_copy(ps->name, sizeof ps->name, pn); pb = fx_next(l); }
        ps->handle = fx_name_handle(ps->name);
        if (fx_is(pb, "<")) { ps->nann = fx_annotations(l, ps->ann); pb = fx_next(l); }
        if (fx_is(pb, "{")) fx_parse_pass(l, ps);
    }
}

typedef struct { size_t a, b; } fx_kill;
static void fx_add_kill(fx_kill **list, int *n, int *cap, size_t a, size_t b) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *list = (fx_kill *)realloc(*list, sizeof(fx_kill) * (size_t)*cap); }
    (*list)[(*n)++] = (fx_kill){ a, b };
}

static fx_model *fx_parse(const char *src, size_t n) {
    fx_model *m = (fx_model *)calloc(1, sizeof *m);
    m->params = (fx_param *)calloc(FX_MAX_PARAMS, sizeof(fx_param));
    m->techs = (fx_tech *)calloc(FX_MAX_TECHS, sizeof(fx_tech));
    m->source = (char *)malloc(n + 1);
    memcpy(m->source, src, n); m->source[n] = 0; m->source_len = n;
    m->creator = fx_name_handle("D3DX9 effect framework for the 64-bit host");
    fx_lex l; l.text = fx_strip(src, n); l.len = n; l.pos = 0;
    fx_kill *kills = NULL; int nkills = 0, capkills = 0;
    m->funcs = (fx_func *)calloc(256, sizeof(fx_func));
    for (;;) {
        fx_tok t = fx_next(&l);
        if (!t.n) break;
        size_t decl_start = (size_t)(t.s - l.text);
        if (fx_ieq(t, "technique") || fx_ieq(t, "technique10")) {
            fx_parse_technique(&l, m);
            fx_add_kill(&kills, &nkills, &capkills, decl_start, l.pos);
            continue;
        }
        if (fx_is(t, "struct") || fx_is(t, "cbuffer")) {
            fx_tok x = fx_next(&l);
            while (x.n && !fx_is(x, "{")) x = fx_next(&l);
            fx_skip_braces(&l);
            fx_tok s = fx_peek(&l); if (fx_is(s, ";")) fx_next(&l);
            continue;
        }
        if (fx_is(t, ";")) continue;
        /* declaration or function: qualifiers, type, name */
        int is_static = 0, is_const = 0, is_uniform = 0, cls = 0, type = 0, rows = 1, cols = 1, known = 0, user_type = 0;
        fx_tok ty = t;
        for (;;) {
            if (fx_is(ty, "static")) is_static = 1;
            else if (fx_is(ty, "const")) is_const = 1;
            else if (fx_is(ty, "uniform") || fx_is(ty, "extern") || fx_is(ty, "shared") || fx_is(ty, "volatile") ||
                     fx_is(ty, "row_major") || fx_is(ty, "column_major") || fx_is(ty, "inline") || fx_is(ty, "nointerpolation")) is_uniform = 1;
            else break;
            ty = fx_next(&l);
            if (!ty.n) break;
        }
        (void)is_const; (void)is_uniform;
        if (!ty.n) break;
        known = fx_type_of(ty, &cls, &type, &rows, &cols);
        if (!known) user_type = 1;
        fx_tok name = fx_next(&l);
        if (!name.n) break;
        fx_tok nx = fx_peek(&l);
        if (fx_is(nx, "(")) {                                   /* function: parameters, optional semantic, body */
            fx_next(&l);
            char ptext[1024]; ptext[0] = 0;
            fx_collect(&l, '(', ')', ptext, sizeof ptext);
            char rsem[48] = "";
            fx_tok a = fx_next(&l);
            if (fx_is(a, ":")) { fx_tok sm = fx_next(&l); fx_copy(rsem, sizeof rsem, sm); a = fx_next(&l); }
            if (fx_is(a, "{")) fx_skip_braces(&l);
            if (m->nfuncs < 256) {
                fx_func *f = &m->funcs[m->nfuncs++];
                fx_copy(f->name, sizeof f->name, name);
                size_t rn = (size_t)(name.s - l.text) - decl_start;
                f->ret = (char *)malloc(rn + 1); memcpy(f->ret, l.text + decl_start, rn); f->ret[rn] = 0;
                f->params = strdup(ptext);
                snprintf(f->ret_sem, sizeof f->ret_sem, "%s", rsem);
            }
            continue;
        }
        char nm[64]; fx_copy(nm, sizeof nm, name);
        int elems = 0;
        char sem[48] = "";
        fx_ann ann[FX_MAX_ANN]; int nann = 0;
        char sampler_tex[64] = "";
        fx_state sst[16]; int nsst = 0;
        size_t init_a = 0, init_b = 0;                          /* the initializer's text, for the default value */
        for (;;) {                                              /* array size, semantic, annotations, initializer */
            fx_tok x = fx_next(&l);
            if (!x.n || fx_is(x, ";")) break;
            if (fx_is(x, "[")) { fx_tok c = fx_next(&l); elems = atoi(c.s); fx_next(&l); continue; }
            if (fx_is(x, ":")) {
                size_t k0 = (size_t)(x.s - l.text);
                fx_tok s = fx_next(&l); fx_copy(sem, sizeof sem, s);
                fx_add_kill(&kills, &nkills, &capkills, k0, l.pos);
                continue;
            }
            if (fx_is(x, "<")) {
                size_t k0 = (size_t)(x.s - l.text);
                nann = fx_annotations(&l, ann);
                fx_add_kill(&kills, &nkills, &capkills, k0, l.pos);
                continue;
            }
            if (fx_is(x, "=")) {
                fx_tok v = fx_peek(&l);
                init_a = l.pos;
                if (fx_is(v, "{")) { fx_next(&l); fx_skip_braces(&l); init_b = l.pos; }
                else if (fx_ieq(v, "sampler_state") || fx_ieq(v, "sampler") || fx_ieq(v, "samplerstate")) {
                    size_t k0 = (size_t)(x.s - l.text);
                    fx_next(&l);
                    fx_tok b = fx_next(&l);
                    if (fx_is(b, "{")) {                         /* name = value; ... , texture = <Name>; */
                        for (;;) {
                            fx_tok s = fx_next(&l);
                            if (!s.n || fx_is(s, "}")) break;
                            char sname[48]; fx_copy(sname, sizeof sname, s);
                            fx_tok e = fx_next(&l);
                            if (!fx_is(e, "=")) continue;
                            char val[200] = ""; size_t j = 0;
                            for (;;) {
                                fx_tok vt = fx_next(&l);
                                if (!vt.n || fx_is(vt, ";")) break;
                                if (fx_is(vt, "<") || fx_is(vt, ">") || fx_is(vt, "(") || fx_is(vt, ")")) continue;
                                if (j + vt.n + 2 < sizeof val) { if (j && vt.s[0] != '|' && val[j - 1] != '|') val[j++] = ' '; memcpy(val + j, vt.s, vt.n); j += vt.n; val[j] = 0; }
                            }
                            if (!fx_ieq(s, "texture")) {
                                if (nsst < 16) { snprintf(sst[nsst].name, sizeof sst[nsst].name, "%s", sname); snprintf(sst[nsst].value, sizeof sst[nsst].value, "%s", val); nsst++; }
                            } else snprintf(sampler_tex, sizeof sampler_tex, "%s", val);
                        }
                    }
                    fx_add_kill(&kills, &nkills, &capkills, k0, l.pos);
                } else {
                    int d = 0;                                   /* an expression up to its ';' */
                    for (;;) {
                        fx_tok e = fx_next(&l);
                        if (!e.n) break;
                        if (e.n == 1 && (e.s[0] == '(' || e.s[0] == '{')) d++;
                        if (e.n == 1 && (e.s[0] == ')' || e.s[0] == '}')) d--;
                        if (e.n == 1 && e.s[0] == ';' && d <= 0) { l.pos--; break; }
                    }
                    init_b = l.pos;
                }
            }
        }
        if (!is_static && !user_type && cls == FXC_OBJECT && (type == FXT_TEXTURE || type == FXT_TEXTURE3D || type == FXT_TEXTURECUBE || type == FXT_STRING))
            fx_add_kill(&kills, &nkills, &capkills, decl_start, l.pos);   /* nothing the HLSL compiler reads */
        if (is_static) continue;                                /* statics are not parameters */
        fx_param *p = fx_add_param(m, nm);
        if (!p) continue;
        p->cls = user_type ? FXC_STRUCT : cls; p->type = user_type ? FXT_VOID : type;
        p->rows = rows; p->cols = cols; p->elems = elems;
        snprintf(p->semantic, sizeof p->semantic, "%s", sem);
        p->nann = nann; memcpy(p->ann, ann, sizeof(fx_ann) * (size_t)nann);
        snprintf(p->sampler_texture, sizeof p->sampler_texture, "%s", sampler_tex);
        p->nsstates = nsst; memcpy(p->sstates, sst, sizeof(fx_state) * (size_t)nsst);
        fx_size_param(p);
        if (init_b > init_a) fx_default(p, l.text + init_a, init_b - init_a);
    }
    m->clean = (char *)malloc(n + 1);
    memcpy(m->clean, src, n); m->clean[n] = 0;
    for (int i = 0; i < nkills; i++)
        for (size_t k = kills[i].a; k < kills[i].b && k < n; k++) if (m->clean[k] != '\n') m->clean[k] = ' ';
    free(kills);
    free(l.text);
    return m;
}

/* ------------------------------------------------------------------------------------------------- handles */
typedef struct { int kind; int a, b, c; } fx_ref;              /* kind: 1 param (a), 2 technique (a), 3 pass (a, b), 4 annotation, 5 element */
enum { FXR_NONE = 0, FXR_PARAM, FXR_TECH, FXR_PASS, FXR_ANN, FXR_ELEM };

static void fx_ann_value(const fx_ann *a, int *type, float *f) { *type = a->is_string ? FXT_STRING : (strchr(a->text, '.') ? FXT_FLOAT : FXT_INT); *f = (float)atof(a->text); }

static const fx_ann *fx_ann_of(fx_effect *e, fx_ref r, int *n) {
    *n = 0;
    if (r.kind == FXR_PARAM) { *n = e->m->params[r.a].nann; return e->m->params[r.a].ann; }
    if (r.kind == FXR_TECH) { *n = e->m->techs[r.a].nann; return e->m->techs[r.a].ann; }
    if (r.kind == FXR_PASS) { *n = e->m->techs[r.a].passes[r.b].nann; return e->m->techs[r.a].passes[r.b].ann; }
    return NULL;
}

/* A handle or a name the game passes to a lookup. FXR_ANN refs carry (owner kind in c's high byte is not needed): an
 * annotation handle is made by GetAnnotation and kept in a small table so it can be told apart. */
typedef struct { uint64_t handle; fx_ref owner; int index; } fx_ann_handle;
static fx_ann_handle g_fx_ann[2048];
static int g_fx_nann;

static fx_ref fx_resolve(fx_effect *e, uint64_t h) {
    fx_ref r = { FXR_NONE, 0, 0, 0 };
    if (!h) return r;
    for (int i = 0; i < g_fx_nann; i++) if (g_fx_ann[i].handle == h) { r.kind = FXR_ANN; r.a = i; return r; }
    for (int i = 0; i < e->m->nparams; i++) {
        fx_param *p = &e->m->params[i];
        if (p->handle == h) { r.kind = FXR_PARAM; r.a = i; return r; }
        if (p->elem_handles) for (int k = 0; k < p->elems; k++) if (p->elem_handles[k] == h) { r.kind = FXR_ELEM; r.a = i; r.b = k; return r; }
    }
    for (int i = 0; i < e->m->ntechs; i++) {
        fx_tech *t = &e->m->techs[i];
        if (t->handle == h) { r.kind = FXR_TECH; r.a = i; return r; }
        for (int k = 0; k < t->npasses; k++) if (t->passes[k].handle == h) { r.kind = FXR_PASS; r.a = i; r.b = k; return r; }
    }
    const char *name = (const char *)void_guest64_mapped(h, 1);               /* not one of ours: a name */
    if (name) {
        if (fx_tracing()) {
            static char seen[200][48]; static int n;
            int k = 0;
            while (k < n && strncmp(seen[k], name, 47)) k++;
            if (k == n && n < 200) { strncpy(seen[n++], name, 47); fprintf(stderr, "[fx] the game passes the name '%.47s'\n", name); }
        }
        for (int i = 0; i < e->m->nparams; i++) if (!strcmp(e->m->params[i].name, name)) { r.kind = FXR_PARAM; r.a = i; return r; }
        for (int i = 0; i < e->m->ntechs; i++) if (!strcmp(e->m->techs[i].name, name)) { r.kind = FXR_TECH; r.a = i; return r; }
    }
    return r;
}

/* ------------------------------------------------------------------------------------------------- the interface */
static fx_effect *fxs(CPU *c) { return (fx_effect *)dx_state(c); }
static uint64_t *fx_out(uint64_t va) { return (uint64_t *)void_guest64_mapped(va, 8); }
static float *fx_storage(fx_effect *e, fx_ref r, uint32_t *bytes, fx_param **pp) {
    e->generation++;
    if (r.kind == FXR_PARAM) {
        fx_param *p = &e->m->params[r.a]; *bytes = p->bytes; *pp = p; p->touched = 1;
        if (fx_tracing()) {
            static char names[200][48]; static int n;
            int k = 0;
            while (k < n && strncmp(names[k], p->name, 47)) k++;
            if (k == n && n < 200) { strncpy(names[n++], p->name, 47); fprintf(stderr, "[fx] a value is set on %s\n", p->name); }
        }
        return p->val;
    }
    if (r.kind == FXR_ELEM) {
        fx_param *p = &e->m->params[r.a]; p->touched = 1;
        uint32_t per = (uint32_t)(p->rows * p->cols) * 4;
        *bytes = per; *pp = p;
        return p->val ? p->val + (size_t)r.b * (size_t)(p->rows * p->cols) : NULL;
    }
    if (fx_tracing()) {
        static int seen;
        if (seen++ < 40) fprintf(stderr, "[fx] a Set call found no storage (handle kind %d)\n", (int)r.kind);
    }
    return NULL;
}

static void fxe_get_desc(CPU *c) {                              /* D3DXEFFECT_DESC {Creator*, Parameters, Techniques, Functions} */
    fx_effect *e = fxs(c);
    uint8_t *o = (uint8_t *)void_guest64_mapped(A1(c), 24);
    if (!e || !o) { c->rax = DX_E_INVALIDARG; return; }
    memset(o, 0, 24);
    *(uint64_t *)o = e->m->creator;
    *(uint32_t *)(o + 8) = (uint32_t)e->m->nparams;
    *(uint32_t *)(o + 12) = (uint32_t)e->m->ntechs;
    c->rax = DX_OK;
}
static void fxe_param_desc(CPU *c) {                            /* D3DXPARAMETER_DESC */
    fx_effect *e = fxs(c);
    uint8_t *o = (uint8_t *)void_guest64_mapped(A2(c), 56);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    if (!o || (r.kind != FXR_PARAM && r.kind != FXR_ELEM && r.kind != FXR_ANN)) { c->rax = 0x8876086Cu; return; }
    memset(o, 0, 56);
    if (r.kind == FXR_ANN) {
        fx_ann_handle *ah = &g_fx_ann[r.a];
        int n; const fx_ann *list = fx_ann_of(e, ah->owner, &n);
        const fx_ann *a = list && ah->index < n ? &list[ah->index] : NULL;
        if (!a) { c->rax = 0x8876086Cu; return; }
        int type; float f; fx_ann_value(a, &type, &f);
        *(uint64_t *)o = ah->handle + 0;                         /* the name: the handle string is the annotation's name */
        *(uint32_t *)(o + 16) = FXC_SCALAR; *(uint32_t *)(o + 20) = (uint32_t)type;
        *(uint32_t *)(o + 24) = 1; *(uint32_t *)(o + 28) = 1;
        *(uint32_t *)(o + 48) = 4;
        c->rax = DX_OK; return;
    }
    fx_param *p = &e->m->params[r.a];
    *(uint64_t *)o = p->handle;
    *(uint64_t *)(o + 8) = p->semantic[0] ? fx_name_handle(p->semantic) : 0;
    *(uint32_t *)(o + 16) = (uint32_t)p->cls; *(uint32_t *)(o + 20) = (uint32_t)p->type;
    *(uint32_t *)(o + 24) = (uint32_t)p->rows; *(uint32_t *)(o + 28) = (uint32_t)p->cols;
    *(uint32_t *)(o + 32) = r.kind == FXR_ELEM ? 0u : (uint32_t)p->elems;
    *(uint32_t *)(o + 36) = (uint32_t)p->nann;
    *(uint32_t *)(o + 48) = r.kind == FXR_ELEM ? p->bytes / (uint32_t)(p->elems ? p->elems : 1) : p->bytes;
    c->rax = DX_OK;
}
static void fxe_tech_desc(CPU *c) {                             /* D3DXTECHNIQUE_DESC {Name*, Passes, Annotations} */
    fx_effect *e = fxs(c);
    uint8_t *o = (uint8_t *)void_guest64_mapped(A2(c), 16);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    if (!o || r.kind != FXR_TECH) { c->rax = 0x8876086Cu; return; }
    fx_tech *t = &e->m->techs[r.a];
    *(uint64_t *)o = t->handle;
    *(uint32_t *)(o + 8) = (uint32_t)t->npasses; *(uint32_t *)(o + 12) = (uint32_t)t->nann;
    c->rax = DX_OK;
}
static void fxe_pass_desc(CPU *c) {                             /* D3DXPASS_DESC {Name*, Annotations, pVertexShaderFunction*, pPixelShaderFunction*} */
    fx_effect *e = fxs(c);
    uint8_t *o = (uint8_t *)void_guest64_mapped(A2(c), 32);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    if (!o || r.kind != FXR_PASS) { c->rax = 0x8876086Cu; return; }
    fx_pass *p = &e->m->techs[r.a].passes[r.b];
    memset(o, 0, 32);
    *(uint64_t *)o = p->handle;
    *(uint32_t *)(o + 8) = (uint32_t)p->nann;
    c->rax = DX_OK;
}
static void fxe_zero_desc(CPU *c) { c->rax = 0x8876086Cu; }     /* GetFunctionDesc: no functions are exposed */

static void fxe_get_parameter(CPU *c) {                         /* parent, index */
    fx_effect *e = fxs(c);
    uint32_t idx = (uint32_t)A2(c);
    fx_ref parent = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    if (!e) { c->rax = 0; return; }
    if (parent.kind == FXR_NONE) { c->rax = idx < (uint32_t)e->m->nparams ? e->m->params[idx].handle : 0; return; }
    if (parent.kind == FXR_PARAM && e->m->params[parent.a].elems && idx < (uint32_t)e->m->params[parent.a].elems) {
        fx_param *p = &e->m->params[parent.a];
        if (!p->elem_handles) {
            p->elem_handles = (uint64_t *)calloc((size_t)p->elems, 8);
            for (int k = 0; k < p->elems; k++) { char nm[96]; snprintf(nm, sizeof nm, "%s[%d]", p->name, k); p->elem_handles[k] = fx_name_handle(nm); }
        }
        c->rax = p->elem_handles[idx]; return;
    }
    c->rax = 0;
}
static void fxe_get_parameter_by_name(CPU *c) {                 /* parent, name */
    fx_effect *e = fxs(c);
    const char *name = A2(c) ? (const char *)void_guest64_mapped(A2(c), 1) : NULL;
    if (!e) { c->rax = 0; return; }
    if (!A2(c)) {                                               /* no name: D3DX returns the handle of the parameter named by the first argument, */
        fx_ref r = fx_resolve(e, A1(c));                        /* which may be a name string (an engine looks parameters up this way) */
        c->rax = r.kind == FXR_PARAM ? e->m->params[r.a].handle : r.kind == FXR_ELEM ? e->m->params[r.a].elem_handles[r.b] : 0;
        return;
    }
    if (!name) { c->rax = 0; return; }
    if (fx_tracing()) {
        static char seen[160][48]; static int n;
        int k = 0;
        while (k < n && strncmp(seen[k], name, 47)) k++;
        if (k == n && n < 160) { strncpy(seen[n++], name, 47); fprintf(stderr, "[fx] GetParameterByName %s\n", name); }
    }
    for (int i = 0; i < e->m->nparams; i++) if (!strcmp(e->m->params[i].name, name)) { c->rax = e->m->params[i].handle; return; }
    c->rax = 0;
}
static void fxe_get_parameter_by_semantic(CPU *c) {             /* parent, semantic */
    fx_effect *e = fxs(c);
    const char *name = (const char *)void_guest64_mapped(A2(c), 1);
    if (!e || !name) { c->rax = 0; return; }
    for (int i = 0; i < e->m->nparams; i++) if (e->m->params[i].semantic[0] && !fx_ci(e->m->params[i].semantic, name)) { c->rax = e->m->params[i].handle; return; }
    c->rax = 0;
}
static void fxe_get_technique(CPU *c) { fx_effect *e = fxs(c); uint32_t i = (uint32_t)A1(c); c->rax = e && i < (uint32_t)e->m->ntechs ? e->m->techs[i].handle : 0; }
static void fxe_get_technique_by_name(CPU *c) {
    fx_effect *e = fxs(c);
    const char *name = (const char *)void_guest64_mapped(A1(c), 1);
    c->rax = 0;
    if (!e || !name) return;
    for (int i = 0; i < e->m->ntechs; i++) if (!strcmp(e->m->techs[i].name, name)) { c->rax = e->m->techs[i].handle; return; }
}
static void fxe_get_pass(CPU *c) {                              /* technique, index */
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    uint32_t i = (uint32_t)A2(c);
    c->rax = r.kind == FXR_TECH && i < (uint32_t)e->m->techs[r.a].npasses ? e->m->techs[r.a].passes[i].handle : 0;
}
static void fxe_get_pass_by_name(CPU *c) {
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    const char *name = (const char *)void_guest64_mapped(A2(c), 1);
    c->rax = 0;
    if (r.kind != FXR_TECH || !name) return;
    fx_tech *t = &e->m->techs[r.a];
    for (int i = 0; i < t->npasses; i++) if (!strcmp(t->passes[i].name, name)) { c->rax = t->passes[i].handle; return; }
}
static void fxe_null_function(CPU *c) { c->rax = 0; }
static void fxe_get_annotation(CPU *c) {                        /* object, index */
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    int n; const fx_ann *list = e ? fx_ann_of(e, r, &n) : NULL;
    uint32_t i = (uint32_t)A2(c);
    c->rax = 0;
    if (!list || i >= (uint32_t)n || g_fx_nann >= 2048) return;
    g_fx_ann[g_fx_nann].handle = fx_name_handle(list[i].name);
    g_fx_ann[g_fx_nann].owner = r; g_fx_ann[g_fx_nann].index = (int)i;
    c->rax = g_fx_ann[g_fx_nann++].handle;
}
static void fxe_get_annotation_by_name(CPU *c) {
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    const char *name = (const char *)void_guest64_mapped(A2(c), 1);
    int n; const fx_ann *list = e ? fx_ann_of(e, r, &n) : NULL;
    c->rax = 0;
    if (!list || !name || g_fx_nann >= 2048) return;
    for (int i = 0; i < n; i++) if (!strcmp(list[i].name, name)) {
        g_fx_ann[g_fx_nann].handle = fx_name_handle(list[i].name);
        g_fx_ann[g_fx_nann].owner = r; g_fx_ann[g_fx_nann].index = i;
        c->rax = g_fx_ann[g_fx_nann++].handle;
        return;
    }
}

/* Set/Get of values. The stored layout is the application's: row-major matrices as D3DXMATRIX holds them. */
static float fx_ann_float(CPU *c, fx_effect *e, uint64_t h, int *found) {
    fx_ref r = fx_resolve(e, h);
    *found = 0;
    if (r.kind != FXR_ANN) return 0;
    fx_ann_handle *ah = &g_fx_ann[r.a];
    int n; const fx_ann *list = fx_ann_of(e, ah->owner, &n);
    (void)c;
    if (!list || ah->index >= n) return 0;
    *found = 1;
    return (float)atof(list[ah->index].text);
}
static void fxe_set_value(CPU *c) {                             /* handle, data, bytes */
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    const void *src = void_guest64_mapped(A2(c), A3(c) ? A3(c) : 1);
    if (!dst) {                                                 /* an object parameter (texture, sampler) has no value storage: the data is the object pointer */
        fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
        if (fx_tracing()) {
            static int seen;
            if (seen++ < 40) fprintf(stderr, "[fx] SetValue on no storage: %s, data %llx, %llu bytes\n", r.kind == FXR_PARAM ? e->m->params[r.a].name : "NOT A PARAMETER",
                                     (unsigned long long)A2(c), (unsigned long long)A3(c));
        }
        if (r.kind == FXR_PARAM && e->m->params[r.a].cls == FXC_OBJECT && src && A3(c) >= 8 &&
            e->m->params[r.a].type >= FXT_TEXTURE && e->m->params[r.a].type <= FXT_TEXTURECUBE) {
            e->m->params[r.a].texture = *(const uint64_t *)src;
            c->rax = DX_OK;
            return;
        }
    }
    if (!dst || !src) { c->rax = 0x8876086Cu; return; }
    memcpy(dst, src, A3(c) < bytes ? A3(c) : bytes);
    c->rax = DX_OK;
}
static void fxe_get_value(CPU *c) {
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *src = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    void *dst = void_guest64_mapped(A2(c), A3(c) ? A3(c) : 1);
    if (!src || !dst) { c->rax = 0x8876086Cu; return; }
    memcpy(dst, src, A3(c) < bytes ? A3(c) : bytes);
    c->rax = DX_OK;
}
static void fx_set_words(CPU *c, const void *src, uint32_t count) {      /* count 4-byte words into the parameter, clamped */
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    if (!dst || !src) { c->rax = 0x8876086Cu; return; }
    uint32_t n = count * 4 < bytes ? count * 4 : bytes;
    memcpy(dst, src, n);
    c->rax = DX_OK;
}
static void fxe_set_bool(CPU *c) { uint32_t v = (uint32_t)A2(c) ? 1u : 0u; fx_set_words(c, &v, 1); }
static void fxe_set_int(CPU *c) { uint32_t v = (uint32_t)A2(c); fx_set_words(c, &v, 1); }
static void fxe_set_float(CPU *c) { uint32_t v = (uint32_t)c->xmm[2].u64[0]; fx_set_words(c, &v, 1); }
static void fxe_set_words_array(CPU *c) { fx_set_words(c, void_guest64_mapped(A2(c), A3(c) ? A3(c) * 4 : 1), (uint32_t)A3(c)); }
static void fxe_set_vector(CPU *c) {                            /* the vector is 4 floats; a smaller parameter takes its first components */
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    const float *src = (const float *)void_guest64_mapped(A2(c), 16);
    if (!dst || !src) { c->rax = 0x8876086Cu; return; }
    uint32_t n = (uint32_t)(p->cls == FXC_VECTOR || p->cls == FXC_SCALAR ? p->rows * p->cols : 4);
    if (n > 4) n = 4;
    if (p->type == FXT_FLOAT) memcpy(dst, src, n * 4);
    else for (uint32_t i = 0; i < n; i++) ((int32_t *)dst)[i] = (int32_t)src[i];
    c->rax = DX_OK;
}
static void fxe_set_vector_array(CPU *c) {                      /* handle, D3DXVECTOR4*, count */
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    uint32_t count = (uint32_t)A3(c);
    const float *src = (const float *)void_guest64_mapped(A2(c), count ? 16ull * count : 1);
    if (!dst || !src) { c->rax = 0x8876086Cu; return; }
    uint32_t w = (uint32_t)(p->rows * p->cols);
    for (uint32_t k = 0; k < count && k < (uint32_t)(p->elems ? p->elems : 1); k++) memcpy(dst + (size_t)k * w, src + (size_t)k * 4, (w < 4 ? w : 4) * 4);
    c->rax = DX_OK;
}
static void fx_set_matrix_one(const float *src, float *dst, const fx_param *p, int transpose) {
    for (int r = 0; r < p->rows; r++) for (int k = 0; k < p->cols; k++) dst[r * p->cols + k] = transpose ? src[k * 4 + r] : src[r * 4 + k];
}
static void fxe_set_matrix(CPU *c, int transpose) {
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    const float *src = (const float *)void_guest64_mapped(A2(c), 64);
    if (!dst || !src) { c->rax = 0x8876086Cu; return; }
    fx_set_matrix_one(src, dst, p, transpose);
    c->rax = DX_OK;
}
static void fxe_set_matrix_n(CPU *c) { fxe_set_matrix(c, 0); }
static void fxe_set_matrix_t(CPU *c) { fxe_set_matrix(c, 1); }
static void fxe_set_matrix_array(CPU *c, int transpose) {
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    uint32_t count = (uint32_t)A3(c);
    const float *src = (const float *)void_guest64_mapped(A2(c), count ? 64ull * count : 1);
    if (!dst || !src) { c->rax = 0x8876086Cu; return; }
    for (uint32_t k = 0; k < count && k < (uint32_t)(p->elems ? p->elems : 1); k++) fx_set_matrix_one(src + (size_t)k * 16, dst + (size_t)k * (size_t)(p->rows * p->cols), p, transpose);
    c->rax = DX_OK;
}
static void fxe_set_matrix_array_n(CPU *c) { fxe_set_matrix_array(c, 0); }
static void fxe_set_matrix_array_t(CPU *c) { fxe_set_matrix_array(c, 1); }
static void fxe_set_matrix_ptr_array(CPU *c, int transpose) {   /* handle, D3DXMATRIX** (guest pointers), count */
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *dst = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    uint32_t count = (uint32_t)A3(c);
    const uint64_t *ptrs = (const uint64_t *)void_guest64_mapped(A2(c), count ? 8ull * count : 1);
    if (!dst || !ptrs) { c->rax = 0x8876086Cu; return; }
    for (uint32_t k = 0; k < count && k < (uint32_t)(p->elems ? p->elems : 1); k++) {
        const float *src = (const float *)void_guest64_mapped(ptrs[k], 64);
        if (src) fx_set_matrix_one(src, dst + (size_t)k * (size_t)(p->rows * p->cols), p, transpose);
    }
    c->rax = DX_OK;
}
static void fxe_set_matrix_ptr_n(CPU *c) { fxe_set_matrix_ptr_array(c, 0); }
static void fxe_set_matrix_ptr_t(CPU *c) { fxe_set_matrix_ptr_array(c, 1); }

static void fx_get_words(CPU *c, uint32_t count, int as_float_out) {     /* handle, out */
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *src = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    void *dst = void_guest64_mapped(A2(c), 4ull * (count ? count : 1));
    (void)as_float_out;
    if (!src || !dst) { c->rax = 0x8876086Cu; return; }
    memcpy(dst, src, 4ull * (count * 4 <= bytes ? count : bytes / 4));
    c->rax = DX_OK;
}
static void fxe_get_one(CPU *c) { fx_get_words(c, 1, 0); }
static void fxe_get_array(CPU *c) { fx_get_words(c, (uint32_t)A3(c), 0); }
static void fxe_get_vector(CPU *c) {
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *src = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    float *dst = (float *)void_guest64_mapped(A2(c), 16);
    if (!src || !dst) { c->rax = 0x8876086Cu; return; }
    memset(dst, 0, 16);
    memcpy(dst, src, (bytes < 16 ? bytes : 16));
    c->rax = DX_OK;
}
static void fxe_get_matrix(CPU *c, int transpose) {
    fx_effect *e = fxs(c);
    uint32_t bytes; fx_param *p;
    float *src = e ? fx_storage(e, fx_resolve(e, A1(c)), &bytes, &p) : NULL;
    float *dst = (float *)void_guest64_mapped(A2(c), 64);
    if (!src || !dst) { c->rax = 0x8876086Cu; return; }
    memset(dst, 0, 64);
    for (int r = 0; r < p->rows && r < 4; r++) for (int k = 0; k < p->cols && k < 4; k++) dst[transpose ? k * 4 + r : r * 4 + k] = src[r * p->cols + k];
    c->rax = DX_OK;
}
static void fxe_get_matrix_n(CPU *c) { fxe_get_matrix(c, 0); }
static void fxe_get_matrix_t(CPU *c) { fxe_get_matrix(c, 1); }
static void fxe_set_string(CPU *c) { c->rax = DX_OK; }
static void fxe_get_string(CPU *c) { uint64_t *pv = fx_out(A2(c)); if (pv) *pv = 0; c->rax = 0x8876086Cu; }
static void fxe_set_texture(CPU *c) {                           /* handle, texture */
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    if (fx_tracing()) {
        static char names[64][64]; static int n;
        const char *pn = r.kind == FXR_PARAM ? e->m->params[r.a].name : "NOT A PARAMETER";
        int k = 0;
        while (k < n && strcmp(names[k], pn)) k++;
        if (k == n && n < 64) { strncpy(names[n++], pn, 63); fprintf(stderr, "[fx] SetTexture names a new parameter: %s (texture %llx)\n", pn, (unsigned long long)A2(c)); }
    }
    if (r.kind != FXR_PARAM) { c->rax = 0x8876086Cu; return; }
    e->m->params[r.a].texture = A2(c);
    e->generation++;                                            /* CommitChanges inside a pass binds the new texture */
    c->rax = DX_OK;
}
static void fxe_get_texture(CPU *c) {
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    uint64_t *pv = fx_out(A2(c));
    if (r.kind != FXR_PARAM || !pv) { c->rax = 0x8876086Cu; return; }
    *pv = e->m->params[r.a].texture;
    c->rax = DX_OK;
}
static void fxe_get_shader(CPU *c) { uint64_t *pv = fx_out(A2(c)); if (pv) *pv = 0; c->rax = 0x8876086Cu; }
static void fxe_set_array_range(CPU *c) { c->rax = DX_OK; }

/* ------------------------------------------------------------------------------------------------- shaders */
/* The shader of a pass: `compile vs_3_0 Func(args)` becomes a wrapper entry that calls Func with the literal
 * arguments, so the HLSL compiler sees an ordinary entry point; the whole source (without the effect-only parts) is
 * compiled with it. The bytecode's constant table says which register holds which named constant. */
static int fx_split_top(char *text, char **items, int max) {          /* commas at depth 0, in place */
    int n = 0, depth = 0;
    if (!text[0]) return 0;
    items[n++] = text;
    for (char *p = text; *p; p++) {
        if (*p == '(' || *p == '[') depth++;
        else if (*p == ')' || *p == ']') depth--;
        else if (*p == ',' && depth == 0 && n < max) { *p = 0; items[n++] = p + 1; }
    }
    for (int i = 0; i < n; i++) { while (*items[i] == ' ') items[i]++; size_t k = strlen(items[i]); while (k && items[i][k - 1] == ' ') items[i][--k] = 0; }
    return n;
}
static void fx_param_name(const char *decl, char *out, size_t cap) {  /* the declared name of "uniform float2 Dir[2] : SEM" */
    char tmp[256]; snprintf(tmp, sizeof tmp, "%s", decl);
    char *c = strchr(tmp, ':'); if (c) *c = 0;
    char *b = strchr(tmp, '['); if (b) *b = 0;
    size_t k = strlen(tmp); while (k && tmp[k - 1] == ' ') tmp[--k] = 0;
    size_t i = k; while (i && (isalnum((unsigned char)tmp[i - 1]) || tmp[i - 1] == '_')) i--;
    snprintf(out, cap, "%s", tmp + i);
}
static int fx_is_uniform(const char *p) { return !strncmp(p, "uniform ", 8) || strstr(p, " uniform ") != NULL; }

static char *fx_build_source(fx_model *m, const char *entry, const char *args) {
    fx_func *f = NULL;
    for (int i = 0; i < m->nfuncs; i++) if (!strcmp(m->funcs[i].name, entry)) f = &m->funcs[i];
    if (!f) return NULL;
    char *pc = strdup(f->params), *ac = strdup(args);
    char *pi[32], *ai[32];
    int np = fx_split_top(pc, pi, 32), na = fx_split_top(ac, ai, 32), used = 0;
    char decl[2048] = "", call[2048] = "";
    for (int i = 0; i < np; i++) {
        char name[64];
        if (strcmp(pi[i], "void") == 0) continue;
        fx_param_name(pi[i], name, sizeof name);
        if (fx_is_uniform(pi[i]) && used < na) {
            snprintf(call + strlen(call), sizeof call - strlen(call), "%s%s", call[0] ? ", " : "", ai[used++]);
        } else {
            snprintf(decl + strlen(decl), sizeof decl - strlen(decl), "%s%s", decl[0] ? ", " : "", pi[i]);
            snprintf(call + strlen(call), sizeof call - strlen(call), "%s%s", call[0] ? ", " : "", name);
        }
    }
    size_t rl = strlen(f->ret); while (rl && f->ret[rl - 1] == ' ') rl--;
    int is_void = rl >= 4 && !strncmp(f->ret + rl - 4, "void", 4) && (rl == 4 || f->ret[rl - 5] == ' ');
    /* d3dx9 has isnan(); vkd3d-shader 2.1 does not. The prelude shares the first line, so messages keep their numbers. */
    static const char prelude[] = "bool isnan(float x){return !(x<0||x>=0);}bool2 isnan(float2 x){return bool2(isnan(x.x),isnan(x.y));}"
        "bool3 isnan(float3 x){return bool3(isnan(x.x),isnan(x.y),isnan(x.z));}"
        "bool4 isnan(float4 x){return bool4(isnan(x.x),isnan(x.y),isnan(x.z),isnan(x.w));} ";
    int want_isnan = strstr(m->clean, "isnan") != NULL;
    size_t cap = strlen(m->clean) + strlen(f->ret) + strlen(decl) + strlen(call) + sizeof prelude + 256;
    char *src = (char *)malloc(cap);
    snprintf(src, cap, "%s%s\n%s __fxentry(%s)%s%s { %s%s(%s); }\n", want_isnan ? prelude : "", m->clean, f->ret, decl, f->ret_sem[0] ? " : " : "", f->ret_sem,
             is_void ? "" : "return ", f->name, call);
    free(pc); free(ac);
    return src;
}

static void fx_parse_ctab(fx_shader *sh) {
    const uint32_t *w = (const uint32_t *)sh->code;
    size_t nw = sh->size / 4;
    for (size_t i = 1; i < nw;) {
        uint32_t t = w[i];
        if ((t & 0xFFFFu) != 0xFFFEu) break;                    /* comments come first */
        uint32_t len = (t >> 16) & 0x7FFFu;
        if (len >= 2 && i + 1 + len <= nw && w[i + 1] == 0x42415443u) {          /* 'CTAB' */
            const uint8_t *base = (const uint8_t *)&w[i + 2];
            size_t avail = (size_t)(len - 1) * 4;
            uint32_t nconst, info;
            memcpy(&nconst, base + 12, 4); memcpy(&info, base + 16, 4);
            if (nconst > 512 || info + 20ull * nconst > avail) return;
            sh->consts = calloc(nconst ? nconst : 1, sizeof *sh->consts);
            for (uint32_t k = 0; k < nconst; k++) {
                const uint8_t *e = base + info + 20ull * k;
                uint32_t noff; uint16_t set, idx, cnt;
                memcpy(&noff, e, 4); memcpy(&set, e + 4, 2); memcpy(&idx, e + 6, 2); memcpy(&cnt, e + 8, 2);
                if (noff >= avail) continue;
                snprintf(sh->consts[sh->nconst].name, 64, "%.63s", (const char *)base + noff);
                sh->consts[sh->nconst].regset = set; sh->consts[sh->nconst].index = idx; sh->consts[sh->nconst].count = cnt;
                sh->nconst++;
            }
            return;
        }
        i += 1 + len;
    }
}

/* What a compile depends on, so effects made again from the same text share their shaders. */
static uint64_t fx_source_hash(const fx_model *m) {
    uint64_t h = 1469598103934665603ull;
    #define FXH(p, n) for (size_t i_ = 0; i_ < (n); i_++) { h ^= (uint8_t)(p)[i_]; h *= 1099511628211ull; }
    FXH(m->clean, strlen(m->clean));
    for (int i = 0; i < m->nmacros; i++) { FXH(m->macro_names[i], strlen(m->macro_names[i])); FXH(m->macro_values[i], strlen(m->macro_values[i])); }
    for (int i = 0; i < m->nincludes; i++) FXH(m->includes[i].data, m->includes[i].size);
    #undef FXH
    return h;
}
static fx_shader **g_fx_shaders;
static int g_fx_nshaders;

/* HOST64_DUMP_FX=<folder>: each shader an effect pass compiles, as the HLSL handed to the compiler with the macros
 * and the constant table the compiler made, and the effect's includes beside it once. For reading the game's effects
 * offline; the folder must exist. */
static void fx_dump_shader(const fx_model *m, const char *profile, const char *entry, const char *args, const char *src,
                           const fx_shader *sh, const char *msg) {
    const char *dir = getenv("HOST64_DUMP_FX");
    if (!dir || !*dir) return;
    unsigned long long h = (unsigned long long)fx_source_hash(m);
    static int n;
    char path[1024];
    snprintf(path, sizeof path, "%s/%016llx_%03d_%s_%.40s.hlsl", dir, h, n++, profile, entry);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "// entry %s(%s) profile %s\n", entry, args, profile);
    for (int i = 0; i < m->nmacros; i++) fprintf(f, "// macro %s=%s\n", m->macro_names[i], m->macro_values[i]);
    for (int i = 0; i < m->nincludes; i++) fprintf(f, "// include %s (%zu bytes)\n", m->includes[i].name, m->includes[i].size);
    if (sh) for (int i = 0; i < sh->nconst; i++)
        fprintf(f, "// const %s set %d reg %d count %d\n", sh->consts[i].name, sh->consts[i].regset, sh->consts[i].index, sh->consts[i].count);
    if (msg) fprintf(f, "// compiler: %s\n", msg);
    fputs(src, f);
    fclose(f);
    for (int i = 0; i < m->nincludes; i++) {
        char safe[128]; size_t k = 0;
        for (const char *s = m->includes[i].name; *s && k + 1 < sizeof safe; s++) safe[k++] = (*s == '/' || *s == '\\' || *s == ':') ? '_' : *s;
        safe[k] = 0;
        snprintf(path, sizeof path, "%s/%016llx_inc_%s", dir, h, safe);
        FILE *g = fopen(path, "r");
        if (g) { fclose(g); continue; }
        if ((g = fopen(path, "wb"))) { fwrite(m->includes[i].data, 1, m->includes[i].size, g); fclose(g); }
    }
}

static fx_shader *fx_compiled(fx_model *m, const char *entry, const char *args, const char *profile) {
    char key[320];
    snprintf(key, sizeof key, "%016llx|%s|%s|%.200s", (unsigned long long)fx_source_hash(m), profile, entry, args);
    for (int i = 0; i < g_fx_nshaders; i++) if (!strcmp(g_fx_shaders[i]->key, key)) return g_fx_shaders[i]->code ? g_fx_shaders[i] : NULL;
    g_fx_shaders = (fx_shader **)realloc(g_fx_shaders, sizeof(fx_shader *) * (size_t)(g_fx_nshaders + 1));
    fx_shader *sh = (fx_shader *)calloc(1, sizeof *sh);
    g_fx_shaders[g_fx_nshaders++] = sh;
    snprintf(sh->key, sizeof sh->key, "%s", key);
    char *src = fx_build_source(m, entry, args);
    if (!src) { fprintf(stderr, "[fx] no function %s for %s\n", entry, profile); return NULL; }
    const char **mn = (const char **)m->macro_names, **mv = (const char **)m->macro_values;
    const char **in = (const char **)calloc((size_t)m->nincludes + 1, sizeof(char *));
    const unsigned char **id = (const unsigned char **)calloc((size_t)m->nincludes + 1, sizeof(char *));
    uint32_t *is = (uint32_t *)calloc((size_t)m->nincludes + 1, 4);
    for (int i = 0; i < m->nincludes; i++) { in[i] = m->includes[i].name; id[i] = (const unsigned char *)m->includes[i].data; is[i] = (uint32_t)m->includes[i].size; }
    void *code = NULL; size_t csize = 0; char *msg = NULL;
    int ok = void_hlsl_compile(src, strlen(src), "__fxentry", profile, 0, mn, mv, (unsigned)m->nmacros, in, id, is,
                               (unsigned)m->nincludes, &code, &csize, &msg);
    if (!ok) fprintf(stderr, "[fx] %s %s(%s) failed to compile:\n%s\n", profile, entry, args, msg ? msg : "(no message)");
    if (ok) { sh->code = (uint8_t *)code; sh->size = csize; fx_parse_ctab(sh); }
    fx_dump_shader(m, profile, entry, args, src, ok ? sh : NULL, ok ? NULL : msg);
    free(msg); free(in); free(id); free(is); free(src);
    if (!ok) return NULL;
    if (fx_tracing()) {
        fprintf(stderr, "[fx] compiled %s %s(%s): %zu bytes, %d constants\n", profile, entry, args, csize, sh->nconst);
        for (int i = 0; i < sh->nconst; i++) fprintf(stderr, "[fx]     %s set %d reg %d count %d\n", sh->consts[i].name, sh->consts[i].regset, sh->consts[i].index, sh->consts[i].count);
    }
    return sh;
}

/* ------------------------------------------------------------------------------------------------- device state */
static uint64_t fx_scratch(void) {
    static uint64_t s;
    if (!s) s = void_heap64_alloc(8192 + 64, 1);
    return s;
}

static uint64_t fx_device_shader(CPU *c, fx_effect *e, fx_shader *sh, int vs) {
    if (sh->guest_shader && sh->device == e->device) return sh->guest_shader;
    sh->guest_code = void_heap64_alloc(sh->size, 1);
    void *g = void_guest64_mapped(sh->guest_code, sh->size);
    if (!sh->guest_code || !g) return 0;
    memcpy(g, sh->code, sh->size);
    uint64_t out = fx_scratch() + 8192;
    uint64_t *po = (uint64_t *)void_guest64_mapped(out, 8);
    *po = 0;
    uint64_t a[2] = { sh->guest_code, out };
    uint32_t hr = (uint32_t)tx_com(c, e->device, vs ? 91 : 106, a, 2);
    if (hr != 0 || !*po) { fprintf(stderr, "[fx] device refused a %s (0x%08x)\n", vs ? "vertex shader" : "pixel shader", hr); return 0; }
    sh->guest_shader = *po; sh->device = e->device;
    return sh->guest_shader;
}

/* A parameter's value as shader registers: scalars and vectors one register per element, matrices by column (the
 * default) or row. Returns the registers written (4 floats each). */
static int fx_param_regs(const fx_param *p, float *out, int max) {
    if (!p->val || p->cls == FXC_OBJECT || p->cls == FXC_STRUCT) return 0;
    int per = p->rows * p->cols, elems = p->elems ? p->elems : 1, n = 0;
    for (int el = 0; el < elems; el++) {
        const float *v = p->val + (size_t)el * (size_t)per;
        float f[16];
        for (int i = 0; i < per; i++) {
            if (p->type == FXT_FLOAT) f[i] = v[i];
            else { int32_t iv; memcpy(&iv, &v[i], 4); f[i] = (float)iv; }
        }
        if (p->cls == FXC_MATRIX_COLUMNS || p->cls == FXC_MATRIX_ROWS) {
            int col_major = p->cls == FXC_MATRIX_COLUMNS;
            int regs = col_major ? p->cols : p->rows, comps = col_major ? p->rows : p->cols;
            for (int r = 0; r < regs && n < max; r++, n++) {
                for (int k = 0; k < 4; k++) out[n * 4 + k] = 0;
                for (int k = 0; k < comps; k++) out[n * 4 + k] = col_major ? f[k * p->cols + r] : f[r * p->cols + k];
            }
        } else if (n < max) {
            for (int k = 0; k < 4; k++) out[n * 4 + k] = k < per ? f[k] : 0;
            n++;
        }
    }
    return n;
}

static fx_param *fx_find_param(fx_model *m, const char *name) {
    for (int i = 0; i < m->nparams; i++) if (!strcmp(m->params[i].name, name)) return &m->params[i];
    return NULL;
}

/* ---- render and sampler states by name */
enum { FF_NONE = 0, FF_CULL, FF_FILL, FF_SHADE, FF_BLEND, FF_CMP, FF_STENCIL, FF_BLENDOP, FF_FOG, FF_ADDR, FF_FILTER, FF_MASK, FF_MATSRC, FF_FLOAT, FF_PLAIN };
static const struct { const char *name; int id, fam; } fx_rs[] = {
    {"ZEnable", 7, FF_PLAIN}, {"FillMode", 8, FF_FILL}, {"ShadeMode", 9, FF_SHADE}, {"ZWriteEnable", 14, FF_PLAIN},
    {"AlphaTestEnable", 15, FF_PLAIN}, {"LastPixel", 16, FF_PLAIN}, {"SrcBlend", 19, FF_BLEND}, {"DestBlend", 20, FF_BLEND},
    {"CullMode", 22, FF_CULL}, {"ZFunc", 23, FF_CMP}, {"AlphaRef", 24, FF_PLAIN}, {"AlphaFunc", 25, FF_CMP},
    {"DitherEnable", 26, FF_PLAIN}, {"AlphaBlendEnable", 27, FF_PLAIN}, {"FogEnable", 28, FF_PLAIN}, {"SpecularEnable", 29, FF_PLAIN},
    {"FogColor", 34, FF_PLAIN}, {"FogTableMode", 35, FF_FOG}, {"FogStart", 36, FF_FLOAT}, {"FogEnd", 37, FF_FLOAT},
    {"FogDensity", 38, FF_FLOAT}, {"RangeFogEnable", 48, FF_PLAIN}, {"StencilEnable", 52, FF_PLAIN}, {"StencilFail", 53, FF_STENCIL},
    {"StencilZFail", 54, FF_STENCIL}, {"StencilPass", 55, FF_STENCIL}, {"StencilFunc", 56, FF_CMP}, {"StencilRef", 57, FF_PLAIN},
    {"StencilMask", 58, FF_PLAIN}, {"StencilWriteMask", 59, FF_PLAIN}, {"TextureFactor", 60, FF_PLAIN},
    {"Wrap0", 128, FF_PLAIN}, {"Wrap1", 129, FF_PLAIN}, {"Wrap2", 130, FF_PLAIN}, {"Wrap3", 131, FF_PLAIN},
    {"Wrap4", 132, FF_PLAIN}, {"Wrap5", 133, FF_PLAIN}, {"Wrap6", 134, FF_PLAIN}, {"Wrap7", 135, FF_PLAIN},
    {"Clipping", 136, FF_PLAIN}, {"Lighting", 137, FF_PLAIN}, {"Ambient", 139, FF_PLAIN}, {"FogVertexMode", 140, FF_FOG},
    {"ColorVertex", 141, FF_PLAIN}, {"LocalViewer", 142, FF_PLAIN}, {"NormalizeNormals", 143, FF_PLAIN},
    {"DiffuseMaterialSource", 145, FF_MATSRC}, {"SpecularMaterialSource", 146, FF_MATSRC}, {"AmbientMaterialSource", 147, FF_MATSRC},
    {"EmissiveMaterialSource", 148, FF_MATSRC}, {"VertexBlend", 151, FF_PLAIN}, {"ClipPlaneEnable", 152, FF_PLAIN},
    {"PointSize", 154, FF_FLOAT}, {"PointSize_Min", 155, FF_FLOAT}, {"PointSpriteEnable", 156, FF_PLAIN}, {"PointScaleEnable", 157, FF_PLAIN},
    {"PointScale_A", 158, FF_FLOAT}, {"PointScale_B", 159, FF_FLOAT}, {"PointScale_C", 160, FF_FLOAT},
    {"MultiSampleAntialias", 161, FF_PLAIN}, {"MultiSampleMask", 162, FF_PLAIN}, {"PatchEdgeStyle", 163, FF_PLAIN},
    {"PointSize_Max", 166, FF_FLOAT}, {"IndexedVertexBlendEnable", 167, FF_PLAIN}, {"ColorWriteEnable", 168, FF_MASK},
    {"TweenFactor", 170, FF_FLOAT}, {"BlendOp", 171, FF_BLENDOP}, {"PositionDegree", 172, FF_PLAIN}, {"NormalDegree", 173, FF_PLAIN},
    {"ScissorTestEnable", 174, FF_PLAIN}, {"SlopeScaleDepthBias", 175, FF_FLOAT}, {"AntialiasedLineEnable", 176, FF_PLAIN},
    {"MinTessellationLevel", 178, FF_FLOAT}, {"MaxTessellationLevel", 179, FF_FLOAT},
    {"TwoSidedStencilMode", 185, FF_PLAIN}, {"CCW_StencilFail", 186, FF_STENCIL}, {"CCW_StencilZFail", 187, FF_STENCIL},
    {"CCW_StencilPass", 188, FF_STENCIL}, {"CCW_StencilFunc", 189, FF_CMP}, {"ColorWriteEnable1", 190, FF_MASK},
    {"ColorWriteEnable2", 191, FF_MASK}, {"ColorWriteEnable3", 192, FF_MASK}, {"BlendFactor", 193, FF_PLAIN},
    {"SRGBWriteEnable", 194, FF_PLAIN}, {"DepthBias", 195, FF_FLOAT}, {"SeparateAlphaBlendEnable", 206, FF_PLAIN},
    {"SrcBlendAlpha", 207, FF_BLEND}, {"DestBlendAlpha", 208, FF_BLEND}, {"BlendOpAlpha", 209, FF_BLENDOP},
};
static const struct { const char *name; int id, fam; } fx_ss[] = {
    {"AddressU", 1, FF_ADDR}, {"AddressV", 2, FF_ADDR}, {"AddressW", 3, FF_ADDR}, {"BorderColor", 4, FF_PLAIN},
    {"MagFilter", 5, FF_FILTER}, {"MinFilter", 6, FF_FILTER}, {"MipFilter", 7, FF_FILTER}, {"MipMapLodBias", 8, FF_FLOAT},
    {"MaxMipLevel", 9, FF_PLAIN}, {"MaxAnisotropy", 10, FF_PLAIN}, {"SRGBTexture", 11, FF_PLAIN}, {"ElementIndex", 12, FF_PLAIN},
    {"DMapOffset", 13, FF_PLAIN},
};
static const struct { int fam; const char *name; uint32_t v; } fx_enum[] = {
    {FF_CULL, "NONE", 1}, {FF_CULL, "CW", 2}, {FF_CULL, "CCW", 3},
    {FF_FILL, "POINT", 1}, {FF_FILL, "WIREFRAME", 2}, {FF_FILL, "SOLID", 3},
    {FF_SHADE, "FLAT", 1}, {FF_SHADE, "GOURAUD", 2}, {FF_SHADE, "PHONG", 3},
    {FF_BLEND, "ZERO", 1}, {FF_BLEND, "ONE", 2}, {FF_BLEND, "SRCCOLOR", 3}, {FF_BLEND, "INVSRCCOLOR", 4}, {FF_BLEND, "SRCALPHA", 5},
    {FF_BLEND, "INVSRCALPHA", 6}, {FF_BLEND, "DESTALPHA", 7}, {FF_BLEND, "INVDESTALPHA", 8}, {FF_BLEND, "DESTCOLOR", 9},
    {FF_BLEND, "INVDESTCOLOR", 10}, {FF_BLEND, "SRCALPHASAT", 11}, {FF_BLEND, "BOTHSRCALPHA", 12}, {FF_BLEND, "BOTHINVSRCALPHA", 13},
    {FF_BLEND, "BLENDFACTOR", 14}, {FF_BLEND, "INVBLENDFACTOR", 15},
    {FF_CMP, "NEVER", 1}, {FF_CMP, "LESS", 2}, {FF_CMP, "EQUAL", 3}, {FF_CMP, "LESSEQUAL", 4}, {FF_CMP, "GREATER", 5},
    {FF_CMP, "NOTEQUAL", 6}, {FF_CMP, "GREATEREQUAL", 7}, {FF_CMP, "ALWAYS", 8},
    {FF_STENCIL, "KEEP", 1}, {FF_STENCIL, "ZERO", 2}, {FF_STENCIL, "REPLACE", 3}, {FF_STENCIL, "INCRSAT", 4}, {FF_STENCIL, "DECRSAT", 5},
    {FF_STENCIL, "INVERT", 6}, {FF_STENCIL, "INCR", 7}, {FF_STENCIL, "DECR", 8},
    {FF_BLENDOP, "ADD", 1}, {FF_BLENDOP, "SUBTRACT", 2}, {FF_BLENDOP, "REVSUBTRACT", 3}, {FF_BLENDOP, "MIN", 4}, {FF_BLENDOP, "MAX", 5},
    {FF_FOG, "NONE", 0}, {FF_FOG, "EXP", 1}, {FF_FOG, "EXP2", 2}, {FF_FOG, "LINEAR", 3},
    {FF_ADDR, "WRAP", 1}, {FF_ADDR, "MIRROR", 2}, {FF_ADDR, "CLAMP", 3}, {FF_ADDR, "BORDER", 4}, {FF_ADDR, "MIRRORONCE", 5},
    {FF_FILTER, "NONE", 0}, {FF_FILTER, "POINT", 1}, {FF_FILTER, "LINEAR", 2}, {FF_FILTER, "ANISOTROPIC", 3},
    {FF_FILTER, "PYRAMIDALQUAD", 6}, {FF_FILTER, "GAUSSIANQUAD", 7},
    {FF_MASK, "RED", 1}, {FF_MASK, "GREEN", 2}, {FF_MASK, "BLUE", 4}, {FF_MASK, "ALPHA", 8},
    {FF_MATSRC, "MATERIAL", 0}, {FF_MATSRC, "COLOR1", 1}, {FF_MATSRC, "COLOR2", 2},
};

/* The value of a state assignment: a number, symbols (joined with |), TRUE/FALSE, or a parameter by name. */
static int fx_state_value(fx_model *m, int fam, const char *text, uint32_t *out) {
    char buf[200]; snprintf(buf, sizeof buf, "%s", text);
    uint32_t total = 0;
    for (char *tok = strtok(buf, "| "); tok; tok = strtok(NULL, "| ")) {
        if (!fx_ci(tok, "true")) { total |= 1; continue; }
        if (!fx_ci(tok, "false")) continue;
        if (isdigit((unsigned char)tok[0]) || tok[0] == '-' || tok[0] == '.') {
            char *end;
            if (fam == FF_FLOAT) { float f = strtof(tok, &end); uint32_t b; memcpy(&b, &f, 4); total |= b; }
            else total |= (uint32_t)strtoul(tok, &end, 0);
            continue;
        }
        int found = 0;
        for (size_t i = 0; i < sizeof fx_enum / sizeof *fx_enum; i++)
            if (fx_enum[i].fam == fam && !fx_ci(fx_enum[i].name, tok)) { total |= fx_enum[i].v; found = 1; break; }
        if (!found) {
            fx_param *p = fx_find_param(m, tok);
            if (p && p->val) { uint32_t b; memcpy(&b, p->val, 4); if (fam == FF_FLOAT || p->type == FXT_FLOAT) { total |= b; found = 1; } else { total |= b; found = 1; } }
        }
        if (!found) return 0;
    }
    *out = total;
    return 1;
}

static void fx_apply_render_states(CPU *c, fx_effect *e, const fx_pass *ps) {
    for (int i = 0; i < ps->nstates; i++) {
        const fx_state *st = &ps->states[i];
        if (!fx_ci(st->name, "VertexShader") || !fx_ci(st->name, "PixelShader")) continue;
        int id = -1, fam = FF_PLAIN;
        for (size_t k = 0; k < sizeof fx_rs / sizeof *fx_rs; k++) if (!fx_ci(fx_rs[k].name, st->name)) { id = fx_rs[k].id; fam = fx_rs[k].fam; break; }
        uint32_t v;
        if (id < 0) { static int seen; if (seen++ < 20) fprintf(stderr, "[fx] pass state %s is not applied\n", st->name); continue; }
        if (!fx_state_value(e->m, fam, st->value, &v)) { fprintf(stderr, "[fx] pass state %s = %s is not understood\n", st->name, st->value); continue; }
        { uint64_t av[2] = { (uint64_t)id, v }; fx_state_call(c, e, 57, av, 2); }
    }
}
static void fx_apply_sampler(CPU *c, fx_effect *e, const fx_param *sp, uint32_t stage) {
    for (int i = 0; i < sp->nsstates; i++) {
        int id = -1, fam = FF_PLAIN;
        for (size_t k = 0; k < sizeof fx_ss / sizeof *fx_ss; k++) if (!fx_ci(fx_ss[k].name, sp->sstates[i].name)) { id = fx_ss[k].id; fam = fx_ss[k].fam; break; }
        uint32_t v;
        if (id < 0 || !fx_state_value(e->m, fam, sp->sstates[i].value, &v)) continue;
        uint64_t av[3] = { stage, (uint64_t)id, v };
        fx_state_call(c, e, 69, av, 3);
    }
    fx_param *tp = sp->sampler_texture[0] ? fx_find_param(e->m, sp->sampler_texture) : NULL;
    /* The texture is the one the sampler names, or one the game set on the sampler parameter itself (SetTexture accepts either). */
    uint64_t tex = tp && tp->texture ? tp->texture : sp->texture;
    if (tex) { uint64_t av[2] = { stage, tex }; fx_state_call(c, e, 65, av, 2); }
    else if (fx_tracing()) {
        static int seen;
        if (seen++ < 40) fprintf(stderr, "[fx] sampler %s (stage %u) has no texture; names texture parameter '%s'%s\n", sp->name, stage,
                                 sp->sampler_texture, tp ? " (found, empty)" : sp->sampler_texture[0] ? " (not found)" : "");
    }
}

/* HOST64_FX_SHOW=<file>: shader entries (one per line) whose constants are logged, register by register with the
 * values uploaded or the reason they were not, for the next three uploads after the file changes. Read once a second
 * while the game runs. */
static int fx_show(const fx_shader *sh) {
    static char list[2048];
    static uint64_t checked;
    static unsigned long seen_sum;
    static int left[64];
    const char *path = getenv("HOST64_FX_SHOW");
    if (!path || !*path) return 0;
    uint64_t now = void_host64_now_ns();
    if (now - checked > 1000000000ull) {
        checked = now;
        char buf[2048] = "";
        FILE *f = fopen(path, "r");
        size_t n = f ? fread(buf + 1, 1, sizeof buf - 3, f) : 0;
        if (f) fclose(f);
        buf[0] = '\n'; buf[n + 1] = '\n'; buf[n + 2] = 0;
        for (char *s = buf; *s; s++) if (*s == '\r') *s = '\n';
        unsigned long sum = 5381;
        for (const char *s = buf; *s; s++) sum = sum * 33 + (unsigned char)*s;
        if (sum != seen_sum) { seen_sum = sum; memcpy(list, buf, sizeof list); for (int i = 0; i < 64; i++) left[i] = 3; }
    }
    const char *e1 = strchr(sh->key, '|');                     /* key: hash|profile|entry|args */
    const char *e2 = e1 ? strchr(e1 + 1, '|') : NULL;
    const char *e3 = e2 ? strchr(e2 + 1, '|') : NULL;
    if (!e3 || e3 - e2 - 1 > 70) return 0;
    char needle[80];
    snprintf(needle, sizeof needle, "\n%.*s\n", (int)(e3 - e2 - 1), e2 + 1);
    const char *hit = strstr(list, needle);
    if (!hit) return 0;
    int slot = (int)((hit - list) % 64);
    return left[slot]-- > 0;
}

static void fx_upload_constants(CPU *c, fx_effect *e, fx_shader *sh, int vs, int with_samplers) {
    uint64_t scratch = fx_scratch();
    float *buf = (float *)void_guest64_mapped(scratch, 8192);
    if (!buf) return;
    int show = fx_show(sh);
    if (show) fprintf(stderr, "[fx] show %s (effect %p)\n", sh->key + 17, (void *)e);
    for (int i = 0; i < sh->nconst; i++) {
        fx_param *p = fx_find_param(e->m, sh->consts[i].name);
        if (show) {
            const float *v = p && p->val ? p->val : NULL;
            fprintf(stderr, "[fx] show   %s set %d reg %d count %d: %s%s %g %g %g %g\n", sh->consts[i].name, sh->consts[i].regset,
                    sh->consts[i].index, sh->consts[i].count, !p ? "no parameter" : p->touched ? "uploaded" : p->has_default ? "uploaded (default)" : "not uploaded (never set)",
                    v ? "" : " (no value)", v ? v[0] : 0.0, v && p->bytes > 4 ? v[1] : 0.0, v && p->bytes > 8 ? v[2] : 0.0, v && p->bytes > 12 ? v[3] : 0.0);
        }
        if (!p || (!p->touched && !p->has_default && sh->consts[i].regset != 3)) continue;   /* never set, no default: leave the device's constants alone */
        int idx = sh->consts[i].index, cnt = sh->consts[i].count;
        if (sh->consts[i].regset == 3) {                        /* sampler: the stage is the register */
            if (with_samplers) fx_apply_sampler(c, e, p, vs ? 257u + (uint32_t)idx : (uint32_t)idx);
            continue;
        }
        if (sh->consts[i].regset == 2) {
            float regs[256 * 4];
            int n = fx_param_regs(p, regs, 256);
            if (n > cnt) n = cnt;
            if (n <= 0) continue;
            memcpy(buf, regs, (size_t)n * 16);
            uint64_t av[3] = { (uint64_t)idx, scratch, (uint64_t)n };
            fx_state_call(c, e, vs ? 94 : 109, av, 3);
        } else if (sh->consts[i].regset == 0 && p->val) {       /* bool */
            int32_t *bi = (int32_t *)buf;
            for (int k = 0; k < cnt && k < (p->elems ? p->elems : 1); k++) { int32_t v; memcpy(&v, &p->val[k], 4); bi[k] = v != 0; }
            uint64_t av[3] = { (uint64_t)idx, scratch, (uint64_t)cnt };
            fx_state_call(c, e, vs ? 98 : 113, av, 3);
        } else if (sh->consts[i].regset == 1 && p->val) {       /* int4 */
            int32_t *ii = (int32_t *)buf;
            for (int k = 0; k < cnt; k++) { int32_t v; memcpy(&v, &p->val[k < (p->elems ? p->elems : 1) ? k : 0], 4); ii[k * 4] = v; ii[k * 4 + 1] = ii[k * 4 + 2] = ii[k * 4 + 3] = 0; }
            uint64_t av[3] = { (uint64_t)idx, scratch, (uint64_t)cnt };
            fx_state_call(c, e, vs ? 96 : 111, av, 3);
        }
    }
}

/* HOST64_FX_WHITE=<file>: a list of pixel shader entries (one per line), each replaced by a shader that writes white,
 * read again once a second while the game runs. Whitening a pass that makes a mask (shadows, ambient occlusion) shows
 * whether that pass darkens the picture, without restarting the game. */
static int fx_white(const char *entry) {
    static char list[2048];
    static uint64_t checked;
    static const char *path = (const char *)1;
    static unsigned calls;
    if (path == (const char *)1) path = getenv("HOST64_FX_WHITE");
    if (!path || !*path) return 0;
    uint64_t now = (calls++ & 63u) ? checked : void_host64_now_ns();
    if (now - checked > 1000000000ull) {
        checked = now;
        list[0] = 0;
        FILE *f = fopen(path, "r");
        if (f) { size_t n = fread(list + 1, 1, sizeof list - 3, f); list[0] = '\n'; list[n + 1] = '\n'; list[n + 2] = 0; fclose(f); }
        for (char *s = list; *s; s++) if (*s == '\r') *s = '\n';
    }
    char needle[80];
    snprintf(needle, sizeof needle, "\n%s\n", entry);
    return list[0] && strstr(list, needle) != NULL;
}
static fx_shader *fx_white_shader(const char *profile) {
    static fx_shader *made[4];
    int k = !strcmp(profile, "ps_3_0") ? 0 : !strcmp(profile, "ps_2_0") ? 1 : !strcmp(profile, "ps_2_b") ? 2 : 3;
    if (made[k]) return made[k]->code ? made[k] : NULL;
    made[k] = (fx_shader *)calloc(1, sizeof *made[k]);
    snprintf(made[k]->key, sizeof made[k]->key, "white|%s", profile);
    static const char src[] = "float4 __fxentry() : COLOR { return float4(1.0f, 1.0f, 1.0f, 1.0f); }\n";
    void *code = NULL; size_t csize = 0; char *msg = NULL;
    if (void_hlsl_compile(src, sizeof src - 1, "__fxentry", profile, 0, NULL, NULL, 0, NULL, NULL, NULL, 0, &code, &csize, &msg)) {
        made[k]->code = (uint8_t *)code; made[k]->size = csize;
    } else fprintf(stderr, "[fx] the white %s shader failed to compile: %s\n", profile, msg ? msg : "?");
    free(msg);
    return made[k]->code ? made[k] : NULL;
}

/* Everything a pass sets: shaders, render states, then constants and samplers. */
static uint32_t fx_apply_pass(CPU *c, fx_effect *e, fx_pass *ps) {
    /* A pass belongs to one model, so its shaders never change: fx_compiled hashes the whole source, once. */
    if (!ps->vs_done) { ps->vs_sh = ps->vs_entry[0] ? fx_compiled(e->m, ps->vs_entry, ps->vs_args, ps->vs_profile) : NULL; ps->vs_done = 1; }
    if (!ps->ps_done) { ps->ps_sh = ps->ps_entry[0] ? fx_compiled(e->m, ps->ps_entry, ps->ps_args, ps->ps_profile) : NULL; ps->ps_done = 1; }
    fx_shader *vs = ps->vs_sh;
    fx_shader *pxs = ps->ps_entry[0] && fx_white(ps->ps_entry) ? fx_white_shader(ps->ps_profile) : ps->ps_sh;
    uint64_t gv = vs ? fx_device_shader(c, e, vs, 1) : 0, gp = pxs ? fx_device_shader(c, e, pxs, 0) : 0;
    e->vs = vs; e->ps = pxs;
    fx_apply_render_states(c, e, ps);
    { uint64_t av[1] = { gv }; fx_state_call(c, e, 92, av, 1); }
    { uint64_t av[1] = { gp }; fx_state_call(c, e, 107, av, 1); }
    if (vs) fx_upload_constants(c, e, vs, 1, 1);
    if (pxs) fx_upload_constants(c, e, pxs, 0, 1);
    e->uploaded = e->generation;
    return (ps->vs_entry[0] && !vs) || (ps->ps_entry[0] && !pxs) ? 0x8876086Cu : 0;
}

/* ID3DXEffect */
static void fxe_get_pool(CPU *c) { uint64_t *pv = fx_out(A1(c)); if (pv) *pv = 0; c->rax = DX_OK; }
static void fxe_set_technique(CPU *c) {
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    if (r.kind != FXR_TECH) { c->rax = 0x8876086Cu; return; }
    e->current = r.a;
    c->rax = DX_OK;
}
static void fxe_get_current_technique(CPU *c) { fx_effect *e = fxs(c); c->rax = e && e->m->ntechs ? e->m->techs[e->current].handle : 0; }
static void fxe_validate_technique(CPU *c) { c->rax = DX_OK; }
static void fxe_find_next_valid(CPU *c) {                       /* handle (or NULL), out: the next technique, wrapping */
    fx_effect *e = fxs(c);
    fx_ref r = e ? fx_resolve(e, A1(c)) : (fx_ref){0};
    uint64_t *pv = fx_out(A2(c));
    if (!e || !pv || !e->m->ntechs) { c->rax = 0x8876086Cu; return; }
    int next = r.kind == FXR_TECH ? r.a + 1 : 0;
    if (next >= e->m->ntechs) { *pv = 0; c->rax = 0x8876086Cu; return; }
    *pv = e->m->techs[next].handle;
    c->rax = DX_OK;
}
static void fxe_is_parameter_used(CPU *c) { c->rax = 1; }
static void fxe_begin(CPU *c) {                                 /* passes*, flags */
    fx_effect *e = fxs(c);
    uint32_t *np = (uint32_t *)void_guest64_mapped(A1(c), 4);
    if (!e || !e->m->ntechs) { c->rax = 0x8876086Cu; return; }
    if (np) *np = (uint32_t)e->m->techs[e->current].npasses;
    e->in_effect = 1;
    c->rax = DX_OK;
}
static void fxe_begin_pass(CPU *c) {                            /* pass index */
    fx_effect *e = fxs(c);
    uint32_t i = (uint32_t)A1(c);
    if (!e || !e->m->ntechs || i >= (uint32_t)e->m->techs[e->current].npasses) { c->rax = 0x8876086Cu; return; }
    e->in_pass = 1; e->pass = (int)i;
    if (fx_tracing()) {
        static const void *seen_e[64]; static int n;
        int k = 0;
        while (k < n && seen_e[k] != (const void *)e) k++;
        if (k == n && n < 64) {
            seen_e[n++] = e;
            const uint64_t *ra = (const uint64_t *)void_guest64_mapped(c->rsp, 8);      /* the guest function that called it */
            fprintf(stderr, "[fx] BeginPass on effect %p: technique %s pass %u, %d parameters, first %s, called from %llx\n", (void *)e, e->m->techs[e->current].name, i,
                    e->m->nparams, e->m->nparams ? e->m->params[0].name : "-", ra ? (unsigned long long)*ra : 0ull);
        }
    }
    c->rax = e->device ? fx_apply_pass(c, e, &e->m->techs[e->current].passes[i]) : DX_OK;
}
static void fxe_commit(CPU *c) {                                /* values set since the pass began */
    fx_effect *e = fxs(c);
    if (e && e->device && e->in_pass && e->generation != e->uploaded) {
        if (e->vs) fx_upload_constants(c, e, e->vs, 1, 1);
        if (e->ps) fx_upload_constants(c, e, e->ps, 0, 1);
        e->uploaded = e->generation;
    }
    c->rax = DX_OK;
}
static void fxe_end_pass(CPU *c) { fx_effect *e = fxs(c); if (e) e->in_pass = 0; c->rax = DX_OK; }
static void fxe_end(CPU *c) { fx_effect *e = fxs(c); if (e) e->in_effect = 0; c->rax = DX_OK; }
static void fxe_get_device(CPU *c) {
    fx_effect *e = fxs(c);
    uint64_t *pv = fx_out(A1(c));
    if (!e || !pv) { c->rax = DX_E_INVALIDARG; return; }
    *pv = e->device;
    c->rax = DX_OK;
}
static void fxe_ok(CPU *c) { c->rax = DX_OK; }                  /* OnLostDevice, OnResetDevice, SetStateManager */
static void fxe_set_state_manager(CPU *c) {
    fx_effect *e = fxs(c);
    if (e && e->manager != A1(c)) {                             /* the effect holds a reference to its manager, as D3DX does */
        uint64_t old = e->manager;
        e->manager = A1(c);
        if (e->manager) tx_com(c, e->manager, 1, NULL, 0);      /* AddRef */
        if (old) tx_com(c, old, 2, NULL, 0);                    /* Release */
    }
    if (fx_tracing()) fprintf(stderr, "[fx] SetStateManager(%llx)\n", (unsigned long long)A1(c));
    c->rax = DX_OK;
}
static void fxe_get_state_manager(CPU *c) { fx_effect *e = fxs(c); uint64_t *pv = fx_out(A1(c)); if (pv) *pv = e ? e->manager : 0; c->rax = DX_OK; }
static void fxe_begin_block(CPU *c) { c->rax = DX_OK; }
static void fxe_end_block(CPU *c) { c->rax = 0; }
static void fxe_trace_slot(const char *what, CPU *c) {
    static int seen;
    if (fx_tracing() && seen++ < 40) fprintf(stderr, "[fx] %s(%llx, %llx, %llx)\n", what, (unsigned long long)A1(c), (unsigned long long)A2(c), (unsigned long long)A3(c));
}
static void fxe_end_block_traced(CPU *c) { fxe_trace_slot("EndParameterBlock", c); c->rax = 0; }
static void fxe_apply_block(CPU *c) { fxe_trace_slot("ApplyParameterBlock", c); c->rax = DX_OK; }
static void fxe_set_raw_value(CPU *c) { fxe_trace_slot("SetRawValue", c); c->rax = DX_OK; }
static void fxe_unhandled(CPU *c) {                             /* a slot the model does not answer yet, named by its sentinel */
    fprintf(stderr, "[fx] unhandled effect method (sentinel %llx)\n", (unsigned long long)void_dispatch64_import_target(c));
    c->rax = 0x80004001u;                                       /* E_NOTIMPL */
}

#define FX_EFFECT_SLOTS 76
static const void_shim64_fn g_fx_effect_methods[FX_EFFECT_SLOTS] = {
    /* 3 */ fxe_get_desc, fxe_param_desc, fxe_tech_desc, fxe_pass_desc, fxe_zero_desc,
    /* 8 */ fxe_get_parameter, fxe_get_parameter_by_name, fxe_get_parameter_by_semantic, fxe_get_parameter,
    /* 12 */ fxe_get_technique, fxe_get_technique_by_name, fxe_get_pass, fxe_get_pass_by_name, fxe_null_function, fxe_null_function,
    /* 18 */ fxe_get_annotation, fxe_get_annotation_by_name,
    /* 20 */ fxe_set_value, fxe_get_value,
    /* 22 */ fxe_set_bool, fxe_get_one, fxe_set_words_array, fxe_get_array,
    /* 26 */ fxe_set_int, fxe_get_one, fxe_set_words_array, fxe_get_array,
    /* 30 */ fxe_set_float, fxe_get_one, fxe_set_words_array, fxe_get_array,
    /* 34 */ fxe_set_vector, fxe_get_vector, fxe_set_vector_array, fxe_unhandled,
    /* 38 */ fxe_set_matrix_n, fxe_get_matrix_n, fxe_set_matrix_array_n, fxe_unhandled, fxe_set_matrix_ptr_n, fxe_unhandled,
    /* 44 */ fxe_set_matrix_t, fxe_get_matrix_t, fxe_set_matrix_array_t, fxe_unhandled, fxe_set_matrix_ptr_t, fxe_unhandled,
    /* 50 */ fxe_set_string, fxe_get_string, fxe_set_texture, fxe_get_texture, fxe_get_shader, fxe_get_shader, fxe_set_array_range,
    /* 57 */ fxe_get_pool, fxe_set_technique, fxe_get_current_technique, fxe_validate_technique, fxe_find_next_valid, fxe_is_parameter_used,
    /* 63 */ fxe_begin, fxe_begin_pass, fxe_commit, fxe_end_pass, fxe_end, fxe_get_device,
    /* 69 */ fxe_ok, fxe_ok, fxe_set_state_manager, fxe_get_state_manager, fxe_begin_block, fxe_end_block_traced, fxe_apply_block, fxe_ok,
    /* 77 */ fxe_unhandled, fxe_set_raw_value,
};
/* 3 + 76 = 79 slots: the last is SetRawValue (78). */

/* ID3DXEffectCompiler: the base-effect calls are the same, then SetLiteral, GetLiteral, CompileEffect, CompileShader. */
#define FX_COMPILER_SLOTS 58
static void fxc_set_literal(CPU *c) { c->rax = DX_OK; }
static void fxc_get_literal(CPU *c) { c->rax = 0x8876086Cu; }
static uint64_t fx_make_effect(fx_model *m, uint64_t device);
#define FX_MAGIC 0x46343648u    /* "H64F" */
/* CompileEffect gives the game an ID3DXBuffer holding the "compiled" effect, which it keeps and later hands to
 * D3DXCreateEffect. The buffer here is a private container: the magic, the macros and include files the compiler was
 * given (the later create has neither), and the source text. */
static void fx_put(uint8_t **p, const void *src, size_t n) { memcpy(*p, src, n); *p += n; }
static void fxc_compile_effect(CPU *c) {                        /* flags, ppEffect (an ID3DXBuffer), ppErrors */
    fx_effect *e = fxs(c);
    uint64_t *pv = fx_out(A2(c));
    uint64_t *pe = fx_out(A3(c));
    if (pe) *pe = 0;
    if (!e || !pv) { c->rax = DX_E_INVALIDARG; return; }
    fx_model *m = e->m;
    size_t size = 4 + 4 + 4 + 4 + m->source_len;
    for (int i = 0; i < m->nmacros; i++) size += strlen(m->macro_names[i]) + strlen(m->macro_values[i]) + 2;
    for (int i = 0; i < m->nincludes; i++) size += strlen(m->includes[i].name) + 1 + 4 + m->includes[i].size;
    uint64_t buf = make_buffer((uint32_t)size);
    dx_buffer *b = buf ? (dx_buffer *)((const uint64_t *)void_guest64_mapped(buf, 24))[2] : NULL;
    uint8_t *dst = b ? (uint8_t *)void_guest64_mapped(b->data, size) : NULL;
    if (!dst) { c->rax = DX_E_OUTOFMEMORY; return; }
    uint32_t magic = FX_MAGIC, n32;
    fx_put(&dst, &magic, 4);
    n32 = (uint32_t)m->nmacros; fx_put(&dst, &n32, 4);
    for (int i = 0; i < m->nmacros; i++) { fx_put(&dst, m->macro_names[i], strlen(m->macro_names[i]) + 1); fx_put(&dst, m->macro_values[i], strlen(m->macro_values[i]) + 1); }
    n32 = (uint32_t)m->nincludes; fx_put(&dst, &n32, 4);
    for (int i = 0; i < m->nincludes; i++) {
        fx_put(&dst, m->includes[i].name, strlen(m->includes[i].name) + 1);
        n32 = (uint32_t)m->includes[i].size; fx_put(&dst, &n32, 4);
        fx_put(&dst, m->includes[i].data, m->includes[i].size);
    }
    n32 = (uint32_t)m->source_len; fx_put(&dst, &n32, 4);
    fx_put(&dst, m->source, m->source_len);
    *pv = buf;
    c->rax = DX_OK;
}
static void fxc_compile_shader(CPU *c) { c->rax = 0x80004001u; }
static void_shim64_fn g_fx_compiler_methods[FX_COMPILER_SLOTS];

static uint64_t fx_make_effect(fx_model *m, uint64_t device) {
    fx_effect *e = (fx_effect *)calloc(1, sizeof *e);
    if (!e) return 0;
    e->m = m; e->device = device;
    return dx_object("ID3DXEffect", g_fx_effect_methods, FX_EFFECT_SLOTS, e);
}
static uint64_t fx_make_compiler(fx_model *m, uint64_t device) {
    if (!g_fx_compiler_methods[0]) {
        for (int i = 0; i < FX_COMPILER_SLOTS; i++) g_fx_compiler_methods[i] = i < 54 ? g_fx_effect_methods[i] : fxe_unhandled;
        g_fx_compiler_methods[54] = fxc_set_literal; g_fx_compiler_methods[55] = fxc_get_literal;
        g_fx_compiler_methods[56] = fxc_compile_effect; g_fx_compiler_methods[57] = fxc_compile_shader;
    }
    fx_effect *e = (fx_effect *)calloc(1, sizeof *e);
    if (!e) return 0;
    e->m = m; e->device = device;
    return dx_object("ID3DXEffectCompiler", g_fx_compiler_methods, FX_COMPILER_SLOTS, e);
}

static void fx_add_macro(fx_model *m, const char *name, const char *value) {
    m->macro_names = (char **)realloc(m->macro_names, sizeof(char *) * (size_t)(m->nmacros + 1));
    m->macro_values = (char **)realloc(m->macro_values, sizeof(char *) * (size_t)(m->nmacros + 1));
    m->macro_names[m->nmacros] = strdup(name); m->macro_values[m->nmacros] = strdup(value);
    m->nmacros++;
}
static void fx_add_include(fx_model *m, const char *name, const char *data, size_t size) {
    m->includes = (fx_include *)realloc(m->includes, sizeof(fx_include) * (size_t)(m->nincludes + 1));
    fx_include *in = &m->includes[m->nincludes++];
    in->name = strdup(name); in->data = (char *)malloc(size + 1); memcpy(in->data, data, size); in->data[size] = 0; in->size = size;
}
/* #include "x" lines of a text: x is fetched from the game's ID3DXInclude (Open is slot 0, Close slot 1), recursively. */
static void fx_scan_includes(CPU *c, fx_model *m, uint64_t inc, const char *text, size_t n, int depth) {
    if (!inc || depth > 8) return;
    for (size_t i = 0; i + 8 < n; i++) {
        if (strncmp(text + i, "#include", 8)) continue;
        size_t j = i + 8;
        while (j < n && (text[j] == ' ' || text[j] == '\t')) j++;
        if (j >= n || (text[j] != '"' && text[j] != '<')) continue;
        char close = text[j] == '"' ? '"' : '>';
        j++;
        size_t k = j;
        while (k < n && text[k] != close && text[k] != '\n') k++;
        char name[260];
        size_t len = k - j < 259 ? k - j : 259;
        memcpy(name, text + j, len); name[len] = 0;
        int have = 0;
        for (int q = 0; q < m->nincludes; q++) if (!strcmp(m->includes[q].name, name)) have = 1;
        if (have) continue;
        uint64_t sc = fx_scratch();
        char *g = (char *)void_guest64_mapped(sc + 4096, 260);
        uint64_t *pdata = (uint64_t *)void_guest64_mapped(sc + 8200, 16);
        if (!g || !pdata) return;
        memcpy(g, name, len + 1);
        pdata[0] = 0; pdata[1] = 0;
        uint64_t a[5] = { close == '"' ? 0u : 1u, sc + 4096, 0, sc + 8200, sc + 8208 };
        uint32_t hr = (uint32_t)tx_com(c, inc, 0, a, 5);
        uint32_t bytes = *(uint32_t *)&pdata[1];
        const char *d = hr == 0 && pdata[0] ? (const char *)void_guest64_mapped(pdata[0], bytes ? bytes : 1) : NULL;
        if (!d) { fprintf(stderr, "[fx] include %s was not found (0x%08x)\n", name, hr); continue; }
        fx_add_include(m, name, d, bytes);
        { uint64_t cl[1] = { pdata[0] }; tx_com(c, inc, 1, cl, 1); }
        fx_scan_includes(c, m, inc, m->includes[m->nincludes - 1].data, bytes, depth + 1);
    }
}

static void fx_trace_model(const fx_model *m) {
    fprintf(stderr, "[fx] effect: %d parameters, %d techniques, %d functions, %d macros, %d includes\n", m->nparams, m->ntechs, m->nfuncs, m->nmacros, m->nincludes);
    if (m->nparams <= 3 && m->source) fprintf(stderr, "[fx] small effect source:\n%.2400s\n[fx] end of source\n", m->source);
    for (int i = 0; i < m->nparams; i++) fprintf(stderr, "[fx]   param %s class %d type %d %dx%d[%d] sem '%s'\n", m->params[i].name, m->params[i].cls, m->params[i].type, m->params[i].rows, m->params[i].cols, m->params[i].elems, m->params[i].semantic);
    for (int i = 0; i < m->ntechs; i++) {
        fprintf(stderr, "[fx]   technique %s, %d passes\n", m->techs[i].name, m->techs[i].npasses);
        for (int k = 0; k < m->techs[i].npasses; k++) fprintf(stderr, "[fx]     pass %s vs %s(%s) ps %s(%s)\n", m->techs[i].passes[k].name, m->techs[i].passes[k].vs_entry, m->techs[i].passes[k].vs_args, m->techs[i].passes[k].ps_entry, m->techs[i].passes[k].ps_args);
    }
}

/* The source the game hands over (text, a container CompileEffect made, or an fxc binary), as a model. */
static fx_model *fx_model_create(CPU *c, uint64_t data, uint32_t size, uint64_t defines, uint64_t include) {
    const uint8_t *p = (const uint8_t *)void_guest64_mapped(data, size ? size : 1);
    if (!p || !size) return NULL;
    fx_model *m;
    if (size >= 4 && *(const uint32_t *)p == FX_MAGIC) {
        const uint8_t *q = p + 4, *end = p + size;
        uint32_t nm, ni, ns;
        memcpy(&nm, q, 4); q += 4;
        char **names = (char **)calloc(nm + 1, sizeof(char *)), **values = (char **)calloc(nm + 1, sizeof(char *));
        for (uint32_t i = 0; i < nm && q < end; i++) { names[i] = (char *)q; q += strlen((const char *)q) + 1; values[i] = (char *)q; q += strlen((const char *)q) + 1; }
        memcpy(&ni, q, 4); q += 4;
        const char **inames = (const char **)calloc(ni + 1, sizeof(char *)); const uint8_t **idata = (const uint8_t **)calloc(ni + 1, sizeof(char *)); uint32_t *isizes = (uint32_t *)calloc(ni + 1, 4);
        for (uint32_t i = 0; i < ni && q < end; i++) { inames[i] = (const char *)q; q += strlen((const char *)q) + 1; memcpy(&isizes[i], q, 4); q += 4; idata[i] = q; q += isizes[i]; }
        memcpy(&ns, q, 4); q += 4;
        m = fx_parse((const char *)q, ns);
        for (uint32_t i = 0; i < nm; i++) fx_add_macro(m, names[i], values[i]);
        for (uint32_t i = 0; i < ni; i++) fx_add_include(m, inames[i], (const char *)idata[i], isizes[i]);
        free(names); free(values); free(inames); free(idata); free(isizes);
    } else if (size >= 4 && p[0] == 0x01 && p[1] == 0x09 && p[2] == 0xFF && p[3] == 0xFE) {
        fprintf(stderr, "[fx] a compiled effect binary (fx_2_0) is not supported yet\n");
        return NULL;
    } else {
        m = fx_parse((const char *)p, size);
        for (uint64_t d = defines; d;) {                       /* D3DXMACRO { Name, Definition }, ended by a NULL Name */
            const uint64_t *e = (const uint64_t *)void_guest64_mapped(d, 16);
            if (!e || !e[0]) break;
            const char *nm = (const char *)void_guest64_mapped(e[0], 1), *df = e[1] ? (const char *)void_guest64_mapped(e[1], 1) : "";
            if (nm) fx_add_macro(m, nm, df ? df : "");
            d += 16;
        }
        fx_scan_includes(c, m, include, m->source, m->source_len, 0);
    }
    if (fx_tracing()) fx_trace_model(m);
    return m;
}

/* D3DXCreateEffect(device, data, size, defines, include, flags, pool, ppEffect, ppErrors) */
static void fx_CreateEffect(CPU *c) {
    uint64_t *pv = fx_out(dx_stack(c, 7)), *pe = fx_out(dx_stack(c, 8));
    if (pe) *pe = 0;
    fx_model *m = fx_model_create(c, A1(c), (uint32_t)A2(c), A3(c), dx_stack(c, 4));
    if (!pv || !m) { c->rax = 0x88760B59u; return; }
    *pv = fx_make_effect(m, A0(c));
    c->rax = *pv ? DX_OK : DX_E_OUTOFMEMORY;
}
/* D3DXCreateEffectCompiler(data, size, defines, include, flags, ppCompiler, ppErrors) */
static void fx_CreateEffectCompiler(CPU *c) {
    uint64_t *pv = fx_out(dx_stack(c, 5)), *pe = fx_out(dx_stack(c, 6));
    if (pe) *pe = 0;
    fx_model *m = fx_model_create(c, A0(c), (uint32_t)A1(c), A2(c), A3(c));
    if (!pv || !m) { c->rax = 0x88760B59u; return; }
    *pv = fx_make_compiler(m, 0);
    c->rax = *pv ? DX_OK : DX_E_OUTOFMEMORY;
}

/* ------------------------------------------------------------------------------------------------- shaders
 * D3DXPreprocessShader, D3DXCompileShader (vkd3d-shader, hlsl_vkd3d.c) and D3DXGetShaderConstantTable. */
typedef struct { int n; char **names, **values; int ninc; fx_include *inc; } sh_input;

static void sh_input_free(sh_input *in) {
    for (int i = 0; i < in->n; i++) { free(in->names[i]); free(in->values[i]); }
    for (int i = 0; i < in->ninc; i++) { free(in->inc[i].name); free(in->inc[i].data); }
    free(in->names); free(in->values); free(in->inc);
}

/* The D3DXMACRO list (name, definition pointers; a NULL name ends it). */
static void sh_read_defines(sh_input *in, uint64_t defs) {
    for (int i = 0; defs && i < 256; i++) {
        const uint64_t *d = (const uint64_t *)void_guest64_mapped(defs + 16ull * (uint64_t)i, 16);
        if (!d || !d[0]) break;
        const char *n = (const char *)void_guest64_mapped(d[0], 1), *v = d[1] ? (const char *)void_guest64_mapped(d[1], 1) : "";
        if (!n) break;
        in->names = (char **)realloc(in->names, sizeof(char *) * (size_t)(in->n + 1));
        in->values = (char **)realloc(in->values, sizeof(char *) * (size_t)(in->n + 1));
        in->names[in->n] = strdup(n); in->values[in->n] = strdup(v ? v : "");
        in->n++;
    }
}

/* #include lines, fetched through the game's ID3DXInclude (Open is slot 0, Close slot 1), recursively. */
static void sh_read_includes(CPU *c, sh_input *in, uint64_t inc, uint64_t scratch, const char *text, size_t n, int depth) {
    if (!inc || depth > 8) return;
    for (size_t i = 0; i + 8 < n; i++) {
        if (strncmp(text + i, "#include", 8)) continue;
        size_t j = i + 8;
        while (j < n && (text[j] == ' ' || text[j] == '\t')) j++;
        if (j >= n || (text[j] != '"' && text[j] != '<')) continue;
        char close = text[j] == '"' ? '"' : '>';
        size_t k = ++j;
        while (k < n && text[k] != close && text[k] != '\n') k++;
        char name[260];
        size_t len = k - j < 259 ? k - j : 259;
        memcpy(name, text + j, len); name[len] = 0;
        int have = 0;
        for (int q = 0; q < in->ninc; q++) if (!strcmp(in->inc[q].name, name)) have = 1;
        if (have) continue;
        char *g = (char *)void_guest64_mapped(scratch, 260);
        uint64_t *pdata = (uint64_t *)void_guest64_mapped(scratch + 264, 16);
        if (!g || !pdata) return;
        memcpy(g, name, len + 1);
        pdata[0] = 0; pdata[1] = 0;
        uint64_t a[5] = { close == '"' ? 0u : 1u, scratch, 0, scratch + 264, scratch + 272 };
        uint32_t hr = (uint32_t)tx_com(c, inc, 0, a, 5);
        uint32_t bytes = (uint32_t)pdata[1];
        const char *d = hr == 0 && pdata[0] ? (const char *)void_guest64_mapped(pdata[0], bytes ? bytes : 1) : NULL;
        if (!d) { fprintf(stderr, "[d3dx] include %s was not found (0x%08x)\n", name, hr); continue; }
        in->inc = (fx_include *)realloc(in->inc, sizeof(fx_include) * (size_t)(in->ninc + 1));
        fx_include *e = &in->inc[in->ninc++];
        e->name = strdup(name); e->data = (char *)malloc((size_t)bytes + 1); memcpy(e->data, d, bytes); e->data[bytes] = 0; e->size = bytes;
        uint64_t cl[1] = { pdata[0] };
        tx_com(c, inc, 1, cl, 1);
        sh_read_includes(c, in, inc, scratch, in->inc[in->ninc - 1].data, bytes, depth + 1);
    }
}

static int sh_gather(CPU *c, sh_input *in, uint64_t src, size_t len, uint64_t defs, uint64_t inc, const char **text) {
    memset(in, 0, sizeof *in);
    *text = (const char *)void_guest64_mapped(src, len ? len : 1);
    if (!*text) return 0;
    sh_read_defines(in, defs);
    uint64_t scratch = void_heap64_alloc(320, 1);
    if (scratch) { sh_read_includes(c, in, inc, scratch, *text, len, 0); void_heap64_free(scratch); }
    return 1;
}

/* The include table as hlsl_vkd3d.c takes it; free with sh_tables_free. */
typedef struct { const char **names; const unsigned char **data; uint32_t *sizes; } sh_tables;
static sh_tables sh_tables_of(const sh_input *in) {
    sh_tables t;
    t.names = (const char **)calloc((size_t)in->ninc + 1, sizeof(char *));
    t.data = (const unsigned char **)calloc((size_t)in->ninc + 1, sizeof(char *));
    t.sizes = (uint32_t *)calloc((size_t)in->ninc + 1, 4);
    for (int i = 0; i < in->ninc && t.names && t.data && t.sizes; i++) {
        t.names[i] = in->inc[i].name; t.data[i] = (const unsigned char *)in->inc[i].data; t.sizes[i] = (uint32_t)in->inc[i].size;
    }
    return t;
}
static void sh_tables_free(sh_tables *t) { free(t->names); free(t->data); free(t->sizes); }

static uint64_t sh_buffer(const void *data, size_t size) {
    uint64_t buf = make_buffer((uint32_t)size);
    const uint64_t *o = buf ? (const uint64_t *)void_guest64_mapped(buf, 24) : NULL;
    dx_buffer *b = o ? (dx_buffer *)(uintptr_t)o[2] : NULL;
    uint8_t *d = b ? (uint8_t *)void_guest64_mapped(b->data, size ? size : 1) : NULL;
    if (!d) return 0;
    memcpy(d, data, size);
    return buf;
}
static void sh_errors(uint64_t out, const char *msg) {
    uint64_t *p = out ? (uint64_t *)void_guest64_mapped(out, 8) : NULL;
    if (p) *p = msg ? sh_buffer(msg, strlen(msg) + 1) : 0;
}

/* (src, len, defines, include, ppText, ppErrors) */
static void sh_PreprocessShader(CPU *c) {
    sh_input in; const char *text;
    uint64_t *pout = (uint64_t *)void_guest64_mapped(dx_stack(c, 4), 8);
    if (!pout || !sh_gather(c, &in, A0(c), (size_t)(uint32_t)A1(c), A2(c), A3(c), &text)) { c->rax = DX_E_INVALIDARG; return; }
    sh_tables tb = sh_tables_of(&in);
    char *out = NULL, *msg = NULL; size_t out_size = 0;
    int ok = void_hlsl_preprocess(text, (size_t)(uint32_t)A1(c), (const char *const *)in.names, (const char *const *)in.values, (unsigned)in.n,
                                  tb.names, tb.data, tb.sizes, (unsigned)in.ninc, &out, &out_size, &msg);
    *pout = ok ? sh_buffer(out, out_size) : 0;
    sh_errors(dx_stack(c, 5), ok ? NULL : msg);
    if (!ok) fprintf(stderr, "[d3dx] D3DXPreprocessShader failed:\n%s\n", msg ? msg : "(no message)");
    c->rax = ok && *pout ? DX_OK : 0x80004005u;                                   /* E_FAIL */
    free(out); free(msg);
    sh_tables_free(&tb);
    sh_input_free(&in);
}

/* ---- ID3DXConstantTable over a guest copy of the shader's CTAB ---- */
/* Every constant the table hands out a handle for: a top-level constant, an element of an array or a member of a
   struct. Elements and members need handles of their own: the engine walks an array by asking for its elements and
   recurses until an element describes a single value, so returning the array itself for element 0 recurses forever. */
typedef struct { uint32_t name, type, set, reg, regs, def, elements, first, children; } sh_node;
typedef struct { uint64_t blob, handles; uint32_t size, count, version, nodes; sh_node node[]; } sh_ctable;
#define SH_CTHD 0x44485443u                                                       /* 'CTHD' */
#define SH_MAX_NODES 16384u

static const uint8_t *sh_ct_bytes(const sh_ctable *t) { return (const uint8_t *)void_guest64_mapped(t->blob, t->size); }
static uint32_t sh_u32(const uint8_t *b, uint32_t off) { uint32_t v; memcpy(&v, b + off, 4); return v; }
static uint16_t sh_u16(const uint8_t *b, uint32_t off) { uint16_t v; memcpy(&v, b + off, 2); return v; }
static int sh_type_ok(uint32_t size, uint32_t type) { return type && type + 16u <= size; }
static uint64_t sh_handle(const sh_ctable *t, uint32_t k) { return t->handles + 8ull * k; }
/* The registers one value of CTAB type `type` takes: a matrix column or row each, structs their members in order. */
static uint32_t sh_type_regs(const uint8_t *b, uint32_t size, uint32_t type, int depth) {
    if (!sh_type_ok(size, type) || depth > 8) return 0;
    uint32_t cls = sh_u16(b, type), rows = sh_u16(b, type + 4), cols = sh_u16(b, type + 6);
    uint32_t elements = sh_u16(b, type + 8) ? sh_u16(b, type + 8) : 1, members = sh_u16(b, type + 10), info = sh_u32(b, type + 12);
    uint32_t one = 0;
    if (cls == 5) {                                                               /* D3DXPC_STRUCT */
        for (uint32_t m = 0; m < members && info + 8ull * (m + 1) <= size; m++) one += sh_type_regs(b, size, sh_u32(b, info + 8 * m + 4), depth + 1);
    } else one = cls == 3 ? cols : rows;                                          /* MATRIX_COLUMNS: one register per column */
    return one * elements;
}
/* The handle tree of a CTAB blob: the top-level constants first, in table order, then the children of each node. */
static sh_node *sh_ct_nodes(const uint8_t *b, uint32_t size, uint32_t count, uint32_t *out) {
    uint32_t cap = count + 16, n = 0, base = sh_u32(b, 16);
    sh_node *v = (sh_node *)malloc(cap * sizeof *v);
    if (!v) return NULL;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t info = base + 20 * i, type = sh_u32(b, info + 12);
        sh_node x = { sh_u32(b, info), type, sh_u16(b, info + 4), sh_u16(b, info + 6), sh_u16(b, info + 8), sh_u32(b, info + 16), 1, 0, 0 };
        if (sh_type_ok(size, type) && sh_u16(b, type + 8) > 1) x.elements = sh_u16(b, type + 8);
        v[n++] = x;
    }
    for (uint32_t k = 0; k < n; k++) {
        sh_node p = v[k];
        if (!sh_type_ok(size, p.type)) continue;
        uint32_t members = sh_u16(b, p.type + 10), minfo = sh_u32(b, p.type + 12);
        uint32_t kids = p.elements > 1 ? p.elements : sh_u16(b, p.type) == 5 ? members : 0;
        if (!kids || n + kids > SH_MAX_NODES) continue;
        if (n + kids > cap) {
            cap = (n + kids) * 2;
            sh_node *w = (sh_node *)realloc(v, cap * sizeof *v);
            if (!w) break;
            v = w;
        }
        v[k].first = n; v[k].children = kids;
        uint32_t reg = p.reg, left = p.regs;
        for (uint32_t e = 0; e < kids; e++) {
            sh_node x = p;
            x.first = x.children = 0; x.elements = 1;
            if (p.elements > 1) {                                                 /* element e of an array */
                /* What one element takes comes from the type: RegisterCount stops after the last element the shader
                   uses, so g[7] with two samplers in use counts 2 registers, and element 1 still sits one past 0. */
                uint32_t per = sh_type_regs(b, size, p.type, 0) / p.elements;
                uint32_t at = e * per;
                x.reg = p.reg + at; x.regs = at >= p.regs ? 0 : p.regs - at < per ? p.regs - at : per;
            } else {                                                              /* member e of a struct */
                if (minfo + 8ull * (e + 1) <= size) { x.name = sh_u32(b, minfo + 8 * e); x.type = sh_u32(b, minfo + 8 * e + 4); }
                else x.type = 0;
                uint32_t want = sh_type_regs(b, size, x.type, 0);
                x.reg = reg; x.regs = want < left ? want : left;
                reg += x.regs; left -= x.regs;
                if (sh_type_ok(size, x.type) && sh_u16(b, x.type + 8) > 1) x.elements = sh_u16(b, x.type + 8);
            }
            x.def = p.def ? p.def + 16 * (x.reg - p.reg) : 0;
            v[n++] = x;
        }
    }
    *out = n;
    return v;
}
static const char *sh_ct_name(const sh_ctable *t, const uint8_t *b, const sh_node *x) { return x->name < t->size ? (const char *)b + x->name : ""; }
/* The node a handle names: one of ours, or a constant's name ('$' prefix allowed) among the top-level constants. */
static int sh_ct_index(const sh_ctable *t, uint64_t h) {
    if (!h) return -1;
    if (h >= t->handles && h < t->handles + 8ull * t->nodes) return (int)((h - t->handles) / 8);
    const char *name = (const char *)void_guest64_mapped(h, 1);
    const uint8_t *b = sh_ct_bytes(t);
    if (!name || !b) return -1;
    const char *n0 = name[0] == '$' ? name + 1 : name;
    for (uint32_t i = 0; i < t->count; i++) {
        const char *s = sh_ct_name(t, b, &t->node[i]);
        if (!strcmp(s, name) || !strcmp(s, n0)) return (int)i;
    }
    return -1;
}
static void ct_buf_ptr(CPU *c) { sh_ctable *t = (sh_ctable *)dx_state(c); c->rax = t ? t->blob : 0; }
static void ct_buf_size(CPU *c) { sh_ctable *t = (sh_ctable *)dx_state(c); c->rax = t ? t->size : 0; }
static void ct_get_desc(CPU *c) {                                                 /* D3DXCONSTANTTABLE_DESC: Creator, Version, Constants */
    sh_ctable *t = (sh_ctable *)dx_state(c);
    uint8_t *d = (uint8_t *)void_guest64_mapped(A1(c), 16);
    const uint8_t *b = t ? sh_ct_bytes(t) : NULL;
    if (!d || !b) { c->rax = DX_E_INVALIDARG; return; }
    uint64_t creator = sh_u32(b, 4) < t->size ? t->blob + sh_u32(b, 4) : 0;
    memcpy(d, &creator, 8); memcpy(d + 8, &t->version, 4); memcpy(d + 12, &t->count, 4);
    c->rax = DX_OK;
}
static void ct_get_constant_desc(CPU *c) {                                        /* (h, desc, *count): D3DXCONSTANT_DESC, 56 bytes */
    sh_ctable *t = (sh_ctable *)dx_state(c);
    int i = t ? sh_ct_index(t, A1(c)) : -1;
    const uint8_t *b = t ? sh_ct_bytes(t) : NULL;
    uint32_t *count = A3(c) ? (uint32_t *)void_guest64_mapped(A3(c), 4) : NULL;
    if (i < 0 || !b) { c->rax = 0x8876086Cu; return; }
    const sh_node *x = &t->node[i];
    uint8_t *d = A2(c) ? (uint8_t *)void_guest64_mapped(A2(c), 56) : NULL;
    if (d) {
        uint32_t ty = x->type;
        int ok = sh_type_ok(t->size, ty);
        uint64_t name = x->name < t->size ? t->blob + x->name : 0, def = x->def && x->def < t->size ? t->blob + x->def : 0;
        uint32_t v[10] = { x->set, x->reg, x->regs,
                           ok ? sh_u16(b, ty) : 0, ok ? sh_u16(b, ty + 2) : 0, ok ? sh_u16(b, ty + 4) : 0, ok ? sh_u16(b, ty + 6) : 0,
                           x->elements, ok ? sh_u16(b, ty + 10) : 0, 0 };
        v[9] = v[5] * v[6] * v[7] * 4;                                            /* Bytes: rows * columns * elements * 4 */
        memcpy(d, &name, 8); memcpy(d + 8, v, 40); memcpy(d + 48, &def, 8);
    }
    if (count) *count = 1;
    c->rax = DX_OK;
}
static void ct_get_sampler_index(CPU *c) {
    sh_ctable *t = (sh_ctable *)dx_state(c);
    int i = t ? sh_ct_index(t, A1(c)) : -1;
    c->rax = i >= 0 && t->node[i].set == 3 ? t->node[i].reg : 0xFFFFFFFFu;
}
static void ct_get_constant(CPU *c) {                                             /* (parent, index): a top-level constant or a struct member */
    sh_ctable *t = (sh_ctable *)dx_state(c);
    uint32_t k = (uint32_t)A2(c);
    if (!t) { c->rax = 0; return; }
    if (!A1(c)) { c->rax = k < t->count ? sh_handle(t, k) : 0; return; }
    int p = sh_ct_index(t, A1(c));
    c->rax = p >= 0 && t->node[p].elements == 1 && k < t->node[p].children ? sh_handle(t, t->node[p].first + k) : 0;
}
static void ct_get_constant_by_name(CPU *c) {                                     /* (parent, name) */
    sh_ctable *t = (sh_ctable *)dx_state(c);
    if (!t) { c->rax = 0; return; }
    if (!A1(c)) { int i = sh_ct_index(t, A2(c)); c->rax = i >= 0 && (uint32_t)i < t->count ? sh_handle(t, (uint32_t)i) : 0; return; }
    int p = sh_ct_index(t, A1(c));
    const char *name = (const char *)void_guest64_mapped(A2(c), 1);
    const uint8_t *b = sh_ct_bytes(t);
    c->rax = 0;
    if (p < 0 || !name || !b || t->node[p].elements != 1) return;
    for (uint32_t k = 0; k < t->node[p].children; k++)
        if (!strcmp(sh_ct_name(t, b, &t->node[t->node[p].first + k]), name)) { c->rax = sh_handle(t, t->node[p].first + k); return; }
}
static void ct_get_constant_element(CPU *c) {                                     /* (h, index): element 0 of a non-array is itself */
    sh_ctable *t = (sh_ctable *)dx_state(c);
    int i = t ? sh_ct_index(t, A1(c)) : -1;
    uint32_t k = (uint32_t)A2(c);
    if (i < 0) c->rax = 0;
    else if (t->node[i].elements > 1) c->rax = k < t->node[i].children ? sh_handle(t, t->node[i].first + k) : 0;
    else c->rax = k == 0 ? sh_handle(t, (uint32_t)i) : 0;
}

/* Write `regs` registers of register set `set` (0 bool, 1 int, 2 float) from `vals` (4 per register) through the device. */
static uint32_t sh_ct_write(CPU *c, const sh_ctable *t, uint64_t device, uint32_t set, uint32_t reg, const float *vals, uint32_t regs) {
    int pixel = (t->version & 0xFFFF0000u) == 0xFFFF0000u;
    if (set > 2 || !regs) return DX_OK;                                           /* samplers take no values */
    uint64_t g = void_heap64_alloc(16ull * regs, 1);
    uint8_t *p = g ? (uint8_t *)void_guest64_mapped(g, 16ull * regs) : NULL;
    if (!p) return DX_E_OUTOFMEMORY;
    int slot;
    if (set == 2) { memcpy(p, vals, 16ull * regs); slot = pixel ? 109 : 94; }   /* Set{Pixel,Vertex}ShaderConstantF */
    else if (set == 1) { for (uint32_t k = 0; k < 4 * regs; k++) { int32_t v = (int32_t)vals[k]; memcpy(p + 4 * k, &v, 4); } slot = pixel ? 111 : 96; }
    else { for (uint32_t k = 0; k < regs; k++) { int32_t v = vals[4 * k] != 0.0f; memcpy(p + 4 * k, &v, 4); } slot = pixel ? 113 : 98; }
    uint64_t a[3] = { reg, g, regs };
    uint32_t hr = (uint32_t)tx_com(c, device, slot, a, 3);
    void_heap64_free(g);
    return hr;
}
/* Set constant `i` from `n` floats laid out as D3DX does (row-major elements). */
static uint32_t sh_ct_set(CPU *c, const sh_ctable *t, uint64_t device, int i, const float *data, uint32_t n) {
    const uint8_t *b = sh_ct_bytes(t);
    if (!b || i < 0) return 0x8876086Cu;
    const sh_node *x = &t->node[i];
    uint32_t type = x->type;
    if (!sh_type_ok(t->size, type)) return 0x8876086Cu;
    uint32_t set = x->set, reg = x->reg, regs = x->regs;
    uint32_t cls = sh_u16(b, type), rows = sh_u16(b, type + 4), cols = sh_u16(b, type + 6);
    uint32_t elements = x->elements, per = rows * cols;
    if (cls == 5) return DX_OK;                                                   /* whole structs are set member by member */
    if (regs > 256) regs = 256;
    float *buf = (float *)calloc(4ull * regs + 4, sizeof(float));
    if (!buf) return DX_E_OUTOFMEMORY;
    uint32_t regs_per = sh_type_regs(b, t->size, type, 0) / elements;            /* not regs / elements: see sh_ct_nodes */
    if (!regs_per) regs_per = 1;
    for (uint32_t e = 0; e < elements && e * per < n; e++)
        for (uint32_t r = 0; r < regs_per && e * regs_per + r < regs; r++)
            for (uint32_t k = 0; k < 4; k++) {
                uint32_t at = UINT32_MAX;
                if (cls == 3) { if (r < cols && k < rows) at = k * cols + r; }   /* MATRIX_COLUMNS: register r is column r */
                else if (cls == 2) { if (r < rows && k < cols) at = r * cols + k; }   /* MATRIX_ROWS */
                else if (r == 0 && k < cols) at = k;                              /* SCALAR, VECTOR */
                buf[4 * (e * regs_per + r) + k] = at != UINT32_MAX && e * per + at < n ? data[e * per + at] : 0.0f;
            }
    uint32_t hr = sh_ct_write(c, t, device, set, reg, buf, regs);
    free(buf);
    return hr;
}
static const float *sh_floats(uint64_t va, uint32_t n) { return (const float *)void_guest64_mapped(va, 4ull * (n ? n : 1)); }
static void ct_set_defaults(CPU *c) {
    sh_ctable *t = (sh_ctable *)dx_state(c);
    const uint8_t *b = t ? sh_ct_bytes(t) : NULL;
    for (uint32_t i = 0; b && i < t->count; i++) {
        const sh_node *x = &t->node[i];
        uint32_t def = x->def, regs = x->regs;
        if (!def || def + 16ull * regs > t->size) continue;
        float *v = (float *)malloc(16ull * regs + 16);
        if (!v) continue;
        memcpy(v, b + def, 16ull * regs);
        uint32_t set = x->set;
        if (set == 1 || set == 0) for (uint32_t k = 0; k < 4 * regs; k++) { int32_t iv; memcpy(&iv, &v[k], 4); v[k] = (float)iv; }
        sh_ct_write(c, t, A1(c), set, x->reg, v, regs);
        free(v);
    }
    c->rax = DX_OK;
}
/* The setters are (this, device, handle, value...). */
#define CT_SETUP sh_ctable *t = (sh_ctable *)dx_state(c); int i = t ? sh_ct_index(t, A2(c)) : -1; \
    if (i < 0) { c->rax = 0x8876086Cu; return; }
static void ct_set_value(CPU *c) { CT_SETUP; uint32_t n = (uint32_t)dx_stack(c, 4) / 4; const float *f = sh_floats(A3(c), n); c->rax = f ? sh_ct_set(c, t, A1(c), i, f, n) : DX_E_INVALIDARG; }
static void ct_set_scalar_int(CPU *c) { CT_SETUP; float f = (float)(int32_t)A3(c); c->rax = sh_ct_set(c, t, A1(c), i, &f, 1); }   /* SetBool, SetInt */
static void ct_set_float(CPU *c) { CT_SETUP; float f = c->xmm[3].f32[0]; c->rax = sh_ct_set(c, t, A1(c), i, &f, 1); }
static void ct_set_int_array(CPU *c) {                                            /* SetBoolArray, SetIntArray */
    CT_SETUP;
    uint32_t n = (uint32_t)dx_stack(c, 4);
    const int32_t *v = (const int32_t *)void_guest64_mapped(A3(c), 4ull * (n ? n : 1));
    float *f = v ? (float *)malloc(4ull * (n ? n : 1)) : NULL;
    if (!f) { c->rax = DX_E_INVALIDARG; return; }
    for (uint32_t k = 0; k < n; k++) f[k] = (float)v[k];
    c->rax = sh_ct_set(c, t, A1(c), i, f, n);
    free(f);
}
static void ct_set_float_array(CPU *c) { CT_SETUP; uint32_t n = (uint32_t)dx_stack(c, 4); const float *f = sh_floats(A3(c), n); c->rax = f ? sh_ct_set(c, t, A1(c), i, f, n) : DX_E_INVALIDARG; }
static void ct_set_vector(CPU *c) { CT_SETUP; const float *f = sh_floats(A3(c), 4); c->rax = f ? sh_ct_set(c, t, A1(c), i, f, 4) : DX_E_INVALIDARG; }
static void ct_set_vector_array(CPU *c) { CT_SETUP; uint32_t n = 4 * (uint32_t)dx_stack(c, 4); const float *f = sh_floats(A3(c), n); c->rax = f ? sh_ct_set(c, t, A1(c), i, f, n) : DX_E_INVALIDARG; }
/* D3DXMATRIX values: each element's rows x columns block is picked out of its 4x4 matrix. mode: 1 transpose, 2 array. */
static void sh_set_matrices(CPU *c, int mode) {
    CT_SETUP;
    const uint8_t *b = sh_ct_bytes(t);
    uint32_t type = t->node[i].type;
    if (!b || !sh_type_ok(t->size, type)) { c->rax = 0x8876086Cu; return; }
    uint32_t rows = sh_u16(b, type + 4), cols = sh_u16(b, type + 6);
    uint32_t count = mode & 2 ? (uint32_t)dx_stack(c, 4) : 1;
    const float *m = sh_floats(A3(c), 16 * count);
    float *block = m ? (float *)calloc(16ull * count + 16, sizeof(float)) : NULL;
    if (!block) { c->rax = DX_E_INVALIDARG; return; }
    for (uint32_t e = 0; e < count; e++)
        for (uint32_t r = 0; r < rows && r < 4; r++) for (uint32_t k = 0; k < cols && k < 4; k++)
            block[e * rows * cols + r * cols + k] = (mode & 1) ? m[e * 16 + k * 4 + r] : m[e * 16 + r * 4 + k];
    c->rax = sh_ct_set(c, t, A1(c), i, block, count * rows * cols);
    free(block);
}
static void ct_set_matrix(CPU *c) { sh_set_matrices(c, 0); }
static void ct_set_matrix_array(CPU *c) { sh_set_matrices(c, 2); }
static void ct_set_matrix_transpose(CPU *c) { sh_set_matrices(c, 1); }
static void ct_set_matrix_transpose_array(CPU *c) { sh_set_matrices(c, 3); }
static void ct_unsupported(CPU *c) { fprintf(stderr, "[d3dx] ID3DXConstantTable pointer-array setters are not supported\n"); c->rax = 0x8876086Cu; }

/* The constant table of the shader bytecode at guest `code`, or 0 when it has no CTAB comment. */
static uint64_t sh_make_ctable(uint64_t code) {
    const uint32_t *w = (const uint32_t *)void_guest64_mapped(code, 8);
    if (!w) return 0;
    uint32_t version = w[0];
    for (uint64_t p = code + 4, guard = 0; guard < 100000; guard++) {
        const uint32_t *tok = (const uint32_t *)void_guest64_mapped(p, 8);
        if (!tok || (tok[0] & 0xFFFFu) != 0xFFFEu) return 0;                      /* comments come first */
        uint32_t len = (tok[0] >> 16) & 0x7FFFu;
        if (len >= 2 && tok[1] == 0x42415443u) {                                  /* 'CTAB' */
            uint32_t size = 4 * (len - 1);
            const uint8_t *src = (const uint8_t *)void_guest64_mapped(p + 8, size);
            if (!src || size < 28) return 0;
            uint32_t count = sh_u32(src, 12), nodes = 0;
            if (count > 4096 || sh_u32(src, 16) + 20ull * count > size) count = 0;
            sh_node *tree = sh_ct_nodes(src, size, count, &nodes);
            uint64_t blob = tree ? void_heap64_alloc(size, 1) : 0;
            uint8_t *dst = blob ? (uint8_t *)void_guest64_mapped(blob, size) : NULL;
            sh_ctable *ct = dst ? (sh_ctable *)calloc(1, sizeof *ct + nodes * sizeof(sh_node)) : NULL;
            if (!ct) { free(tree); return 0; }
            memcpy(dst, src, size);
            memcpy(ct->node, tree, nodes * sizeof(sh_node));
            free(tree);
            ct->blob = blob; ct->size = size; ct->version = version; ct->count = count; ct->nodes = nodes;
            ct->handles = void_heap64_alloc(8ull * (nodes ? nodes : 1), 1);
            for (uint32_t k = 0; k < nodes; k++) {
                uint32_t *h = (uint32_t *)void_guest64_mapped(ct->handles + 8ull * k, 8);
                if (h) { h[0] = SH_CTHD; h[1] = k; }
            }
            static const void_shim64_fn m[] = {
                ct_buf_ptr, ct_buf_size, ct_get_desc, ct_get_constant_desc, ct_get_sampler_index, ct_get_constant,
                ct_get_constant_by_name, ct_get_constant_element, ct_set_defaults, ct_set_value,
                ct_set_scalar_int /*SetBool*/, ct_set_int_array /*SetBoolArray*/, ct_set_scalar_int /*SetInt*/,
                ct_set_int_array /*SetIntArray*/, ct_set_float, ct_set_float_array, ct_set_vector, ct_set_vector_array,
                ct_set_matrix, ct_set_matrix_array, ct_unsupported /*SetMatrixPointerArray*/, ct_set_matrix_transpose,
                ct_set_matrix_transpose_array, ct_unsupported /*SetMatrixTransposePointerArray*/ };
            return dx_object("ID3DXConstantTable", m, (int)(sizeof m / sizeof *m), ct);
        }
        p += 4 + 4ull * len;
    }
    return 0;
}
static void sh_GetShaderConstantTable(CPU *c) {                                   /* (code, ppTable) */
    uint64_t *p = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (!p) { c->rax = DX_E_INVALIDARG; return; }
    *p = sh_make_ctable(A0(c));
    c->rax = *p ? DX_OK : 0x8876086Cu;
}

/* HOST64_DUMP_FX=<folder> also keeps every D3DXCompileShader input and output: NNNN_<profile>_<entry>.hlsl (macros
 * and includes listed at the top, then the source) and the same name with .bin for the bytecode vkd3d made. */
static void sh_dump(const char *text, size_t len, const sh_input *in, const char *entry, const char *profile,
                    const void *code, size_t size, const char *msg) {
    static unsigned n;
    const char *dir = getenv("HOST64_DUMP_FX");
    unsigned k = n++;
    if (k % 100 == 0) fprintf(stderr, "[d3dx] D3DXCompileShader call %u: %s %s\n", k, profile, entry);
    if (!dir || !*dir) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/sh%04u_%s_%.40s.hlsl", dir, k, profile, entry);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < in->n; i++) fprintf(f, "// macro %s=%s\n", in->names[i], in->values[i]);
    for (int i = 0; i < in->ninc; i++) fprintf(f, "// include %s (%zu bytes)\n", in->inc[i].name, in->inc[i].size);
    if (msg) fprintf(f, "// compiler: %s\n", msg);
    fwrite(text, 1, len, f);
    fclose(f);
    if (!code) return;
    snprintf(path, sizeof path, "%s/sh%04u_%s_%.40s.bin", dir, k, profile, entry);
    if ((f = fopen(path, "wb"))) { fwrite(code, 1, size, f); fclose(f); }
}

/* (src, len, defines, include, function, profile, flags, ppShader, ppErrors, ppConstantTable) */
static void sh_CompileShader(CPU *c) {
    sh_input in; const char *text;
    const char *entry = (const char *)void_guest64_mapped(dx_stack(c, 4), 1), *profile = (const char *)void_guest64_mapped(dx_stack(c, 5), 1);
    uint64_t *pshader = (uint64_t *)void_guest64_mapped(dx_stack(c, 7), 8);
    if (!entry || !profile || !pshader || !sh_gather(c, &in, A0(c), (size_t)(uint32_t)A1(c), A2(c), A3(c), &text)) { c->rax = DX_E_INVALIDARG; return; }
    sh_tables tb = sh_tables_of(&in);
    void *code = NULL; size_t size = 0; char *msg = NULL;
    int ok = void_hlsl_compile(text, (size_t)(uint32_t)A1(c), entry, profile, (uint32_t)dx_stack(c, 6),
                               (const char *const *)in.names, (const char *const *)in.values, (unsigned)in.n,
                               tb.names, tb.data, tb.sizes, (unsigned)in.ninc, &code, &size, &msg);
    *pshader = ok ? sh_buffer(code, size) : 0;
    sh_errors(dx_stack(c, 8), ok ? NULL : msg);
    if (!ok) fprintf(stderr, "[d3dx] D3DXCompileShader %s %s failed:\n%s\n", entry, profile, msg ? msg : "(no message)");
    sh_dump(text, (size_t)(uint32_t)A1(c), &in, entry, profile, ok ? code : NULL, size, msg);
    uint64_t *ptable = dx_stack(c, 9) ? (uint64_t *)void_guest64_mapped(dx_stack(c, 9), 8) : NULL;
    if (ptable) {
        const uint64_t *o = *pshader ? (const uint64_t *)void_guest64_mapped(*pshader, 24) : NULL;
        dx_buffer *b = o ? (dx_buffer *)(uintptr_t)o[2] : NULL;
        *ptable = b ? sh_make_ctable(b->data) : 0;
    }
    c->rax = ok && *pshader ? DX_OK : 0x80004005u;
    free(code); free(msg);
    sh_tables_free(&tb);
    sh_input_free(&in);
}

void void_fx64_register(void) {
    void_shim64_register("d3dx9_39.dll", "D3DXCreateEffect", fx_CreateEffect);
    void_shim64_register("d3dx9_39.dll", "D3DXCreateEffectCompiler", fx_CreateEffectCompiler);
    void_shim64_register("d3dx9_39.dll", "D3DXPreprocessShader", sh_PreprocessShader);
    void_shim64_register("d3dx9_39.dll", "D3DXCompileShader", sh_CompileShader);
    void_shim64_register("d3dx9_39.dll", "D3DXGetShaderConstantTable", sh_GetShaderConstantTable);
}
