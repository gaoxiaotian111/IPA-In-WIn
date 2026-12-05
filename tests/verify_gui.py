"""Check the library's drop/double-click path and real Qt-to-guest input."""
import json
import os
from pathlib import Path
import shutil
import tempfile
import time
from unittest.mock import patch

from PySide6.QtCore import QMimeData, QPoint, QPointF, Qt, QUrl
from PySide6.QtGui import QDragEnterEvent, QDropEvent
from PySide6.QtTest import QTest
from PySide6.QtWidgets import QApplication

from library import LibraryWindow
from player import PlayerWindow


def wait_for(predicate, seconds=8):
    deadline = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < deadline, "Qt worker did not reach the expected state"
        QApplication.processEvents()
        # qWait holds the GIL in this Windows binding; the worker needs Python.
        time.sleep(0.01)


def click_guest(window, title):
    view = next(view for view in window.report["scene"]["views"]
                if view["text"] == title and "action" in view)
    assert view["address"] > 2**32, "This test must exercise a 64-bit guest address"
    rect = window.surface.nodes[view["address"]]["rect"]
    previous = window.report["cpu_calls"]
    QTest.mouseClick(window.surface, Qt.MouseButton.LeftButton,
                     pos=window.surface.scene_to_widget((rect.center().x(), rect.center().y())).toPoint())
    wait_for(lambda: window.ready and window.report["cpu_calls"] > previous)


def run_checks(source_apps):
    source_apps = Path(source_apps)
    os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
    app = QApplication.instance() or QApplication([])
    app.setQuitOnLastWindowClosed(False)
    checks = []
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        apps = root / "apps"
        apps.mkdir()
        for source in source_apps.glob("Probe*.ipa"):
            shutil.copy2(source, apps / source.name)
        library = LibraryWindow(root)
        windows = []
        try:
            library.show()
            QTest.qWait(100)
            original_count = library.library.count()
            assert original_count >= 3
            dropped = root / "DraggedCounter.ipa"
            shutil.copy2(apps / "ProbeCounter.ipa", dropped)
            mime = QMimeData()
            mime.setUrls([QUrl.fromLocalFile(str(dropped))])
            enter = QDragEnterEvent(QPoint(300, 200), Qt.DropAction.CopyAction,
                                    mime, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier)
            QApplication.sendEvent(library, enter)
            assert enter.isAccepted()
            drop = QDropEvent(QPointF(300, 200), Qt.DropAction.CopyAction,
                              mime, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier)
            QApplication.sendEvent(library, drop)
            assert drop.isAccepted() and (apps / dropped.name).exists()
            assert library.library.count() == original_count + 1
            checks.append("IPA drag/drop imports into the library")

            item = library.library.item(0)
            position = library.library.visualItemRect(item).center()
            with patch("library.subprocess.Popen") as spawn:
                QTest.mouseClick(library.library.viewport(), Qt.MouseButton.LeftButton, pos=position)
                QTest.mouseDClick(library.library.viewport(), Qt.MouseButton.LeftButton, pos=position)
                assert spawn.call_count == 1, "Double-click did not launch one independent process"
                command = spawn.call_args.args[0]
                assert command[-2:] == ["--run", item.data(Qt.ItemDataRole.UserRole)]
            checks.append("library double-click launches a separate player process")

            counter = PlayerWindow(apps / "ProbeCounter.ipa", root)
            colors = PlayerWindow(apps / "ProbeColors.ipa", root)
            windows.extend([counter, colors])
            for window in windows:
                window.show()
                wait_for(lambda w=window: w.ready)
            click_guest(counter, "+ 1")
            assert "1" in [view["text"] for view in counter.report["scene"]["views"]]
            assert counter.report["guest_methods"]["increase:"] == 1
            click_guest(colors, "Change color")
            assert "Green" in [view["text"] for view in colors.report["scene"]["views"]]
            assert "1" in [view["text"] for view in counter.report["scene"]["views"]]
            checks.append("two player windows run independently; 64-bit touch reaches guest code")

            counter.restart()
            wait_for(lambda: counter.ready)
            assert "0" in [view["text"] for view in counter.report["scene"]["views"]]
            checks.append("restart reinitializes the guest runtime")

            missing = root / "Recoverable.ipa"
            recovery = PlayerWindow(missing, root)
            windows.append(recovery)
            recovery.show()
            wait_for(lambda: recovery.error.isVisible())
            assert not recovery.surface.isEnabled()
            assert recovery.report["failure"]
            shutil.copy2(apps / "ProbeMath.ipa", missing)
            recovery.restart()
            wait_for(lambda: recovery.ready)
            assert recovery.surface.isEnabled()
            checks.append("load failures disable guest input and can be retried")
        finally:
            for window in windows:
                window.close()
                assert not window.thread.isRunning(), "Player worker did not shut down"
            library.close()
            app.processEvents()
        reports = [json.loads(path.read_text(encoding="utf-8")) for path in (root / "logs").glob("*.json")]
        assert len(reports) == 4  # Includes the initial failed load before retry.
        assert any(report.get("failure") for report in reports)
        checks.append("all player threads shut down and save diagnostics")
    return {"passed": True, "checks": [{"check": check, "passed": True} for check in checks],
            "display": "Qt offscreen", "computer_use": False}


def main():
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "gui.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "GUI checks; saved .build/reports/gui.json")


if __name__ == "__main__":
    main()
