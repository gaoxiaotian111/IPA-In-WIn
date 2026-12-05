"""Real libxpc SIGKILL: exact service instance, port death and surviving peer."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--log", type=Path, default=ROOT / ".build/reports/service-signal.log")
    args = parser.parse_args()
    app = build_system_sample("NativeServiceSignal", "service_signal.m", "-framework", "Foundation")
    result = subprocess.run([str(args.runner.resolve()), str(app), "--dyld-cache", str(args.cache.resolve()),
                             "--dyld-start", "--exec-timeout-ms", "20000"],
                            cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace",
                            timeout=60, creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
    args.log.parent.mkdir(parents=True, exist_ok=True)
    args.log.write_text(result.stdout + result.stderr, encoding="utf-8")
    kills = re.findall(r"\[service-signal\] pid=(\d+) signal=9 name=(\S+)", result.stderr)
    passed = (result.returncode == 0 and
              "service SIGKILL: exact UUID, sibling survival, dead-name refs and ESRCH verified" in result.stdout and
              len(kills) == 2 and kills[0][0] != kills[1][0] and
              kills[0][1].endswith("AB000000-0000-0000-0000-000000000000") and
              kills[1][1].endswith("cd000000-0000-0000-0000-000000000000"))
    print(("PASS" if passed else "FAIL") + " service SIGKILL instance and port lifetime")
    if not passed:
        print("exit", result.returncode, result.stdout, result.stderr[-4000:])
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
