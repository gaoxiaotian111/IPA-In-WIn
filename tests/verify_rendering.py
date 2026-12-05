"""Numerical offscreen pixel checks driven by a real iPhone UIKit executable."""
import hashlib
import json
import os
from pathlib import Path
import statistics
import tempfile
import time

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtCore import QPoint, Qt
from PySide6.QtGui import QFontDatabase, QImage, QPainter
from PySide6.QtTest import QTest
from PySide6.QtWidgets import QApplication

from library import SettingsDialog
from player import PlayerWindow
from runtime.engine import Runtime
from settings import DisplaySettings, load_settings, save_settings
from surface import AppSurface
from fonts import load_ui_font


def capture(surface):
    image = QImage(surface.size(), QImage.Format.Format_ARGB32_Premultiplied)
    image.fill(Qt.GlobalColor.transparent)
    painter = QPainter(image)
    surface.render(painter, QPoint())
    painter.end()
    return image


def assert_pixel(image, surface, point, expected, tolerance=1):
    location = surface.scene_to_widget(point).toPoint()
    color = image.pixelColor(location)
    actual = (color.red(), color.green(), color.blue())
    assert all(abs(a - b) <= tolerance for a, b in zip(actual, expected)), (point, actual, expected)


def click(surface, title):
    node = next(node for node in surface.nodes.values() if node["data"]["text"] == title)
    center = node["rect"].center()
    position = surface.scene_to_widget((center.x(), center.y())).toPoint()
    QTest.mouseClick(surface, Qt.MouseButton.LeftButton, pos=position)


def wait_ready(window):
    deadline = time.monotonic() + 8
    while not window.ready:
        QApplication.processEvents()
        time.sleep(0.01)
        assert not window.error.isVisible(), window.error.text()
        assert time.monotonic() < deadline, "Player startup timed out"


