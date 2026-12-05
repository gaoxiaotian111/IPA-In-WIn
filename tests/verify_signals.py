"""Real ARM64 signal handlers and Darwin sigaction ABI without host signals."""
import json
from pathlib import Path
import struct
from unittest.mock import patch

from runtime.engine import Runtime, RuntimeFailure


LAYOUT = ("action_size", "handler_offset", "mask_offset", "flags_offset", "set_size",
          "SIGPIPE", "SIGKILL", "SIGSTOP", "SIGUSR1", "SIGUSR2", "SIG_BLOCK", "SIG_UNBLOCK", "SIG_SETMASK",
          "SA_RESTART", "SA_RESETHAND", "SA_NODEFER", "SA_SIGINFO", "SA_ONSTACK", "EINVAL", "EFAULT", "ESRCH", "ENOTSUP",
          "SIG_DFL", "SIG_IGN", "SIG_ERR")


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    checks = []
    runtimes = []
    with patch("os.kill", side_effect=AssertionError("Guest signals must never target Windows")), \
            patch("signal.signal", side_effect=AssertionError("Guest signals must not modify host dispositions")):
        runtime = Runtime(path)
        runtimes.append(runtime)
        runtime.start()

        def invoke(name, *args):
            function = runtime.loader.export(runtime.loader.main, "_ProbeSignal" + name)
            assert function, "Rebuild ProbeDynamic.ipa with signal_probe.c: " + name
            result = runtime.call(function, args)
            assert runtime.failure is None, runtime.failure
            return result

        def previous():
            address = invoke("Previous")
            return struct.unpack("<QII", runtime.uc.mem_read(address, 16))

        def error(name, expected, *args):
            assert invoke(name, *args) == -1, (name, expected)
            assert invoke("Errno") == layout[expected], (name, expected, invoke("Errno"))

        address = runtime.loader.export(runtime.loader.main, "_ProbeSignalLayout")
        assert address, "Missing SDK signal layout"
        layout = dict(zip(LAYOUT, (runtime.read64(address + index * 8) for index in range(len(LAYOUT)))))
        assert [layout[key] for key in LAYOUT[:5]] == [16, 0, 8, 12, 4]
        signum, peer = layout["SIGUSR1"], layout["SIGUSR2"]
        signal_bit, peer_bit = 1 << (signum - 1), 1 << (peer - 1)
        handler = invoke("Handler")
        assert handler > 2**32
        try:
            assert invoke("Set", layout["SIGPIPE"], layout["SIG_IGN"]) == layout["SIG_DFL"]
            assert invoke("Set", layout["SIGPIPE"], layout["SIG_IGN"]) == layout["SIG_IGN"]
            assert invoke("Raise", layout["SIGPIPE"]) == 0
            assert invoke("Pending") == 0
            assert invoke("Set", signum, handler) == 0
            assert invoke("Set", signum, layout["SIG_IGN"]) == handler
            assert invoke("Set", signum, handler) == layout["SIG_IGN"]
            assert invoke("Action", signum, 0, 0, 0, 1) == 0
            assert previous() == (handler, 0, layout["SA_RESTART"])
            invoke("Reset")
            assert invoke("Raise", signum) == 0
            assert invoke("State", 0) == 1 and invoke("State", 1) == signum
            assert invoke("State", 3) == 1
            checks.append({"check": "SDK sigaction layout and SIG_DFL/SIG_IGN/old-handler values match; explicit raise executes the original ARM64 handler", "passed": True})

            for bad in (0, 32, -1):
                error("Set", "EINVAL", bad, handler)
            for uncatchable in (layout["SIGKILL"], layout["SIGSTOP"]):
                error("Set", "EINVAL", uncatchable, layout["SIG_IGN"])
                error("Action", "EINVAL", uncatchable, handler, 0, 0, 0)
                assert invoke("Action", uncatchable, 0, 0, 0, 1) == 0
                assert previous() == (0, 0, 0)
            for flags in (layout["SA_SIGINFO"], layout["SA_ONSTACK"]):
                error("Action", "ENOTSUP", signum, handler, 0, flags, 0)
            error("Set", "EINVAL", signum, layout["SIG_ERR"])
            assert invoke("Action", signum, 0, 0, 0, 1) == 0 and previous()[0] == handler
            checks.append({"check": "invalid signals and uncatchable KILL/STOP cannot change disposition; unsupported SIGINFO/alternate-stack modes fail without replacing the handler", "passed": True})

            invoke("Reset")
            assert invoke("Mask", layout["SIG_BLOCK"], signal_bit, 0, 0) == 0
            assert invoke("OldMask") == 0
            assert invoke("Raise", signum) == 0 and invoke("Raise", signum) == 0
            assert invoke("State", 0) == 0 and invoke("Pending") == signal_bit
            assert invoke("Mask", layout["SIG_UNBLOCK"], signal_bit, 0, 0) == 0
            assert invoke("OldMask") == signal_bit
            assert invoke("State", 0) == 1 and invoke("Pending") == 0
            assert invoke("Mask", layout["SIG_SETMASK"], 0xFFFFFFFF, 1, 0) == 0
            assert invoke("Mask", 999, 0, 1, 1) == 0
            blocked = invoke("OldMask")
            assert blocked & signal_bit and blocked & peer_bit
            assert not blocked & (1 << (layout["SIGKILL"] - 1))
            assert not blocked & (1 << (layout["SIGSTOP"] - 1))
            assert invoke("Mask", layout["SIG_SETMASK"], 0, 1, 0) == 0
            assert invoke("Mask", 999, 0, 1, 0) == layout["EINVAL"]
            assert invoke("Errno") == 777, "pthread_sigmask returns errno directly and leaves errno unchanged"
            error("Mask", "EINVAL", 999, 0, 0, 0)
            checks.append({"check": "blocked signals remain pending and coalesce; unblocking delivers once, masks exclude KILL/STOP and pthread_sigmask preserves errno", "passed": True})

            assert invoke("Mask", layout["SIG_BLOCK"], signal_bit, 0, 0) == 0
            assert invoke("Raise", signum) == 0 and invoke("Pending") == signal_bit
            assert invoke("Set", signum, layout["SIG_IGN"]) == handler
            assert invoke("Pending") == 0
            assert invoke("Mask", layout["SIG_UNBLOCK"], signal_bit, 0, 0) == 0
            assert invoke("Set", signum, handler) == layout["SIG_IGN"]
            invoke("Reset")
            assert invoke("Action", signum, handler, peer_bit, layout["SA_RESTART"], 0) == 0
            invoke("Reraise")
            assert invoke("Raise", signum) == 0
            assert invoke("State", 0) == 2 and invoke("State", 2) == 1
            assert invoke("State", 3) == 1 and invoke("State", 4) == 1
            assert invoke("Mask", 999, 0, 0, 1) == 0 and invoke("OldMask") == 0
            invoke("Reset")
            assert invoke("Action", signum, handler, 0, layout["SA_NODEFER"], 0) == 0
            invoke("Reraise")
            assert invoke("Raise", signum) == 0
            assert invoke("State", 0) == 2 and invoke("State", 2) == 2
            assert invoke("State", 3) == 0
            assert invoke("Action", signum, handler, 0, layout["SA_RESETHAND"], 0) == 0
            assert invoke("Raise", signum) == 0
            assert invoke("Action", signum, 0, 0, 0, 1) == 0 and previous() == (0, 0, 0)
            checks.append({"check": "ignoring removes pending signals; handler masks restore on return, NODEFER permits real nested delivery and RESETHAND resets disposition", "passed": True})

            assert invoke("SetOperation", 0, 0) == 0 and invoke("SetBits") == 0
            assert invoke("SetOperation", 2, signum) == 0
            assert invoke("SetOperation", 4, signum) == 1
            assert invoke("SetOperation", 3, signum) == 0
            assert invoke("SetOperation", 4, signum) == 0
            assert invoke("SetOperation", 1, 0) == 0 and invoke("SetBits") == 0xFFFFFFFF
            error("SetOperation", "EINVAL", 2, 0)
            for operation in (0, 1, 2, 4):
                error("BadPointer", "EFAULT", operation)
            assert invoke("BadPointer", 3) == layout["EFAULT"] and invoke("Errno") == 0
            assert invoke("Action", signum, 0, 0, 0, 1) == 0 and previous() == (0, 0, 0)
            checks.append({"check": "exported sigset helpers use four-byte sets; invalid pointers return EFAULT without corrupting dispositions", "passed": True})

            assert invoke("Set", signum, handler) == 0
            invoke("Reset")
            pid = invoke("Pid")
            assert invoke("Kill", pid, 0) == 0
            assert invoke("Kill", pid, signum) == 0 and invoke("State", 0) == 1
            error("Kill", "ESRCH", pid + 100000, signum)
            error("Kill", "ENOTSUP", 0, signum)
            error("Kill", "EINVAL", pid, 32)
            assert invoke("State", 0) == 1
            checks.append({"check": "kill targets only the visible guest PID, supports existence checks and real handlers, and never calls host kill or signal APIs", "passed": True})

            failures = []
            for signame in ("SIGPIPE", "SIGKILL", "SIGSTOP"):
                failed = Runtime(path)
                runtimes.append(failed)
                failed.start()
                function = failed.loader.export(failed.loader.main, "_ProbeSignalRaise")
                try:
                    failed.call(function, (layout[signame],))
                    raise AssertionError("Default signal action was silently accepted: " + signame)
                except RuntimeFailure as exc:
                    assert "default signal action" in str(exc), str(exc)
                    failures.append(str(exc))
                assert failed.signals.mask == 0 and failed.signals.delivered == 0
            isolated = Runtime(path)
            runtimes.append(isolated)
            isolated.start()
            function = isolated.loader.export(isolated.loader.main, "_ProbeSignalSet")
            assert isolated.call(function, (layout["SIGPIPE"], layout["SIG_IGN"])) == layout["SIG_DFL"]
            checks.append({"check": "each Runtime owns its dispositions; unimplemented default termination/stop actions fail explicitly without affecting Windows", "passed": True})
            report = runtime.signals.report()
        finally:
            for active in runtimes:
                active.close()
    return {"passed": True, "checks": checks, "layout": layout, "signals": report, "default_failures": failures,
            "gui": False, "computer_use": False,
            "scope": "synchronous explicit guest signals; no asynchronous POSIX threads, SIGINFO, alternate signal stacks or host process delivery"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "signals.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "signal checks; saved .build/reports/signals.json")
