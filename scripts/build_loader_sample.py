"""Build a real IPA containing two dependent ARM64 framework images."""
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import stat
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def build(name, sources, kind, framework_parent=None):
    root = ROOT / ".build" / "loader-sample"
    folder = root / name
    folder.mkdir(parents=True, exist_ok=True)
    if isinstance(sources, str):
        sources = [sources]
    for source in sources:
        shutil.copy2(ROOT / "samples" / "frameworks" / source, root / source)
    source_paths = " ".join("../" + source for source in sources)
    flags = f'-F"{framework_parent.as_posix()}" -framework ProbeLeaf' if framework_parent else ""
    if name == "ProbeFramework":
        # AuditMissingWeakFunction is an intentionally absent weak import.
        flags += " -Wl,-undefined,dynamic_lookup"
    text = f'''TARGET := iphone:clang:16.5:14.0
ARCHS = arm64
include $(THEOS)/makefiles/common.mk
{kind.upper()}_NAME = {name}
{name}_FILES = {source_paths}
{name}_FRAMEWORKS = Foundation {'UIKit' if kind == 'application' else ''}
{name}_CFLAGS = -fno-objc-arc -fno-stack-protector -fblocks -O1
{name}_LDFLAGS = -Wl,-no_fixup_chains {flags}
{name}_INSTALL_PATH = @rpath
include $(THEOS)/makefiles/{kind}.mk
'''
    (folder / "Makefile").write_text(text, encoding="utf-8")
    info = {"CFBundleIdentifier": "local.ipaworkbench." + name.lower(),
            "CFBundleExecutable": name, "CFBundleName": name,
            "CFBundlePackageType": "APPL" if kind == "application" else "FMWK",
            "CFBundleVersion": "1", "MinimumOSVersion": "14.0",
            "CFBundleSupportedPlatforms": ["iPhoneOS"]}
    if name == "ProbeFramework":
        info["NSPrincipalClass"] = name
    if kind == "application":
        info["CFBundleDisplayName"] = "动态框架"
        info["UIDeviceFamily"] = [1, 2]
        info["UILaunchScreen"] = {}
    (folder / "Info.plist").write_bytes(plistlib.dumps(info))
    subprocess.run(["make", "-C", str(folder), "all", "DEBUG=1"], check=True)
    extension = ".app" if kind == "application" else ".framework"
    bundle = next((folder / ".theos" / "obj").rglob(name + extension))
    return bundle, info


def main():
    leaf, leaf_info = build("ProbeLeaf", "leaf.c", "framework")
    framework, framework_info = build("ProbeFramework", ["framework.m", "semantics.m", "audit.m", "cxx_probe.cpp", "abi_probe.m"], "framework", leaf.parent)
    app, app_info = build("ProbeDynamic", ["app.m", "dispatch_probe.m", "operation_probe.m", "system_probe.c", "uikit_probe.m", "defaults_probe.m", "files_probe.c", "stdio_probe.c", "data_probe.m", "sandbox_probe.m", "sandbox_files_probe.c", "locale_probe.c", "tls_probe.c", "vm_probe.c", "stdio_write_probe.c", "atomic_probe.c", "semaphore_probe.c", "signal_probe.c", "locale_foundation_probe.m", "charset_probe.m", "strings_probe.m"], "application")
    destination = ROOT / "app" / "apps" / "ProbeDynamic.ipa"
    with zipfile.ZipFile(destination, "w", zipfile.ZIP_DEFLATED) as archive:
        for bundle, info, prefix in ((app, app_info, "Payload/ProbeDynamic.app"),
                                     (leaf, leaf_info, "Payload/ProbeDynamic.app/Frameworks/ProbeLeaf.framework"),
                                     (framework, framework_info, "Payload/ProbeDynamic.app/Frameworks/ProbeFramework.framework")):
            archive.writestr(prefix + "/Info.plist", plistlib.dumps(info))
            for path in bundle.rglob("*"):
                if path.is_file() and path.name != "Info.plist":
                    archive.write(path, prefix + "/" + path.relative_to(bundle).as_posix())
        for path in sorted((ROOT / "samples" / "frameworks" / "resources").rglob("*")):
            if path.is_file():
                archive.write(path, "Payload/ProbeDynamic.app/Fixtures/" + path.relative_to(ROOT / "samples" / "frameworks" / "resources").as_posix())
        link = zipfile.ZipInfo("Payload/ProbeDynamic.app/fixture-link")
        link.create_system = 3
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        archive.writestr(link, b"Fixtures/io-fixture.bin")
    manifest_path = destination.parent / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest = [item for item in manifest if item["file"] != destination.name]
    manifest.append({"name": "动态框架", "file": destination.name, "architecture": "arm64", "platform": "iOS",
                     "source": "samples/frameworks/", "sha256": hashlib.sha256(destination.read_bytes()).hexdigest()})
    manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    print("Built", destination)


if __name__ == "__main__":
    main()
