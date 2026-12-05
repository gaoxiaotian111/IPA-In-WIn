"""Real ARM64 FILE writes, update streams, persistent containers and errors."""
import hashlib
import json
from pathlib import Path
import plistlib
import tempfile
import zipfile

from runtime.engine import Runtime
from runtime.sandbox import AppSandbox


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    original = hashlib.sha256(ipa.read_bytes()).hexdigest()
    checks = []
    runtimes = []
    with tempfile.TemporaryDirectory(prefix="stdio-write-") as temporary:
        root = Path(temporary)
        sandbox = AppSandbox.for_ipa(root, ipa)
        runtime = Runtime(ipa, sandbox=sandbox)
        runtimes.append(runtime)
        runtime.start()

        def invoke(name, *args):
            address = runtime.loader.export(runtime.loader.main, "_StdioWrite" + name)
            assert address, "Rebuild ProbeDynamic.ipa with stdio_write_probe.c: " + name
            result = runtime.call(address, args)
            assert runtime.failure is None, runtime.failure
            return result

        def pointer(data):
            address = runtime.allocate(max(1, len(data)))
            if data:
                runtime.uc.mem_write(address, data)
            return address

        def text(value):
            return pointer(value.encode("utf-8") + b"\0")

        def guest(relative):
            return text(sandbox.guest_path(relative))

        def open_file(relative, mode):
            return invoke("Open", guest(relative), text(mode))

        def write(stream, data, size=1):
            assert len(data) % size == 0
            assert invoke("Write", stream, pointer(data), size, len(data) // size) == len(data) // size

        def read(stream, size, count):
            result = invoke("Read", stream, size, count)
            data = bytes(runtime.uc.mem_read(invoke("Buffer"), min(512, size * count)))
            return result, data

        def error(name, expected, result, *args):
            assert invoke(name, *args) == result, (name, expected)
            assert invoke("Errno") == codes[expected], (name, expected, invoke("Errno"))

        def close(stream):
            assert invoke("Close", stream) == 0

        codes_address = runtime.loader.export(runtime.loader.main, "_StdioWriteErrors")
        assert codes_address, "Missing stdio write errno constants"
        codes = dict(zip(("EBADF", "EINVAL", "EROFS", "EFAULT", "ENOENT", "EISDIR", "EACCES", "EEXIST", "ENOMEM"),
                         (runtime.read64(codes_address + index * 8) for index in range(9))))
        try:
            payload = b"A\0B\xff\r\n" + "存档".encode("utf-8")
            stream = open_file("Documents/save.bin", "w+b")
            assert stream and invoke("Tell", stream) == 0
            write(stream, payload, size=3)
            assert invoke("Tell", stream) == len(payload)
            assert invoke("Flush", stream) == 0
            assert (sandbox.documents / "save.bin").read_bytes() == payload
            assert invoke("Seek", stream, 0, 0) == 0
            count, data = read(stream, 5, 3)
            assert count == len(payload) // 5 and data[:len(payload)] == payload
            assert data[len(payload):] == b"U" * (15 - len(payload))
            assert invoke("Flags", stream) == 1 and invoke("Tell", stream) == len(payload)
            assert read(stream, 1, 1)[0] == 0
            assert invoke("Clear", stream) == 0
            assert invoke("Seek", stream, 0, 0) == 0
            write(stream, b"Z")
            payload = b"Z" + payload[1:]
            close(stream)
            checks.append({"check": "w+b creates a binary file; fwrite/fread count complete items, preserve bytes and expose EOF", "passed": True})

            stream = open_file("Documents/save.bin", "r+b")
            assert stream and invoke("Tell", stream) == 0
            assert read(stream, 1, 2)[1] == payload[:2]
            assert invoke("Seek", stream, 1, 0) == 0
            write(stream, b"XY")
            payload = payload[:1] + b"XY" + payload[3:]
            assert invoke("Seek", stream, -2, 2) == 0
            assert read(stream, 1, 2)[1] == payload[-2:]
            close(stream)
            error("Open", "ENOENT", 0, guest("Documents/missing.bin"), text("rb+"))
            stream = open_file("Documents/truncate.bin", "w")
            write(stream, b"old contents")
            close(stream)
            stream = open_file("Documents/truncate.bin", "wb")
            assert (sandbox.documents / "truncate.bin").read_bytes() == b""
            error("Read", "EBADF", 0, stream, 1, 1)
            assert invoke("Flags", stream) == 2
            assert invoke("Clear", stream) == 0
            write(stream, b"new")
            close(stream)
            checks.append({"check": "r+b updates without truncation, missing r+ fails, and wb truncates while rejecting reads", "passed": True})

            stream = open_file("Documents/save.bin", "ab")
            assert invoke("Tell", stream) == len(payload)
            assert invoke("Seek", stream, 0, 0) == 0
            write(stream, b"tail")
            payload += b"tail"
            assert invoke("Tell", stream) == len(payload)
            close(stream)
            stream = open_file("Documents/save.bin", "a+b")
            assert invoke("Tell", stream) == len(payload)
            assert invoke("Seek", stream, 0, 0) == 0
            assert read(stream, 1, 3)[1] == payload[:3]
            assert invoke("Seek", stream, 1, 0) == 0
            write(stream, b"!")
            payload += b"!"
            assert invoke("Seek", stream, 0, 2) == 0 and invoke("Tell", stream) == len(payload)
            close(stream)
            created = open_file("Documents/append-created.bin", "a")
            assert created and invoke("Tell", created) == 0
            close(created)
            checks.append({"check": "a/ab/a+b create if needed and append each write even after fseek moves the read position", "passed": True})

            stream = open_file("Documents/format.bin", "w+")
            before = list(runtime.logs)
            assert invoke("Print", stream) == len(b"record:17|ok")
            assert invoke("Puts", stream, text("|abc")) >= 0
            assert invoke("Putc", stream, ord("!")) == ord("!")
            binary = b"\0\xff"
            assert invoke("Callback", stream, pointer(binary), len(binary)) == len(binary)
            assert invoke("Flush", 0) == 0
            expected = b"record:17|ok|abc!\0\xff"
            assert (sandbox.documents / "format.bin").read_bytes() == expected
            assert list(runtime.logs) == before, "File output must not be redirected to diagnostic logs"
            error("Callback", "EINVAL", -1, stream, pointer(b"x"), -1)
            assert invoke("Flags", stream) == 2 and invoke("Clear", stream) == 0
            close(stream)
            checks.append({"check": "fprintf, fputs, SDK inline putc and FILE callbacks write actual sandbox bytes; fflush(NULL) handles all output streams", "passed": True})

            stream = open_file("Documents/save.bin", "rb+")
            assert read(stream, 1, 100)[0] == len(payload)
            assert invoke("Flags", stream) == 1
            writer = open_file("Documents/save.bin", "a")
            write(writer, b"after-eof")
            payload += b"after-eof"
            close(writer)
            assert read(stream, 1, 100)[0] == 0, "EOF must stay set until clearerr or positioning"
            assert invoke("Clear", stream) == 0
            count, data = read(stream, 1, 100)
            assert count == len(b"after-eof") and data[:count] == b"after-eof"
            assert invoke("Seek", stream, 0, 0) == 0 and invoke("Flags", stream) == 0
            assert invoke("Write", stream, 0, 0, 100) == 0
            assert invoke("Write", stream, 0, 100, 0) == 0
            error("Write", "EFAULT", 0, stream, 0x123, 1, 1)
            assert invoke("Flags", stream) == 2 and invoke("Clear", stream) == 0
            error("Write", "ENOMEM", 0, stream, 0x123, 1, 128 * 1024 * 1024)
            assert invoke("Clear", stream) == 0
            assert (sandbox.documents / "save.bin").read_bytes() == payload
            close(stream)
            checks.append({"check": "EOF remains latched across another writer; clearerr/seek reset it, and zero or invalid-buffer writes leave bytes unchanged", "passed": True})

            for invalid in (0, 0x123):
                for name in ("Close", "Descriptor"):
                    error(name, "EBADF", -1, invalid)
            error("Flush", "EBADF", -1, 0x123)
            error("Print", "EBADF", -1, 0x123)
            stream = open_file("Documents/closed.bin", "w+")
            close(stream)
            for name in ("Close", "Flush", "Descriptor"):
                error(name, "EBADF", -1, stream)
            stream = open_file("Documents/raw-closed.bin", "w+")
            descriptor = invoke("Descriptor", stream)
            assert invoke("CloseDescriptor", descriptor) == 0
            error("Flush", "EBADF", -1, 0)
            assert invoke("Flags", stream) == 2
            error("Flush", "EBADF", -1, stream)
            error("Close", "EBADF", -1, stream)
            checks.append({"check": "invalid, closed and externally closed FILE handles report EBADF without host exceptions or guest runtime failure", "passed": True})

            bundle_file = "/Applications/" + runtime.loader.main_path.split("/", 1)[1] + "/Fixtures/io-fixture.bin"
            for mode in ("w", "r+", "a"):
                error("Open", "EROFS", 0, text(bundle_file), text(mode))
            stream = invoke("Open", text(bundle_file), text("rb"))
            error("Write", "EBADF", 0, stream, pointer(b"x"), 1, 1)
            error("Print", "EBADF", -1, stream)
            close(stream)
            for mode in ("", "q", "r++", "rr", "rx", "ax", "wbb"):
                error("Open", "EINVAL", 0, guest("Documents/bad.bin"), text(mode))
            error("Open", "EISDIR", 0, guest("Documents"), text("w+"))
            exclusive = open_file("Documents/exclusive.bin", "wbx")
            assert exclusive
            close(exclusive)
            error("Open", "EEXIST", 0, guest("Documents/exclusive.bin"), text("w+x"))
            checks.append({"check": "bundle writes remain read-only, modes are validated, directories fail and exclusive creation preserves an existing file", "passed": True})

            stream = open_file("Documents/held.bin", "w+")
            held = b"open-handle"
            write(stream, held)
            assert invoke("Rename", guest("Documents/held.bin"), guest("Documents/renamed.bin")) == 0
            assert invoke("Seek", stream, 0, 2) == 0 and invoke("Tell", stream) == len(held)
            write(stream, b"!")
            held += b"!"
            assert invoke("Unlink", guest("Documents/renamed.bin")) == 0
            assert invoke("Seek", stream, 0, 2) == 0 and invoke("Tell", stream) == len(held)
            assert invoke("Seek", stream, 0, 0) == 0
            assert read(stream, 1, len(held))[1] == held
            assert invoke("Flush", stream) == 0
            close(stream)
            assert not (sandbox.documents / "renamed.bin").exists()
            checks.append({"check": "FILE seek/read/write/flush retain the opened handle across rename and unlink, including SEEK_END", "passed": True})

            assert not runtime.filesystem.descriptors
            runtime.close()
            runtime = Runtime(ipa, sandbox=AppSandbox.for_ipa(root, ipa))
            runtimes.append(runtime)
            runtime.start()
            stream = open_file("Documents/save.bin", "rb")
            assert read(stream, 1, len(payload))[1] == payload
            close(stream)
            alternate = root / "SecondProbe.ipa"
            with zipfile.ZipFile(ipa) as source, zipfile.ZipFile(alternate, "w", zipfile.ZIP_DEFLATED) as destination:
                for entry in source.infolist():
                    data = source.read(entry.filename)
                    if entry.filename == runtime.loader.main_path + "/Info.plist":
                        info = plistlib.loads(data)
                        info["CFBundleIdentifier"] = "local.ipaworkbench.stdio.second"
                        data = plistlib.dumps(info)
                    destination.writestr(entry, data)
            other = AppSandbox.for_ipa(root, alternate)
            error("Open", "EACCES", 0, text(other.guest_path("Documents/save.bin")), text("wb"))
            runtime.close()
            runtime = Runtime(alternate, sandbox=other)
            runtimes.append(runtime)
            runtime.start()
            error("Open", "ENOENT", 0, text(other.guest_path("Documents/save.bin")), text("r"))
            error("Open", "EACCES", 0, text(sandbox.guest_path("Documents/save.bin")), text("r"))
            stream = invoke("Open", text(other.guest_path("Documents/save.bin")), text("w+"))
            write(stream, b"second app")
            close(stream)
            assert (sandbox.documents / "save.bin").read_bytes() == payload
            assert (other.documents / "save.bin").read_bytes() == b"second app"
            assert not runtime.filesystem.descriptors
            checks.append({"check": "FILE data persists across Runtime restart and another bundle cannot read or overwrite the first app's files", "passed": True})
            report = runtime.filesystem.report()
        finally:
            for active in runtimes:
                active.close()
    assert hashlib.sha256(ipa.read_bytes()).hexdigest() == original
    return {"passed": True, "checks": checks, "filesystem": report,
            "stdio": "unbuffered Darwin ARM64 FILE streams; per-call allocation limit 64 MiB",
            "original_ipa_unchanged": True, "gui": False, "computer_use": False}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "stdio-write.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "stdio write checks; saved .build/reports/stdio-write.json")
