"""Summarize a profile written by `ipa-runner --profile FILE`.

    python scripts/profile_report.py FILE [--from SECONDS] [--to SECONDS] [--top N] [--code GUEST_PC]

Samples are one per thread per millisecond; one sample stands for all the periods
in which its thread did not run. A sample's category comes from its
innermost frames: translated guest code, dynarmic translation, a named host
function, or a wait in the kernel.
"""
import argparse
import bisect
from collections import Counter, defaultdict
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


class Profile:
    def __init__(self, path):
        data = Path(path).read_bytes()
        assert data[:8] in (b"IPAPROF1", b"IPAPROF2")
        at = 8

        def numbers(count):
            nonlocal at
            values = struct.unpack_from(f"<{count}Q", data, at)
            at += 8 * count
            return values

        def text():
            nonlocal at
            size, = numbers(1)
            value = data[at:at + size].decode("utf8", "replace")
            at += size
            return value

        self.threads = {}
        for _ in range(numbers(1)[0]):
            ident, pid, tid = numbers(3)
            self.threads[ident] = (pid, text().strip("\0") or f"thread-{ident}")
        count, = numbers(1)
        self.blocks = list(struct.iter_unpack("<5Q", data[at:at + 40 * count]))
        at += 40 * count
        self.samples = []
        for _ in range(numbers(1)[0]):
            time_us, thread, frames = struct.unpack_from("<3Q", data, at)
            at += 24
            ticks, frames = frames >> 32 or 1, frames & 0xFFFFFFFF
            self.samples.append((time_us, thread, struct.unpack_from(f"<{frames}Q", data, at), ticks))
            at += 8 * frames
        self.names = {}
        for _ in range(numbers(1)[0]):
            address, = numbers(1)
            self.names[address] = text()
        # Host code of the blocks with the most samples: {start: bytes}.
        self.code = {}
        for _ in range(numbers(1)[0] if at < len(data) else 0):
            start, size = numbers(2)
            self.code[start] = data[at:at + size]
            at += size
        # (start, time, size, pc), searched by host address.
        self.index = sorted((start, time_us, size, location & 0x00FFFFFFFFFFFFFF) for start, size, location, time_us, _ in self.blocks)
        self.starts = [row[0] for row in self.index]

    def guest_pc(self, address, time_us):
        at = bisect.bisect_right(self.starts, address) - 1
        while at >= 0 and self.starts[at] + 65536 > address:
            start, emitted, size, pc = self.index[at]
            if emitted <= time_us and start <= address < start + size:
                return pc
            at -= 1
        return None


WAITS = ("NtWait", "ZwWait", "NtDelay", "ZwDelay", "NtSignalAndWait", "NtRemoveIoCompletion", "ZwRemoveIoCompletion")


def classify(profile, time_us, frames):
    """Return (category, detail, guest pc of the innermost translated frame)."""
    leaf = frames[0]
    pc = profile.guest_pc(leaf, time_us)
    if pc is not None:
        return "guest code", None, pc
    names = [profile.names.get(address, "") for address in frames]
    for address in frames[1:]:
        pc = profile.guest_pc(address, time_us)
        if pc is not None:
            break
    joined = " ".join(names)
    if not names[0] and len(frames) == 1:
        return "jit dispatcher", None, pc
    if any(word in names[0] for word in WAITS):
        return "wait", next((name.split("!", 1)[-1] for name in names if "ipa::" in name and "wait" not in name.split("ipa::", 1)[0]), names[0]), pc
    own = next((name for name in names if name.startswith("ipa") and "Dynarmic" not in name), "")
    if "Dynarmic" in joined and any(word in joined for word in ("GetBasicBlock", "GetBlock", "GetCurrentBlock", "A64::Translate", "EmitX64", "Optimization::", "RegAlloc", "Xbyak")):
        return "translation", next((name for name in names if "Dynarmic" in name), ""), pc
    detail = next((name.split("!", 1)[-1] for name in names if "ipa::" in name), own or names[0])
    if any(word in names[0] for word in WAITS):
        return "wait", detail, pc
    if "MetalGraphics" in joined or "metal_call" in joined or "D3D12Surface" in joined:
        return "graphics", detail, pc
    if not names[0]:
        return "jit helper", detail, pc
    return "host", detail, pc


