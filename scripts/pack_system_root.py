"""Pack a mounted firmware system volume, preserving POSIX links and modes.

Run on macOS against the read-only OS image mount. Output contains only system
trees, never a live device's data volume.
"""
from __future__ import annotations

import argparse
import plistlib
import tarfile
from pathlib import Path

TREES = ("System", "Library", "usr", "bin", "sbin", "private/etc")


def pack(root: Path, output: Path) -> None:
    root = root.resolve()
    if not (root / "System/Library/CoreServices/SystemVersion.plist").is_file():
        raise ValueError("Select the root of a mounted iOS system volume")
    version = plistlib.loads((root / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
    if version.get("ProductBuildVersion") != "21D61":
        raise ValueError("Expected iOS build 21D61")
    if output.exists():
        raise FileExistsError(output)
    if output.resolve().is_relative_to(root):
        raise ValueError("Write the archive outside the mounted system volume")
    output.parent.mkdir(parents=True, exist_ok=True)
    def selected(info: tarfile.TarInfo) -> tarfile.TarInfo | None:
        parts = Path(info.name).parts
        if any(part.startswith("._") for part in parts):
            return None
        if info.name.startswith(("System/Volumes/Data/", "private/var/")):
            return None
        return info
    pending = output.with_name(output.name + ".partial")
    try:
        with tarfile.open(pending, "w", format=tarfile.PAX_FORMAT, dereference=False) as archive:
            for relative in TREES:
                path = root / relative
                if path.exists() or path.is_symlink():
                    archive.add(path, arcname=relative, filter=selected)
            for relative in ("etc", "var", "tmp"):
                path = root / relative
                if path.is_symlink():
                    archive.add(path, arcname=relative, recursive=False)
        pending.rename(output)
    finally:
        pending.unlink(missing_ok=True)
    print("Created", output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    pack(args.root, args.output)
