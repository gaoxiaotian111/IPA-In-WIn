"""Read original IPA resources through real ARM64 POSIX calls, with confinement checks."""
import hashlib
import json
from pathlib import Path
import stat
import struct
import tempfile
import zipfile

from runtime.engine import Runtime


FIELDS = ("size", "device", "mode", "links", "inode", "uid", "gid", "rdev", "atime", "mtime", "ctime", "birthtime",
          "length", "blocks", "block_size", "flags", "O_RDONLY", "O_WRONLY", "O_CREAT", "O_NOFOLLOW", "O_DIRECTORY", "O_CLOEXEC",
          "ENOENT", "EACCES", "EBADF", "EISDIR", "ENOTDIR", "EROFS", "ELOOP", "EINVAL", "EFAULT", "S_IFREG", "S_IFDIR", "S_IFLNK")


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    original_hash = hashlib.sha256(ipa.read_bytes()).hexdigest()
    checks = []
    runtime = Runtime(ipa)
    runtime.start()

    def invoke(name, *values):
        address = runtime.loader.export(runtime.loader.main, "_ProbeFiles" + name)
        assert address, name
        result = runtime.call(address, values)
        if name in ("Open", "Close", "Stat", "Fstat", "Access", "Errno"):
            result &= 0xFFFFFFFF
            return result - 0x100000000 if result & 0x80000000 else result
        return result

    def string(text):
        encoded = text.encode("utf-8") + b"\0"
        address = runtime.allocate(len(encoded))
        runtime.uc.mem_write(address, encoded)
        return address

    def read_data(length):
        return bytes(runtime.uc.mem_read(invoke("Buffer"), length))

    def metadata():
        return bytes(runtime.uc.mem_read(invoke("Metadata"), layout["size"]))

    def expect_error(name, error, *values):
        assert invoke(name, *values) == -1, (name, error)
        assert invoke("Errno") == layout[error], (name, invoke("Errno"), error)
        assert runtime.failure is None

    pointer = runtime.loader.export(runtime.loader.main, "_ProbeFilesLayout")
    layout = dict(zip(FIELDS, (runtime.read64(pointer + index * 8) for index in range(len(FIELDS)))))
    assert layout["size"] == 144 and layout["length"] == 96
    root = runtime.cstring(invoke("BundlePath"))
    path = string(root + "/Fixtures/io-fixture.bin")
    with zipfile.ZipFile(ipa) as archive:
        fixture_name = runtime.loader.main_path + "/Fixtures/io-fixture.bin"
        expected = archive.read(fixture_name)
    fd = invoke("Open", path, 0)
    assert fd >= 3
    assert invoke("Read", fd, 8) == 8 and read_data(8) == expected[:8]
    assert invoke("Pread", fd, 5, 20) == 5 and read_data(5) == expected[20:25]
    assert invoke("Read", fd, 7) == 7 and read_data(7) == expected[8:15]
    assert invoke("Seek", fd, -4, 2) == len(expected) - 4
    assert invoke("Read", fd, 20) == 4 and read_data(4) == expected[-4:]
    assert invoke("Read", fd, 20) == 0
    assert invoke("Seek", fd, 20, 2) == len(expected) + 20 and invoke("Read", fd, 10) == 0
    expect_error("Seek", "EINVAL", fd, -1, 0)
    checks.append({"check": "actual ARM64 open/read/pread/seek returns original ZIP bytes, preserves offsets and handles EOF", "passed": True})

    assert invoke("Fstat", fd) == 0
    data = metadata()
    size = struct.unpack_from("<q", data, layout["length"])[0]
    mode = struct.unpack_from("<H", data, layout["mode"])[0]
    assert size == len(expected) and mode & 0o170000 == layout["S_IFREG"]
    assert struct.unpack_from("<II", data, layout["uid"]) == (501, 501)
    assert invoke("Stat", path, 1) == 0 and metadata() == data
    assert invoke("Close", fd) == 0
    expect_error("Read", "EBADF", fd, 10)
    expect_error("Close", "EBADF", fd)
    assert invoke("Stat", string(root + "/Fixtures"), 1) == 0
    assert struct.unpack_from("<H", metadata(), layout["mode"])[0] & 0o170000 == layout["S_IFDIR"]
    directory_fd = invoke("Open", string(root), layout["O_DIRECTORY"])
    expect_error("Read", "EISDIR", directory_fd, 1)
    invoke("Close", directory_fd)
    expect_error("Open", "ENOTDIR", path, layout["O_DIRECTORY"])
    checks.append({"check": "SDK stat layout reports real size and file type; closed descriptors and directory reads fail correctly", "passed": True})

    link = string(root + "/fixture-link")
    assert invoke("Stat", link, 0) == 0
    assert struct.unpack_from("<H", metadata(), layout["mode"])[0] & 0o170000 == layout["S_IFLNK"]
    count = invoke("Readlink", link, 5)
    assert count == 5 and read_data(count) == b"Fixtu"
    fd = invoke("Open", link, 0)
    assert invoke("Read", fd, 4096) == len(expected) and read_data(len(expected)) == expected
    invoke("Close", fd)
    expect_error("Open", "ELOOP", link, layout["O_NOFOLLOW"])
    expect_error("Readlink", "EINVAL", path, 20)
    checks.append({"check": "ZIP symlink lstat/readlink and confined resolution work without extracting or following host links", "passed": True})

    assert invoke("Access", path, 4) == 0
    expect_error("Access", "EACCES", path, 2)
    expect_error("Open", "EROFS", path, layout["O_WRONLY"])
    expect_error("Open", "ENOENT", string(root + "/missing.bin"), 0)
    expect_error("Open", "EACCES", string(root + "-other/Fixtures/io-fixture.bin"), 0)
    expect_error("Open", "EACCES", string(root + "/../../Windows/win.ini"), 0)
    expect_error("Open", "EACCES", string("C:\\Windows\\win.ini"), 0)
    expect_error("Open", "ENOENT", string(root + "/nonexistent/../Fixtures/io-fixture.bin"), 0)
    expect_error("Open", "ENOTDIR", string(root + "/Fixtures/io-fixture.bin/."), 0)
    expect_error("Open", "EFAULT", 0, 0)
    checks.append({"check": "read-only and root boundary errors reject writes, traversal and similar-prefix paths", "passed": True})

    with tempfile.TemporaryDirectory() as temporary:
        copy = Path(temporary) / "Files.ipa"
        payload = b"0123456789abcdef" * (9 * 1024 * 1024 // 16)
        with zipfile.ZipFile(ipa) as source, zipfile.ZipFile(copy, "w", zipfile.ZIP_DEFLATED) as target:
            for item in source.infolist():
                target.writestr(item, source.read(item.filename))
            target.writestr(runtime.loader.main_path + "/Fixtures/large.bin", payload)
            for name, destination in (("escape-link", "../../../../Windows/win.ini"), ("loop-link", "loop-link")):
                item = zipfile.ZipInfo(runtime.loader.main_path + "/" + name)
                item.create_system = 3
                item.external_attr = (stat.S_IFLNK | 0o777) << 16
                target.writestr(item, destination)
        runtime.filesystem.close_all()
        runtime = Runtime(copy)
        runtime.start()
        large = string(root + "/Fixtures/large.bin")
        fd = invoke("Open", large, 0)
        assert runtime.filesystem.cached_bytes == 0
        assert invoke("Pread", fd, 32, len(payload) - 32) == 32
        assert read_data(32) == payload[-32:]
        assert invoke("Read", fd, 32) == 32 and read_data(32) == payload[:32]
        assert runtime.filesystem.cached_bytes == 0
        assert runtime.filesystem.descriptors[fd].stream is not None
        invoke("Close", fd)
        expect_error("Open", "EACCES", string(root + "/escape-link"), 0)
        expect_error("Open", "ELOOP", string(root + "/loop-link"), 0)
        runtime.filesystem.close_all()
    assert hashlib.sha256(ipa.read_bytes()).hexdigest() == original_hash
    checks.append({"check": "large compressed resource streams without whole-file cache; escaping/looping links fail and original IPA hash stays unchanged", "passed": True})
    return {"passed": True, "checks": checks, "sdk_layout": layout,
            "original_ipa_sha256": original_hash, "fixture_sha256": hashlib.sha256(expected).hexdigest(),
            "host_paths_exposed": False, "read_only": True}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "files.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "bundle file checks; saved .build/reports/files.json")
