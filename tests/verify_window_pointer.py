"""Deliver Win32 messages only to this runner's hidden test window."""
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tempfile
import time


def verify(runner, scene, app, cache, shim, log, *, orientation="portrait"):
    scene_orientation = {"portrait": 1, "landscape": 3, "landscape-left": 4}[orientation]
    axis = "portrait" if scene_orientation == 1 else "landscape"
    logical_width, logical_height = (844, 390) if axis == "landscape" else (390, 844)
    aspect = logical_width / logical_height
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = [callback, wintypes.LPARAM]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    user32.IsWindowVisible.argtypes = [wintypes.HWND]
    user32.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    user32.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
    user32.GetWindow.restype = wintypes.HWND
    user32.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
    user32.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    user32.SendMessageW.restype = wintypes.LPARAM
    user32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int,
                                    ctypes.c_int, ctypes.c_int, wintypes.UINT]
    user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    with tempfile.TemporaryDirectory() as tmp, Path(log).open("wb") as output:
        report = Path(tmp) / "pair.json"
        frame = Path(tmp) / "frame.bmp"
        settings = Path(tmp) / "display.json"
        zoom = 0.75 if orientation == "landscape-left" else 1.0
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": axis, "window_scale": zoom}), encoding="utf8")
        if orientation == "landscape-left":
            app = Path(shutil.copytree(app, Path(tmp) / Path(app).name))
            manifest = app / "Info.plist"
            info = plistlib.loads(manifest.read_bytes())
            info["UISupportedInterfaceOrientations"] = ["UIInterfaceOrientationLandscapeLeft"]
            info["CFBundleDisplayName"] = "游戏窗口 · 居中测试"
            manifest.write_bytes(plistlib.dumps(info))
        proc = subprocess.Popen([str(runner), str(scene), "--client-app", str(app), "--dyld-cache", str(cache),
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--shim", str(shim), "--hidden-window", "--report", str(report),
                                 "--device-state", str(Path(tmp) / "device"),
                                 "--display-settings", str(settings),
                                 "--capture-frame", str(frame), "--capture-frame-count", "8",
                                 "--", "dev.ipaworkbench.native.nativemousetouch"],
                                stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        deadline = time.monotonic() + 100
        def wait_marker(marker):
            while time.monotonic() < deadline:
                if marker in Path(log).read_bytes():
                    return
                if proc.poll() is not None:
                    break
                time.sleep(0.05)
            raise RuntimeError(f"missing {marker!r}, runner exit={proc.poll()}")

        try:
            wait_marker(b"mouse scene ready")
            expected_scene = f"mouse scene ready orientation={scene_orientation}".encode()
            if expected_scene not in Path(log).read_bytes().splitlines():
                raise RuntimeError(f"UIKit did not activate the expected scene orientation {scene_orientation}")
            matches = []
            @callback
            def find_window(hwnd, context):
                owner = wintypes.DWORD()
                user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
                if owner.value == proc.pid:
                    name = ctypes.create_unicode_buffer(96)
                    user32.GetClassNameW(hwnd, name, len(name))
                    if name.value == "IPAWorkbench.NativeFrame":
                        matches.append(hwnd)
                return True
            while not matches and proc.poll() is None and time.monotonic() < deadline:
                user32.EnumWindows(find_window, 0)
                if not matches:
                    time.sleep(0.05)
            if len(matches) != 1 or user32.IsWindowVisible(matches[0]):
                raise RuntimeError("expected one hidden renderer window in the test process")
            hwnd = matches[0]
            rect = wintypes.RECT()
            outer = wintypes.RECT()
            if not user32.GetClientRect(hwnd, ctypes.byref(rect)) or not user32.GetWindowRect(hwnd, ctypes.byref(outer)):
                raise ctypes.WinError(ctypes.get_last_error())
            info = plistlib.loads((Path(app) / "Info.plist").read_bytes())
            expected = next(info[k] for k in ("CFBundleDisplayName", "CFBundleName", "CFBundleExecutable") if info.get(k))
            title = ctypes.create_unicode_buffer(1024)
            user32.GetWindowTextW(wintypes.HWND(hwnd), title, len(title))
            if title.value != expected:
                raise RuntimeError(f"expected game title {expected!r}, got {title.value!r}")
            # The window draws its title bar in the upper part of the client area.
            bar = 38 * user32.GetDpiForWindow(wintypes.HWND(hwnd)) // 96
            expected_size = (int(logical_width * zoom + .5), int(logical_height * zoom + .5))
            if (rect.right, rect.bottom - bar) != expected_size:
                raise RuntimeError(f"expected scaled picture {expected_size}, got {(rect.right, rect.bottom - bar)}")
            border_width = outer.right - outer.left - rect.right
            border_height = outer.bottom - outer.top - rect.bottom + bar
            rect.bottom -= bar
            if border_height - bar > border_width:
                raise RuntimeError("the standard caption of Windows is still there")
            # Minimize, maximize, close, drag and the upper resize border.
            middle = outer.top + bar // 2
            for hit, x, y in [(20, rect.right - 20, middle), (9, rect.right - 66, middle), (8, rect.right - 112, middle),
                              (2, rect.right // 2, middle), (12, rect.right // 2, outer.top + 2), (1, 60, outer.top + bar + 60)]:
                screen = wintypes.POINT(x, 0)
                user32.ClientToScreen(hwnd, ctypes.byref(screen))
                got = user32.SendMessageW(hwnd, 0x84, 0, (y & 0xffff) << 16 | screen.x & 0xffff)
                if got != hit and logical_width * zoom > 300:
                    raise RuntimeError(f"hit test at {x},{y - outer.top}: expected {hit}, got {got}")
            left_edges, top_edges = {1, 4, 7}, {3, 4, 5}
            for edge in range(1, 9):
                # WM_SIZING supplies a mutable screen rectangle, as when Windows
                # tracks the cursor during an interactive resize.
                proposed = wintypes.RECT(outer.left, outer.top, outer.right, outer.bottom)
                if edge in left_edges:
                    proposed.left -= 120
                elif edge in {2, 5, 8}:
                    proposed.right += 120
                if edge in top_edges:
                    proposed.top -= 90
                elif edge in {6, 7, 8}:
                    proposed.bottom += 90
                if not user32.SendMessageW(hwnd, 0x214, edge, ctypes.addressof(proposed)):
                    raise RuntimeError(f"WM_SIZING was not handled for edge {edge}")
                w = proposed.right - proposed.left - border_width
                h = proposed.bottom - proposed.top - border_height
                if w <= rect.right or h <= rect.bottom or abs(w - h * aspect) > (1 + aspect) / 2:
                    raise RuntimeError(f"resizing edge {edge} produced a {w} × {h} client area")
                x_anchor = "right" if edge in left_edges else "left"
                y_anchor = "bottom" if edge in top_edges else "top"
                if any(getattr(proposed, side) != getattr(outer, side) for side in (x_anchor, y_anchor)):
                    raise RuntimeError(f"resizing edge {edge} moved the opposite anchor")
            width = border_width + 420
            height = border_height + 422
            # Programmatic and maximized sizes can have a different aspect ratio.
            if not user32.SetWindowPos(hwnd, None, 0, 0, width, height, 0x16):
                raise ctypes.WinError(ctypes.get_last_error())
            if not user32.GetClientRect(hwnd, ctypes.byref(rect)):
                raise ctypes.WinError(ctypes.get_last_error())
            rect.bottom -= bar
            picture = user32.GetWindow(hwnd, 5)  # GW_CHILD
            bounds = wintypes.RECT()
            origin, area = wintypes.POINT(), wintypes.POINT()
            if not picture or not user32.GetClientRect(picture, ctypes.byref(bounds)):
                raise RuntimeError("the test requires a separate picture area")
            if not user32.ClientToScreen(hwnd, ctypes.byref(origin)) or not user32.ClientToScreen(picture, ctypes.byref(area)):
                raise ctypes.WinError(ctypes.get_last_error())
            x_offset, y_offset = area.x - origin.x, area.y - origin.y
            picture_width = min(rect.right, round(rect.bottom * aspect))
            picture_height = min(rect.bottom, round(rect.right / aspect))
            expected = (picture_width, picture_height, (rect.right - picture_width) // 2,
                        bar + (rect.bottom - picture_height) // 2)
            if (bounds.right, bounds.bottom, x_offset, y_offset) != expected or user32.IsWindowVisible(hwnd):
                raise RuntimeError("the picture is not centered at the original proportions")
            # A click in the black margin must not begin the guest's gesture.
            if not user32.PostMessageW(hwnd, 0x201, 1, bar + (50 if picture_width < rect.right else 5) << 16 | 20):
                raise ctypes.WinError(ctypes.get_last_error())
            for message, keys, x, y, marker in [(0x201, 1, 45, 100, b"mouse began"),
                                                (0x200, 1, 60, 126, b"mouse moved"),
                                                (0x202, 0, 60, 126, b"mouse ended in target view")]:
                position = round(y * bounds.bottom / logical_height) << 16 | round(x * bounds.right / logical_width)
                if not user32.PostMessageW(picture, message, keys, position):
                    raise ctypes.WinError(ctypes.get_last_error())
                wait_marker(marker)
            if proc.wait(timeout=max(0, deadline-time.monotonic())):
                raise RuntimeError("mouse sample failed after event delivery")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=10)
        client = json.loads(report.read_text(encoding="utf8"))["client"]
        colors = []
        for path in [frame, *sorted(frame.parent.glob("frame-*.bmp"))]:
            buf = path.read_bytes()
            width, height = struct.unpack_from("<ii", buf, 18)
            if (width, height) != (3 * logical_width, -3 * logical_height):
                raise RuntimeError(f"unexpected screenshot dimensions {(width,height)}")
            offset = struct.unpack_from("<I", buf, 10)[0] + ((100*3)*width + 45*3)*4
            colors.append(buf[offset:offset+4].hex())
        return client["exit_code"] == 0 and not client["fault"] and "0000ffff" in colors and colors[-1] == "00ff00ff", colors
