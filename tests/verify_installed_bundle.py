"""Compare the same guest reading a cached IPA and its IPA Studio installation."""
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def main():
    reports = ROOT / ".build/reports"
    app = build_system_sample("NativeInstalledBundle", "bundle_resource_probe.c", "-O2")
    runner = ROOT / ".build/native/Release/ipa-runner.exe"
    studio = ROOT / "app/IPAStudio/IPAStudio.exe"
    cache = ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"
    with tempfile.TemporaryDirectory(dir=reports) as tmp:
        work = Path(tmp)
        (work / "src").mkdir()
        (work / "app/apps").mkdir(parents=True)
        shutil.copyfile(ROOT / "src/display_profiles.json", work / "src/display_profiles.json")
        archive = work / "app/apps/probe.ipa"
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as output:
            prefix = "Payload/" + app.name + "/"
            for name in ("Info.plist", app.stem):
                output.write(app / name, prefix + name)
            for i in range(1100):
                output.writestr(prefix + f"assets/{i // 50}/file-{i}", b"x")
            output.writestr(prefix + "resource.dat", b"x" * (8 * 1024 * 1024))
            output.writestr(prefix + "marker.txt", b"original")
        def check_library():
            subprocess.run([studio, "--workspace", work, "--self-test"], check=True, timeout=60,
                           env={**os.environ, "QT_QPA_PLATFORM": "offscreen"})
        check_library()
        folder = work / "app/installed/apps/probe" / app.name

        def probe(path, marker):
            result = subprocess.run([runner, path, "--dyld-start", "--dyld-cache", cache,
                                     "--host-cache", work / "cache", "--device-state", work / "device",
                                     "--fast-faults", "--exec-timeout-ms", "12000"],
                                    capture_output=True, timeout=35, cwd=ROOT)
            hit = re.search(rb"marker=(\w+) missing_us=(\d+) read_us=(\d+)", result.stdout)
            if result.returncode or not hit or hit[1].decode() != marker:
                raise RuntimeError(f"exit={result.returncode} output={result.stdout[-400:]!r} {result.stderr[-400:]!r}")
            return {"missing_us": int(hit[2]), "read_us": int(hit[3])}

        paths = {"cached_ipa": archive, "installed_app": folder}
        for path in paths.values():
            probe(path, "original")
        rows = {name: [] for name in paths}
        for i in range(6):
            for name in (list(paths) if i % 2 == 0 else reversed(paths)):
                rows[name].append(probe(paths[name], "original"))
        (folder / "marker.txt").write_bytes(b"edited")
        probe(archive, "original")
        archive.unlink()
        check_library()
        probe(folder, "edited")
        medians = {kind: {metric: statistics.median(row[metric] for row in runs)
                          for metric in runs[0]} for kind, runs in rows.items()}
        (reports / "installed-bundle-probe.json").write_text(json.dumps({"runs": rows, "medians": medians,
                "edited_without_ipa": True}, indent=2), encoding="utf8")
        print(medians, "edited resource verified")


if __name__ == "__main__":
    main()
