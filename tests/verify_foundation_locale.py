"""SDK-built NSLocale methods and data symbols with deterministic settings."""
import json
from pathlib import Path

from runtime.engine import Runtime, RuntimeFailure


KEYS = ("kCFLocaleIdentifierKey", "kCFLocaleLanguageCodeKey", "kCFLocaleCountryCodeKey",
        "kCFLocaleScriptCodeKey", "kCFLocaleVariantCodeKey")
SYMBOLS = ("_NSLocaleIdentifier", "_NSLocaleLanguageCode", "_NSLocaleCountryCode",
           "_NSLocaleScriptCode", "_NSLocaleVariantCode")


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    runtime = Runtime(ipa)
    checks = []
    try:
        runtime.start()

        def invoke(name, *args):
            address = runtime.loader.export(runtime.loader.main, "_ProbeFoundationLocale" + name)
            assert address, name
            return runtime.call(address, args)

        def cstring(value):
            data = value.encode() + b"\0"
            address = runtime.allocate(len(data))
            runtime.uc.mem_write(address, data)
            return address

        def text(value):
            return runtime.cstring(value) if value else None

        def values(locale):
            return [text(invoke("Component", locale, index)) for index in range(5)]

        for index, (symbol, expected) in enumerate(zip(SYMBOLS, KEYS)):
            assert text(invoke("Key", index)) == expected
            records = [binding for binding in runtime.image.binding_records() if binding.symbol == symbol]
            assert records, symbol
            for binding in records:
                storage = runtime.read64(binding.address)
                obj = runtime.read64(storage)
                assert runtime.string(obj) == expected
                assert runtime.class_of(obj) == runtime.native_class("NSString")
                assert storage not in runtime.imports and obj not in runtime.imports
        assert invoke("Methods") == 15
        checks.append({"check": "five SDK NSLocale global pointers reference NSString objects with Apple's actual CF key values; method availability matches the implemented subset", "passed": True})

        current = invoke("Current", 0)
        updating = invoke("Current", 1)
        system = invoke("Current", 2)
        assert current == invoke("Current", 0) and updating == invoke("Current", 1) and system == invoke("Current", 2)
        assert values(current) == values(updating) == ["en_US", "en", "US", None, None]
        assert values(system) == ["", None, None, None, None]
        assert runtime.report()["foundation_locale"]["identifier"] == "en_US"
        checks.append({"check": "current and autoupdating locales use fixed en_US defaults; system locale has the empty root identifier", "passed": True})

        cases = (("zh_Hant_TW", ["zh_Hant_TW", "zh", "TW", "Hant", None]),
                 ("en_US_POSIX", ["en_US_POSIX", "en", "US", None, "POSIX"]),
                 ("sr_Latn_RS", ["sr_Latn_RS", "sr", "RS", "Latn", None]),
                 ("fr", ["fr", "fr", None, None, None]),
                 ("es_419", ["es_419", "es", "419", None, None]),
                 ("", ["", None, None, None, None]))
        for identifier, expected in cases:
            for instance in (0, 1):
                locale = invoke("Create", cstring(identifier), instance)
                assert values(locale) == expected, (identifier, values(locale))
                for index, key in enumerate(KEYS):
                    assert text(invoke("Object", locale, index)) == expected[index]
                    assert text(invoke("Literal", locale, cstring(key))) == expected[index]
        assert values(current) == ["en_US", "en", "US", None, None]
        checks.append({"check": "class and instance construction expose language, region, script and variant consistently through properties, exported keys and equivalent literal keys", "passed": True})

        for operation in (lambda: invoke("Create", 0, 0),
                          lambda: invoke("Create", cstring("en_US@calendar=gregorian"), 1),
                          lambda: invoke("Literal", current, cstring("kCFLocaleCalendarKey")),
                          lambda: invoke("Display", current)):
            try:
                operation()
                raise AssertionError("Unsupported locale operation silently succeeded")
            except RuntimeFailure:
                pass
        checks.append({"check": "nil identifiers, ICU keywords, unimplemented database keys and display names fail explicitly", "passed": True})
    finally:
        runtime.close()

    configured = Runtime(ipa, locale_identifier="zh_Hant_TW")
    try:
        configured.start()
        address = configured.loader.export(configured.loader.main, "_ProbeFoundationLocaleCurrent")
        method = configured.loader.export(configured.loader.main, "_ProbeFoundationLocaleComponent")
        obj = configured.call(address, (0,))
        assert configured.cstring(configured.call(method, (obj, 0))) == "zh_Hant_TW"
        assert configured.cstring(configured.call(method, (obj, 2))) == "TW"
        assert configured.report()["foundation_locale"]["identifier"] == "zh_Hant_TW"
    finally:
        configured.close()
    checks.append({"check": "a second Runtime can select a different deterministic locale without modifying the default or consulting host settings", "passed": True})
    return {"passed": True, "checks": checks, "reference_keys": KEYS,
            "sources": ["https://github.com/apple-oss-distributions/CF/blob/main/CFLocaleKeys.c",
                        "https://github.com/apple-oss-distributions/CF/blob/main/CFLocale.c",
                        "https://github.com/swiftlang/swift-corelibs-foundation/blob/main/Sources/Foundation/NSLocale.swift"],
            "scope": "fixed NSLocale identifier and component subset; not C setlocale, full ICU or host language integration"}


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    result = run_checks(root / "app" / "apps")
    output = root / ".build" / "reports" / "foundation-locale.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "Foundation locale checks; saved .build/reports/foundation-locale.json")
