/* EnumDisplaySettings: one display mode, the screen size the host reports, 32 bits per pixel at 60 Hz, on the
 * adapter that EnumDisplayDevices names (\\.\DISPLAY1). The current mode (-1), the registry mode (-2) and mode 0
 * succeed and fill the DEVMODE; any other index fails. Neither outcome touches last-error, as Windows does.
 * The caller's dmSize says how many bytes it has; only that many are written. Oracle:
 * tests/display_settings_windows_oracle.py. */
#include "host.h"
#include "input.h"

#define ENUM_CURRENT_SETTINGS_ 0xFFFFFFFFu
#define ENUM_REGISTRY_SETTINGS_ 0xFFFFFFFEu
#define DM_ORIENTATION_ 0x00000080u
#define DM_BITSPERPEL_ 0x00040000u
#define DM_PELSWIDTH_ 0x00080000u
#define DM_PELSHEIGHT_ 0x00100000u
#define DM_DISPLAYFLAGS_ 0x00200000u
#define DM_DISPLAYFREQUENCY_ 0x00400000u

/* Offsets of the fields the shim fills, in DEVMODEW (wide) and DEVMODEA (ANSI). */
struct devmode_layout {
    uint32_t size_off, fields_off, bpp_off, width_off, height_off, flags_off, freq_off;
    uint32_t name_chars;    /* dmDeviceName capacity in characters */
    uint32_t struct_size;   /* dmSize Windows writes for this structure */
};
static const struct devmode_layout devmode_w = { 68, 72, 168, 172, 176, 180, 184, 32, 188 };
static const struct devmode_layout devmode_a = { 36, 40, 104, 108, 112, 116, 120, 32, 156 };

static uint32_t enum_display_settings(uint32_t mode, uint32_t devmode, int wide)
{
    const struct devmode_layout *l = wide ? &devmode_w : &devmode_a;
    if (mode != ENUM_CURRENT_SETTINGS_ && mode != ENUM_REGISTRY_SETTINGS_ && mode != 0) return 0;
    if (!devmode || !void_vm_readable(devmode + l->size_off, 2)) return 0;
    uint8_t *size_bytes = (uint8_t *)GPTR(devmode + l->size_off);
    uint32_t caller_size = (uint32_t)size_bytes[0] | ((uint32_t)size_bytes[1] << 8);
    if (caller_size < l->fields_off + 4) return 0;
    if (!void_vm_writable(devmode, caller_size)) return 0;

    int sw, sh;
    void_input_screen_size(&sw, &sh);

    uint32_t fill = caller_size < l->struct_size ? caller_size : l->struct_size;
    memset(GPTR(devmode), 0, fill);
    if (wide) void_utf8_to_gw("\\\\.\\DISPLAY1", devmode, l->name_chars);
    else void_utf8_to_ga("\\\\.\\DISPLAY1", devmode, l->name_chars);

    /* dmSpecVersion and dmDriverVersion stay zero; the shim writes the size the structure has. */
    size_bytes[0] = (uint8_t)(l->struct_size & 0xFF);
    size_bytes[1] = (uint8_t)(l->struct_size >> 8);
    MEM32(devmode + l->fields_off) = DM_ORIENTATION_ | DM_BITSPERPEL_ | DM_PELSWIDTH_ | DM_PELSHEIGHT_
                                   | DM_DISPLAYFLAGS_ | DM_DISPLAYFREQUENCY_;
    MEM32(devmode + l->bpp_off) = 32;
    MEM32(devmode + l->width_off) = (uint32_t)sw;
    MEM32(devmode + l->height_off) = (uint32_t)sh;
    MEM32(devmode + l->flags_off) = 0;
    MEM32(devmode + l->freq_off) = 60;
    return 1;
}

WINAPI_EXPORT("user32.dll", EnumDisplaySettingsA, 3) { return enum_display_settings(ARG(1), ARG(2), 0); }
WINAPI_EXPORT("user32.dll", EnumDisplaySettingsW, 3) { return enum_display_settings(ARG(1), ARG(2), 1); }
