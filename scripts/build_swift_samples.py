"""Build an actual iPhone Swift probe with the existing Theos Swift adapter."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def find_launcher(explicit=None):
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise FileNotFoundError(path)
        return path
    installed = Path(os.environ.get("THEOSMAKE_HOME", ""))
    if (installed / "bin" / "swiftc.exe").is_file():
        return installed / "shims" / "make.exe"
    candidate = Path.home() / "Desktop" / "TheosMake" / "development" / "swift-v0.1.0" / "make-swift.cmd"
    if candidate.is_file():
        return candidate
    raise RuntimeError("没有发现 Theos Swift 入口，请用 --make 指定已配置的 make-swift.cmd 或 make.exe")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--make", type=Path)
    parser.add_argument("--swiftc", type=Path)
    args = parser.parse_args()
    launcher = find_launcher(args.make).resolve()
    if args.swiftc:
        compiler = args.swiftc.resolve()
    elif launcher.suffix.lower() == ".cmd":
        compiler = launcher.parents[2] / ".work" / "swift-v0.1.0" / "runtime" / "bin" / "swiftc.exe"
    else:
        compiler = launcher.parent.parent / "bin" / "swiftc.exe"
    version = subprocess.run([str(compiler), "--version"], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, check=True, timeout=30)
    compiler_version = version.stdout.decode("utf-8", "replace").strip()
    folder = ROOT / ".build" / "samples" / "ProbeSwift"
    reports = ROOT / ".build" / "reports"
    folder.mkdir(parents=True, exist_ok=True)
    reports.mkdir(parents=True, exist_ok=True)
    for name in ("swift_app.m", "swift_logic.swift"):
        shutil.copy2(ROOT / "samples" / name, folder / name)
    makefile = """TARGET := iphone:clang:16.5:14.0
ARCHS = arm64
THEOSMAKE_COMPILER = standard
SWIFT_OPTFLAG = -O -num-threads 1
include $(THEOS)/makefiles/common.mk
APPLICATION_NAME = ProbeSwift
ProbeSwift_FILES = swift_app.m swift_logic.swift
ProbeSwift_FRAMEWORKS = UIKit Foundation
ProbeSwift_CFLAGS = -fno-objc-arc -fno-stack-protector -O1
ProbeSwift_SWIFTFLAGS = -O -runtime-compatibility-version none -Xfrontend -disable-autolinking-runtime-compatibility -Xfrontend -disable-autolinking-runtime-compatibility-dynamic-replacements
ProbeSwift_LDFLAGS = -Wl,-no_fixup_chains
include $(THEOS)/makefiles/application.mk
"""
    (folder / "Makefile").write_text(makefile, encoding="utf-8")
    info = {
        "CFBundleExecutable": "ProbeSwift", "CFBundleIdentifier": "local.ipaworkbench.probeswift",
        "CFBundleName": "ProbeSwift", "CFBundleDisplayName": "Swift 算术",
        "CFBundleVersion": "1", "CFBundleShortVersionString": "0.1",
        "CFBundlePackageType": "APPL", "CFBundleSupportedPlatforms": ["iPhoneOS"],
        "DTPlatformName": "iphoneos", "MinimumOSVersion": "14.0", "UIDeviceFamily": [1, 2],
        "UILaunchScreen": {}, "UISupportedInterfaceOrientations": ["UIInterfaceOrientationPortrait"],
    }
    (folder / "Info.plist").write_bytes(plistlib.dumps(info))
    command = [str(launcher), "-C", str(folder), "all", "FINALPACKAGE=1"]
    if launcher.suffix.lower() == ".cmd":
        command = [os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", *command]
    started = time.perf_counter()
    process = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=240)
    log = process.stdout.decode("utf-8", "replace")
    (reports / "swift-build.log").write_text(log, encoding="utf-8")
    if process.returncode:
        print(log[-7000:])
        raise RuntimeError(f"Swift 样本构建失败，退出码 {process.returncode}")
    candidates = sorted((folder / ".theos").rglob("ProbeSwift.app"), key=lambda p: (p / "ProbeSwift").stat().st_mtime_ns, reverse=True)
    if not candidates:
        raise RuntimeError("Theos 没有生成 ProbeSwift.app")
    app = candidates[0]
    destination = ROOT / "app" / "apps" / "ProbeSwift.ipa"
    destination.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(destination, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("Payload/ProbeSwift.app/Info.plist", plistlib.dumps(info))
        for path in sorted(app.rglob("*")):
            if path.is_file() and path.name != "Info.plist":
                archive.write(path, "Payload/ProbeSwift.app/" + path.relative_to(app).as_posix())
    binary = app / "ProbeSwift"
    sys.path.insert(0, str(ROOT / "src"))
    from runtime.macho import MachO
    image = MachO(binary.read_bytes())
    report = {
        "passed": True, "launcher": str(launcher), "command": command,
        "compiler": str(compiler), "compiler_version": compiler_version,
        "seconds": time.perf_counter() - started,
        "ipa": str(destination), "ipa_sha256": hashlib.sha256(destination.read_bytes()).hexdigest(),
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "swift_source_sha256": hashlib.sha256((folder / "swift_logic.swift").read_bytes()).hexdigest(),
        "architecture": "arm64", "platform": "iOS", "minimum_ios": "14.0",
        "exports": {name: hex(image.symbols[name]) for name in ("_ProbeSwiftArithmetic", "_ProbeSwiftFold")},
        "bound_imports": sorted({name for _, name, _ in image.bindings()}),
        "scope": "Swift integer leaf functions plus Objective-C/UIKit shell; no Swift objects or standard-library behavior tested",
    }
    (reports / "swift-build.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print("Built app/apps/ProbeSwift.ipa; log and metadata: .build/reports/swift-build.*")


if __name__ == "__main__":
    main()
