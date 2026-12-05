"""Null-import attribution needs matching ARM64 instructions and Mach-O binding."""
import json
from pathlib import Path
import struct
from types import SimpleNamespace

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_MEM_FETCH_UNMAPPED, UC_MEM_READ_UNMAPPED

from runtime.diagnostics import null_import_call
from runtime.engine import Runtime, RuntimeFailure
from runtime.macho import Binding, Dylib


def call_bytes(call, stub):
    offset = stub - call
    assert offset % 4 == 0 and -(1 << 27) <= offset < 1 << 27
    return struct.pack("<I", 0x94000000 | ((offset >> 2) & 0x03FFFFFF))


def stub_bytes(stub, pointer):
    pages = (pointer >> 12) - (stub >> 12)
    assert -(1 << 20) <= pages < 1 << 20 and pointer % 8 == 0
    immediate = pages & 0x1FFFFF
    return struct.pack("<III", 0x90000010 | ((immediate & 3) << 29) | ((immediate >> 2) << 5),
                       0xF9400210 | (((pointer & 0xFFF) // 8) << 10), 0xD61F0200)


def make_fault(call):
    return {"access": UC_MEM_FETCH_UNMAPPED, "address": "0x0", "pc": "0x0", "registers": {"x30": hex(call + 4)}}


def run_checks(apps):
    checks = []
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    base = 0x200000
    uc.mem_map(base, 0x5000)
    records = [Binding(0x3028, "_MissingFixtureFunction", 0, 1, True)]
    image = SimpleNamespace(binding_records=lambda: records, dylibs=[Dylib("/usr/lib/libFixture.dylib")])
    owner = SimpleNamespace(path="Payload/Fixture.app/Fixture", image=image, slide=base)
    runtime = SimpleNamespace(uc=uc, loader=SimpleNamespace(images={owner.path: owner}))

    def install(call, stub, pointer):
        uc.mem_write(call, call_bytes(call, stub))
        uc.mem_write(stub, stub_bytes(stub, pointer))
        uc.mem_write(pointer, bytes(8))
        return make_fault(call)

    # Positive BL/ADRP displacements and an 8-byte GOT offset within its page.
    call, stub, pointer = base + 0x80, base + 0x1100, base + records[0].address
    fault = install(call, stub, pointer)
    snapshot = bytes(uc.mem_read(base, 0x5000))
    found = null_import_call(runtime, fault)
    assert found == {"symbol": "_MissingFixtureFunction", "owner": owner.path, "weak": True,
                     "library": "/usr/lib/libFixture.dylib", "library_ordinal": 1,
                     "call_address": hex(call), "stub_address": hex(stub),
                     "pointer_address": hex(pointer), "pointer_value": "0x0"}
    assert bytes(uc.mem_read(base, 0x5000)) == snapshot
    assert fault == make_fault(call)
    checks.append({"check": "exact BL/ADRP/LDR/BR and relocated GOT binding identify the symbol without modifying guest state", "passed": True})

    # Both signed PC-relative encodings must work in the backward direction.
    records[:] = [Binding(0xA8, "_BackwardFixtureFunction", 0, -2, False)]
    call, stub, pointer = base + 0x4100, base + 0x3100, base + records[0].address
    fault = install(call, stub, pointer)
    backward = null_import_call(runtime, fault)
    assert backward["symbol"] == "_BackwardFixtureFunction" and backward["weak"] is False
    assert backward["library"] is None and backward["library_ordinal"] == -2
    checks.append({"check": "negative BL and ADRP displacements resolve correctly; nonweak bindings are reported without calling them missing", "passed": True})

    uc.mem_write(pointer, struct.pack("<Q", 0x1234))
    assert null_import_call(runtime, fault) is None
    uc.mem_write(pointer, bytes(8))
    original_records = records[:]
    records.clear()
    assert null_import_call(runtime, fault) is None
    records[:] = original_records * 2
    assert null_import_call(runtime, fault) is None
    records[:] = original_records
    for offset, instruction in ((0, 0x14000000),):  # B is not BL.
        original = bytes(uc.mem_read(call + offset, 4))
        uc.mem_write(call + offset, struct.pack("<I", instruction))
        assert null_import_call(runtime, fault) is None
        uc.mem_write(call + offset, original)
    original_stub = bytes(uc.mem_read(stub, 12))
    for offset, instruction in ((0, 0x90000011), (4, 0xF9400230), (8, 0xD61F0220)):
        # Different ADRP register, different LDR base, or BR X17.
        uc.mem_write(stub + offset, struct.pack("<I", instruction))
        assert null_import_call(runtime, fault) is None
        uc.mem_write(stub, original_stub)
    for changed in ({"access": UC_MEM_READ_UNMAPPED}, {"address": "0x4"}, {"pc": "0x4"},
                    {"registers": {"x30": "0x3"}}, {"registers": {"x30": "0x900004"}},
                    {"registers": {}}, {"pc": "invalid"}):
        assert null_import_call(runtime, fault | changed) is None
    # Valid-looking code must not hide inaccessible GOT or instruction memory.
    uc.mem_write(stub, stub_bytes(stub, 0x900000))
    assert null_import_call(runtime, fault) is None
    uc.mem_write(stub, original_stub)
    uc.mem_write(call, call_bytes(call, 0x900000))
    assert null_import_call(runtime, fault) is None
    checks.append({"check": "nonzero targets, absent/ambiguous bindings, other instructions, unreadable memory and unrelated faults produce no attribution", "passed": True})

    actual = Runtime(Path(apps) / "ProbeDynamic.ipa")
    try:
        actual.start()
        bindings = [(loaded, binding) for loaded in actual.loader.images.values()
                    for binding in loaded.image.binding_records() if binding.symbol == "_AuditMissingWeakFunction"]
        assert len(bindings) == 1
        loaded, binding = bindings[0]
        actual_pointer = binding.address + loaded.slide
        assert binding.weak and actual.read64(actual_pointer) == 0
        # The SDK sample checks for NULL rather than calling it. A tiny legal
        # ARM64 caller in test-only memory exercises its real unresolved GOT.
        code_page = 0x280000000
        actual.uc.mem_map(code_page, 4096)
        actual_call, actual_stub = code_page + 0x100, code_page + 0x200
        actual.uc.mem_write(actual_call, call_bytes(actual_call, actual_stub))
        actual.uc.mem_write(actual_stub, stub_bytes(actual_stub, actual_pointer))
        try:
            actual.call(actual_call)
            raise AssertionError("Null weak import unexpectedly executed")
        except RuntimeFailure as exc:
            assert "_AuditMissingWeakFunction" in str(exc)
        fault = actual.memory_fault
        assert fault["imported_symbol"] == "_AuditMissingWeakFunction"
        context = fault["import_context"]
        assert context["owner"] == loaded.path and context["weak"] is True
        assert context["pointer_address"] == hex(actual_pointer)
        assert actual.read64(actual_pointer) == 0
        checks.append({"check": "real ProbeDynamic absent weak binding reaches the fault hook and reports its symbol without patching or executing a replacement", "passed": True})
    finally:
        actual.close()
    return {"passed": True, "checks": checks, "real_null_import": context,
            "scope": "diagnostic attribution only for exact conventional ARM64 null import calls"}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "diagnostics.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "import fault diagnostic checks; saved .build/reports/diagnostics.json")
