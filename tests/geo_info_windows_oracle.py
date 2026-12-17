"""Records what Windows answers for GetUserGeoID and GetGeoInfoA/W: every GEO_ type for the nations the host knows,
an unknown nation, an unknown type, the size query and a short buffer. Read-only.

tests/test_geo_info.c asserts these answers. The language argument is 0 (the user's), so GEO_RFC1766 and GEO_LCID
carry the language of the Windows account the oracle runs on; the host answers with its own user locale instead.

usage (on Windows): python tests/geo_info_windows_oracle.py [out.json]
"""
import ctypes
import json
import sys

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
GetGeoInfoW = kernel32.GetGeoInfoW
GetGeoInfoW.argtypes = [ctypes.c_long, ctypes.c_uint, ctypes.c_wchar_p, ctypes.c_int, ctypes.c_ushort]
GetGeoInfoA = kernel32.GetGeoInfoA
GetGeoInfoA.argtypes = [ctypes.c_long, ctypes.c_uint, ctypes.c_char_p, ctypes.c_int, ctypes.c_ushort]
GetUserGeoID = kernel32.GetUserGeoID
GetUserGeoID.restype = ctypes.c_long


def wide(nation, kind, cch=200):
    buf = ctypes.create_unicode_buffer(max(cch, 1))
    ctypes.set_last_error(0)
    n = GetGeoInfoW(nation, kind, buf if cch else None, cch, 0)
    return [n, buf.value if n and cch else "", ctypes.get_last_error()]


def main():
    result = {"user_nation_is_id": GetUserGeoID(16) > 0, "user_unknown_class": GetUserGeoID(3)}
    for nation in (244, 203):
        result[str(nation)] = {str(kind): wide(nation, kind) for kind in range(1, 17)}
    result["unknown_nation"] = wide(999999, 8)
    result["unknown_type"] = wide(244, 99)
    result["size_query"] = wide(244, 8, 0)
    result["short_buffer"] = wide(244, 8, 4)
    buf = ctypes.create_string_buffer(200)
    result["ansi_friendly"] = [GetGeoInfoA(244, 8, buf, 200, 0), buf.value.decode("ascii")]
    text = json.dumps(result, ensure_ascii=False, indent=1)
    if len(sys.argv) > 1:
        open(sys.argv[1], "w", encoding="utf-8").write(text)
    else:
        sys.stdout.buffer.write(text.encode("utf-8"))


if __name__ == "__main__":
    main()
