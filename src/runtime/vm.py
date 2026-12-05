"""Darwin anonymous VM mappings backed by actual Unicorn pages.

The 16 KiB guest page size matches getpagesize()/hw.pagesize. File-backed
mapping, Mach purgable objects, JIT entitlement policy and shared processes
are not implemented. Imported images and bridge-owned arenas are protected
from replacement; only mappings created here can be modified or removed.

Semantics: iPhoneOS16.5 SDK sys/mman.h and Apple's xnu/bsd/kern/kern_mman.c,
plus xnu/bsd/man/man2/{mmap,munmap,mprotect,madvise}.2.
"""
from dataclasses import dataclass, replace

from unicorn import UcError


PAGE_SIZE = 16384
IMPORTS = frozenset(("_mmap", "_mmap$UNIX2003", "_munmap", "_munmap$UNIX2003",
                     "_mprotect", "_mprotect$UNIX2003", "_madvise"))
MAP_SHARED, MAP_PRIVATE, MAP_FIXED, MAP_ANON = 1, 2, 0x10, 0x1000
MIN_ADDRESS, MAX_ADDRESS = 0x10000, 1 << 47
VALID_FLAGS = (MAP_SHARED | MAP_PRIVATE | MAP_FIXED | 0x20 | 0x40 | 0x80 |
               0x100 | 0x200 | 0x400 | 0x800 | MAP_ANON | 0x2000 | 0x4000 |
               0x20000 | 0x40000 | 0x80000)
SUPPORTED_FLAGS = MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANON | 0x40 | 0x80 | 0x200 | 0x400 | 0x40000


class VMError(Exception):
    def __init__(self, number):
        self.number = number


@dataclass(frozen=True)
class Region:
    start: int
    end: int
    prot: int
    flags: int
    tag: int = 0
    advice: int = 0


