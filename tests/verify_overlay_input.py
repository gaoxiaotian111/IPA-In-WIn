"""Exercise a moving UIKit control and a nested button over a Metal surface."""
import argparse
import ctypes
import csv
import json
import os
import re
import subprocess
import statistics
import struct
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

from verify_text_input import find_picture

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def panel_pixels(frame, width, height):
    # Sample the blurred and sharp strips, the menu control and the front window.
    with frame.open("rb") as stream:
        header = stream.read(54)
        if len(header) < 54:
            return None
        w, h = struct.unpack_from("<ii", header, 18)
        offset, = struct.unpack_from("<I", header, 10)
        if w <= 0 or h == 0 or frame.stat().st_size < offset + w * abs(h) * 4:
            return None
        # Startup can present a small drawable before the full window. The
        # alternating four-point stripes must resolve to at least one pixel.
        if 4 * w < width:
            return None

        def region(x, y, span=32):
            row = round(y * abs(h) / height)
            stream.seek(offset + 4 * ((row if h < 0 else h - 1 - row) * w + round(x * w / width)))
            data = stream.read(4 * round(span * w / width))
            red, green, blue = data[2::4], data[1::4], data[0::4]
            return statistics.pstdev(red), statistics.mean(red), statistics.mean(green), statistics.mean(blue)

        inside, outside = region(80, 180), region(16, 180)
        corner, control = region(64, 111, 12), region(88, 128, 12)
        background = None
        if outside[0] > 100 and inside[0] < 20 and corner[0] > 100:
            if outside[2] < 10 and inside[1] > inside[2] + 20:
                background = "changed"
            elif outside[2] > 100:
                background = "original"
        color = None
        if control[1] > 245 and control[2] < 10:
            color = "red"
        elif control[1] < 10 and control[2] > 245:
            color = "green"
        badge = region(195, 160, 10)
        marker = region(258, 218, 10)
        metal_left = region(282, 218, 4)
        metal = region(290, 218, 4)
        edge = region(2, 218, 4)
        return (background, color, badge[1] > 245 and badge[2] > 245 and badge[3] < 10,
                marker[1] < 10 and marker[2] > 245 and marker[3] > 245,
                metal_left[1] > 245 and metal_left[2] > 245 and metal_left[3] < 10 and
                metal[1] > 245 and metal[2] < 10 and metal[3] > 245,
                edge[1] > 245 and edge[2] < 10 and edge[3] > 245)


