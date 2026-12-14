/* EnumDisplaySettings: the current, registry and first mode succeed and fill the DEVMODE (wide and ANSI); other
 * indices fail; last-error is left unchanged either way; only the size the caller gives is written.
 * Oracle: tests/display_settings_windows_oracle.py (index 0: fields 0x7C0080, 32 bpp, 60 Hz; past the end: fails). */
#include "../host/display.c"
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

static void put16(uint32_t va, uint32_t value)
{
    ((uint8_t *)GPTR(va))[0] = (uint8_t)value;
    ((uint8_t *)GPTR(va))[1] = (uint8_t)(value >> 8);
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    int sw, sh;
    void_input_screen_size(&sw, &sh);

    /* Wide: DEVMODEW, dmSize at 68, fields 72, bpp 168, width 172, height 176, flags 180, frequency 184. */
    uint32_t dm = void_galloc(256);
    memset(GPTR(dm), 0xAB, 256);
    put16(dm + 68, 188);
    void_set_last_error(0x1234);
    uint32_t args[3] = { 0, 0, dm };
    assert(api("EnumDisplaySettingsW", 3, args) == 1);
    assert(void_get_last_error() == 0x1234);
    assert(MEM32(dm + 72) == 0x007C0080u);
    assert(MEM32(dm + 168) == 32 && MEM32(dm + 172) == (uint32_t)sw && MEM32(dm + 176) == (uint32_t)sh);
    assert(MEM32(dm + 180) == 0 && MEM32(dm + 184) == 60);
    assert(((uint8_t *)GPTR(dm))[0] == '\\' && ((uint8_t *)GPTR(dm))[2] == '\\' && ((uint8_t *)GPTR(dm))[4] == '.');
    assert(((uint8_t *)GPTR(dm + 188))[0] == 0xAB);   /* nothing past dmSize is written */

    /* Current and registry modes succeed; a mode index past the first fails and leaves the DEVMODE alone. */
    uint32_t cur[3] = { 0, 0xFFFFFFFFu, dm };
    assert(api("EnumDisplaySettingsW", 3, cur) == 1);
    uint32_t reg[3] = { 0, 0xFFFFFFFEu, dm };
    assert(api("EnumDisplaySettingsW", 3, reg) == 1);
    memset(GPTR(dm), 0xCD, 256);
    put16(dm + 68, 188);
    uint32_t past[3] = { 0, 0x7FFFFFF0u, dm };
    assert(api("EnumDisplaySettingsW", 3, past) == 0);
    assert(void_get_last_error() == 0x1234);
    assert(MEM32(dm + 172) == 0xCDCDCDCDu);

    /* A null DEVMODE fails. A caller that gives a size too small for the fields fails without writing. */
    uint32_t nullp[3] = { 0, 0, 0 };
    assert(api("EnumDisplaySettingsW", 3, nullp) == 0);
    put16(dm + 68, 40);
    uint32_t small[3] = { 0, 0, dm };
    assert(api("EnumDisplaySettingsW", 3, small) == 0);
    assert(MEM32(dm + 72) == 0xCDCDCDCDu);

    /* ANSI: DEVMODEA, dmSize at 36, fields 40, bpp 104, width 108, height 112, flags 116, frequency 120. */
    uint32_t da = void_galloc(256);
    memset(GPTR(da), 0xEF, 256);
    put16(da + 36, 156);
    uint32_t aargs[3] = { 0, 0, da };
    assert(api("EnumDisplaySettingsA", 3, aargs) == 1);
    assert(MEM32(da + 40) == 0x007C0080u);
    assert(MEM32(da + 104) == 32 && MEM32(da + 108) == (uint32_t)sw && MEM32(da + 112) == (uint32_t)sh);
    assert(MEM32(da + 120) == 60);
    assert(((uint8_t *)GPTR(da))[0] == '\\' && ((uint8_t *)GPTR(da))[1] == '\\');
    assert(((uint8_t *)GPTR(da + 156))[0] == 0xEF);

    puts("test_display_settings: ok");
    return 0;
}
