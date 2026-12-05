"""Lists the Metal / CAMetalLayer API an App binary actually references.

Reads the App's Mach-O images from the IPA (read-only), collects their
Objective-C selector names (__objc_methname) and intersects them with the
selectors declared in the SDK's Metal and CAMetalLayer headers, grouped by
the header that declares them. Also lists referenced C functions (MTL*).
The checklist drives the guest Metal implementation (IPAShim Metal.m).

usage: metal_api_inventory.py IPA [--out FILE]
"""
from __future__ import annotations

import argparse
import re
import struct
import sys
import zipfile
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_samples import SDK  # noqa: E402

HEADERS = [SDK / "System/Library/Frameworks/Metal.framework/Headers",
           SDK / "System/Library/Frameworks/QuartzCore.framework/Headers/CAMetalLayer.h"]


def declared_selectors() -> dict[str, set[str]]:
    by_header: dict[str, set[str]] = defaultdict(set)
    files = []
    for h in HEADERS:
        files += sorted(h.glob("*.h")) if h.is_dir() else [h]
    method = re.compile(r"^\s*[-+]\s*\([^;{]*?\)\s*([^;{]+?)\s*(?:API_|NS_|MTL_|__|;|\{)", re.M)
    prop = re.compile(r"^\s*@property\s*(\(([^)]*)\))?\s*[^;]*?[\s\*](\w+)\s*(?:API_|NS_|MTL_|__|;)", re.M)
    for f in files:
        # SDK documentation repeats @property on its own line. Matching from
        # that comment swallows the real declaration, including getter=.
        text = re.sub(r"/\*.*?\*/|//[^\n]*", "", f.read_text(encoding="utf-8", errors="replace"), flags=re.S)
        for m in method.finditer(text):
            body = m.group(1)
            parts = re.findall(r"(\w+)\s*:", body)
            sel = "".join(p + ":" for p in parts) if parts else body.split()[0]
            by_header[f.name].add(sel)
        for m in prop.finditer(text):
            attrs, name = m.group(2) or "", m.group(3)
            getter = re.search(r"getter\s*=\s*(\w+)", attrs)
            by_header[f.name].add(getter.group(1) if getter else name)
            if "readonly" not in attrs:
                by_header[f.name].add("set" + name[0].upper() + name[1:] + ":")
    return by_header


def macho_strings(data: bytes, segname: bytes, sectname: bytes) -> set[str]:
    if struct.unpack_from("<I", data, 0)[0] != 0xFEEDFACF:
        return set()
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off, out = 32, set()
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + i * 80
                sect, seg = data[s:s + 16].rstrip(b"\0"), data[s + 16:s + 32].rstrip(b"\0")
                if seg == segname and sect == sectname:
                    size_, offset = struct.unpack_from("<QI", data, s + 40)
                    for name in data[offset:offset + size_].split(b"\0"):
                        if name:
                            out.add(name.decode("utf-8", "replace"))
        off += size
    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("ipa")
    ap.add_argument("--out", default=str(ROOT / ".build/reports/metal-api-inventory.txt"))
    args = ap.parse_args()
    selectors, symbols = set(), set()
    with zipfile.ZipFile(args.ipa) as z:
        for name in z.namelist():
            if not name.startswith("Payload/") or name.endswith("/"):
                continue
            head = z.open(name).read(4)
            if head != b"\xcf\xfa\xed\xfe":
                continue
            data = z.read(name)
            selectors |= macho_strings(data, b"__TEXT", b"__objc_methname")
            symbols |= {s for s in re.findall(rb"_(MTL\w+|CAMetal\w+)\0", data)}
    declared = declared_selectors()
    lines = [f"# Metal API referenced by {Path(args.ipa).name}", ""]
    total = 0
    for header in sorted(declared):
        used = sorted(declared[header] & selectors)
        if not used:
            continue
        total += len(used)
        lines.append(f"## {header} ({len(used)})")
        lines += [f"- {s}" for s in used]
        lines.append("")
    lines.append(f"## C symbols ({len(symbols)})")
    lines += [f"- {s.decode()}" for s in sorted(symbols)]
    lines.insert(1, f"{total} selectors declared by Metal/CAMetalLayer headers; selector names can be shared with other classes.")
    Path(args.out).write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(args.out, total)


if __name__ == "__main__":
    main()
