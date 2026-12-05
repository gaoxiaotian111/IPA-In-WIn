"""Inspect the pinned IPSW manifest and extract its system-image inputs."""
from __future__ import annotations

import argparse
import hashlib
import json
import plistlib
import shutil
import zipfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
EXPECTED_SHA256 = "696bb586dfe81b91b8690062826c8e8b2626074de1fb182e6e883550a2eb9fea"
COMPONENTS = ("OS", "Cryptex1,SystemOS", "StaticTrustCache", "Cryptex1,SystemTrustCache")


def inspect_manifest(raw: bytes) -> tuple[dict, dict]:
    manifest = plistlib.loads(raw)
    if (manifest.get("ProductVersion") != "17.3.1" or manifest.get("ProductBuildVersion") != "21D61"
            or "iPhone16,2" not in manifest.get("SupportedProductTypes", [])):
        raise ValueError("Expected iPhone16,2 / iOS 17.3.1 / 21D61")
    paths = {}
    for identity in manifest["BuildIdentities"]:
        entries = identity["Manifest"]
        if all(name in entries for name in COMPONENTS):
            paths = {name: entries[name]["Info"]["Path"] for name in COMPONENTS}
            break
    if not paths:
        raise ValueError("The manifest does not contain the required four components")
    return manifest, paths


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ipsw", type=Path)
    parser.add_argument("--list", action="store_true", help="Only list manifest paths; do not hash or extract the package")
    parser.add_argument("--output", type=Path, default=ROOT / ".build/firmware/21D61")
    args = parser.parse_args()
    with zipfile.ZipFile(args.ipsw) as archive:
        raw = archive.read("BuildManifest.plist")
        _, paths = inspect_manifest(raw)
        print(json.dumps(paths, indent=2, ensure_ascii=False))
        if args.list:
            return
        print("Verifying IPSW SHA-256", flush=True)
        with args.ipsw.open("rb") as source:
            if hashlib.file_digest(source, "sha256").hexdigest() != EXPECTED_SHA256:
                raise ValueError("IPSW SHA-256 differs from the documented Apple download")
        args.output.mkdir(parents=True, exist_ok=True)
        for member in ("BuildManifest.plist", *paths.values()):
            relative = PurePosixPath(member)
            if relative.is_absolute() or ".." in relative.parts or ":" in member or "\\" in member:
                raise ValueError("Invalid manifest path")
            target = args.output / Path(*relative.parts)
            if target.exists():
                raise FileExistsError(f"Input already exists: {target}; select a new --output directory")
            target.parent.mkdir(parents=True, exist_ok=True)
            pending = target.with_name(target.name + ".partial")
            try:
                with archive.open(member) as source, pending.open("xb") as destination:
                    shutil.copyfileobj(source, destination, 1024 * 1024)
                pending.rename(target)
            finally:
                pending.unlink(missing_ok=True)
            print("Extracted", member, flush=True)


if __name__ == "__main__":
    main()
