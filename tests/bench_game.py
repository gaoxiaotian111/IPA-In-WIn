"""Play a fixed offline sequence in the unmodified 3.0.0 IPA and report startup, stalls and frame times.

    python tests/bench_game.py TAG [--runner NAME.exe] [--shim PATH] [--seconds 190] [--frame-changes] [-- runner options...]

Each run starts from a copy of the same device state, with a hidden window and
no focus changes. Mouse events are timed from the moment a stage (menu,
tutorial, arena) is recognised by its number of draw calls.
"""
import argparse
import csv
import ctypes
from ctypes import wintypes as w
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
IPA_SIZE = 178563612
# Seconds after the stage begins: a click (x, y), or a drag (x, y, end x, end y, hold seconds).
# Two privacy notices -> Offline -> Level 1 -> tutorial -> portal -> skill -> arena.
STAGES = [
    ("menu", lambda draws: draws >= 38, [(3, .5, .80), (5, .5, .80), (7.5, .798, .736), (10, .297, .857)]),
    ("tutorial", lambda draws: 5 <= draws <= 32, [
        (2, .125, .729, .215, .729, 1.5), (5.5, .52, .63, .74, .63, .25), (7.5, .51, .64, .74, .64, .3),
        (10, .53, .59, .76, .59, .4), (15, .125, .729, .214, .729, 2.0), (19.5, .65, .62, .74, .5, .3),
        (22, .125, .729, .149, .61, 1.7)]),
    ("arena", lambda draws: draws >= 48, [
        (5, .5, .825), (9, .5, .825), (11, .13, .73, .22, .69, 2.0), (16, .65, .62, .79, .56, 1.0), (19, .5, .825),
        (22, .13, .73, .12, .53, 2), (28, .65, .62, .72, .78, 1.1), (33, .5, .825)]),
]
SCENE_CHANGE_THRESHOLD = 0.05


def window_of(pid):
    api = ctypes.WinDLL("user32", use_last_error=True)
    callback = ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
    api.EnumWindows.argtypes = [callback, w.LPARAM]
    api.GetWindowThreadProcessId.argtypes = [w.HWND, ctypes.POINTER(w.DWORD)]
    api.GetClassNameW.argtypes = [w.HWND, w.LPWSTR, ctypes.c_int]
    api.GetClientRect.argtypes = [w.HWND, ctypes.POINTER(w.RECT)]
    api.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
    found = []

    @callback
    def visit(handle, _):
        owner, name = w.DWORD(), ctypes.create_unicode_buffer(96)
        api.GetWindowThreadProcessId(handle, ctypes.byref(owner))
        api.GetClassNameW(handle, name, len(name))
        if owner.value == pid and name.value == "IPAWorkbench.NativeFrame":
            found.append(handle)
        return True

    api.EnumWindows(visit, 0)
    api.GetWindow.argtypes, api.GetWindow.restype = [w.HWND, w.UINT], w.HWND
    return api, api.GetWindow(found[0], 5) if found else None  # GW_CHILD, the picture below the title bar