def run(directory, pixels, runner=None, shim=None, offset_window=False, landscape=False, live=False,
        *, scene=None, cache=None, sweeps=1, busy=False, hardware=False):
    if busy and pixels:
        raise ValueError("The input load test requires continuous frame timing")
    directory.mkdir(parents=True, exist_ok=True)
    build = ROOT / ".build"
    name = "NativeOverlayInputWindow" if offset_window else "NativeOverlayInput"
    if busy:
        live = True
        name += "Busy"
    if live:
        name += "Live"
    app = build_system_sample(name, "overlay_input.m",
                              *"-framework UIKit -framework CoreGraphics -framework QuartzCore -framework Metal -framework MetalKit -framework Foundation -fobjc-arc".split(),
                              *(["-DOFFSET_WINDOW"] if offset_window else []), *(["-DLIVE_OVERLAY"] if live else []),
                              *(["-DBUSY_INPUT"] if busy else []))
    settings = directory / "display.json"
    width, height = (1194, 834) if landscape else (390, 844)
    settings.write_text(json.dumps({"profile": "ipad" if landscape else "iphone13",
                                    "orientation": "landscape" if landscape else "portrait",
                                    "refresh_hz": 240 if live else 60, "unlock_frame_rate": live}))
    args = [runner or build / "native/Release/ipa-runner.exe", scene or build / "native-guest/SceneHost.app",
            "--client-app", app, "--dyld-cache", cache or build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
            "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
            "--shim", shim or build / "native-guest/IPAShim.dylib", "--hidden-window", "--mute-audio",
            "--display-settings", settings, "--frame-timings", directory / "frames.csv"]
    if pixels:
        args.extend(["--capture-frame", directory / "frame.bmp", "--capture-frame-count", "20"])
        if live:
            args.extend(["--capture-frame-step", "8"])
        if any(directory.glob("frame*.bmp")):
            raise ValueError("Pixel verification requires an output directory without previous frames")
    log = directory / "run.log"
    environment = os.environ.copy()
    if hardware:
        environment.pop("IPA_D3D12_WARP", None)
    else:
        environment["IPA_D3D12_WARP"] = "1"
    with tempfile.TemporaryDirectory() as tmp, log.open("wb") as stream:
        proc = subprocess.Popen([*args, "--device-state", tmp, "--", "dev.ipaworkbench.native."+name.lower()],
                                env=environment, stdout=stream, stderr=subprocess.STDOUT,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        deadline = time.monotonic() + 60

        def wait_for(marker):
            while time.monotonic() < deadline:
                data = log.read_text(encoding="utf8", errors="replace")
                if marker in data:
                    return data
                if proc.poll() is not None:
                    break
                time.sleep(0.025)
            raise RuntimeError(f"Missing {marker!r}. See {log}")

        checked_frames = {}

        def observe_pixels(background, color, edge_visible=False):
            markers_visible = offset_window and (color == "red" or background == "changed")
            state = (background, color, offset_window and color == "green", markers_visible,
                     live and markers_visible, edge_visible)
            while time.monotonic() < deadline:
                for frame in directory.glob("frame*.bmp"):
                    if frame in checked_frames:
                        continue
                    try:
                        observed = panel_pixels(frame, width, height)
                    except PermissionError:
                        continue  # write_frame retains an exclusive handle until the BMP is complete
                    if observed is not None:
                        checked_frames[frame] = observed
                if state in checked_frames.values():
                    matched = next(frame for frame, value in checked_frames.items() if value == state)
                    print(f"{matched.name}: backdrop={background} control={color} front-window={state[2]} "
                          f"marker={state[3]} metal-marker={state[4]} edge={state[5]}", flush=True)
                    return
                if proc.poll() is not None or len(checked_frames) == 20:
                    break
                time.sleep(0.025)
            raise RuntimeError(f"Missing rendered state {state}. See {directory}")

        try:
            wait_for(f"overlay ready {width}x{height}")
            user32, handle = find_picture(proc.pid, deadline)
            area = wintypes.RECT()
            hwnd = wintypes.HWND(handle)
            user32.GetClientRect(hwnd, ctypes.byref(area))

            def post(msg, x, y):
                pos = round(y * area.bottom / height) << 16 | round(x * area.right / width)
                if not user32.PostMessageW(hwnd, msg, int(msg != 0x202), pos):
                    raise ctypes.WinError(ctypes.get_last_error())

            def click(x, y, duration=0.08):
                post(0x201, x, y)
                if duration:
                    time.sleep(duration)
                post(0x202, x, y)

            if not pixels:
                time.sleep(0.4)
            x = 50
            if not pixels:
                post(0x201, x, 80)
                if busy:
                    wait_for("drag began before main thread load")
                    # Distinct moves posted while the guest cannot drain its HID source.
                    # The later sweep never reaches this first excursion.
                    for burst_x in (100, 150, 220, 150, 100, 50):
                        post(0x200, burst_x, 80)
                        time.sleep(0.004)
                else:
                    time.sleep(0.1)
                start = time.perf_counter_ns()//1000
                for sweep in range(sweeps):
                    for step in range(240):
                        x = (169-step//2) if sweep%2 else (51+step//2)
                        post(0x200, x, 80)
                        time.sleep(1/60)
                end = time.perf_counter_ns()//1000
                time.sleep(0.15)
                post(0x202, x, 80)
                data = wait_for("drag moves=")
                drag = re.search(r"drag moves=(\d+).*center=([\d.]+),([\d.]+)", data)
                if not drag or int(drag[1])<2 or abs(float(drag[2])-x)>1 or abs(float(drag[3])-80)>1:
                    raise RuntimeError("Drag did not deliver the final contact to the moving control")
                print(drag[0], flush=True)
            click(x, 80)
            wait_for("panel expanded")
            if pixels:
                observe_pixels("original", "red")
            else:
                time.sleep(0.6)
            taps = (0, 0.008, 0, 0.020, 0) if busy else (0.08,)
            for number, duration in enumerate(taps, 1):
                click(94, 128, duration)
                wait_for(f"Metal control toggled {number}\n")
            if pixels:
                observe_pixels("original", "green", edge_visible=live and offset_window)
                if live and offset_window:
                    click(94, 128)
                    wait_for("Metal control toggled 2\n")
                    observe_pixels("original", "green")
            if busy and offset_window:
                post(0x201, 188, 190)
                wait_for("geometry window translated")
                for phase, x, y, message in (("translated", 206, 202, 0x200),
                                              ("moved", 208, 205, 0x200),
                                              ("ended", 210, 207, 0x202)):
                    post(message, x, y)
                    marker = f"geometry {phase} "
                    data_geometry = wait_for(marker)
                    position = re.search(re.escape(marker) + r"([-\d.]+) ([-\d.]+)", data_geometry)
                    if not position or abs(float(position[1])-x)>1.5 or abs(float(position[2])-y)>1.5:
                        raise RuntimeError(f"Contact missed {(x, y)} after window transform. See {log}")
                    if phase == "translated":
                        wait_for("geometry windows rotated")
                wait_for("geometry restored")
            click(164, 160)
            deadline = min(deadline, time.monotonic()+8)
            wait_for("nested control changed")
            if pixels:
                observe_pixels("changed", "green")
            if proc.wait(timeout=10):
                raise RuntimeError("Guest failed after changing control")
            if busy:
                excursion = re.search(r"drag furthest=([\d.]+)", data)
                if not excursion or abs(float(excursion[1])-220)>1:
                    raise RuntimeError(f"Guest lost the 220-point excursion during load. See {log}")
                if log.read_text(encoding="utf8", errors="replace").count("Metal control toggled ") != len(taps):
                    raise RuntimeError("Unexpected number of menu activations")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    if not pixels:
        with (directory / "frames.csv").open() as frames:
            submissions = [r for r in csv.DictReader(frames) if start <= int(r["dxgi_present_us"]) <= end]
        times = [int(r["dxgi_present_us"]) for r in submissions]
        gaps = [b-a for a,b in zip(times,times[1:])]
        if not gaps:
            raise RuntimeError("No presentation during drag")
        gaps += [times[0]-start,end-times[-1]]
        observed = {"presentations": len(times), "duration_ms": (end-start)/1000,
                    "p95_gap_ms": sorted(gaps)[int(0.95*(len(gaps)-1))]/1000,
                    "max_gap_ms": max(gaps)/1000, "over100ms": sum(g>100000 for g in gaps)}
        (directory/"drag.json").write_text(json.dumps(observed,indent=2))
        print(observed)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    parser.add_argument("--pixels", action="store_true")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--shim", type=Path)
    parser.add_argument("--offset-window", action="store_true")
    parser.add_argument("--landscape", action="store_true")
    parser.add_argument("--live", action="store_true")
    parser.add_argument("--hardware", action="store_true", help="use the default graphics adapter for this hidden input test")
    parser.add_argument("--busy-input", action="store_true", help="two live surfaces, a blocked guest run loop and a short menu tap")
    parser.add_argument("--sweeps", type=int, choices=range(1,6), default=1)
    options = parser.parse_args()
    run(options.directory.resolve(), options.pixels, options.runner, options.shim, options.offset_window,
        options.landscape, options.live, sweeps=options.sweeps, busy=options.busy_input, hardware=options.hardware)
