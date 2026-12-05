"""Meaningful integration checks against the original Theos-built IPA files."""
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import threading
import time

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM

from runtime.engine import Runtime
from runtime.watchdog import MONITOR


def click(runtime, title):
    for view in runtime.scene()["views"]:
        if view["text"] == title and "action" in view:
            runtime.activate(view["address"])
            return
    raise AssertionError("Missing guest button " + title)


def visible_text(runtime):
    return [view["text"] for view in runtime.scene()["views"]]


def run_checks(apps):
    apps = Path(apps)
    output = []
    network_events = []

    def deny_network(event, args):
        if event in ("socket.connect", "socket.getaddrinfo", "socket.gethostbyname", "socket.sendto"):
            network_events.append(event)
            raise RuntimeError("Network use is forbidden in the offline runtime checks")

    sys.addaudithook(deny_network)
    with tempfile.TemporaryDirectory() as storage:
        counter_path = apps / "ProbeCounter.ipa"
        counter = Runtime(counter_path, storage)
        vectors = [(0, 0, 0), (2, 5, 11), (5, 2, 17), (-3, 1, -8),
                   (4294967296, 7, 12884901895), (9223372036854775807, 1, 9223372036854775806)]
        for a, b, expected in vectors:
            actual = counter.call(counter.image.symbols["_ProbeArithmetic"], (a, b))
            assert actual == expected, (a, b, actual, expected)
        counter.start()
        assert "0" in visible_text(counter)
        click(counter, "+ 1")
        click(counter, "+ 1")
        click(counter, "− 1")
        assert "1" in visible_text(counter)
        click(counter, "Save value")
        restored = Runtime(counter_path, storage)
        restored.start()
        assert "1" in visible_text(restored), "NSUserDefaults did not persist"
        click(restored, "Reset")
        assert "0" in visible_text(restored)
        output.append({"check": "counter, 6 arithmetic vectors, guest callbacks, persisted value", "passed": True,
                       "sha256": hashlib.sha256(counter_path.read_bytes()).hexdigest(), "report": counter.report()})
        entry = counter.image.symbols["_ProbeArithmetic"]
        disassembler = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
        output[0]["arithmetic_disassembly"] = [
            f"0x{ins.address:x}: {ins.mnemonic} {ins.op_str}"
            for ins in disassembler.disasm(bytes(counter.uc.mem_read(entry, 16)), entry)
        ]

        colors = Runtime(apps / "ProbeColors.ipa", storage)
        colors.start()
        initial = colors.scene()["background"]
        for color in ("Green", "Purple", "Blue"):
            click(colors, "Change color")
            assert color in visible_text(colors)
        assert colors.scene()["background"] == initial
        output.append({"check": "three color changes from guest callbacks", "passed": True, "report": colors.report()})

        math = Runtime(apps / "ProbeMath.ipa", storage)
        math.start()
        assert "3 × 0 + 7 = 7" in visible_text(math)
        click(math, "+ 1")
        assert "3 × 1 + 7 = 10" in visible_text(math)
        click(math, "− 1")
        click(math, "− 1")
        assert "3 × -1 + 7 = 4" in visible_text(math)
        output.append({"check": "arithmetic UI including negative input", "passed": True, "report": math.report()})

        failed = False
        try:
            math.call(0x12340000)
        except Exception:
            failed = True
        assert failed, "Unmapped entry unexpectedly succeeded"
        output.append({"check": "unmapped entry explicitly fails", "passed": True})
        failed = False
        try:
            math.call(math.resolve_import("_UnimplementedProbe"))
        except Exception as exc:
            failed = "_UnimplementedProbe" in str(exc)
        assert failed, "Unknown import did not fail with the missing function name"
        output.append({"check": "unknown import explicitly fails", "passed": True})

        for name in ("ProbeCounter.ipa", "ProbeColors.ipa", "ProbeMath.ipa"):
            fast, trace = Runtime(apps / name), Runtime(apps / name, trace=True)
            for runtime in (fast, trace):
                runtime.start()
                title = "Change color" if "Colors" in name else "+ 1"
                click(runtime, title)
            assert fast.scene() == trace.scene(), name
            assert fast.report()["guest_methods"] == trace.report()["guest_methods"]
            assert fast.report()["imports"] == trace.report()["imports"]
            assert fast.report()["instructions"] is None and trace.instructions > 0
        output.append({"check": "fast and instruction-trace modes agree for all three apps", "passed": True})

        stuck = Runtime(counter_path)
        address = 0x7500000000
        stuck.uc.mem_map(address, 4096)
        stuck.uc.mem_write(address, b"\x00\x00\x00\x14")  # b .
        started = time.monotonic()
        try:
            stuck.call(address)
            raise AssertionError("Infinite guest loop unexpectedly returned")
        except RuntimeError as exc:
            assert "时间/指令上限" in str(exc), str(exc)
        elapsed = time.monotonic() - started
        assert 2.5 < elapsed < 8, elapsed
        assert stuck.report()["failure"]
        # A cancelled or fired watchdog must never interrupt a later call.
        assert stuck.call(stuck.image.symbols["_ProbeArithmetic"], (2, 5)) == 11
        output.append({"check": "infinite loop times out and the next guest call succeeds", "passed": True,
                       "seconds": elapsed})
        for index in range(1000):
            assert stuck.call(stuck.image.symbols["_ProbeArithmetic"], (index, 7)) == index * 3 + 7
        assert not MONITOR.active
        assert len([thread for thread in threading.enumerate() if thread.name == "IPA deadline monitor"]) == 1
        stuck.close()
        assert not MONITOR.active
        output.append({"check": "1000 small guest calls retain one sleeping monitor and leave no active deadline", "passed": True})

        # Exercise independent Unicorn CPUs concurrently with short monitor
        # deadlines, so one cancellation cannot stop or release another CPU.
        ready = threading.Barrier(3)
        monitor_results, monitor_errors = [], []

        def monitored_loop(seconds):
            from unicorn import UC_ARCH_ARM64, UC_MODE_ARM, Uc
            cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            address = 0x100000
            cpu.mem_map(address, 4096)
            cpu.mem_write(address, b"\x00\x00\x00\x14")
            ready.wait()
            started = time.monotonic()
            deadline = MONITOR.arm(cpu, seconds)
            try:
                cpu.emu_start(address, address + 4)
            except Exception as exc:
                monitor_errors.append(str(exc))
            finally:
                fired = MONITOR.disarm(deadline)
            monitor_results.append((seconds, time.monotonic() - started, fired, deadline.cpu))

        threads = [threading.Thread(target=monitored_loop, args=(seconds,), daemon=True) for seconds in (0.04, 0.09)]
        for thread in threads:
            thread.start()
        ready.wait()
        for thread in threads:
            thread.join(3)
        assert not any(thread.is_alive() for thread in threads), "Concurrent monitor did not stop both CPUs"
        assert not monitor_errors and len(monitor_results) == 2, monitor_errors
        assert all(fired and cpu is None and seconds * 0.5 <= elapsed < 1 for seconds, elapsed, fired, cpu in monitor_results), monitor_results
        assert not MONITOR.active
        output.append({"check": "shared monitor independently expires two concurrently executing guest CPUs", "passed": True,
                       "deadlines": [{"requested": seconds, "elapsed": elapsed} for seconds, elapsed, _, _ in monitor_results]})
    assert not network_events, network_events
    return {"passed": True, "checks": output, "phone_used": False,
            "runtime_network_requests": len(network_events),
            "network_note": "测试拒绝 Python socket/DNS 访问；没有关闭操作系统网络适配器"}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    report = project / ".build" / "reports" / "runtime.json"
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "integration checks; saved .build/reports/runtime.json")
