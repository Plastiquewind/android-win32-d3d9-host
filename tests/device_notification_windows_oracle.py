"""Windows oracle for RegisterDeviceNotificationW/A and UnregisterDeviceNotification (user32).

Creates one message-only window, registers for device interface notifications on it, unregisters, and destroys the
window: nothing outlives the run. Writes what Windows answered to the JSON file given (default: stdout).

usage: python tests/device_notification_windows_oracle.py [out.json]
"""
import ctypes
import json
import sys
from ctypes import wintypes

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

user32.CreateWindowExW.restype = wintypes.HWND
user32.CreateWindowExW.argtypes = [wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD, ctypes.c_int,
                                   ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.HWND, wintypes.HMENU,
                                   wintypes.HINSTANCE, wintypes.LPVOID]
user32.DestroyWindow.argtypes = [wintypes.HWND]
for name in ("RegisterDeviceNotificationW", "RegisterDeviceNotificationA"):
    f = getattr(user32, name)
    f.restype = wintypes.HANDLE
    f.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD]
user32.UnregisterDeviceNotification.restype = wintypes.BOOL
user32.UnregisterDeviceNotification.argtypes = [wintypes.HANDLE]

HWND_MESSAGE = wintypes.HWND(-3)
DBT_DEVTYP_DEVICEINTERFACE = 5
DEVICE_NOTIFY_WINDOW_HANDLE = 0
DEVICE_NOTIFY_ALL_INTERFACE_CLASSES = 4


def filter_buffer(size, devtype):
    """DEV_BROADCAST_DEVICEINTERFACE_W: size, devicetype, reserved, class GUID (16), name (one WCHAR)."""
    buf = (ctypes.c_uint32 * 8)()
    buf[0], buf[1] = size, devtype
    return buf


def call(name, *args):
    ctypes.set_last_error(0xBEEF)
    result = getattr(user32, name)(*args)
    return result, ctypes.get_last_error()


def main():
    out = {}
    hwnd = user32.CreateWindowExW(0, "STATIC", "oracle", 0, 0, 0, 0, 0, HWND_MESSAGE, None, None, None)
    if not hwnd:
        raise SystemExit("CreateWindowExW failed")
    try:
        flt = filter_buffer(0x20, DBT_DEVTYP_DEVICEINTERFACE)
        handle, error = call("RegisterDeviceNotificationW", hwnd, ctypes.byref(flt),
                             DEVICE_NOTIFY_WINDOW_HANDLE | DEVICE_NOTIFY_ALL_INTERFACE_CLASSES)
        out["register_w_all_classes"] = {"nonnull": bool(handle), "last_error": error}
        second, error2 = call("RegisterDeviceNotificationW", hwnd, ctypes.byref(flt),
                              DEVICE_NOTIFY_WINDOW_HANDLE | DEVICE_NOTIFY_ALL_INTERFACE_CLASSES)
        out["register_w_twice_distinct"] = {"nonnull": bool(second), "distinct": bool(second) and second != handle,
                                            "last_error": error2}
        handle_a, error_a = call("RegisterDeviceNotificationA", hwnd, ctypes.byref(flt),
                                 DEVICE_NOTIFY_WINDOW_HANDLE | DEVICE_NOTIFY_ALL_INTERFACE_CLASSES)
        out["register_a_all_classes"] = {"nonnull": bool(handle_a), "last_error": error_a}
        nf, nf_error = call("RegisterDeviceNotificationW", hwnd, None, DEVICE_NOTIFY_WINDOW_HANDLE)
        out["register_null_filter"] = {"nonnull": bool(nf), "last_error": nf_error}
        small = filter_buffer(4, DBT_DEVTYP_DEVICEINTERFACE)
        sm, sm_error = call("RegisterDeviceNotificationW", hwnd, ctypes.byref(small), DEVICE_NOTIFY_WINDOW_HANDLE)
        out["register_small_filter"] = {"nonnull": bool(sm), "last_error": sm_error}
        for h in (handle, second, handle_a, nf, sm):
            if h:
                ok, err = call("UnregisterDeviceNotification", h)
                out.setdefault("unregister_registered", []).append({"result": bool(ok), "last_error": err})
        ok, err = call("UnregisterDeviceNotification", handle)
        out["unregister_again"] = {"result": bool(ok), "last_error": err}
        ok, err = call("UnregisterDeviceNotification", None)
        out["unregister_null"] = {"result": bool(ok), "last_error": err}
    finally:
        user32.DestroyWindow(hwnd)
    text = json.dumps(out, indent=2)
    if len(sys.argv) > 1:
        open(sys.argv[1], "w", encoding="utf-8").write(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
