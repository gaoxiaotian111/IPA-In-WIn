"""Actual ARM64 NSString casing against pinned Unicode 16 reference data."""
import hashlib
import json
from pathlib import Path
import unicodedata

from runtime.engine import Runtime, RuntimeFailure


# Union of UnicodeData 16.0.0 simple-case entries and the unconditional entries
# in SpecialCasing 16.0.0. Separators disable cross-character Final_Sigma context.
# Expected hashes were generated from those independent Unicode source files.
CASE_RANGES = (
    (65, 90), (97, 122), (181, 181), (192, 214), (216, 246), (248, 311), (313, 396), (398, 425),
    (428, 441), (444, 445), (447, 447), (452, 544), (546, 563), (570, 596), (598, 599), (601, 601),
    (603, 604), (608, 609), (611, 614), (616, 620), (623, 623), (625, 626), (629, 629), (637, 637),
    (640, 640), (642, 643), (647, 652), (658, 658), (669, 670), (837, 837), (880, 883), (886, 887),
    (891, 893), (895, 895), (902, 902), (904, 906), (908, 908), (910, 929), (931, 977), (981, 1013),
    (1015, 1019), (1021, 1153), (1162, 1327), (1329, 1366), (1377, 1415), (4256, 4293),
    (4295, 4295), (4301, 4301), (4304, 4346), (4349, 4351), (5024, 5109), (5112, 5117),
    (7296, 7306), (7312, 7354), (7357, 7359), (7545, 7545), (7549, 7549), (7566, 7566),
    (7680, 7835), (7838, 7838), (7840, 7957), (7960, 7965), (7968, 8005), (8008, 8013),
    (8016, 8023), (8025, 8025), (8027, 8027), (8029, 8029), (8031, 8061), (8064, 8116),
    (8118, 8124), (8126, 8126), (8130, 8132), (8134, 8140), (8144, 8147), (8150, 8155),
    (8160, 8172), (8178, 8180), (8182, 8188), (8486, 8486), (8490, 8491), (8498, 8498),
    (8526, 8526), (8544, 8575), (8579, 8580), (9398, 9449), (11264, 11376), (11378, 11379),
    (11381, 11382), (11390, 11491), (11499, 11502), (11506, 11507), (11520, 11557),
    (11559, 11559), (11565, 11565), (42560, 42605), (42624, 42651), (42786, 42799),
    (42802, 42863), (42873, 42887), (42891, 42893), (42896, 42900), (42902, 42926),
    (42928, 42957), (42960, 42961), (42966, 42972), (42997, 42998), (43859, 43859),
    (43888, 43967), (64256, 64262), (64275, 64279), (65313, 65338), (65345, 65370),
    (66560, 66639), (66736, 66771), (66776, 66811), (66928, 66938), (66940, 66954),
    (66956, 66962), (66964, 66965), (66967, 66977), (66979, 66993), (66995, 67001),
    (67003, 67004), (68736, 68786), (68800, 68850), (68944, 68965), (68976, 68997),
    (71840, 71903), (93760, 93823), (125184, 125251))
EXPECTED = {1: "ebf4e5bfa25fea767345d4a2a0e93c878284d750e7f422da773b856f1048bec0",
            0: "f6e2d12f6f803b2406cd53588d962e24d6282a8501f06472c4c9bee0651c65d4"}