def run_checks(source_apps, artifacts=None):
    app = QApplication.instance() or QApplication([])
    app.setQuitOnLastWindowClosed(False)
    # The Windows offscreen plugin does not enumerate system fonts. Load them
    # for numerical text checks; never accept identical missing-glyph boxes.
    font_root = Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts"
    loaded_fonts = []
    for name in ("segoeui.ttf", "segoeuib.ttf", "msyh.ttc"):
        font = font_root / name
        if font.exists() and QFontDatabase.addApplicationFont(str(font)) >= 0:
            loaded_fonts.append(name)
    assert "segoeui.ttf" in loaded_fonts, "Offscreen text checks require the installed Windows UI font"
    path = Path(source_apps) / "ProbeUIKit.ipa"
    checks = []
    runtime = Runtime(path, screen_size=(390, 844), screen_scale=3)
    runtime.start()
    font_status = load_ui_font(Path(source_apps).parent)
    surface = AppSurface(font_status["family"])
    surface.resize(390, 844)
    surface.set_scene(runtime.scene())
    surface.show()
    app.processEvents()

    def activate(address):
        runtime.activate(address)
        surface.set_scene(runtime.scene())

    surface.activated.connect(activate)
    try:
        text = [view["text"] for view in runtime.scene()["views"]]
        assert "390 x 844 @3 / 1170" in text
        assert "UIKit multiline\n中文与 English\nthird line" in text
        image = capture(surface)
        assert_pixel(image, surface, (25, 85), (255, 0, 0))
        assert_pixel(image, surface, (215, 185), (0, 0, 255))
        assert_pixel(image, surface, (250, 225), (16, 32, 48))
        assert_pixel(image, surface, (30, 250), (16, 32, 48))
        assert_pixel(image, surface, (30, 430), (0, 255, 0))
        checks.append("nested frame/bounds offsets, parent clipping, hidden views and background pixels")

        assert_pixel(image, surface, (300, 115), (8, 16, 152))
        assert_pixel(image, surface, (275, 90), (136, 16, 24))
        checks.append("group alpha composites overlapping child colors once")
        # Require actual bright glyph pixels in all three lines, including CJK.
        for top, bottom in ((293, 320), (320, 345), (345, 374)):
            pixels = sum(1 for y in range(top, bottom) for x in range(20, 270)
                         if min(image.pixelColor(x, y).getRgb()[:3]) > 170)
            assert pixels > 20, (top, bottom, pixels)
        checks.append("UTF-16 text reaches three rendered lines with visible glyphs")

        before = runtime.scene()
        click(surface, "Tap nested")
        assert "Clicks: 1" in [view["text"] for view in runtime.scene()["views"]]
        assert "Clicks: 0" in [view["text"] for view in before["views"]], "Old snapshot mutated across threads"
        assert surface.dirty_regions and all(w * h < 390 * 844 for _, _, w, h in surface.dirty_regions)
        changed = capture(surface)
        assert bytes(image.constBits()) != bytes(changed.constBits())
        surface.set_scene(runtime.scene())
        assert surface.dirty_regions == [], "Unchanged snapshots should not request painting"
        checks.append("nested input invokes ARM64 code; text update invalidates a local region")

        click(surface, "Toggle input")
        calls = runtime.cpu_calls
        click(surface, "Tap nested")
        assert runtime.cpu_calls == calls, "Disabled ancestor should block nested input"
        click(surface, "Toggle input")
        checks.append("an interaction-disabled ancestor blocks nested button input")

        click(surface, "Change layout")
        changed = capture(surface)
        assert_pixel(changed, surface, (30, 430), (16, 32, 48))
        assert_pixel(changed, surface, (130, 430), (0, 255, 0))
        assert_pixel(changed, surface, (30, 250), (255, 255, 0))
        assert_pixel(changed, surface, (250, 225), (0, 0, 255))
        click(surface, "Change layout")
        restored = capture(surface)
        assert_pixel(restored, surface, (30, 430), (0, 255, 0))
        assert_pixel(restored, surface, (130, 430), (16, 32, 48))
        assert_pixel(restored, surface, (250, 225), (16, 32, 48))
        checks.append("guest center/visibility/clipping changes remove stale pixels and restore correctly")

        surface.resize(780, 1688)
        click(surface, "Tap nested")
        assert "Clicks: 2" in [view["text"] for view in runtime.scene()["views"]]
        scaled = capture(surface)
        assert_pixel(scaled, surface, (25, 85), (255, 0, 0))
        surface.resize(500, 844)
        assert surface.hit_button(surface.scene_to_widget((80, 170))) is not None
        assert surface.hit_button(surface.scene_to_widget((-10, 170))) is None
        checks.append("resizing preserves aspect ratio and converts input through scaling/letterboxing")

        surface.resize(390, 844)
        samples = []
        for _ in range(12):
            started = time.perf_counter()
            capture(surface)
            samples.append((time.perf_counter() - started) * 1000)
        calls = surface.paint_calls
        for _ in range(3):
            app.processEvents()
        # Flush resize/dirty events before checking truly idle presentation.
        calls = surface.paint_calls
        for _ in range(3):
            app.processEvents()
        assert surface.paint_calls == calls
        checks.append("idle surface does not continuously repaint")
        if artifacts:
            folder = Path(artifacts)
            folder.mkdir(parents=True, exist_ok=True)
            assert image.save(str(folder / "uikit-initial.png"))
            assert changed.save(str(folder / "uikit-changed.png"))
            assert scaled.save(str(folder / "uikit-scaled.png"))
    finally:
        surface.close()

    with tempfile.TemporaryDirectory() as directory:
        dialog = SettingsDialog(directory)
        dialog.profile.setCurrentIndex(dialog.profile.findData("custom"))
        dialog.width.setValue(1000)
        dialog.height.setValue(600)
        dialog.orientation.setCurrentIndex(dialog.orientation.findData("landscape"))
        dialog.zoom.setValue(50)
        dialog.save()
        settings = load_settings(directory)
        assert settings.size == (1000, 600) and settings.window_scale == 0.5
        reopened = SettingsDialog(directory)
        assert reopened.selection() == settings
        dialog.close()
        reopened.close()
        window = PlayerWindow(path, directory)
        try:
            window.show()
            wait_ready(window)
            assert tuple(window.report["screen_size"]) == (1000, 600)
            assert "1000 x 600 @2 / 2000" in [view["text"] for view in window.report["scene"]["views"]]
        finally:
            window.close()
            assert not window.thread.isRunning()
        for name, expected in (("iphone_se", (375, 667)), ("ipad", (768, 1024))):
            preset = DisplaySettings(profile=name)
            assert preset.size == expected
            save_settings(directory, preset)
            assert load_settings(directory) == preset
        checks.append("settings persist presets/custom size/orientation/zoom and configure guest UIScreen")

    traced = Runtime(path, trace=True, screen_size=(390, 844), screen_scale=3)
    traced.start()
    fast = Runtime(path, screen_size=(390, 844), screen_scale=3)
    fast.start()
    assert traced.scene() == fast.scene()
    checks.append("fast and traced ARM64 execution produce the same UIKit scene")
    return {"passed": True, "checks": [{"check": check, "passed": True} for check in checks],
            "display": "Qt offscreen", "computer_use": False,
            "ipa_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "system_fonts_loaded": loaded_fonts,
            "render_font": font_status,
            "alpha_layer_builds": surface.layer_builds,
            "render_capture_ms": {"median": statistics.median(samples), "samples": samples,
                                  "scope": "390x844 software QWidget-to-QImage capture, not game FPS"}}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    report = project / ".build" / "reports"
    result = run_checks(project / "app" / "apps", report)
    (report / "rendering.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "rendering/settings checks; saved .build/reports/rendering.json")
