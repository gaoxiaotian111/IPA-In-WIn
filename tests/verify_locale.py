"""Compare actual ARM64 ctype operations with Apple's published C locale table."""
import hashlib
import json
from pathlib import Path
import struct

from runtime.engine import Runtime


APPLE_TABLE_SHA256 = "077bf6846c3b063b6279868b5105fa249617470b147eccd851867c6e4a4b1dab"


def run_checks(apps):
    runtime = Runtime(Path(apps) / "ProbeDynamic.ipa")
    runtime.start()
    checks = []

    def invoke(name, *args):
        function = runtime.loader.export(runtime.loader.main, "_ProbeLocale" + name)
        assert function, name
        return runtime.call(function, args)

    layout_pointer = runtime.loader.export(runtime.loader.main, "_ProbeLocaleLayout")
    layout = [runtime.read64(layout_pointer + index * 8) for index in range(18)]
    assert layout[:7] == [3208, 56, 60, 1084, 2108, 3136, 3184]
    address = invoke("Default")
    assert address == invoke("Current")
    assert bytes(runtime.uc.mem_read(address, 13)) == b"RuneMagANONE\0"
    tables = b"".join(bytes(runtime.uc.mem_read(address + offset, 1024)) for offset in layout[2:5])
    assert hashlib.sha256(tables).hexdigest() == APPLE_TABLE_SHA256
    checks.append({"check": "SDK RuneLocale ABI and all 768 table values match Apple's published C locale reference", "passed": True})

    results = invoke("Evaluate")
    masks = (0x500, 0x100, 0x20000, 0x200, 0x400, 0x800, 0x1000, 0x40000, 0x2000, 0x4000, 0x8000, 0x10000)
    types, lower, upper = struct.unpack("<256I", tables[:1024]), struct.unpack("<256I", tables[1024:2048]), struct.unpack("<256I", tables[2048:])
    for value in range(-1, 256):
        flags, low, up, runetype = struct.unpack("<IIII", runtime.uc.mem_read(results + (value + 1) * 16, 16))
        kind = types[value] if value >= 0 else 0
        expected_flags = sum(int(bool(kind & mask)) << index for index, mask in enumerate(masks))
        assert (flags, low, up, runetype) == (expected_flags, lower[value] if value >= 0 else 0xFFFFFFFF,
                                               upper[value] if value >= 0 else 0xFFFFFFFF, kind), value
    checks.append({"check": "real ARM64 ctype, tolower and toupper match reference for EOF and every byte 0..255", "passed": True})
    assert invoke("MBMax") == 1
    for category in range(7):
        assert runtime.cstring(invoke("Set", category, 0)) == "C"
    for name in ("C", "POSIX", ""):
        pointer = runtime.allocate(32)
        runtime.uc.mem_write(pointer, name.encode() + b"\0")
        assert runtime.cstring(invoke("Set", 0, pointer)) == "C"
    pointer = runtime.allocate(32)
    runtime.uc.mem_write(pointer, b"zh_CN.UTF-8\0")
    assert invoke("Set", 0, pointer) == 0 and invoke("Errno") == 2
    assert invoke("Set", 99, 0) == 0 and invoke("Errno") == 22
    assert runtime.cstring(invoke("Set", 0, 0)) == "C"
    checks.append({"check": "setlocale supports C/POSIX and isolated default, rejects unavailable locales and invalid categories without changing state", "passed": True})
    runtime.close()
    return {"passed": True, "checks": checks, "tables_sha256": APPLE_TABLE_SHA256,
            "reference": "https://github.com/apple-oss-distributions/Libc/blob/main/locale/FreeBSD/table.c",
            "scope": "Darwin initial C/NONE locale; Unicode/locale databases are not installed"}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "locale.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "C locale checks; saved .build/reports/locale.json")
