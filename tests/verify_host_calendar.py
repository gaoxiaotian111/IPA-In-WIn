"""Deliver time-change messages only to the offscreen listener of a native sample."""
import ctypes
from ctypes import wintypes
import subprocess
import threading


def post_clock_message(pid, message, wparam):
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = [callback_type, wintypes.LPARAM]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    user32.IsWindowVisible.argtypes = [wintypes.HWND]
    user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    targets = []

    @callback_type
    def collect(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid:
            name = ctypes.create_unicode_buffer(128)
            user32.GetClassNameW(hwnd, name, len(name))
            if name.value == "IPAWorkbench.HostCalendar" and not user32.IsWindowVisible(hwnd):
                targets.append(hwnd)
        return True

    if not user32.EnumWindows(collect, 0) or len(targets) != 1:
        raise RuntimeError(f"expected one hidden host calendar window for process {pid}")
    if not user32.PostMessageW(targets[0], message, wparam, 0):
        raise ctypes.WinError(ctypes.get_last_error())


def verify(runner, app, cache, log):
    messages = {"calendar ready for resume": (0x218, 0x12),  # WM_POWERBROADCAST / PBT_APMRESUMEAUTOMATIC
                "calendar ready for time change": (0x1e, 0)}  # WM_TIMECHANGE
    output, errors = [], []
    with subprocess.Popen([runner, app, "--dyld-cache", cache, "--dyld-start"],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf8",
                          errors="replace", creationflags=subprocess.CREATE_NO_WINDOW) as proc:
        def read():
            try:
                for line in proc.stdout:
                    output.append(line)
                    if event := messages.get(line.strip()):
                        post_clock_message(proc.pid, *event)
            except Exception as exc:
                errors.append(str(exc))
        thread = threading.Thread(target=read)
        thread.start()
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            proc.kill()
            code = proc.wait(timeout=10)
            errors.append("host calendar sample timed out")
        thread.join()
    text = "".join(output) + "\n".join(errors)
    log.write_text(text, encoding="utf8")
    return code == 0 and not errors and "cancellation, resume and time set verified" in text, text[-1500:]
