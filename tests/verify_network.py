"""Verify the default offline gate, or --network against local echo servers only."""
import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import socket
import subprocess
import sys
import threading

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from certificate_fixtures import private_chain


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--network", action="store_true")
    parser.add_argument("--dns-name", help="also resolve this public hostname (requires --network)")
    parser.add_argument("--https-url", help="also load this public page with NSURLSession (requires --network)")
    args = parser.parse_args()
    app = build_system_sample("NativeNetworkTransport", "network_transport.c")
    reports = ROOT / ".build/reports"
    results = []
    def execute(version, tcp_port, udp_port, mode, failures, host_error=None, guest_args=None, expected=None, options=()):
        tag = f"network-ipv{version}-{mode}"
        command = [str(args.runner.resolve()), str(app), "--dyld-start",
                   "--dyld-cache", str(ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"),
                   "--exec-timeout-ms", "12000", "--report", str(reports / (tag + ".json"))]
        if args.network:
            command += ["--network"]
        command += options
        command += ["--", *(guest_args if guest_args is not None else [str(version), str(tcp_port), str(udp_port), mode])]
        result = subprocess.run(command, capture_output=True, timeout=30, cwd=ROOT,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        (reports / (tag + ".log")).write_bytes(result.stdout + result.stderr)
        output = result.stdout.decode("utf8", errors="replace").replace("\r\n", "\n")
        passed = result.returncode == 0 and ("verified" in output if expected is None else output == expected)
        record = {"name": tag, "passed": passed, "exit": result.returncode, "server_errors": failures,
                  "transport_verified": mode == "online" and passed, "host_error": host_error}
        results.append(record)
        print(("PASS " if passed else "FAIL ") + tag)
        if not passed:
            print((result.stdout + result.stderr).decode("utf8", errors="replace")[-3000:])
        return record

    for version, family, host in [(4, socket.AF_INET, "127.0.0.1"), (6, socket.AF_INET6, "::1")]:
        failures = []
        if not args.network:
            execute(version, 9, 9, "offline", failures)
            continue
        with socket.socket(family, socket.SOCK_STREAM) as tcp, socket.socket(family, socket.SOCK_DGRAM) as udp:
            tcp.bind((host, 0)); tcp.listen(1); tcp.settimeout(20)
            udp.bind((host, 0)); udp.settimeout(20)
            # Compare the host itself before blaming the guest implementation.
            # An OS access denial is separately checked as an errno mapping;
            # it never counts as successful IPv6 transport.
            host_error = None
            with socket.socket(family, socket.SOCK_STREAM) as probe:
                probe.settimeout(2)
                try:
                    probe.connect(tcp.getsockname())
                except OSError as exc:
                    host_error = exc.winerror
                else:
                    tcp.accept()[0].close()
            if host_error == 10013:
                execute(version, tcp.getsockname()[1], udp.getsockname()[1], "denied", failures, host_error)
                print(f"UNAVAILABLE IPv{version} transport: Windows denied its own loopback probe (10013)")
                continue
            if host_error:
                results.append({"name": f"host-ipv{version}", "passed": False, "host_error": host_error})
                continue

            def serve_tcp():
                try:
                    with tcp.accept()[0] as client:
                        client.settimeout(10)
                        while data := client.recv(1024):
                            client.sendall(data)
                except Exception as exc:
                    failures.append(str(exc))

            def serve_udp():
                try:
                    for _ in range(6):
                        data, peer = udp.recvfrom(1024)
                        udp.sendto(data, peer)
                except Exception as exc:
                    failures.append(str(exc))

            threads = [threading.Thread(target=serve_tcp), threading.Thread(target=serve_udp)]
            for thread in threads:
                thread.start()
            record = execute(version, tcp.getsockname()[1], udp.getsockname()[1], "online", failures)
            for thread in threads:
                thread.join()
            record["passed"] &= not failures
    execute(4, 9, 9, "pipe-poll", [])
    if args.network:
        execute(4, 9, 9, "interface", [])
        app = build_system_sample("NativeNetworkPath", "network_path.c")
        execute(4, 0, 0, "path", [])
        app = build_system_sample("NativeNetworkSource", "network_source.c")
        execute(4, 0, 0, "source", [])
        app = build_system_sample("NativeNetworkDNS", "network_dns.c")
        execute(4, 0, 0, "dns-localhost", [], guest_args=["localhost"])
        if args.dns_name:
            execute(4, 0, 0, "dns-public", [], guest_args=[args.dns_name])
        app = build_system_sample("NativeNetworkResolver", "network_resolver.c", "-lresolv")
        execute(4, 0, 0, "resolver", [], guest_args=[args.dns_name] if args.dns_name else [])
    app = build_system_sample("NativeLocalSockets", "local_sockets.c")
    execute(4, 0, 0, "local-sockets", [])
    app = build_system_sample("NativeIndirectCalls", "indirect_calls.c")
    execute(4, 0, 0, "indirect", [])
    app = build_system_sample("NativeRandomDevice", "random_device.c")
    execute(4, 0, 0, "random", [], guest_args=[])
    # Security and CFNetwork with the services of the guest shim.
    app = build_system_sample("NativeNetworkHttps", "network_https.m", "-framework", "Foundation", "-framework", "Security", "-fobjc-arc")
    shim = ["--shim", str(ROOT / ".build/native-guest/IPAShim.dylib"), "--hidden-window"]
    trust = "".join(f"{name} trusted={int(name == 'anchored')} result={4 if name == 'anchored' else 5} chain={chain} error={error}\n"
                    for name, chain, error in (("unknown-root", 3, -67843), ("no-issuer", 1, -25318), ("anchored", 3, 0),
                                               ("host", 3, -67602), ("expired", 3, -67818), ("changed", 3, -67690)))
    execute(4, 0, 0, "certificates", [], guest_args=["private", "server.test", *private_chain()], expected=trust, options=shim)
    if args.network:
        class Page(BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Length", "5")
                self.end_headers()
                self.wfile.write(b"hello")

            def log_message(self, *_):
                pass
        with HTTPServer(("127.0.0.1", 0), Page) as server:
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            try:
                execute(4, 0, 0, "http", [], guest_args=["get", f"http://127.0.0.1:{server.server_port}/"],
                        expected="get status=200 bytes=1 error=0\n", options=shim)
            finally:
                server.shutdown()
                thread.join()
        if args.https_url:
            execute(4, 0, 0, "https", [], guest_args=["get", args.https_url], expected="get status=200 bytes=1 error=0\n", options=shim)
    (reports / ("network-online.json" if args.network else "network-offline.json")).write_text(json.dumps(results, indent=2))
    return 0 if all(result["passed"] for result in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
