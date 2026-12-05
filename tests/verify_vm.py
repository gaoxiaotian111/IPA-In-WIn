"""Theos ARM64 checks for real anonymous mappings and enforced permissions."""
import json
from pathlib import Path

from runtime.engine import Runtime, RuntimeFailure
from runtime.cxx import DATA as CXX_DATA


FIELDS = ("NONE", "READ", "WRITE", "EXEC", "ANON", "PRIVATE", "SHARED", "FIXED",
          "NORMAL", "RANDOM", "SEQUENTIAL", "WILLNEED", "DONTNEED", "FREE", "FREE_REUSABLE", "FREE_REUSE",
          "EINVAL", "ENOMEM", "EACCES", "EBADF", "ENOTSUP", "TAG")


def setup(ipa, trace=False):
    runtime = Runtime(ipa, trace=trace)
    runtime.start()

    def invoke(name, *args):
        address = runtime.loader.export(runtime.loader.main, "_ProbeVM" + name)
        assert address, name + " must be compiled into the actual IPA"
        value = runtime.call(address, args)
        if name in ("Unmap", "Protect", "Advise", "Errno", "Open", "Close", "Execute"):
            value &= 0xFFFFFFFF
            return value - 0x100000000 if value >= 0x80000000 else value
        return value

    pointer = runtime.loader.export(runtime.loader.main, "_ProbeVMLayout")
    assert pointer
    layout = dict(zip(FIELDS, (runtime.read64(pointer + index * 8) for index in range(len(FIELDS)))))
    return runtime, invoke, layout


def check_mode(ipa, trace=False):
    runtime, call, constants = setup(ipa, trace)
    try:
        checks = []
        page = call("PageSize")
        assert page == runtime.vm.report()["page_size"] == 16384
        flags = constants["ANON"] | constants["PRIVATE"]
        rw = constants["READ"] | constants["WRITE"]

        def expect_error(name, error, *args):
            assert call(name, *args) == -1, (name, args)
            assert call("Errno") == constants[error], (name, error, call("Errno"))
            assert runtime.failure is None

        assert call("Available") == 3
        assert any(item.symbol == "_mmap" and item.weak for item in runtime.image.binding_records())
        assert runtime.cxx.ready
        cxx_before = bytes(runtime.uc.mem_read(CXX_DATA, 65536))
        base = call("Map", 0, 3 * page - 7, rw, flags, -1, 123)
        assert base > 0 and base % page == 0
        assert runtime.vm.mapped_bytes == 3 * page
        assert all(call("Checksum", base + offset, 1024) == 0 for offset in range(0, 3 * page, 1024))
        assert call("Write", base + 3 * page - 1, 93) == 93
        checks.append({"check": "weak mmap resolves, 16KiB rounding, anonymous zero fill and real ARM64 read/write", "passed": True})

        first, third = base, base + 2 * page
        assert call("Write", first, 17) == 17 and call("Write", third, 29) == 29
        assert call("Unmap", base + page, page) == 0
        assert runtime.vm.mapped_bytes == 2 * page
        replacement = call("Map", base + page, page, rw, flags | constants["FIXED"], -1, 0)
        assert replacement == base + page and call("Read", replacement) == 0
        assert call("Read", first) == 17 and call("Read", third) == 29
        assert call("Write", replacement, 88) == 88
        assert call("Map", replacement, page, rw, flags | constants["FIXED"], -1, 0) == replacement
        assert call("Read", replacement) == 0 and call("Read", first) == 17 and call("Read", third) == 29
        hint = call("Map", base, page, rw, flags, -1, 0)
        assert hint != base and hint % page == 0
        assert call("Read", first) == 17
        assert call("Unmap", hint, page) == 0
        checks.append({"check": "middle unmap, fixed replacement, zero fill and occupied hint preserve neighboring bytes", "passed": True})

        assert call("Protect", base + page, page, constants["READ"]) == 0
        assert len(runtime.vm.regions) == 3
        assert call("Read", base + page) == 0
        assert call("Write", first, 18) == 18 and call("Write", third, 30) == 30
        assert call("Protect", base + page, 1, rw) == 0
        assert len(runtime.vm.regions) == 1
        assert call("Write", base + 2 * page - 1, 76) == 76
        assert call("Protect", base, 0, rw) == 0
        checks.append({"check": "mprotect splits and coalesces intervals with rounded partial-page lengths", "passed": True})

        for advice in ("NORMAL", "RANDOM", "SEQUENTIAL", "WILLNEED", "DONTNEED"):
            assert call("Advise", base + 1, 1, constants[advice]) == 0
        assert call("Read", base) == 18
        assert call("Advise", base + 1, 1, constants["FREE"]) == 0
        assert all(call("Checksum", base + offset, 1024) == 0 for offset in range(0, page, 1024))
        assert call("Write", base, 47) == 47
        assert call("Advise", base, page, constants["FREE_REUSABLE"]) == 0
        assert call("Advise", base, page, constants["FREE_REUSE"]) == 0
        assert all(call("Checksum", base + offset, 1024) == 0 for offset in range(0, page, 1024))
        assert call("Read", third) == 30
        checks.append({"check": "advice preserves mappings and DONTNEED data; FREE discards backing bytes within its pages", "passed": True})

        expect_error("Map", "EINVAL", 0, 0, rw, flags, -1, 0)
        expect_error("Map", "EINVAL", base + 1, page, rw, flags | constants["FIXED"], -1, 0)
        expect_error("Map", "EINVAL", 0, page, rw, constants["ANON"], -1, 0)
        expect_error("Map", "EINVAL", 0, page, rw, flags | (1 << 30), -1, 0)
        expect_error("Protect", "EINVAL", base + 1, page, rw)
        expect_error("Unmap", "EINVAL", base, 0)
        expect_error("Unmap", "EINVAL", base + 1, page)
        expect_error("Advise", "EINVAL", base, page, 99)
        expect_error("Map", "ENOMEM", 0, runtime.vm.limit + page, rw, flags, -1, 0)
        expect_error("Map", "EBADF", 0, page, rw, constants["PRIVATE"], -1, 0)
        expect_error("Map", "EINVAL", 0, page, rw, constants["PRIVATE"], -1, 1)

        text = ("/Applications/" + runtime.loader.main_path.split("/", 1)[1] + "/Info.plist").encode() + b"\0"
        path = runtime.allocate(len(text))
        runtime.uc.mem_write(path, text)
        descriptor = call("Open", path)
        assert descriptor >= 3
        expect_error("Map", "ENOTSUP", 0, page, constants["READ"], constants["PRIVATE"], descriptor, 0)
        assert call("Close", descriptor) == 0
        protected = runtime.allocate(page)
        expect_error("Map", "EACCES", protected & -page, page, rw, flags | constants["FIXED"], -1, 0)
        expect_error("Map", "EACCES", CXX_DATA, page, rw, flags | constants["FIXED"], -1, 0)
        checks.append({"check": "invalid arguments, unavailable file mapping, budget and reserved runtime ranges return errno", "passed": True})

        tagged = call("Map", 0, page, constants["WRITE"], flags, constants["TAG"], 0)
        assert tagged > 0
        assert any(region.start == tagged and region.tag == 240 for region in runtime.vm.regions)
        assert call("Write", tagged, 91) == call("Read", tagged) == 91
        assert call("Unmap", tagged, page) == 0
        checks.append({"check": "Mach VM tags survive anonymous mapping and Darwin write protection implies readable pages", "passed": True})

        assert call("Unmap", base + page, page) == 0
        expect_error("Protect", "ENOMEM", base, 3 * page, rw)
        expect_error("Advise", "EINVAL", base, 3 * page, constants["NORMAL"])
        assert call("Unmap", base, 3 * page) == 0
        assert call("Unmap", base, 3 * page) == 0
        assert runtime.vm.mapped_bytes == 0 and not runtime.vm.regions

        code = call("Map", 0, page, rw, flags, -1, 0)
        call("Code", code)
        assert call("Protect", code, page, constants["READ"] | constants["EXEC"]) == 0
        assert call("Execute", code) == 42
        assert call("Unmap", code, page) == 0
        assert bytes(runtime.uc.mem_read(CXX_DATA, 65536)) == cxx_before
        framework = next(item for item in runtime.loader.images.values() if item.path.endswith("/ProbeFramework"))
        type_name = runtime.call(runtime.loader.export(framework, "_CxxLengthName"))
        assert runtime.cstring(type_name) == "St12length_error"
        checks.append({"check": "holes fail protection checks, unmapping releases budget and guest-generated code executes after RX protection", "passed": True})
        return {"checks": checks, "report": runtime.report()}
    finally:
        runtime.close()


