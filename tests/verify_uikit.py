"""UIKit compatibility checks using original compiled ARM64 methods."""
import json
from pathlib import Path

from runtime.engine import Runtime, RuntimeFailure


def invoke(runtime, name, args=()):
    address = runtime.loader.export(runtime.loader.main, "_ProbeUIKit" + name)
    assert address, name
    return runtime.call(address, args)


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    results = []
    for trace in (False, True):
        runtime = Runtime(path, trace=trace)
        runtime.start()
        button = invoke(runtime, "StateTitles")
        obj = runtime.objects[button]
        states = [(obj["enabled"], obj["text"], obj["textColor"])]
        assert states[-1] == (True, "Normal title", "#ffffff")
        for action, expected in ((0, (False, "Disabled title", "#000000")),
                                 (1, (True, "Normal title", "#ffffff")),
                                 (2, (False, "Normal title", "#ffffff"))):
            invoke(runtime, "SwitchState", (button, action))
            states.append((obj["enabled"], obj["text"], obj["textColor"]))
            assert states[-1] == expected, states[-1]
            assert runtime.string(invoke(runtime, "CurrentTitle", (button,))) == expected[1]
        label = runtime.objects[invoke(runtime, "InheritedView")]
        assert label["text"] == "Guest subclass" and label["alpha"] == 0.5
        assert label["frame"] == (1, 2, 100, 50) and label["textColor"] == "#ffffff"
        introspection = [invoke(runtime, "Responds", (index,)) for index in range(15)]
        assert introspection == [0, 1, 0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0, 1, 0], introspection
        results.append(states)
    assert results[0] == results[1]
    checks = [
        {"check": "normal and disabled UIButton titles/colors remain separate and update on state transitions", "passed": True},
        {"check": "cleared disabled properties fall back to normal; currentTitle agrees with displayed content", "passed": True},
        {"check": "guest UILabel subclass inherits real UIKit methods and agrees in fast/trace execution", "passed": True},
        {"check": "15 real class/instance selector queries agree with UIKit and guest method inheritance", "passed": True},
    ]
    errors = []
    for name, fragment in (("InvalidReceiver", "NSObject setText:"), ("InvalidWindow", "NSObject makeKeyAndVisible"),
                           ("InvalidFont", "font argument"), ("UnsupportedState", "control state")):
        failed = Runtime(path)
        failed.start()
        original_window = failed.window
        try:
            invoke(failed, name)
            raise AssertionError(name + " unexpectedly succeeded")
        except RuntimeFailure as exc:
            assert fragment in str(exc), str(exc)
            errors.append({"case": name, "error": str(exc)})
        assert failed.window == original_window
    checks.append({"check": "invalid receivers, invalid fonts and unsupported UI states fail without corrupting the window", "passed": True})
    return {"passed": True, "checks": checks, "states": results[0], "failures": errors, "report": runtime.report()}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "uikit.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "UIKit checks; saved .build/reports/uikit.json")
