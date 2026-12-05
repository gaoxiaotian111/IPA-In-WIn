"""Fetch pinned source dependencies; apply the project's dynarmic patches."""
from __future__ import annotations

import argparse
import hashlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGES = (
    ("dynarmic-a41c380", "dynarmic-a41c380.tar.gz",
     "https://codeload.github.com/lioncash/dynarmic/tar.gz/a41c380",
     "c12341f5f805f7177f19cfd1908de4fbb8f1334dc465812e9c7774746a66e7b8"),
    ("boost_1_86_0", "boost_1_86_0.tar.gz",
     "https://archives.boost.io/release/1.86.0/source/boost_1_86_0.tar.gz",
     "2575e74ffc3ef1cd0babac2c1ee8bdb5782a0ee672b1912da40e5b4b591ca01f"),
    ("miniz", "miniz-3.1.2.zip",
     "https://github.com/richgel999/miniz/releases/download/3.1.2/miniz-3.1.2.zip",
     "f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a"),
)


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def prepare(archive_dir: Path | None = None) -> None:
    deps = ROOT / ".build/native-deps"
    downloads = deps / "dl"
    downloads.mkdir(parents=True, exist_ok=True)
    for name, filename, url, expected in PACKAGES:
        archive = downloads / filename
        if not archive.exists():
            with tempfile.NamedTemporaryFile(dir=downloads, delete=False) as temp:
                pending = Path(temp.name)
                try:
                    if archive_dir is not None:
                        with (archive_dir / filename).open("rb") as source:
                            shutil.copyfileobj(source, temp)
                    else:
                        print("Downloading", filename, flush=True)
                        request = urllib.request.Request(url, headers={"User-Agent": "IPAStudio-source-setup"})
                        with urllib.request.urlopen(request, timeout=90) as source:
                            shutil.copyfileobj(source, temp)
                except BaseException:
                    temp.close()
                    pending.unlink(missing_ok=True)
                    raise
            if digest(pending) != expected:
                pending.unlink()
                raise ValueError(f"SHA-256 mismatch: {filename}")
            pending.rename(archive)
        if digest(archive) != expected:
            raise ValueError(f"SHA-256 mismatch: {archive}")
        target = deps / name
        marker = target / ".ipa-source-archive-sha256"
        if marker.is_file() and marker.read_text().strip() == expected:
            print("Ready", name, flush=True)
            continue
        if target.exists():
            raise FileExistsError(f"Unmanaged dependency exists: {target}; use a fresh source checkout")
        with tempfile.TemporaryDirectory(dir=deps, prefix="source-unpack-") as scratch:
            stage = Path(scratch)
            if filename.endswith(".zip"):
                with zipfile.ZipFile(archive) as bundle:
                    for item in bundle.infolist():
                        path = stage / item.filename
                        if not path.resolve().is_relative_to(stage.resolve()):
                            raise ValueError("ZIP member outside destination")
                    bundle.extractall(stage)
                stage.rename(target)
                # The context manager removes the old, now absent scratch path.
            else:
                with tarfile.open(archive) as bundle:
                    members = None
                    if name == "boost_1_86_0":
                        # Only headers and their license are required. Upstream
                        # documentation contains paths longer than MAX_PATH.
                        members = (item for item in bundle if
                                   item.name in (name, name + "/LICENSE_1_0.txt") or
                                   item.name.startswith(name + "/boost/"))
                    bundle.extractall(stage, members=members, filter="data")
                (stage / name).rename(target)
        marker.write_text(expected + "\n", encoding="utf-8")
    subprocess.run([sys.executable, str(ROOT / "scripts/patch_dynarmic.py")], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", type=Path, help="Use an existing directory of the three pinned archives")
    prepare(parser.parse_args().archives)
