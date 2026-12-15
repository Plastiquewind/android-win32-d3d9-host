"""Windows oracle for CallWindowProcA/W (user32): a window procedure gets the four arguments and its result comes
back; a null procedure. Creates one message-only window and destroys it; nothing outlives the run.

usage: python tests/call_window_proc_windows_oracle.py [out.json]
"""
import ctypes
import json
import sys
from ctypes import wintypes

user32 = ctypes.WinDLL("user32", use_last_error=True)
LRESULT = ctypes.c_ssize_t
WNDPROC = ctypes.WINFUNCTYPE(LRESULT, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
user32.CreateWindowExW.restype = wintypes.HWND
user32.CreateWindowExW.argtypes = [wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD, ctypes.c_int,
                                   ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.HWND, wintypes.HMENU,
                                   wintypes.HINSTANCE, wintypes.LPVOID]
user32.DestroyWindow.argtypes = [wintypes.HWND]
for name in ("CallWindowProcW", "CallWindowProcA"):
    f = getattr(user32, name)
    f.restype = LRESULT
    f.argtypes = [ctypes.c_void_p, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]

seen = []


@WNDPROC
def probe(hwnd, msg, wparam, lparam):
    seen.append([bool(hwnd), msg, wparam, lparam])
    return 0x1234


def main():
    out = {}
    hwnd = user32.CreateWindowExW(0, "STATIC", "oracle", 0, 0, 0, 0, 0, wintypes.HWND(-3), None, None, None)
    if not hwnd:
        raise SystemExit("CreateWindowExW failed")
    try:
        address = ctypes.cast(probe, ctypes.c_void_p).value
        for name in ("CallWindowProcW", "CallWindowProcA"):
            seen.clear()
            ctypes.set_last_error(0xBEEF)
            result = getattr(user32, name)(address, hwnd, 0x1C, 1, 7)
            out[name] = {"result": result, "args_seen": list(seen), "last_error": ctypes.get_last_error()}
            ctypes.set_last_error(0xBEEF)
            result = getattr(user32, name)(None, hwnd, 0x1C, 1, 7)
            out[name + "_null"] = {"result": result, "last_error": ctypes.get_last_error()}
    finally:
        user32.DestroyWindow(hwnd)
    text = json.dumps(out, indent=2)
    if len(sys.argv) > 1:
        open(sys.argv[1], "w", encoding="utf-8").write(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
