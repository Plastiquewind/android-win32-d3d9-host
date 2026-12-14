"""Records what Windows answers for EnumDisplaySettings: the current mode, the registry mode, and a mode index
past the last one. Read-only: nothing is changed. Writes JSON.

usage (on Windows): python tests/display_settings_windows_oracle.py [out.json]
"""
import ctypes
import ctypes.wintypes as wt
import json
import sys

user32 = ctypes.WinDLL("user32", use_last_error=True)


class DEVMODEW(ctypes.Structure):
    _fields_ = [("dmDeviceName", wt.WCHAR * 32), ("dmSpecVersion", wt.WORD), ("dmDriverVersion", wt.WORD),
                ("dmSize", wt.WORD), ("dmDriverExtra", wt.WORD), ("dmFields", wt.DWORD),
                ("dmPosition", wt.LONG * 2), ("dmDisplayOrientation", wt.DWORD), ("dmDisplayFixedOutput", wt.DWORD),
                ("dmColor", ctypes.c_short), ("dmDuplex", ctypes.c_short), ("dmYResolution", ctypes.c_short),
                ("dmTTOption", ctypes.c_short), ("dmCollate", ctypes.c_short), ("dmFormName", wt.WCHAR * 32),
                ("dmLogPixels", wt.WORD), ("dmBitsPerPel", wt.DWORD), ("dmPelsWidth", wt.DWORD),
                ("dmPelsHeight", wt.DWORD), ("dmDisplayFlags", wt.DWORD), ("dmDisplayFrequency", wt.DWORD),
                ("dmICMMethod", wt.DWORD), ("dmICMIntent", wt.DWORD), ("dmMediaType", wt.DWORD),
                ("dmDitherType", wt.DWORD), ("dmReserved1", wt.DWORD), ("dmReserved2", wt.DWORD),
                ("dmPanningWidth", wt.DWORD), ("dmPanningHeight", wt.DWORD)]


ENUM_CURRENT_SETTINGS = 0xFFFFFFFF
ENUM_REGISTRY_SETTINGS = 0xFFFFFFFE


def query(mode):
    dm = DEVMODEW()
    dm.dmSize = ctypes.sizeof(DEVMODEW)
    ctypes.set_last_error(0x1234)
    ok = user32.EnumDisplaySettingsW(None, mode, ctypes.byref(dm))
    error = ctypes.get_last_error()
    if not ok:
        return {"return": 0, "last_error": error}
    return {"return": 1, "last_error": error, "dmSize": dm.dmSize, "dmDriverExtra": dm.dmDriverExtra,
            "dmFields": dm.dmFields, "dmBitsPerPel": dm.dmBitsPerPel, "dmPelsWidth": dm.dmPelsWidth,
            "dmPelsHeight": dm.dmPelsHeight, "dmDisplayFlags": dm.dmDisplayFlags,
            "dmDisplayFrequency": dm.dmDisplayFrequency, "dmDeviceName": dm.dmDeviceName}


def main():
    result = {"sizeof_devmodew": ctypes.sizeof(DEVMODEW),
              "current": query(ENUM_CURRENT_SETTINGS),
              "registry": query(ENUM_REGISTRY_SETTINGS),
              "index_0": query(0),
              "index_past_end": query(0x7FFFFFF0)}
    out = sys.argv[1] if len(sys.argv) > 1 else "display_settings_windows.json"
    with open(out, "w", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
