/* version.dll: no file here carries a version resource, so lookups report that none exists, as Windows does for
 * a file without one: GetFileVersionInfoSize returns 0, writes a handle of 0 and sets ERROR_RESOURCE_DATA_NOT_FOUND
 * (1812). GetFileVersionInfo fails with the same error. VerQueryValue finds nothing and returns FALSE.
 * Oracle: tests/version_info_windows_oracle.py (Windows answers 1812 for the size and handle lookup). */
#include "host.h"

#define ERROR_RESOURCE_DATA_NOT_FOUND_ 1812u

static uint32_t version_size_none(uint32_t handle_out)
{
    if (handle_out && void_vm_writable(handle_out, 4)) MEM32(handle_out) = 0;
    void_set_last_error(ERROR_RESOURCE_DATA_NOT_FOUND_);
    return 0;
}

WINAPI_EXPORT("version.dll", GetFileVersionInfoSizeA, 2) { return version_size_none(ARG(1)); }
WINAPI_EXPORT("version.dll", GetFileVersionInfoSizeW, 2) { return version_size_none(ARG(1)); }

WINAPI_EXPORT("version.dll", GetFileVersionInfoA, 4) { void_set_last_error(ERROR_RESOURCE_DATA_NOT_FOUND_); return 0; }
WINAPI_EXPORT("version.dll", GetFileVersionInfoW, 4) { void_set_last_error(ERROR_RESOURCE_DATA_NOT_FOUND_); return 0; }

WINAPI_EXPORT("version.dll", VerQueryValueA, 4) { return 0; }
WINAPI_EXPORT("version.dll", VerQueryValueW, 4) { return 0; }
