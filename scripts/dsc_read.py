"""Reads bytes or C strings at unslid virtual addresses of the local dyld shared cache.

usage: dsc_read.py str ADDR [ADDR...]      print the C string at each address
       dsc_read.py hex ADDR COUNT           hex dump COUNT bytes
       dsc_read.py u64 ADDR [ADDR...]       print the 64-bit value (raw, unslid cache pointer bits)

Every file of the split cache (main, .01, .02, ...) carries its own mapping
table (dyld-1122 dyld_cache_format.h dyld_cache_header.mappingOffset/Count).
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

CACHE = Path(__file__).resolve().parents[1] / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"


def mappings():
    files = [CACHE] + sorted(CACHE.parent.glob(CACHE.name + ".*"))
    for path in files:
        if path.suffix in (".symbols", ".map", ".json", ".a2s"):
            continue
        with path.open("rb") as f:
            head = f.read(0x20)
            if not head.startswith(b"dyld_v1"):
                continue
            offset, count = struct.unpack_from("<II", head, 0x10)
            f.seek(offset)
            for _ in range(count):
                address, size, file_offset, _max, _init = struct.unpack("<QQQII", f.read(32))
                yield path, address, size, file_offset


MAPS = list(mappings())


def read(address: int, count: int) -> bytes:
    for path, start, size, file_offset in MAPS:
        if start <= address < start + size:
            with path.open("rb") as f:
                f.seek(file_offset + address - start)
                return f.read(min(count, start + size - address))
    raise SystemExit(f"{address:#x} is not mapped by the cache")


def main() -> None:
    op, values = sys.argv[1], [int(v, 0) for v in sys.argv[2:]]
    if op == "str":
        for a in values:
            data = read(a, 512)
            print(f"{a:#x}: {data.split(b'\0', 1)[0].decode('utf-8', 'replace')!r}")
    elif op == "hex":
        data = read(values[0], values[1])
        for i in range(0, len(data), 16):
            print(f"{values[0] + i:#x}: {data[i:i + 16].hex(' ')}")
    elif op == "u64":
        for a in values:
            print(f"{a:#x}: {struct.unpack('<Q', read(a, 8))[0]:#x}")
    elif op == "sel":
        # objc_msgSend$selector stubs (and selref loads): ADRP x1 + LDR x1, [x1, #imm].
        for a in values:
            print(f"{a:#x}: {stub_selector(a)}")


def plain_pointer(raw: int) -> int:
    # dyld_cache_slide_pointer3 (slide info v3) non-auth: 51-bit value whose
    # top 8 bits are the high byte; unslid target = address.
    if raw >> 63:  # authenticated: offsetFromSharedCacheBase in low 32 bits
        return 0x180000000 + (raw & 0xFFFFFFFF)
    value = raw & 0x7FFFFFFFFFFFF
    return ((value >> 43) << 56) | (value & 0x7FFFFFFFFFF)


def stub_selector(address: int) -> str:
    adrp, ldr = struct.unpack("<II", read(address, 8))
    if adrp & 0x9F000000 != 0x90000000 or ldr & 0xFFC00000 != 0xF9400000:
        return "not an ADRP/LDR selector stub"
    immlo, immhi = (adrp >> 29) & 3, (adrp >> 5) & 0x7FFFF
    imm = ((immhi << 2) | immlo) << 12
    if imm & (1 << 32):
        imm -= 1 << 33
    page = (address & ~0xFFF) + imm
    selref = page + ((ldr >> 10) & 0xFFF) * 8
    target = plain_pointer(struct.unpack("<Q", read(selref, 8))[0])
    return read(target, 256).split(b"\0", 1)[0].decode("utf-8", "replace")


if __name__ == "__main__":
    main()
