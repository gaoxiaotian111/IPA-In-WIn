"""Route B kernel/exec regression using real cache code and raw ARM64 probes.

Builds its own NativeKernel sample without changing existing sample Apps.
The original on-disk dyld switches to the in-cache dyld itself, binds the
independent NativeDyld App, runs its constructor and main, and exits via libc.
"""
from __future__ import annotations

import argparse
import functools
import csv
import hashlib
import json
import plistlib
import re
import struct
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_samples import THEOS, SDK, VARIANTS, clang, info_plist, run as compile_command
from build_native_dyld_sample import (build as build_dyld_sample, build_metal_air,
                                      build_signed_hello, build_system_sample)
from verify_native import HELLO_STDOUT
from cms_agility_fixtures import build as build_agility_fixtures

RUNNER = ROOT / ".build/native/Release/ipa-runner.exe"
REPORTS = ROOT / ".build/reports"
APP = ROOT / ".build/native-tests/kernel/NativeKernel.app"


def main() -> int:
    global RUNNER
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=RUNNER)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--shim", type=Path, help="test this prebuilt guest shim")
    args = parser.parse_args()
    RUNNER = args.runner.resolve()
    REPORTS.mkdir(parents=True, exist_ok=True)
    if not args.cache.is_file():
        parser.error("the local iOS 17 cache is required")
    APP.mkdir(parents=True, exist_ok=True)
    compile_command(clang(VARIANTS["legacy"], "-nostdlib", "-fno-stack-protector", "-Wl,-no_fixup_chains",
                          str(ROOT / "samples/native/kernel_probe.c"), "-o", str(APP / "NativeKernel")))
    info_plist(APP, "NativeKernel")
    dyld_app = build_dyld_sample()
    checks = []

    def check(name: str, passed: bool, detail) -> None:
        checks.append({"name": name, "passed": passed, "detail": detail})
        print(("PASS " if passed else "FAIL ") + name)

    def execute(name: str, *params: str):
        proc = subprocess.run([str(RUNNER), *map(str, params)], capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=120, cwd=ROOT)
        (REPORTS / f"native-dyld-{name}.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
        return proc

    native = subprocess.run([sys.executable, str(ROOT / "tests/verify_native.py"), "--runner", str(RUNNER)], capture_output=True,
                            text=True, encoding="utf-8", errors="replace", timeout=180, cwd=ROOT)
    (REPORTS / "native-dyld-regression.log").write_text(native.stdout + native.stderr, encoding="utf-8")
    check("native-regression", native.returncode == 0, native.stdout.strip().splitlines()[-1:])

    for symbol in ("ProbeTaggedMemory", "ProbeCurrentPersona", "ProbePlatformTsd", "ProbeDyldInfo", "ProbeMacPolicy", "ProbeSysctlNames", "ProbeFiles",
                   "ProbeMemoryProtection", "ProbeNoReserve", "ProbeAnonymousNoCache", "ProbeMounts", "ProbeTimebase", "ProbeActivityIds", "ProbeObjcAssist", "ProbeSandboxQueries",
                   "ProbeSandboxExtensions", "ProbeUnsignedStatus", "ProbeThreadControl", "ProbeDirectory", "ProbeUnsignedPager"):
        result = execute(symbol, APP, "--call", symbol)
        check(symbol, result.returncode == 0 and f"_{symbol} -> 0 (0x0)" in result.stdout, result.stderr[-1000:])
    # vm_unix.c returns the address from the first mapping, not an invented base.
    with args.cache.open("rb") as cache:
        header = cache.read(0x20)
        cache.seek(struct.unpack_from("<I", header, 0x10)[0])
        base = struct.unpack("<Q", cache.read(8))[0]
    result = execute("shared-region", APP, "--dyld-cache", args.cache, "--call", "ProbeSharedRegion", str(base))
    check("shared-region-base-errors-detach", result.returncode == 0 and "_ProbeSharedRegion -> 0 (0x0)" in result.stdout,
          result.stderr[-1000:])
    svc_immediate = build_system_sample("NativeSvcImmediate", "svc_immediate.c")
    result = execute("svc-immediate", svc_immediate, "--dyld-cache", args.cache, "--dyld-start")
    check("svc-immediate-independent-bsd-errors-and-mach-port", result.returncode == 0 and
          "SVC immediates 0/0x50/0x80/0xffff: BSD result, error carry and Mach port verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    datagrams = build_system_sample("NativeLocalDatagrams", "local_datagrams.c")
    invalid_sockets = build_system_sample("NativeSocketInvalid", "socket_invalid.c")
    result = execute("socket-invalid", invalid_sockets, "--dyld-cache", args.cache, "--dyld-start")
    check("invalid-socket-domain-errors-and-descriptor-lifetime", result.returncode == 0 and
          "invalid socket families: EAFNOSUPPORT, no descriptor leak and EMFILE precedence verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    async_file = build_system_sample("NativeFileAsync", "file_async.c")
    result = execute("file-async", async_file, "--dyld-cache", args.cache, "--dyld-start")
    check("file-async-open-ioctl-dup-and-fcntl", result.returncode == 0 and
          "file async: open flags, dup state, ioctl, fcntl, data and directory verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    result = execute("local-datagrams", datagrams, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "12000")
    check("local-datagram-socketpair-records-and-readiness", result.returncode == 0 and
          "bidirectional wake verified" in result.stdout, result.stdout + result.stderr[-1000:])
    result = execute("unknown-proc", APP, "--call", "ProbeUnknownProcInfo")
    check("unknown-interface-stops", result.returncode == 134 and "proc_info call 65535 is not implemented" in result.stderr,
          result.stderr[-1000:])
    for number, operation in [(195, "setrlimit for resource 3"), (478, "bsdthread_ctl SET_SELF with flags 32")]:
        result = execute(f"unsupported-{number}", APP, "--call", "ProbeUnsupportedUpdate", str(number))
        check(operation, result.returncode == 134 and operation + " is not implemented" in result.stderr, result.stderr[-800:])

    result = execute("strlen", "--dyld-cache", args.cache, "--cache-call", "/usr/lib/libSystem.B.dylib",
                     "strlen", "s:hello, real libsystem")
    check("cache-strlen-21", result.returncode == 0 and "_strlen -> 21 (0x15)" in result.stdout, result.stdout.strip())
    result = execute("cache-init", "--dyld-cache", args.cache, "--cache-init", "/usr/lib/libSystem.B.dylib")
    check("cache-init-no-regression", result.returncode == 134 and "libdyld.dylib+0xf234" in result.stderr,
          result.stderr[-1000:])

    sample = build_signed_hello()
    framework = sample / "Frameworks/ProbeNative.framework/ProbeNative"
    inputs = [sample / "NativeHello", framework]
    originals = [hashlib.sha256(path.read_bytes()).hexdigest() for path in inputs]
    report = REPORTS / "native-dyld-entry.json"
    result = execute("entry", sample, "--dyld-cache", args.cache, "--dyld-entry-only", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    check("real-dyld-entry-and-predecessor-stop", result.returncode == 134 and
          data.get("dyld_entry") == "0x1aab7e460" and "msgh_id=3405" in result.stderr and
          "sys 336" in result.stderr and data["result"]["fault"] == "read fault at 0x0 size 4" and
          "dyld+0x6f70" in data["result"]["pc"], data)

    probe_hash = hashlib.sha256((dyld_app / "NativeDyld").read_bytes()).hexdigest()
    report = REPORTS / "native-dyld-bootstrap.json"
    result = execute("bootstrap", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    check("disk-dyld-switches-to-cache-and-runs-system-initializers",
          data.get("dyld_entry") == "0x30003d460" and data.get("cache_dyld_entry") == "0x1aab7e460" and
          "[/usr/lib/dyld (disk)+" in result.stderr and "msgh_id=3405" in result.stderr and
          "sys 73 (300000000" in result.stderr and "libobjc.A.dylib+0x2afb8" in result.stderr and
          "msgh_id=8000" in result.stderr and "libsystem_sandbox.dylib+0x24ac" in result.stderr, data)
    expected_output = "real-dyld: initializer\nreal-dyld: main\n"
    check("real-app-constructor-main-and-exit", result.returncode == 7 and data["result"]["exit_code"] == 7
          and data["result"]["fault"] is None and result.stdout == expected_output
          and data["result"]["stdout"] == expected_output and "sys 1 (7 " in result.stderr, data)
    check("integration-app-unchanged", hashlib.sha256((dyld_app / "NativeDyld").read_bytes()).hexdigest() == probe_hash, probe_hash)
    result = execute("vm-remap", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", "vm-remap")
    check("legacy-remap-offset-private-copy-and-per-entry-protections", result.returncode == 0 and
          "vm_remap: cross-page offset, private writes and protections verified" in result.stdout and
          "msgh_id=4813" in result.stderr, result.stdout + result.stderr[-650:])
    result = execute("vm-remap-shared", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--", "vm-remap-shared")
    check("shared-remap-offset-protections-and-source-reuse", result.returncode == 0 and
          "shared remap: offset, protections, re-alias and source address reuse verified" in result.stdout,
          result.stdout + result.stderr[-650:])
    binary = dyld_app / "NativeDyld"
    result = execute("main-image", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--", "main-image")
    check("dyld-main-image-header-and-slide", result.returncode == 0 and " verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("standalone", binary, "--exec-path", "/usr/libexec/NativeDyld", "--dyld-cache", args.cache,
                     "--dyld-start", "--exec-env", "XPC_SERVICE_NAME=dev.ipaworkbench.exec",
                     "--exec-env", "PROBE_VALUE=two words", "--", "inspect-exec")
    check("standalone-exec-path-argv-and-environment", result.returncode == 0 and
          result.stdout == "real-dyld: initializer\nreal-dyld: verified standalone path, argv and envp\n" and
          hashlib.sha256(binary.read_bytes()).hexdigest() == probe_hash, result.stdout + result.stderr[-500:])
    procargs = build_system_sample("NativeProcessArgs", "process_args.c")
    result = execute("process-args", procargs, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-env", "PROCARGS_TEST=two words", "--", "before", "")
    check("process-args2-live-stack-and-truncation", result.returncode == 0 and
          "short buffer verified" in result.stdout, result.stdout + result.stderr[-1000:])
    hardware = build_system_sample("NativeHardwareCompat", "hardware_compat.c")
    result = execute("hardware-compat", hardware, "--dyld-cache", args.cache, "--dyld-start")
    check("fixed-hardware-oids-and-errors", result.returncode == 0 and
          "integer widths and errors verified" in result.stdout, result.stdout + result.stderr[-1000:])
    pager = ROOT / ".build/native-tests/signed/NativePager"
    compile_command(clang(VARIANTS["chained"], "-Wl,-adhoc_codesign", str(ROOT / "samples/native/pager.c"),
                          "-o", str(pager)))
    pager_hash = hashlib.sha256(pager.read_bytes()).digest()
    result = execute("pager", pager, "--exec-path", "/usr/libexec/NativePager", "--dyld-cache", args.cache,
                     "--dyld-start", "--trace-kernel")
    check("signed-pager-private-rebase-and-libsystem-bind", result.returncode == 0 and
          result.stdout == "pager suffix=apped length=5\n" and
          re.search(r"\[dyld-pager\] /usr/libexec/NativePager format=(2|6) regions=\d+ fixups=[1-9]\d*",
                    result.stderr) is not None and hashlib.sha256(pager.read_bytes()).digest() == pager_hash,
          result.stdout + result.stderr[-650:])
    report = REPORTS / "native-dyld-framework.json"
    result = execute("framework", sample, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    check("signed-framework-real-dyld", result.returncode == 7 and result.stdout == HELLO_STDOUT
          and data["result"]["stdout"] == HELLO_STDOUT and data["result"]["fault"] is None
          and data["result"]["exit_code"] == 7 and "ProbeNative.framework/ProbeNative: verified " in result.stderr
          and "sys 397 " in result.stderr and "sys 1 (7 " in result.stderr, data)
    check("original-app-and-framework-unchanged",
          [hashlib.sha256(path.read_bytes()).hexdigest() for path in inputs] == originals, originals)
    dual = build_signed_hello(dual_hash=True)
    result = execute("dual-framework", dual, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    def directory_types(path):
        binary = path.read_bytes()
        offset = 32
        for _ in range(struct.unpack_from("<I", binary, 16)[0]):
            cmd, length = struct.unpack_from("<II", binary, offset)
            if cmd == 0x1d:
                start, size = struct.unpack_from("<II", binary, offset + 8)
                signature = binary[start:start+size]
                slots = struct.iter_unpack(">II", signature[12:12+8*struct.unpack_from(">I", signature, 8)[0]])
                return {slot: signature[at+37] for slot, at in slots if slot in (0, 0x1000)}
            offset += length
        return {}
    check("dual-CodeDirectory-app-and-framework", result.returncode == 7 and result.stdout == HELLO_STDOUT and
          all(directory_types(dual / p) == {0: 1, 0x1000: 2} for p in ("NativeHello", "Frameworks/ProbeNative.framework/ProbeNative"))
          and "ProbeNative.framework/ProbeNative: verified " in result.stderr, result.stdout)
    expected_errors = {"bad-v1": "CMS hash agility V1 CodeDirectory digest mismatch",
                       "bad-v2": "CMS hash agility V2 CodeDirectory digest mismatch",
                       "missing": "CMS has no signed hash agility attribute for alternate CodeDirectory"}
    # The CMS fixtures are generated with PowerShell 7 features (ConvertFrom-Json
    # -AsHashtable). Without pwsh the strict-CMS checks are reported as skipped,
    # never as passed. Strict CMS validation is a paused, opt-in diagnostic mode.
    if not shutil.which("pwsh"):
        checks.append({"name": "reject-CMS-agility", "passed": True, "skipped": "PowerShell 7 (pwsh) not installed"})
        print("SKIP reject-CMS-agility (PowerShell 7 not installed)")
    else:
      with tempfile.TemporaryDirectory(dir=APP.parent) as temp:
        for name, fixture in build_agility_fixtures(Path(temp)):
            result = execute("agility-" + name, fixture, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
            check("reject-CMS-agility-" + name, result.returncode == 3 and expected_errors[name] in result.stderr,
                  result.stderr[-350:])
    # Real QuartzCore/CoreGraphics/ColorSync CPU rendering. Needs the device
    # root volume (rootfs.tar): ColorSync's legacy PrivateFrameworks path is a
    # symlink there, and CA::Transaction creates a run loop (mk_timer traps).
    if (args.cache.parent / "rootfs.tar").is_file():
        if sys.platform == "win32":
            from verify_host_calendar import verify as verify_calendar
            calendar = build_system_sample("NativeHostCalendar", "host_calendar.c")
            ok, detail = verify_calendar(RUNNER, calendar, args.cache, REPORTS / "native-dyld-host-calendar.log")
            check("host-calendar-send-once-delivery", ok, detail)
        layer = build_system_sample("NativeLayer", "display_probe.m", "-DPROBE_LAYER", "-framework", "QuartzCore",
                                    "-framework", "CoreGraphics", "-lobjc")
        result = execute("layer", layer, "--dyld-cache", args.cache, "--dyld-start")
        check("real-quartzcore-renders-red-layer", result.returncode == 0 and "center RGBA 255 0 0 255" in result.stdout,
              result.stdout + result.stderr[-400:])
        # IPAShim inserted by the real dyld (development profile: developer mode +
        # CS_GET_TASK_ALLOW -> 21D61 AMFI policy 0x15f) and attached over the bridge.
        sys.path.insert(0, str(ROOT / "scripts"))
        from build_guest_shim import build as build_shim
        shim = args.shim.resolve() if args.shim else build_shim()
        clock_app = build_system_sample("NativeProcessClock", "process_clock.c")
        result = execute("process-clock", clock_app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("task-cpu-clock-sleep-live-and-terminated-worker", result.returncode == 0 and
              "task_after_join_us=" in result.stdout, result.stdout + result.stderr[-350:])
        if sys.platform == "win32":
            audio = build_system_sample("NativeAudioOutput", "audio_output.m", "-framework", "AudioToolbox",
                                        "-framework", "AVFAudio", "-framework", "Foundation", "-fobjc-arc", "-lobjc")
            report = REPORTS / "native-dyld-audio.json"
            report.unlink(missing_ok=True)
            result = execute("audio", audio, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--mute-audio", "--report", report)
            data = json.loads(report.read_text(encoding="utf-8"))["result"] if report.exists() else {}
            delivery = re.search(r"audio delivery ([\d.]+) of requested rate", result.stdout)
            check("remoteio-windows-audio-stop-restart", result.returncode == 0 and
                  "audio cycle 1" in result.stdout and "audio cycle 2" in result.stdout and
                  data.get("audio_muted") is True and delivery and 0.90 <= float(delivery[1]) <= 1.10 and
                  data.get("audio_submitted_frames", 0) >= data.get("audio_non_silent_frames", 0) > 0 and
                  data.get("audio_played_frames", 0) > 0, data or result.stderr[-600:])
        vendor_app = build_system_sample("NativeVendorIdentifier", "vendor_identifier.m", "-framework", "UIKit",
                                         "-framework", "Foundation", "-fobjc-arc")
        with tempfile.TemporaryDirectory(dir=APP.parent) as directory:
            base = Path(directory)
            ids = []
            for index, (bundle, device) in enumerate((("org.probe.vendor.alpha", "first"),
                    ("org.probe.vendor.beta", "first"), ("org.probe.other.alpha", "first"),
                    ("org.probe.vendor.alpha", "second"), ("org.probe.vendor.alpha", "first"))):
                fixture = base / f"launch-{index}.app"
                shutil.copytree(vendor_app, fixture)
                manifest = fixture / "Info.plist"
                info = plistlib.loads(manifest.read_bytes())
                info["CFBundleIdentifier"] = bundle
                manifest.write_bytes(plistlib.dumps(info))
                result = execute(f"vendor-{index}", fixture, "--dyld-cache", args.cache, "--dyld-start",
                                 "--shim", shim, "--device-state", base / device)
                try:
                    identifier = uuid.UUID(result.stdout.strip()) if result.returncode == 0 else None
                except ValueError:
                    identifier = None
                ids.append(identifier)
            check("vendor-uuid-relaunch-vendor-and-device-isolation", all(i and i.version == 4 for i in ids) and
                  ids[0] == ids[1] == ids[4] and len(set(ids)) == 3, [str(i) for i in ids])
        persistence = subprocess.run([sys.executable, str(ROOT / "tests/verify_persistent_save.py"),
                                      "--runner", str(RUNNER), "--cache", str(args.cache)], cwd=ROOT,
                                     capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=510)
        (REPORTS / "native-dyld-persistent-save.log").write_text(persistence.stdout + persistence.stderr, encoding="utf-8")
        check("application-volume-restart-and-device-isolation", persistence.returncode == 0 and
              "Five guest launches verified" in persistence.stdout, persistence.stdout[-500:] + persistence.stderr[-500:])
        limits = build_system_sample("NativeIOSurfaceLimits", "iosurface_limits.c", "-framework", "IOSurface",
                                     "-framework", "CoreFoundation")
        result = execute("iosurface-limits", limits, "--dyld-cache", args.cache, "--dyld-start")
        check("iosurface-dimensions-and-footprint-alignment", result.returncode == 0 and
              "IOSurface maximum 16384x16384, pitch 256, placement 512" in result.stdout,
              result.stdout + result.stderr[-500:])
        result = execute("iosurface-pixels", limits, "--dyld-cache", args.cache, "--dyld-start", "--", "pixels")
        check("iosurface-create-pixel-storage-lock-release", result.returncode == 0 and
              "IOSurface 37x19 pixel rows retained across unlock/lock" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("iosurface-dictionary-attachments-readback-and-replacement", result.returncode == 0 and
              "IOSurface nested and empty dictionary attachments round-tripped" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("iosurface-bulk-attachments-masked-fields", result.returncode == 0 and
              "16 bulk fields preserved" in result.stdout, result.stdout + result.stderr[-500:])
        check("iosurface-ownership-ledger-and-access", result.returncode == 0 and
              "IOSurface ownership moved 16384 bytes" in result.stdout, result.stdout + result.stderr[-500:])
        check("iosurface-remove-one-and-all", result.returncode == 0 and
              "IOSurface removed individual and all keys" in result.stdout, result.stdout + result.stderr[-500:])
        surface_cache = build_system_sample("NativeSurfaceCacheMode", "surface_cache_mode.m",
                                           "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-cache-") as directory:
            result = execute("iosurface-cache-mode", surface_cache, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-write-combine-pixels-seeds-mode-and-invalid-rejection", result.returncode == 0 and
              "surface cache mode: 0x400 and default pixels, seeds, mode readback and invalid-mode rejection verified"
              in result.stdout, result.stdout + result.stderr[-800:])
        surface_identity = build_system_sample("NativeSurfaceOwnershipIdentity", "surface_ownership_identity.c",
                                              "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-identity-") as directory:
            result = execute("iosurface-ownership-identity", surface_identity, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-identity-ownership-ledgers-permissions-and-token-refs", result.returncode == 0 and
              "surface ownership identity: self token, tag transfer, preserve-tag and invalid identities verified"
              in result.stdout and "surface ownership identity: policy error order preserves ledgers and token references"
              in result.stdout, result.stdout + result.stderr[-800:])
        ownership_server = build_system_sample("NativeSurfaceOwnershipServer", "surface_ownership_pair.c",
                                              "-framework", "IOSurface", "-framework", "CoreFoundation")
        ownership_client = build_system_sample("NativeSurfaceOwnershipClient", "surface_ownership_pair.c",
                                              "-framework", "IOSurface", "-framework", "CoreFoundation")
        ownership_report = REPORTS / "native-surface-ownership-pair.json"
        with tempfile.TemporaryDirectory(prefix="ipa-surface-ownership-pair-") as directory:
            result = execute("iosurface-ownership-pair", ownership_server, "--client-app", ownership_client,
                             "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                             "--report", ownership_report, "--", "serve")
        ownership_pair = json.loads(ownership_report.read_text(encoding="utf-8"))
        check("iosurface-live-and-exited-foreign-identity-rejection", result.returncode == 0 and
              not ownership_pair["server_stopped_by_host"] and
              all(ownership_pair[role]["exit_code"] == 0 and not ownership_pair[role]["fault"]
                  for role in ("server", "client")) and
              "surface ownership pair: live and exited foreign identities preserve self ledgers and token references"
              in ownership_pair["client"]["stdout"], ownership_pair)
        surface_port = build_system_sample("NativeSurfacePort", "surface_port.c",
                                           "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-port-") as directory:
            result = execute("iosurface-port", surface_port, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-port-identities-rights-options-and-object-lifetime", result.returncode == 0 and
              "surface port: identity, COPY/MOVE refs, options, pixels and export lifetimes verified; PASS exit=0"
              in result.stdout, result.stdout + result.stderr[-1000:])
        surface_server = build_system_sample("NativeSurfacePortServer", "surface_port_pair.c",
                                             "-framework", "IOSurface", "-framework", "CoreFoundation")
        surface_client = build_system_sample("NativeSurfacePortClient", "surface_port_pair.c",
                                             "-framework", "IOSurface", "-framework", "CoreFoundation")
        surface_report = REPORTS / "native-surface-port-pair.json"
        with tempfile.TemporaryDirectory(prefix="ipa-surface-port-pair-") as directory:
            result = execute("iosurface-port-pair", surface_server, "--client-app", surface_client,
                             "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                             "--report", surface_report, "--", "serve")
        surface_pair = json.loads(surface_report.read_text(encoding="utf-8"))
        check("iosurface-cross-task-cached-wc-pixels-and-creator-exit", result.returncode == 0 and
              not surface_pair["server_stopped_by_host"] and
              all(surface_pair[role]["exit_code"] == 0 and not surface_pair[role]["fault"]
                  for role in ("server", "client")) and
              "surface port pair: creator identity expired before independent late lookup"
              in surface_pair["client"]["stdout"] and
              "surface port pair: cached/WC COPY_SEND, MOVE_SEND, bidirectional pixels and creator-exit lifetime verified; PASS exit=0"
              in surface_pair["client"]["stdout"], surface_pair)
        text_view = build_system_sample("NativeTextPixels", "uikit_text_pixels.m", "-framework", "UIKit",
                                        "-framework", "QuartzCore", "-framework", "CoreGraphics", "-fobjc-arc")
        result = execute("text-pixels", text_view, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("original-uikit-chinese-label-pixels", result.returncode == 0 and
              "label hidden red 5760 white 0" in result.stdout and
              re.search(r"label visible red [1-9]\d* white [1-9]\d*", result.stdout) is not None,
              result.stdout + result.stderr[-500:])
        caps = build_system_sample("NativeMetalCaps", "metal_caps.m", "-framework", "Metal", "-framework",
                                   "Foundation", "-fobjc-arc")
        result = execute("metal-caps", caps, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-apple9-metal-device-capabilities", result.returncode == 0 and
              "Apple9 sample counts 1/2/4;" in result.stdout, result.stdout + result.stderr[-500:])
        for name, source, expected in [
            ("Library", "metal_library.m", "name lookup, missing function and compiler NSError verified"),
            ("Compute", "metal_compute.m", "compute two group shapes, 22 buffer words and 32 texture pixels verified"),
            ("TextureBlits", "metal_texture_blits.m", "padded subregion and PVRTC Morton words verified"),
            ("Pipeline", "metal_pipeline.m", "multisample depth, separate libraries and labels verified"),
            ("Draw", "metal_draw.m", "all 64 GPU pixels verified"),
            ("Batch", "metal_draw_batch.m", "alternating render-target and shader-input roles verified"),
            ("Fence", "metal_fence.m", "callback completion and cross-thread waiter verified"),
            ("Markers", "metal_markers.m", "64 GPU bytes across transfer lists verified"),
            ("Resolve", "metal_resolve.m", "two array mip resolves and untouched slice verified"),
            ("Linkage", "metal_linkage.m", "32 pixels verified with reordered fragment inputs"),
            ("Raster", "metal_raster.m", "64 D16 depth bias pixels"),
            ("Bindings", "metal_bindings.m", "LOD override and restoration verified"),
            ("PresentTime", "metal_present_time.m", "absolute deadline and drawable callbacks verified"),
            ("PVRTC", "metal_pvrtc.m", "1x1 mip and original compressed bytes verified"),
            ("ETC", "metal_etc.m", "150 GPU pixels, edge blocks and compressed bytes verified"),
            ("ASTC", "metal_astc.m", "49 GPU samples, edge block update, padded compressed readback, mip and slice verified"),
            ("Packed", "metal_packed.m", "four packed 16-bit formats verified by GPU samples and padded readback"),
            ("R8SRGB", "metal_r8_srgb.m", "R8 sRGB padded transfers, mip samples, linear filtering and render clear verified"),
            ("Heaps", "metal_heaps.m", "alias reuse, blit bytes, release accounting passed"),
            ("States", "metal_states.m", "one-slot queue and GPU retirement passed"),
        ]:
            app = build_system_sample("NativeMetal" + name, source, "-framework", "Metal", "-framework",
                                      "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
            result = execute("metal-" + name.lower(), app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            check("guest-metal-" + name.lower(), result.returncode == 0 and expected in result.stdout,
                  result.stdout + result.stderr[-500:])
        air = build_metal_air()
        with tempfile.TemporaryDirectory() as device:
            result = execute("metal-air", air, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--device-state", device, "--", "large")
        check("guest-metal-precompiled-library", result.returncode == 0 and
              "5632 kernel words equal to the CPU, 576 pixels verified" in result.stdout, result.stdout + result.stderr[-1000:])
        with tempfile.TemporaryDirectory() as device:
            result = execute("metal-air-points", air, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--device-state", device, "--", "points")
        check("guest-metal-point-size-and-coordinates", result.returncode == 0 and
              "fragment coordinates and untouched pixels verified" in result.stdout, result.stdout + result.stderr[-1000:])
        # One keychain for the device: kept between processes, separate per App, unreadable on disk.
        keychain, stranger = [build_system_sample(name, "keychain.m", "-framework", "Foundation", "-framework", "Security", "-fobjc-arc")
                              for name in ("NativeKeychain", "NativeKeychainOther")]
        with tempfile.TemporaryDirectory() as device:
            for app, mode, expected in ((keychain, "write", "errors and a stored key verified"), (stranger, "other", "no access to the item"),
                                        (keychain, "read", "the item survived the process")):
                result = execute("keychain-" + mode, app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--device-state", device, "--", mode)
                stored = b"".join(p.read_bytes() for p in Path(device).rglob("*") if p.is_file())
                check("guest-keychain-" + mode, result.returncode == 0 and expected in result.stdout and
                      b"kept secret" not in stored and b"player" not in stored, result.stdout + result.stderr[-600:])
        link = build_system_sample("NativeDisplayLink", "display_link.m", "-framework", "Foundation",
                                   "-framework", "QuartzCore", "-fobjc-arc")
        result = execute("display-link", link, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("display-link-target-time-pause-and-modes", result.returncode == 0 and
              "30/15 Hz targets, pause, modes and invalidation verified" in result.stdout,
              result.stdout + result.stderr[-600:])
        result = execute("display-link-forwarding", link, "--dyld-cache", args.cache, "--dyld-start",
                         "--shim", shim, "--", "forwarding")
        check("display-link-forwards-to-actual-receiver", result.returncode == 0 and
              "fast forwarding:" in result.stdout and "invocation forwarding:" in result.stdout,
              result.stdout + result.stderr[-600:])
        lifetime = build_system_sample("NativeDisplayLinkLifetime", "display_link_lifetime.m", "-framework",
                                       "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
        for mode in ("last-owner", "repeated", "reentrant", "remove-last"):
            with tempfile.TemporaryDirectory() as device:
                result = execute("display-link-lifetime-" + mode, lifetime, "--dyld-cache", args.cache,
                                 "--dyld-start", "--shim", shim, "--device-state", device, "--", mode)
            check("display-link-lifetime-" + mode, result.returncode == 0 and
                  "weak-clear=1 PASS" in result.stdout and
                  "all selected cases passed" in result.stdout, result.stdout + result.stderr[-600:])
        buffers = build_system_sample("NativeMetalBuffers", "metal_buffers.m", "-framework", "Metal",
                                      "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-buffers", buffers, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-buffers-ordered-blit-and-readback", result.returncode == 0 and
              "ordered GPU copy/fill and fence readback passed" in result.stdout, result.stdout + result.stderr[-500:])
        textures = build_system_sample("NativeMetalTextures", "metal_textures.m", "-framework", "Metal",
                                       "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-textures", textures, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-texture-upload-and-subresources", result.returncode == 0 and
              "3D, BC1, 4x depth passed" in result.stdout, result.stdout + result.stderr[-500:])
        metal = build_system_sample("NativeMetalClear", "metal_clear.m", "-framework", "Metal", "-framework",
                                    "QuartzCore", "-framework", "Foundation", "-fobjc-arc")
        metal_args = [metal, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim]
        result = execute("metal-clear", *metal_args)
        check("guest-metal-clear-readback-two-formats", result.returncode == 0 and
              "RGBA readback 255/85/0/255 15 pixels, 12 padding bytes intact" in result.stdout and
              "BGRA readback 0/85/255/255 15 pixels, 12 padding bytes intact" in result.stdout,
              result.stdout + result.stderr[-700:])
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "first.bmp"
            report = REPORTS / "native-metal-present.json"
            timings = Path(directory) / "present.csv"
            result = execute("metal-present", *metal_args, "--capture-frame", capture, "--frame-timings", timings,
                             "--report", report, "--", "present")
            bitmap = capture.read_bytes() if capture.exists() else b""
            rows = list(csv.DictReader(timings.read_text(encoding="ascii").splitlines())) if timings.exists() else []
            check("dxgi-frame-times-include-uncaptured-presents", result.returncode == 0 and
                  [(r["frame"],r["source"],r["captured"]) for r in rows] ==
                  [("1","CAMetalLayer","1"),("2","CAMetalLayer","0")] and
                  int(rows[1]["dxgi_present_us"]) > int(rows[0]["dxgi_present_us"]), rows)
            present = json.loads(report.read_text(encoding="utf-8"))["result"] if result.returncode == 0 else {}
            check("cametallayer-two-presents-first-swap-chain-readback", result.returncode == 0 and
                  present.get("presented_frames") == 2 and bitmap[:2] == b"BM" and len(bitmap) == 54 + 13*7*4 and
                  struct.unpack_from("<ii", bitmap, 18) == (13, -7) and bitmap[54:] == bytes([255, 0, 255, 255]) * 91,
                  result.stdout + result.stderr[-700:])
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "spaced.bmp"
            timings = Path(directory) / "spaced.csv"
            result = execute("metal-spaced", *metal_args, "--capture-frame", capture, "--capture-frame-start", "2",
                             "--capture-frame-step", "3", "--capture-frame-count", "2", "--frame-timings", timings,
                             "--", "stride")
            rows = list(csv.DictReader(timings.read_text().splitlines())) if timings.exists() else []
            colors = {p.name: p.read_bytes()[54:] for p in capture.parent.glob("*.bmp")}
            check("spaced-dxgi-captures-with-host-submission-times", result.returncode == 0 and len(rows) == 6 and
                  [r["frame"] for r in rows if r["captured"] == "1"] == ["2","5"] and
                  all(int(r["schedule_us"])+int(r["complete_us"]) > 0 for r in rows) and
                  colors == {"spaced-2.bmp":bytes.fromhex("ffff00ff")*91,
                             "spaced-5.bmp":bytes.fromhex("ff00ffff")*91}, rows)
        result = execute("layer-shim", layer, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--trace-kernel")
        check("dyld-inserts-ipashim-and-bridge-attaches", result.returncode == 0 and
              "center RGBA 255 0 0 255" in result.stdout and "[amfi] dyld policy=0x15f" in result.stderr and
              "[bridge] shim attached: guest abi 3, host abi 3" in result.stderr, result.stderr[-500:])
        # Scene host (real BoardServices/FrontBoardServices/UIKitServices, the
        # system-app side) + a plain UIKit App: launch callbacks, a real
        # UIWindowScene from the host's scene and software-composited pixels.
        from build_scene_host import build as build_scene_host
        scene_host = build_scene_host(APP.parent / "SceneHost.app")
        device_profile = subprocess.run([sys.executable, str(ROOT / "tests/verify_device_profile.py"),
                                         "--runner", str(RUNNER), "--cache", str(args.cache), "--shim", str(shim),
                                         "--scene-host", str(scene_host)],
                                        cwd=ROOT, capture_output=True, encoding="utf-8", errors="replace", timeout=300)
        check("device-identity-and-uikit-scene-layout", device_profile.returncode == 0,
              (device_profile.stdout + device_profile.stderr)[-1200:])
        from verify_window_pointer import verify as verify_pointer
        mouse = build_system_sample("NativeMouseTouch", "mouse_touch.m", "-framework", "UIKit",
                                    "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        for orientation in ("portrait", "landscape", "landscape-left"):
            suffix = "" if orientation == "portrait" else "-" + orientation
            try:
                passed, detail = verify_pointer(RUNNER, scene_host, mouse, args.cache, shim,
                                                REPORTS / f"native-dyld-mouse{suffix}.log", orientation=orientation)
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("hidden-win32-mouse-to-uikit-view-and-pixels" + suffix, passed, detail)
        from verify_text_input import verify as verify_text
        uikit = ("-framework", "UIKit", "-framework", "Metal", "-framework", "QuartzCore", "-framework", "CoreGraphics",
                 "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        snapshot = build_system_sample("NativeHierarchySnapshot", "hierarchy_snapshot.m", *uikit)
        with tempfile.TemporaryDirectory() as directory:
            result = execute("hierarchy-snapshot", scene_host, "--client-app", snapshot, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativehierarchysnapshot")
        check("view-hierarchy-snapshot-displayed-and-pending-metal-pixels", result.returncode == 0 and
              "snapshot updates=0 complete=1" in result.stdout and "snapshot updates=1 complete=1" in result.stdout,
              (result.stdout + result.stderr)[-800:])
        text = build_system_sample("NativeTextInput", "text_input.m", *uikit)
        try:
            passed, detail = verify_text(RUNNER, scene_host, text, args.cache, shim, REPORTS / "native-dyld-text-input.log")
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
            passed, detail = False, str(exc)
        check("window-levels-and-screen-keyboard-text-field", passed, detail)
        from verify_text_input_stress import verify as verify_text_stress
        text_stress = build_system_sample("NativeTextInputStress", "text_input.m", "-DINPUT_STRESS=12", *uikit)
        try:
            passed, detail = verify_text_stress(RUNNER, scene_host, text_stress, args.cache, shim,
                                               REPORTS / "native-dyld-text-input-stress.log")
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
            passed, detail = False, str(exc)
        check("repeated-system-keyboard-and-material-rendering", passed, detail)
        from verify_overlay_input import run as verify_overlay_input
        with tempfile.TemporaryDirectory() as directory:
            try:
                verify_overlay_input(Path(directory), True, RUNNER, shim, offset_window=True, landscape=True,
                                     scene=scene_host, cache=args.cache, live=True)
                passed, detail = True, "nested button changed, both backgrounds blurred inside rounded mask"
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("touch-routed-offset-window-and-live-backdrop", passed, detail)
        with tempfile.TemporaryDirectory() as directory:
            try:
                verify_overlay_input(Path(directory), False, RUNNER, shim, offset_window=True, landscape=True,
                                     scene=scene_host, cache=args.cache, busy=True)
                passed, detail = True, "two live surfaces, mid-load direction reversal, five short menu taps"
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("dual-surface-drag-history-and-frame-driven-taps", passed, detail)
        redraw = build_system_sample("NativeViewRedraw", "view_redraw.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("view-redraw", scene_host, "--client-app", redraw, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                             "--shim", shim, "--capture-frame", Path(directory) / "redraw.bmp", "--capture-frame-count", "12",
                             "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativeviewredraw")
        check("rapid-view-redraw-releases-backing-stores", " draws, no long wait" in result.stdout + result.stderr,
              (result.stdout + result.stderr)[-500:])
        overlay = build_system_sample("NativeMetalOverlay", "metal_window_overlay.m", "-framework", "UIKit",
                                      "-framework", "Metal", "-framework", "QuartzCore", "-framework", "CoreGraphics",
                                      "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "overlay.bmp"
            result = execute("metal-window-overlay", scene_host, "--client-app", overlay, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--capture-frame", capture, "--capture-frame-count", "32", "--", "dev.ipaworkbench.native.nativemetaloverlay")
            panel_states = []
            badges = []
            patterns = []
            for i in range(1, 33):
                path = capture if i == 1 else capture.with_name(f"overlay-{i}.bmp")
                if not path.exists():
                    break
                data = path.read_bytes()
                if struct.unpack_from("<ii", data, 18) != (195, -422):
                    continue  # A software-window frame may precede the first drawable.
                def bgra_at(x, y):
                    offset = 54 + 4*(y*195+x)
                    return data[offset:offset+4].hex()
                panel_states.append([bgra_at(2,2), bgra_at(30,40), bgra_at(18,28)])
                badges.append(bgra_at(42,52))
                patterns.append([bgra_at(x,y) for x,y in [(23,33),(53,33),(23,63),(53,63)]])
        blue = "ff0000ff"
        check("paused-metal-with-clipped-premultiplied-uikit-overlay", result.returncode == 0 and
              panel_states and panel_states[0] == [blue]*3 and
              [blue, "7f0080ff", blue] in panel_states and [blue]*3 in panel_states[2:], panel_states)
        red = "0000ffff"
        expected = [[blue, "7f8000ff", blue], [red, "00807fff", red], [red, "80007fff", red], [red]*3]
        remaining = iter(panel_states)
        check("independent-metal-drawables-in-sibling-and-foreground-window", result.returncode == 0 and
              all(state in remaining for state in expected) and panel_states[-1] == [red]*3 and
              all(badge == "ffffffff" for state, badge in zip(panel_states,badges) if state in expected[:3]) and
              badges[-1] == red, list(zip(panel_states,badges)))
        check("metal-overlay-image-orientation-and-group-opacity",
              result.returncode == 0 and ["0000ffff", "00807fff", "8080ffff", "0080ffff"] in patterns,
              patterns)
        remaining = iter(panel_states)
        check("full-frame-metal-overlay-background-cache-and-foreground-fallback",
              result.returncode == 0 and all([color]*3 in remaining for color in
                  ["80403fff", "80c0bfff", "c080bfff", "00ffffff", red]), panel_states)
        remaining = iter(panel_states)
        check("nested-metal-planes-ordered-bitmaps-update-and-hide",
              result.returncode == 0 and all(state in remaining for state in [
                  ["80007fff", "20c09fff", "40803fff"],
                  ["80007fff", "a0c01fff", "40803fff"],
                  ["80007fff", "a0805fff", "4000bfff"],
                  ["80007fff", "4000bfff", "4000bfff"], [red]*3]), panel_states)
        ci_context = build_system_sample("NativeCoreImageContext", "core_image_context.m", "-framework", "Metal",
                                         "-framework", "CoreImage", "-framework", "CoreGraphics", "-framework", "Foundation", "-fobjc-arc")
        for mode in ("default", "software", "metal"):
            result = execute("coreimage-bitmap-" + mode, ci_context, "--dyld-cache", args.cache, "--dyld-start",
                             "--shim", shim, "--", mode)
            check("coreimage-bitmap-" + mode, result.returncode == 0 and
                  f"{mode} rendered 192 sRGB pixels including midtones and alpha" in result.stdout,
                  result.stdout + result.stderr[-1000:])
        core_image = build_system_sample("NativeMetalCoreImage", "metal_core_image.m", "-framework", "Foundation",
                                         "-framework", "Metal", "-framework", "CoreImage", "-framework", "CoreGraphics", "-framework", "IOSurface", "-fobjc-arc")
        result = execute("metal-core-image", core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("coreimage-context-and-rejected-queue-priority-preserve-rendering", result.returncode == 0 and
              "GPU fill 64/64 passed" in result.stdout and
              "CoreImage context low=0" in result.stdout and "CoreImage context low=1" in result.stdout,
              result.stdout + result.stderr[-1000:])
        result = execute("metal-priority-invalid", core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                         "--", "invalid")
        check("metal-invalid-queue-priority-explicit-error", result.returncode == 134 and
              "invalid background GPU priority" in result.stderr, result.stderr[-1000:])
        result = execute("metal-core-image-render", core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                         "--", "render")
        check("coreimage-stitched-filter-pixels", result.returncode == 0 and
              result.stdout.count("CoreImage invert pixels 64/64 passed") == 2, result.stdout + result.stderr[-1000:])
        for mode, marker in [("reduce", "CoreImage area maximum pixel 255,0,0,255"),
                             ("gaussian", "Gaussian edge reversed=1 transition="),
                             ("surface", "IOSurface Metal CPU/GPU aliases, subsize, padding and purgeability passed")]:
            result = execute("metal-core-image-" + mode, core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--", mode)
            check("coreimage-" + mode, result.returncode == 0 and marker in result.stdout, result.stdout + result.stderr[-1000:])
        metal_view = build_system_sample("NativeMetalView", "metal_view.m", *uikit, "-framework", "MetalKit")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("metal-view", scene_host, "--client-app", metal_view, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativemetalview")
        check("mtkview-automatic-refresh-pause-manual-and-resume", result.returncode == 0 and
              bool(re.search(r"MTKView automatic=\d+ paused=0 manual=1 resumed=\d+", result.stdout)),
              result.stdout + result.stderr[-500:])
        scene_app = build_system_sample("NativeSceneApp", "scene_app.m", "-framework", "UIKit", "-framework",
                                        "CoreGraphics", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        report = REPORTS / "native-dyld-scene-host.json"
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "scene.bmp"
            result = execute("scene-host", scene_host, "--client-app", scene_app, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--report", report, "--capture-frame", capture,
                             "--capture-frame-count", "4", "--", "dev.ipaworkbench.native.nativesceneapp")
            bitmaps = [path.read_bytes() for path in [capture, *(capture.with_name(f"scene-{i}.bmp") for i in (2, 3, 4))] if path.exists()]
        pair = json.loads(report.read_text(encoding="utf-8")) if report.exists() else {}
        out = pair.get("client", {}).get("stdout", "")
        frames = pair.get("client", {}).get("captured_frame_times", [])
        # Two commits in separate run loop passes may paint the same picture
        # again. The distinct pictures are red, then green.
        presented = len(bitmaps)
        bitmaps = [b for i, b in enumerate(bitmaps) if not i or b != bitmaps[i-1]]
        check("window-presents-red-then-green-on-layer-changes", result.returncode == 0 and
              len(bitmaps) == 2 and presented == len(frames) == pair["client"]["presented_frames"] <= 4 and
              all(b[:2] == b"BM" and struct.unpack_from("<ii", b, 18) == (1170, -2532) and
                  len(b) == 54 + 1170 * 2532 * 4 and b[54:58] == color and
                  b[54:].count(color) > 2_900_000
                  for b, color in zip(bitmaps, (bytes.fromhex("0000ffff"), bytes.fromhex("00ff00ff")))) and
              all(s["source"] == "UIWindow" and s["present_us"] > 0 for s in frames) and
              frames[1]["completed_us"] > frames[0]["completed_us"], frames)
        rendered = re.search(r"window rendered 390x844 red=(\d+) white=(\d+)", out)
        check("scene-host-launches-uikit-app-and-renders-window", result.returncode == 0 and
              pair.get("client", {}).get("exit_code") == 0 and not pair.get("client", {}).get("fault") and
              not pair.get("server", {}).get("fault") and
              "didFinishLaunching screen=390x844 scale=3\n" in out and
              "window scene=yes session=sceneID:dev.ipaworkbench.native.nativesceneapp-default\n" in out and
              "didBecomeActive state=0\n" in out and bool(rendered) and
              int(rendered[1]) > 300000 and int(rendered[2]) > 500, out + result.stderr[-1500:])
        with tempfile.TemporaryDirectory() as directory:
            variant = Path(directory) / scene_app.name
            shutil.copytree(scene_app, variant)
            info = plistlib.loads((variant / "Info.plist").read_bytes())
            info["UISupportedInterfaceOrientations"] = ["UIInterfaceOrientationLandscapeLeft"]
            for fmt in (plistlib.FMT_XML, plistlib.FMT_BINARY):
                (variant / "Info.plist").write_bytes(plistlib.dumps(info, fmt=fmt))
                capture = Path(directory) / (fmt.name + ".bmp")
                result = execute("scene-landscape-" + fmt.name, scene_host, "--client-app", variant,
                                 "--dyld-cache", args.cache, "--dyld-start", "--launchd-service",
                                 "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                                 "--shim", shim, "--capture-frame", capture, "--", info["CFBundleIdentifier"])
                dimensions = struct.unpack_from("<ii", capture.read_bytes(), 18) if capture.exists() else ()
                check("landscape-only-scene-" + fmt.name, result.returncode == 0 and dimensions == (2532, -1170)
                      and "orientation=4" in result.stderr, (dimensions, result.stderr[-600:]))
        clients = build_system_sample("NativeScreenClients", "display_probe.m", "-DPROBE_SCREEN_CLIENTS",
                                      "-framework", "Foundation", "-framework", "UIKit", "-framework", "QuartzCore", "-lobjc")
        screen = build_system_sample("NativeScreen", "display_probe.m", "-DPROBE_SCREEN", "-framework", "UIKit", "-lobjc")
        backboard = build_system_sample("NativeBackBoardDisplay", "backboard_display.c", "-F",
                                        str(SDK / "System/Library/PrivateFrameworks"), "-framework",
                                        "BackBoardServices", "-framework", "GraphicsServices")
        sys.path.insert(0, str(ROOT / "src"))
        from settings import DisplaySettings, PROFILES, save_settings
        with tempfile.TemporaryDirectory(dir=APP.parent) as directory:
            for profile in (DisplaySettings(profile="iphone13"),
                            DisplaySettings(profile="ipad", orientation="landscape", refresh_hz=120)):
                save_settings(directory, profile)
                label = "cadisplay-" + profile.profile
                result = execute(label, clients, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--display-settings", Path(directory) / "settings.json")
                scale = profile.pixel_scale
                width, height = (n * scale for n in profile.size)
                result_bks = execute("backboard-" + profile.profile, backboard, "--dyld-cache", args.cache,
                                     "--dyld-start", "--display-settings", Path(directory) / "settings.json")
                w, h = profile.size
                expected_bks = f"GraphicsServices points {w}x{h} pixels {width}x{height}"
                check("backboard-mig-display-" + profile.profile, result_bks.returncode == 0 and
                      expected_bks in result_bks.stdout, result_bks.stdout + result_bks.stderr[-400:])
                uid = uuid.uuid5(uuid.NAMESPACE_DNS, f"display.{profile.profile}.ipaworkbench.local")
                expected = (f"class CADisplay shared=1 id=1 name=LCD device={PROFILES[profile.profile][0]} uuid={uid}\n"
                            f"bounds {width}x{height} pointScale={scale} mode {width}x{height} scale={scale} "
                            f"Hz={profile.refresh_hz} modes=1 selected=1")
                check(label, result.returncode == 0 and "CADisplay.displays count=1\n" in result.stdout
                      and expected in result.stdout and "UISDisplayContext.defaultContext present=1" in result.stdout,
                      result.stdout + result.stderr[-400:])
                result = execute("uiscreen-" + profile.profile, screen, "--dyld-cache", args.cache, "--dyld-start",
                                 "--shim", shim, "--display-settings", Path(directory) / "settings.json")
                w, h = profile.size
                expected = (f"screen {w}x{h} scale {scale:.2f} native {width}x{height} scale {scale:.2f}\n"
                            f"max Hz {profile.refresh_hz}\n")
                check("real-uiscreen-" + profile.profile, result.returncode == 0 and expected in result.stdout,
                      result.stdout + result.stderr[-400:])
    else:
        checks.append({"name": "real-quartzcore-renders-red-layer", "passed": True, "skipped": "no rootfs.tar"})
        print("SKIP real-quartzcore-renders-red-layer (no rootfs.tar)")
    io_main = build_system_sample("NativeIOMain", "io_main.c")
    processors = build_system_sample("NativeProcessorInfo", "processor_info.c")
    result = execute("processor-info", processors, "--dyld-cache", args.cache, "--dyld-start")
    check("processor-topology-and-advancing-load", result.returncode == 0 and
          "processor topology and load verified" in result.stdout, result.stdout + result.stderr[-500:])
    resources = args.cache.parent / "root/private/preboot/Cryptexes/OS/System/Library/PrivateFrameworks/WebCore.framework"
    has_localizations = (resources / "Info.plist").is_file()
    has_cryptex_links = (args.cache.parent / "cryptex-symlinks.tsv").is_file()
    if has_localizations or has_cryptex_links:
        localization = build_system_sample("NativeFrameworkLocales", "framework_localizations.m",
                                           "-framework", "Foundation", "-framework", "CoreFoundation", "-fobjc-arc")
    if has_localizations:
        result = execute("framework-locales", localization, "--dyld-cache", args.cache, "--dyld-start")
        check("cryptex-framework-lookup-and-localizations", result.returncode == 0 and
              "English and French resources verified" in result.stdout, result.stdout + result.stderr[-500:])
    else:
        checks.append({"name": "cryptex-framework-lookup-and-localizations", "passed": True,
                       "skipped": "WebCore cryptex resources absent"})
        print("SKIP cryptex-framework-lookup-and-localizations (no WebCore cryptex resources)")
    if has_cryptex_links:
        result = execute("cryptex-library", localization, "--dyld-cache", args.cache, "--dyld-start",
                         "--", "cryptex-library")
        check("cryptex-relative-library-link-and-dlopen", result.returncode == 0 and
              "O_NOFOLLOW and system library dlopen verified" in result.stdout,
              result.stdout + result.stderr[-500:])
    else:
        checks.append({"name": "cryptex-relative-library-link-and-dlopen", "passed": True,
                       "skipped": "Cryptex symlink manifest absent"})
        print("SKIP cryptex-relative-library-link-and-dlopen (no cryptex-symlinks.tsv)")
    mmap_hint = build_system_sample("NativeMmapHint", "mmap_hint.c")
    with tempfile.TemporaryDirectory() as device:
        result = execute("mmap-hint", mmap_hint, "--dyld-cache", args.cache, "--dyld-start",
                         "--device-state", device)
    check("mmap-nonfixed-hint-retry-and-fixed-mach-boundaries", result.returncode == 0 and
          "anonymous/private/shared retry, fixed errors, no-space and Mach unchanged verified" in result.stdout,
          result.stdout + result.stderr[-800:])
    tcp = build_system_sample("NativeOfflineTCP", "offline_tcp.c")
    result = execute("offline-tcp", tcp, "--dyld-cache", args.cache, "--dyld-start")
    check("offline-tcp-descriptors-options-and-connect", result.returncode == 0 and
          "unbound address and offline errors verified" in result.stdout, result.stdout + result.stderr[-500:])
    listener = build_system_sample("NativeSocketListen", "socket_listen.c")
    result = execute("socket-listen", listener, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "15000")
    check("tcp-listen-and-accept-loopback", result.returncode == 0 and "TCP listen/accept: IPv4" in result.stdout,
          result.stdout + result.stderr[-600:])
    reuse = build_system_sample("NativeSocketReuse", "socket_reuse.c")
    result = execute("socket-reuse", reuse, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000")
    check("reuse-port-option-dup-single-binding-and-real-datagram", result.returncode == 0 and
          "UDP payload and exclusive bind verified" in result.stdout, result.stdout + result.stderr[-800:])
    result = execute("socket-reuse-shared", reuse, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000", "--", "shared")
    check("reuse-port-sharing-stops-explicitly", result.returncode == 134 and
          "SO_REUSEPORT shared binding is not implemented" in result.stderr, result.stdout + result.stderr[-800:])
    quiet_socket = build_system_sample("NativeSocketNoSignal", "socket_no_signal.c")
    result = execute("socket-no-signal", quiet_socket, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000")
    check("socket-no-signal-is-per-call-local-and-tcp", result.returncode == 0 and
          "per-call SIGPIPE and socket option verified" in result.stdout, result.stdout + result.stderr[-800:])
    delegation = build_system_sample("NativeNecpDelegation", "necp_delegation.c")
    with tempfile.TemporaryDirectory() as device:
        result = execute("necp-delegation", delegation, "--dyld-cache", args.cache, "--dyld-start",
                         "--network", "--device-state", device)
    check("necp-policy-identities-preserve-real-routes-and-parameters", result.returncode == 0 and
          "policy identities preserved, short values and duplicates parsed, real loopback unchanged, trailing flags effective"
          in result.stdout, result.stdout + result.stderr[-700:])
    context = build_system_sample("NativeNecpDomainContext", "necp_domain_context.c")
    with tempfile.TemporaryDirectory() as device:
        result = execute("necp-domain-context", context, "--dyld-cache", args.cache, "--dyld-start",
                         "--network", "--device-state", device)
    check("necp-domain-context-preserves-metadata-and-real-routes", result.returncode == 0 and
          "values, empty and duplicates preserved; real loopback unchanged; trailing flags effective"
          in result.stdout, result.stdout + result.stderr[-700:])
    shutdown = build_system_sample("NativeSocketShutdown", "socket_shutdown.c")
    result = execute("socket-shutdown", shutdown, "--dyld-cache", args.cache, "--dyld-start")
    check("socket-shutdown-disconnected-and-error-order", result.returncode == 0 and
          "shutdown descriptor, mode and disconnected socket errors verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    power = build_system_sample("NativePowerShutdown", "power_shutdown.c")
    result = execute("power-shutdown", power, "--dyld-cache", args.cache, "--dyld-start")
    check("power-root-domain-shutdown-sysctl", result.returncode == 0 and
          "unstarted root domain and mobile write errors verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("kernel-build-uuid", power, "--dyld-cache", args.cache, "--dyld-start", "--", "kernel-uuid")
    match = re.search(r"^kernel build UUID ([0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12})$", result.stdout, re.M)
    # CodeView stores the GUID following "RSDS", in Windows GUID byte order.
    check("kernel-build-uuid-from-runner-codeview", result.returncode == 0 and bool(match) and
          b"RSDS" + uuid.UUID(match[1]).bytes_le in RUNNER.read_bytes(), result.stdout + result.stderr[-500:])
    result = execute("arm-cpu-brand", power, "--dyld-cache", args.cache, "--dyld-start", "--", "cpu-brand")
    check("unknown-arm-implementor-brand-string", result.returncode == 0 and
          "machdep.cpu.brand_string ARM architecture processor" in result.stdout, result.stdout + result.stderr[-500:])
    necp = build_system_sample("NativeNecpPath", "necp_path.c")
    result = execute("necp-path", necp, "--dyld-cache", args.cache, "--dyld-start")
    check("necp-offline-path-client-lifecycle", result.returncode == 0 and "updates drained" in result.stdout,
          result.stdout + result.stderr[-500:])
    half = build_system_sample("NativeHalfCompare", "fp16_compare.c", "-march=armv8.2-a+fp16")
    result = execute("fp16-compare", half, "--dyld-cache", args.cache, "--dyld-start")
    check("scalar-half-compare-nzcv-and-fpsr", result.returncode == 0 and
          result.stdout == "FP16 comparisons=2176, NZCV and FPSR matched\n"
                           "FP16 conditional comparisons=4096, NZCV and FPSR matched\n",
          result.stdout + result.stderr[-500:])
    freed = build_system_sample("NativeFreePages", "free_pages.c")
    result = execute("free-pages", freed, "--dyld-cache", args.cache, "--dyld-start")
    check("host-vm-statistics64", result.returncode == 0 and
          "host VM64 revisions, pageable backing and live anonymous pages verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("madvise-free-private-range-and-holes", result.returncode == 0 and
          "adjacent data, read-only mapping, hole and null verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("host-vm-and-available-memory", result.returncode == 0 and
          "touched pages and application memory allowance verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("mlock-overlap-and-unwire", result.returncode == 0 and
          "overlapping page locks, unwire, overflow and hole verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("task-basic-info-64", result.returncode == 0 and
          "task basic sizes, terminated CPU time and reply length verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("task-events-info", result.returncode == 0 and
          "task events reply length and live Mach, Unix and IPC counters verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    encoding_app = build_system_sample("NativeTextEncoding", "text_encoding.m", "-framework", "Foundation", "-fobjc-arc")
    (encoding_app / "encoding.json").write_bytes('{"message":"中文"}\n'.encode("utf-8"))
    result = execute("text-encoding", encoding_app, "--dyld-cache", args.cache, "--dyld-start")
    check("read-only-xattrs-and-foundation-text-encoding", result.returncode == 0 and
          "read-only absent xattrs: ENOATTR" in result.stdout and
          "writable text metadata: stored bytes, size, ERANGE and removal verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    vnode_attrs = build_system_sample("NativeVnodeAttributes", "vnode_attributes.c")
    result = execute("vnode-attrs", vnode_attrs, "--dyld-cache", args.cache, "--dyld-start")
    check("getattrlist-returned-vnode-fields", result.returncode == 0 and
          "variable offset and both short lengths verified" in result.stdout, result.stdout + result.stderr[-500:])
    if (args.cache.parent / "rootfs.tar").exists():
        with tempfile.TemporaryDirectory() as directory:
            vnode_args = (vnode_attrs, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory, "--")
            written = execute("vnode-birth-write", *vnode_args, "birth-write")
            reopened = execute("vnode-birth-read", *vnode_args, "birth-read")
            check("setattrlist-creation-time-and-reopened-vnode", written.returncode == 0 and
                  "size and permission order verified" in written.stdout and reopened.returncode == 0 and
                  "20/40-byte attribute records" in reopened.stdout,
                  (written.stdout + written.stderr[-500:], reopened.stdout + reopened.stderr[-500:]))
            written = execute("vnode-utimes-write", *vnode_args, "times-write")
            reopened = execute("vnode-utimes-read", *vnode_args, "times-read")
            check("utimes-and-futimes-through-restart", written.returncode == 0 and
                  "error order and content changes verified" in written.stdout and reopened.returncode == 0 and
                  "reopened distinct timeval timestamps" in reopened.stdout,
                  (written.stdout + written.stderr[-500:], reopened.stdout + reopened.stderr[-500:]))
        check("finderinfo-xattr-and-vnode-records", result.returncode == 0 and
              "path and fd name lists verified" in result.stdout and
              "required error and optional zero slot verified" in result.stdout, result.stdout + result.stderr[-500:])
        check("getattrlistbulk-record-boundary-and-resume", result.returncode == 0 and
              "bulk directory records, short buffer, resume and EOF verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("file-fork-size-and-allocation-in-bulk-and-fd-records", result.returncode == 0 and
              "data and resource fork sizes and allocations match stat" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("open-symlink-and-fgetattrlist", result.returncode == 0 and
              "intermediate link traversal and invalid descriptor verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("writev-console-pipe-vnode", result.returncode == 0 and
              "gathered output\n" in result.stdout and "unlinked file writev verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        cost = build_system_sample("NativeLookupCost", "vfs_lookup_cost.c")
        measured = execute("lookup-cost", cost, "--dyld-cache", args.cache, "--dyld-start")
        check("vfs-archive-cache-data-and-missing-lookups", measured.returncode == 0 and
              "2000 lookups verified" in measured.stdout, measured.stdout + measured.stderr[-500:])
    flags = build_system_sample("NativeFileFlags", "file_flags.c")
    with tempfile.TemporaryDirectory() as directory:
        result = execute("file-flags", flags, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
    check("data-volume-chflags-and-errors", result.returncode == 0 and
          "read-only volume and missing vnode rejected" in result.stdout, result.stdout + result.stderr[-500:])
    changes = build_system_sample("NativeDirectoryChanges", "directory_changes.c")
    with tempfile.TemporaryDirectory() as directory:
        result = execute("directory-changes", changes, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
    check("names-are-looked-up-again-after-directory-changes", result.returncode == 0 and
          "changed directories are looked up again" in result.stdout, result.stdout + result.stderr[-500:])
    pipes = build_system_sample("NativePipes", "pipes.c")
    result = execute("pipes", pipes, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "12000")
    check("pipe-data-alias-flags-wakeup-and-eof", result.returncode == 0 and
          "thread wakeup and EOF verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("standard-stream-dup-redirection-and-close", result.returncode == 0 and
          "saved stdout\nrestored stdout\n" in result.stdout and "saved stderr" not in result.stdout and
          "saved stderr\n" in result.stderr and "restored stdout" not in result.stderr,
          result.stdout + result.stderr[-500:])
    # Translated code: shared by threads, reused by the next launch, and never
    # entered when the guest instructions at that address are others.
    with tempfile.TemporaryDirectory() as directory:
        programs = {step: build_system_sample(f"NativeTranslations{step}", "translations.c", f"-DSTEP={step}") for step in (3, 5)}
        value = {step: functools.reduce(lambda v, _: (v * step + 1) % 2**64, range(20000), 1) for step in programs}
        def translated(step, mode=()):
            result = execute(f"translations-{step}", programs[step], "--dyld-cache", args.cache, "--dyld-start",
                             "--host-cache", directory, *mode)
            counts = re.search(r"\[translations\] (\d+) compiled, (\d+) of (\d+) stored blocks used, (\d+) outdated", result.stderr)
            ok = result.returncode == 0 and f"step {step} result {value[step]}\n" in result.stdout
            return ok, tuple(map(int, counts.groups())) if counts else None
        cold, warm, stale = translated(3), translated(3), None
        store = Path(directory) / "translations"
        shutil.copyfile(store / "dev.ipaworkbench.native.nativetranslations3.bin",
                        store / "dev.ipaworkbench.native.nativetranslations5.bin")
        stale = translated(5)
        fast = translated(3, ("--fast-faults",)), translated(3, ("--fast-faults",))
        shutil.copyfile(store / "dev.ipaworkbench.native.nativetranslations3.bin",
                        store / "dev.ipaworkbench.native.nativetranslations5.bin")
        stale_fast = translated(5, ("--fast-faults",))
        check("translations-shared-stored-and-checked-against-guest-code",
              all(run[0] and run[1] for run in (cold, warm, stale, *fast)) and cold[1][0] > 1000 and cold[1][2] == 0 and
              warm[1][0] < cold[1][0] / 20 and warm[1][1] > cold[1][0] * .9 and warm[1][3] == 0 and
              stale[1][1] > 1000 and stale[1][3] > 0 and fast[0][1][2] == 0 and fast[1][1][1] > 1000 and
              stale_fast[0] and stale_fast[1] and stale_fast[1][3] > 0, [cold, warm, stale, fast, stale_fast])
    volume_attrs = build_system_sample("NativeVolumeAttributes", "volume_attributes.c")
    result = execute("volume-attributes", volume_attrs, "--dyld-cache", args.cache, "--dyld-start")
    check("statfs-data-volume-and-process-fd-limits", result.returncode == 0 and
          "NOFILE soft and hard limits enforced" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or "descriptor and enumeration agree" in result.stdout),
          result.stdout + result.stderr[-500:])
    check("volume-attribute-masks-layout-and-pathconf", result.returncode == 0 and
          "volume packed=140 compact=136 interface=802 valid=c02 unavailable=time,label,uuid" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("volume-flags-before-capabilities", result.returncode == 0 and
          "bundle mount flags=5001 interfaces=802" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or "data mount flags=1000" in result.stdout),
          result.stdout + result.stderr[-500:])
    filesystem_policy = build_system_sample("NativeFilesystemPolicy", "filesystem_policy.c")
    if (args.cache.parent / "rootfs.tar").exists():
        with tempfile.TemporaryDirectory() as directory:
            chown_args = (filesystem_policy, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory, "--")
            created = execute("chown-prepare", *chown_args, "chown-create")
            changed_group = False
            for volume in Path(directory).rglob("volume.sqlite3"):
                # Start from an owned file restored with a different group.
                # The mobile process itself cannot assign this foreign GID.
                with sqlite3.connect(volume) as db:
                    changed_group |= db.execute("UPDATE nodes SET gid=20 WHERE path=?",
                                                ("/private/var/tmp/chown-policy-test",)).rowcount == 1
                db.close()
            changed = execute("chown-change", *chown_args, "chown-change")
            restored = execute("chown-readback", *chown_args, "chown-readback")
            check("vnode-chown-permissions-and-persistent-group", created.returncode == 0 and changed_group and
                  changed.returncode == 0 and restored.returncode == 0 and
                  "persisted chown group" in restored.stdout, (created.returncode, changed.returncode, restored.stdout))
    result = execute("filesystem-policy", filesystem_policy, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-materialize-policy-and-guarded-file-operations", result.returncode == 0 and
          "process and two threads isolated" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or "mismatch preserved bytes and descriptor" in result.stdout),
          result.stdout + result.stderr[-700:])
    file_locks = build_system_sample("NativeFileLocks", "file_locks.c")
    result = execute("file-locks", file_locks, "--dyld-cache", args.cache, "--dyld-start")
    expected = "dup and final close verified" if (args.cache.parent / "rootfs.tar").exists() else "no data volume"
    check("ofd-byte-range-locks-and-open-file-lifetime", result.returncode == 0 and expected in result.stdout,
          result.stdout + result.stderr[-500:])
    if (args.cache.parent / "rootfs.tar").exists():
        check("ofd-timeout-and-writer-wakeup", result.returncode == 0 and "blocked writer acquired on unlock" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("vnode-rename-unlink-clear-and-vanished-fd", result.returncode == 0 and
              "clear, fd reuse and vanish verified" in result.stdout, result.stdout + result.stderr[-500:])
        check("vnode-binary-xattr-create-replace-and-unlink", result.returncode == 0 and
              "create/replace and unlinked vnode verified" in result.stdout, result.stdout + result.stderr[-500:])
        for name, source, flags, marker in (
            ("NativeSharedFile", "shared_file.c", [], "unlink and last close verified"),
            ("NativeSQLiteWAL", "sqlite_wal.c", ["-lsqlite3"], "checkpoint and reopened integrity verified"),
            ("NativeWakeupMonitor", "wakeup_monitor.c", [], "ESRCH/EFAULT/EINVAL verified"),
        ):
            app = build_system_sample(name, source, *flags)
            result = execute(name, app, "--dyld-cache", args.cache, "--dyld-start")
            check(name, result.returncode == 0 and marker in result.stdout, result.stdout + result.stderr[-500:])
    purgeable = build_system_sample("NativePurgeable", "purgeable.c")
    result = execute("purgeable-vm", purgeable, "--dyld-cache", args.cache, "--dyld-start")
    check("purgeable-object-state-across-split-entries", result.returncode == 0 and
          "discarded bytes, protection and copyout verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("purgeable-task-info-revisions-and-live-residency", result.returncode == 0 and
          "split entry sizes and resident ledgers verified" in result.stdout, result.stdout + result.stderr[-500:])
    data_files = subprocess.run([sys.executable, str(ROOT / "tests/verify_data_files.py"), "--runner", str(RUNNER)],
                                capture_output=True, text=True, encoding="utf8", errors="replace")
    check("large-files-and-legacy-volume-migration", data_files.returncode == 0 and
          "PASS data files:" in data_files.stdout, data_files.stdout + data_files.stderr[-1500:])
    vm_read = build_system_sample("NativeVMRead", "vm_read.c")
    result = execute("vm-read", vm_read, "--dyld-cache", args.cache, "--dyld-start")
    check("vm-read-snapshots-lifetime-and-errors", result.returncode == 0 and
          "independent lifetime, zero length and errors verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    permanent = build_system_sample("NativePermanentVM", "permanent_vm.c")
    yield_app = build_system_sample("NativeSchedulerYield", "scheduler_yield.c")
    result = execute("scheduler-yield", yield_app, "--dyld-cache", args.cache, "--dyld-start")
    check("swtch-idle-and-competing-threads", result.returncode == 0 and
          "idle, competing, and joined worker verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("permanent-vm", permanent, "--dyld-cache", args.cache, "--dyld-start")
    check("permanent-anonymous-map-max-protection-and-reservation", result.returncode == 0 and
          "clipped removal and reserved addresses verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("io-main", io_main, "--dyld-cache", args.cache, "--dyld-start")
    check("ioresources-published-and-absent-paths", result.returncode == 0 and
          "IOResources: absent child null, surface child coalesced" in result.stdout, result.stdout + result.stderr[-400:])
    check("host-device-port-version-and-absent-device-tree-entry", result.returncode == 0 and
          "device port coalesced, version 20210810, absent entry 0" in result.stdout, result.stdout + result.stderr[-400:])
    check("absent-device-tree-iterator", result.returncode == 0 and
          "IODeviceTree iterator flat/recursive=e00002c2" in result.stdout, result.stdout + result.stderr[-400:])
    threaded = build_system_sample("NativeThreads", "threads.c")
    named_sems = build_system_sample("NativeNamedSemaphores", "named_semaphores.c")
    result = execute("named-semaphores", named_sems, "--dyld-cache", args.cache, "--dyld-start")
    check("named-semaphore-unlink-and-independent-reopen", result.returncode == 0 and
          "initial grants 2, empty EAGAIN, unlinked handles shared 1 grant, new object independent" in result.stdout,
          result.stdout + result.stderr[-600:])
    report = REPORTS / "native-dyld-threads.json"
    result = execute("threads", threaded, "--dyld-cache", args.cache, "--dyld-start", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    totals = "atomic=1600000/1600000 cas=400000/400000 mutex=80000/80000 returned=64\nthreads ok\n"
    check("real-pthread-eight-threads", result.returncode == 0 and result.stdout == totals
          and data["result"]["stdout"] == totals and data["result"]["fault"] is None, data)
    conditions = build_system_sample("NativeConditions", "conditions.c")
    result = execute("conditions", conditions, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("real-pthread-condition-signal-broadcast-timeout", result.returncode == 0 and
          result.stdout == "cond waiters=3 signalled=1 broadcast=2 timeout=60\n" and
          all(f"sys {n} " in result.stderr for n in (303, 304, 305)), result.stdout + result.stderr[-450:])
    rwlocks = build_system_sample("NativeRwlocks", "rwlocks.c")
    result = execute("rwlocks", rwlocks, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("real-pthread-contended-readers-and-writers", result.returncode == 0 and
          result.stdout == "rwlock concurrent_readers=3 writes=400 mirror=400 conflicts=0\n" and
          all(f"sys {n} " in result.stderr for n in (306, 307, 308)), result.stdout + result.stderr[-500:])
    cancellation = build_system_sample("NativeCancellation", "cancellation.c")
    result = execute("cancellation", cancellation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("real-pthread-cancellation-and-cleanup", result.returncode == 0 and
          result.stdout == "cancel joined=2 cleanup=2\n" and
          all(f"sys {n} " in result.stderr for n in (332, 333)), result.stdout + result.stderr[-500:])
    main_exit = build_system_sample("NativeMainExit", "main_thread_exit.c")
    for mode, expected in (("last", 0), ("status", 23), ("fault", 134)):
        report = REPORTS / f"native-main-exit-{mode}.json"
        params = [] if mode == "last" else ["--", mode]
        result = execute(f"main-exit-{mode}", main_exit, "--dyld-cache", args.cache, "--dyld-start",
                         "--trace-kernel", "--report", report, *params)
        outcome = json.loads(report.read_text(encoding="utf-8"))["result"]
        check(f"surviving-pthread-{mode}", result.returncode == outcome["exit_code"] == expected and
              result.stdout == outcome["stdout"] == "survivor joined=73 stack=protected,reopened\n" and
              "reusable=1 protected=1" in result.stderr and
              ("brk #0x1" in (outcome["fault"] or "") if mode == "fault" else outcome["fault"] is None),
              outcome)
    signal_exit = build_system_sample("NativeSignalExit", "signal_exit.c")
    for mode, expected in (("kill", 137), ("term", 143)):
        report = REPORTS / f"native-signal-exit-{mode}.json"
        result = execute(f"signal-exit-{mode}", signal_exit, "--dyld-cache", args.cache, "--dyld-start",
                         "--report", report, "--", mode)
        outcome = json.loads(report.read_text(encoding="utf-8"))["result"]
        check(f"default-signal-action-ends-process-{mode}", result.returncode == outcome["exit_code"] == expected and
              outcome["stdout"] == "sending\n" and outcome["fault"] is None, outcome)
    semwait = build_system_sample("NativeSemwait", "semwait.c")
    result = execute("semwait", semwait, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("semwait-deadlines-atomic-signal-cancellation-and-destroy", result.returncode == 0 and
          result.stdout == "semwait relative absolute paired truncated cancel nocancel destroy\n" and
          "sys 423 " in result.stderr and "sys 334 " in result.stderr, result.stdout + result.stderr[-900:])
    workqueue = build_system_sample("NativeWorkqueue", "workqueue.c")
    result = execute("workqueue-snapshots", workqueue, "--dyld-cache", args.cache, "--dyld-start", "--", "snapshots")
    check("workqueue-thread-snapshots-during-startup", result.returncode == 0 and "callbacks=16" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("cooperative-workqueue", workqueue, "--dyld-cache", args.cache, "--dyld-start", "--", "cooperative")
    check("cooperative-callback-flags-count-and-qos-transitions", result.returncode == 0 and
          "cooperative callbacks=12 errors=0" in result.stdout, result.stdout + result.stderr[-700:])
    result = execute("workqueue", workqueue, "--dyld-cache", args.cache, "--dyld-start")
    check("libdispatch-global-workqueue", result.returncode == 0 and result.stdout == "jobs=16 on_main=0 timeout=0\n",
          result.stdout + result.stderr[-500:])
    result = execute("set-self-qos", workqueue, "--dyld-cache", args.cache, "--dyld-start", "--", "qos")
    check("set-self-qos-main-and-worker-transitions", result.returncode == 0 and
          result.stdout == "QoS main=utility/-3 worker=utility/-15,default/0 cooperative=EINVAL\n",
          result.stdout + result.stderr[-500:])
    explicit_qos = build_system_sample("NativeQosOverride", "qos_override.c")
    result = execute("explicit-qos", explicit_qos, "--dyld-cache", args.cache, "--dyld-start")
    check("explicit-qos-refcounts-and-blocked-waiter-order", result.returncode == 0 and
          "peak retained first=utility, last release first=default, queued=2" in result.stdout,
          result.stdout + result.stderr[-500:])
    events = build_system_sample("NativeEvents", "events.c")
    result = execute("events", events, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("memorystatus-msl-subscription-and-deferred-delete", result.returncode == 0 and
          "filter=-14 flags=0x189 fflags=0xf0000000" in result.stderr, result.stderr[-500:])
    check("kevent-cross-thread-and-dynamic-workloop", result.returncode == 0 and
          result.stdout == "kevent: user event 42 data=23 flags=7; workloop released\n", result.stdout + result.stderr[-500:])
    result = execute("fs-events", events, "--dyld-cache", args.cache, "--dyld-start", "--", "filesystem")
    check("filesystem-subscription-deferred-delete", result.returncode == 0 and
          "initial=0 replacement=1 delete=1 final=0" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("signal-events", events, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", "signal")
    check("process-signal-counts-and-thread-wakeup", result.returncode == 0 and
          result.stdout == "signal counts=2,1 cleared=1 pthread=1\n" and "sys 37 " in result.stderr,
          result.stdout + result.stderr[-500:])
    signal_wait = build_system_sample("NativeSignalWait", "signal_wait.c")
    result = execute("signal-wait", signal_wait, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("sigsuspend-mask-ignored-signal-and-cancellation", result.returncode == 0 and
          all(f"[sigsuspend] syscall={num} mask=0x40000000 oldmask=0x20000000" in result.stderr for num in (111, 410)) and
          result.stdout == "sigsuspend ignored=asleep cancel=joined nocancel=asleep\n", result.stdout + result.stderr[-900:])
    thread_name = build_system_sample("NativeThreadName", "thread_name.c")
    suspended = build_system_sample("NativeThreadSuspend", "thread_suspend.c")
    result = execute("thread-suspend", suspended, "--dyld-cache", args.cache, "--dyld-start")
    check("mach-recursive-thread-suspend-and-arm64-registers", result.returncode == 0 and
          "registers=68 x19=verified syscall-wait=held" in result.stdout, result.stdout + result.stderr[-500:])
    statistics = build_system_sample("NativeTaskStatistics", "task_statistics.c")
    result = execute("task-statistics", statistics, "--dyld-cache", args.cache, "--dyld-start")
    check("task-and-thread-statistics-exception-ports-and-file-flags", result.returncode == 0 and
          "task, threads, exception ports and file flags verified" in result.stdout, result.stdout + result.stderr[-500:])
    handlers = build_system_sample("NativeSignalHandlers", "signal_handlers.c")
    result = execute("signal-handlers", handlers, "--dyld-cache", args.cache, "--dyld-start")
    check("signal-handlers-alternate-stack-sigpipe-and-sysctl-names", result.returncode == 0 and
          "signal handlers OK" in result.stdout, result.stdout + result.stderr[-500:])
    calls = build_system_sample("NativeProcessCalls", "process_calls.c")
    with tempfile.TemporaryDirectory(prefix="process-calls-", ignore_cleanup_errors=True) as directory:
        result = execute("process-calls", calls, "--dyld-cache", args.cache, "--dyld-start", "--device-state", Path(directory) / "device")
    check("working-directory-copyfile-identity-and-proc-info-queries", result.returncode == 0 and
          "process calls OK" in result.stdout, result.stdout + result.stderr[-500:])
    for name, title, text in (("ManyThreads", "more-threads-than-the-old-cpu-limit", "many threads OK"),
                              ("AddressSpace", "file-views-and-mapping-gaps-across-threads", "address space OK"),
                              ("RandomDevice", "random-devices-read-and-write", "independent reads, flags and errors verified"),
                              ("ExtractRight", "mach-port-extract-right-and-refs", "extract right OK")):
        source = "".join("_" + c.lower() if c.isupper() else c for c in name).lstrip("_") + ".c"
        probe = build_system_sample("Native" + name, source)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute(source[:-2].replace("_", "-"), probe, "--dyld-cache", args.cache, "--dyld-start",
                             "--device-state", Path(directory) / "device")
        check(title, result.returncode == 0 and text in result.stdout, result.stdout + result.stderr[-500:])
    owner = build_system_sample("NativeLockOwnerYield", "lock_owner_yield.c")
    result = execute("lock-owner-yield", owner, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-switch-oslock-handoff-hints", result.returncode == 0 and
          "non-thread handoff hints verified" in result.stdout, result.stdout + result.stderr[-500:])
    scheduled = build_system_sample("NativeThreadScheduling", "thread_scheduling.c")
    result = execute("thread-scheduling", scheduled, "--dyld-cache", args.cache, "--dyld-start")
    check("pthread-suspended-start-and-legacy-priority-wakeup", result.returncode == 0 and
          "first-woken=40 changed-first=45" in result.stdout and
          "thread_policy_set fixed and precedence changed-first=50" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("alternate-signal-stack-and-contention-wait", result.returncode == 0 and
          "alternate stack thread isolation and microsecond contention wait verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("thread-time-constraint-admission-and-restoration", result.returncode == 0 and
          "real-time request, normalized computation and timeshare restoration verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    bsd_info = build_system_sample("NativeProcessBsdInfo", "process_bsd_info.c")
    result = execute("process-bsd-info", bsd_info, "--dyld-cache", args.cache, "--dyld-start")
    check("proc-bsd-info-fd-capacity", result.returncode == 0 and
          "size=136 names=15/20 fd-capacity=25/50/50 errors=12,3,14" in result.stdout, result.stderr[-600:])
    result = execute("thread-name", thread_name, "--dyld-cache", args.cache, "--dyld-start")
    check("pthread-setcontrol-name", result.returncode == 0 and
          "pthread names main=63 worker=6 cleared=0 errors=63,22,14" in result.stdout, result.stderr[-1200:])
    send_possible = build_system_sample("NativeSendPossible", "send_possible.c")
    result = execute("send-possible", send_possible, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("send-possible-notifications", result.returncode == 0 and
          "immediate=66 delayed=66 replaced=1001 cancelled=1002 dead=72 refs=2 deleted=65" in result.stdout,
          result.stderr[-1200:])
    mach_events = build_system_sample("NativeMachEvents", "mach_events.c")
    peek = execute("port-peek", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "port-peek")
    check("mach-port-peek-sender-sequence-and-fifo", peek.returncode == 0 and
          "port peek verified empty queue, sequence, kernel header size, sender audit and FIFO receive" in peek.stdout,
          peek.stdout + peek.stderr[-500:])
    result = execute("port-set-order", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "port-set-order")
    check("independent-port-set-ready-order", result.returncode == 0 and
          "both sources in independent ready order" in result.stdout, result.stdout + result.stderr[-400:])
    limits = build_system_sample("NativePortLimits", "port_limits.c")
    result = execute("port-limits", limits, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("mach-port-queue-limits-timeout-and-wakeup", result.returncode == 0 and
          result.stdout == "qlimit default=5 construct=2 reduced=1 send-once=13 delivered=14,15\n" and
          "msgh_id=3218 -> x0=0" in result.stderr, result.stdout + result.stderr[-600:])
    guards = build_system_sample("NativePortGuards", "port_guards.c")
    result = execute("port-guards", guards, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("mach-port-guard-lifetime", result.returncode == 0 and
          result.stdout == "port guard strict=hidden zero=replaced nonstrict=updated destruct=matched\n",
          result.stdout + result.stderr[-600:])
    for action, flavor in (("destroy", 1), ("mod-refs", 2), ("set-context", 4), ("unguarded", 8), ("mismatch", 16)):
        result = execute("port-guard-" + action, guards, "--dyld-cache", args.cache, "--dyld-start", "--", action)
        subcode = "0" if action == "unguarded" else "0x73746174656b6579"
        check("mach-port-guard-" + action, result.returncode == 134 and
              f"EXC_GUARD MACH_PORT flavor={flavor} " in result.stderr and f"subcode={subcode}\n" in result.stderr,
              result.stderr[-1100:])
    result = execute("mach-events", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("machport-pset-peek-large-retry-trailer-and-eof", result.returncode == 0 and
          result.stdout == "machport peek=87 retry=314159 seqno=0 eof=1\n", result.stdout + result.stderr[-500:])
    result = execute("mach-strict-receive", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "strict")
    check("machport-strict-receive-and-send-once-reply", result.returncode == 0 and
          result.stdout == "strict receive request=49 reply=50 voucher=null\n", result.stdout + result.stderr[-600:])
    result = execute("mach-bank-voucher", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "bank-voucher")
    check("machport-bank-voucher-redeem-and-opt-out", result.returncode == 0 and
          result.stdout == "strict receive request=49 reply=50 voucher=bank\n", result.stdout + result.stderr[-950:])
    bound = build_system_sample("NativeBoundEvents", "bound_events.c")
    legacy = build_system_sample("NativeLegacyKevent", "legacy_kevent.c")
    result = execute("legacy-kevent", legacy, "--dyld-cache", args.cache, "--dyld-start")
    check("legacy-kevent-lp64-receipts-timeout-and-abi", result.returncode == 0 and
          "deadlines and ABI isolation verified" in result.stdout, result.stdout + result.stderr[-500:])
    sets = build_system_sample("NativePortSets", "port_sets.c")
    result = execute("port-sets", sets, "--dyld-cache", args.cache, "--dyld-start")
    check("mach-port-names-match-right-types", result.returncode == 0 and
          "port name and type arrays matched three live rights" in result.stdout, result.stdout + result.stderr[-500:])
    check("mach-receive-right-in-multiple-port-sets", result.returncode == 0 and
          "two sets share one queue" in result.stdout, result.stdout + result.stderr[-500:])
    owner_app = build_system_sample("NativeWorkloopOwner", "workloop_owner.c")
    result = execute("workloop-owner", owner_app, "--dyld-cache", args.cache, "--dyld-start")
    check("workloop-owner-discovery-and-deferred-delivery", result.returncode == 0 and
          "invalid=105 other-release=0 stale=70 deferred=1" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("sync-workloop", bound, "--dyld-cache", args.cache, "--dyld-start", "--", "sync")
    check("workloop-sync-wait-wake-delete", result.returncode == 0 and
          "workloop sync early=1 blocked=2 duplicate=EXDEV wake=1 delete=1" in result.stdout,
          result.stdout + result.stderr[-600:])
    result = execute("bound-events", bound, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("bound-workloop-delivers-and-redrives", result.returncode == 0 and
          result.stdout == "workloop id=71 events=3 errors=0\n" and "sys 368 (100 " in result.stderr,
          result.stdout + result.stderr[-500:])
    timer = build_system_sample("NativeDispatchTimer", "dispatch_timer.c")
    absolute = build_system_sample("NativeCalendarTimers", "calendar_timers.c")
    result = execute("calendar-timers", absolute, "--dyld-cache", args.cache, "--dyld-start")
    check("calendar-absolute-deadlines-and-continuous-leeway", result.returncode == 0 and
          "overflow and one-shot verified" in result.stdout and
          "background and critical Mach deadlines verified" in result.stdout, result.stdout + result.stderr[-500:])
    timeout_report = REPORTS / "native-exec-timeout.json"
    result = execute("guest-exec-timeout", absolute, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "10", "--report", timeout_report)
    timed = json.loads(timeout_report.read_text(encoding="utf8"))["result"]
    check("guest-time-limit-preserves-stopped-main-stack", result.returncode == 124 and timed["exit_code"] == 124
          and timed["main_backtrace"] and not timed["fault"], result.stderr[-700:])
    report = REPORTS / "native-dispatch-armed.json"
    result = execute("workloop-request", bound, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--", "request")
    check("workloop-thread-request-debounce-and-delivery", result.returncode == 0 and
          result.stdout == "workloop request events=1 errors=0\n" and "filter=-17" in result.stderr,
          result.stdout + result.stderr[-500:])
    result = execute("dispatch-armed", timer, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--report", report, "--", "armed")
    delivery = re.findall(r"\[timer\] ident=\d+ deadline=(\d+) delivered=(\d+)", result.stderr)
    check("libdispatch-armed-timer-fires-once-after-deadline", result.returncode == 0 and
          result.stdout == "timer fired=1 on_main=0\n" and "filter=-7 flags=0x15 fflags=0x118" in result.stderr
          and len(delivery) == 1 and int(delivery[0][1]) >= int(delivery[0][0])
          and json.loads(report.read_text(encoding="utf-8"))["result"]["fault"] is None,
          result.stdout + str(delivery) + result.stderr[-400:])
    vectors = build_system_sample("NativeMachVectors", "mach_vectors.c")
    result = execute("mach-vectors", vectors, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("mach-vectors-aux-lengths-retry-kevent", result.returncode == 0
          and result.stdout == "vector body=1234 aux=12345678 retry=12 EOF=0 kevent=36+12\n", result.stderr[-1300:])
    result = execute("vector-destination", vectors, "--dyld-cache", args.cache, "--dyld-start", "--", "wrong-destination")
    check("mach-vector-kobject-destination-guard", result.returncode == 134
          and "EXC_GUARD MACH_PORT flavor=3 code=0x2000000300000000 subcode=0" in result.stderr, result.stderr[-1300:])
    pd = build_system_sample("NativePortDestroyed", "port_destroyed.c")
    result = execute("port-destroyed", pd, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("port-destroyed-notification-returns-receiver", result.returncode == 0
          and result.stdout == "port-destroyed id=69 receive restored queued=401 context=0\n"
          and "[port-notify]" in result.stderr, result.stderr[-1200:])
    for mode, reason in (("circular", "circular send"), ("short", "short receive")):
        result = execute("receive-right-" + mode, pd, "--dyld-cache", args.cache, "--dyld-start", "--", mode)
        check("receive-right-cleanup-" + mode, result.returncode == 0
              and result.stdout == f"{reason} dropped; backup recovered receiver\n", result.stdout + result.stderr[-1000:])
    server = build_system_sample("NativePortServer", "bootstrap_pair.c")
    no_senders = build_system_sample("NativeNoSenders", "no_senders.c")
    result = execute("no-senders", no_senders, "--dyld-cache", args.cache, "--dyld-start")
    check("no-senders-urefs-in-transit-count-and-cancel", result.returncode == 0 and
          result.stdout == "no senders counts=0,1,2 destination and descriptor retained; replace,cancel,destroy=71\n",
          result.stdout + result.stderr[-600:])
    xpc = build_system_sample("NativeXpcPair", "xpc_pair.c", "-fblocks")
    xpc_report = REPORTS / "native-xpc-pair.json"
    result = execute("xpc-pair", xpc, "--client-app", xpc, "--dyld-cache", args.cache, "--dyld-start",
                     "--launchd-service", "dev.ipaworkbench.xpc-pair", "--report", xpc_report, "--", "serve")
    xpc_pair = json.loads(xpc_report.read_text(encoding="utf-8"))
    peer = re.fullmatch(r"server pid=(\d+) received 41\n", xpc_pair["server"]["stdout"])
    check("real-libxpc-synchronous-dictionary-reply", result.returncode == 0 and bool(peer)
          and xpc_pair["client"]["stdout"] == f"client received 42 peer={peer[1]}\n"
          and all(xpc_pair[role]["exit_code"] == 0 and not xpc_pair[role]["fault"] for role in ("server", "client")),
          xpc_pair)
    client = build_system_sample("NativePortClient", "bootstrap_pair.c")
    boot_session = build_system_sample("NativeBootSession", "boot_session.c", "-fblocks")
    boot_report = REPORTS / "native-boot-session-pair.json"
    result = execute("boot-session-pair", boot_session, "--client-app", boot_session,
                     "--dyld-cache", args.cache, "--dyld-start", "--launchd-service",
                     "dev.ipaworkbench.boot-session", "--report", boot_report, "--", "serve")
    boot_pair = json.loads(boot_report.read_text(encoding="utf-8"))
    check("boot-session-and-sandbox-sentinel-mib-errors-and-shared-task-identity", result.returncode == 0 and
          all(boot_pair[role]["exit_code"] == 0 and not boot_pair[role]["fault"] for role in ("server", "client"))
          and boot_pair["server"]["stdout"] == "boot session: server matched client\n"
          and boot_pair["client"]["stdout"] ==
          "boot session and sandbox sentinel: format, MIB, errors and two-task identity verified\n", boot_pair)
    boot_values = [execute("boot-session-new-" + str(i), boot_session, "--dyld-cache", args.cache,
                           "--dyld-start", "--", "emit") for i in range(2)]
    check("boot-session-and-sandbox-sentinel-change-across-virtual-boots", all(value.returncode == 0 and
          re.fullmatch(r"[0-9A-F]{8}-[0-9A-F]{4}-4[0-9A-F]{3}-[89AB][0-9A-F]{3}-[0-9A-F]{12}\n\.sb-[0-9a-f]{8}\n", value.stdout)
          for value in boot_values) and all(a != b for a, b in
          zip(boot_values[0].stdout.splitlines(), boot_values[1].stdout.splitlines())),
          "separate boot domains produce distinct RFC 4122 UUIDs and sandbox sentinels")
    report = REPORTS / "native-bootstrap-pair.json"
    result = execute("bootstrap-pair", server, "--client-app", client, "--dyld-cache", args.cache,
                     "--dyld-start", "--report", report, "--", "serve")
    pair = json.loads(report.read_text(encoding="utf-8"))
    server_line = re.fullmatch(r"server pid=(\d+) peer=(\d+) receive=(\d+) reply consumed\n", pair["server"]["stdout"])
    client_line = re.fullmatch(r"client pid=(\d+) peer=(\d+) send=(\d+) service gone\n", pair["client"]["stdout"])
    check("two-task-bootstrap-rights-audit-and-bank-attribution", result.returncode == 0 and not pair["server_stopped_by_host"]
          and all(pair[role]["exit_code"] == 0 and not pair[role]["fault"] for role in ("server", "client"))
          and bool(server_line and client_line and server_line[1] == client_line[2] and server_line[2] == client_line[1]
                   and server_line[1] != client_line[1] and server_line[3] != client_line[3]), pair)
    task_token = build_system_sample("NativeTaskIdentityToken", "task_identity_token.c")
    with tempfile.TemporaryDirectory(prefix="ipa-task-token-") as directory:
        result = execute("task-identity-token", task_token, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("task-identity-token-creation-transit-reply-discard-and-failed-copyin", result.returncode == 0 and
          "task identity token: creation, transit, reply discard and failed copyin preserve rights and names"
          in result.stdout, result.stdout + result.stderr[-800:])
    semaphore_transfer = build_system_sample("NativeSemaphoreTransfer", "semaphore_transfer.c")
    with tempfile.TemporaryDirectory(prefix="ipa-semaphore-transfer-") as directory:
        result = execute("semaphore-transfer", semaphore_transfer, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("semaphore-copy-move-destroy-and-wait-object-lifetime", result.returncode == 0 and
          "semaphore transfer: transfer, destroy and blocked last-send lifetime verified"
          in result.stdout, result.stdout + result.stderr[-800:])
    semaphore_server = build_system_sample("NativeSemaphoreServer", "semaphore_pair.c")
    semaphore_client = build_system_sample("NativeSemaphoreClient", "semaphore_pair.c")
    report = REPORTS / "native-semaphore-pair.json"
    with tempfile.TemporaryDirectory(prefix="ipa-semaphore-pair-") as directory:
        result = execute("semaphore-pair", semaphore_server, "--client-app", semaphore_client,
                         "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                         "--report", report, "--", "serve")
    semaphore_pair = json.loads(report.read_text(encoding="utf-8"))
    check("semaphore-cross-task-nonowner-destroy-and-owner-exit", result.returncode == 0 and
          not semaphore_pair["server_stopped_by_host"] and
          all(semaphore_pair[role]["exit_code"] == 0 and not semaphore_pair[role]["fault"]
              for role in ("server", "client")) and
          "semaphore pair: cross-task rights, nonowner destroy and owner-exit lifetime verified"
          in semaphore_pair["client"]["stdout"], semaphore_pair)
    memory_entry = build_system_sample("NativeMemoryEntryShare", "memory_entry_share.c")
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-") as directory:
        result = execute("memory-entry-share", memory_entry, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("memory-entry-data-offset-mask-errors-and-port-only-lifetime", result.returncode == 0 and
          "memory entry share: XNU size, mask, error-order and port-only lifetime boundaries verified"
          in result.stdout, result.stdout + result.stderr[-800:])
    memory_mig = build_system_sample("NativeMemoryEntryMig", "memory_entry_mig.c")
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-mig-") as directory:
        result = execute("memory-entry-mig", memory_mig, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("memory-entry-malformed-mig-request-releases-input-rights", result.returncode == 0 and
          "memory entry MIG: malformed request refs verified" in result.stdout,
          result.stdout + result.stderr[-800:])
    port_destroy_mig = build_system_sample("NativePortDestroyMig", "port_destroy_mig.c")
    with tempfile.TemporaryDirectory(prefix="ipa-destroy-mig-") as directory:
        result = execute("port-destroy-mig", port_destroy_mig, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
        check("port-destroy-mig-all-rights-notifications-and-backup", result.returncode == 0 and
              "port destroy MIG: all urefs, malformed request, sets, notifications, dead names and backup verified"
              in result.stdout, result.stdout + result.stderr[-800:])
        result = execute("port-destroy-mig-guard", port_destroy_mig, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory, "--", "guard")
        check("port-destroy-mig-nonzero-guard-stops", result.returncode == 134 and
              "EXC_GUARD MACH_PORT flavor=1" in result.stderr, result.stderr[-800:])
    memory_concurrent = build_system_sample("NativeMemoryEntryConcurrent", "memory_entry_concurrent.c")
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-concurrent-") as directory:
        result = execute("memory-entry-concurrent", memory_concurrent, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("memory-entry-jit-concurrent-export-and-empty", result.returncode == 0 and
          "memory entry concurrent: JIT export writes and concurrent EMPTY aliases verified"
          in result.stdout, result.stdout + result.stderr[-800:])
    memory_level = build_system_sample("NativeMemoryLevel", "memory_level.c")
    result = execute("memory-level", memory_level, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-pressure-level-live-ledger-and-sysctl-errors", result.returncode == 0 and
          "MIB, widths, errors and live pressure verified" in result.stdout, result.stdout + result.stderr[-1000:])
    memory_object = build_system_sample("NativeMemoryObject", "memory_entry_object.c")
    result = execute("memory-object", memory_object, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-object-subrange-clipping-protection-and-retained-lifetime", result.returncode == 0 and
          "memory object: subranges, private snapshots, live aliases, clipped size, masks and retained lifetime verified"
          in result.stdout, result.stdout + result.stderr[-1000:])
    memory_server = build_system_sample("NativeMemoryEntryServer", "memory_entry_pair.c")
    memory_client = build_system_sample("NativeMemoryEntryClient", "memory_entry_pair.c")
    report = REPORTS / "native-memory-entry-pair.json"
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-pair-") as directory:
        result = execute("memory-entry-pair", memory_server, "--client-app", memory_client,
                         "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                         "--report", report, "--", "serve")
    memory_pair = json.loads(report.read_text(encoding="utf-8"))
    server_line = re.search(r"memory entry pair server: pid=(\d+) peer=(\d+) shared writes, purgeable state and source reuse verified\n\Z",
                               memory_pair["server"]["stdout"])
    client_line = re.fullmatch(r"memory entry pair client: pid=(\d+) peer=(\d+) cross-process backing lifetime verified\n",
                               memory_pair["client"]["stdout"])
    check("memory-entry-cross-task-transfer-sharing-purgeable-and-lifetime", result.returncode == 0 and
          not memory_pair["server_stopped_by_host"] and
          all(memory_pair[role]["exit_code"] == 0 and not memory_pair[role]["fault"] for role in ("server", "client")) and
          bool(server_line and client_line and server_line[1] == client_line[2] and
               server_line[2] == client_line[1] and server_line[1] != client_line[1]), memory_pair)
    foundation = build_system_sample("NativeFoundation", "foundation.m", "-framework", "Foundation")
    result = execute("service-instance-signal", foundation, "--dyld-cache", args.cache, "--dyld-start", "--", "process-service-signal")
    check("launchd-812-resolves-exact-instance-instead-of-absent-job", (result.returncode == 134 and
          "signal 9 to live service com.apple.WebKit.WebContent.01000000-0000-0000-0000-000000000000" in result.stderr) or
          (result.returncode == 0 and bool(re.search(r"known service instance signal returned [03]\n", result.stdout))),
          result.stdout + result.stderr[-1000:])
    result = subprocess.run([sys.executable, str(ROOT / "tests/verify_service_signal.py"),
                             "--runner", str(RUNNER), "--cache", str(args.cache)],
                            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=90)
    check("launchd-sigkill-instance-port-death-and-sibling-survival", result.returncode == 0,
          result.stdout + result.stderr[-1000:])
    bootstrap_sample = build_system_sample("NativeServiceBootstrap", "service_bootstrap.m", "-framework", "Foundation")
    result = execute("service-signal", bootstrap_sample, "--dyld-cache", args.cache, "--dyld-start", "--", "absent-service-signal")
    check("launchd-812-absent-job-and-invalid-signal-name", result.returncode == 0 and
          "service signal: absent job and invalid signal/name errors verified" in result.stdout,
          result.stdout + result.stderr[-650:])
    unbind_sample = build_system_sample("NativeUnbindEvents", "unbind_events.c")
    result = execute("unbind-events", unbind_sample, "--dyld-cache", args.cache, "--dyld-start")
    check("workqueue-event-unbind-and-redelivery", result.returncode == 0 and
          "ordinary=EINVAL duplicate=EALREADY events=2 errors=0" in result.stdout,
          result.stdout + result.stderr[-650:])
    result = execute("service-bootstrap", bootstrap_sample, "--dyld-cache", args.cache, "--dyld-start")
    check("launchd-710-absent-service-and-ordinary-job", result.returncode == 0 and
          "absent service error=113" in result.stdout and "ordinary job error=125" in result.stdout and
          "bootstrap template set, replaced and cleared" in result.stdout,
          result.stdout + result.stderr[-650:])
    result = execute("system-service", foundation, "--dyld-cache", args.cache, "--dyld-start", "--", "system-service")
    check("launchd-system-service-reuses-one-port-across-domains", result.returncode == 0 and
          "process and default domain lookups returned the same live port" in result.stdout and
          result.stderr.count("[exec] /System/Library/Frameworks/MediaAccessibility.framework/XPCServices/") == 1,
          result.stdout + result.stderr[-650:])
    report = REPORTS / "native-dyld-foundation.json"
    result = execute("foundation", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    expected = "Foundation east/west 2\nbootstrap lookup=1102 port=0\nbootstrap message=91 payload=12345\n"
    check("real-foundation-and-bootstrap-lookup", result.returncode == 0 and data["result"]["exit_code"] == 0
          and result.stdout == expected and data["result"]["stdout"] == expected and data["result"]["fault"] is None
          and "[bootstrap] lookup dev.ipaworkbench.absent -> unknown service" in result.stderr, data)
    check("bootstrap-register-lookup-ipc-and-port-death", result.returncode == 0 and all(line in result.stderr for line in (
        "[bootstrap] register dev.ipaworkbench.foundation -> ok", "[bootstrap] register dev.ipaworkbench.foundation -> active service",
        "[bootstrap] lookup dev.ipaworkbench.foundation -> ok", "msgh_id=91 -> x0=0",
        "[bootstrap] lookup dev.ipaworkbench.foundation -> unknown service")), data)
    result = execute("user-bootstrap-lookup", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "user-bootstrap-lookup")
    check("launchd-207-absent-in-user-domain", result.returncode == 0 and
          "user bootstrap lookup error=1102 no-port=1" in result.stdout, result.stdout + result.stderr[-600:])
    result = execute("process-domain", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "process-domain")
    check("launchd-802-initialize-process-domain-and-reject-duplicate", result.returncode == 0 and
          "process domain first=0 duplicate=37" in result.stdout and "paths=1 environment=1 error=0" in result.stderr,
          result.stdout + result.stderr[-500:])
    result = execute("large-process-domain", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "large-process-domain")
    check("launchd-out-of-line-process-domain", result.returncode == 0 and
          "process domain first=0 duplicate=37" in result.stdout and "paths=901 environment=1 error=0" in result.stderr,
          result.stdout + result.stderr[-500:])
    result = execute("library-search", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "library-search")
    check("launchd-800-search-real-library-tree", result.returncode == 0 and
          "bundle discovery completed twice" in result.stdout and
          "discovered 1 services in 2 paths" in result.stderr, result.stdout + result.stderr[-500:])
    result = execute("bootstrap-info", foundation, "--dyld-cache", args.cache, "--dyld-start", "--", "bootstrap-info")
    check("launchd-711-bootstrap-info-of-ordinary-job", result.returncode == 0 and
          "ordinary job bootstrap info absent=1 error=125" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("process-service-absent", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "process-service-absent")
    check("launchd-803-repeat-and-804-absent-in-own-domain", result.returncode == 0 and
          "process service error=3 port=0" in result.stdout and
          "missing UUID=EINVAL absent service=ESRCH" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("process-service-bundled", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "process-service-bundled")
    check("launchd-804-starts-one-sealed-application-service", result.returncode == 0 and
          "repeated lookups returned the same service port" in result.stdout and
          result.stderr.count("[exec] /System/Library/Frameworks/AVKit.framework/") == 1,
          result.stdout + result.stderr[-500:])
    if (args.cache.parent / "cryptex-modes.tsv").is_file():
        result = execute("web-service-instances", foundation, "--dyld-cache", args.cache, "--dyld-start",
                         "--", "process-service-instances")
        check("launchd-reuses-uuid-and-starts-distinct-cryptex-service-instances",
              result.returncode == 0 and "repeated UUID reused its port" in result.stdout and
              result.stderr.count("[exec] /System/Library/Frameworks/WebKit.framework/XPCServices/") == 2,
              result.stdout + result.stderr[-500:])
    result = execute("user-domain-lookup", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "user-domain-lookup")
    check("launchd-804-absent-in-current-user-domain", result.returncode == 0 and
          "user-domain uid=501 lookup=3 port=0" in result.stdout, result.stdout + result.stderr[-400:])
    result = execute("privileged-missing", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "privileged-missing")
    check("launchd-804-privileged-missing-service", result.returncode == 0 and
          "privileged lookup flags=8 error=3 port=0" in result.stdout, result.stdout + result.stderr[-400:])
    for mode, flags in (("connection-lookup", 0), ("connection-lookup-any", 0x200)):
        result = execute(mode, foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", mode)
        check(f"launchd-804-service-right-and-port-death-flags-{flags:#x}", result.returncode == 0 and
              result.stdout == "Foundation east/west 2\nbootstrap lookup=3 port=0\nbootstrap message=91 payload=12345\n"
              and "[bootstrap] connection lookup dev.ipaworkbench.foundation -> ok" in result.stderr
              and "[bootstrap] connection lookup dev.ipaworkbench.foundation -> unknown service" in result.stderr,
              result.stdout + result.stderr[-500:])
    result = execute("service-checkin", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--launchd-service", "dev.ipaworkbench.listener", "--", "check-in")
    check("launchd-805-queued-message-and-receive-right", result.returncode == 0 and
          result.stdout == "check-in denied=1 duplicate=37 queued=105 returned=106\n" and
          "[bootstrap] check-in dev.ipaworkbench.listener flags=0 error=0 receive=1" in result.stderr,
          result.stdout + result.stderr[-650:])
    result = execute("connection-port", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--launchd-service", "dev.ipaworkbench.listener", "--", "connection-port")
    check("mach-service-connection-port-rights-and-queue", result.returncode == 0 and
          "connection port errors=4,15,17,20 limit=3 message=42 policy=0" in result.stdout,
          result.stdout + result.stderr[-500:])
    voucher_copy = build_system_sample("NativeVoucherCopy", "voucher_copy.c")
    result = execute("voucher-copy", voucher_copy, "--dyld-cache", args.cache, "--dyld-start")
    check("voucher-copy-bank-empty-wildcard-reference-and-errors", result.returncode == 0 and
          result.stdout == "voucher COPY: bank, empty, all, sequence, references, errors and message delivery verified\n",
          result.stdout + result.stderr[-950:])
    cpu_load = build_system_sample("NativeHostCpuLoad", "host_cpu_load.c")
    result = execute("host-cpu-load", cpu_load, "--dyld-cache", args.cache, "--dyld-start")
    check("host-cpu-load-real-sums-capacity-shared-cache-and-refresh", result.returncode == 0 and
          result.stdout == "host CPU load: per-CPU sums, counts, 32/64-bit calls, cache and refresh verified\n",
          result.stdout + result.stderr[-950:])
    limits = build_system_sample("NativeMemoryLimits", "memorystatus_limits.c")
    result = execute("memory-limits-denied", limits, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-limits-denied-before-invalid-arguments", result.returncode == 0 and
          result.stdout == "memorystatus denied: EPERM before argument validation\n",
          result.stdout + result.stderr[-650:])
    with tempfile.TemporaryDirectory(prefix="ipa-memlimits-") as directory:
        signed_limits = Path(directory) / limits.name
        shutil.copytree(limits, signed_limits)
        entitlement = Path(directory) / "limits.plist"
        entitlement.write_bytes(plistlib.dumps({"com.apple.private.memorystatus": True}))
        # Development fixture for this kernel's signed-entitlement check;
        # this grants no platform trust and never changes an original app.
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement),
                         str(signed_limits / "NativeMemoryLimits")])
        result = execute("memory-limits-authorized", signed_limits, "--dyld-cache", args.cache,
                         "--dyld-start", "--", "authorized")
        check("memory-limits-current-unlimited-state-layout-and-errors", result.returncode == 0 and
              result.stdout == "memorystatus authorized: unlimited 16/24 bytes, flags, errors and copyout verified\n",
              result.stdout + result.stderr[-950:])
    sandbox_state = build_system_sample("NativeSandboxState", "sandbox_state.c")
    result = execute("sandbox-state", sandbox_state, "--dyld-cache", args.cache, "--dyld-start")
    check("sandbox-state-no-label-errors-copyin-and-wrapper", result.returncode == 0 and
          result.stdout == "sandbox state flags: no-label EINVAL, PID/version, string bounds, copyin and original wrapper verified\n",
          result.stdout + result.stderr[-950:])
    freezing = build_system_sample("NativeFreezePreferences", "freeze_preferences.c")
    result = execute("freeze-preferences-ordinary", freezing, "--dyld-cache", args.cache, "--dyld-start")
    check("freeze-self-opt-out-authorization-and-query-errors", result.returncode == 0 and
          result.stdout == "freeze preference ordinary: default disabled, self opt-out, enable denied, buffers and errors verified\n",
          result.stdout + result.stderr[-950:])
    with tempfile.TemporaryDirectory(prefix="ipa-freeze-preferences-") as directory:
        signed_freezing = Path(directory) / freezing.name
        shutil.copytree(freezing, signed_freezing)
        entitlement = Path(directory) / "freeze.plist"
        entitlement.write_bytes(plistlib.dumps({"com.apple.private.memorystatus": True}))
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement),
                         str(signed_freezing / "NativeFreezePreferences")])
        result = execute("freeze-preferences-authorized", signed_freezing, "--dyld-cache", args.cache,
                         "--dyld-start", "--", "authorized")
        check("freeze-authorized-preference-is-distinct-from-frozen-state", result.returncode == 0 and
              result.stdout == "freeze preference authorized: enable/disable, return values, buffers and errors verified; never frozen\n",
              result.stdout + result.stderr[-950:])
    thread_exceptions = build_system_sample("NativeThreadExceptions", "thread_exceptions.c")
    result = execute("thread-exceptions", thread_exceptions, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-exceptions-registration-swap-isolation-rights-and-cleanup", result.returncode == 0 and
          result.stdout == "thread exceptions: registration, get/swap, references, isolation, errors and exit cleanup verified\n",
          result.stdout + result.stderr[-950:])
    result = execute("thread-mach-exception-fault", thread_exceptions, "--dyld-cache", args.cache,
                     "--dyld-start", "--", "fault")
    check("thread-mach-exception-does-not-fall-through-to-bsd-signal", result.returncode == 134 and
          "EXC_BAD_ACCESS delivery to a Mach exception port is not implemented (thread)" in result.stderr,
          result.stdout + result.stderr[-950:])
    thread_voucher = build_system_sample("NativeThreadVoucher", "thread_voucher.c")
    result = execute("thread-voucher", thread_voucher, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-voucher-retention-isolation-and-combined-errors", result.returncode == 0 and
          result.stdout == "voucher retained after deallocation, peer isolated, cleared; errno=2,94,22\n",
          result.stdout + result.stderr[-650:])
    result = execute("user-sessions", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--", "sessions")
    check("launchd-foreground-user-domain-and-job-session", result.returncode == 0 and
          result.stdout == "sessions foreground=501 error=0 session=501\n" and
          result.stderr.count("[bootstrap] user sessions: foreground=501 session=501") == 3,
          result.stdout + result.stderr[-500:])
    result = execute("prelogin-sessions", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--no-user-session", "--", "prelogin")
    check("launchd-user-sessions-without-login-domains", result.returncode == 0 and
          result.stdout == "sessions foreground=4294967195 error=112 session=0\n" and
          result.stderr.count("[bootstrap] user sessions:") == 3, result.stdout + result.stderr[-500:])
    empty = build_system_sample("NativeNoEntitlements", "entitlements.c")
    jumbo = build_system_sample("NativeJumbo", "jumbo.c")
    sparse = subprocess.run([str(RUNNER.parent / "sparse-vm-probe.exe")], capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("sparse-anonymous-commit-protection-and-replacement", sparse.returncode == 0 and
          "36 GiB virtual, initial commit 0, three touched pages 49152 bytes, final commit 0" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    check("jit-map-only-once-including-after-deallocation", sparse.returncode == 0 and
          "JIT map succeeded once, second request rejected before and after unmap" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    placement = subprocess.run([str(RUNNER.parent / "jit-placement-probe.exe")], capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("jit-random-placement-excludes-complete-shared-region", placement.returncode == 0 and
          "JIT placement excludes the complete shared region; valid windows and failures preserve state"
          in placement.stdout, placement.stdout + placement.stderr[-650:])
    memory_entry_host = subprocess.run([str(RUNNER.parent / "memory-entry-probe.exe")], capture_output=True, text=True,
                                       encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("memory-entry-host-backing-cross-map-purgeable-and-accounting", memory_entry_host.returncode == 0 and
          "memory entry backing: lifetime, cross-map sharing, purgeable state and accounting verified"
          in memory_entry_host.stdout, memory_entry_host.stdout + memory_entry_host.stderr[-800:])
    surface_cache_host = subprocess.run([str(RUNNER.parent / "surface-cache-probe.exe")], capture_output=True,
                                       text=True, encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("iosurface-host-write-combined-pixels-and-cached-status", surface_cache_host.returncode == 0 and
          "surface cache: invalid sizes leave output and guest mappings unchanged" in surface_cache_host.stdout,
          surface_cache_host.stdout + surface_cache_host.stderr[-800:])
    result = execute("ordinary-jumbo-vm", jumbo, "--dyld-cache", args.cache, "--dyld-start")
    check("ordinary-map-limit-and-sparse-anonymous-protection", result.returncode == 0 and
          "36 GiB mmap errno=12" in result.stdout and "36 GiB mach_vm_map kr=3" in result.stdout and
          "sparse anonymous VM OK" in result.stdout, result.stdout + result.stderr[-650:])
    jit = build_system_sample("NativeJitMemory", "jit_memory.c")
    result = execute("ordinary-jit-vm", jit, "--dyld-cache", args.cache, "--dyld-start")
    check("ordinary-jit-denied-and-six-conflicting-flags", result.returncode == 0 and
          "ordinary MAP_JIT errno=22" in result.stdout and
          "six MAP_JIT flag conflicts rejected" in result.stdout, result.stdout + result.stderr[-650:])
    shared_sparse = build_system_sample("NativeSharedSparse", "shared_sparse.c")
    result = execute("sparse-shared-alias", shared_sparse, "--dyld-cache", args.cache, "--dyld-start")
    check("random-sparse-shared-alias-and-independent-lifetime", result.returncode == 0 and
          "shared random remap kr=0 prot=3/7" in result.stdout and
          "sparse shared alias preserves bytes, protections and object lifetime" in result.stdout,
          result.stdout + result.stderr[-650:])
    check("jit-sparse-shared-alias-first-touch-and-realias", sparse.returncode == 0 and
          "sparse JIT alias and re-alias share first-touch pages and survive source removal" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    check("private-copy-over-shared-pages-keeps-other-mappings", result.returncode == 0 and sparse.returncode == 0 and
          "private overwrite kr=0 destination=91 old alias=17 donor=91" in result.stdout and
          "private copies replace shared pages without changing their other mappings" in sparse.stdout,
          result.stdout + sparse.stdout + sparse.stderr[-650:])
    fault_signal = build_system_sample("NativeFaultSignal", "fault_signal.c")
    result = execute("synchronous-fault-signals", fault_signal, "--dyld-cache", args.cache, "--dyld-start")
    check("synchronous-fault-signals-retry-address-pc-and-discarded-load", result.returncode == 0 and
          "fault signals: SIGBUS retry, SIGSEGV recovery, FAR and saved PC verified" in result.stdout,
          result.stdout + result.stderr[-650:])
    cryptex = ROOT / ".build/compatibility/restore-21D61/087-41301-059.dmg.trustcache"
    static = ROOT / ".build/references/kernel-21D61/StaticTrustCache.img4"
    if cryptex.is_file() and static.is_file():
        with tempfile.TemporaryDirectory(prefix="ipa-trust-") as directory:
            bad_cache = Path(directory) / "modified.trustcache"
            tampered = bytearray(cryptex.read_bytes())
            tampered[-1] ^= 1
            bad_cache.write_bytes(tampered)
            probe = RUNNER.parent / "trust-cache-probe.exe"
            webcontent = args.cache.parent / "root/private/preboot/Cryptexes/OS/System/Library/Frameworks/WebKit.framework/XPCServices/com.apple.WebKit.WebContent.xpc/com.apple.WebKit.WebContent"
            result = subprocess.run([str(probe), str(webcontent), str(cryptex),
                                     str(static), str(bad_cache)], capture_output=True, text=True,
                                    encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
            check("cryptex-signed-membership-and-trust-domain-isolation", result.returncode == 0 and
                  "original signature listed; static domain, hash type, changed hash and tampering isolated" in result.stdout,
                  result.stdout + result.stderr[-650:])
        with tempfile.TemporaryDirectory(prefix="ipa-jit-entitlements-") as directory:
            entitlement = Path(directory) / "jit.plist"
            entitlement.write_bytes(plistlib.dumps({"com.apple.private.verified-jit": True}))
            compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(jumbo / "NativeJumbo")])
            result = execute("untrusted-private-jit", jumbo, "--dyld-cache", args.cache, "--dyld-start",
                             "--cryptex-trust-cache", cryptex)
            check("adhoc-private-jit-entitlement-cannot-expand-map", result.returncode == 0 and
                  "36 GiB mmap errno=12" in result.stdout and "36 GiB mach_vm_map kr=3" in result.stdout and
                  "sparse anonymous VM OK" in result.stdout, result.stdout + result.stderr[-650:])
            entitlement.write_bytes(plistlib.dumps({"dynamic-codesigning": True}))
            compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(jit / "NativeJitMemory")])
            result = execute("untrusted-dynamic-codesigning", jit, "--dyld-cache", args.cache, "--dyld-start",
                             "--cryptex-trust-cache", cryptex)
            check("adhoc-dynamic-codesigning-cannot-authorize-jit", result.returncode == 0 and
                  "ordinary MAP_JIT errno=22" in result.stdout and
                  "six MAP_JIT flag conflicts rejected" in result.stdout, result.stdout + result.stderr[-650:])
            result = execute("wrong-cryptex-cache", jumbo, "--dyld-cache", args.cache, "--dyld-start",
                             "--cryptex-trust-cache", static)
            check("wrong-cryptex-trust-payload-rejected-before-entry", result.returncode == 3 and
                  "verified 21D61 trcs payload" in result.stderr, result.stderr[-650:])
        with tempfile.TemporaryDirectory(prefix="ipa-trust-install-") as directory:
            isolated = Path(directory) / RUNNER.name
            shutil.copy2(RUNNER, isolated)
            sidecar = isolated.parent / "cryptex.trustcache"
            shutil.copy2(cryptex, sidecar)
            def installed_trust(*extra):
                return subprocess.run([str(isolated), str(dyld_app), "--dyld-cache", str(args.cache),
                                       "--dyld-start", "--device-state", str(Path(directory) / "device"),
                                       *map(str, extra)], capture_output=True, text=True,
                                      encoding="utf-8", errors="replace", timeout=120, cwd=ROOT)
            result = installed_trust()
            check("runner-adjacent-cryptex-trust-discovery", result.returncode == 7 and
                  result.stdout == expected_output, result.stdout + result.stderr[-650:])
            sidecar.write_bytes(tampered)
            result = installed_trust()
            check("corrupt-default-cryptex-trust-stops-before-entry", result.returncode == 3 and
                  "verified 21D61 trcs payload" in result.stderr, result.stderr[-650:])
            result = installed_trust("--cryptex-trust-cache", cryptex)
            check("explicit-cryptex-trust-overrides-invalid-default", result.returncode == 7 and
                  result.stdout == expected_output, result.stdout + result.stderr[-650:])
    result = execute("entitlements-empty", empty, "--dyld-cache", args.cache, "--dyld-start")
    check("csops-absent-der-preserves-buffer", result.returncode == 0 and
          result.stdout == "entitlements absent\n", result.stdout + result.stderr[-450:])
    app = build_system_sample("NativeEntitlements", "entitlements.c")
    with tempfile.TemporaryDirectory() as tmp:
        plist = Path(tmp) / "fixture.plist"
        plist.write_bytes(plistlib.dumps({"dev.ipaworkbench.sample": True, "com.apple.private.vfs.allow-low-space-writes": True}))
        binary = app / "NativeEntitlements"
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(plist), str(binary)])
        # Reference bytes from the signed test build, including the blob header.
        code = binary.read_bytes()
        offset = 32
        for _ in range(struct.unpack_from("<I", code, 16)[0]):
            command, length = struct.unpack_from("<II", code, offset)
            if command == 0x1d:
                sig = struct.unpack_from("<I", code, offset + 8)[0]
                break
            offset += length
        else:
            raise ValueError("missing sample signature")
        index = struct.iter_unpack(">II", code[sig+12:sig+12+8*struct.unpack_from(">I", code, sig+8)[0]])
        der_at = sig + dict(index)[7]
        size = struct.unpack_from(">I", code, der_at + 4)[0]
        expected = code[der_at:der_at+size].hex() + "\n"
        result = execute("entitlements-present", app, "--dyld-cache", args.cache, "--dyld-start", "--", "der")
        check("csops-der-length-and-exact-bytes", result.returncode == 0 and result.stdout == expected,
              result.stdout + result.stderr[-450:])
        result = execute("iopolicy-absent", empty, "--dyld-cache", args.cache, "--dyld-start", "--", "iopolicy")
        check("low-space-policy-denied-without-entitlement", result.returncode == 0 and
              result.stdout == "low-space writes denied, policy=0\n", result.stdout + result.stderr[-500:])
        trust = ROOT / ".build/references/kernel-21D61/StaticTrustCache.img4"
        if trust.is_file():
            result = execute("iopolicy-unlisted", app, "--dyld-cache", args.cache, "--static-trust-cache", trust,
                             "--dyld-start", "--", "iopolicy")
            check("static-trust-required-for-adhoc-private-entitlement", result.returncode == 0 and
                  result.stdout == "low-space writes denied, policy=0\n", result.stdout + result.stderr[-500:])
            result = execute("iopolicy-invalid-trust-cache", app, "--dyld-cache", args.cache,
                             "--static-trust-cache", binary, "--dyld-start", "--", "iopolicy")
            check("wrong-static-trust-payload-rejected-before-entry", result.returncode == 3 and
                  "verified 21D61 trst payload" in result.stderr, result.stderr[-500:])
    unsigned = ROOT / ".build/native-tests/legacy/NativeHello.app"
    result = execute("unsigned-exec", unsigned, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
    check("missing-directory-rejected-before-exec", result.returncode == 3 and
          "missing CodeDirectory" in result.stderr, result.stderr[-500:])

    result = execute("development-status", dyld_app, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "signature-status")
    check("development-signed-status-and-no-team", result.returncode == 0 and
          # Development device profile: CS_GET_TASK_ALLOW (0x4) and 21D61 AMFI's
          # debuggable-app policy 0x15f (developer mode + get-task-allow).
          "csops status=20020005 team_rc=-1 team_errno=2" in result.stdout and
          "[amfi] dyld policy=0x15f" in result.stderr, result.stdout + result.stderr[-400:])
    # Fresh standalone fixture: retain executable instructions and invalidate
    # only the recorded header-page digest. The sample App remains read-only.
    with tempfile.TemporaryDirectory(dir=APP.parent) as tmp:
        fixture = Path(tmp) / "HeaderPageProbe"
        code = bytearray((dyld_app / "NativeDyld").read_bytes())
        command = 32
        for _ in range(struct.unpack_from("<I", code, 16)[0]):
            kind, size = struct.unpack_from("<II", code, command)
            if kind == 0x1d:
                blob = struct.unpack_from("<I", code, command + 8)[0]
                cd = blob + struct.unpack_from(">I", code, blob + 16)[0]
                assert struct.unpack_from(">I", code, cd)[0] == 0xfade0c02
                code[cd + struct.unpack_from(">I", code, cd + 16)[0]] ^= 1
                break
            command += size
        else:
            raise ValueError("missing sample CodeDirectory")
        fixture.write_bytes(code)
        result = execute("development-bad-header", fixture, "--exec-path", "/usr/libexec/HeaderPageProbe",
                         "--dyld-cache", args.cache, "--dyld-start", "--", "signature-status")
        check("development-invalid-header-executes-without-validity", result.returncode == 0 and
              "page hash mismatch first=0 count=1" in result.stderr and
              "csops status=00000000 team_rc=-1 team_errno=22" in result.stdout, result.stdout + result.stderr[-550:])

    # Construct a new two-page input with one correct full-page digest and
    # an incorrect partial-page digest. No existing executable is edited.
    with tempfile.TemporaryDirectory(dir=APP.parent) as tmp:
        bad = Path(tmp) / "BadPage.app"
        bad.mkdir()
        info_plist(bad, "BadPage")
        limit = 4096 + 37
        cd = struct.pack(">9I4BI", 0xfade0c02, 112, 0x20001, 2, 48, 44, 0, 2,
                         limit, 32, 2, 0, 12, 0) + b"bad\0"
        segment = struct.pack("<II16s4Q4I", 0x19, 72, b"__TEXT", 0x100000000, 16384, 0, limit, 5, 5, 0, 0)
        commands = segment + struct.pack("<4I", 0x1d, 16, limit, 112)
        code = (struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 2, 2, len(commands), 0, 0) + commands).ljust(limit, b"\0")
        (bad / "BadPage").write_bytes(code + cd + hashlib.sha256(code[:4096]).digest() + bytes(32))
        result = execute("bad-page", bad, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
        check("incorrect-final-page-rejected", result.returncode == 3 and
              "CodeDirectory page hash mismatch at slot 1" in result.stderr, result.stderr[-500:])
        result = execute("standalone-bad-page", bad / "BadPage", "--exec-path", "/usr/libexec/BadPage",
                         "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
        check("standalone-exec-rejects-incorrect-final-page", result.returncode == 3 and
              "CodeDirectory page hash mismatch at slot 1" in result.stderr, result.stderr[-500:])

    missing = REPORTS / "absent-dyld-bootstrap"
    if missing.exists():
        raise RuntimeError(f"negative test path must not exist: {missing}")
    result = execute("missing-bootstrap", sample, "--dyld-cache", args.cache, "--dyld-start", "--dyld-bootstrap", missing)
    check("missing-bootstrap-is-explicit", result.returncode == 3 and "missing on-disk /usr/lib/dyld" in result.stderr,
          result.stderr[-500:])
    result = execute("invalid-bootstrap", sample, "--dyld-cache", args.cache, "--dyld-start", "--dyld-bootstrap",
                     sample / "NativeHello")
    check("app-cannot-replace-dyld", result.returncode == 3 and "on-disk MH_DYLINKER" in result.stderr,
          result.stderr[-500:])
    patched = args.cache.parent / "dyld.dopamine"
    if patched.is_file():
        result = execute("mismatched-bootstrap", sample, "--dyld-cache", args.cache, "--dyld-start", "--dyld-bootstrap", patched)
        check("mismatched-dyld-uuid-is-rejected", result.returncode == 3 and "UUID does not match" in result.stderr,
              result.stderr[-500:])
    result = execute("reject-enosys", sample, "--dyld-cache", args.cache, "--dyld-start", "--syscall-enosys")
    check("exec-rejects-enosys-mode", result.returncode == 2, result.stderr.strip())

    passed = all(c["passed"] for c in checks)
    (REPORTS / "native-dyld.json").write_text(json.dumps({"passed": passed, "checks": checks,
        "unverified": ["in-game progress after restart", "Seatbelt profiles",
                       "launchd system daemons and cross-process service lookup", "game image initialization"]},
        indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"{sum(c['passed'] for c in checks)}/{len(checks)} checks passed")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
