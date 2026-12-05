"""Exercise persistent app data files through actual SDK-built ARM64 calls."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile
import zipfile

from runtime.engine import Runtime
from runtime.sandbox import AppSandbox


LAYOUT = ("O_RDONLY", "O_WRONLY", "O_RDWR", "O_CREAT", "O_EXCL", "O_TRUNC", "O_APPEND", "O_DIRECTORY",
          "ENOENT", "EACCES", "EBADF", "EISDIR", "ENOTDIR", "EROFS", "EINVAL", "EFAULT", "EEXIST", "ENOTEMPTY", "EXDEV",
          "stat_size", "stat_mode", "stat_length", "stat_inode", "S_IFREG", "S_IFDIR")
INTEGER_RESULTS = frozenset(("Open", "Close", "Stat", "Fstat", "Access", "Mkdir", "Unlink", "Rename", "Rmdir", "Errno"))


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    original = hashlib.sha256(ipa.read_bytes()).hexdigest()
    checks = []
    project = Path(__file__).resolve().parents[1]
    (project / ".build").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="sandbox-files-", dir=project / ".build") as temporary:
        app_root = Path(temporary)
        sandbox = AppSandbox.for_ipa(app_root, ipa)
        runtime = Runtime(ipa, sandbox=sandbox)
        runtime.start()

        def invoke(name, *args):
            function = runtime.loader.export(runtime.loader.main, "_ProbeSandboxFiles" + name)
            assert function, name
            value = runtime.call(function, args)
            if name in INTEGER_RESULTS:
                value &= 0xFFFFFFFF
                return value - (1 << 32) if value & (1 << 31) else value
            return value

        def data_pointer(data):
            pointer = runtime.allocate(max(1, len(data)))
            if data:
                runtime.uc.mem_write(pointer, data)
            return pointer

        def text(value):
            return data_pointer(value.encode("utf-8") + b"\0")

        def guest(relative):
            return text(sandbox.guest_path(relative))

        def write(fd, value):
            assert invoke("Write", fd, data_pointer(value), len(value)) == len(value)

        def read(fd, count=8192):
            length = invoke("Read", fd, count)
            assert length >= 0
            return bytes(runtime.uc.mem_read(invoke("Buffer"), length))

        def expect_error(name, error, *args):
            assert invoke(name, *args) == -1, (name, error)
            assert invoke("Errno") == layout[error], (name, error, invoke("Errno"))
            assert runtime.failure is None

        def metadata():
            return bytes(runtime.uc.mem_read(invoke("Metadata"), layout["stat_size"]))

        pointer = runtime.loader.export(runtime.loader.main, "_ProbeSandboxFilesLayout")
        assert pointer, "Rebuild ProbeDynamic.ipa with sandbox_files_probe.c"
        layout = dict(zip(LAYOUT, [runtime.read64(pointer + index * 8) for index in range(len(LAYOUT))]))
        assert layout["stat_size"] == 144
        flags = layout["O_RDWR"] | layout["O_CREAT"] | layout["O_EXCL"]
        payload = "应用独立存档\n".encode("utf-8") + b"\x00\xffbinary"
        path = guest("Documents/save.bin")
        fd = invoke("Open", path, flags)
        assert fd >= 3
        write(fd, payload)
        assert (sandbox.documents / "save.bin").read_bytes() == payload
        assert invoke("Seek", fd, 0, 0) == 0
        assert read(fd) == payload
        assert invoke("Pread", fd, 4, 2) == 4
        assert bytes(runtime.uc.mem_read(invoke("Buffer"), 4)) == payload[2:6]
        assert invoke("Seek", fd, 0, 1) == len(payload)
        assert invoke("Fstat", fd) == 0
        first_stat = metadata()
        assert struct.unpack_from("<q", first_stat, layout["stat_length"])[0] == len(payload)
        assert struct.unpack_from("<H", first_stat, layout["stat_mode"])[0] & 0o170000 == layout["S_IFREG"]
        assert invoke("Access", path, 6) == 0
        expect_error("Open", "EEXIST", path, flags)
        assert invoke("Close", fd) == 0
        checks.append({"check": "SDK open/write/read/pread/stat preserve binary bytes, offsets and exclusive creation in the app container", "passed": True})

        fd = invoke("Open", path, layout["O_WRONLY"] | layout["O_APPEND"])
        assert invoke("Seek", fd, 0, 0) == 0
        write(fd, b"tail")
        assert invoke("Seek", fd, 0, 1) == len(payload) + 4
        expect_error("Read", "EBADF", fd, 1)
        invoke("Close", fd)
        assert (sandbox.documents / "save.bin").read_bytes() == payload + b"tail"
        fd = invoke("Open", path, layout["O_RDONLY"])
        expect_error("Write", "EBADF", fd, data_pointer(b"x"), 1)
        invoke("Close", fd)
        fd = invoke("Open", guest("Documents/sparse.bin"), layout["O_CREAT"] | layout["O_RDWR"])
        assert invoke("Seek", fd, 8, 0) == 8
        write(fd, b"z")
        assert invoke("Seek", fd, 0, 0) == 0 and read(fd) == b"\0" * 8 + b"z"
        assert invoke("Close", fd) == 0
        fd = invoke("Open", guest("Documents/sparse.bin"), layout["O_WRONLY"] | layout["O_TRUNC"])
        assert invoke("Fstat", fd) == 0 and struct.unpack_from("<q", metadata(), layout["stat_length"])[0] == 0
        assert invoke("Close", fd) == 0
        checks.append({"check": "access modes, append after seeking, sparse writes and explicit truncation follow real descriptor behavior", "passed": True})

        folder = guest("Documents/slot")
        assert invoke("Mkdir", folder) == 0
        expect_error("Mkdir", "EEXIST", folder)
        expect_error("Open", "EEXIST", folder, flags)
        directory_fd = invoke("Open", folder, layout["O_DIRECTORY"])
        expect_error("Read", "EISDIR", directory_fd, 1)
        assert invoke("Close", directory_fd) == 0
        target = guest("Documents/slot/moved.bin")
        fd = invoke("Open", path, layout["O_RDWR"])
        assert invoke("Rename", path, target) == 0
        expect_error("Stat", "ENOENT", path)
        assert read(fd) == payload + b"tail"
        write(fd, b"!")
        assert (sandbox.documents / "slot" / "moved.bin").read_bytes() == payload + b"tail!"
        expect_error("Rmdir", "ENOTEMPTY", folder)
        assert invoke("Unlink", target) == 0
        expect_error("Stat", "ENOENT", target)
        assert invoke("Fstat", fd) == 0
        assert struct.unpack_from("<q", metadata(), layout["stat_length"])[0] == len(payload) + 5
        assert invoke("Seek", fd, 0, 0) == 0 and read(fd) == payload + b"tail!"
        assert invoke("Close", fd) == 0
        assert invoke("Rmdir", folder) == 0
        expect_error("Unlink", "EISDIR", guest("Documents"))
        expect_error("Rmdir", "ENOTDIR", guest("Documents/sparse.bin"))
        checks.append({"check": "mkdir/rename/unlink/rmdir update disk and preserve opened handles across rename and unlink", "passed": True})

        persistent = guest("Documents/persistent.bin")
        fd = invoke("Open", persistent, flags)
        write(fd, payload)
        invoke("Close", fd)
        uuid = sandbox.container_uuid
        runtime.close()
        sandbox = AppSandbox.for_ipa(app_root, ipa)
        assert sandbox.container_uuid == uuid
        runtime = Runtime(ipa, sandbox=sandbox)
        runtime.start()
        fd = invoke("Open", guest("Documents/persistent.bin"), layout["O_RDONLY"])
        assert read(fd) == payload
        invoke("Close", fd)
        checks.append({"check": "closing and recreating Runtime keeps the stable app container and actual save-file bytes", "passed": True})

        alternate = app_root / "Alternate.ipa"
        with zipfile.ZipFile(ipa) as source, zipfile.ZipFile(alternate, "w", zipfile.ZIP_DEFLATED) as destination:
            for entry in source.infolist():
                data = source.read(entry.filename)
                if entry.filename == runtime.loader.main_path + "/Info.plist":
                    info = plistlib.loads(data)
                    info["CFBundleIdentifier"] = "local.ipaworkbench.sandbox.other"
                    data = plistlib.dumps(info)
                destination.writestr(entry, data)
        other = AppSandbox.for_ipa(app_root, alternate)
        expect_error("Open", "EACCES", text(other.guest_path("Documents/persistent.bin")), flags)
        first_home = sandbox.guest_home
        runtime.close()
        runtime = Runtime(alternate, sandbox=other)
        runtime.start()
        expect_error("Open", "ENOENT", text(other.guest_path("Documents/persistent.bin")), layout["O_RDONLY"])
        expect_error("Open", "EACCES", text(first_home + "/Documents/persistent.bin"), layout["O_RDONLY"])
        fd = invoke("Open", text(other.guest_path("Documents/persistent.bin")), flags)
        write(fd, b"second-app")
        invoke("Close", fd)
        assert (sandbox.documents / "persistent.bin").read_bytes() == payload
        assert (other.documents / "persistent.bin").read_bytes() == b"second-app"
        runtime.close()
        runtime = Runtime(ipa, sandbox=sandbox)
        runtime.start()
        checks.append({"check": "two different bundle identities run the same ARM64 probe with isolated save bytes and reject each other's absolute paths", "passed": True})

        protected = (sandbox.root / ".container.json").read_bytes()
        for spelling in ("../../outside.bin", sandbox.guest_home + "/../outside.bin", "C:\\Windows\\win.ini",
                         sandbox.guest_home + "/Documents/CON", sandbox.guest_home + "/Documents/a:stream",
                         sandbox.guest_home + "/.container.json"):
            expect_error("Open", "EACCES", text(spelling), flags)
        expect_error("Open", "ENOENT", text(sandbox.guest_home + "/Documents/missing/../persistent.bin"), layout["O_RDONLY"])
        expect_error("Open", "ENOTDIR", text(sandbox.guest_home + "/Documents/persistent.bin/../other"), flags)
        expect_error("Open", "EFAULT", 0, flags)
        expect_error("Rename", "EFAULT", guest("Documents/persistent.bin"), 0)
        expect_error("Read", "EBADF", 9999, 1)
        expect_error("Write", "EBADF", 9999, data_pointer(b"x"), 1)
        fd = invoke("Open", guest("Documents/persistent.bin"), layout["O_RDWR"])
        expect_error("Write", "EFAULT", fd, 0, 1)
        assert invoke("Seek", fd, 0, 1) == 0
        invoke("Close", fd)
        root = "/Applications/" + runtime.loader.main_path.split("/", 1)[1]
        expect_error("Open", "EROFS", text(root + "/Fixtures/io-fixture.bin"), layout["O_WRONLY"])
        expect_error("Unlink", "EROFS", text(root + "/Fixtures/io-fixture.bin"))
        expect_error("Rename", "EXDEV", guest("Documents/persistent.bin"), text(root + "/save.bin"))
        assert (sandbox.root / ".container.json").read_bytes() == protected
        assert (sandbox.documents / "persistent.bin").read_bytes() == payload
        checks.append({"check": "guest traversal, host paths, invalid names, app identity metadata, bad buffers and writes into the IPA fail without mutation", "passed": True})

        # A host-created link must never become a guest escape. Windows
        # junctions exercise the same reparse boundary without admin rights.
        outside = app_root / "outside"
        outside.mkdir()
        (outside / "secret.bin").write_bytes(b"outside-only")
        link = sandbox.documents / "escape-link"
        link_error = None
        link_kind = "symlink"
        try:
            link.symlink_to(outside, target_is_directory=True)
        except OSError as exc:
            link_error = str(exc)
            if os.name == "nt":
                made = subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(link), str(outside)],
                                      capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
                if made.returncode == 0:
                    link_error = None
                    link_kind = "junction"
        if link_error:
            checks.append({"check": "host link path confinement", "passed": None, "unavailable": link_error})
        else:
            expect_error("Open", "EACCES", text(sandbox.guest_home + "/Documents/escape-link/secret.bin"), layout["O_RDONLY"])
            expect_error("Open", "EACCES", text(sandbox.guest_home + "/Documents/escape-link/new.bin"), flags)
            expect_error("Open", "EACCES", text(sandbox.guest_home + "/Documents/escape-link/../persistent.bin"), layout["O_RDONLY"])
            expect_error("Unlink", "EACCES", text(sandbox.guest_home + "/Documents/escape-link/secret.bin"))
            expect_error("Rename", "EACCES", guest("Documents/persistent.bin"), text(sandbox.guest_home + "/Documents/escape-link/new.bin"))
            assert not (outside / "new.bin").exists()
            assert (outside / "secret.bin").read_bytes() == b"outside-only"
            checks.append({"check": "host directory links cannot read, create, remove or rename files outside the app container", "passed": True, "link_type": link_kind})
            # Remove only this verified test link, never its target directory.
            if link.is_symlink():
                link.unlink()
            else:
                link.rmdir()
        report = runtime.filesystem.report()
        runtime.close()
    assert hashlib.sha256(ipa.read_bytes()).hexdigest() == original
    return {"passed": True, "checks": checks, "sdk_layout": layout, "original_ipa_sha256": original,
            "filesystem": report, "scope": "POSIX binary data files and directories; app-path confinement, not Windows process isolation"}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "sandbox-files.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", sum(item["passed"] is True for item in result["checks"]), "sandbox file checks; saved .build/reports/sandbox-files.json")
