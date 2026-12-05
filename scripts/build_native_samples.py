"""Builds the native-runner guest test apps from samples/native/ with the local
Theos iOS clang + ld64.lld and the iPhoneOS SDK.

Each app is built twice:
  legacy  -> arm64-apple-ios14.0, classic dyld_info rebase/bind opcodes
  chained -> arm64-apple-ios16.0, LC_DYLD_CHAINED_FIXUPS (DYLD_CHAINED_PTR_64*)
Output: .build/native-tests/<variant>/<App>.app (unpacked bundles; the runner
accepts .app folders as well as .ipa files).
"""
from __future__ import annotations

import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path
from build_cpu import run_build

ROOT = Path(__file__).resolve().parents[1]
SAMPLES = ROOT / "samples" / "native"
OUT = ROOT / ".build" / "native-tests"
def find_theos() -> Path:
    """Use a configured TheosMake installation without machine-specific paths."""
    for name in ("THEOS_HOME", "THEOSMAKE_HOME", "THEOS"):
        value = os.environ.get(name)
        if value:
            path = Path(value).expanduser()
            if name == "THEOS" and path.name.lower() == "theos":
                path = path.parent
            return path
    return Path.home() / "AppData" / "Local" / "TheosMake"


THEOS = find_theos()
BIN = THEOS / "toolchain" / "windows" / "iphone" / "bin"
SDK = Path(os.environ.get("IPHONEOS_SDK", str(THEOS / "theos" / "sdks" / "iPhoneOS16.5.sdk")))

VARIANTS = {
    "legacy": {"target": "arm64-apple-ios14.0", "ld": ["-Wl,-no_fixup_chains"]},
    "chained": {"target": "arm64-apple-ios16.0", "ld": ["-Wl,-fixup_chains"]},
}


def run(cmd: list[str]) -> None:
    result = run_build(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(" ".join(cmd) + "\n" + result.stdout + result.stderr)
        raise SystemExit(f"command failed: {cmd[0]}")


def clang(variant: dict, *args: str) -> list[str]:
    return [str(BIN / "clang.exe"), "-target", variant["target"], "-isysroot", str(SDK), "-fuse-ld=lld",
            "-O2", "-Wall", "-Werror", *args]


def info_plist(app: Path, executable: str) -> None:
    data = {
        "CFBundleExecutable": executable,
        "CFBundleIdentifier": f"dev.ipaworkbench.native.{executable.lower()}",
        "CFBundleName": executable,
        "CFBundleVersion": "1",
        "CFBundleShortVersionString": "1.0",
        "MinimumOSVersion": "14.0",
    }
    (app / "Info.plist").write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))


def disassembly_counts(binary: Path) -> dict[str, int]:
    result = subprocess.run([str(BIN / "otool.exe"), "-tv", str(binary)], capture_output=True, text=True)
    counts = {"exclusive": 0, "lse_ldop_swp": 0, "lse_cas": 0}
    for line in result.stdout.lower().splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        op = parts[1]
        if op in ("ldxr", "ldaxr", "stxr", "stlxr"):
            counts["exclusive"] += 1
        elif op == ".long":  # llvm-otool prints LSE encodings it cannot decode as raw words
            word = int(parts[2].strip(), 16)
            if word & 0x3F200C00 == 0x38200000:
                counts["lse_ldop_swp"] += 1
            elif word & 0x3FA07C00 == 0x08A07C00:
                counts["lse_cas"] += 1
    return counts


def build_hello(out: Path, variant: dict, linker_flags: tuple[str, ...] = ()) -> Path:
    app = out / "NativeHello.app"
    fw_dir = app / "Frameworks" / "ProbeNative.framework"
    fw_dir.mkdir(parents=True, exist_ok=True)
    fw = fw_dir / "ProbeNative"
    run(clang(variant, "-dynamiclib", "-install_name", "@rpath/ProbeNative.framework/ProbeNative",
              *variant["ld"], *linker_flags, str(SAMPLES / "probe_framework.c"), "-o", str(fw)))
    (fw_dir / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": "ProbeNative",
                                                        "CFBundleIdentifier": "dev.ipaworkbench.native.framework"}))
    run(clang(variant, "-I", str(SAMPLES), *variant["ld"], *linker_flags, "-Wl,-rpath,@executable_path/Frameworks",
              "-Wl,-U,_CFRelease", str(SAMPLES / "hello.c"), str(SAMPLES / "probes.c"), str(fw),
              "-o", str(app / "NativeHello")))
    info_plist(app, "NativeHello")
    return app


def build_variant(name: str, variant: dict, obj: Path) -> dict:
    out = OUT / name
    if out.exists():
        shutil.rmtree(out)
    built = {"NativeHello": str(build_hello(out, variant))}

    # NativeThreads: exclusive-monitor atomics (default arm64 = no LSE).
    app = out / "NativeThreads.app"
    app.mkdir(parents=True)
    run(clang(variant, *variant["ld"], str(SAMPLES / "threads.c"), "-o", str(app / "NativeThreads")))
    info_plist(app, "NativeThreads")
    built["NativeThreads"] = str(app)
    built["NativeThreads.isa"] = disassembly_counts(app / "NativeThreads")

    # NativeThreadsLSE: same source with ARMv8.1 LSE atomics (apple-a12).
    app = out / "NativeThreadsLSE.app"
    app.mkdir(parents=True)
    run(clang(variant, "-mcpu=apple-a12", *variant["ld"], str(SAMPLES / "threads.c"), "-o",
              str(app / "NativeThreadsLSE")))
    info_plist(app, "NativeThreadsLSE")
    built["NativeThreadsLSE"] = str(app)
    built["NativeThreadsLSE.isa"] = disassembly_counts(app / "NativeThreadsLSE")
    return built


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    for tool in (BIN / "clang.exe", SDK):
        if not tool.exists():
            raise SystemExit(f"missing {tool}")
    OUT.mkdir(parents=True, exist_ok=True)
    manifest = {name: build_variant(name, v, OUT / name) for name, v in VARIANTS.items()}
    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(json.dumps(manifest, indent=2))


if __name__ == "__main__":
    main()
