"""Launch a Unity IPA with the workspace's native core and 21D61 system image."""
import ctypes
from dataclasses import asdict
import json
from pathlib import Path
import subprocess
import tempfile

from settings import load_settings


def monitor_hz():
    """Refresh rate of the primary Windows display, 0 when unknown."""
    user, gdi = ctypes.windll.user32, ctypes.windll.gdi32
    user.GetDC.restype = ctypes.c_void_p
    user.ReleaseDC.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    gdi.GetDeviceCaps.argtypes = [ctypes.c_void_p, ctypes.c_int]
    context = user.GetDC(None)
    if not context:
        return 0
    try:
        rate = gdi.GetDeviceCaps(context, 116)  # VREFRESH; 0 and 1 mean the hardware default
    finally:
        user.ReleaseDC(None, context)
    return rate if rate > 1 else 0


def play(path, root, info, *, hidden=False, timeout_ms=None):
    root = Path(root).resolve()
    build = root.parent / ".build"
    cache = build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"
    runner = build / "native/Release/ipa-runner.exe"
    scene = build / "native-guest/SceneHost.app"
    shim = build / "native-guest/IPAShim.dylib"
    for dependency in (runner, scene / "SceneHost", shim, cache):
        if not dependency.is_file():
            raise FileNotFoundError(f"缺少本地原生运行组件 {dependency}")
    bundle = info.get("CFBundleIdentifier")
    if not isinstance(bundle, str) or not bundle or "\0" in bundle:
        raise ValueError("原生场景启动需要有效的 CFBundleIdentifier")
    settings = asdict(load_settings(root))
    if settings["unlock_frame_rate"]:
        settings["refresh_hz"] = max(settings["refresh_hz"], min(240, monitor_hz()))
    key = "UISupportedInterfaceOrientations"
    orientations = info.get(key + "~ipad", info.get(key)) if settings["profile"] == "ipad" else info.get(key)
    if isinstance(orientations, list):
        allowed = {value for value in orientations if isinstance(value, str)}
        for direction in ("Landscape", "Portrait"):
            if allowed and all(value.startswith("UIInterfaceOrientation" + direction) for value in allowed):
                settings["orientation"] = direction.lower()
    logs = root / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ipa-display-") as directory, tempfile.NamedTemporaryFile(
        prefix="native-", suffix=".log", dir=logs, delete=False
    ) as log:
        config = Path(directory) / "settings.json"
        config.write_text(json.dumps(settings), encoding="utf8")
        report = Path(log.name).with_suffix(".json")
        state = root / "sandboxes" / "native-devices" / settings["profile"]
        command = [runner, scene, "--client-app", Path(path).resolve(), "--dyld-cache", cache, "--dyld-start",
                   "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
                   "--hidden-window" if hidden else "--window", "--display-settings", config,
                   "--device-state", state, "--report", report, "--fast-faults", "--host-cache", build / "host-cache"]
        if timeout_ms is not None:
            command.extend(["--exec-timeout-ms", str(timeout_ms)])
        completed = subprocess.run([*command, "--", bundle], stdout=log, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
    return completed.returncode, report
