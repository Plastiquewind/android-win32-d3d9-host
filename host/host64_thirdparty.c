/* Answers for third-party DLLs the host stands in for rather than runs. Crash reporting (sentry) is switched off:
 * options can be created and set, initialisation reports success-by-failure (no reporter running), nothing is sent.
 * Steam is stood in for: Init succeeds, no restart is needed, callbacks are accepted and never fire. */
#include "host64.h"
#include <stdio.h>
#include <string.h>

static void s_options_new(CPU *c) { c->rax = void_heap64_alloc(64, 1); }     /* an opaque options object */
static void s_noop(CPU *c) { c->rax = 0; }
static void s_init_failed(CPU *c) { c->rax = 1; }                           /* sentry_init: non-zero means it did not start */

/* The game insists on a running client, so Init succeeds and every interface is an object whose methods all return 0
 * (false, no id, empty): the vtable is 256 slots, each the address of one "return 0" import. Saves through Remote
 * Storage then report "no file" until a real implementation arrives. */
#define ST_SLOTS 256
#define ST_MAX_IFACES 16
static struct { char version[48]; uint64_t obj; } g_st_iface[ST_MAX_IFACES];
static uint64_t g_st_persona, g_st_language;
static void st_zero(CPU *c) { c->rax = 0; }
static void st_init(CPU *c) { c->rax = 1; }
/* ISteamFriends::GetPersonaName is slot 0 and returns a string the game copies at once: a NULL would crash it. */
static void st_persona_name(CPU *c) {
    if (!g_st_persona) {
        g_st_persona = void_heap64_alloc(8, 1);
        char *p = g_st_persona ? (char *)void_guest64_ptr(g_st_persona, 8) : NULL;
        if (p) memcpy(p, "Player", 7);
    }
    c->rax = g_st_persona;
}
/* ISteamApps::GetCurrentGameLanguage (slot 4) is copied by the game too. */
static void st_language(CPU *c) {
    if (!g_st_language) {
        g_st_language = void_heap64_alloc(16, 1);
        char *p = g_st_language ? (char *)void_guest64_ptr(g_st_language, 16) : NULL;
        if (p) memcpy(p, "english", 8);
    }
    c->rax = g_st_language;
}
static uint64_t st_interface(const char *version) {
    for (int i = 0; i < ST_MAX_IFACES; i++)
        if (g_st_iface[i].obj && !strcmp(g_st_iface[i].version, version)) return g_st_iface[i].obj;
    int slot = -1;
    for (int i = 0; i < ST_MAX_IFACES && slot < 0; i++) if (!g_st_iface[i].obj) slot = i;
    uint64_t stub = void_hle64_dynamic("steam_api64.dll", "__stub_zero");
    uint64_t name = void_hle64_dynamic("steam_api64.dll", "__stub_persona_name");
    uint64_t obj = slot < 0 ? 0 : void_heap64_alloc(8 + 8 * ST_SLOTS, 1);
    if (!stub || !name || !obj) return 0;
    uint64_t *o = (uint64_t *)void_guest64_ptr(obj, 8 + 8 * ST_SLOTS);
    o[0] = obj + 8;
    for (int i = 0; i < ST_SLOTS; i++) o[1 + i] = stub;
    if (!strncmp(version, "SteamFriends", 12)) o[1] = name;
    if (!strncmp(version, "STEAMAPPS_INTERFACE_VERSION", 27)) o[1 + 4] = void_hle64_dynamic("steam_api64.dll", "__stub_language");
    snprintf(g_st_iface[slot].version, sizeof g_st_iface[slot].version, "%s", version);
    g_st_iface[slot].obj = obj;
    return obj;
}
static void st_find_interface(CPU *c) {                                    /* (hSteamUser, version string) */
    char v[48] = "";
    for (size_t i = 0; i + 1 < sizeof v; i++) {
        const char *p = (const char *)void_guest64_mapped(c->rdx + i, 1);
        if (!p) break;
        v[i] = *p;
        if (!*p) break;
    }
    c->rax = st_interface(v);
}
/* SteamInternal_ContextInit(data): data = { void (*init)(void *ctx); size_t counter; ctx... }; the first call runs
 * init on the context so it fills its interface pointers, and the context is returned. */
static void st_context_init(CPU *c) {
    uint64_t d = c->rcx;
    uint64_t *p = (uint64_t *)void_guest64_mapped(d, 16);
    if (!p) { c->rax = 0; return; }
    if (!p[1] && p[0]) { p[1] = 1; uint64_t a = d + 16; void_call_guest64(c, p[0], &a, 1, 0); }
    c->rax = d + 16;
}

/* DiscordCreate(version, params, &core): the client is not running, which a game treats as "no Discord". */
static void dc_create(CPU *c) {
    uint64_t *pv = (uint64_t *)void_guest64_mapped(c->r8, 8);
    if (pv) *pv = 0;
    c->rax = 1;                                                /* DiscordResult_ServiceUnavailable */
}

/* Bink video is not shimmed: a game's binkw64.dll is lifted like its other modules and decodes for real. */
void void_thirdparty64_register(void) {
    void_shim64_register("discord_game_sdk.dll", "DiscordCreate", dc_create);
    static const char *steam_noop[] = { "SteamAPI_RestartAppIfNecessary", "SteamAPI_RegisterCallback",
        "SteamAPI_UnregisterCallback", "SteamAPI_RunCallbacks", "SteamAPI_Shutdown", "SteamAPI_GetHSteamUser" };
    for (unsigned i = 0; i < sizeof steam_noop / sizeof *steam_noop; i++) void_shim64_register("steam_api64.dll", steam_noop[i], s_noop);
    void_shim64_register("steam_api64.dll", "SteamAPI_Init", st_init);
    void_shim64_register("steam_api64.dll", "SteamInternal_FindOrCreateUserInterface", st_find_interface);
    void_shim64_register("steam_api64.dll", "__stub_zero", st_zero);
    void_shim64_register("steam_api64.dll", "__stub_persona_name", st_persona_name);
    void_shim64_register("steam_api64.dll", "__stub_language", st_language);
    void_shim64_register("steam_api64.dll", "SteamInternal_ContextInit", st_context_init);
    void_shim64_register("sentry.dll", "sentry_options_new", s_options_new);
    static const char *noop[] = {
        "sentry_options_set_dsn", "sentry_options_set_release", "sentry_options_set_environment",
        "sentry_options_set_debug", "sentry_options_set_database_path", "sentry_options_set_handler_path",
        "sentry_options_set_auto_session_tracking", "sentry_options_set_require_user_consent",
        "sentry_options_set_before_send", "sentry_options_set_logger", "sentry_options_set_sample_rate",
        "sentry_options_add_attachment", "sentry_options_add_attachmentw", "sentry_options_free",
        "sentry_set_tag", "sentry_set_extra", "sentry_set_user", "sentry_add_breadcrumb", "sentry_close",
        "sentry_shutdown", "sentry_options_set_symbolize_stacktraces",
    };
    for (unsigned i = 0; i < sizeof noop / sizeof *noop; i++) void_shim64_register("sentry.dll", noop[i], s_noop);
    void_shim64_register("sentry.dll", "sentry_init", s_init_failed);
}
