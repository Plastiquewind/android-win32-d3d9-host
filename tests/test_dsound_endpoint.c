/* PORT_DSOUND_ENDPOINT=1: DirectSoundEnumerateA/W list the primary entry (NULL GUID) and then one device with a
 * GUID, stopping when the callback returns FALSE; GetDeviceID resolves the default playback and voice playback IDs
 * and the device's own GUID to that GUID, and leaves capture IDs unavailable.
 * Build: android-port-build's tools/build_host_test.py tests/test_dsound_endpoint.c --objects build/<task>/obj
 *   --define PORT_DSOUND_ENDPOINT=1 --define RECOMP_THREADED --define RECOMP_GUEST_STATE_SEPARATE
 *   --define RECOMP_LOCAL_REGS --define RECOMP_PLAIN_STACK
 * then run it on a device with the NDK's libc++_shared.so next to it. Without PORT_DSOUND_ENDPOINT,
 * test_dsound_devices.c covers the default (one entry, no device GUIDs). */
#include "../host/dsound.c"
#include <assert.h>
#include <unistd.h>

#if !PORT_DSOUND_ENDPOINT
#error build with --define PORT_DSOUND_ENDPOINT=1
#endif

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

static int callback_result, callbacks, callback_wide;
static uint8_t seen[2][16];
static int seen_null[2];
static void playback_callback(void)
{
    assert(ARG(3) == 0xF00DCAFE);
    char *description = callback_wide ? void_wstr_utf8(ARG(1)) : void_astr_utf8(ARG(1));
    assert(description && !strcmp(description, "Android DirectSound"));
    free(description);
    if (callbacks < 2) {
        seen_null[callbacks] = ARG(0) == 0;
        if (ARG(0)) memcpy(seen[callbacks], GPTR(ARG(0)), 16);
    }
    ++callbacks;
    g_eax = callback_result; g_esp += 20;
}

static uint32_t api(const char *name, uint32_t ordinal, uint32_t a, uint32_t b)
{
    const void_shim *shim = void_shim_find("dsound.dll", name, ordinal); assert(shim);
    uint32_t args[2] = {a, b}, before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, shim->name), 2, args, 1);
    assert(before == g_esp);
    return result;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t cb = void_thunk(playback_callback, "playback-callback");
    for (callback_wide = 0; callback_wide < 2; ++callback_wide) {
        const char *name = callback_wide ? "DirectSoundEnumerateW" : "DirectSoundEnumerateA";
        callbacks = 0; callback_result = 1;
        assert(api(name, 0, cb, 0xF00DCAFE) == DS_OK && callbacks == 2);
        assert(seen_null[0] && !seen_null[1] && !memcmp(seen[1], ds_endpoint_guid, 16));
        callbacks = 0; callback_result = 0;
        assert(api(name, 0, cb, 0xF00DCAFE) == DS_OK && callbacks == 1);
    }

    uint32_t source = void_galloc(16), destination = void_galloc(16);
    const uint8_t suffix[] = {0x6D, 0x9C, 0xED, 0x47, 0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03};
    memcpy((uint8_t *)GPTR(source) + 4, suffix, 12);
    for (uint32_t id = 0; id < 4; ++id) {
        MEM32(source) = 0xDEF00000u + id;
        memset(GPTR(destination), 0xA5, 16);
        uint32_t hr = api("GetDeviceID", 0, source, destination);
        if (id == 0 || id == 2) assert(hr == DS_OK && !memcmp(GPTR(destination), ds_endpoint_guid, 16));
        else assert(hr == 0x88780078u && MEM8(destination) == 0xA5);   /* capture: DSERR_NODRIVER, untouched */
    }
    memcpy(GPTR(source), ds_endpoint_guid, 16);
    assert(api(NULL, 9, source, destination) == DS_OK && !memcmp(GPTR(destination), ds_endpoint_guid, 16));
    assert(!mixer_running && !buffers);
    puts("PASS DirectSound endpoint: primary NULL entry then one GUID device A/W, FALSE stops; GetDeviceID default "
         "and voice playback and own GUID resolve, capture unavailable");
    return 0;
}
