"""Execute Theos-built Swift ARM64 functions and their UIKit caller offline."""
import hashlib
import json
import os
from pathlib import Path
import struct
import tempfile

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
from unicorn import UC_HOOK_CODE

from runtime.engine import Runtime


def signed64(value):
    value &= (1 << 64) - 1
    return value - (1 << 64) if value >= 1 << 63 else value


def linked_libraries(data):
    libraries = []
    count = struct.unpack_from("<I", data, 16)[0]
    offset = 32
    for _ in range(count):
        command, size = struct.unpack_from("<II", data, offset)
        if command in (0xC, 0x80000018, 0x8000001F, 0x80000023):
            name_offset = struct.unpack_from("<I", data, offset + 8)[0]
            libraries.append(data[offset + name_offset:offset + size].split(b"\0", 1)[0].decode("utf-8"))
        offset += size
    return libraries


def run_checks(apps):
    path = Path(apps) / "ProbeSwift.ipa"
    runtime = Runtime(path)
    arithmetic = runtime.image.symbols["_ProbeSwiftArithmetic"]
    fold = runtime.image.symbols["_ProbeSwiftFold"]
    swift_symbols = {name: hex(value) for name, value in runtime.image.symbols.items()
                     if name.startswith("_$s") and ("Arithmetic" in name or "Fold" in name)}
    assert len(swift_symbols) >= 2, "Missing native Swift-mangled implementations"
    checks = []
    vectors = [(0, 0), (2, 5), (5, 2), (-3, 1), (2**32, 7), (2**63 - 1, 1), (-2**63, -1)]
    values = []
    for a, b in vectors:
        actual = runtime.call(arithmetic, (a, b))
        expected = signed64(a * 3 + b)
        assert actual == expected, (a, b, actual, expected)
        values.append({"a": a, "b": b, "expected": expected, "actual": actual})
    assert runtime.bridge_callbacks == 0, "Swift arithmetic unexpectedly used a host implementation"
    checks.append({"check": "seven Swift arithmetic vectors including 64-bit wraparound", "passed": True,
                   "vectors": values})
    folds = []
    for count, seed in ((0, 7), (1, 7), (8, 1), (257, 2**64 - 1), (1000, 123)):
        expected = seed
        for _ in range(count):
            expected = (expected * 1664525 + 1013904223) & ((1 << 64) - 1)
        actual = runtime.call(fold, (count, seed))
        assert actual == signed64(expected), (count, seed, actual, expected)
        folds.append({"count": count, "seed": seed, "actual": actual})
    assert runtime.bridge_callbacks == 0, "Swift loop unexpectedly used a host implementation"
    checks.append({"check": "five Swift loop vectors without any host API callback", "passed": True,
                   "vectors": folds})

    # A hook at one exported function address proves the UIKit shell calls the
    # actual Swift entry. This diagnostic hook never runs on every instruction.
    runtime = Runtime(path)
    entries = []
    runtime.uc.hook_add(UC_HOOK_CODE, lambda uc, address, size, data: entries.append(address),
                        begin=arithmetic, end=arithmetic)
    runtime.start()
    assert len(entries) == 1
    assert "Swift: 3 × 0 + 7 = 7" in [view["text"] for view in runtime.scene()["views"]]
    for title, text in (("+ 1", "Swift: 3 × 1 + 7 = 10"),
                        ("− 1", "Swift: 3 × 0 + 7 = 7"),
                        ("− 1", "Swift: 3 × -1 + 7 = 4"),
                        ("Reset", "Swift: 3 × 0 + 7 = 7")):
        button = next(view for view in runtime.scene()["views"] if view["text"] == title)
        runtime.activate(button["address"])
        assert text in [view["text"] for view in runtime.scene()["views"]]
    assert len(entries) == 5, entries
    checks.append({"check": "UIKit startup and four actions enter the real Swift export", "passed": True,
                   "swift_export_entries": len(entries)})

    traced = Runtime(path, trace=True)
    assert traced.call(arithmetic, (2, 5)) == 11
    assert traced.call(fold, (8, 1)) == signed64(folds[2]["actual"])
    assert traced.instructions > 0
    checks.append({"check": "instruction-trace mode matches normal Swift execution", "passed": True})

    # Test the existing standalone player and real Qt click delivery with the
    # Swift-containing IPA, never opening a visible desktop window.
    os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
    from PySide6.QtWidgets import QApplication
    from player import PlayerWindow
    from verify_gui import click_guest, wait_for
    app = QApplication.instance() or QApplication([])
    app.setQuitOnLastWindowClosed(False)
    with tempfile.TemporaryDirectory() as directory:
        window = PlayerWindow(path, directory)
        try:
            window.show()
            wait_for(lambda: window.ready)
            click_guest(window, "+ 1")
            assert "Swift: 3 × 1 + 7 = 10" in [view["text"] for view in window.report["scene"]["views"]]
        finally:
            window.close()
            assert not window.thread.isRunning()
    checks.append({"check": "offscreen Qt click updates a value computed by Swift ARM64", "passed": True})
    disassembler = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    disassembly = [f"0x{instruction.address:x}: {instruction.mnemonic} {instruction.op_str}"
                   for instruction in disassembler.disasm(bytes(runtime.uc.mem_read(arithmetic, 56)), arithmetic)]
    return {"passed": True, "checks": checks, "ipa_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "binary_sha256": runtime.binary_sha256, "architecture": "arm64", "platform": "iOS",
            "swift_symbols": swift_symbols, "swift_entry_disassembly": disassembly,
            "linked_libraries": linked_libraries(runtime.image.data),
            "phone_used": False, "computer_use": False,
            "scope": "Optimized Swift integer functions called through C ABI and Objective-C UIKit; full Swift runtime not implemented"}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    report = project / ".build" / "reports" / "swift.json"
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "Swift checks; saved .build/reports/swift.json")
