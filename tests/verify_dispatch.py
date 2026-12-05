"""Execute real ARM64 dispatch blocks, then exercise the offscreen Qt pump."""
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


def exported(runtime, name):
    address = runtime.loader.export(runtime.loader.main, "_ProbeDispatch" + name)
    assert address, name
    return address


def wait_for(predicate, seconds=8):
    deadline = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < deadline, "Dispatch worker deadline exceeded"
        QApplication.processEvents()
        time.sleep(0.005)


class ProbeWorker(RuntimeWorker):
    exercise_requested = Signal(str)
    exercised = Signal(str, int)
    shutdown_requested = Signal()

    def __init__(self, *args):
        super().__init__(*args)
        self.exercise_requested.connect(self.exercise, Qt.ConnectionType.QueuedConnection)
        self.shutdown_requested.connect(self.shutdown, Qt.ConnectionType.QueuedConnection)

    @Slot(str)
    def exercise(self, name):
        try:
            if name == "UI":
                label = next(view["address"] for view in self.runtime.scene()["views"]
                             if view["kind"] == "UILabel")
                self.runtime.call(exported(self.runtime, "EnqueueUI"), (label, 130))
                self.exercised.emit(name, len(self.runtime.dispatch_queues.pending))
            elif name == "Failure":
                self.runtime.call(exported(self.runtime, "EnqueueFailure"))
                self.exercised.emit(name, 1)
            else:
                self.exercised.emit(name, self.pump_batches)
        except Exception as exc:
            self.record_error(exc)


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    runtime = Runtime(path)
    runtime.start()
    checks = []
    assert runtime.call(exported(runtime, "FIFO")) == 12317
    assert not runtime.dispatch_queues.pending
    assert not runtime.blocks.blocks and not runtime.blocks.byrefs
    checks.append({"check": "serial sync waits for preceding ARM64 blocks; copied byref values survive and release", "passed": True})

    wakes = []
    runtime.dispatch_queues.on_pending = lambda: wakes.append(True)
    runtime.call(exported(runtime, "Enqueue"), (100,))
    assert runtime.call(exported(runtime, "State")) == 0
    assert len(runtime.dispatch_queues.pending) == 100 and len(wakes) == 1
    assert runtime.dispatch_queues.drain(limit=7, time_budget=1) == 7
    assert runtime.call(exported(runtime, "State")) == 28
    while runtime.dispatch_queues.pending:
        runtime.dispatch_queues.drain()
    assert runtime.call(exported(runtime, "State")) == 5050
    assert not runtime.blocks.blocks
    checks.append({"check": "async returns before work, wakes once, respects batch limit and computes every captured value", "passed": True})

    failures = []
    for name in ("Deadlock", "TargetDeadlock", "NestedTargetDeadlock", "TargetCycle"):
        failed = Runtime(path)
        failed.start()
        try:
            failed.call(exported(failed, name))
            raise AssertionError(name + " unexpectedly succeeded")
        except RuntimeFailure as exc:
            message = str(exc)
            assert "deadlock" in message or "cycle" in message, message
            failures.append({"case": name, "error": message})
    checks.append({"check": "main, target, nested-target deadlocks and target cycles fail explicitly", "passed": True})

    application = QApplication.instance() or QApplication([])
    application.setQuitOnLastWindowClosed(False)
    scenes, errors, exercised = [], [], []
    with tempfile.TemporaryDirectory() as folder:
        worker = ProbeWorker(path, Path(folder), False, DisplaySettings())
        thread = QThread()
        worker.moveToThread(thread)
        thread.started.connect(worker.start)
        worker.changed.connect(lambda scene, report: scenes.append(scene))
        worker.failed.connect(lambda error, report: errors.append(error))
        worker.exercised.connect(lambda name, value: exercised.append((name, value)))
        thread.finished.connect(worker.deleteLater)
        thread.start()
        try:
            wait_for(lambda: bool(scenes) or bool(errors))
            assert not errors, errors
            worker.exercise_requested.emit("UI")
            wait_for(lambda: any(view["text"] == "Async callbacks completed" for view in scenes[-1]["views"]) or bool(errors))
            assert not errors, errors
            wait_for(lambda: any(name == "UI" for name, _ in exercised))
            assert next(value for name, value in exercised if name == "UI") == 131
            worker.exercise_requested.emit("BatchCount")
            wait_for(lambda: any(name == "BatchCount" for name, _ in exercised))
            batches = next(value for name, value in exercised if name == "BatchCount")
            assert batches >= 5
            for _ in range(15):
                QApplication.processEvents()
                time.sleep(0.005)
            worker.exercise_requested.emit("IdleCount")
            wait_for(lambda: any(name == "IdleCount" for name, _ in exercised))
            assert next(value for name, value in exercised if name == "IdleCount") == batches
            checks.append({"check": "offscreen worker drains 131 real callbacks in bounded batches, publishes UIKit change, then sleeps idle", "passed": True})
            worker.exercise_requested.emit("Failure")
            wait_for(lambda: bool(errors))
            assert "interrupt" in errors[-1].lower() or "中断" in errors[-1], errors[-1]
            checks.append({"check": "asynchronous guest trap reaches the worker failure signal", "passed": True})
        finally:
            worker.shutdown_requested.emit()
            assert thread.wait(5000), "Dispatch worker failed to shut down"
            QApplication.processEvents()

    return {"passed": True, "checks": checks, "failures": failures,
            "report": runtime.report(), "display": "Qt offscreen", "computer_use": False,
            "scheduling": "cooperative single guest CPU; no simultaneous execution"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "dispatch.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "dispatch checks; saved .build/reports/dispatch.json")
