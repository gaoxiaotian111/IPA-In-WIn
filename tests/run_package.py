"""Run any unmodified IPA offscreen for a fixed time and report where it got.

    python tests/run_package.py IPA TAG [--seconds 60] [--device NAME] [--refresh 120] [--capture START,COUNT,STEP] [-- runner options...]

The device state .build/compatibility/NAME is kept between runs (default: a new one per TAG).
Reports go to .build/reports/TAG.{log,json,csv,bmp}.
"""
import argparse
import csv
import json
import plistlib
import re
import statistics
import subprocess
import sys
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / ".build"


def bundle_identifier(ipa):
    with zipfile.ZipFile(ipa) as package:
        name, = [n for n in package.namelist() if re.fullmatch(r"Payload/[^/]+\.app/Info\.plist", n)]
        return plistlib.loads(package.read(name))["CFBundleIdentifier"]


def main():
    argv, extra = sys.argv[1:], []
    if "--" in argv:
        at = argv.index("--")
        argv, extra = argv[:at], argv[at + 1:]
    parser = argparse.ArgumentParser()
    parser.add_argument("ipa", type=Path)
    parser.add_argument("tag")
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--device")
    parser.add_argument("--orientation", default="landscape")
    parser.add_argument("--refresh", type=int, help="virtual screen rate, with the app's own limit removed")
    parser.add_argument("--capture", help="START,COUNT,STEP swap-chain readbacks")
    options = parser.parse_args(argv)
    report = BUILD / "reports" / options.tag
    for old in report.parent.glob(options.tag + "*"):
        if re.fullmatch(re.escape(options.tag) + r"(-\d+|-display)?\.(log|json|csv|bmp)", old.name):
            old.unlink()
    display = {"profile": "iphone13", "orientation": options.orientation}
    if options.refresh:
        display |= {"refresh_hz": options.refresh, "unlock_frame_rate": True}
    settings = report.with_name(options.tag + "-display.json")
    settings.write_text(json.dumps(display), encoding="utf8")
    command = [BUILD / "native/Release/ipa-runner.exe", BUILD / "native-guest/SceneHost.app", "--client-app", options.ipa,
               "--dyld-cache", BUILD / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", "--dyld-start",
               "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", BUILD / "native-guest/IPAShim.dylib",
               "--hidden-window", "--mute-audio", "--device-state", BUILD / "compatibility" / (options.device or options.tag),
               "--report", report.with_suffix(".json"), "--display-settings", settings, "--frame-timings", report.with_suffix(".csv"),
               "--exec-timeout-ms", options.seconds * 1000, "--fast-faults", "--host-cache", BUILD / "host-cache"]
    if options.capture:
        start, count, step = options.capture.split(",")
        command += ["--capture-frame", report.with_suffix(".bmp"), "--capture-frame-start", start,
                    "--capture-frame-count", count, "--capture-frame-step", step]
    command += [*extra, "--", bundle_identifier(options.ipa)]
    started = time.perf_counter()
    with report.with_suffix(".log").open("wb") as log:
        process = subprocess.Popen([str(item) for item in command], stdout=log, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW, cwd=ROOT)
        try:
            process.wait(timeout=options.seconds + 120)
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()
    print("exit", process.returncode, "after", round(time.perf_counter() - started, 1), "s")
    if report.with_suffix(".json").exists():
        client = json.loads(report.with_suffix(".json").read_text(encoding="utf8"))["client"]
        print("fault", client["fault"])
        print(client["backtrace"] or "", end="")
        print("frames", client["presented_frames"], "audio", client["audio_non_silent_frames"])
    if report.with_suffix(".csv").exists():
        rows = [r for r in csv.DictReader(report.with_suffix(".csv").open()) if r["source"] == "CAMetalLayer"]
        stamps = [int(r["dxgi_present_us"]) / 1e6 for r in rows if r["dxgi_present_us"]]
        if len(stamps) > 1:
            tail = [s for s in stamps if s > stamps[-1] - 10]
            gaps = [(b - a) * 1000 for a, b in zip(tail, tail[1:])]
            print(f"Metal frames {len(stamps)}, over the last 10 s {len(gaps) / max(1e-9, tail[-1] - tail[0]):.1f} fps,"
                  f" median {statistics.median(gaps):.2f} ms, draws {rows[-1]['draw_calls']}")


if __name__ == "__main__":
    main()