def play(process, timings, deadline):
    """Deliver the scripted mouse events through the runner's own hidden window."""
    api = handle = None
    offset = 0

    def wait_for(condition):
        """Ten consecutive Metal frames whose draw count satisfies the condition."""
        nonlocal offset
        run = 0
        while process.poll() is None and time.monotonic() < deadline:
            if timings.exists():
                with timings.open("rb") as stream:
                    stream.seek(offset)
                    data = stream.read()
                complete = data.rfind(b"\n") + 1
                offset += complete
                for line in data[:complete].decode().splitlines():
                    fields = line.split(",")
                    if fields[0] == "frame" or fields[1] != "CAMetalLayer":
                        continue
                    run = run + 1 if condition(int(fields[9])) else 0
                    if run == 10:
                        return int(fields[0])
            time.sleep(.01)
        return None

    starts = {}
    movement_holds = []
    for name, condition, events in STAGES:
        starts[name] = wait_for(condition)
        if starts[name] is None:
            break
        print("stage", name, "at frame", starts[name], flush=True)
        if handle is None:
            api, handle = window_of(process.pid)
            if handle is None:
                raise RuntimeError("runner window not found")
        begin = time.monotonic()
        for at, x, y, *drag in events:
            while time.monotonic() < begin + at and process.poll() is None:
                time.sleep(.005)
            if process.poll() is not None:
                return starts, movement_holds
            rect = w.RECT()
            api.GetClientRect(handle, ctypes.byref(rect))

            def send(message, key, px, py):
                return api.PostMessageW(handle, message, key, int(rect.right * px) | (int(rect.bottom * py) << 16))

            pressed = send(0x201, 1, x, y)
            if drag:
                end_x, end_y, hold = drag
                time.sleep(.12)
                for step in range(1, 9):
                    moved = send(0x200, 1, x + (end_x - x) * step / 8, y + (end_y - y) * step / 8)
                    if step < 8:
                        time.sleep(.04)
                hold_start = time.perf_counter()
                time.sleep(hold + .04)
                hold_end = time.perf_counter()
                released = send(0x202, 0, end_x, end_y)
                # Left-hand joystick drags in this script move the player. Right-hand drags aim.
                if pressed and moved and released and x < .25:
                    movement_holds.append((name, hold_start, hold_end))
            else:
                time.sleep(.2)
                send(0x202, 0, x, y)
    return starts, movement_holds


def summarize(path, started, starts, movement_holds=()):
    with path.open() as stream:
        rows = list(csv.DictReader(stream))
    stamps = [int(row["dxgi_present_us"]) / 1e6 - started for row in rows]
    metal = [i for i, row in enumerate(rows) if row["source"] == "CAMetalLayer"]
    gaps = [(b - a) * 1000 for a, b in zip(stamps, stamps[1:])]
    out = {"frames": len(rows), "first_frame_s": round(stamps[0], 2),
           "first_metal_frame_s": round(stamps[metal[0]], 2) if metal else None}

    def window(name, begin, seconds_from, seconds_to):
        if begin is None:
            return
        low, high = stamps[begin - 1] + seconds_from, stamps[begin - 1] + seconds_to
        indices = [i for i in range(begin, len(gaps)) if low <= stamps[i] < high]
        part = sorted(gaps[i] for i in indices)
        if len(part) < 20:
            return
        out[name] = {"frames": len(part), "fps": round(1000 / statistics.mean(part), 1), "median_ms": round(statistics.median(part), 1),
                     "p95_ms": round(part[int(.95 * len(part))], 1), "p99_ms": round(part[int(.99 * len(part))], 1),
                     "max_ms": round(part[-1], 1)}
        for key in ("schedule_us", "complete_us", "resources_us", "host_work_us", "compile_us", "draw_calls", "upload_bytes"):
            out[name][key] = round(statistics.mean(int(rows[i][key]) for i in indices))

    if starts.get("menu"):
        out["menu_at_s"] = round(stamps[starts["menu"] - 1], 2)
    window("menu", starts.get("menu"), 0, 8)
    window("tutorial", starts.get("tutorial"), 2, 22)
    window("arena", starts.get("arena"), 6, 45)
    scene_movement = []
    for stage, hold_start, hold_end in movement_holds:
        # Allow one direction event to reach the game. The input and presentation
        # timestamps share the Windows performance counter clock.
        low, high = hold_start + 0.1 - started, hold_end - started
        samples = [(stamp, float(rows[i].get("changed", -1))) for i, stamp in enumerate(stamps)
                   if low <= stamp < high and rows[i]["source"] == "CAMetalLayer"]
        if len(samples) < 2 or any(changed < 0 for _, changed in samples):
            continue
        changes = [stamp for stamp, changed in samples if changed >= SCENE_CHANGE_THRESHOLD]
        intervals = [(b - a) * 1000 for a, b in zip(changes, changes[1:])]
        scene_movement.append({"stage": stage, "from_s": round(low, 3), "to_s": round(high, 3),
                               "presented_frames": len(samples), "scene_changes": len(changes),
                               "presented_fps": round(len(samples) / (high - low), 1),
                               "scene_changes_per_s": round(len(changes) / (high - low), 1),
                               "median_change_interval_ms": round(statistics.median(intervals), 1) if intervals else None})
    if scene_movement:
        out["scene_change_threshold"] = SCENE_CHANGE_THRESHOLD
        out["movement_holds"] = scene_movement
    first = starts.get("menu") or 40
    stalls = [(round(gap), index + 2) for index, gap in enumerate(gaps) if index >= first and gap >= 50]
    out["stalls_over_50ms_from_menu"] = len(stalls)
    out["stall_seconds"] = round(sum(ms for ms, _ in stalls) / 1000, 2)
    out["worst_stalls_ms_at_frame"] = sorted(stalls, reverse=True)[:12]
    out["shader_compile_s"] = round(sum(int(row["compile_us"]) for row in rows) / 1e6, 2)
    return out


