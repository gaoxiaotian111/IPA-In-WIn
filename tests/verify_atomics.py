"""Exercise imported OSAtomic and native ARM64 exclusive operations together."""
import json
from pathlib import Path
from unicorn import UC_HOOK_MEM_WRITE
from runtime.engine import Runtime, RuntimeFailure
from runtime.atomics import AtomicBridge, OPERATIONS
from runtime.atomic_code import CODE


def create_runtime(apps, native=True, trace=False):
    previous = AtomicBridge.native_code_enabled
    try:
        AtomicBridge.native_code_enabled = native
        runtime = Runtime(Path(apps) / "ProbeDynamic.ipa", trace=trace)
    finally:
        AtomicBridge.native_code_enabled = previous
    runtime.start()
    return runtime


def invoke(runtime, name, *args):
    target = runtime.loader.export(runtime.loader.main, "_ProbeAtomic" + name)
    assert target, name
    return runtime.call(target, args)


def run_checks(apps):
    checks = []
    for native, trace in ((True, False), (True, True), (False, False), (False, True)):
        runtime = create_runtime(apps, native, trace)
        try:
            def call(name, *args):
                return invoke(runtime, name, *args)
            def put(value, width=32):
                runtime.uc.mem_write(pointer, (value & ((1 << width) - 1)).to_bytes(width // 8, "little"))
            def get(width=32):
                return int.from_bytes(runtime.uc.mem_read(pointer, width // 8), "little")
            pointer = runtime.allocate(32)
            put(0x7FFFFFFF)
            assert call("Increment", pointer) & 0xFFFFFFFF == 0x80000000 and get() == 0x80000000
            assert call("Decrement", pointer) & 0xFFFFFFFF == 0x7FFFFFFF
            assert call("Add32", -7, pointer) & 0xFFFFFFFF == 0x7FFFFFF8
            put(0xFFFFFFFFFFFFFFFF, 64)
            assert call("Add64", 2, pointer) == 1 and get(64) == 1
            put(0x100000000, 64)
            assert call("Add64", 0x200000000, pointer) == 0x300000000
            put(0xF0)
            assert call("Or", 0x0F, pointer) == 0xFF and get() == 0xFF
            assert call("And", 0xAA, pointer) == 0xFF and get() == 0xAA
            assert call("Xor", 0x0F, pointer) == 0xAA and get() == 0xA5
            for width, name in ((32, "CAS32"), (64, "CAS64"), (64, "CASPointer")):
                value = 0x87654321 if width == 32 else 0x1234567887654321
                put(value, width)
                assert call(name, value + 1, 4, pointer) == 0 and get(width) == value
                assert call(name, value, 5, pointer) == 1 and get(width) == 5
            put(0, 64)
            for bit in (0, 7, 8, 31, 63):
                assert call("Set", bit, pointer) == 0
                assert bytes(runtime.uc.mem_read(pointer + bit // 8, 1))[0] & (0x80 >> (bit % 8))
                assert call("Set", bit, pointer) == 1
                assert call("Clear", bit, pointer) == 1
                assert call("Clear", bit, pointer) == 0
            assert get(64) == 0
            call("Lock", pointer)
            assert get() != 0 and call("Try", pointer) == 0
            call("Unlock", pointer)
            assert get() == 0 and call("Try", pointer) == 1
            call("Unlock", pointer)
            put(4)
            assert call("Inline", pointer) == 11
            assert call("Add32", 3, pointer) == 14
            assert call("Inline", pointer) == 21 and get() == 21
            call("Barrier")
            put(0)
            assert call("Signed32", pointer) == -1
            put(0)
            before = runtime.bridge_callbacks
            assert call("Loop", 23, pointer) == 276 and get() == 23
            assert runtime.bridge_callbacks - before == (0 if native else 23)
            mapped = runtime.vm.mmap(0, 16384, 3, 0x1002, -1, 0)
            runtime.uc.mem_write(mapped, (5).to_bytes(4, "little"))
            runtime.vm.mprotect(mapped, 16384, 1)
            writes = []
            hook = runtime.uc.hook_add(UC_HOOK_MEM_WRITE, lambda *args: writes.append(args),
                                       begin=mapped, end=mapped + 3)
            assert call("CAS32", 6, 9, mapped) == 0
            assert not writes and bytes(runtime.uc.mem_read(mapped, 4)) == (5).to_bytes(4, "little")
            runtime.uc.hook_del(hook)
            runtime.vm.munmap(mapped, 16384)
            call("Lock", pointer) if get() == 0 else None
            put(1)
            try:
                call("Lock", pointer)
                raise AssertionError("contended single-thread lock must fail")
            except RuntimeFailure as exc:
                assert "deadlock" in str(exc)
            checks.append({"check": "integer overflow, original/new bitwise results, CAS, bit numbering, spinlock and inline ARM64 exclusives",
                           "mode": ("native" if native else "bridge") + ("_trace" if trace else "_jit"), "passed": True})
        finally:
            runtime.close()
    checks.append(check_differential(apps))
    for native in (True, False):
        for operation in ("write", "read", "cas", "spinlock"):
            checks.append(check_fault(apps, native, operation))
    return {"passed": True, "checks": checks,
            "source": "iPhoneOS16.5 SDK libkern/OSAtomicDeprecated.h and OSSpinLockDeprecated.h",
            "scope": "one guest executor; barriers serialize guest operations, no parallel guest threads"}


def check_differential(apps):
    native, bridge = create_runtime(apps), create_runtime(apps, False)
    try:
        assert set(CODE) == set(OPERATIONS) | {"_OSMemoryBarrier"}
        pointers = {runtime: runtime.allocate(16) for runtime in (native, bridge)}
        for name in CODE:
            action, width, _ = OPERATIONS.get(name, ("Barrier", 64, False))
            for value in (0, 0x80000001, 0xFFFFFFFFFFFFFFFF, 0x123456789ABCDEF0):
                results, contents = [], []
                for runtime in (native, bridge):
                    pointer = pointers[runtime]
                    initial = value & ((1 << width) - 1)
                    runtime.uc.mem_write(pointer, value.to_bytes(8, "little"))
                    if action.startswith("Bit"):
                        args = (value & 63, pointer)
                    elif action == "CAS":
                        args = (initial + (value & 1), 0xFEDCBA9876543210, pointer)
                    elif action in ("Increment", "Decrement"):
                        args = (pointer,)
                    elif action == "Barrier":
                        args = ()
                    else:
                        args = (0x100000005, pointer)
                    before = runtime.bridge_callbacks
                    results.append(runtime.call(runtime.resolve_import(name), args))
                    assert runtime.bridge_callbacks - before == int(runtime is bridge)
                    contents.append(bytes(runtime.uc.mem_read(pointer, 8)))
                assert results[0] == results[1] and contents[0] == contents[1], (name, value, results, contents)
        return {"check": "all 39 native entry points match the permission-checked bridge across 156 vectors without callbacks", "passed": True}
    finally:
        native.close()
        bridge.close()


def check_fault(apps, native, operation):
    runtime = create_runtime(apps, native)
    try:
        pointer = runtime.vm.mmap(0, 16384, 3, 0x1002, -1, 0)
        runtime.uc.mem_write(pointer, (5).to_bytes(4, "little"))
        runtime.vm.mprotect(pointer, 16384, 0 if operation == "read" else 1)
        name, args = {"write": ("Add32", (1, pointer)), "read": ("Increment", (pointer,)),
                      "cas": ("CAS32", (5, 9, pointer)), "spinlock": ("Unlock", (pointer,))}[operation]
        try:
            invoke(runtime, name, *args)
        except RuntimeFailure as error:
            if native and operation != "spinlock":
                assert runtime.memory_fault and runtime.memory_fault["access"] == (23 if operation == "read" else 22)
            else:
                assert "protection" in str(error)
            assert bytes(runtime.uc.mem_read(pointer, 4)) == (5).to_bytes(4, "little")
            return {"check": ("native" if native else "bridge") + " " + operation + " respects page protection without modifying memory", "passed": True}
        raise AssertionError("OSAtomic must not bypass page protection")
    finally:
        runtime.close()


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    (root / ".build" / "reports" / "atomics.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "atomic modes; saved .build/reports/atomics.json")
