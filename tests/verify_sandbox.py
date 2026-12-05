"""Per-app installation, original ARM64 Foundation paths and persistent data."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from unittest.mock import patch

from PySide6.QtWidgets import QApplication

from library import LibraryWindow
from player import PlayerWindow
from runtime.engine import Runtime, RuntimeFailure
from runtime.package import read_ipa_info
from runtime.sandbox import AppSandbox


def invoke(runtime, name, *args):
    address = runtime.loader.export(runtime.loader.main, "_ProbeSandbox" + name)
    assert address, name
    return runtime.call(address, args)


def denied(action, exception=PermissionError):
    try:
        action()
    except exception as error:
        return str(error)
    raise AssertionError("Invalid sandbox access unexpectedly succeeded")


def check_link(sandbox, outside):
    """Use a real reparse point on Windows even without symlink privileges."""
    link = sandbox.documents / "external-link"
    kind = "symlink"
    try:
        os.symlink(outside, link, target_is_directory=True)
    except OSError:
        if os.name != "nt":
            raise
        result = subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(link), str(outside)],
                                capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
        assert result.returncode == 0, result.stderr.decode(errors="replace")
        kind = "Windows junction"
    try:
        denied(lambda: sandbox.resolve_guest("Documents/external-link/private.txt"))
        denied(lambda: sandbox.resolve_guest("Documents/external-link/../safe.txt"))
    finally:
        # Remove only the known link, never recurse into its external target.
        link.unlink() if link.is_symlink() else link.rmdir()
    assert (outside / "private.txt").read_text(encoding="utf-8") == "outside"
    return kind


def run_checks(apps):
    apps = Path(apps).resolve()
    path = apps / "ProbeDynamic.ipa"
    other_path = apps / "ProbeCounter.ipa"
    bundle = read_ipa_info(path)["CFBundleIdentifier"]
    other_bundle = read_ipa_info(other_path)["CFBundleIdentifier"]
    os.environ["QT_QPA_PLATFORM"] = "offscreen"
    application = QApplication.instance() or QApplication([])
    application.setQuitOnLastWindowClosed(False)
    checks = []
    runtimes = []
    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        root = base / "installed"
        library = LibraryWindow(root)
        try:
            with patch("library.QMessageBox.warning") as warning:
                library.import_paths([path, other_path])
                warning.assert_not_called()
            sandbox = AppSandbox.for_ipa(root, path)
            other = AppSandbox.for_ipa(root, other_path)
            assert sandbox.root != other.root and sandbox.container_uuid != other.container_uuid
            assert sandbox.root.parent == root / "sandboxes"
            for relative in ("Documents", "Library/Preferences", "Library/Caches", "tmp"):
                assert sandbox.resolve_guest(relative).is_dir()
                assert other.resolve_guest(relative).is_dir()
            assert library.library.count() == 2
            note = sandbox.documents / "preserved.txt"
            note.write_text("saved data", encoding="utf-8")
            first_uuid = sandbox.container_uuid
            with patch("library.QMessageBox.warning") as warning:
                library.import_paths([path])
                warning.assert_not_called()
            library.refresh()
            repeated = AppSandbox.for_ipa(root, path)
            assert repeated.root == sandbox.root and repeated.container_uuid == first_uuid
            assert note.read_text(encoding="utf-8") == "saved data"
            assert not (other.documents / note.name).exists()
            checks.append({"check": "library installation creates per-bundle containers; refresh and duplicate IPA import preserve UUID and user files", "passed": True})

            player = PlayerWindow(root / "apps" / other_path.name, root)
            try:
                deadline = time.monotonic() + 8
                while not player.ready and not player.report.get("failure"):
                    assert time.monotonic() < deadline, "Player worker did not finish loading"
                    application.processEvents()
                    time.sleep(0.01)
                assert player.ready, player.report
                assert player.report["sandbox"]["uuid"] == other.container_uuid
                assert player.report["sandbox"]["root"] == str(other.root)
            finally:
                player.close()
                assert not player.thread.isRunning(), "Player worker did not stop"
            checks.append({"check": "hidden player worker binds the installed app container and shuts down cleanly", "passed": True})

            runtime = Runtime(path, sandbox=sandbox)
            runtimes.append(runtime)
            runtime.start()
            assert runtime.storage == sandbox.preferences
            assert runtime.defaults_file == sandbox.preference_path()
            assert runtime.string(invoke(runtime, "Home")) == sandbox.guest_home
            assert runtime.string(invoke(runtime, "Temporary")) == sandbox.guest_home + "/tmp/"
            directory_paths = {5: "Library", 9: "Documents", 13: "Library/Caches", 14: "Library/Application Support"}
            assert not sandbox.application_support.exists()
            for kind, relative in directory_paths.items():
                expected = sandbox.guest_path(relative)
                assert runtime.preferences.unwrap(invoke(runtime, "Search", kind, 1, 1)) == [expected]
                urls = runtime.objects[invoke(runtime, "DirectoryURLs", kind, 1)]["items"]
                assert len(urls) == 1
                assert runtime.string(invoke(runtime, "URLPath", urls[0])) == expected
                url = invoke(runtime, "DirectoryURL", kind, 1, 0)
                assert runtime.string(invoke(runtime, "URLPath", url)) == expected
                assert invoke(runtime, "URLIsFile", url) == 1
                assert invoke(runtime, "ErrorCode") == 0
            assert not sandbox.application_support.exists(), "create=false must not create Application Support"
            created = invoke(runtime, "DirectoryURL", 14, 1, 1)
            assert sandbox.application_support.is_dir()
            assert runtime.string(invoke(runtime, "URLText", created)).endswith("/Library/Application%20Support")
            checks.append({"check": "original ARM64 calls return stable guest home, temporary path, search directories and file URLs; create flag controls Application Support creation", "passed": True})

            assert invoke(runtime, "Default", 73) == 73
            stored = json.loads(sandbox.preference_path().read_text(encoding="utf-8"))
            assert stored == {"sandbox-count": 73}
            reopened = Runtime(path, sandbox=repeated)
            runtimes.append(reopened)
            reopened.start()
            assert invoke(reopened, "Default", (1 << 64) - 1) == 73
            other_runtime = Runtime(other_path, sandbox=other)
            runtimes.append(other_runtime)
            assert other_runtime.defaults == {} and not other.preference_path().exists()
            denied(lambda: Runtime(path, sandbox=other), ValueError)
            assert not (root / "saves").exists()
            checks.append({"check": "guest preferences live inside the app container, restore on a fresh Runtime and remain separate from another bundle", "passed": True})

            lowlevel_root = base / "lowlevel"
            lowlevel = Runtime(path, storage=lowlevel_root)
            runtimes.append(lowlevel)
            lowlevel.start()
            assert invoke(lowlevel, "Default", 12) == 12
            assert lowlevel.defaults_file.parent == lowlevel_root
            assert lowlevel.sandbox is None and not (lowlevel_root / "sandboxes").exists()
            checks.append({"check": "explicit low-level Runtime(storage=...) remains backward compatible without an installed sandbox", "passed": True})

            invalid = ["../outside", sandbox.guest_home + "/../outside", other.guest_home + "/Documents",
                       "C:/Windows", "Documents\\file", "Documents/file:ads", "Documents/NUL",
                       "Documents/CON.json", "Documents/COM¹", "Documents/trailing.", "Documents/trailing ",
                       "Documents/control\x01", ".container.json", ".CONTAINER.JSON", "Documents/../.container.json"]
            for value in invalid:
                denied(lambda value=value: sandbox.resolve_guest(value))
            assert sandbox.resolve_guest("Documents/../Library/Caches") == sandbox.caches
            outside = base / "outside"
            outside.mkdir()
            (outside / "private.txt").write_text("outside", encoding="utf-8")
            link_kind = check_link(sandbox, outside)
            checks.append({"check": "paths reject cross-app/parent escapes, Windows device names, ADS, control characters, identity metadata and real link traversal", "passed": True, "link_fixture": link_kind})

            legacy_root = base / "legacy"
            legacy_directory = legacy_root / "saves"
            legacy_directory.mkdir(parents=True)
            legacy_file = legacy_directory / (bundle + ".json")
            legacy_bytes = '{"sandbox-count": 41, "label": "旧存档"}\n'.encode("utf-8")
            legacy_file.write_bytes(legacy_bytes)
            migrated = AppSandbox.install(legacy_root, bundle)
            assert migrated.migrated_legacy and migrated.preference_path().read_bytes() == legacy_bytes
            assert legacy_file.read_bytes() == legacy_bytes
            preserved = b'{"sandbox-count": 44}'
            migrated.preference_path().write_bytes(preserved)
            again = AppSandbox.install(legacy_root, bundle)
            assert not again.migrated_legacy
            assert again.preference_path().read_bytes() == preserved
            assert legacy_file.read_bytes() == legacy_bytes
            checks.append({"check": "legacy JSON is copied once; the original remains byte-identical and later installed preferences are never overwritten", "passed": True})

            concurrent_root = base / "concurrent"
            with ThreadPoolExecutor(max_workers=6) as pool:
                installed = list(pool.map(lambda _: AppSandbox.install(concurrent_root, bundle), range(12)))
            assert len({item.container_uuid for item in installed}) == 1
            assert not list(installed[0].root.glob(".container-*.tmp"))
            different_case = AppSandbox.install(concurrent_root, bundle.upper())
            assert different_case.root != installed[0].root
            assert different_case.container_uuid != installed[0].container_uuid
            manifest = installed[0].root / ".container.json"
            before = manifest.read_bytes()
            metadata = json.loads(before)
            metadata["bundle_id"] = "wrong.identity"
            changed = json.dumps(metadata).encode("utf-8")
            manifest.write_bytes(changed)
            denied(lambda: AppSandbox.install(concurrent_root, bundle), ValueError)
            assert manifest.read_bytes() == changed
            checks.append({"check": "concurrent installation shares one UUID, case-distinct bundles stay separate, and mismatched metadata is rejected without overwrite", "passed": True})

            denied(lambda: invoke(runtime, "Search", 9, 2, 1), RuntimeFailure)
            checks.append({"check": "unsupported Foundation directory domains fail explicitly", "passed": True})
            report = sandbox.report()
        finally:
            for runtime in runtimes:
                runtime.close()
            library.close()
            application.processEvents()
    return {"passed": True, "checks": checks, "container": report,
            "display": "Qt offscreen", "computer_use": False,
            "scope": "per-app guest data path confinement; not Windows process security isolation"}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "sandbox.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "sandbox checks; saved .build/reports/sandbox.json")
