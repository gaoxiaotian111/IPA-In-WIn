"""Run the UIKit device and window layout probe without opening a host window."""
import argparse
import ctypes
import os
import time
from contextlib import closing
from ctypes import wintypes
import json
import plistlib
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def verify_drawable(runner, cache, shim, scene_host, work):
    # The sample submits a 195x422 drawable into a full-screen iPad UIWindow.
    # Query the hidden child used by DXGI and exercise the software adapter only.
    build = ROOT / ".build"
    app = build_system_sample("NativeDeviceDrawable", "metal_window_overlay.m", "-fobjc-arc",
                              "-framework", "UIKit", "-framework", "Metal", "-framework", "QuartzCore",
                              "-framework", "Foundation", "-lobjc")
    settings = work / "drawable.json"
    settings.write_text(json.dumps(dict(profile="ipad", orientation="portrait", window_scale=.5)))
    user = ctypes.WinDLL("user32")
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.EnumWindows.argtypes = [callback, wintypes.LPARAM]
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
    user.GetWindow.restype = wintypes.HWND
    user.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    user.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
    user.IsWindowVisible.argtypes = user.GetDpiForWindow.argtypes = [wintypes.HWND]
    observations = set()
    log = build / "reports/device-profile-drawable.log"
    with log.open("wb") as out:
        with subprocess.Popen([runner, scene_host, "--client-app", app, "--dyld-cache", cache,
                               "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                               "--shim", shim, "--display-settings", settings, "--device-state", work / "device",
                               "--hidden-window", "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativedevicedrawable"],
                              stdout=out, stderr=subprocess.STDOUT, env={**os.environ, "IPA_D3D12_WARP": "1"},
                              creationflags=subprocess.CREATE_NO_WINDOW) as process:
            @callback
            def inspect(hwnd, unused):
                pid = wintypes.DWORD()
                user.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                if pid.value != process.pid or user.IsWindowVisible(hwnd):
                    return True
                child = user.GetWindow(hwnd, 5)  # GW_CHILD
                if child:
                    outer, inner = wintypes.RECT(), wintypes.RECT()
                    origin, image = wintypes.POINT(), wintypes.POINT()
                    if (user.GetClientRect(hwnd, ctypes.byref(outer)) and user.GetClientRect(child, ctypes.byref(inner))
                            and user.ClientToScreen(hwnd, ctypes.byref(origin)) and user.ClientToScreen(child, ctypes.byref(image))):
                        bar = 38 * user.GetDpiForWindow(hwnd) // 96  # the title bar is part of the client area
                        observations.add((outer.right, outer.bottom - bar, inner.right, inner.bottom, image.x-origin.x, image.y-origin.y-bar))
                return True

            deadline = time.monotonic() + 65
            while process.poll() is None and time.monotonic() < deadline:
                user.EnumWindows(inspect, 0)
                time.sleep(.05)
            if process.poll() is None:
                process.kill()
                raise TimeoutError("hidden drawable probe timed out")
    # iPad 834x1194 at half scale, drawable 195:422 centered within it.
    expected = (417, 597, 276, 597, 70, 0)
    if process.returncode or expected not in observations:
        raise AssertionError(f"{log}: exit={process.returncode} observed={observations} expected={expected}")
    print(f"iPad hidden window, software Metal drawable: {expected}")


def verify(runner, cache, shim, scene_host):
    build = ROOT / ".build"
    sample = build_system_sample("NativeDeviceProfile", "device_profile.m", "-fobjc-arc",
                                 "-framework", "UIKit", "-framework", "Metal", "-framework", "Foundation",
                                 "-framework", "CoreFoundation", "-lobjc", "-lMobileGestalt")
    plist = sample / "Info.plist"
    info = plistlib.loads(plist.read_bytes())
    info["UIDeviceFamily"] = [1, 2]
    info["UILaunchScreen"] = {}
    plist.write_bytes(plistlib.dumps(info))
    profiles = [("iphone13", "iPhone16,2", "D84AP", "iPhone", 0, 390, 844, 3),
                ("ipad", "iPad14,3", "J617AP", "iPad", 1, 834, 1194, 2)]
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        identities = set()
        for profile, machine, board, model, idiom, short, long, scale in profiles:
            for orientation in ("portrait", "landscape"):
                portrait = orientation == "portrait"
                w, h = (short, long) if portrait else (long, short)
                settings = work / "display.json"
                settings.write_text(json.dumps(dict(profile=profile, orientation=orientation)), encoding="utf-8")
                result = subprocess.run([runner, scene_host,
                    "--client-app", sample, "--dyld-cache", cache,
                    "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                    "--shim", shim, "--display-settings", settings,
                    "--device-state", work / "device", "--exec-timeout-ms", "30000", "--", info["CFBundleIdentifier"]],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=65, env={**os.environ, "IPA_D3D12_WARP": "1"})
                output = result.stdout.decode("utf-8", errors="replace")
                log = build / "reports" / f"device-profile-{profile}-{orientation}.log"
                log.write_text(output, encoding="utf-8")
                cpu_family = "da33d83d" if idiom else "2876f5b5"
                expected = [
                    f"hardware cpufamily={cpu_family} Apple8=1 Apple9={0 if idiom else 1} Apple10=0 rateMap=0",
                    f"profile machine={machine} board={board} model={model} idiom={idiom} traits={idiom} "
                    f"MG={machine}/{model} screen={w}x{h} pixels={short*scale}x{long*scale} scale={scale}",
                    f"layout window={w}x{h} root={w}x{h} idiom={idiom} horizontal={2 if idiom or not portrait else 1} "
                    f"vertical={2 if idiom or portrait else 1} orientation={1 if portrait else 3} key=1",
                ]
                print(profile, orientation, *(line for line in output.splitlines() if line.startswith(("layout ", "hardware ", "profile "))), flush=True)
                if result.returncode or any(line not in output for line in expected):
                    raise AssertionError(f"{log}: exit {result.returncode}, expected {expected}")

                with closing(sqlite3.connect(work / "device/device-identity.sqlite3")) as db:
                    rows = db.execute("SELECT udid FROM identity").fetchall()
                if len(rows) != 1:
                    raise AssertionError("expected one persisted device identity")
                identities.add(rows[0][0])
        if len(identities) != 1:
            raise AssertionError("display profile change replaced the stored device identity")
        verify_drawable(runner, cache, shim, scene_host, work)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim.dylib")
    parser.add_argument("--scene-host", type=Path, default=ROOT / ".build/native-guest/SceneHost.app")
    args = parser.parse_args()
    verify(args.runner, args.cache, args.shim, args.scene_host)
