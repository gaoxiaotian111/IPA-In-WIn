"""Real ARM64 preference writes, process restarts, suites and invalid values."""
import json
from pathlib import Path
import tempfile

from runtime.engine import Runtime, RuntimeFailure


def invoke(runtime, name, suite=None, extra=()):
    address = runtime.loader.export(runtime.loader.main, "_ProbeDefaults" + name)
    assert address, name
    return runtime.call(address, ((runtime.string_object(suite) if suite is not None else 0), *extra))


def dictionary(runtime, suite=None):
    return runtime.preferences.unwrap(invoke(runtime, "Dictionary", suite))


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    checks = []
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        runtime = Runtime(path, root)
        runtime.start()
        invoke(runtime, "Register")
        assert dictionary(runtime) == {"fallback": "registered", "count": 99}
        assert not list(root.iterdir()), "registration defaults must not be persisted"
        assert invoke(runtime, "Write") == 1
        expected = {"fallback": "registered", "name": "中文", "flag": True, "count": -42, "ratio": 1.25,
                    "tree": {"items": [True, -7, 1.25], "title": "nested"}, "snapshot": ["before"]}
        assert dictionary(runtime) == expected
        assert runtime.string(invoke(runtime, "Summary")) == "中文|1|-42|1.25|nested|1|registered|-42"
        stored = json.loads(runtime.defaults_file.read_text(encoding="utf-8"))
        assert stored == {key: value for key, value in expected.items() if key != "fallback"}
        checks.append({"check": "real guest writes nested property lists and snapshots mutable arrays into the existing standard JSON file", "passed": True})

        reopened = Runtime(path, root)
        reopened.start()
        assert dictionary(reopened) == stored
        assert "fallback" not in dictionary(reopened)
        assert reopened.string(invoke(reopened, "Coercions")) == "17|1|350.0"
        invoke(reopened, "Register")
        invoke(reopened, "Remove")
        assert dictionary(reopened)["count"] == 99 and "name" not in dictionary(reopened)
        assert "count" not in json.loads(reopened.defaults_file.read_text(encoding="utf-8"))
        checks.append({"check": "new Runtime restores stored values; registration is volatile, missing-key fallback returns after removal", "passed": True})

        for suite, count in (("group.example.one", 17), ("../../escape", 29)):
            assert invoke(runtime, "Write", suite) == 1
            invoke(runtime, "SetCount", suite, (count,))
        assert dictionary(runtime, "group.example.one")["count"] == 17
        assert dictionary(runtime, "../../escape")["count"] == 29
        assert dictionary(runtime)["count"] == -42
        restored_suites = Runtime(path, root, trace=True)
        restored_suites.start()
        assert dictionary(restored_suites, "group.example.one")["count"] == 17
        assert dictionary(restored_suites, "../../escape")["count"] == 29
        assert len(list(root.glob("suite-*.json"))) == 2
        assert all(item.resolve().is_relative_to(root.resolve()) for item in root.iterdir())
        assert not list(root.glob("*.tmp"))
        checks.append({"check": "suite values remain isolated after restart; path-like suite names are hashed inside the storage directory", "passed": True})

        failures = []
        for name, message in (("Unsupported", "Unsupported preference"), ("Cycle", "Cyclic"), ("BadKey", "keys must be NSString")):
            before = reopened.defaults_file.read_bytes()
            try:
                invoke(reopened, name)
                raise AssertionError(name + " unexpectedly succeeded")
            except RuntimeFailure as exc:
                assert message in str(exc), str(exc)
                failures.append({"case": name, "error": str(exc)})
            assert reopened.defaults_file.read_bytes() == before
        checks.append({"check": "unsupported objects, cyclic containers and non-string dictionary keys fail before changing saved data", "passed": True})
        report = restored_suites.report()
    return {"passed": True, "checks": checks, "failures": failures, "report": report,
            "supported_values": "string, bool, integer, finite double, nested array and string-keyed dictionary"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "defaults.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "preference checks; saved .build/reports/defaults.json")
