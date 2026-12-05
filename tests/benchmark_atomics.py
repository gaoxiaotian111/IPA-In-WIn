"""Measure a real ARM64 OSAtomic loop through native thunks and the bridge."""
import hashlib
import json
from pathlib import Path
import platform
import statistics
import time

from verify_atomics import create_runtime, invoke


def benchmark(project):
    apps = project / "app" / "apps"
    runtimes = {"native": create_runtime(apps), "bridge": create_runtime(apps, False)}
    pointers = {name: runtime.allocate(8) for name, runtime in runtimes.items()}
    iterations, warmup, measured = 1000, 2, 9
    expected = iterations * (iterations + 1) // 2
    samples, callbacks = {name: [] for name in runtimes}, {name: [] for name in runtimes}
    try:
        for index in range(warmup + measured):
            for name in (runtimes if index % 2 == 0 else reversed(runtimes)):
                runtime = runtimes[name]
                pointer = pointers[name]
                runtime.uc.mem_write(pointer, bytes(8))
                before = runtime.bridge_callbacks
                started = time.perf_counter()
                result = invoke(runtime, "Loop", iterations, pointer)
                elapsed = time.perf_counter() - started
                assert result == expected and runtime.read64(pointer) == iterations
                count = runtime.bridge_callbacks - before
                assert count == (0 if name == "native" else iterations)
                if index >= warmup:
                    samples[name].append(elapsed)
                    callbacks[name].append(count)
        medians = {name: statistics.median(values) for name, values in samples.items()}
        return {"passed": True, "workload": "ProbeAtomicLoop(1000, counter=0)", "iterations": iterations,
                "expected_checksum": expected, "warmup": warmup, "samples_seconds": samples,
                "median_seconds": medians, "bridge_callbacks_per_sample": callbacks,
                "bridge_to_native_ratio": medians["bridge"] / medians["native"],
                "ipa_sha256": hashlib.sha256((apps / "ProbeDynamic.ipa").read_bytes()).hexdigest(),
                "python": platform.python_version(), "platform": platform.platform(),
                "scope": "Single guest CPU, real imported OSAtomic loop; includes call/watchdog overhead. Not game FPS or parallel-thread throughput."}
    finally:
        for runtime in runtimes.values():
            runtime.close()


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = benchmark(project)
    output = project / ".build" / "reports" / "atomic-performance.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"PASS: native {result['median_seconds']['native'] * 1000:.3f} ms; "
          f"bridge {result['median_seconds']['bridge'] * 1000:.3f} ms; "
          f"ratio {result['bridge_to_native_ratio']:.1f}x; saved .build/reports/atomic-performance.json")
