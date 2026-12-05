"""Real ARM64 NSOperationQueue blocks on the shared cooperative executor."""
import json
import os
from pathlib import Path
import tempfile
import time

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtCore import QThread, Signal, Slot, Qt
from PySide6.QtWidgets import QApplication

from player import RuntimeWorker
from runtime.engine import Runtime, RuntimeFailure
from settings import DisplaySettings


def invoke(runtime, name):
    address = runtime.loader.export(runtime.loader.main, "_ProbeOperations" + name)
    assert address, name
    return runtime.call(address)


def exercise(path, trace=False):
    runtime = Runtime(path, trace=trace)
    runtime.start()
    assert invoke(runtime, "Setup") == 7
    assert invoke(runtime, "Count") == 0
    assert invoke(runtime, "IsMain") == 1
    invoke(runtime, "Enqueue")
    assert invoke(runtime, "State") == 0
    assert invoke(runtime, "Count") == 3
    assert runtime.dispatch_queues.drain(limit=2, time_budget=1) == 2
    assert invoke(runtime, "State") == 12
    assert invoke(runtime, "Count") == 1
    assert runtime.dispatch_queues.drain(limit=2, time_budget=1) == 1
    result = {"state": invoke(runtime, "State"), "capture": invoke(runtime, "Capture"),
              "current_matched": invoke(runtime, "CurrentMatched"), "count": invoke(runtime, "Count")}
    assert result == {"state": 123, "capture": 16, "current_matched": 1, "count": 0}, result
    assert not runtime.blocks.blocks and not runtime.blocks.byrefs
    invoke(runtime, "EnqueueMain")
    assert invoke(runtime, "State") == 123
    assert runtime.dispatch_queues.drain(time_budget=1) == 1
    assert invoke(runtime, "State") == 77 and invoke(runtime, "CurrentMatched") == 1
    return runtime, result


class SuspendedWorker(RuntimeWorker):
    requested = Signal(str)
    inspected = Signal(str, dict)
    shutdown_requested = Signal()

    def __init__(self, *args):
        super().__init__(*args)
        self.requested.connect(self.inspect, Qt.ConnectionType.QueuedConnection)
        self.shutdown_requested.connect(self.shutdown, Qt.ConnectionType.QueuedConnection)

    @Slot(str)
    def inspect(self, action):
        try:
            if action == "Enqueue":
                invoke(self.runtime, "Setup")
                invoke(self.runtime, "Suspend")
                invoke(self.runtime, "Enqueue")
            elif action == "Resume":
                invoke(self.runtime, "Resume")
            self.inspected.emit(action, {"batches": self.pump_batches, "count": invoke(self.runtime, "Count"),
                                         "state": invoke(self.runtime, "State"), "ready": self.runtime.dispatch_queues.has_ready()})
        except Exception as exc:
            self.record_error(exc)


def wait_for(predicate, seconds=8):
    deadline = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < deadline, "Operation worker deadline exceeded"
        QApplication.processEvents()
        time.sleep(0.005)


