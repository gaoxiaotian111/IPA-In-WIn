"""Real ARM64 Darwin FILE, va_list, bounded output and byte preservation."""
import json
from pathlib import Path
import hashlib
import zipfile

from runtime.engine import Runtime


def run_checks(apps):
    runtime = Runtime(Path(apps) / "ProbeDynamic.ipa")
    runtime.start()
    image = runtime.loader.main

    def invoke(name, *args):
        address = runtime.loader.export(image, "_" + name)
        assert address, "Missing real stdio sample export: " + name
        return runtime.call(address, args)

    def raw(length):
        return bytes(runtime.uc.mem_read(invoke("StdioBuffer"), length))

    checks = []
    assert invoke("StdioStandardLayout") == 1
    checks.append({"check": "standard FILE pointers and cookie fields match Darwin arm64 headers", "passed": True})
    expected = b"-00012|0x00002a|1.25|abc  "
    assert invoke("StdioFormat", 0) == len(expected)
    assert raw(len(expected) + 1) == expected + b"\0"
    assert invoke("StdioFormat", 1) == len(b"-1234567890123:4294967295")
    assert raw(6) == b"-123\0U"
    checks.append({"check": "printf and va_list formatting preserve width, precision, return count and bounded writes", "passed": True})
    assert invoke("StdioFormat", 2) == 8 and raw(2) == b"UU"
    assert invoke("StdioFormat", 3) == 3 and raw(2) == b"\0U"
    checks.append({"check": "snprintf(NULL,0) and one-byte destination obey C bounds", "passed": True})
    assert invoke("StdioFormat", 4) == 3 and raw(4) == b"\xff:\0\0"
    assert invoke("StdioFormat", 5) == 1 and raw(2) == b"\xe4\0"
    checks.append({"check": "C character and string conversions preserve arbitrary bytes and partial UTF-8", "passed": True})
    before = len(runtime.logs)
    assert invoke("StdioOutput") == 1
    assert list(runtime.logs)[before:] == ["stdio:7/1.5\n", "va:ok:-9", "ABCD", "direct", "!"]
    checks.append({"check": "formatted streams, fwrite, FILE callbacks and SDK inline putc reach diagnostic logs", "passed": True})
    assert invoke("StdioInputState") == 1
    assert invoke("StdioErrorState") == 1
    checks.append({"check": "EOF/error flags agree between FILE macros and functions and clearerr resets both", "passed": True})
    ipa = Path(apps) / "ProbeDynamic.ipa"
    digest = hashlib.sha256(ipa.read_bytes()).hexdigest()
    root = "/Applications/" + runtime.loader.main_path.split("/", 1)[1]

    def string(value):
        data = value.encode() + b"\0"
        address = runtime.allocate(len(data))
        runtime.uc.mem_write(address, data)
        return address

    fixture = root + "/Fixtures/io-fixture.bin"
    with zipfile.ZipFile(ipa) as archive:
        expected = archive.read(runtime.loader.main_path + "/Fixtures/io-fixture.bin")
    stream = invoke("StdioFileOpen", string(fixture), string("rb"))
    assert stream and invoke("StdioFileDescriptor", stream) >= 3
    assert invoke("StdioFileUnbuffered", stream) == 0
    assert invoke("StdioFileRead", stream, 4, 2) == 2 and raw(8) == expected[:8]
    assert invoke("StdioFileTell", stream) == 8 and invoke("StdioFileFlags", stream) == 0
    assert invoke("StdioFileSeek", stream, -5, 2) == 0
    assert invoke("StdioFileRead", stream, 2, 4) == 2 and raw(5) == expected[-5:]
    assert invoke("StdioFileFlags", stream) == 5
    assert invoke("StdioFileTell", stream) == len(expected)
    assert invoke("StdioFileRewind", stream) == 0 and invoke("StdioFileFlags", stream) == 0
    assert invoke("StdioFileRead", stream, 1, 1) == 1 and raw(1) == expected[:1]
    checks.append({"check": "fopen/fread/seek/tell/rewind use original IPA bytes and partial-item EOF semantics", "passed": True})
    assert invoke("StdioFileCallback", stream, 4) == 0
    assert invoke("StdioFileCallback", stream, 0) == 3 and raw(3) == expected[:3]
    assert invoke("StdioFileCallback", stream, 3) == expected[3]
    for operation in (1, 2):
        assert invoke("StdioFileCallback", stream, operation) == -1
        assert invoke("StdioErrno") == 22 and invoke("StdioFileFlags", stream) == 10
        assert invoke("StdioFileClear", stream) == 0
    assert invoke("StdioFileWrite", stream) == 0 and invoke("StdioErrno") == 9
    assert invoke("StdioFileFlags", stream) == 10
    assert invoke("StdioFileRewind", stream) == 0 and invoke("StdioFileFlags", stream) == 0
    assert invoke("StdioFileClose", stream) == 0
    reopened = invoke("StdioFileOpen", string(fixture), string("r"))
    assert reopened and invoke("StdioFileRead", reopened, 1, 1) == 1 and raw(1) == expected[:1]
    assert invoke("StdioFileClose", reopened) == 0
    checks.append({"check": "FILE callbacks reject negative int counts, read-only streams report errors, and reopen resets offset", "passed": True})
    for path, mode, code in ((fixture, "wb", 30), (fixture, "r+", 30), ("/etc/passwd", "r", 13), (fixture + ".missing", "r", 2)):
        assert invoke("StdioFileOpen", string(path), string(mode)) == 0
        assert invoke("StdioErrno") == code
    assert not runtime.filesystem.descriptors
    assert hashlib.sha256(ipa.read_bytes()).hexdigest() == digest
    checks.append({"check": "fopen confines reads to the bundle, rejects write modes, releases fds and preserves the IPA", "passed": True})
    try:
        invoke("StdioFortifiedOverflow")
        raise AssertionError("Fortified destination size check silently succeeded")
    except RuntimeError as exc:
        assert "Fortified snprintf" in str(exc), str(exc)
    checks.append({"check": "Darwin fortified formatting checks the real destination object bound", "passed": True})
    try:
        invoke("StdioUnsupported")
        raise AssertionError("Unsupported hexadecimal float format silently succeeded")
    except RuntimeError as exc:
        assert "Unsupported format specifier %a" in str(exc), str(exc)
    checks.append({"check": "unsupported C format reports the exact specifier", "passed": True})
    return {"passed": True, "checks": checks, "report": runtime.report()}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "stdio.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "stdio checks; saved .build/reports/stdio.json")
