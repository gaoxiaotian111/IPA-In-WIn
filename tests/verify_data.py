"""Foundation resource and immutable byte semantics from a real ARM64 sample."""
import hashlib
import json
from pathlib import Path
import tempfile
from unittest.mock import patch
import zipfile

from runtime.engine import Runtime, RuntimeFailure
from runtime.sandbox import AppSandbox


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    runtime = Runtime(path)
    runtime.start()
    checks = []

    def invoke(name, *args):
        function = runtime.loader.export(runtime.loader.main, "_ProbeData" + name)
        assert function, name
        return runtime.call(function, args)

    def cstring(text):
        if text is None:
            return 0
        data = text.encode("utf-8") + b"\0"
        pointer = runtime.allocate(len(data))
        runtime.uc.mem_write(pointer, data)
        return pointer

    def text(address):
        return runtime.cstring(address) if address else None

    def resource(which, name, extension, directory=None):
        return text(invoke("Resource", which, cstring(name), cstring(extension), cstring(directory)))

    root = text(invoke("ResourceRoot", 0))
    assert root == text(invoke("ResourceRoot", 1))
    expected_path = root + "/Fixtures/io-fixture.bin"
    for which in range(4):
        assert resource(which, "Fixtures/io-fixture" if which in (0, 2) else "io-fixture", "bin", "Fixtures") == expected_path
    assert resource(1, "io-fixture.bin", None, "Fixtures") == expected_path
    assert resource(1, "missing", "bin", "Fixtures") is None
    assert resource(1, "../../outside", "bin", "Fixtures") is None
    assert resource(1, "io-fixture", "bin", "../") is None
    checks.append({"check": "NSBundle path/URL lookups use real resources and reject missing or escaping names", "passed": True})

    with zipfile.ZipFile(path) as archive:
        expected = archive.read(runtime.loader.main_path + "/Fixtures/io-fixture.bin")
    loaded = []
    for mode in range(4):
        data = invoke("Load", cstring(expected_path), mode)
        assert data
        assert invoke("Length", data) == len(expected)
        assert "data_pointer" not in runtime.objects[data]
        pointer = invoke("Bytes", data)
        assert pointer in runtime.posix.heap.blocks
        assert bytes(runtime.uc.mem_read(pointer, len(expected))) == expected
        assert invoke("Bytes", data) == pointer
        loaded.append(data)
    checks.append({"check": "NSData class/instance/file/error initializers read original bytes; stable guest C storage allocates only on bytes access", "passed": True})

    for instance in range(2):
        source = cstring("copy-原始-bytes")
        size = len("copy-原始-bytes".encode())
        data = invoke("Copy", source, size, instance)
        runtime.uc.mem_write(source, b"X" * size)
        pointer = invoke("Bytes", data)
        assert bytes(runtime.uc.mem_read(pointer, size)) == "copy-原始-bytes".encode()
        subset = invoke("Subrange", data, 2, 5)
        assert subset != data and invoke("Length", subset) == 5
        subset_pointer = invoke("Bytes", subset)
        assert subset_pointer != pointer
        assert bytes(runtime.uc.mem_read(subset_pointer, 5)) == "copy-原始-bytes".encode()[2:7]
    empty = invoke("Copy", 0, 0, 0)
    assert empty and invoke("Length", empty) == 0
    checks.append({"check": "NSData copies caller bytes and subranges into independent immutable objects, including valid empty data", "passed": True})

    for target, cocoa, posix in ((root + "/missing.bin", 260, 2), (root + "/../../secret", 257, 13), (root + "/Fixtures", 256, 21)):
        assert invoke("Load", cstring(target), 2) == 0
        assert invoke("ErrorCode") == cocoa
        assert text(invoke("ErrorDomain")) == "NSCocoaErrorDomain"
        assert invoke("UnderlyingCode") == posix
        assert text(invoke("UnderlyingDomain")) == "NSPOSIXErrorDomain"
    checks.append({"check": "file failures return nil with Cocoa read errors and actual underlying POSIX errno", "passed": True})

    try:
        invoke("Subrange", loaded[0], len(expected) - 1, 2)
        raise AssertionError("Out-of-bounds NSData read succeeded")
    except RuntimeFailure as exc:
        assert "range" in str(exc).lower()
    checks.append({"check": "out-of-bounds subdata fails explicitly without fabricated bytes", "passed": True})
    runtime.close()

    with tempfile.TemporaryDirectory() as temporary:
        sandbox = AppSandbox.for_ipa(Path(temporary), path)
        runtime = Runtime(path, sandbox=sandbox)
        runtime.start()
        host = sandbox.documents / "data.bin"
        guest = sandbox.guest_path("Documents/data.bin")
        payload = b"\0\xffdata from an ARM64 sandbox write\n"
        def file_call(name, *args):
            address = runtime.loader.export(runtime.loader.main, "_ProbeSandboxFiles" + name)
            assert address, name
            return runtime.call(address, args)
        source = runtime.allocate(len(payload))
        runtime.uc.mem_write(source, payload)
        fd = file_call("Open", cstring(guest), 0x202)
        assert fd >= 3
        assert file_call("Write", fd, source, len(payload)) == len(payload)
        assert file_call("Close", fd) == 0
        for mode in range(4):
            obj = invoke("Load", cstring(guest), mode)
            assert invoke("Length", obj) == len(payload)
            assert bytes(runtime.uc.mem_read(invoke("Bytes", obj), len(payload))) == payload
            assert not runtime.filesystem.descriptors
        assert invoke("Load", cstring(sandbox.guest_home + "-other/Documents/data.bin"), 2) == 0
        assert invoke("ErrorCode") == 257 and invoke("UnderlyingCode") == 13

        # An actual host file disappearing between lookup and open must return
        # NSError instead of leaving the emulator in RuntimeFailure.
        original_entry = runtime.filesystem.host_entry
        def removed_after_lookup(value, *args, **kwargs):
            entry = original_entry(value, *args, **kwargs)
            if value == guest:
                host.unlink()
            return entry
        with patch.object(runtime.filesystem, "host_entry", removed_after_lookup):
            assert invoke("Load", cstring(guest), 2) == 0
        assert invoke("ErrorCode") == 260 and invoke("UnderlyingCode") == 2
        assert runtime.failure is None and not runtime.filesystem.descriptors

        # Once open succeeded, unlink does not invalidate its descriptor. The
        # file size and bytes must come from that handle, not its old pathname.
        host.write_bytes(payload)
        original_open = runtime.filesystem.open
        def removed_after_open(value, *args, **kwargs):
            fd = original_open(value, *args, **kwargs)
            if value == guest:
                host.unlink()
            return fd
        with patch.object(runtime.filesystem, "open", removed_after_open):
            obj = invoke("Load", cstring(guest), 3)
        assert invoke("Length", obj) == len(payload)
        assert bytes(runtime.uc.mem_read(invoke("Bytes", obj), len(payload))) == payload
        assert runtime.failure is None and not runtime.filesystem.descriptors

        # A low-level read error must also close the opened descriptor before
        # surfacing through the Foundation NSError path.
        host.write_bytes(payload)
        with patch.object(runtime.filesystem, "content", side_effect=PermissionError(13, "denied during read")):
            assert invoke("Load", cstring(guest), 2) == 0
        assert invoke("ErrorCode") == 257 and invoke("UnderlyingCode") == 13
        assert runtime.failure is None and not runtime.filesystem.descriptors
        runtime.close()
    checks.append({"check": "ARM64-written sandbox NSData reads survive unlink after open; lookup/read races return NSError and close every descriptor", "passed": True})
    return {"passed": True, "checks": checks, "fixture_sha256": hashlib.sha256(expected).hexdigest(),
            "resource_path": expected_path, "scope": "immutable data, local IPA resources and confined app data files; no network"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "data.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "Foundation data checks; saved .build/reports/data.json")
