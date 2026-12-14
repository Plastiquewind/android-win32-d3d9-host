"""Records what Windows answers for GetThreadTimes: error codes for bad handles and bad output pointers, the
pseudo handle, and that the current thread's CPU time advances. Read-only; creates no threads or objects.

usage (on Windows): python tests/get_thread_times_windows_oracle.py [out.json]
"""
import ctypes
import ctypes.wintypes as wt
import json
import sys
import time

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
GetThreadTimes = kernel32.GetThreadTimes
GetThreadTimes.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
GetThreadTimes.restype = wt.BOOL
GetCurrentThread = kernel32.GetCurrentThread
GetCurrentThread.restype = wt.HANDLE


class FILETIME(ctypes.Structure):
    _fields_ = [("low", wt.DWORD), ("high", wt.DWORD)]


def as_100ns(ft):
    return (ft.high << 32) | ft.low


def call(handle, creation, exit_, kernel, user):
    ctypes.set_last_error(0x1234)
    ok = GetThreadTimes(handle, creation, exit_, kernel, user)
    return int(bool(ok)), ctypes.get_last_error()


def main():
    result = {}
    created, exited, kernel, user = FILETIME(), FILETIME(), FILETIME(), FILETIME()
    refs = [ctypes.byref(created), ctypes.byref(exited), ctypes.byref(kernel), ctypes.byref(user)]

    # A handle that is not a thread: fails with ERROR_INVALID_HANDLE (6).
    result["bogus_handle"] = call(wt.HANDLE(0x12345678), *refs)

    # A null output pointer: Windows does not return an error, it faults writing the null pointer. The host
    # answers with ERROR_NOACCESS (998) instead of faulting; the fixture asserts that divergence.
    try:
        result["null_output"] = call(GetCurrentThread(), None, ctypes.byref(exited), ctypes.byref(kernel),
                                     ctypes.byref(user))
    except OSError as error:
        result["null_output"] = {"fault": str(error)}

    # The current thread's pseudo handle, with all four outputs present.
    result["current"] = call(GetCurrentThread(), *refs)
    result["current_created_nonzero"] = as_100ns(created) > 0
    result["current_exit_zero"] = as_100ns(exited) == 0

    # CPU time must advance while the thread spins: record the delta in 100 ns units.
    before = as_100ns(user)
    end = time.perf_counter() + 0.3
    spin = 0
    while time.perf_counter() < end:
        spin += 1
    call(GetCurrentThread(), *refs)
    result["user_delta_100ns_at_least_100ms"] = (as_100ns(user) - before) >= 1000000

    out = sys.argv[1] if len(sys.argv) > 1 else "get_thread_times_windows.json"
    with open(out, "w", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
