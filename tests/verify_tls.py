"""Execute Darwin ARM64 direct TSD loads and pthread calls against shared storage."""
import json
from pathlib import Path

from runtime.engine import Runtime


def run_checks(apps):
    checks = []
    for trace in (False, True):
        runtime = Runtime(Path(apps) / "ProbeDynamic.ipa", trace=trace)
        other = None
        try:
            runtime.start()
            def call(name, *args):
                address = runtime.loader.export(runtime.loader.main, "_ProbeTLS" + name)
                assert address, name
                return runtime.call(address, args)
            base = call("Base")
            assert base and base == call("Self") + 224
            assert call("Self") == call("DirectSelf")
            assert call("Errno") == call("DirectErrno")
            call("DirectSetErrno", 123)
            assert call("ReadErrno") == 123
            key = call("Create")
            assert key == 256
            assert call("Get", key) == call("DirectGet", key) == 0
            assert call("Set", key, 0x123456789ABC) == 0
            assert call("Get", key) == call("DirectGet", key) == 0x123456789ABC
            call("DirectSet", key, 0xFEDCBA987654)
            assert call("Get", key) == 0xFEDCBA987654
            assert call("Delete", key) == 0
            assert call("Get", key) == call("DirectGet", key) == 0
            assert call("Delete", key) == 22
            assert call("Set", key, 1) == 22
            assert call("Get", 512) == 0
            keys = [call("Create") for _ in range(256)]
            assert keys == list(range(256, 512))
            assert call("Create") & 0xFFFFFFFFFFFFFFFF == 0xFFFFFFFFFFFFFFFF
            assert call("Delete", 300) == 0 and call("Create") == 300
            other = Runtime(Path(apps) / "ProbeDynamic.ipa")
            other.start()
            assert other.read64(other.posix.tsd_base + 256 * 8) == 0
            assert other.posix.keys == {}
            checks.append({"check": "direct ARM64 TSD and pthread API agree; errno/self, key lifecycle, exhaustion, reuse and runtime isolation",
                           "mode": "trace" if trace else "jit", "passed": True})
        finally:
            runtime.close()
            if other:
                other.close()
    return {"passed": True, "checks": checks,
            "sources": ["https://github.com/apple-oss-distributions/libpthread/blob/main/src/pthread_tsd.c",
                        "https://github.com/apple-oss-distributions/libpthread/blob/main/src/types_internal.h"],
            "scope": "single guest thread, 256 dynamic keys; thread creation and exit destructors remain unsupported"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    (root / ".build" / "reports" / "tls.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "TLS modes; saved .build/reports/tls.json")
