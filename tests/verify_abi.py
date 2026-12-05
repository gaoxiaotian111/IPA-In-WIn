"""Execute Theos ARM64 calls that distinguish float32 from double64 registers."""
import json
from pathlib import Path
import struct

from runtime.engine import Runtime


MASK = (1 << 64) - 1


def bits(value, single=False):
    return struct.unpack("<I" if single else "<Q", struct.pack("<f" if single else "<d", value))[0]


def check_mode(ipa, trace):
    runtime = Runtime(ipa, trace=trace)
    try:
        runtime.start()
        image = next(item for item in runtime.loader.images.values() if item.path.endswith("/ProbeFramework"))

        def invoke(name, *args):
            address = runtime.loader.export(image, "_" + name)
            assert address, name + " must be exported by the actual framework"
            return runtime.call(address, args) & MASK

        checks = []
        expected_floats = [3.25, -16.5, 16777216.0, float("inf"), 0.0, -0.0, 0.1]
        expected_doubles = [3.25, -16.5, 16777217.0, 1e100, 0.0, -0.0, 0.1]
        for index, (single, double) in enumerate(zip(expected_floats, expected_doubles)):
            actual = invoke("ABIStringFloatBits", index)
            assert actual == bits(single, True), ("NSString floatValue", index, hex(actual))
            actual = invoke("ABIStringDoubleBits", index)
            assert actual == bits(double), ("NSString doubleValue", index, hex(actual))
        checks.append({"check": "NSString S0/D0 return widths, rounding, overflow and signed zero", "passed": True})

        expected_numbers = [bits(13.375), bits(16777216.0, True), bits(-7.125, True),
                            bits(3.141592653589793), bits(-0.0), bits(float("inf"), True),
                            bits(float("inf"), True)]
        for index, expected in enumerate(expected_numbers):
            actual = invoke("ABINumberBits", index)
            assert actual == expected, ("NSNumber S0/D0 argument and result", index, hex(actual), hex(expected))
        checks.append({"check": "NSNumber float/double factories and getters use their declared register widths", "passed": True})
        assert invoke("ABIFloatArithmetic") == (-31 & MASK)
        checks.append({"check": "guest float arithmetic consumes host bridge returns", "passed": True})

        assert invoke("ABINilFloatBits", 0) == 0
        assert invoke("ABINilDoubleBits", 0) == 0
        checks.append({"check": "nil messages clear seeded float and double return registers", "passed": True})

        assert invoke("ABIMetaclassRelations") == (1 << 14) - 1
        checks.append({"check": "native and guest classes preserve root and superclass metaclass relationships", "passed": True})
        assert invoke("ABIInitCount") == 0
        assert invoke("ABINewValue") == 121
        assert invoke("ABIAllocInitValue") == 122
        assert invoke("ABIInitCount") == 2
        checks.append({"check": "new and objc_alloc_init execute guest initialization and ivar writes", "passed": True})

        for index, (class_name, function) in enumerate((("ABISuperChildA", "ABISuperValue"),
                                                       ("ABISuperChildB", "ABISuper2Value"))):
            receiver = runtime.new_object(runtime.find_class(class_name))
            assert invoke("ABISuperInitOrder", index) == 0
            assert invoke(function, receiver, 17) == 171 + index
            assert invoke("ABISuperInitOrder", index) == 12
            assert invoke("ABISuperCallCount", index) == 1
            assert invoke(function, receiver, 23) == 231 + index
            assert invoke("ABISuperInitOrder", index) == 12
            assert invoke("ABISuperCallCount", index) == 2
        checks.append({"check": "first super/Super2 message initializes superclass first and replays its original arguments once", "passed": True})
        return {"checks": checks, "report": runtime.report()}
    finally:
        runtime.close()


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    modes = {name: check_mode(ipa, trace) for name, trace in (("native_jit", False), ("instruction_trace", True))}
    return {"passed": True, "checks": modes["native_jit"]["checks"], "modes": modes}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "abi.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "ARM64 ABI checks in fast and trace modes; saved .build/reports/abi.json")
