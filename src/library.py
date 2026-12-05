"""Native desktop IPA library. Each launched app owns a separate process."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys

from PySide6.QtCore import Qt, QSize
from PySide6.QtGui import QColor, QFont, QIcon, QLinearGradient, QPainter, QPixmap
from PySide6.QtWidgets import (QAbstractItemView, QCheckBox, QComboBox, QDialog, QDialogButtonBox, QFileDialog, QFormLayout, QHBoxLayout, QLabel,
                               QListView, QListWidget, QListWidgetItem, QMainWindow,
                               QMessageBox, QPushButton, QSpinBox, QVBoxLayout, QWidget)

from runtime.package import read_ipa_info
from runtime.sandbox import AppSandbox
from settings import DisplaySettings, PROFILES, load_settings, save_settings
from fonts import load_ui_font

STYLE = """
QWidget { background: #181a20; color: #e9ecf3; font-family: 'PingFang SC', 'Segoe UI', 'Microsoft YaHei UI'; font-size: 13px; }
QWidget#sidebar { background: #111318; border-right: 1px solid #282b34; }
QLabel#muted { color: #858d9e; }
QLabel#heading { font-size: 25px; font-weight: 650; }
QPushButton { background: #292d39; border: 1px solid #353b49; border-radius: 7px; padding: 8px 16px; }
QPushButton:hover { background: #353c50; }
QPushButton#primary { background: #436de7; border-color: #557cf0; }
QPushButton#nav { background: #28344e; color: #bed0ff; border: 0; text-align: left; }
QListWidget { background: #181a20; border: 0; outline: 0; }
QListWidget::item { border-radius: 12px; padding: 9px; }
QListWidget::item:selected { background: #2a344c; }
QListWidget::item:hover { background: #242833; }
QScrollBar:vertical { background: transparent; width: 9px; }
QScrollBar::handle:vertical { background: #444957; border-radius: 4px; min-height: 24px; }
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
"""


def app_icon(name, identity):
    digest = hashlib.sha256(identity.encode()).digest()
    hue = int.from_bytes(digest[:2], "little") % 360
    image = QPixmap(96, 96)
    image.fill(Qt.GlobalColor.transparent)
    painter = QPainter(image)
    painter.setRenderHint(QPainter.RenderHint.Antialiasing)
    gradient = QLinearGradient(0, 0, 96, 96)
    gradient.setColorAt(0, QColor.fromHsv(hue, 150, 215))
    gradient.setColorAt(1, QColor.fromHsv((hue + 32) % 360, 200, 135))
    painter.setBrush(gradient)
    painter.setPen(Qt.PenStyle.NoPen)
    painter.drawRoundedRect(2, 2, 92, 92, 21, 21)
    painter.setPen(QColor("white"))
    painter.setFont(QFont("PingFang SC", 28, QFont.Weight.DemiBold))
    painter.drawText(image.rect(), Qt.AlignmentFlag.AlignCenter, name[:1])
    painter.end()
    return QIcon(image)


class SettingsDialog(QDialog):
    def __init__(self, root, parent=None):
        super().__init__(parent)
        self.root = Path(root)
        self.font_status = load_ui_font(root)
        current = load_settings(root)
        self.setWindowTitle("显示设备设置")
        self.setMinimumWidth(440)
        self.setStyleSheet(STYLE)
        form = QFormLayout(self)
        self.profile = QComboBox()
        for key, (title, *_) in PROFILES.items():
            self.profile.addItem(title, key)
        self.profile.setCurrentIndex(self.profile.findData(current.profile))
        self.orientation = QComboBox()
        self.orientation.addItem("竖屏", "portrait")
        self.orientation.addItem("横屏", "landscape")
        self.orientation.setCurrentIndex(self.orientation.findData(current.orientation))
        self.width, self.height, self.zoom = QSpinBox(), QSpinBox(), QSpinBox()
        for field, value in ((self.width, current.width), (self.height, current.height)):
            field.setRange(240, 2048)
            field.setValue(value)
            field.setSuffix(" pt")
        self.zoom.setRange(25, 200)
        self.zoom.setValue(round(current.window_scale * 100))
        self.zoom.setSuffix(" %")
        self.hz = QSpinBox()
        self.hz.setRange(24, 240)
        self.hz.setValue(current.refresh_hz)
        self.hz.setSuffix(" Hz")
        self.unlock = QCheckBox("应用自己的帧率上限不生效，按显示器刷新率运行")
        self.unlock.setChecked(current.unlock_frame_rate)
        self.preview = QLabel()
        self.preview.setWordWrap(True)
        for label, field in (("显示设备", self.profile), ("方向", self.orientation),
                             ("自定义宽度", self.width), ("自定义高度", self.height),
                             ("虚拟屏幕刷新率", self.hz), ("解除帧率上限", self.unlock),
                             ("初始窗口缩放", self.zoom)):
            form.addRow(label, field)
        form.addRow(self.preview)
        note = QLabel("新打开的应用生效。逻辑尺寸会传给 IPA 的 UIScreen；\n当前设置不模拟对应机型的全部硬件与系统能力。\n界面字体：" + ("苹方" if self.font_status["pingfang"] else "系统字体（未找到苹方）"))
        note.setObjectName("muted")
        note.setWordWrap(True)
        form.addRow(note)
        buttons = QDialogButtonBox(QDialogButtonBox.StandardButton.Save | QDialogButtonBox.StandardButton.Cancel)
        buttons.accepted.connect(self.save)
        buttons.rejected.connect(self.reject)
        form.addRow(buttons)
        self.profile.currentIndexChanged.connect(self.update_preview)
        self.orientation.currentIndexChanged.connect(self.update_preview)
        for field in (self.width, self.height, self.zoom):
            field.valueChanged.connect(self.update_preview)
        self.update_preview()

    def selection(self):
        return DisplaySettings(self.profile.currentData(), self.orientation.currentData(),
                               self.width.value(), self.height.value(), self.zoom.value() / 100, self.hz.value(),
                               self.unlock.isChecked())

    def update_preview(self):
        custom = self.profile.currentData() == "custom"
        self.width.setEnabled(custom)
        self.height.setEnabled(custom)
        if not custom:
            _, width, height, _ = PROFILES[self.profile.currentData()]
            for field, value in ((self.width, width), (self.height, height)):
                field.blockSignals(True)
                field.setValue(value)
                field.blockSignals(False)
        self.preview.setText(self.selection().summary)

    def save(self):
        save_settings(self.root, self.selection())
        self.accept()


class LibraryWindow(QMainWindow):
    def __init__(self, root, trace=False):
        super().__init__()
        self.root = Path(root)
        self.font_status = load_ui_font(root)
        self.apps = self.root / "apps"
        self.trace = trace
        self.apps.mkdir(parents=True, exist_ok=True)
        self.setWindowTitle("IPA 工作台")
        self.setMinimumSize(760, 500)
        self.resize(980, 650)
        self.setAcceptDrops(True)
        self.setStyleSheet(STYLE)
        body = QWidget()
        layout = QHBoxLayout(body)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.setSpacing(0)
        sidebar = QWidget()
        sidebar.setObjectName("sidebar")
        sidebar.setFixedWidth(190)
        nav = QVBoxLayout(sidebar)
        nav.setContentsMargins(22, 28, 22, 22)
        title = QLabel("IPA 工作台")
        title.setStyleSheet("font-size: 19px; font-weight: 650; background: transparent;")
        nav.addWidget(title)
        hint = QLabel("本地应用库")
        hint.setObjectName("muted")
        nav.addWidget(hint)
        nav.addSpacing(30)
        all_apps = QPushButton("全部应用")
        all_apps.setObjectName("nav")
        all_apps.clicked.connect(self.refresh)
        nav.addWidget(all_apps)
        nav.addStretch()
        settings = QPushButton("设置")
        settings.clicked.connect(self.open_settings)
        nav.addWidget(settings)
        self.device_hint = QLabel(load_settings(root).summary)
        self.device_hint.setWordWrap(True)
        self.device_hint.setObjectName("muted")
        nav.addWidget(self.device_hint)
        note = QLabel("开发预览\n内置测试应用已验证")
        note.setObjectName("muted")
        note.setStyleSheet("font-size: 11px; line-height: 1.5; background: transparent;")
        nav.addWidget(note)
        layout.addWidget(sidebar)

        content = QVBoxLayout()
        content.setContentsMargins(28, 28, 28, 22)
        header = QHBoxLayout()
        heading = QLabel("应用")
        heading.setObjectName("heading")
        header.addWidget(heading)
        header.addStretch()
        add = QPushButton("＋  导入 IPA")
        add.setObjectName("primary")
        add.clicked.connect(self.choose_files)
        header.addWidget(add)
        content.addLayout(header)
        instructions = QLabel("将 IPA 拖入此窗口，双击应用即可打开")
        instructions.setObjectName("muted")
        content.addWidget(instructions)
        content.addSpacing(12)
        self.library = QListWidget()
        self.library.setViewMode(QListView.ViewMode.IconMode)
        self.library.setResizeMode(QListView.ResizeMode.Adjust)
        self.library.setMovement(QListView.Movement.Static)
        self.library.setIconSize(QSize(84, 84))
        self.library.setGridSize(QSize(145, 146))
        self.library.setSpacing(8)
        self.library.setWordWrap(True)
        self.library.setSelectionMode(QAbstractItemView.SelectionMode.SingleSelection)
        self.library.setAcceptDrops(False)
        self.library.viewport().setAcceptDrops(False)
        self.library.itemDoubleClicked.connect(self.launch_item)
        content.addWidget(self.library, 1)
        self.summary = QLabel()
        self.summary.setObjectName("muted")
        content.addWidget(self.summary)
        layout.addLayout(content, 1)
        self.setCentralWidget(body)
        self.refresh()

    def open_settings(self):
        if SettingsDialog(self.root, self).exec() == QDialog.DialogCode.Accepted:
            self.device_hint.setText(load_settings(self.root).summary)

    def refresh(self):
        self.library.clear()
        for path in sorted(self.apps.glob("*.ipa")):
            diagnostic = path.name
            try:
                info = read_ipa_info(path)
                title = info.get("CFBundleDisplayName") or info.get("CFBundleName") or path.stem
                identity = info.get("CFBundleIdentifier")
                AppSandbox.install(self.root, identity)
            except Exception as exc:
                title, identity = path.stem, path.name
                diagnostic += "\n数据目录或 IPA 读取失败：" + str(exc)
            item = QListWidgetItem(app_icon(title, identity), title)
            item.setData(Qt.ItemDataRole.UserRole, str(path))
            item.setTextAlignment(Qt.AlignmentFlag.AlignHCenter | Qt.AlignmentFlag.AlignBottom)
            item.setToolTip(diagnostic)
            self.library.addItem(item)
        self.summary.setText(f"{self.library.count()} 个应用")

    def choose_files(self):
        paths, _ = QFileDialog.getOpenFileNames(self, "导入 IPA", "", "iOS 应用 (*.ipa)")
        self.import_paths(paths)

    def import_paths(self, paths):
        errors = []
        imported = 0
        for raw in paths:
            source = Path(raw)
            if source.suffix.lower() != ".ipa":
                continue
            try:
                info = read_ipa_info(source)
                destination = self.apps / source.name
                if source.resolve() != destination.resolve():
                    if destination.exists():
                        with source.open("rb") as stream:
                            digest = hashlib.file_digest(stream, "sha256").hexdigest()[:10]
                        destination = self.apps / f"{source.stem}-{digest}.ipa"
                    shutil.copy2(source, destination)
                AppSandbox.install(self.root, info.get("CFBundleIdentifier"))
                imported += 1
            except Exception as exc:
                errors.append(f"{source.name}\n{exc}")
        self.refresh()
        if imported:
            self.summary.setText(f"已导入 {imported} 个应用 · 双击打开")
        if errors:
            QMessageBox.warning(self, "部分文件未能导入", "\n\n".join(errors))

    def dragEnterEvent(self, event):
        if event.mimeData().hasUrls() and any(url.toLocalFile().lower().endswith(".ipa") for url in event.mimeData().urls()):
            event.acceptProposedAction()

    def dropEvent(self, event):
        self.import_paths([url.toLocalFile() for url in event.mimeData().urls() if url.isLocalFile()])
        event.acceptProposedAction()

    def launch_item(self, item):
        self.launch_path(item.data(Qt.ItemDataRole.UserRole))

    def launch_path(self, path):
        command = [sys.executable]
        if not getattr(sys, "frozen", False):
            command.append(str(Path(__file__).with_name("launcher.py")))
        command.extend(["--run", str(path)])
        if self.trace:
            command.append("--trace")
        options = {"creationflags": subprocess.CREATE_NO_WINDOW} if sys.platform == "win32" else {}
        try:
            subprocess.Popen(command, cwd=self.root, **options)
        except OSError as exc:
            QMessageBox.warning(self, "无法打开应用窗口", str(exc))
