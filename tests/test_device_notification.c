/* RegisterDeviceNotificationA/W and UnregisterDeviceNotification, as Windows answers them
 * (tests/device_notification_windows_oracle.py): registration gives a distinct non-null handle and last-error 0,
 * also for an undersized filter; a null filter fails with ERROR_INVALID_PARAMETER; each handle unregisters once
 * (last-error 0); null and unknown handles fail with ERROR_INVALID_HANDLE. */
#include "../host/user32.c"
#include <assert.h>

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("user32.dll", name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    /* DEV_BROADCAST_DEVICEINTERFACE: size 0x20, type 5 (device interface). */
    uint32_t filter = void_galloc(32);
    memset(GPTR(filter), 0, 32);
    MEM32(filter) = 0x20; MEM32(filter + 4) = 5;
    uint32_t window = 0x00010010u;

    uint32_t reg[3] = { window, filter, 4 };
    void_set_last_error(0xBEEF);
    uint32_t a = api("RegisterDeviceNotificationW", 3, reg);
    assert(a && void_get_last_error() == 0);
    void_set_last_error(0xBEEF);
    uint32_t b = api("RegisterDeviceNotificationW", 3, reg);
    assert(b && b != a && void_get_last_error() == 0);
    uint32_t c = api("RegisterDeviceNotificationA", 3, reg);
    assert(c && c != a && c != b);

    MEM32(filter) = 4;
    uint32_t d = api("RegisterDeviceNotificationW", 3, reg);
    assert(d);

    uint32_t null_filter[3] = { window, 0, 0 };
    void_set_last_error(0xBEEF);
    assert(api("RegisterDeviceNotificationW", 3, null_filter) == 0);
    assert(void_get_last_error() == ERROR_INVALID_PARAMETER_);

    uint32_t handles[4] = { a, b, c, d };
    for (int i = 0; i < 4; ++i) {
        void_set_last_error(0xBEEF);
        assert(api("UnregisterDeviceNotification", 1, &handles[i]) == 1);
        assert(void_get_last_error() == 0);
    }
    void_set_last_error(0xBEEF);
    assert(api("UnregisterDeviceNotification", 1, &a) == 0);
    assert(void_get_last_error() == ERROR_INVALID_HANDLE_);
    uint32_t zero = 0;
    void_set_last_error(0xBEEF);
    assert(api("UnregisterDeviceNotification", 1, &zero) == 0);
    assert(void_get_last_error() == ERROR_INVALID_HANDLE_);
    puts("device notification: ok");
    return 0;
}