class VirtualMemory:
    def __init__(self, runtime, reserved=(), limit=512 * 1024 * 1024):
        self.runtime = runtime
        self.reserved = tuple(reserved)
        self.limit = limit
        self.base, self.end = 0x6400000000, 0x6800000000
        self.regions = []
        self.mapped_bytes = 0
        self.peak_bytes = 0
        self.discarded_bytes = 0

    @staticmethod
    def aligned_range(address, length, *, aligned=True, zero=False):
        if aligned and address % PAGE_SIZE or length == 0 and not zero:
            raise VMError(22)
        end = address + length
        if address < MIN_ADDRESS or end > MAX_ADDRESS or end < address:
            raise VMError(22)
        start = address & -PAGE_SIZE
        return start, (end + PAGE_SIZE - 1) & -PAGE_SIZE

    def covering(self, start, end):
        cursor = start
        for region in self.regions:
            if region.end <= cursor:
                continue
            if region.start > cursor:
                return False
            cursor = region.end
            if cursor >= end:
                return True
        return start == end

    def blocked(self, start, end, replace_owned=False):
        if any(left < end and start < right for left, right in self.reserved):
            return True
        for left, right, _ in self.runtime.uc.mem_regions():
            right += 1  # Unicorn exposes inclusive ends.
            if left < end and start < right:
                if not replace_owned or not self.covering(max(start, left), min(end, right)):
                    return True
        return False

    def choose_address(self, length, hint):
        if hint:
            hint &= -PAGE_SIZE
            if MIN_ADDRESS <= hint and hint + length <= MAX_ADDRESS and not self.blocked(hint, hint + length):
                return hint
        cursor = self.base
        occupied = [(left, right + 1) for left, right, _ in self.runtime.uc.mem_regions()]
        for left, right in sorted(occupied + list(self.reserved)):
            if right <= cursor:
                continue
            if left >= cursor + length:
                break
            cursor = (max(cursor, right) + PAGE_SIZE - 1) & -PAGE_SIZE
        if cursor + length > self.end:
            raise VMError(12)
        return cursor

    def set_regions(self, regions):
        merged = []
        for region in sorted(regions, key=lambda item: item.start):
            if (merged and merged[-1].end == region.start
                    and replace(merged[-1], start=region.start, end=region.end) == region):
                merged[-1] = replace(merged[-1], end=region.end)
            else:
                merged.append(region)
        self.regions = merged
        self.mapped_bytes = sum(region.end - region.start for region in merged)
        self.peak_bytes = max(self.peak_bytes, self.mapped_bytes)

    def change_regions(self, start, end, transform=None):
        updated = []
        for region in self.regions:
            if region.end <= start or region.start >= end:
                updated.append(region)
                continue
            if region.start < start:
                updated.append(replace(region, end=start))
            if transform:
                updated.append(transform(replace(region, start=max(start, region.start), end=min(end, region.end))))
            if region.end > end:
                updated.append(replace(region, start=end))
        self.set_regions(updated)

    def unmap_owned(self, start, end):
        for region in self.regions:
            left, right = max(start, region.start), min(end, region.end)
            if left < right:
                self.runtime.uc.mem_unmap(left, right - left)
        self.change_regions(start, end)

    def mmap(self, address, length, prot, flags, fd, offset):
        prot &= 0xFFFFFFFF
        flags &= 0xFFFFFFFF
        fd &= 0xFFFFFFFF
        if not length or length >= 1 << 63 or prot & ~7 or flags & ~VALID_FLAGS or not flags & 3:
            raise VMError(22)
        if flags & ~SUPPORTED_FLAGS:
            raise VMError(45)
        if not flags & MAP_ANON:
            if offset % PAGE_SIZE:
                raise VMError(22)
            if fd not in self.runtime.filesystem.descriptors:
                raise VMError(9)
            raise VMError(45)
        # MAP_ANON ignores the file offset. fd carries a Mach VM tag, or -1.
        if fd != 0xFFFFFFFF and fd & 0x00FFFFFF:
            raise VMError(45 if fd & 2 else 22)
        size = (length + PAGE_SIZE - 1) & -PAGE_SIZE
        if flags & MAP_FIXED:
            start, end = self.aligned_range(address, size)
            if self.blocked(start, end, replace_owned=True):
                raise VMError(13)
        else:
            start = self.choose_address(size, address)
            end = start + size
        overlap = sum(max(0, min(end, region.end) - max(start, region.start)) for region in self.regions)
        if self.mapped_bytes - overlap + size > self.limit:
            raise VMError(12)
        if flags & MAP_FIXED:
            self.unmap_owned(start, end)
        # XNU implies read access for write and execute mappings on ARM64.
        actual_prot = prot | (1 if prot & 6 else 0)
        self.runtime.uc.mem_map(start, size, actual_prot)
        self.set_regions(self.regions + [Region(start, end, actual_prot, flags & ~MAP_FIXED,
                                               0 if fd == 0xFFFFFFFF else fd >> 24)])
        return start

    def munmap(self, address, length):
        start, end = self.aligned_range(address, length)
        if self.blocked(start, end, replace_owned=True):
            raise VMError(13)
        # Like mach_vm_deallocate, holes in a valid user range are harmless.
        self.unmap_owned(start, end)
        return 0

    def mprotect(self, address, length, prot):
        start, end = self.aligned_range(address, length, zero=True)
        if prot & ~7:
            raise VMError(45)
        if not length:
            return 0
        if not self.covering(start, end):
            raise VMError(12)
        actual_prot = prot | (1 if prot & 6 else 0)
        self.runtime.uc.mem_protect(start, end - start, actual_prot)
        self.change_regions(start, end, lambda region: replace(region, prot=actual_prot))
        return 0

    def madvise(self, address, length, advice):
        start, end = self.aligned_range(address, length, aligned=False, zero=True)
        if advice not in range(11):
            raise VMError(22)
        if advice in (6, 9, 10):  # wiring, reuse query and privileged pageout
            raise VMError(45)
        if not length:
            return 0
        if not self.covering(start, end):
            raise VMError(22)
        if advice in (5, 7):
            # FREE permits immediate discard; zero actual backing, keeping
            # the virtual range and permissions valid for subsequent reuse.
            zeros = bytes(65536)
            for offset in range(start, end, len(zeros)):
                self.runtime.uc.mem_write(offset, zeros[:min(end - offset, len(zeros))])
            self.discarded_bytes += end - start
        self.change_regions(start, end, lambda region: replace(region, advice=advice))
        return 0

    def handle(self, name, args):
        if name not in IMPORTS:
            return False
        function = name.split("$")[0][1:]
        count = {"mmap": 6, "munmap": 2, "mprotect": 3, "madvise": 3}[function]
        try:
            result = getattr(self, function)(*args[:count])
        except VMError as exc:
            self.runtime.posix.errno(exc.number)
            result = -1
        except (UcError, MemoryError):
            self.runtime.posix.errno(12)
            result = -1
        self.runtime.return_integer(result)
        return True

    def report(self):
        return {"page_size": PAGE_SIZE, "budget_bytes": self.limit, "mapped_bytes": self.mapped_bytes,
                "peak_bytes": self.peak_bytes, "discarded_bytes": self.discarded_bytes,
                "regions": [{"start": hex(item.start), "end": hex(item.end), "protection": item.prot,
                             "flags": hex(item.flags), "tag": item.tag, "advice": item.advice} for item in self.regions]}
