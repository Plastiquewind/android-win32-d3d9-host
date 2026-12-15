"""Record dxgi.dll!CreateDXGIFactory and CreateDXGIFactory1 answers on Windows.

Usage (on Windows): python tests/create_dxgi_factory_windows_oracle.py [out.json]

The calls are read-only except for COM objects created here, which are released
immediately. The host has no DXGI implementation, so the fixture asserts its
deliberate E_FAIL answer and a null output; this oracle records what real
Windows does for the same inputs, especially the invalid-argument paths.
"""
import ctypes
import ctypes.wintypes as wt
import json
import sys
import uuid


class GUID(ctypes.Structure):
    _fields_ = [("data1", wt.DWORD), ("data2", wt.WORD), ("data3", wt.WORD),
                ("data4", ctypes.c_ubyte * 8)]


def guid(text):
    g = GUID()
    ctypes.memmove(ctypes.byref(g), uuid.UUID(text).bytes_le, 16)
    return g


IID_IUNKNOWN = guid("00000000-0000-0000-c000-000000000046")
IID_IDXGIFACTORY = guid("54ec77fa-1377-4e6c-9d32-8808ed733f8f")
IID_IDXGIFACTORY1 = guid("770aae78-f26f-4dba-a829-253c83d1b387")
IID_INVALID = guid("11111111-2222-3333-4444-555555555555")

dxgi = ctypes.WinDLL("dxgi.dll")
apis = {}
for name in ("CreateDXGIFactory", "CreateDXGIFactory1"):
    api = getattr(dxgi, name)
    api.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    api.restype = ctypes.c_long
    apis[name] = api


def release(pointer):
    if not pointer:
        return
    vtable = ctypes.cast(pointer, ctypes.POINTER(ctypes.c_void_p)).contents.value
    slot = ctypes.cast(vtable + 2 * ctypes.sizeof(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p)).contents.value
    ctypes.WINFUNCTYPE(wt.ULONG, ctypes.c_void_p)(slot)(pointer)


def call(name, label, iid, null_out=False):
    iid_ptr = ctypes.byref(iid) if iid is not None else None
    try:
        if null_out:
            result = apis[name](iid_ptr, None)
            return {"api": name, "label": label,
                    "hr": result if result >= 0 else result + 0x100000000,
                    "out": None}
        out = ctypes.c_void_p(0x1234)
        result = apis[name](iid_ptr, ctypes.byref(out))
        row = {"api": name, "label": label,
               "hr": result if result >= 0 else result + 0x100000000,
               "out": out.value}
        if result >= 0 and out.value:
            release(out.value)
        return row
    except OSError as e:
        # Windows dereferences a null REFIID instead of validating it; do not hide that.
        return {"api": name, "label": label, "exception": str(e)}


def method(pointer, slot, result_type, *arg_types):
    vtable = ctypes.cast(pointer, ctypes.POINTER(ctypes.c_void_p)).contents.value
    slot_address = vtable + slot * ctypes.sizeof(ctypes.c_void_p)
    address = ctypes.cast(slot_address, ctypes.POINTER(ctypes.c_void_p)).contents.value
    return ctypes.WINFUNCTYPE(result_type, ctypes.c_void_p, *arg_types)(address)


def as_hr(value):
    return value if value >= 0 else value + 0x100000000


def com_behavior(name, iid):
    out = ctypes.c_void_p()
    hr = apis[name](ctypes.byref(iid), ctypes.byref(out))
    rows = []
    if hr < 0 or not out.value:
        return rows
    query = method(out.value, 0, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p)
    for label, query_iid in (("factory1", IID_IDXGIFACTORY1), ("factory", IID_IDXGIFACTORY),
                             ("iunknown", IID_IUNKNOWN), ("invalid", IID_INVALID)):
        found = ctypes.c_void_p(0x1234)
        hr = query(out.value, ctypes.byref(query_iid), ctypes.byref(found))
        rows.append({"api": name, "label": "query_" + label, "hr": as_hr(hr),
                     "out": found.value if hr < 0 else bool(found.value)})
        if hr >= 0 and found.value:
            release(found.value)
    for label, slot in (("enum_adapters", 7), ("enum_adapters1", 12)):
        adapter = ctypes.c_void_p()
        hr = method(out.value, slot, ctypes.c_long, wt.DWORD, ctypes.c_void_p)(out.value, 0, ctypes.byref(adapter))
        rows.append({"api": name, "label": label, "hr": as_hr(hr), "out": bool(adapter.value)})
        if hr >= 0 and adapter.value:
            release(adapter.value)
    current = method(out.value, 13, wt.BOOL)(out.value)
    rows.append({"api": name, "label": "is_current", "hr": int(current), "out": None})
    release(out.value)
    return rows


result = []
for name in apis:
    result.append(call(name, "factory1_iid", IID_IDXGIFACTORY1))
    result.append(call(name, "factory_iid", IID_IDXGIFACTORY))
    result.append(call(name, "iunknown_iid", IID_IUNKNOWN))
    result.append(call(name, "invalid_iid", IID_INVALID))
    result.append(call(name, "null_riid", None))
    result.append(call(name, "null_out", IID_IDXGIFACTORY1, null_out=True))
result.extend(com_behavior("CreateDXGIFactory1", IID_IDXGIFACTORY1))
result.extend(com_behavior("CreateDXGIFactory", IID_IUNKNOWN))

print(json.dumps(result, indent=2))
if len(sys.argv) > 1:
    with open(sys.argv[1], "w", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
