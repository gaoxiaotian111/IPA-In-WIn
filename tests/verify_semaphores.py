"""SDK-built ARM64 counting semaphores and cooperative queue wakeups."""
import json
from pathlib import Path
import time

from runtime.engine import Runtime, RuntimeFailure


MASK = (1 << 64) - 1


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    runtimes = []
    checks = []
    runtime = Runtime(path)
    runtimes.append(runtime)
    runtime.start()

    def invoke(name, *args):
        address = runtime.loader.export(runtime.loader.main, "_ProbeSemaphore" + name)
        assert address, "Rebuild ProbeDynamic.ipa with semaphore_probe.c: " + name
        return runtime.call(address, args)

    def relative(delta):
        return invoke("Time", now, delta) & MASK

    def release(semaphore):
        invoke("Release", semaphore)

    def timed_wait(semaphore, deadline, minimum=0.01):
        started = time.monotonic()
        assert invoke("Wait", semaphore, deadline) != 0
        elapsed = time.monotonic() - started
        assert minimum <= elapsed < 1.0, elapsed
        return elapsed

    constants = runtime.loader.export(runtime.loader.main, "_ProbeSemaphoreConstants")
    assert constants, "Missing SDK dispatch-time constants"
    now, forever, wall_now = (runtime.read64(constants + index * 8) for index in range(3))
    assert (now, forever, wall_now) == (0, MASK, MASK - 1)
    durations = []
    try:
        assert invoke("Create", -1) == 0
        semaphore = invoke("Create", 2)
        assert semaphore > 2**32
        assert invoke("Wait", semaphore, now) == 0
        assert invoke("Wait", semaphore, now) == 0
        assert invoke("Wait", semaphore, now) != 0
        assert invoke("Signal", semaphore) == 0
        assert invoke("Wait", semaphore, now) == 0
        assert invoke("Wait", semaphore, now) != 0
        invoke("Retain", semaphore)
        release(semaphore)
        assert semaphore in runtime.dispatch_queues.semaphores.objects
        release(semaphore)
        assert semaphore not in runtime.dispatch_queues.semaphores.objects
        checks.append({"check": "negative creation returns NULL; initial permits, immediate waits, signaling and retain/release obey counting semantics", "passed": True})

        semaphore = invoke("Create", 0)
        durations.append(timed_wait(semaphore, relative(25_000_000)))
        assert invoke("Wait", semaphore, relative(-1_000_000_000)) != 0
        assert invoke("Signal", semaphore) == 0, "Timed-out waits must leave no stale waiter"
        assert invoke("Wait", semaphore, now) == 0
        assert invoke("Time", forever, 100) & MASK == forever
        shifted = invoke("Time", relative(1_000_000_000), -2_000_000_000) & MASK
        assert invoke("Wait", semaphore, shifted) != 0
        assert invoke("Signal", semaphore) == 0
        assert invoke("Wait", semaphore, shifted) == 0, "Available permit succeeds even with expired timeout"
        release(semaphore)
        checks.append({"check": "future monotonic waits actually expire; expired deadlines are immediate, time shifts compose and timeout does not consume later signals", "passed": True})

        semaphore = invoke("Create", 0)
        durations.append(timed_wait(semaphore, invoke("Wall", 0, 0, 25_000_000, 1) & MASK))
        durations.append(timed_wait(semaphore, invoke("Time", wall_now, 25_000_000) & MASK))
        stamp = time.time_ns() + 30_000_000
        durations.append(timed_wait(semaphore, invoke("Wall", stamp // 1_000_000_000, stamp % 1_000_000_000, 0, 0) & MASK))
        expired = invoke("Wall", 1, 0, 0, 0) & MASK
        assert invoke("Wait", semaphore, expired) != 0
        release(semaphore)
        checks.append({"check": "wall-clock waits accept explicit timespec, current wall time and DISPATCH_WALLTIME_NOW deadlines", "passed": True})

        for route in (0, 2):
            semaphore = invoke("Create", 0)
            before = invoke("Executions")
            queue = invoke("Enqueue", semaphore, route)
            assert invoke("Wait", semaphore, now) != 0
            assert invoke("Executions") == before, "NOW must not run queued callbacks"
            assert invoke("Wait", semaphore, forever) == 0
            assert invoke("Executions") == before + 1
            assert invoke("SignalResult") != 0, "A signal waking an actual waiter returns nonzero"
            assert not runtime.dispatch_queues.pending
            release(semaphore)
            invoke("Release", queue)
        assert invoke("DuplicateSignal") == 10100
        semaphore = invoke("Create", 0)
        invoke("EnqueueDelayed", semaphore)
        assert invoke("Wait", semaphore, relative(5_000_000)) != 0
        assert invoke("SignalResult") == 0, "A producer signaling after expiry must not wake the timed-out waiter"
        assert invoke("Wait", semaphore, now) == 0, "A late signal must remain available for a later wait"
        release(semaphore)
        assert not runtime.blocks.blocks and not runtime.blocks.byrefs
        checks.append({"check": "eligible serial/global producers wake actual waits; NOW never pumps work, and a second signal remains a separate permit", "passed": True})

        for route in (1, 3):
            semaphore = invoke("Create", 0)
            before = invoke("Executions")
            queue = invoke("Enqueue", semaphore, route)
            durations.append(timed_wait(semaphore, relative(20_000_000)))
            assert invoke("Executions") == before, "Current serial queue and target must not reenter"
            assert runtime.dispatch_queues.drain(time_budget=1) == 1
            assert invoke("SignalResult") == 0
            assert invoke("Wait", semaphore, now) == 0
            release(semaphore)
            invoke("Release", queue)
        semaphore = invoke("Create", 0)
        queue = invoke("Enqueue", semaphore, 0)
        runtime.dispatch_queues.set_suspended(queue, True)
        durations.append(timed_wait(semaphore, relative(20_000_000)))
        runtime.dispatch_queues.set_suspended(queue, False)
        assert invoke("Wait", semaphore, relative(50_000_000)) == 0
        release(semaphore)
        invoke("Release", queue)
        checks.append({"check": "waits respect main/target serial exclusion and suspended producers, which execute only after unblocking", "passed": True})

        failures = []
        for name, arguments, expected in (("Wait", (0, now), "Unknown"),
                                          ("Signal", (0,), "Unknown"),
                                          ("NestedSerial", (), "deadlock")):
            failed = Runtime(path)
            runtimes.append(failed)
            failed.start()
            address = failed.loader.export(failed.loader.main, "_ProbeSemaphore" + name)
            try:
                failed.call(address, arguments)
                raise AssertionError(name + " unexpectedly succeeded")
            except RuntimeFailure as exc:
                assert expected.lower() in str(exc).lower(), str(exc)
                failures.append(str(exc))
            assert not failed.dispatch_queues.active
            assert all(not value["waiters"] for value in failed.dispatch_queues.semaphores.objects.values())
        semaphore = invoke("Create", 0)
        try:
            invoke("Wait", semaphore, forever)
            raise AssertionError("Unfulfillable infinite wait silently succeeded")
        except RuntimeFailure as exc:
            assert "deadlock" in str(exc)
            failures.append(str(exc))
        assert invoke("Signal", semaphore) == 0
        assert invoke("Wait", semaphore, now) == 0
        release(semaphore)
        checks.append({"check": "unknown handles and unfulfillable infinite/same-serial waits fail explicitly and remove waiter state", "passed": True})

        semaphore = invoke("Create", 0)
        bridge = runtime.dispatch_queues.semaphores
        old_budget = bridge.WAIT_BUDGET_SECONDS
        bridge.WAIT_BUDGET_SECONDS = 0.025
        try:
            invoke("Wait", semaphore, relative(10_000_000_000))
            raise AssertionError("A wait past the runtime budget was reported as successful or timed out")
        except RuntimeFailure as exc:
            assert "budget" in str(exc)
        finally:
            bridge.WAIT_BUDGET_SECONDS = old_budget
        assert invoke("Signal", semaphore) == 0
        release(semaphore)
        assert not bridge.objects
        for symbol in ("_dispatch_semaphore_create", "_dispatch_semaphore_signal", "_dispatch_semaphore_wait",
                       "_dispatch_time", "_dispatch_walltime"):
            assert runtime.resolve_optional_import(symbol)
        checks.append({"check": "finite waits beyond the execution budget fail explicitly without fabricated timeout; implemented weak imports resolve", "passed": True})
        report = runtime.report()
    finally:
        for active in runtimes:
            active.close()
    return {"passed": True, "checks": checks, "finite_wait_seconds": durations,
            "failures": failures, "report": report, "gui": False, "computer_use": False,
            "scope": "counting semaphore permits and cooperative dispatch queues; no parallel guest threads",
            "wait_budget_seconds": 3.0}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "semaphores.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "semaphore checks; saved .build/reports/semaphores.json")
