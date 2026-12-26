/* Get/SetPriorityClass against the answers recorded by priority_class_windows_oracle.py. */
#include "../host/threads.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

static uint32_t api(const char *name, unsigned count, uint32_t a, uint32_t b)
{
    const void_shim *s = void_shim_find("kernel32.dll", name, 0); assert(s);
    uint32_t args[2] = { a, b }, before = g_esp;
    void_set_last_error(0);
    uint32_t result = void_call_guest(void_thunk(s->fn, name), count, args, 1);
    assert(before == g_esp); return result;
}

int main(void)
{
    static const struct { uint32_t set, then; } cases[] = {
        {0x20, 0x20}, {0x40, 0x40}, {0x80, 0x80}, {0x4000, 0x4000}, {0x8000, 0x8000}, {0x100, 0x80},
        {0, 0}, {1, 0}, {0x200, 0}, {0x60, 0x40}, {0x4020, 0x4000}, {0x8020, 0x20}, {0xA0, 0x20},
        {0x8080, 0x8000}, {0x180, 0x80},
    };
    const uint32_t self = 0xFFFFFFFFu;
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    assert(api("GetPriorityClass", 1, self, 0) == 0x20);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        assert(api("SetPriorityClass", 2, self, 0x20) == 1);
        uint32_t ok = api("SetPriorityClass", 2, self, cases[i].set);
        assert(ok == (cases[i].then != 0) && (ok || void_get_last_error() == 87));
        assert(api("GetPriorityClass", 1, self, 0) == (cases[i].then ? cases[i].then : 0x20));
    }
    static const uint32_t bad[] = { 0, 0x1234 };
    for (unsigned i = 0; i < 2; ++i) {
        assert(!api("GetPriorityClass", 1, bad[i], 0) && void_get_last_error() == 6);
        assert(!api("SetPriorityClass", 2, bad[i], 0x20) && void_get_last_error() == 6);
        assert(!api("SetPriorityClass", 2, bad[i], 0) && void_get_last_error() == 87);
    }
    puts("PASS Get/SetPriorityClass answer as the Windows oracle recorded");
    return 0;
}