def main():
    argv = sys.argv[1:]
    extra = []
    if "--" in argv:
        at = argv.index("--")
        argv, extra = argv[:at], argv[at + 1:]
    parser = argparse.ArgumentParser()
    parser.add_argument("tag")
    parser.add_argument("--runner", default="ipa-runner.exe")
    parser.add_argument("--shim", default=".build/native-guest/IPAShim.dylib")
    parser.add_argument("--seconds", type=int, default=190)
    parser.add_argument("--refresh", type=int, help="virtual screen rate, with the app's own limit removed")
    parser.add_argument("--capture", help="START,COUNT,STEP swap-chain readbacks")
    parser.add_argument("--frame-changes", action="store_true", help="sample visible scene changes during joystick holds")
    options = parser.parse_args(argv)
    build = ROOT / ".build"
    report = build / "reports" / options.tag
    if report.with_suffix(".csv").exists():
        raise SystemExit("use a fresh tag")
    ipa, = [p for p in (Path.home() / "Downloads").glob("*-3.0.0.ipa") if p.stat().st_size == IPA_SIZE]
    with tempfile.TemporaryDirectory(prefix="ipa-bench-") as folder:
        display = {"profile": "iphone13", "orientation": "landscape"}
        if options.refresh:
            display |= {"refresh_hz": options.refresh, "unlock_frame_rate": True}
        settings = Path(folder) / "display.json"
        settings.write_text(json.dumps(display), encoding="utf8")
        device = Path(folder) / "device"
        shutil.copytree(build / "compatibility/arrow-compute-device", device)
        command = [build / "native/Release" / options.runner, build / "native-guest/SceneHost.app", "--client-app", ipa,
                   "--dyld-cache", build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", "--dyld-start",
                   "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", ROOT / options.shim,
                   "--hidden-window", "--device-state", device, "--report", report.with_suffix(".json"),
                   "--display-settings", settings,
                   "--frame-timings", report.with_suffix(".csv"), "--exec-timeout-ms", str(options.seconds * 1000)]
        if options.capture:
            start, count, step = options.capture.split(",")
            command += ["--capture-frame", report.with_suffix(".bmp"), "--capture-frame-start", start,
                        "--capture-frame-count", count, "--capture-frame-step", step]
        command += ["--fast-faults", "--host-cache", build / "host-cache"]
        if options.frame_changes:
            command.append("--frame-changes")
        command += [*extra, "--", "com.cmplay.arrow.io"]
        with report.with_suffix(".log").open("wb") as log:
            started = time.perf_counter()  # QueryPerformanceCounter, as in the CSV
            process = subprocess.Popen([str(item) for item in command], stdout=log, stderr=subprocess.STDOUT,
                                       creationflags=subprocess.CREATE_NO_WINDOW, cwd=ROOT)
            deadline = time.monotonic() + options.seconds + 60
            try:
                starts, movement_holds = play(process, report.with_suffix(".csv"), deadline)
                process.wait(timeout=max(1, deadline - time.monotonic()))
            finally:
                if process.poll() is None:
                    process.kill()
                process.wait()
    result = summarize(report.with_suffix(".csv"), started, starts, movement_holds)
    if report.with_suffix(".json").exists():
        client = json.loads(report.with_suffix(".json").read_text(encoding="utf8"))["client"]
        result["exit_code"], result["fault"] = client["exit_code"], client["fault"]
    report.with_name(options.tag + "-summary.json").write_text(json.dumps(result, indent=1), encoding="utf8")
    for key, value in result.items():
        print(key, value)


if __name__ == "__main__":
    main()
