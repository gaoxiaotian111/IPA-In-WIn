"""Offline >4 GiB sparse file and legacy SQLite volume migration checks."""
import argparse
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
from contextlib import closing

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    runner = parser.parse_args().runner.resolve()
    app = build_system_sample("NativeLargeFile", "large_file.c")
    records = []
    with tempfile.TemporaryDirectory(prefix="data-files-", dir=ROOT / ".build/native-tests") as directory:
        def run(mode, state):
            report = ROOT / f".build/reports/data-files-{mode}.json"
            cmd = [runner, app, "--dyld-start",
                   "--dyld-cache", ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                   "--device-state", state, "--report", report, "--exec-timeout-ms", "20000", "--", mode]
            result = subprocess.run(list(map(str, cmd)), capture_output=True, cwd=ROOT, timeout=40,
                                    creationflags=subprocess.CREATE_NO_WINDOW)
            report.with_suffix(".log").write_bytes(result.stdout + result.stderr)
            data = json.loads(report.read_text(encoding="utf8"))["result"]
            assert result.returncode == 0 and not data["fault"], (mode, result.returncode, data)
            records.append({"test": mode, "result": "passed"})
        state = Path(directory) / "large"
        run("write", state)
        dbpath, = state.rglob("volume.sqlite3")
        with closing(sqlite3.connect(dbpath)) as db:
            token, length = db.execute("SELECT payload,length(bytes) FROM nodes WHERE path='/private/var/tmp/data-file-test'").fetchone()
            assert length == 0
            assert (dbpath.parent / "files" / token).stat().st_size == 4 * 1024**3 + 127
        run("read", state)
        legacy = Path(directory) / "legacy"
        run("legacy-write", legacy)
        oldpath, = legacy.rglob("volume.sqlite3")
        with closing(sqlite3.connect(oldpath)) as db:
            for name, token in db.execute("SELECT path,payload FROM nodes WHERE payload != ''").fetchall():
                data = (oldpath.parent / "files" / token).read_bytes()
                db.execute("UPDATE nodes SET bytes=? WHERE path=?", (data, name))
            db.execute("ALTER TABLE nodes DROP COLUMN payload")
            db.commit()
        run("legacy-read", legacy)
        backup = oldpath.parent / "volume-before-external-files.sqlite3"
        assert backup.is_file()
        with closing(sqlite3.connect(backup)) as db:
            assert db.execute("SELECT bytes FROM nodes WHERE path='/private/var/tmp/data-file-test'").fetchone()[0] == b"old save survives\0"
        run("legacy-read", legacy)
    (ROOT / ".build/reports/data-files-tests.json").write_text(json.dumps(records, indent=2), encoding="utf8")
    print("PASS data files: >4 GiB restart, zero holes, truncation, unlinked lifetime, legacy migration and backup")


if __name__ == "__main__":
    main()
