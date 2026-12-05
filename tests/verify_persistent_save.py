"""Run independent 21D61 guest processes against two devices and two app IDs."""
import argparse
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def verify(runner, cache):
    app = build_system_sample("NativePersistentSave", "persistent_save.c", "-lsqlite3")
    with tempfile.TemporaryDirectory(dir=ROOT / ".build/native-tests") as directory:
        base = Path(directory)
        second = base / "Second.app"
        shutil.copytree(app, second)
        manifest = second / "Info.plist"
        info = plistlib.loads(manifest.read_bytes())
        info["CFBundleIdentifier"] += ".other"
        manifest.write_bytes(plistlib.dumps(info))
        homes = []
        for fixture, device, action, marker in [
            (app, "first", "empty", "fresh isolated"),
            (app, "first", "write", "SQL commit saved"),
            (app, "second", "empty", "fresh isolated"),
            (second, "first", "empty", "fresh isolated"),
            (app, "first", "read", "SQLite sum 42 and integrity"),
        ]:
            result = subprocess.run([runner, fixture, "--dyld-cache", cache, "--dyld-start", "--device-state", base/device,
                                     "--", action], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=90)
            print(result.stdout + result.stderr, flush=True)
            match = re.search(r"^container (\S+)$", result.stdout, re.M)
            if result.returncode or marker not in result.stdout or not match:
                raise RuntimeError(f"{device}/{fixture.name}/{action} failed with exit {result.returncode}")
            homes.append(match[1])
        if homes[0] != homes[1] or homes[0] != homes[4] or len(set(homes)) != 3:
            raise RuntimeError("application container UUID isolation or stability failed")
    print("Five guest launches verified application and device isolation and restart durability.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    args = parser.parse_args()
    verify(args.runner.resolve(), args.cache.resolve())