def print_code(profile, wanted, begin, end):
    """The host instructions of the blocks of one guest address, with their samples."""
    import capstone
    heat = Counter(frames[0] for time_us, _, frames, _ in profile.samples if begin <= time_us < end)
    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    for start, _, size, pc in profile.index:
        if pc != wanted or start not in profile.code:
            continue
        counts = [(address, n) for address, n in heat.items() if start <= address < start + size]
        total = sum(n for _, n in counts)
        print(f"guest 0x{pc:x}: {size} bytes at 0x{start:x}, {total} samples")
        lines = list(decoder.disasm(profile.code[start], start))
        for line in lines:
            n = sum(count for address, count in counts if line.address <= address < line.address + line.size)
            print(f"{100 * n / total if total else 0:6.1f}%  {line.address - start:5x}  {line.mnemonic} {line.op_str}")


def print_timeline(profile, begin, end, step, threads):
    """The busiest threads of every step, with what each of them did most."""
    slots = defaultdict(lambda: defaultdict(Counter))
    totals = defaultdict(Counter)
    for time_us, thread, frames, ticks in profile.samples:
        if not begin <= time_us < end:
            continue
        category, detail, pc = classify(profile, time_us, frames)
        slot = int(time_us / 1e6 / step)
        totals[slot][thread] += ticks
        if category != "wait":
            slots[slot][thread][detail.split("(")[0][-34:] if detail else f"{category} {pc >> 12:x}000" if pc else category] += ticks
    for slot in sorted(totals):
        # A thread that runs all the time has the most samples of the step.
        whole = max(totals[slot].values())
        rows = sorted(slots[slot].items(), key=lambda item: -sum(item[1].values()))[:threads]
        print(f"{slot * step:6.1f}s " + " | ".join(
            f"{profile.threads[thread][1][:18]}#{thread} {100 * sum(work.values()) / whole:.0f}%: " + ", ".join(f"{key} {100 * n / whole:.0f}" for key, n in work.most_common(2))
            for thread, work in rows if sum(work.values()) > whole / 20))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("file")
    parser.add_argument("--from", dest="begin", type=float, default=0)
    parser.add_argument("--to", dest="end", type=float, default=1e9)
    parser.add_argument("--top", type=int, default=18)
    parser.add_argument("--threads", type=int, default=8)
    parser.add_argument("--code", type=lambda text: int(text, 16), help="show the host code of the block at this guest address")
    parser.add_argument("--timeline", type=float, metavar="SECONDS", help="show the busiest threads of every step of this length")
    options = parser.parse_args()
    profile = Profile(options.file)
    begin, end = options.begin * 1e6, options.end * 1e6
    if options.code:
        return print_code(profile, options.code, begin, end)
    if options.timeline:
        return print_timeline(profile, begin, end, options.timeline, options.threads)
    by_thread = defaultdict(Counter)
    details = defaultdict(Counter)
    guest = defaultdict(Counter)
    for time_us, thread, frames, ticks in profile.samples:
        if not begin <= time_us < end:
            continue
        category, detail, pc = classify(profile, time_us, frames)
        by_thread[thread][category] += ticks
        if detail:
            details[thread][category + ": " + detail[:110]] += ticks
        if category == "guest code":
            guest[thread][pc] += ticks
    busy = lambda counts: sum(n for key, n in counts.items() if key != "wait")
    for thread in sorted(by_thread, key=lambda t: -busy(by_thread[t]))[:options.threads]:
        counts = by_thread[thread]
        total = sum(counts.values())
        pid, name = profile.threads[thread]
        print(f"\n== pid {pid} #{thread} {name}: {total} samples, busy {100 * busy(counts) / total:.0f}%")
        print("   " + "  ".join(f"{key} {100 * n / total:.1f}%" for key, n in counts.most_common()))
        for key, n in details[thread].most_common(options.top):
            print(f"   {100 * n / total:5.1f}%  {key}")
        pages = Counter()
        for pc, n in guest[thread].items():
            pages[pc] += n
        print("   hottest guest blocks: " + ", ".join(f"0x{pc:x} {100 * n / total:.1f}%" for pc, n in pages.most_common(options.top)))
    blocks = [row for row in profile.blocks if begin <= row[3] < end]
    unique = {row[2] for row in blocks}
    print(f"\ntranslated blocks: {len(blocks)}, unique guest locations: {len(unique)}, host code {sum(row[1] for row in blocks) / 1048576:.1f} MiB")
    per_thread = Counter(row[4] for row in blocks)
    for thread, n in per_thread.most_common(8):
        print(f"   {n:8d}  pid {profile.threads[thread][0]} #{thread} {profile.threads[thread][1]}")


if __name__ == "__main__":
    main()
