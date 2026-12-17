/* waveOutGetNumDevs and waveInGetNumDevs: no waveform devices, as on a PC without a sound card; stdcall with no
 * arguments, last-error untouched.
 * Build: android-port-build's tools/build_host_test.py tests/test_wave_devices.c --objects build/<task>/obj
 *   --define RECOMP_THREADED --define RECOMP_GUEST_STATE_SEPARATE --define RECOMP_LOCAL_REGS --define RECOMP_PLAIN_STACK
 * (as the production build compiles), then run it on a device with the NDK's libc++_shared.so next to it. */
#include "../host/system.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

static uint32_t api(const char *name)
{
    const void_shim *shim = void_shim_find("winmm.dll", name, 0); assert(shim);
    uint32_t before = g_esp; void_set_last_error(0x1234);
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), 0, NULL, 1);
    assert(before == g_esp && void_get_last_error() == 0x1234); return result;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    assert(api("waveOutGetNumDevs") == 0);
    assert(api("waveInGetNumDevs") == 0);
    puts("test_wave_devices: ok");
    return 0;
}
