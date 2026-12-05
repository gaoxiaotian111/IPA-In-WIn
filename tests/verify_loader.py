"""Integration checks for relocated frameworks, dependencies and initialization."""
import json
from pathlib import Path
import tempfile
import zipfile

from runtime.engine import Runtime
from runtime.macho import MachO, UnsupportedBinary


def check_semantics(runtime):
    framework = next(image for image in runtime.loader.images.values() if image.path.endswith("/ProbeFramework"))
    function = runtime.loader.export(framework, "_ProbeFormatCase")
    expected = [
        "-1|52|-1|9029|-2147483647|4275878552|-4294967297|-9223372036854775807|4886718345",
        "[+00012.50][2.][1.25    ][   3.50][1.125]",
        "i=-7/u=18446744073709551615/f=0001.250/s=abc/桥接/汉/中文/%",
        "init:中文:0023",
        "[][0][0x00002a][0XBEEF][+3][ 3][4    ]",
        "before:guest-描述/41:after",
        "[(null)][(null)][0x1234]",
        "[1.250000 ][abc][Z]",
        "[  汉][汉  ][   😀][😀   ]",
        "[完整][汉][(null)][(null)]",
    ]
    actual = [runtime.string(runtime.call(function, (index,))) for index in (*range(8), 10, 11)]
    assert actual == expected, actual
    assert runtime.call(runtime.loader.export(framework, "_ProbeDescriptionCount")) == 1
    runtime.call(runtime.loader.export(framework, "_ProbeFormatLog"))
    logs = list(runtime.logs)[-2:]
    assert logs == ["va-log:日志:-4294967297:1.25", "direct-log:42:%"], logs
    compare = runtime.loader.export(framework, "_ProbeCompareCase")
    comparisons = [runtime.call(compare, (index,)) for index in range(4)]
    assert comparisons == [1, -1, 0, -1], comparisons
    # Precision-limited %s must not read beyond its supplied byte count. Place
    # three non-NUL bytes at the last addresses before an unmapped guest page.
    boundary = 0x7500100000
    runtime.uc.mem_map(boundary, 4096)
    runtime.uc.mem_write(boundary + 4093, b"abc")
    bounded = runtime.loader.export(framework, "_ProbeFormatBounded")
    assert runtime.string(runtime.call(bounded, (boundary + 4093, 3))) == "[abc]"
    assert runtime.string(runtime.call(bounded, (boundary + 4096, 0))) == "[]"
    for index in (8, 9, 12, 13):
        try:
            runtime.call(function, (index,))
            raise AssertionError("Unsupported formatter unexpectedly succeeded")
        except RuntimeError as exc:
            assert "Unsupported format" in str(exc), str(exc)
    # The explicit failures above leave the runtime in a diagnostic state.
    # A subsequent valid guest entry clears that state, as normal call() does.
    assert runtime.string(runtime.call(function, (3,))) == expected[3]
    return {"format_vectors": actual, "log_vectors": logs, "compare_vectors": comparisons}


