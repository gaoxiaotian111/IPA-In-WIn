"""Standalone app window. A worker owns the CPU; Qt owns the display."""
import json
import os
from pathlib import Path
import re

from PySide6.QtCore import QObject, Qt, QThread, Signal, Slot
from PySide6.QtWidgets import (QHBoxLayout, QLabel, QMainWindow, QMessageBox,
                               QPushButton, QVBoxLayout, QWidget)

from library import STYLE
from runtime.engine import Runtime
from runtime.sandbox import AppSandbox
from settings import load_settings
from surface import AppSurface
from fonts import load_ui_font


class RuntimeWorker(QObject):
    changed = Signal(dict, dict)
    failed = Signal(str, dict)
    pump_requested = Signal()

    def __init__(self, path, root, trace, display):
        super().__init__()
        self.path, self.root, self.trace = Path(path), Path(root), trace
        self.display = display
        self.runtime = None
        self.last_error = None
        self.pump_scheduled = False
        self.stopping = False
        self.last_scene = None
        self.pump_batches = 0
        self.pump_requested.connect(self.drain_pending, Qt.ConnectionType.QueuedConnection)

    def schedule_pending(self):
        if (not self.stopping and not self.pump_scheduled and self.runtime
                and self.runtime.dispatch_queues.has_ready()):
            self.pump_scheduled = True
            self.pump_requested.emit()

    def publish(self, force=False):
        scene = self.runtime.scene()
        if force or scene != self.last_scene:
            self.last_scene = scene
            self.changed.emit(scene, self.runtime.report())

    @Slot()
    def drain_pending(self):
        # A queued signal yields to other worker events between batches. There
        # is no recurring timer and no wakeup while the guest has no work.
        try:
            if self.stopping or not self.runtime or self.runtime.failure:
                return
            if self.runtime.dispatch_queues.has_ready():
                self.pump_batches += 1
                self.runtime.dispatch_queues.drain()
                self.publish()
        except Exception as exc:
            self.record_error(exc)
        finally:
            self.pump_scheduled = False
        if not self.stopping and self.runtime and not self.runtime.failure and self.runtime.dispatch_queues.has_ready():
            self.schedule_pending()

    @Slot()
    def start(self):
        try:
            self.write_report()
            if self.runtime:
                self.runtime.dispatch_queues.on_pending = None
                self.runtime.close()
            self.runtime = None
            self.last_error = None
            self.last_scene = None
            self.stopping = False
            sandbox = AppSandbox.for_ipa(self.root, self.path)
            self.runtime = Runtime(self.path, sandbox=sandbox, trace=self.trace,
                                   screen_size=self.display.size, screen_scale=self.display.pixel_scale)
            self.runtime.dispatch_queues.on_pending = self.schedule_pending
            self.runtime.start()
            self.publish(force=True)
            if self.runtime.dispatch_queues.has_ready():
                self.schedule_pending()
        except Exception as exc:
            self.record_error(exc)

    @Slot(object)
    def activate(self, address):
        try:
            if not self.runtime or self.runtime.failure:
                return
            self.runtime.activate(address)
            self.publish(force=True)
            if self.runtime.dispatch_queues.has_ready():
                self.schedule_pending()
        except Exception as exc:
            self.record_error(exc)

    def record_error(self, exc):
        self.last_error = str(exc)
        if self.runtime:
            self.runtime.failure = str(exc)
        self.write_report()
        self.failed.emit(str(exc), self.runtime.report() if self.runtime else {"failure": str(exc)})

    def write_report(self):
        if self.runtime or self.last_error:
            directory = self.root / "logs"
            directory.mkdir(parents=True, exist_ok=True)
            report = self.runtime.report() if self.runtime else {"ipa": self.path.name, "failure": self.last_error}
            bundle = re.sub(r"[^A-Za-z0-9_.-]", "_", report.get("bundle") or self.path.stem)
            destination = directory / f"{bundle}-{os.getpid()}.json"
            destination.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")

    @Slot()
    def shutdown(self):
        self.stopping = True
        if self.runtime:
            self.runtime.dispatch_queues.on_pending = None
        try:
            self.write_report()
        finally:
            if self.runtime:
                self.runtime.close()
            QThread.currentThread().quit()


class PlayerWindow(QMainWindow):
    restart_requested = Signal()
    shutdown_requested = Signal()

    def __init__(self, path, root, trace=False):
        super().__init__()
        self.setWindowTitle(Path(path).stem)
        self.setStyleSheet(STYLE)
        self.display = load_settings(root)
        self.report = {}
        self.ready = False
        self.font_status = load_ui_font(root)
        self.surface = AppSurface(self.font_status["family"])
        self.status = QLabel("正在启动…")
        self.status.setObjectName("muted")
        self.status.setWordWrap(True)
        self.details = QPushButton("运行记录")
        self.details.clicked.connect(self.show_report)
        restart = QPushButton("重新启动")
        restart.clicked.connect(self.restart)
        header = QHBoxLayout()
        header.addWidget(self.status, 1)
        header.addWidget(restart)
        header.addWidget(self.details)
        self.error = QLabel()
        self.error.setWordWrap(True)
        self.error.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        self.error.setStyleSheet("color: #ffaaa5; padding: 12px;")
        self.error.hide()
        body = QWidget()
        layout = QVBoxLayout(body)
        layout.setContentsMargins(10, 10, 10, 10)
        layout.addLayout(header)
        layout.addWidget(self.error)
        layout.addWidget(self.surface, 1)
        self.setCentralWidget(body)
        width, height = self.display.size
        self.resize(max(440, round(width * self.display.window_scale) + 20),
                    max(300, round(height * self.display.window_scale) + 80))

        self.worker = RuntimeWorker(path, root, trace, self.display)
        self.thread = QThread(self)
        self.worker.moveToThread(self.thread)
        self.thread.started.connect(self.worker.start)
        self.worker.changed.connect(self.on_changed)
        self.worker.failed.connect(self.on_failed)
        self.surface.activated.connect(self.worker.activate)
        self.restart_requested.connect(self.worker.start)
        self.shutdown_requested.connect(self.worker.shutdown)
        self.thread.finished.connect(self.worker.deleteLater)
        self.thread.start()

    def restart(self):
        if not self.surface.busy:
            self.surface.busy = True
            self.ready = False
            self.error.hide()
            self.surface.setEnabled(True)
            self.restart_requested.emit()

    @Slot(dict, dict)
    def on_changed(self, scene, report):
        self.ready = True
        self.error.hide()
        self.report = report
        self.setWindowTitle(report.get("display_name") or report["ipa"])
        self.surface.set_scene(scene)
        self.status.setText("正在运行 · " + ("逐指令诊断" if report["execution_mode"] == "instruction_trace" else "本地 ARM64"))

    @Slot(str, dict)
    def on_failed(self, reason, report):
        self.ready = False
        self.report = report
        self.surface.busy = False
        self.surface.setEnabled(False)
        self.status.setText("应用已停止")
        self.error.setText(reason)
        self.error.show()

    def show_report(self):
        box = QMessageBox(self)
        box.setWindowTitle("运行记录")
        box.setText(f"执行模式：{self.report.get('execution_mode', '等待启动')}\n系统接口调用：{self.report.get('bridge_callbacks', 0)} 次")
        box.setDetailedText(json.dumps(self.report, ensure_ascii=False, indent=2))
        box.exec()

    def closeEvent(self, event):
        if self.thread.isRunning():
            self.shutdown_requested.emit()
            if not self.thread.wait(5000):
                self.status.setText("正在结束运行，请稍后关闭")
                event.ignore()
                return
        event.accept()
