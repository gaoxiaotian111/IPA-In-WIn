"""Load the user's local PingFang collection once per process."""
from pathlib import Path

from PySide6.QtGui import QFontDatabase

_loaded = {}


def load_ui_font(root):
    path = Path(root) / "fonts" / "PingFang.ttc"
    if path.exists():
        key = (str(path.resolve()), path.stat().st_mtime_ns)
        if key not in _loaded:
            identifier = QFontDatabase.addApplicationFont(str(path))
            _loaded[key] = list(QFontDatabase.applicationFontFamilies(identifier)) if identifier >= 0 else []
        families = _loaded[key]
    else:
        families = list(QFontDatabase.families())
    for family in ("PingFang SC", ".PingFang SC", "苹方-简"):
        if family in families:
            return {"family": family, "pingfang": True}
    return {"family": "Segoe UI", "pingfang": False}
