"""Execute actual ARM64 libc++ inline typeinfo operations and ABI loads."""
import json
from pathlib import Path

from runtime.engine import Runtime


def run_checks(apps):
    runtime = Runtime(Path(apps) / "ProbeDynamic.ipa")
    runtime.start()
    image = next(item for item in runtime.loader.images.values() if item.path.endswith("/ProbeFramework"))

    def invoke(name, *args):
        address = runtime.loader.export(image, "_" + name)
        assert address, "Missing real C++ sample export: " + name
        return runtime.call(address, args)

    checks = []
    assert runtime.cstring(invoke("CxxLengthName")) == "St12length_error"
    assert runtime.cstring(invoke("CxxRangeName")) == "St12out_of_range"
    assert invoke("CxxTypeEquality", 0) == 1 and invoke("CxxTypeEquality", 1) == 0
    for selection, name in ((0, "St12length_error"), (1, "St12out_of_range")):
        assert invoke("CxxTypeHash", selection) == runtime.cxx.resolve_data("__ZTS" + name)
    checks.append({"check": "libc++ guest inline name, equality and hash operate on real RTTI data", "passed": True})
    assert invoke("CxxBaseLayout") == 1
    checks.append({"check": "exception RTTI has out_of_range -> logic_error -> exception base links", "passed": True})
    assert invoke("CxxDynamicType") == 1
    checks.append({"check": "compiler-emitted guest polymorphic typeid reads dynamic vtable type information", "passed": True})
    assert invoke("CxxCanCatch", 0) == 1 and invoke("CxxCanCatch", 1) == 0
    checks.append({"check": "ABI can_catch vtable slot follows public zero-offset single inheritance", "passed": True})
    assert invoke("CxxPrivateLayout") == 1
    assert invoke("CxxVirtualLayout") == 1
    assert invoke("CxxPointerLayout") == 1
    checks.append({"check": "private, virtual-diamond and pointer RTTI preserve ABI flags and base records", "passed": True})
    table = runtime.cxx.resolve_data("__ZTVNSt3__115basic_streambufIcNS_11char_traitsIcEEEE")
    assert table and runtime.read64(table + 8) == runtime.cxx.resolve_data("__ZTINSt3__115basic_streambufIcNS_11char_traitsIcEEEE")
    try:
        runtime.call(runtime.read64(table + 16 + 6 * 8), (0,))
        raise AssertionError("Unimplemented streambuf virtual function silently succeeded")
    except RuntimeError as exc:
        assert "sync" in str(exc) and "not implemented" in str(exc), str(exc)
    checks.append({"check": "standard object vtables contain real RTTI and explicitly reject missing virtual behavior", "passed": True})
    typeinfo = runtime.cxx.resolve_data("__ZTISt12length_error")
    original_vptr = runtime.read64(typeinfo)
    try:
        invoke("CxxWriteReadOnlyTypeInfo")
        raise AssertionError("Guest write to read-only RTTI unexpectedly succeeded")
    except RuntimeError as exc:
        assert "type=22" in str(exc), str(exc)  # Unicorn UC_MEM_WRITE_PROT
    assert runtime.read64(typeinfo) == original_vptr
    checks.append({"check": "ARM64 write to read-only RTTI fails without altering type information", "passed": True})
    try:
        invoke("CxxThrowUnsupported")
        raise AssertionError("C++ throw must not silently succeed")
    except RuntimeError as exc:
        assert "cxa" in str(exc) or "unwind" in str(exc).lower(), str(exc)
    checks.append({"check": "unsupported C++ throw/unwind stops with explicit missing ABI operation", "passed": True})
    return {"passed": True, "checks": checks, "report": runtime.report()}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "cxx.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "C++ ABI checks; saved .build/reports/cxx.json")
