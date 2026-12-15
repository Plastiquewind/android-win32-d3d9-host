/* CallWindowProcA/W, as Windows answers them (tests/call_window_proc_windows_oracle.py): the procedure gets the
 * window, message, wParam and lParam, and its result comes back; a null procedure returns 0; last-error is left
 * alone either way; the stdcall frame of five arguments is popped. */
#include "../host/user32.c"
#include <assert.h>

static uint32_t seen[4], seen_calls;

WINAPI_EXPORT("test_wndproc.dll", Probe, 4)
{
    seen[0] = ARG(0); seen[1] = ARG(1); seen[2] = ARG(2); seen[3] = ARG(3);
    ++seen_calls;
    return 0x1234u;
}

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
    const void_shim *probe = void_shim_find("test_wndproc.dll", "Probe", 0);
    assert(probe);
    uint32_t proc = void_thunk(probe->fn, "Probe");

    const char *names[2] = { "CallWindowProcW", "CallWindowProcA" };
    for (int i = 0; i < 2; ++i) {
        seen_calls = 0;
        uint32_t args[5] = { proc, 0x00010010u, 0x1C, 1, 7 };
        void_set_last_error(0xBEEF);
        assert(api(names[i], 5, args) == 0x1234u);
        assert(seen_calls == 1);
        assert(seen[0] == 0x00010010u && seen[1] == 0x1C && seen[2] == 1 && seen[3] == 7);
        assert(void_get_last_error() == 0xBEEF);

        uint32_t null_args[5] = { 0, 0x00010010u, 0x1C, 1, 7 };
        assert(api(names[i], 5, null_args) == 0);
        assert(seen_calls == 1);
        assert(void_get_last_error() == 0xBEEF);
    }
    puts("call window proc: ok");
    return 0;
}