def check_offscreen_suspension(path):
    application = QApplication.instance() or QApplication([])
    application.setQuitOnLastWindowClosed(False)
    results, scenes, errors = [], [], []
    with tempfile.TemporaryDirectory() as folder:
        worker = SuspendedWorker(path, Path(folder), False, DisplaySettings())
        thread = QThread()
        worker.moveToThread(thread)
        thread.started.connect(worker.start)
        worker.changed.connect(lambda scene, report: scenes.append(scene))
        worker.failed.connect(lambda error, report: errors.append(error))
        worker.inspected.connect(lambda action, result: results.append((action, result)))
        thread.finished.connect(worker.deleteLater)
        thread.start()
        try:
            wait_for(lambda: scenes or errors)
            assert not errors, errors
            worker.requested.emit("Enqueue")
            wait_for(lambda: any(action == "Enqueue" for action, _ in results) or errors)
            assert not errors, errors
            first = next(result for action, result in results if action == "Enqueue")
            assert first["count"] == 3 and first["state"] == 0 and not first["ready"]
            until = time.monotonic() + 0.12
            while time.monotonic() < until:
                QApplication.processEvents()
                time.sleep(0.005)
            worker.requested.emit("Idle")
            wait_for(lambda: any(action == "Idle" for action, _ in results) or errors)
            assert not errors, errors
            idle = next(result for action, result in results if action == "Idle")
            assert idle == first, (first, idle)
            worker.requested.emit("Resume")
            wait_for(lambda: any(action == "Resume" for action, _ in results) or errors)
            worker.requested.emit("Finished")
            wait_for(lambda: any(action == "Finished" for action, _ in results) or errors)
            assert not errors, errors
            done = next(result for action, result in results if action == "Finished")
            assert done["state"] == 123 and done["count"] == 0 and done["batches"] > idle["batches"], done
            return {"suspended": idle, "resumed": done}
        finally:
            worker.shutdown_requested.emit()
            assert thread.wait(5000), "Operation worker failed to shut down"
            QApplication.processEvents()


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    runtime, result = exercise(path)
    _, traced = exercise(path, trace=True)
    assert result == traced
    checks = [
        {"check": "name, concurrency limit and underlyingQueue round-trip through real Objective-C calls", "passed": True},
        {"check": "queued ARM64 blocks execute FIFO, preserve byref captures, expose currentQueue and release ownership", "passed": True},
        {"check": "mainQueue jobs execute asynchronously and fast/trace results agree", "passed": True},
    ]
    for trace in (False, True):
        suspended = Runtime(path, trace=trace)
        suspended.start()
        invoke(suspended, "Setup")
        wakes = []
        suspended.dispatch_queues.on_pending = lambda: wakes.append(True)
        invoke(suspended, "Suspend")
        assert invoke(suspended, "Suspended") == 1
        invoke(suspended, "Enqueue")
        assert suspended.dispatch_queues.drain(time_budget=1) == 0 and not wakes
        assert invoke(suspended, "Count") == 3 and invoke(suspended, "State") == 0
        invoke(suspended, "Resume")
        assert invoke(suspended, "Suspended") == 0 and len(wakes) == 1
        assert suspended.dispatch_queues.drain(limit=4, time_budget=1) == 3
        assert invoke(suspended, "State") == 123 and invoke(suspended, "Count") == 0
        invoke(suspended, "Setup")
        invoke(suspended, "ZeroLimit")
        invoke(suspended, "Enqueue")
        assert suspended.dispatch_queues.drain(time_budget=1) == 0
        invoke(suspended, "RestoreLimit")
        assert suspended.dispatch_queues.drain(limit=4, time_budget=1) == 3
        # Suspending an underlying target must also hold its child queue work.
        operation = next(value for value in reversed(suspended.operations.queues.values()) if not value["main"])
        suspended.dispatch_queues.set_suspended(operation["underlying"], True)
        invoke(suspended, "Enqueue")
        assert suspended.dispatch_queues.drain(time_budget=1) == 0
        suspended.dispatch_queues.set_suspended(operation["underlying"], False)
        assert suspended.dispatch_queues.drain(limit=4, time_budget=1) == 3
    checks.append({"check": "suspension, zero concurrency and paused targets retain every operation until resumed in fast/trace modes", "passed": True})
    bypass = Runtime(path)
    bypass.start()
    invoke(bypass, "Setup")
    invoke(bypass, "Suspend")
    invoke(bypass, "Enqueue")
    invoke(bypass, "EnqueueMain")
    assert bypass.dispatch_queues.drain(limit=4, time_budget=1) == 1
    assert invoke(bypass, "State") == 77 and invoke(bypass, "Count") == 3
    invoke(bypass, "Resume")
    assert bypass.dispatch_queues.drain(limit=4, time_budget=1) == 3
    assert invoke(bypass, "State") == 77123 and invoke(bypass, "Count") == 0
    checks.append({"check": "a paused queue does not block ready work on a different queue", "passed": True})
    idle = check_offscreen_suspension(path)
    checks.append({"check": "offscreen worker sleeps with suspended pending work and wakes on resume without spinning", "passed": True})
    failures = []
    for name, fragment in (("BadLimit", "positive"), ("ChangeBusyQueue", "pending"), ("Unsupported", "cancelAllOperations")):
        failed = Runtime(path)
        failed.start()
        invoke(failed, "Setup")
        if name == "ChangeBusyQueue":
            invoke(failed, "Enqueue")
        try:
            invoke(failed, name)
            raise AssertionError(name + " unexpectedly succeeded")
        except RuntimeFailure as exc:
            assert fragment in str(exc), str(exc)
            failures.append({"case": name, "error": str(exc)})
    checks.append({"check": "invalid concurrency, changing a busy queue, and unsupported cancellation fail explicitly", "passed": True})
    failed = Runtime(path)
    failed.start()
    invoke(failed, "Setup")
    invoke(failed, "EnqueueFailure")
    try:
        failed.dispatch_queues.drain(time_budget=1)
        raise AssertionError("Trapped operation unexpectedly succeeded")
    except RuntimeFailure as exc:
        assert "interrupt" in str(exc).lower() or "中断" in str(exc), str(exc)
        failures.append({"case": "GuestTrap", "error": str(exc)})
    assert failed.operations.current == 0
    assert all(queue["count"] == 0 for queue in failed.operations.queues.values())
    assert not failed.blocks.blocks
    checks.append({"check": "an operation trap propagates while restoring currentQueue, count and block ownership", "passed": True})
    return {"passed": True, "checks": checks, "result": result, "idle_pump": idle, "failures": failures,
            "report": runtime.report(), "scheduling": "cooperative single guest CPU; no simultaneous execution"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "operations.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "operation queue checks; saved .build/reports/operations.json")
