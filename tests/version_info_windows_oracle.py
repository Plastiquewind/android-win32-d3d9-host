"""Records what Windows answers for the version.dll lookups on a file that has no version resource.
Read-only: it queries one system text file and writes JSON.

usage (on Windows): python tests/version_info_windows_oracle.py [out.json]
"""
import ctypes
import ctypes.wintypes as wt
import json
import sys

version = ctypes.WinDLL("version", use_last_error=True)
GetFileVersionInfoSizeW = version.GetFileVersionInfoSizeW
GetFileVersionInfoSizeW.argtypes = [wt.LPCWSTR, ctypes.POINTER(wt.DWORD)]
GetFileVersionInfoSizeW.restype = wt.DWORD
GetFileVersionInfoW = version.GetFileVersionInfoW
GetFileVersionInfoW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.c_void_p]
GetFileVersionInfoW.restype = wt.BOOL

PATH = r"C:\Windows\System32\drivers\etc\hosts"


def main():
    result = {}
    handle = wt.DWORD(0xDEADBEEF)
    ctypes.set_last_error(0x1234)
    size = GetFileVersionInfoSizeW(PATH, ctypes.byref(handle))
    result["size_w"] = {"return": int(size), "last_error": ctypes.get_last_error(), "handle": int(handle.value)}
    buf = ctypes.create_string_buffer(16)
    ctypes.set_last_error(0x1234)
    ok = GetFileVersionInfoW(PATH, 0, 16, buf)
    result["info_w"] = {"return": int(bool(ok)), "last_error": ctypes.get_last_error()}
    out = sys.argv[1] if len(sys.argv) > 1 else "version_info_windows.json"
    with open(out, "w", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
