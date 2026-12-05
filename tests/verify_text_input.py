"""Windows in front of a Metal drawable, then the keyboard of a text field: clicks on its keys arrive as text."""
import ctypes
import json
import struct
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

WIDTH, HEIGHT = 390, 844  # points of the portrait iPhone 13
KEYS = {"h": (232, 709), "i": (290, 655), "delete": (361, 765), "return": (338, 819)}


def find_picture(pid, deadline):
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    user32.GetWindow.restype = wintypes.HWND
    user32.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
    found = []
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    @callback
    def visit(hwnd, _):
        owner, name = wintypes.DWORD(), ctypes.create_unicode_buffer(96)
        user32.GetWindowThreadProcessId(wintypes.HWND(hwnd), ctypes.byref(owner))
        user32.GetClassNameW(wintypes.HWND(hwnd), name, 96)
        if owner.value == pid and name.value == "IPAWorkbench.NativeFrame":
            found.append(hwnd)
        return True

    while not found and time.monotonic() < deadline:
        user32.EnumWindows(visit, 0)
        time.sleep(0.05)
    if not found:
        raise RuntimeError("no window")
    return user32, user32.GetWindow(found[0], 5)  # GW_CHILD


def verify(runner, scene, app, cache, shim, log, *, seconds=60):
    with tempfile.TemporaryDirectory() as tmp, Path(log).open("wb") as output:
        report, settings, frame = Path(tmp) / "report.json", Path(tmp) / "display.json", Path(tmp) / "frame.bmp"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait"}), encoding="utf8")
        process = subprocess.Popen([str(v) for v in (
            runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
            "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--report", report, "--device-state",
            Path(tmp) / "device", "--display-settings", settings, "--capture-frame", frame, "--capture-frame-count", 60,
            "--", "dev.ipaworkbench.native.nativetextinput")], stdout=output, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW)
        deadline = time.monotonic() + seconds

        def wait_for(text):
            while text.encode() not in Path(log).read_bytes():
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError(f"missing {text!r}, runner exit={process.poll()}")
                time.sleep(0.05)

        try:
            wait_for("text field ready, key window 1, editing 1")
            wait_for("UIKeyboardDidShowNotification 0,583 390x261")
            user32, picture = find_picture(process.pid, deadline)
            area = wintypes.RECT()
            user32.GetClientRect(wintypes.HWND(picture), ctypes.byref(area))

            def click(name, marker):
                x, y = KEYS[name]
                at = round(y * area.bottom / HEIGHT) << 16 | round(x * area.right / WIDTH)
                for message, buttons in ((0x201, 1), (0x202, 0)):
                    user32.PostMessageW(wintypes.HWND(picture), message, buttons, at)
                    time.sleep(0.1)
                wait_for(marker)

            click("h", 'change 0+0 "h"')
            click("i", 'change 1+0 "i"')
            click("h", 'change 2+0 "h"')
            click("delete", 'change 2+1 ""')
            click("return", 'text "hi"')
            wait_for("UIKeyboardDidHideNotification")
            process.wait(timeout=max(1, deadline - time.monotonic()))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
        client = json.loads(report.read_text(encoding="utf8"))["client"]
        seen = set()
        for path in Path(tmp).glob("frame*.bmp"):
            data = path.read_bytes()
            width, height = struct.unpack_from("<ii", data, 18)
            first, scale = struct.unpack_from("<I", data, 10)[0], width / WIDTH
            seen.add(tuple(data[(p := first + (int(y * scale) * width + int(x * scale)) * 4):p + 3].hex()
                           for x, y in ((50, 100), (100, 100), (140, 100), (300, 400))))
        # The red window over the drawable, over the green one, the green one alone, the drawable.
        windows = any(near(a, (127, 0, 128)) and near(b, (0, 127, 128)) and c == "00ff00" and d == "ff0000" for a, b, c, d in seen)
        return client["exit_code"] == 0 and not client["fault"] and windows, f"exit={client['exit_code']} windows={windows} {sorted(seen)[:6]}"


def near(color, expected):
    return all(abs(a - b) <= 2 for a, b in zip(bytes.fromhex(color), expected))


if __name__ == "__main__":
    ROOT = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample
    sample = build_system_sample("NativeTextInput", "text_input.m", *"-framework UIKit -framework Metal -framework QuartzCore -framework CoreGraphics -framework Foundation -lobjc -fobjc-arc".split())
    build = ROOT / ".build"
    print(*verify(build / "native/Release/ipa-runner.exe", build / "native-guest/SceneHost.app", sample,
                  build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", build / "native-guest/IPAShim.dylib",
                  build / "reports/text-input.log"))