def run_checks(apps):
    ipa = Path(apps) / "ProbeDynamic.ipa"
    runtime = Runtime(ipa)
    checks = []
    try:
        runtime.start()

        def invoke(name, *args):
            address = runtime.loader.export(runtime.loader.main, "_ProbeStrings" + name)
            assert address, name
            return runtime.call(address, args)

        def text(value):
            data = value.encode("utf-8") + b"\0"
            address = runtime.allocate(len(data))
            runtime.uc.mem_write(address, data)
            return address

        def converted(source, upper):
            pointer = text(source)
            result = runtime.cstring(invoke("Case", pointer, upper))
            assert runtime.cstring(pointer) == source
            return result

        assert invoke("Availability") == 3
        assert converted("", 1) == ""
        for source, upper, lower in (("Abc 123_!?", "ABC 123_!?", "abc 123_!?"),
                                     ("中文🙂𠀀", "中文🙂𠀀", "中文🙂𠀀"),
                                     ("Straße ﬃ", "STRASSE FFI", "straße ﬃ"),
                                     ("ǅ 𐐀𐐨", "Ǆ 𐐀𐐀", "ǆ 𐐨𐐨")):
            assert converted(source, 1) == upper
            assert converted(source, 0) == lower
        assert runtime.cstring(invoke("Constant")) == "STRASSE 中文 ΟΣ"
        obj = invoke("Result", text("İ🙂"), 0)
        assert runtime.cstring(invoke("Bytes", obj)) == "i\u0307🙂"
        assert invoke("Length", obj) == 4  # Two BMP code points plus one UTF-16 surrogate pair.
        checks.append({"check": "actual ARM64 NSString calls preserve CJK/emoji, expand sharp-s and ligatures, handle supplementary casing and UTF-16 result length", "passed": True})

        for source, expected in (("ΟΣ", "ος"), ("ΟΣΑ", "οσα"), ("Σ", "σ"),
                                 ("AΣ\u0301", "aς\u0301"), ("AΣ\u0301B", "aσ\u0301b"),
                                 ("AΣ'B", "aσ'b"), ("AΣ!B", "aς!b")):
            assert converted(source, 0) == expected, source
        assert converted("iı Iİ", 1) == "II Iİ"
        assert converted("iı Iİ", 0) == "iı ii\u0307"
        for upper in (0, 1):
            try:
                invoke("Locale", text("iI"), upper)
                raise AssertionError("Turkish locale casing silently used default mappings")
            except RuntimeFailure as exc:
                assert "locale-specific" in str(exc)
        checks.append({"check": "Final_Sigma context honors combining marks and case-ignorable apostrophes; default Turkish-I rules are distinct from explicitly unsupported locale casing", "passed": True})

        assert unicodedata.unidata_version == "16.0.0", "Re-audit Unicode reference before changing the bundled runtime"
        corpus = "".join(chr(cp) + "|" for first, last in CASE_RANGES for cp in range(first, last + 1))
        assert len(corpus) == 2981 * 2
        assert hashlib.sha256(corpus.encode()).hexdigest() == "16052a8aebd47ee8dc57d4e24f4e79607cf33ba65be4378ed8793b49be1dff24"
        for upper, expected in EXPECTED.items():
            assert hashlib.sha256(converted(corpus, upper).encode()).hexdigest() == expected
        checks.append({"check": "all 2981 Unicode 16 case-table input scalars match independent UnicodeData/SpecialCasing reference hashes through ARM64 NSString calls", "passed": True})
        report = runtime.foundation_strings.report()
    finally:
        runtime.close()

    configured = Runtime(ipa, locale_identifier="tr_TR")
    try:
        configured.start()
        source = configured.allocate(4)
        configured.uc.mem_write(source, b"iI\0")
        address = configured.loader.export(configured.loader.main, "_ProbeStringsCase")
        assert configured.cstring(configured.call(address, (source, 1))) == "II"
        assert configured.cstring(configured.call(address, (source, 0))) == "ii"
    finally:
        configured.close()
    checks.append({"check": "ordinary uppercaseString/lowercaseString remain locale-independent even when the app NSLocale is tr_TR", "passed": True})
    return {"passed": True, "checks": checks, "implementation": report, "reference_hashes": EXPECTED,
            "version_comparison": {"reference": "Unicode 14.0.0", "upper_changed_entries": 27, "lower_changed_entries": 27,
                                   "note": "Unicode tables differ by release; this is not a claim that every iOS uses either version"},
            "sources": ["https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt",
                        "https://www.unicode.org/Public/16.0.0/ucd/SpecialCasing.txt",
                        "https://github.com/apple-oss-distributions/CF/blob/main/CFString.c"]}


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    result = run_checks(project / "app" / "apps")
    output = project / ".build" / "reports" / "strings.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("PASS:", len(result["checks"]), "Unicode NSString checks; saved .build/reports/strings.json")
