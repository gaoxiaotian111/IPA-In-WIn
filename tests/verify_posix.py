"""Validate Darwin process queries using an actual iPhoneOS SDK C probe."""
import json
import os
from pathlib import Path
import struct
import time

from runtime.engine import Runtime, RuntimeFailure
from runtime.availability import NATIVE_CLASSES


LAYOUT = ("size", "extern_size", "starttime", "flags", "status", "pid", "opid", "command", "command_size",
          "ppid", "pgid", "tty", "ruid", "svuid", "rgid", "svgid", "cred_refs", "euid", "ngroups", "groups",
          "P_LP64", "P_TRACED", "SRUN", "ENOMEM", "EINVAL", "EFAULT", "ENOENT", "EPERM", "ENOTSUP",
          "CTL_KERN", "KERN_PROC", "KERN_PROC_PID", "CPU_TYPE_ARM64")


def export(runtime, name):
    address = runtime.loader.export(runtime.loader.main, "_ProbeSystem" + name)
    assert address, name
    return address


def call(runtime, name, *args):
    value = runtime.call(export(runtime, name), args)
    if name in ("Query", "BadMIB", "Errno", "PID", "PPID", "CheckIdentity"):
        value &= 0xFFFFFFFF
        return value - 0x100000000 if value & 0x80000000 else value
    if name == "StackGuard":
        return value & 0xFFFFFFFFFFFFFFFF
    return value


def run_checks(apps):
    runtime = Runtime(Path(apps) / "ProbeDynamic.ipa")
    runtime.start()
    pointer = export(runtime, "Layout")
    layout = dict(zip(LAYOUT, [runtime.read64(pointer + index * 8) for index in range(len(LAYOUT))]))
    checks = []
    assert call(runtime, "WeakAvailability") == 3
    bindings = runtime.image.binding_records()
    assert any(binding.symbol == "_sysctl" and binding.weak for binding in bindings)
    assert any(binding.symbol == "_sysctlbyname" and binding.weak for binding in bindings)
    assert "NSOperationQueue" in NATIVE_CLASSES and "NSNull" in NATIVE_CLASSES
    checks.append({"check": "implemented sysctl functions bind non-null through actual Mach-O weak imports", "passed": True})
    assert layout["size"] == 648 and layout["flags"] == 32
    assert call(runtime, "CheckIdentity") == 255
    data = bytes(runtime.uc.mem_read(call(runtime, "Process"), layout["size"]))
    field = lambda name: struct.unpack_from("<I", data, layout[name])[0]
    assert field("pid") == os.getpid() and field("ppid") == os.getppid()
    assert field("flags") == layout["P_LP64"] and data[layout["status"]] == layout["SRUN"]
    assert all(field(name) == 501 for name in ("ruid", "svuid", "rgid", "svgid", "euid", "groups"))
    stamp, micros = struct.unpack_from("<qi", data, layout["starttime"])
    assert abs(stamp + micros / 1_000_000 - time.time()) < 10
    command = data[layout["command"]:layout["command"] + layout["command_size"]].split(b"\0")[0]
    assert command == runtime.info["CFBundleExecutable"].encode()[:16]
    checks.append({"check": "SDK sizeof/offsetof match and real ARM64 sees consistent process identity, start time and command", "passed": True})

    assert call(runtime, "Query", -1, 0, 1) == 0
    assert call(runtime, "ReturnedLength") == layout["size"] * 6
    assert call(runtime, "Query", -1, layout["size"] - 1, 0) == -1
    assert call(runtime, "Errno") == layout["ENOMEM"] and call(runtime, "ReturnedLength") == 0
    assert bytes(runtime.uc.mem_read(call(runtime, "Process"), layout["size"])) == b"\xa5" * layout["size"]
    assert call(runtime, "Query", 0, layout["size"], 0) == 0
    assert call(runtime, "ReturnedLength") == 0
    checks.append({"check": "XNU sizing slack, short-buffer ENOMEM and absent guest PID preserve output semantics", "passed": True})

    for which, error in enumerate(("EINVAL", "ENOTSUP", "EPERM", "EFAULT", "EFAULT")):
        assert call(runtime, "BadMIB", which) == -1
        assert call(runtime, "Errno") == layout[error], (which, error)
        assert runtime.failure is None
    checks.append({"check": "malformed, unsupported, write, null-length and null-MIB queries return Darwin errno", "passed": True})

    expected = (1, 16384, runtime.posix.heap.limit, 1234)
    for index, value in enumerate(expected):
        assert call(runtime, "Hardware", index, 0) == value
        assert call(runtime, "Hardware", index, 1) == value
    checks.append({"check": "numeric and named hardware queries agree with virtual CPU, page, memory budget and endianness", "passed": True})

    trace = Runtime(Path(apps) / "ProbeDynamic.ipa", trace=True)
    trace.start()
    assert call(trace, "CheckIdentity") == 255
    trace_data = bytes(trace.uc.mem_read(call(trace, "Process"), layout["size"]))
    assert struct.unpack_from("<I", trace_data, layout["flags"])[0] == layout["P_LP64"]
    assert trace.instructions > 0
    checks.append({"check": "instruction logging does not change Darwin ptrace state or process flags", "passed": True})

    guard = call(runtime, "StackGuard")
    assert guard != 0 and call(runtime, "StackGuard") == guard
    assert runtime.read64(runtime.resolve_import("___stack_chk_guard")) == guard
    failed = Runtime(Path(apps) / "ProbeDynamic.ipa")
    failed.start()
    try:
        call(failed, "StackFailure")
        raise AssertionError("Stack protector failure unexpectedly returned")
    except RuntimeFailure as exc:
        assert "stack" in str(exc).lower() or "栈" in str(exc), str(exc)
    checks.append({"check": "real ARM64 reads a stable nonzero stack guard; stack failure remains fatal", "passed": True})
    return {"passed": True, "checks": checks, "sdk_layout": layout,
            "identity": {"pid": field("pid"), "ppid": field("ppid"), "command": command.decode(), "flags": field("flags")},
            "sources": ["iPhoneOS16.5.sdk/usr/include/sys/proc.h", "iPhoneOS16.5.sdk/usr/include/sys/sysctl.h",
                        "https://github.com/apple-oss-distributions/xnu/blob/xnu-8792.61.2/bsd/kern/kern_sysctl.c"],
            "virtual_hardware": {"cpu_count": expected[0], "page_size": expected[1], "memory_budget": expected[2]},
            "scope": "one guest process; no Darwin kernel or ptrace implementation"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "posix.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "POSIX checks; saved .build/reports/posix.json")
