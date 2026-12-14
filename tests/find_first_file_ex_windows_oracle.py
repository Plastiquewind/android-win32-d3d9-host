"""Records the answers of FindFirstFileExA/W for info levels, search operations, filters and flags.

The oracle creates one uniquely named directory with one file and one subdirectory in the system temp
folder, and removes exactly those when it finishes. Writes JSON.

usage (on Windows): python tests/find_first_file_ex_windows_oracle.py [out.json]
"""
import ctypes
import ctypes.wintypes as wt
import json
import os
import shutil
import sys
import tempfile

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)


class FILETIME(ctypes.Structure):
    _fields_ = [("dwLowDateTime", wt.DWORD), ("dwHighDateTime", wt.DWORD)]


class WIN32_FIND_DATAA(ctypes.Structure):
    _fields_ = [("dwFileAttributes", wt.DWORD), ("ftCreationTime", FILETIME),
                ("ftLastAccessTime", FILETIME), ("ftLastWriteTime", FILETIME),
                ("nFileSizeHigh", wt.DWORD), ("nFileSizeLow", wt.DWORD),
                ("dwReserved0", wt.DWORD), ("dwReserved1", wt.DWORD),
                ("cFileName", ctypes.c_char * 260), ("cAlternateFileName", ctypes.c_char * 14)]


class WIN32_FIND_DATAW(ctypes.Structure):
    _fields_ = [("dwFileAttributes", wt.DWORD), ("ftCreationTime", FILETIME),
                ("ftLastAccessTime", FILETIME), ("ftLastWriteTime", FILETIME),
                ("nFileSizeHigh", wt.DWORD), ("nFileSizeLow", wt.DWORD),
                ("dwReserved0", wt.DWORD), ("dwReserved1", wt.DWORD),
                ("cFileName", wt.WCHAR * 260), ("cAlternateFileName", wt.WCHAR * 14)]


INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
SENTINEL = 0x1234


def call(label, wide, pattern, info, search, filter_arg, flags, directory=None):
    data_type = WIN32_FIND_DATAW if wide else WIN32_FIND_DATAA
    data = data_type()
    ctypes.set_last_error(SENTINEL)
    api = kernel32.FindFirstFileExW if wide else kernel32.FindFirstFileExA
    if not wide and isinstance(pattern, str):
        pattern = pattern.encode("utf-8")
    api.argtypes = [wt.LPCWSTR if wide else wt.LPCSTR, wt.DWORD, ctypes.c_void_p,
                    wt.DWORD, ctypes.c_void_p, wt.DWORD]
    api.restype = wt.HANDLE
    next_api = kernel32.FindNextFileW if wide else kernel32.FindNextFileA
    next_api.argtypes = [wt.HANDLE, ctypes.c_void_p]
    next_api.restype = wt.BOOL
    kernel32.FindClose.argtypes = [wt.HANDLE]
    kernel32.FindClose.restype = wt.BOOL
    handle = api(pattern, info, ctypes.byref(data), search, filter_arg, flags)
    error = ctypes.get_last_error()
    row = {"label": label, "wide": wide, "info": info, "search": search,
           "filter": filter_arg is not None, "flags": flags,
           "invalid": handle == INVALID_HANDLE_VALUE, "last_error": error}
    if handle != INVALID_HANDLE_VALUE and handle:
        row["attributes"] = data.dwFileAttributes
        row["name"] = data.cFileName
        row["alternate"] = data.cAlternateFileName
        if directory is not None:
            more = data_type()
            row["next"] = bool(kernel32.FindNextFileW(handle, ctypes.byref(more)) if wide
                               else kernel32.FindNextFileA(handle, ctypes.byref(more)))
            row["next_name"] = more.cFileName
    for key in ("name", "alternate", "next_name"):
        if key in row:
            value = row[key]
            row[key] = value.decode("utf-8", "replace") if isinstance(value, bytes) else str(value)
    if handle != INVALID_HANDLE_VALUE and handle:
        closed = kernel32.FindClose(handle)
        if not closed:
            raise AssertionError((label, handle, ctypes.get_last_error()))
    result[label] = row
    return row


result = {}
root = tempfile.mkdtemp(prefix="host-findex-")
try:
    with open(os.path.join(root, "first.txt"), "wb") as f:
        f.write(b"fixture")
    os.mkdir(os.path.join(root, "subdir"))
    result["sizeof_w"] = ctypes.sizeof(WIN32_FIND_DATAW)
    result["sizeof_a"] = ctypes.sizeof(WIN32_FIND_DATAA)
    for wide in (True, False):
        suffix = "w" if wide else "a"
        star = os.path.join(root, "*")
        call("standard_" + suffix, wide, star, 0, 0, None, 0, directory=root)
        call("basic_" + suffix, wide, star, 1, 0, None, 0, directory=root)
        for info in (2, 3, 4, 100, 0x7FFFFFFF, 0xFFFFFFFE, 0xFFFFFFFF):
            call("info_%d_%s" % (info, suffix), wide, star, info, 0, None, 0)
        for search in (1, 2, 3, 4, 0x7FFFFFFF, 0xFFFFFFFE, 0xFFFFFFFF):
            call("search_%d_%s" % (search, suffix), wide, star, 0, search, None, 0)
        call("filter_" + suffix, wide, star, 0, 0, ctypes.byref(ctypes.c_uint32(0)), 0)
        call("filter_search1_" + suffix, wide, star, 0, 1, ctypes.byref(ctypes.c_uint32(0)), 0)
        for flags in (1, 2, 4, 7, 8, 0x80000000, 0xFFFFFFFF):
            call("flags_%d_%s" % (flags, suffix), wide, star, 0, 0, None, flags)
        call("no_match_" + suffix, wide, os.path.join(root, "absent*"), 0, 0, None, 0)
        call("no_directory_" + suffix, wide, os.path.join(root, "absent", "*"), 0, 0, None, 0)
        call("null_pattern_" + suffix, wide, None, 0, 0, None, 0)
        call("trailing_slash_" + suffix, wide, os.path.join(root, "subdir", ""), 0, 0, None, 0)
finally:
    shutil.rmtree(root, ignore_errors=True)

out = sys.argv[1] if len(sys.argv) > 1 else "find_first_file_ex_windows.json"
with open(out, "w", encoding="utf-8") as f:
    json.dump(result, f, indent=2)
print(json.dumps(result, indent=2))
