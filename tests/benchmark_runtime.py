"""Repeat a real ARM64 loop with and without per-instruction diagnostics."""
import hashlib
import json
from pathlib import Path
import platform
import statistics
import time

from runtime.engine import Runtime


def benchmark(project):
    ipa = project / "app" / "apps" / "ProbeCounter.ipa"
    iterations, seed = 5000, 7
    value = seed
    for _ in range(iterations):
        value = (value * 1664525 + 1013904223) & ((1 << 64) - 1)
    expected = value if value < 1 << 63 else value - (1 << 64)
    runtimes = {"fast": Runtime(ipa), "trace": Runtime(ipa, trace=True)}
    samples = {mode: [] for mode in runtimes}
    for index in range(11):
        for mode, runtime in runtimes.items():
            before = runtime.bridge_callbacks
            started = time.perf_counter()
            actual = runtime.call(runtime.image.symbols["_ProbeLoop"], (iterations, seed))
            elapsed = time.perf_counter() - started
            assert actual == expected, (mode, actual, expected)
            assert runtime.bridge_callbacks == before, "Pure arithmetic unexpectedly entered a system API"
            if index >= 2:
                samples[mode].append(elapsed)
    medians = {mode: statistics.median(times) for mode, times in samples.items()}
    assert runtimes["fast"].report()["instructions"] is None
    assert runtimes["trace"].instructions > 0
    result = {
        "passed": True, "workload": "ProbeLoop(5000,7)", "iterations": iterations,
        "seed": seed, "result": expected, "warmup_calls_per_mode": 2,
        "ipa_sha256": hashlib.sha256(ipa.read_bytes()).hexdigest(),
        "binary_sha256": runtimes["fast"].binary_sha256,
        "python": platform.python_version(), "platform": platform.platform(),
        "samples_seconds": samples, "median_seconds": medians,
        "trace_to_fast_ratio": medians["trace"] / medians["fast"],
        "bridge_callbacks": {mode: runtime.bridge_callbacks for mode, runtime in runtimes.items()},
        "scope": "Single-thread integer-loop microbenchmark; includes call/watchdog overhead, excludes loading/UI/GPU. Not game FPS."
    }
    baseline = project / ".build" / "reports" / "baseline.json"
    if baseline.exists():
        previous = json.loads(baseline.read_text(encoding="utf-8"))
        comparable = all(previous.get(key) == result[key] for key in ("ipa_sha256", "workload", "result"))
        result["baseline_comparable"] = comparable
        if comparable:
            result["legacy_median_seconds"] = previous["median_seconds"]
            result["legacy_to_fast_ratio"] = previous["median_seconds"] / medians["fast"]
    return result


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = benchmark(project)
    output = project / ".build" / "reports" / "performance.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"PASS: fast {result['median_seconds']['fast'] * 1000:.3f} ms; "
          f"trace {result['median_seconds']['trace'] * 1000:.3f} ms; "
          f"ratio {result['trace_to_fast_ratio']:.1f}x; saved .build/reports/performance.json")
