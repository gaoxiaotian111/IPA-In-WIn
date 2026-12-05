"""Real ARM64 checks for Objective-C initialization and optional symbol binding."""
import json
from pathlib import Path

from runtime.engine import Runtime


def run_checks(apps):
    runtime = Runtime(Path(apps) / "ProbeDynamic.ipa")
    runtime.start()
    image = next(item for item in runtime.loader.images.values() if item.path.endswith("/ProbeFramework"))

    def invoke(name):
        address = runtime.loader.export(image, "_" + name)
        assert address, name + " must be exported by the actual framework"
        return runtime.call(address)

    checks = []
    assert invoke("AuditLoadOrder") == 12
    checks.append({"check": "superclass +load runs before subclass regardless of class-list order", "passed": True})
    assert invoke("AuditInitializeOrder") == 0
    assert invoke("AuditNew") != 0
    assert invoke("AuditInitCount") == 1
    assert invoke("AuditInitializeOrder") == 12
    checks.append({"check": "+new sends real -init and superclass +initialize precedes subclass", "passed": True})
    assert invoke("AuditAllocInit") != 0
    assert invoke("AuditInitCount") == 2
    assert invoke("AuditInitializeOrder") == 12
    checks.append({"check": "objc_alloc_init sends -init and +initialize is not repeated", "passed": True})
    assert invoke("AuditMetaSuper") == 1
    checks.append({"check": "object_getClass exposes the actual superclass metaclass relationship", "passed": True})
    assert invoke("AuditMissingWeak") == 0
    assert invoke("AuditKnownWeak") == 1
    checks.append({"check": "weak imports distinguish absent functions from an implemented strchr", "passed": True})
    leaf = next(item for item in runtime.loader.images.values() if item.path.endswith("/ProbeLeaf"))
    assert image.image.exports["_AuditCoalesced"].flags & 4
    assert not leaf.image.exports["_AuditCoalesced"].flags & 4
    assert any(binding.symbol == "_AuditCoalesced" and binding.ordinal == -3
               for binding in image.image.binding_records())
    assert invoke("AuditCoalescedValue") == 29
    checks.append({"check": "later strong definition overrides an earlier weak definition across images", "passed": True})
    return {"passed": True, "checks": checks, "report": runtime.report()}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "objc.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "Objective-C checks; saved .build/reports/objc.json")
