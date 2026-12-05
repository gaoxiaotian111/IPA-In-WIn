"""Extract complete Metal source records from Unity v22 little-endian player assets.

Run with an IPA file. Generated sources and their asset locations stay under
.build. Lengths come from Metal program records; a literal include in compressed
input is never itself treated as an independently compilable program.
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct
import zipfile

ROOT = Path(__file__).resolve().parents[1]
MARKER = b"#include <metal_stdlib>"
METAL_PLATFORM = struct.pack("<II", 1, 14)
GRAPHICS_MAGIC = bytes.fromhex("feca0df0")
COMPUTE_MAGIC = bytes.fromhex("fecaadde")


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def expand_lz4(data, size):
    out = bytearray()
    pos = 0

    def length(n):
        nonlocal pos
        if n == 15:
            while pos < len(data):
                extra = data[pos]
                pos += 1
                n += extra
                if extra != 255:
                    break
            else:
                raise ValueError("truncated LZ4 length")
        return n

    while pos < len(data):
        token = data[pos]
        pos += 1
        literals = length(token >> 4)
        if pos + literals > len(data) or len(out) + literals > size:
            raise ValueError("invalid LZ4 literal run")
        out.extend(data[pos:pos + literals])
        pos += literals
        if pos == len(data):
            break
        distance = struct.unpack_from("<H", data, pos)[0]
        pos += 2
        count = 4 + length(token & 15)
        if not 0 < distance <= len(out) or len(out) + count > size:
            raise ValueError("invalid LZ4 match")
        pattern = out[-distance:-distance + count] if count < distance else out[-distance:]
        out.extend((pattern * ((count + len(pattern) - 1) // len(pattern)))[:count])
    if len(out) != size:
        raise ValueError("LZ4 output size mismatch")
    return bytes(out)


def object_ranges(data):
    if int.from_bytes(data[8:12], "big") != 22 or data[16] or int.from_bytes(data[24:32], "big") != len(data):
        raise ValueError("expected a complete little-endian Unity v22 asset")
    start = int.from_bytes(data[32:40], "big")
    pos = data.index(0, 48) + 6
    if data[pos - 1]:
        raise ValueError("serialized type trees are unsupported")
    count = u32(data, pos)
    pos += 4
    types = []
    for _ in range(count):
        kind = struct.unpack_from("<i", data, pos)[0]
        types.append(kind)
        pos += 7 + (16 if kind == 114 else 0) + 16
    count = u32(data, pos)
    pos += 4
    entries = []
    for _ in range(count):
        pos = (pos + 3) & ~3
        oid, offset, size, type_index = struct.unpack_from("<qqIi", data, pos)
        pos += 24
        if not 0 <= type_index < len(types) or offset < 0 or start + offset + size > len(data):
            raise ValueError("invalid serialized object range")
        entries.append((start + offset, size, oid, types[type_index]))
    previous = start
    for at, size, oid, kind in sorted(entries):
        if at < previous:
            raise ValueError("overlapping serialized objects")
        if MARKER in data[previous:at]:
            yield previous, at - previous, None, None
        yield at, size, oid, kind
        previous = at + size
    if MARKER in data[previous:]:
        yield previous, len(data) - previous, None, None


def graphics_segments(data):
    # Metal platform array, followed by three nested uint arrays (offsets,
    # compressed lengths, decoded lengths) and the compressed byte vector.
    for match in re.finditer(re.escape(METAL_PLATFORM), data):
        pos = match.end()
        rows = []
        for _ in range(3):
            if pos + 8 > len(data):
                break
            outer, inner = struct.unpack_from("<II", data, pos)
            pos += 8
            if outer != 1 or not 0 < inner <= (len(data) - pos) // 4:
                break
            rows.append(struct.unpack_from(f"<{inner}I", data, pos))
            pos += 4 * inner
        if len(rows) != 3 or len(set(map(len, rows))) != 1 or pos + 4 > len(data):
            continue
        offsets, sizes, decoded_sizes = rows
        total = u32(data, pos)
        pos += 4
        if offsets[0] or not total or pos + total > len(data) or any(
            at + n != end for at, n, end in zip(offsets, sizes, (*offsets[1:], total))
        ):
            continue
        for index, (at, n, decoded) in enumerate(zip(offsets, sizes, decoded_sizes)):
            yield pos + at, n, index, expand_lz4(data[pos + at:pos + at + n], decoded)


def source_records(data, magic):
    accounted = set()
    for hit in re.finditer(re.escape(magic), data):
        if hit.start() < 4 or hit.start() + 8 > len(data):
            continue
        end = hit.start() + u32(data, hit.start() - 4)
        offset = hit.start() + u32(data, hit.start() + (4 if magic == GRAPHICS_MAGIC else 8))
        if magic == GRAPHICS_MAGIC:
            # The graphics record names the entry point before the MSL.
            offset = data.find(b"\0", offset, min(end, len(data))) + 1
        if end > len(data) or not data.startswith(MARKER, offset):
            continue
        source = data[offset:end].rstrip(b"\0")
        if b"\0" in source or not source.rstrip().endswith(b"}"):
            raise ValueError(f"invalid Metal program record at {offset}")
        accounted.add(offset)
        yield offset, source
    markers = {m.start() for m in re.finditer(re.escape(MARKER), data)}
    if markers != accounted:
        raise ValueError(f"{len(markers - accounted)} source headers without complete Metal records")


def extract(ipa, directory):
    directory.mkdir(parents=True, exist_ok=True)
    counts, assets, programs, groups = Counter(), {}, {}, {}
    with zipfile.ZipFile(ipa) as archive:
        for item in archive.infolist():
            if ".app/Data/" not in item.filename or item.is_dir():
                continue
            with archive.open(item) as file:
                header = file.read(48)
                if len(header) < 48 or int.from_bytes(header[8:12], "big") != 22:
                    continue
                data = header + file.read()
            stats = Counter(raw_headers=data.count(MARKER))
            for at, size, oid, kind in object_ranges(data):
                obj = data[at:at + size]
                if kind not in (48, 72, None):
                    if MARKER in obj:
                        raise ValueError(f"unsupported Metal-bearing Unity class {kind}")
                    continue
                covered = set()
                segments = [(0, size, 0, obj)] if kind == 72 else graphics_segments(obj)
                for block, length, index, decoded in segments:
                    covered.update(m.start() + block for m in re.finditer(re.escape(MARKER), obj[block:block + length]))
                    for offset, source in source_records(decoded, COMPUTE_MAGIC if kind == 72 else GRAPHICS_MAGIC):
                        digest = hashlib.sha256(source).hexdigest()
                        if kind == 72:
                            # These v1 compute records contain a 20-byte header:
                            # magic, version, source offset, and three u16 group dimensions.
                            head = offset - 20
                            if head < 0 or decoded[head:head + 4] != COMPUTE_MAGIC or u32(decoded, head + 4) != 1:
                                raise ValueError("unsupported Metal compute header")
                            group = struct.unpack_from("<3H", decoded, head + 12)
                            if not all(group) or group[0] * group[1] * group[2] > 1024:
                                raise ValueError("invalid compute group dimensions")
                            if list(group) not in groups.setdefault(digest, []):
                                groups[digest].append(list(group))
                        if digest not in programs:
                            (directory / (digest + ".metal")).write_bytes(source)
                            programs[digest] = []
                        programs[digest].append([item.filename, oid, at + block, index, offset])
                        stats["records"] += 1
                        if oid is None:
                            stats["unreferenced_records"] += 1
                if len(covered) != obj.count(MARKER):
                    raise ValueError(f"unaccounted raw headers in {item.filename}, object {oid}, offset {at}")
            if stats["records"] or stats["raw_headers"]:
                assets[item.filename] = dict(stats)
                counts.update(stats)
    manifest = dict(counts, unique_sources=len(programs), assets=assets, programs=programs, threadgroups=groups)
    (directory / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False), encoding="utf-8")
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ipa", type=Path)
    parser.add_argument("--out", type=Path, default=ROOT / ".build/native-shaders")
    args = parser.parse_args()
    result = extract(args.ipa, args.out)
    print(json.dumps({k: v for k, v in result.items() if k not in ("programs", "threadgroups")}, indent=2))
