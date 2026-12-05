"""Check virtual UDID format, persistence, isolation and explicit renewal offline."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def main():
    app = build_system_sample("NativeDeviceIdentity", "device_identity.c", "-framework", "CoreFoundation")
    peer = build_system_sample("NativeDeviceIdentityPeer", "device_identity.c", "-framework", "CoreFoundation")
    reports = ROOT / ".build/reports"
    records = []
    with tempfile.TemporaryDirectory(prefix="identity-", dir=ROOT / ".build/native-tests") as temp:
        def run(label, state, target=app, renew=False):
            report = reports / f"identity-{label}.json"
            command = [ROOT / ".build/native/Release/ipa-runner.exe", target, "--dyld-start",
                       "--dyld-cache", ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                       "--shim", ROOT / ".build/native-guest/IPAShim.dylib", "--device-state", Path(temp) / state,
                       "--exec-timeout-ms", "15000", "--report", report]
            if renew:
                command.append("--renew-device-udid")
            process = subprocess.run(list(map(str, command)), cwd=ROOT, capture_output=True, timeout=30,
                                     creationflags=subprocess.CREATE_NO_WINDOW)
            (reports / f"identity-{label}.log").write_bytes(process.stdout + process.stderr)
            result = json.loads(report.read_text(encoding="utf8"))["result"]
            identifier = result["stdout"].strip()
            assert process.returncode == 0 and not result["fault"], (label, result)
            assert re.fullmatch(r"00008130-[0-9A-F]{16}", identifier), (label, identifier)
            records.append({"test": label, "udid": identifier})
            return identifier
        first = run("first", "a")
        assert run("restart", "a") == first
        assert run("shared-device", "a", peer) == first
        assert run("isolated-device", "b") != first
        renewed = run("explicit-renewal", "a", renew=True)
        assert renewed != first
        assert run("renewed-restart", "a") == renewed
    (reports / "device-identity-tests.json").write_text(json.dumps(records, indent=2), encoding="utf8")
    print("PASS UDID format, restart persistence, shared device, device isolation and explicit renewal")


if __name__ == "__main__":
    main()
