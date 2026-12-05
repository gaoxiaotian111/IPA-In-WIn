"""Run Windows build tools below normal priority and leave CPUs for the desktop."""
import ctypes
import os
import subprocess
import sys
from ctypes import wintypes


def run_build(command, **options):
    if os.name != "nt":
        return subprocess.run(command, **options)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    mask_pointer = ctypes.POINTER(ctypes.c_size_t)
    kernel.GetProcessAffinityMask.argtypes = [wintypes.HANDLE, mask_pointer, mask_pointer]
    kernel.SetProcessAffinityMask.argtypes = [wintypes.HANDLE, ctypes.c_size_t]
    proc = kernel.GetCurrentProcess()
    original, system = ctypes.c_size_t(), ctypes.c_size_t()
    if not kernel.GetProcessAffinityMask(proc, ctypes.byref(original), ctypes.byref(system)):
        raise ctypes.WinError(ctypes.get_last_error())

    usable = system.value
    count = usable.bit_count()
    if count < 2:
        raise RuntimeError("At least two logical processors are needed to reserve a CPU for the desktop")
    for _ in range((count + 9) // 10):
        usable &= usable - 1
    # Preserve a narrower inherited allocation (including a disjoint mask).
    mask = original.value & usable or original.value
    if not kernel.SetProcessAffinityMask(proc, mask):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        return subprocess.run(command, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS, **options)
    finally:
        if not kernel.SetProcessAffinityMask(proc, original.value):
            raise ctypes.WinError(ctypes.get_last_error())


if __name__ == "__main__":
    sys.exit(run_build(sys.argv[1:]).returncode)
