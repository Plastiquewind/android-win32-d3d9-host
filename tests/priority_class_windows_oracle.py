"""Record what Windows' Get/SetPriorityClass answer, for tests/test_priority_class.c.

Changes only this process's own priority class and puts it back. Run it without administrator rights.
usage: python priority_class_windows_oracle.py
"""
import ctypes

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.GetPriorityClass.argtypes = [ctypes.c_void_p]
kernel32.GetPriorityClass.restype = ctypes.c_uint32
kernel32.SetPriorityClass.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
SELF = 2 ** (8 * ctypes.sizeof(ctypes.c_void_p)) - 1


def call(function, *args):
    ctypes.set_last_error(0)
    result = function(*args)
    return result, 0 if result else ctypes.get_last_error()


start = kernel32.GetPriorityClass(SELF)
for value in (0x20, 0x40, 0x80, 0x4000, 0x8000, 0x100, 0, 1, 0x200, 0x60, 0x4020, 0x8020, 0xA0, 0x8080, 0x180):
    kernel32.SetPriorityClass(SELF, 0x20)
    print(f"set {value:#x}: {call(kernel32.SetPriorityClass, SELF, value)} then {kernel32.GetPriorityClass(SELF):#x}")
kernel32.SetPriorityClass(SELF, start)
for handle in (None, 0x1234):
    print(f"handle {handle}: get {call(kernel32.GetPriorityClass, handle)}, set normal "
          f"{call(kernel32.SetPriorityClass, handle, 0x20)}, set 0 {call(kernel32.SetPriorityClass, handle, 0)}")
