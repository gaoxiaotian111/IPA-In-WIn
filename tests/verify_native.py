"""Verifies the native runner (native/, .build/native/Release/ipa-runner.exe)
against the guest apps from scripts/build_native_samples.py.

Checks, for both the classic dyld_info and the chained-fixup builds:
  hello      exact stdout, exit code 7, initializer order, embedded framework
  threads    8 guest threads, exclusive-monitor atomics / CAS / mutex totals exact
  lse        ARMv8.1 LSE build (LDADD/CASAL, host-executed atomics) totals exact
  probes     ProbeLoop results equal a Python reference; host-call round trips
  faults     null read, missing symbol and brk give named, explicit faults
Optionally (--game PATH) loads a real IPA with --load-only and records the
per-image fixup statistics.
Report: .build/reports/native.json
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RUNNER = ROOT / ".build" / "native" / "Release" / "ipa-runner.exe"
TESTS = ROOT / ".build" / "native-tests"
REPORTS = ROOT / ".build" / "reports"
MASK = (1 << 64) - 1

HELLO_STDOUT = (
    "hello from arm64 guest: argc=1 exe=NativeHello\n"
    "initializers: count=2 order=1,2 framework_ready=1\n"
    "heap ok len=7\n"
    "realloc kept=heap ok\n"
    "fmt:   -42|ab   |beef|123456789012345|3.142|Z|%\n"
    "harmonic10=2.928968\n"
    "framework add=42 mul=4.50\n"
    "atexit ran\n"
)


def probe_loop(count: int, seed: int) -> int:
    state = seed
    for _ in range(count):
        state = (state * 1664525 + 1013904223) & MASK
    return state


def probe_loop_register(count: int, seed: int) -> int:
    state = seed
    for index in range(count):
        state = (state * 6364136223846793005 + index) & MASK
        state ^= state >> 29
    return state


def runner(app: Path, *args: str, timeout: float = 120) -> dict:
    started = time.perf_counter()
    # verify_native_dyld also invokes this suite. Each runner must read its own
    # report when both entry points are active at the same time.
    with tempfile.TemporaryDirectory(dir=REPORTS) as directory:
        report = Path(directory) / "report.json"
        proc = subprocess.run([str(RUNNER), str(app), "--report", str(report), *args], capture_output=True,
                              timeout=timeout, encoding="utf-8", errors="replace")
        elapsed = time.perf_counter() - started
        data = json.loads(report.read_text(encoding="utf-8"))
        report.replace(REPORTS / "native-last-run.json")
    data["_exit"] = proc.returncode
    data["_stdout"] = proc.stdout
    data["_stderr"] = proc.stderr
    data["_wall_ms"] = elapsed * 1000
    return data


def check(results: list, name: str, ok: bool, detail) -> None:
    results.append({"name": name, "passed": bool(ok), "detail": detail})
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f": {detail}"))


def verify_variant(variant: str, results: list) -> None:
    base = TESTS / variant
    hello = base / "NativeHello.app"

    r = runner(hello)
    check(results, f"{variant}/hello-output", r["_stdout"].replace("\r\n", "\n") == HELLO_STDOUT and r["_exit"] == 7,
          {"exit": r["_exit"], "stdout": r["_stdout"], "stderr": r["_stderr"][-2000:]})
    images = r.get("images", [])
    check(results, f"{variant}/hello-images", len(images) == 2 and all(i["state"] == "fixed" for i in images)
          and all(i["chained"] == (variant == "chained") for i in images),
          images)

    r = runner(base / "NativeThreads.app")
    check(results, f"{variant}/threads-exact", r["_exit"] == 0 and "threads ok" in r["_stdout"],
          {"exit": r["_exit"], "stdout": r["_stdout"], "stderr": r["_stderr"][-2000:], "run_ms": r.get("run_ms")})

    for suffix, options in (("", ()), ("-fast-faults", ("--fast-faults",))):
        r = runner(base / "NativeThreadsLSE.app", *options)
        check(results, f"{variant}/lse-threads-exact{suffix}", r["_exit"] == 0 and "threads ok" in r["_stdout"],
              {"exit": r["_exit"], "stdout": r["_stdout"], "fault": r.get("result", {}).get("fault"),
               "run_ms": r.get("run_ms")})

    for symbol, args, expected in (
        ("ProbeLoop", (5000, 7), probe_loop(5000, 7)),
        ("ProbeLoopRegister", (1000000, 7), probe_loop_register(1000000, 7)),
        ("ProbeHostCalls", (100000,), 4242 * 100000),
    ):
        r = runner(hello, "--no-init", "--call", symbol, *map(str, args), "--repeat", "11")
        call = r.get("result", {}).get("call", {})
        check(results, f"{variant}/call-{symbol}", r["_exit"] == 0 and call.get("result") == expected,
              {"expected": expected, "call": call, "stderr": r["_stderr"][-1000:]})

    for symbol, needle in (("ProbeNullRead", "read fault at 0x10"),
                           ("ProbeMissingSymbol", "missing symbol _CFRelease"),
                           ("ProbeTrap", "brk #0x1")):
        r = runner(hello, "--no-init", "--call", symbol)
        fault = r.get("result", {}).get("fault", {})
        check(results, f"{variant}/fault-{symbol}", r["_exit"] == 134 and needle in fault.get("what", ""), fault)


def main() -> int:
    global RUNNER
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, default=RUNNER)
    parser.add_argument("--game", type=Path, help="real IPA to load with --load-only")
    args = parser.parse_args()
    RUNNER = args.runner.resolve()
    if not RUNNER.exists():
        print(f"missing {RUNNER}; run scripts/build_native.ps1", file=sys.stderr)
        return 2
    REPORTS.mkdir(parents=True, exist_ok=True)
    results: list = []
    for variant in ("legacy", "chained"):
        verify_variant(variant, results)
    if sys.platform == "win32":
        probe = subprocess.run([str(RUNNER.with_name("d3d12-surface-probe.exe"))], capture_output=True,
                               text=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW)
        check(results, "d3d12-offscreen-clear-present-and-rgba-upload", probe.returncode == 0 and
              "clear RGBA 255 0 255 255, upload 91/91 pixels, 2 DXGI presents" in probe.stdout,
              {"stdout": probe.stdout, "stderr": probe.stderr, "exit": probe.returncode})
        check(results, "d3d12-pvrtc-eight-formats-decoded-pixels", probe.returncode == 0 and
              "1024 GPU texels verified" in probe.stdout,
              {"stdout": probe.stdout, "stderr": probe.stderr, "exit": probe.returncode})
        sys.path.insert(0, str(ROOT / "scripts"))
        from compile_native_msl import find_dxc, has_dxil
        from msl_to_hlsl import translate, Unsupported
        hlsl, meta = translate((ROOT / "samples/native/shader_probe.metal").read_bytes())
        with tempfile.TemporaryDirectory(dir=REPORTS) as directory:
            src, binary = (Path(directory) / name for name in ("probe.hlsl", "probe.dxil"))
            src.write_text(hlsl, encoding="utf-8")
            compiled = subprocess.run([find_dxc(), "-HV", "2021", "-enable-16bit-types", "-Ges",
                                       "-E", meta["entry"], "-T", meta["profile"], "-Fo", binary, src],
                                      capture_output=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW)
            check(results, "metal-source-array-texture-and-buffer-layout",
                  compiled.returncode == 0 and has_dxil(binary.read_bytes()) and
                  "Load<float3>(16)" in hlsl and "Load<uint>(32)" in hlsl and
                  meta["resources"] == [["buffer", 1, "t", 1, "settings"], ["texture", 2, "t", 0, "image"],
                                        ["sampler", 3, "s", 0, "filtering"]],
                  {"stage": meta["profile"], "diagnostic": compiled.stderr.decode(errors="replace")})
        rejection = ""
        try:
            translate(b"MTLB")
        except Unsupported as exc:
            rejection = str(exc)
        check(results, "precompiled-metallib-explicit-error", rejection == "precompiled .metallib is unsupported",
              {"diagnostic": rejection})
    perf = {}
    for item in results:
        call = item["detail"].get("call") if isinstance(item["detail"], dict) else None
        if call:
            perf[item["name"]] = {"median_ms": call.get("median_ms"), "min_ms": call.get("min_ms")}
    game = None
    if args.game:
        r = runner(args.game, "--load-only", timeout=600)
        game = {"exit": r["_exit"], "load_ms": r.get("load_ms"), "images": r.get("images"),
                "missing_symbol_count": r.get("missing_symbol_count"), "result": r.get("result")}
        check(results, "game-load-only", r["_exit"] == 0 and all(i["state"] == "fixed" for i in r.get("images", [])),
              {"exit": r["_exit"], "stderr": r["_stderr"][-2000:]})
    passed = all(i["passed"] for i in results)
    report = {"passed": passed, "runner": str(RUNNER), "checks": results, "performance": perf, "game": game,
              "note": "Micro-benchmarks of the JIT core; not a game frame rate."}
    (REPORTS / "native.json").write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"{sum(i['passed'] for i in results)}/{len(results)} checks passed -> .build/reports/native.json")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
