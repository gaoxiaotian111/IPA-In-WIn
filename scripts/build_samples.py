"""Build genuine iPhone ARM64 UIKit applications using the local Theos toolchain."""
import hashlib
import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[1]
SAMPLES = [
    ("ProbeCounter", "计数器", 1),
    ("ProbeColors", "颜色切换", 2),
    ("ProbeMath", "算术实验", 3),
    ("ProbeUIKit", "UIKit 渲染", 4),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--only", choices=[sample[0] for sample in SAMPLES])
    args = parser.parse_args()
    if "THEOS" not in os.environ:
        raise RuntimeError("请先启用本机 TheosMake 环境，使 THEOS 环境变量可用")
    output = ROOT / "app" / "apps"
    output.mkdir(parents=True, exist_ok=True)
    build_root = ROOT / ".build" / "samples"
    build_root.mkdir(parents=True, exist_ok=True)
    (build_root / "main.m").write_bytes((ROOT / "samples" / "main.m").read_bytes())
    (build_root / "rendering.m").write_bytes((ROOT / "samples" / "rendering.m").read_bytes())
    manifest_path = output / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.exists() else []
    for name, title, kind in SAMPLES:
        if args.only and name != args.only:
            continue
        source = "rendering.m" if kind == 4 else "main.m"
        folder = build_root / name
        folder.mkdir(exist_ok=True)
        makefile = f"""TARGET := iphone:clang:16.5:14.0
ARCHS = arm64
include $(THEOS)/makefiles/common.mk
APPLICATION_NAME = {name}
{name}_FILES = ../{source}
{name}_FRAMEWORKS = UIKit Foundation
{name}_CFLAGS = -DDEMO_KIND={kind} -fno-objc-arc -fno-stack-protector -O1
{name}_LDFLAGS = -Wl,-no_fixup_chains
include $(THEOS)/makefiles/application.mk
"""
        (folder / "Makefile").write_text(makefile, encoding="utf-8")
        info = {
            "CFBundleExecutable": name,
            "CFBundleIdentifier": "local.ipaworkbench." + name.lower(),
            "CFBundleName": name,
            "CFBundleDisplayName": title,
            "CFBundleVersion": "1",
            "CFBundleShortVersionString": "0.1",
            "CFBundlePackageType": "APPL",
            "CFBundleSupportedPlatforms": ["iPhoneOS"],
            "DTPlatformName": "iphoneos",
            "MinimumOSVersion": "14.0",
            "UIDeviceFamily": [1, 2],
            "UILaunchScreen": {},
            "UISupportedInterfaceOrientations": ["UIInterfaceOrientationPortrait"],
        }
        (folder / "Info.plist").write_bytes(plistlib.dumps(info))
        subprocess.run(["make", "-C", str(folder), "all", "DEBUG=1"], check=True)
        candidates = list((folder / ".theos" / "obj").rglob(name + ".app"))
        if not candidates:
            raise RuntimeError(f"Theos did not produce {name}.app")
        app = candidates[0]
        # Keep one deterministic copy of the input apps beside the runner.
        ipa = output / (name + ".ipa")
        with zipfile.ZipFile(ipa, "w", zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("Payload/" + name + ".app/Info.plist", plistlib.dumps(info))
            for path in sorted(app.rglob("*")):
                if path.is_file() and path.name != "Info.plist":
                    archive.write(path, "Payload/" + name + ".app/" + path.relative_to(app).as_posix())
        manifest = [entry for entry in manifest if entry["file"] != ipa.name]
        manifest.append({"name": title, "file": ipa.name,
                         "sha256": hashlib.sha256(ipa.read_bytes()).hexdigest(),
                         "architecture": "arm64", "platform": "iOS", "source": "samples/" + source})
        print("Built", ipa)
    (output / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