def check_fault(ipa, mode, trace=False):
    runtime, call, constants = setup(ipa, trace)
    try:
        page = call("PageSize")
        flags = constants["ANON"] | constants["PRIVATE"]
        base = call("Map", 0, page, constants["READ"] | constants["WRITE"], flags, -1, 0)
        assert call("Write", base, 51) == 51
        action, args = "Read", (base,)
        if mode == "none":
            assert call("Protect", base, page, constants["NONE"]) == 0
        elif mode == "write":
            assert call("Protect", base, page, constants["READ"]) == 0
            action, args = "Write", (base, 99)
        elif mode == "execute":
            call("Code", base)
            action = "Execute"
        else:
            assert call("Unmap", base, page) == 0
        try:
            call(action, *args)
        except RuntimeFailure:
            fault = runtime.memory_fault
            assert fault and int(fault["address"], 16) == base, (mode, fault)
            expected_access = {"none": 23, "write": 22, "execute": 24, "unmap": 19}[mode]
            assert fault["access"] == expected_access, (mode, fault)
            return {"check": mode + " protection is enforced by actual ARM64 memory access", "passed": True}
        raise AssertionError(mode + " must fault")
    finally:
        runtime.close()


def check_lazy_cxx(apps):
    runtime = Runtime(Path(apps) / "ProbeCounter.ipa")
    try:
        assert not runtime.cxx.ready
        def mmap(hint):
            return runtime.call(runtime.resolve_import("_mmap"), (hint, 16384, 3, 0x1002, -1, 0))
        base = mmap(CXX_DATA)
        assert base > 0 and base != CXX_DATA
        runtime.uc.mem_write(base, b"vm-cxx-isolation")
        type_name = runtime.cxx.resolve_data("__ZTSSt12length_error")
        assert runtime.cstring(type_name) == "St12length_error"
        assert bytes(runtime.uc.mem_read(base, 16)) == b"vm-cxx-isolation"
        assert runtime.call(runtime.resolve_import("_munmap"), (base, 16384)) == 0
        return {"check": "anonymous hint allocation preserves the reserved region before lazy C++ metadata creation", "passed": True}
    finally:
        runtime.close()


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    modes = {name: check_mode(ipa, trace) for name, trace in (("native_jit", False), ("instruction_trace", True))}
    faults = [check_fault(ipa, mode) for mode in ("none", "write", "execute", "unmap")]
    return {"passed": True, "checks": modes["native_jit"]["checks"] + faults + [check_lazy_cxx(apps)], "modes": modes}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "vm.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "anonymous VM checks; saved .build/reports/vm.json")
