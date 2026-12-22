/* GetUserGeoID and GetGeoInfoA/W: the answers tests/geo_info_windows_oracle.py recorded on Windows 11, with the
 * user's location following the host's user locale.
 * Build: android-port-build's tools/build_host_test.py tests/test_geo_info.c --objects build/<task>/obj
 *   --define RECOMP_THREADED --define RECOMP_GUEST_STATE_SEPARATE --define RECOMP_LOCAL_REGS --define RECOMP_PLAIN_STACK
 * (as the production build compiles), then run it on a device with the NDK's libc++_shared.so next to it. */
#include "../host/kernel32.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

static uint32_t api(const char *name, unsigned count, const uint32_t *args, uint32_t error)
{
    const void_shim *shim = void_shim_find("kernel32.dll", name, 0); assert(shim);
    uint32_t before = g_esp; void_set_last_error(0x1234);
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(before == g_esp && void_get_last_error() == error); return result;
}

static void wide(uint32_t nation, uint32_t type, const char *expect)
{
    uint32_t out = void_galloc(400);
    uint32_t args[5] = {nation, type, out, 200, 0};
    uint32_t n = api("GetGeoInfoW", 5, args, 0x1234);
    char *text = void_wstr_utf8(out);
    assert(n == void_utf8_to_gw(expect, 0, 0));
    assert(!strcmp(text, expect));
    free(text);
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t nation_class = 16, other_class = 3;
    uint32_t user = api("GetUserGeoID", 1, &nation_class, 0x1234);
    assert(user == 203 || user == 244);
    assert(api("GetUserGeoID", 1, &other_class, 0x1234) == 0xFFFFFFFFu);

    static const char *us[] = {"244", "39.450", "-98.908", "US", "USA", NULL, NULL, "United States",
                               "United States of America", "", "", "840", "23581", "1", "USD", "$"};
    static const char *ru[] = {"203", "63.140", "103.890", "RU", "RUS", NULL, NULL, "Russia",
                               "Russian Federation", "", "", "643", "47609", "7", "RUB", "\xE2\x82\xBD"};
    for (uint32_t type = 1; type <= 16; ++type) {
        if (type == 6 || type == 7 || type == 10 || type == 11) continue;
        wide(244, type, us[type - 1]);
        wide(203, type, ru[type - 1]);
    }
    uint32_t out = void_galloc(400);
    /* GEO_TIMEZONES and GEO_OFFICIALLANGUAGES: 0 with no error. */
    uint32_t empty[5] = {244, 10, out, 200, 0};
    assert(api("GetGeoInfoW", 5, empty, 0x1234) == 0);
    /* The language part follows the given language. */
    uint32_t rfc[5] = {203, 6, out, 200, 0x419};
    assert(api("GetGeoInfoW", 5, rfc, 0x1234) == 6);
    char *text = void_wstr_utf8(out); assert(!strcmp(text, "ru-ru")); free(text);
    uint32_t lcid[5] = {244, 7, out, 200, 0x409};
    assert(api("GetGeoInfoW", 5, lcid, 0x1234) == 9);
    text = void_wstr_utf8(out); assert(!strcmp(text, "00000409")); free(text);
    /* Errors: unknown nation 87, unknown type 1004, short buffer 122; size query 14. */
    uint32_t unknown[5] = {999999, 8, out, 200, 0};
    assert(api("GetGeoInfoW", 5, unknown, ERROR_INVALID_PARAMETER_) == 0);
    uint32_t bad_type[5] = {244, 99, out, 200, 0};
    assert(api("GetGeoInfoW", 5, bad_type, ERROR_INVALID_FLAGS_) == 0);
    uint32_t size[5] = {244, 8, 0, 0, 0};
    assert(api("GetGeoInfoW", 5, size, 0x1234) == 14);
    uint32_t shorter[5] = {244, 8, out, 4, 0};
    assert(api("GetGeoInfoW", 5, shorter, ERROR_INSUFFICIENT_BUFFER_) == 0);
    uint32_t ansi[5] = {244, 8, out, 200, 0};
    assert(api("GetGeoInfoA", 5, ansi, 0x1234) == 14);
    text = void_astr_utf8(out); assert(!strcmp(text, "United States")); free(text);
    puts("test_geo_info: ok");
    return 0;
}
