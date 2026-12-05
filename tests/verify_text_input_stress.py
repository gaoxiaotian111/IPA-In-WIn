"""Exercise repeated real keyboard input over a Metal view and system material."""
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from verify_text_input import find_picture, KEYS, WIDTH, HEIGHT


def verify(runner, scene, app, cache, shim, log, rounds=12):
    log = Path(log)
    with tempfile.TemporaryDirectory(prefix="ipa-keyboard-") as directory, log.open("wb") as output:
        temporary = Path(directory)
        report = temporary / "run.json"
        settings = temporary / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait"}), encoding="utf8")
        command = [
            runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
            "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
            "--hidden-window", "--mute-audio", "--fast-faults", "--report", report, "--device-state", temporary / "device",
            "--display-settings", settings, "--exec-timeout-ms", 180000,
            "--", "dev.ipaworkbench.native.nativetextinputstress",
        ]
        process = subprocess.Popen([str(item) for item in command], stdout=output, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        deadline = time.monotonic() + 200

        def wait_for(text, begin=0):
            expected = text.encode()
            while time.monotonic() < deadline:
                contents = log.read_bytes()
                found = contents.find(expected, begin)
                if found >= 0:
                    return found + len(expected)
                if process.poll() is not None:
                    raise RuntimeError(f"runner exited {process.returncode} before {text}")
                time.sleep(0.05)
            raise RuntimeError(f"timeout waiting for {text}")

        try:
            user32, picture = find_picture(process.pid, deadline)
            user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
            cursor = 0
            for cycle in range(1, rounds + 1):
                cursor = wait_for(f"input cycle {cycle} opening", cursor)
                wait_for("UIKeyboardDidShowNotification", cursor)
                cursor = wait_for("text field ready, key window 1, editing 1", cursor)
                area = wintypes.RECT()
                user32.GetClientRect(wintypes.HWND(picture), ctypes.byref(area))
                for key, marker in (
                    ("h", 'change 0+0 "h"'), ("i", 'change 1+0 "i"'), ("h", 'change 2+0 "h"'),
                    ("delete", 'change 2+1 ""'), ("return", 'text "hi"'),
                ):
                    x, y = KEYS[key]
                    position = round(y * area.bottom / HEIGHT) << 16 | round(x * area.right / WIDTH)
                    for message, buttons in ((0x201, 1), (0x202, 0)):
                        if not user32.PostMessageW(wintypes.HWND(picture), message, buttons, position):
                            raise ctypes.WinError(ctypes.get_last_error())
                        time.sleep(0.1)
                    cursor = wait_for(marker, cursor)
                cursor = wait_for("UIKeyboardDidHideNotification", cursor)
                cursor = wait_for(f"input cycle {cycle} complete", cursor)
                print(f"PASS keyboard cycle {cycle}/{rounds}", flush=True)
            process.wait(timeout=max(1, deadline - time.monotonic()))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
        result = json.loads(report.read_text(encoding="utf8"))["client"]
        return result["exit_code"] == 0 and not result["fault"], result["fault"]


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(root / "scripts"))
    from build_native_dyld_sample import build_system_sample
    app = build_system_sample("NativeTextInputStress", "text_input.m", "-DINPUT_STRESS=12",
                              *"-framework UIKit -framework Metal -framework QuartzCore -framework CoreGraphics -framework Foundation -lobjc -fobjc-arc".split())
    build = root / ".build"
    passed, detail = verify(build / "native/Release/ipa-runner-staged.exe", build / "native-guest/SceneHost.app",
                            app, build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            build / "native-guest/IPAShim-staged.dylib", build / "reports/pubg-input31/keyboard-stress.log")
    print(f"{'PASS' if passed else 'FAIL'} repeated keyboard with system material: {detail}")
    sys.exit(0 if passed else 1)
