"""Verify real dyld startup injection in an ordinary app and the published Studio manager."""
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import zipfile
import hashlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from build_native_samples import VARIANTS, clang, run


def main():
    fixtures = ROOT / ".build/native-tests/studio-debug"
    fixtures.mkdir(parents=True, exist_ok=True)
    host = build_system_sample("StudioDebugHost", "studio_debug_host.m", "-framework", "Foundation", "-fobjc-arc")
    plist = plistlib.loads((host / "Info.plist").read_bytes())
    with zipfile.ZipFile(fixtures / "probe.ipa", "w") as archive:
        archive.writestr(f"Payload/{host.name}/Info.plist", plistlib.dumps(plist))
        archive.write(host / host.stem, f"Payload/{host.name}/{host.stem}")
    for name, value in (("Timing", 17), ("Layout", 29)):
        run(clang(VARIANTS["legacy"], "-dynamiclib", "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
                  "-Wl,-install_name,@rpath/" + name + ".dylib", "-DPROBE_VALUE=" + str(value),
                  "-DPROBE_NAME=studio_debug_" + name,
                  str(ROOT / "samples/native/studio_debug_plugin.c"), "-o", str(fixtures / (name + ".dylib"))))
    original = {path: hashlib.sha256(path.read_bytes()).hexdigest()
                for path in (fixtures / "probe.ipa", host / host.stem)}
    subprocess.run([ROOT / "app/IPAStudio/IPAStudio.exe", "--self-test", "--test-plugin-directory", fixtures],
                   cwd=ROOT, env={**os.environ, "QT_QPA_PLATFORM": "offscreen"}, timeout=90, check=True)
    assert all(hashlib.sha256(path.read_bytes()).hexdigest() == digest for path, digest in original.items())
    print("Dyld constructors before main, client-only injection, removal, invalid inputs, dialog and unchanged originals verified.")


if __name__ == "__main__":
    main()
