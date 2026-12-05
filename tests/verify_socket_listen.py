"""Exercise Darwin TCP listeners using only local loopback sockets."""
from pathlib import Path
import socket
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def host_ipv6_available():
    with socket.socket(socket.AF_INET6) as listener, socket.socket(socket.AF_INET6) as client:
        listener.bind(("::1", 0))
        listener.listen(1)
        listener.settimeout(3)
        client.settimeout(3)
        try:
            client.connect(listener.getsockname())
        except OSError as error:
            if error.winerror == 10013:
                return False
            raise
        with listener.accept()[0]:
            return True


def main():
    app = build_system_sample("NativeSocketListen", "socket_listen.c")
    reports = ROOT / ".build/reports"
    reports.mkdir(parents=True, exist_ok=True)
    for version in (4, 6):
        tag = f"socket-listen-ipv{version}"
        log = reports / (tag + ".log")
        if version == 6 and not host_ipv6_available():
            message = "SKIP IPv6 TCP listen/accept: Windows refused its native ::1 probe (10013)"
            print(message)
            log.write_text(message + "\n", encoding="utf8")
            continue
        command = [str(ROOT / ".build/native/Release/ipa-runner.exe"), str(app), "--dyld-start",
                   "--dyld-cache", str(ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"),
                   "--network", "--exec-timeout-ms", "12000", "--report", str(reports / (tag + ".json"))]
        if version == 6:
            command.extend(["--", "ipv6"])
        result = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=30,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        log.write_bytes(result.stdout + result.stderr)
        if result.returncode or b"verified" not in result.stdout:
            print(log.read_text(encoding="utf8", errors="replace"))
            return 1
        print("PASS", result.stdout.decode("utf8").strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