def run_checks(apps):
    path = Path(apps) / "ProbeDynamic.ipa"
    runtime = Runtime(path)
    runtime.start()
    checks = []

    def texts():
        return [view["text"] for view in runtime.scene()["views"]]

    assert "3 x 5 + 17 = 32" in texts()
    images = runtime.loader.report()
    assert len(images) == 3 and all(image["state"] == "initialized" for image in images)
    assert all(image["rebases"] > 0 for image in images)
    assert [image["initializers"] for image in images] == [0, 4, 1]
    checks.append({"check": "NSBundle loads two dependent frameworks and runs dependency constructors first", "passed": True})
    leaf = next(image for image in runtime.loader.images.values() if image.path.endswith("/ProbeLeaf"))
    pointer = runtime.loader.export(leaf, "_ProbeLeafPointer")
    state = runtime.loader.export(leaf, "_ProbeLeafState")
    assert runtime.read64(pointer) == state
    assert leaf.slide != 0 and runtime.read64(state) == 7
    function = runtime.loader.export(leaf, "_ProbeLeafCompute")
    assert runtime.call(function, (13,)) == 46
    checks.append({"check": "exported data pointers are rebased and ARM64 calls use relocated addresses", "passed": True})
    for title, expected in (("+ 1", "3 x 6 + 17 = 35"), ("Reload framework", "3 x 6 + 17 = 35")):
        button = next(view for view in runtime.scene()["views"] if view["text"] == title)
        runtime.activate(button["address"])
        assert expected in texts()
    assert [image["initializers"] for image in runtime.loader.report()] == [0, 4, 1]
    checks.append({"check": "guest class methods and repeated loads work without repeating constructors", "passed": True})
    assert runtime.import_calls["_pthread_mutex_lock"] == 2
    assert not runtime.posix.mutexes and not runtime.posix.attributes
    checks.append({"check": "constructor uses and destroys a recursive pthread mutex", "passed": True})
    semantics = check_semantics(runtime)
    checks.append({"check": "real ARM64 variadic format calls cover widths, integers, floats, UTF-16, nil and nested guest description", "passed": True})
    checks.append({"check": "NSString numeric/case/literal comparisons and NSLogv use guest arguments", "passed": True})
    traced = Runtime(path, trace=True)
    traced.start()
    assert check_semantics(traced) == semantics
    checks.append({"check": "formatting/comparison results agree in fast and instruction-trace execution; unsupported forms fail explicitly", "passed": True})

    with tempfile.TemporaryDirectory() as folder:
        missing = Path(folder) / "MissingLeaf.ipa"
        with zipfile.ZipFile(path) as source, zipfile.ZipFile(missing, "w") as target:
            for item in source.infolist():
                if "ProbeLeaf.framework/" not in item.filename:
                    target.writestr(item, source.read(item.filename))
        failed = Runtime(missing)
        try:
            failed.start()
            raise AssertionError("Missing dependency unexpectedly loaded")
        except RuntimeError as exc:
            assert "ProbeLeaf" in str(exc) and "依赖" in str(exc), str(exc)
        framework_path = "Payload/ProbeDynamic.app/Frameworks/ProbeFramework.framework/ProbeFramework"
        for _ in range(2):
            try:
                failed.loader.load(framework_path)
                raise AssertionError("Repeated load bypassed a missing dependency")
            except UnsupportedBinary as exc:
                assert "ProbeLeaf" in str(exc) and "依赖" in str(exc), str(exc)
            assert failed.loader.images[framework_path].state == "failed"
        checks.append({"check": "missing embedded dependency fails with its actual name", "passed": True})

        broken = Path(folder) / "BrokenConstructor.ipa"
        with zipfile.ZipFile(path) as source, zipfile.ZipFile(broken, "w") as target:
            for item in source.infolist():
                data = source.read(item.filename)
                if item.filename.endswith("/ProbeLeaf"):
                    image = MachO(data)
                    section = next(section for section in image.sections if section.name == "__mod_init_func")
                    segment = next(segment for segment in image.segments if segment.address <= section.address < segment.address + segment.size)
                    import struct
                    address = struct.unpack_from("<Q", data, section.address - segment.address + segment.file_offset)[0]
                    segment = next(segment for segment in image.segments if segment.address <= address < segment.address + segment.size)
                    offset = address - segment.address + segment.file_offset
                    data = data[:offset] + b"\x00\x00\x20\xd4" + data[offset + 4:]
                target.writestr(item, data)
        failed = Runtime(broken)
        try:
            failed.start()
            raise AssertionError("Broken constructor unexpectedly succeeded")
        except RuntimeError as exc:
            assert "初始化失败" in str(exc), str(exc)
        failed_leaf = next(item for item in failed.loader.report() if item["path"].endswith("/ProbeLeaf"))
        assert failed_leaf["state"] == "failed" and failed_leaf["error"]
        checks.append({"check": "constructor failure cannot mark a framework initialized", "passed": True})
    return {"passed": True, "checks": checks, "semantics": semantics, "report": runtime.report()}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "loader.json"
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "dynamic loader checks; saved .build/reports/loader.json")
