"""Real ARM64 Foundation character sets using Apple's explicit whitespace data."""
import json
from pathlib import Path

from runtime.engine import Runtime, RuntimeFailure


APPLE_SOURCE = "https://github.com/apple-oss-distributions/CF/blob/main/CFUniChar.c"
SCALAR_SOURCE = "https://github.com/swiftlang/swift-corelibs-foundation/blob/main/Sources/Foundation/NSCharacterSet.swift"


def run_checks(apps):
    runtime = Runtime(Path(apps) / "ProbeDynamic.ipa")
    runtime.start()
    checks = []

    def invoke(name, *args):
        address = runtime.loader.export(runtime.loader.main, "_ProbeCharset" + name)
        assert address, "Rebuild ProbeDynamic.ipa with charset_probe.m: " + name
        return runtime.call(address, args)

    def string(value):
        return runtime.string_object(value)

    def text_arg(value):
        data = value.encode("utf-8") + b"\0"
        address = runtime.allocate(len(data))
        runtime.uc.mem_write(address, data)
        return address

    def member(charset, value, wide=True):
        return bool(invoke("Member", charset, value, wide))

    def fail(name, message, *args):
        try:
            invoke(name, *args)
            raise AssertionError("Invalid character-set operation succeeded: " + name)
        except RuntimeFailure as exc:
            assert message in str(exc), str(exc)
            return str(exc)

    whitespace = {0x9, 0x20, 0xA0, 0x1680, *range(0x2000, 0x200C), 0x202F, 0x205F, 0x3000}
    newline = {*range(0xA, 0xE), 0x85, 0x2028, 0x2029}
    references = (whitespace, whitespace | newline, newline)
    candidates = set(range(128)) | {0x80, 0x85, 0xA0, 0x180E, 0x200B, 0xFEFF, 0xD800, 0xDC00, 0x1F600, 0x10FFFF, 0x110000}
    for value in whitespace | newline:
        candidates.update((value - 1, value, value + 1))
    try:
        sets = [invoke("Predefined", kind, False) for kind in range(3)]
        for charset, expected in zip(sets, references):
            for value in sorted(candidates):
                assert member(charset, value) == (value in expected), (value, expected)
            assert not invoke("IsMutable", charset)
        assert member(sets[0], 0x200B) and not member(sets[0], 0x1C)
        assert not member(sets[0], 0x85) and member(sets[1], 0x85)
        checks.append({"check": "whitespace/newline/all-whitespace membership matches Apple's explicit ranges, including U+200B and excluding Python-only control whitespace", "passed": True, "tested_codepoints": len(candidates)})

        emoji = invoke("Create", string("😀A😀中"), False)
        assert member(emoji, 0x1F600)
        assert not member(emoji, 0xD83D, False) and not member(emoji, 0xDE00, False)
        assert member(emoji, ord("A"), False) and member(emoji, ord("中"), False)
        assert member(emoji, 0x10041, False), "unichar arguments are 16-bit values"
        assert not member(emoji, 0x10041, True)
        inverse = invoke("Inverted", emoji)
        for value in (0xD800, 0xDFFF, 0x110000, -1):
            assert not member(emoji, value) and not member(inverse, value)
        assert member(inverse, 0x1F601) and not member(inverse, 0x1F600)
        assert invoke("Equal", invoke("Inverted", inverse), emoji)
        assert invoke("Plane", emoji, 0) and invoke("Plane", emoji, 1) and not invoke("Plane", emoji, 2)
        assert not invoke("Plane", emoji, 17)
        checks.append({"check": "UTF32 supplementary scalar membership remains distinct from UTF16 surrogate halves; inverted sets exclude invalid scalars and cover valid planes", "passed": True})

        trims = [
            (" \t\u200b中 文\u00a0\u3000", sets[0], "中 文"),
            ("\r\ntext\u2028", sets[0], "\r\ntext\u2028"),
            ("\r\n\u00a0text\u0085\u2029", sets[1], "text"),
            ("\n text \r", sets[2], " text "),
            ("😀A😀", emoji, ""),
            ("😀middle😀", emoji, "middle"),
            ("", sets[1], ""),
            (" \u200b\t", sets[0], ""),
        ]
        for value, charset, expected in trims:
            assert runtime.string(invoke("Trim", string(value), charset)) == expected
        empty = invoke("Create", string(""), False)
        assert runtime.string(invoke("Trim", string(" \0😀 "), empty)) == " \0😀 "
        combining = invoke("Create", string("\u0301"), False)
        assert runtime.string(invoke("Trim", string("\u0301e\u0301"), combining)) == "e"
        only_a = invoke("Create", string("A"), False)
        assert runtime.string(invoke("Trim", string("AA😀AA"), only_a)) == "😀"
        checks.append({"check": "NSString trimming removes only edge scalars, preserves interior text and handles supplementary, combining, empty and NUL-containing strings", "passed": True})

        mutable = invoke("Copy", emoji, True)
        snapshot = invoke("Copy", mutable, False)
        assert invoke("IsMutable", mutable) and not invoke("IsMutable", snapshot)
        invoke("MutateString", mutable, string("A😀"), True)
        invoke("MutateString", mutable, string("Z"), False)
        assert not member(mutable, ord("A")) and not member(mutable, 0x1F600)
        assert member(snapshot, ord("A")) and member(snapshot, 0x1F600)
        assert member(mutable, ord("Z")) and not member(snapshot, ord("Z"))
        invoke("MutateRange", mutable, ord("0"), 10, False)
        invoke("MutateRange", mutable, ord("3"), 4, True)
        for char in "012789":
            assert member(mutable, ord(char))
        for char in "3456":
            assert not member(mutable, ord(char))
        astral = invoke("Range", 0x1F600, 3, False)
        invoke("Combine", mutable, astral, False)
        assert member(mutable, 0x1F602)
        invoke("Combine", mutable, astral, True)
        assert invoke("Equal", mutable, astral) and not member(mutable, ord("Z"))
        invoke("InvertMutable", mutable)
        assert not member(mutable, 0x1F600) and member(mutable, ord("Z"))
        assert invoke("Superset", mutable, only_a)
        assert not invoke("Superset", only_a, mutable)
        mutable_factory = invoke("Predefined", 0, True)
        invoke("MutateString", mutable_factory, string("X"), False)
        assert member(mutable_factory, ord("X")) and not member(sets[0], ord("X"))
        checks.append({"check": "mutable string/range edits, union/intersection and invert use independent value snapshots; immutable copies and predefined sets remain unchanged", "passed": True})

        cross_surrogates = invoke("Range", 0xD7FF, 0x802, False)
        assert member(cross_surrogates, 0xD7FF) and member(cross_surrogates, 0xE000)
        assert not member(cross_surrogates, 0xD800) and not member(cross_surrogates, 0xDFFF)
        errors = [fail("Trim", "non-nil NSCharacterSet", string("text"), 0),
                  fail("Trim", "non-nil NSCharacterSet", string("text"), string("wrong")),
                  fail("Create", "non-nil NSString", 0, False),
                  fail("Range", "outside Unicode", 0x10FFFF, 2, False),
                  fail("MutateString", "尚未实现", emoji, string("X"), False),
                  fail("Unsupported", "decimalDigitCharacterSet")]
        assert invoke("Responds", sets[0], text_arg("longCharacterIsMember:"))
        assert invoke("Responds", mutable, text_arg("invert"))
        assert not invoke("Responds", sets[0], text_arg("invert"))
        assert not invoke("Responds", sets[0], text_arg("bitmapRepresentation"))
        assert invoke("Responds", string("text"), text_arg("stringByTrimmingCharactersInSet:"))
        assert runtime.find_class("NSCharacterSet") and runtime.find_class("NSMutableCharacterSet")
        checks.append({"check": "invalid sets/ranges and unsupported categories fail explicitly; method/class availability reflects implemented immutable and mutable behavior", "passed": True})
        report = {"bridge_callbacks": runtime.bridge_callbacks, "cpu_calls": runtime.cpu_calls,
                  "membership_storage": "normalized scalar intervals with binary-search lookup"}
    finally:
        runtime.close()
    return {"passed": True, "checks": checks, "errors": errors, "runtime": report,
            "sources": [APPLE_SOURCE, SCALAR_SOURCE], "gui": False, "computer_use": False,
            "scope": "whitespace/newline/string/range character sets, core mutations and Unicode-scalar trimming; not all Foundation categories"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "charsets.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "character-set checks; saved .build/reports/charsets.json")
