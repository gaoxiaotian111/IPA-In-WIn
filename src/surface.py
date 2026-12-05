"""Render immutable UIKit snapshots and hit-test the same view hierarchy."""
import math
import time

from PySide6.QtCore import QPointF, QRectF, QSize, Qt, Signal
from PySide6.QtGui import QColor, QFont, QFontMetricsF, QImage, QPainter, QTextLayout, QTextOption
from PySide6.QtWidgets import QWidget


class AppSurface(QWidget):
    activated = Signal(object)  # Guest pointers must retain all 64 bits.

    def __init__(self, font_family="Segoe UI"):
        super().__init__()
        self.font_family = font_family
        self.scene = {"background": "#101622", "size": (390, 700), "root": None, "views": []}
        self.nodes = {}
        self.root_node = None
        self.pressed = None
        self.busy = True
        self.text_cache = {}
        self.layer_cache = {}
        self.layer_builds = 0
        self.paint_calls = 0
        self.last_paint_ms = 0.0
        self.dirty_regions = []
        self.setMinimumSize(160, 160)

    def sizeHint(self):
        return QSize(*self.scene["size"])

    def viewport(self):
        width, height = self.scene["size"]
        scale = min(self.width() / width, self.height() / height)
        return scale, QPointF((self.width() - width * scale) / 2, (self.height() - height * scale) / 2)

    def scene_to_widget(self, position):
        scale, offset = self.viewport()
        return offset + QPointF(*position) * scale

    def widget_to_scene(self, position):
        scale, offset = self.viewport()
        return (position - offset) / scale

    def compile_node(self, data, origin, clip):
        x, y, width, height = data["frame"]
        rect = QRectF(origin.x() + x, origin.y() + y, width, height)
        child_origin = rect.topLeft() - QPointF(*data["bounds"][:2])
        child_clip = clip.intersected(rect) if data["clipsToBounds"] else clip
        children = [self.compile_node(child, child_origin, child_clip) for child in data["children"]]
        paint_bounds = rect.intersected(clip)
        for child in children:
            paint_bounds = paint_bounds.united(child["paint_bounds"])
        node = {"data": data, "rect": rect, "clip": clip, "children": children,
                "paint_bounds": paint_bounds,
                "signature": {**data, "children": tuple(child["address"] for child in data["children"])}}
        self.nodes[data["address"]] = node
        return node

    def set_scene(self, scene):
        self.busy = False
        if scene == self.scene:
            self.dirty_regions = []
            return
        old_scene, old_nodes = self.scene, self.nodes
        self.scene, self.nodes = scene, {}
        width, height = scene["size"]
        self.root_node = self.compile_node(scene["root"], QPointF(), QRectF(0, 0, width, height)) if scene["root"] else None
        for key in list(self.layer_cache):
            previous, current = old_nodes.get(key[0]), self.nodes.get(key[0])
            if not previous or not current or any(previous[field] != current[field]
                                                 for field in ("data", "rect", "clip", "paint_bounds")):
                del self.layer_cache[key]
        if len(self.text_cache) > 256:
            self.text_cache.clear()
        self.dirty_regions = []
        if old_scene["size"] != scene["size"] or old_scene["root"] is None:
            self.updateGeometry()
            self.update()
            self.dirty_regions.append((0, 0, width, height))
            return
        scale, offset = self.viewport()
        for address in old_nodes.keys() | self.nodes.keys():
            previous, current = old_nodes.get(address), self.nodes.get(address)
            if previous and current and all(previous[key] == current[key] for key in ("signature", "rect", "clip")):
                continue
            dirty = QRectF()
            for node in (previous, current):
                if node:
                    dirty = dirty.united(node["paint_bounds"])
            self.dirty_regions.append((dirty.x(), dirty.y(), dirty.width(), dirty.height()))
            rect = QRectF(offset.x() + dirty.x() * scale, offset.y() + dirty.y() * scale,
                          dirty.width() * scale, dirty.height() * scale)
            self.update(rect.toAlignedRect().adjusted(-2, -2, 2, 2))

    def text_lines(self, data, rect):
        key = (data["text"], tuple(data["font"]), rect.width(), rect.height(),
               data["numberOfLines"], data["lineBreakMode"], data["textAlignment"])
        if key in self.text_cache:
            return self.text_cache[key]
        font = QFont(self.font_family)
        font.setPixelSize(max(1, round(data["font"][0])))
        font.setBold(data["font"][1])
        metrics = QFontMetricsF(font)
        lines = []
        for paragraph in data["text"].split("\n"):
            if not paragraph:
                lines.append("")
                continue
            layout = QTextLayout(paragraph, font)
            option = QTextOption()
            option.setWrapMode(QTextOption.WrapMode.WrapAtWordBoundaryOrAnywhere)
            layout.setTextOption(option)
            layout.beginLayout()
            while True:
                line = layout.createLine()
                if not line.isValid():
                    break
                line.setLineWidth(max(1, rect.width()))
                lines.append(paragraph[line.textStart():line.textStart() + line.textLength()].rstrip())
            layout.endLayout()
        limit = data["numberOfLines"] or len(lines)
        if len(lines) > limit and data["lineBreakMode"] == 4:
            remaining = " ".join(lines[limit - 1:])
            lines[limit - 1] = metrics.elidedText(remaining, Qt.TextElideMode.ElideRight, rect.width())
        lines = lines[:limit]
        height = metrics.height() * len(lines)
        text_top = (rect.height() - height) / 2
        positions = []
        for index, line in enumerate(lines):
            width = metrics.horizontalAdvance(line)
            alignment = 1 if data["kind"] == "UIButton" else data["textAlignment"]
            x = (rect.width() - width) / 2 if alignment == 1 else rect.width() - width if alignment == 2 else 0
            positions.append((line, QPointF(x, text_top + index * metrics.height() + metrics.ascent())))
        self.text_cache[key] = (font, positions)
        return font, positions

    def paint_node(self, painter, node, resolution, apply_alpha=True):
        data, rect = node["data"], node["rect"]
        if data["hidden"] or data["alpha"] <= 0 or node["paint_bounds"].isEmpty():
            return
        if apply_alpha and data["alpha"] < 1:
            # Composite the entire subtree once. Per-child opacity would blend
            # overlapping siblings incorrectly. Cache until the snapshot changes.
            key = (data["address"], resolution, self.pressed)
            if key not in self.layer_cache:
                bounds = node["paint_bounds"]
                image = QImage(max(1, math.ceil(bounds.width() * resolution)),
                               max(1, math.ceil(bounds.height() * resolution)), QImage.Format.Format_ARGB32_Premultiplied)
                image.fill(Qt.GlobalColor.transparent)
                layer = QPainter(image)
                layer.setRenderHint(QPainter.RenderHint.Antialiasing)
                layer.scale(resolution, resolution)
                layer.translate(-bounds.topLeft())
                self.paint_node(layer, node, resolution, apply_alpha=False)
                layer.end()
                self.layer_cache[key] = image
                self.layer_builds += 1
            painter.save()
            painter.setOpacity(painter.opacity() * data["alpha"])
            painter.drawImage(node["paint_bounds"], self.layer_cache[key])
            painter.restore()
            return
        painter.save()
        painter.setClipRect(node["clip"], Qt.ClipOperation.IntersectClip)
        color = "#426499" if data["address"] == self.pressed else data["backgroundColor"]
        if color:
            painter.fillRect(rect, QColor(color))
        if data["text"]:
            painter.save()
            painter.setClipRect(rect, Qt.ClipOperation.IntersectClip)
            font, lines = self.text_lines(data, rect)
            painter.setFont(font)
            painter.setPen(QColor(data["textColor"]))
            for text, position in lines:
                painter.drawText(rect.topLeft() + position, text)
            painter.restore()
        for child in node["children"]:
            self.paint_node(painter, child, resolution)
        painter.restore()

    def paintEvent(self, event):
        started = time.perf_counter()
        painter = QPainter(self)
        painter.setClipRegion(event.region())
        painter.fillRect(self.rect(), QColor("#0b0d12"))
        painter.setRenderHint(QPainter.RenderHint.Antialiasing)
        scale, offset = self.viewport()
        painter.translate(offset)
        painter.scale(scale, scale)
        width, height = self.scene["size"]
        painter.setClipRect(QRectF(0, 0, width, height), Qt.ClipOperation.IntersectClip)
        painter.fillRect(QRectF(0, 0, width, height), QColor(self.scene["background"]))
        if self.root_node:
            self.paint_node(painter, self.root_node, scale * self.devicePixelRatioF())
        painter.end()
        self.paint_calls += 1
        self.last_paint_ms = (time.perf_counter() - started) * 1000

    def hit_node(self, node, position):
        data = node["data"]
        if data["hidden"] or data["alpha"] <= 0.01 or not data["userInteractionEnabled"] or not node["rect"].contains(position):
            return None
        for child in reversed(node["children"]):
            target = self.hit_node(child, position)
            if target:
                return target
        return node

    def resizeEvent(self, event):
        self.layer_cache.clear()
        super().resizeEvent(event)

    def hit_button(self, position):
        if self.busy or not self.root_node:
            return None
        node = self.hit_node(self.root_node, self.widget_to_scene(position))
        if node and "action" in node["data"] and node["data"]["enabled"]:
            return node["data"]["address"]
        return None

    def update_button(self, address):
        if address in self.nodes:
            self.layer_cache.clear()
            scale, offset = self.viewport()
            rect = self.nodes[address]["rect"]
            self.update(QRectF(offset.x() + rect.x() * scale, offset.y() + rect.y() * scale,
                               rect.width() * scale, rect.height() * scale).toAlignedRect())

    def mousePressEvent(self, event):
        if event.button() == Qt.MouseButton.LeftButton:
            self.pressed = self.hit_button(event.position())
            self.update_button(self.pressed)

    def mouseReleaseEvent(self, event):
        if event.button() != Qt.MouseButton.LeftButton:
            return
        selected, self.pressed = self.pressed, None
        self.update_button(selected)
        if selected and selected == self.hit_button(event.position()):
            self.busy = True
            self.activated.emit(selected)
