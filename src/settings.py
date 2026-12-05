"""Validated display profiles shared by the library, player and runtime."""
from dataclasses import asdict, dataclass
import json
from pathlib import Path

# Logical points, not physical pixels. These presets do not spoof device hardware.
PROFILES = json.loads(Path(__file__).with_name("display_profiles.json").read_text(encoding="utf-8"))["profiles"]


@dataclass(frozen=True)
class DisplaySettings:
    profile: str = "iphone13"
    orientation: str = "portrait"
    width: int = 390
    height: int = 844
    window_scale: float = 0.8
    refresh_hz: int = 60
    unlock_frame_rate: bool = True  # native apps run at the screen's rate, not at the limit they ask for

    def __post_init__(self):
        if self.profile not in PROFILES or self.orientation not in ("portrait", "landscape"):
            raise ValueError("未知显示设备或屏幕方向")
        if any(type(value) is not int or not 240 <= value <= 2048 for value in (self.width, self.height)):
            raise ValueError("逻辑宽高必须是 240–2048 的整数")
        if not isinstance(self.window_scale, (int, float)) or not 0.25 <= self.window_scale <= 2:
            raise ValueError("窗口缩放必须介于 25% 和 200%")
        if type(self.refresh_hz) is not int or not 24 <= self.refresh_hz <= 240:
            raise ValueError("虚拟屏幕刷新率必须是 24–240 Hz 的整数")
        if type(self.unlock_frame_rate) is not bool:
            raise ValueError("解除帧率上限必须是布尔值")

    @property
    def size(self):
        _, width, height, _ = PROFILES[self.profile]
        if self.profile == "custom":
            width, height = self.width, self.height
        short, long = sorted((width, height))
        return (short, long) if self.orientation == "portrait" else (long, short)

    @property
    def pixel_scale(self):
        return PROFILES[self.profile][3]

    @property
    def summary(self):
        width, height = self.size
        return f"{width} × {height} pt · {width / height:.3f}:1 · 窗口 {self.window_scale:.0%}"


def load_settings(root):
    path = Path(root) / "settings.json"
    if not path.exists():
        return DisplaySettings()
    data = json.loads(path.read_text(encoding="utf-8"))
    return DisplaySettings(**data)


def save_settings(root, settings):
    path = Path(root) / "settings.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(asdict(settings), ensure_ascii=False, indent=2), encoding="utf-8")
    temporary.replace(path)
