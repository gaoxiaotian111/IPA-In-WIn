"""Offline compatibility inventory for an IPA and its embedded frameworks."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import struct
import sys
import time
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src"))
from runtime.macho import MachO
from runtime.package import read_ipa


def inspect_binary(data, name):
    started = time.perf_counter()
    record = {"path": name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    try:
        selected = MachO._select_slice(data)
        _, cpu, subtype, kind, commands, length, _, _ = struct.unpack_from("<8I", selected)
        record.update(cpu=hex(cpu), subtype=hex(subtype), file_type=kind, encrypted=False, dylibs=[])
        offset = 32
        for _ in range(commands):
            command, size = struct.unpack_from("<II", selected, offset)
            if size < 8 or offset + size > 32 + length:
                raise ValueError("Load command exceeds declared range")
            if command in (0xC, 0x80000018, 0x8000001F, 0x80000023):
                start = offset + struct.unpack_from("<I", selected, offset + 8)[0]
                end = selected.find(b"\0", start, offset + size)
                record["dylibs"].append(selected[start:end].decode("utf-8", "replace"))
            elif command in (0x21, 0x2C):
                record["cryptid"] = struct.unpack_from("<I", selected, offset + 16)[0]
                record["encrypted"] = record["cryptid"] != 0
            offset += size
        image = MachO(data)
        imports = sorted({symbol for _, symbol, _ in image.bindings()})
        record.update(accepted=True, defined_symbols=len(image.symbols), imports=imports,
                      graphics_imports=[symbol for symbol in imports if re.search(r"Metal|MTL|EAGL|^_gl[A-Z]", symbol)])
    except Exception as exc:
        record.update(accepted=False, reason=str(exc))
    record["inspect_seconds"] = time.perf_counter() - started
    return record


def inspect_ipa(path, start=False, app_root=None):
    path = Path(path)
    info, data = read_ipa(path)
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    result = {"ipa": str(path.resolve()), "sha256": digest, "bytes": path.stat().st_size,
              "bundle": info.get("CFBundleIdentifier"), "version": info.get("CFBundleShortVersionString"),
              "minimum_ios": info.get("MinimumOSVersion"),
              "required_capabilities": info.get("UIRequiredDeviceCapabilities"), "binaries": []}
    result["binaries"].append(inspect_binary(data, info["CFBundleExecutable"]))
    with zipfile.ZipFile(path) as archive:
        for name in archive.namelist():
            if re.fullmatch(r"Payload/[^/]+\.app/Frameworks/[^/]+\.framework/Info\.plist", name):
                metadata = plistlib.loads(archive.read(name))
                executable = name.rsplit("/", 1)[0] + "/" + metadata["CFBundleExecutable"]
                result["binaries"].append(inspect_binary(archive.read(executable), executable))
    if start:
        from runtime.engine import Runtime
        from runtime.sandbox import AppSandbox
        runtime = None
        try:
            app_root = app_root or Path(__file__).resolve().parents[1] / ".build" / "compatibility"
            runtime = Runtime(path, sandbox=AppSandbox.for_ipa(app_root, path))
            runtime.start()
            result["startup"] = {"passed": True, "report": runtime.report()}
        except Exception as exc:
            result["startup"] = {"passed": False, "reason": str(exc),
                                 "report": runtime.report() if runtime else None}
        finally:
            if runtime:
                runtime.close()
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("ipa", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--start", action="store_true")
    parser.add_argument("--app-root", type=Path, help="Persistent diagnostic app data root (defaults to .build/compatibility)")
    args = parser.parse_args()
    result = inspect_ipa(args.ipa, args.start, args.app_root)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("Inspected", len(result["binaries"]), "binaries; report:", args.output)
    for binary in result["binaries"]:
        print(Path(binary["path"]).name, "accepted=" + str(binary["accepted"]),
              "seconds=" + str(round(binary["inspect_seconds"], 3)), binary.get("reason", ""))
    if "startup" in result:
        print("Startup:", result["startup"].get("reason", "passed"))
