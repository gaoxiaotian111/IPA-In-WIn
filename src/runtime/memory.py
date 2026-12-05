"""Guest C heap with bounded growth and reusable aligned allocations."""
from collections import defaultdict


class GuestHeap:
    def __init__(self, uc, base=0x6100000000, limit=1024 * 1024 * 1024):
        self.uc, self.base, self.limit = uc, base, limit
        self.cursor = base
        self.mapped_end = base
        self.blocks = {}
        self.free_bins = defaultdict(list)

    def allocate(self, size, alignment=16, zero=False):
        if size < 0 or size > self.limit or alignment < 8 or alignment & (alignment - 1):
            return 0
        alignment = max(16, alignment)
        capacity = (max(1, size) + 15) & ~15
        key = capacity, alignment
        reused = bool(self.free_bins[key])
        if reused:
            address = self.free_bins[key].pop()
        else:
            address = (self.cursor + alignment - 1) & -alignment
            end = address + capacity
            if end > self.base + self.limit:
                return 0
            if end > self.mapped_end:
                mapped_end = (end + 65535) & ~65535
                self.uc.mem_map(self.mapped_end, mapped_end - self.mapped_end)
                self.mapped_end = mapped_end
            self.cursor = end
        self.blocks[address] = (size, capacity, alignment)
        if zero and reused:
            for offset in range(0, size, 65536):
                self.uc.mem_write(address + offset, bytes(min(65536, size - offset)))
        return address

    def free(self, address):
        if not address:
            return
        if address not in self.blocks:
            raise ValueError(f"Invalid/double free of guest pointer 0x{address:x}")
        _, capacity, alignment = self.blocks.pop(address)
        self.free_bins[capacity, alignment].append(address)

    def realloc(self, address, size):
        if not address:
            return self.allocate(size)
        if address not in self.blocks:
            raise ValueError("realloc received an unknown guest pointer")
        old_size, capacity, alignment = self.blocks[address]
        if size <= capacity:
            self.blocks[address] = (size, capacity, alignment)
            return address
        destination = self.allocate(size, alignment)
        if not destination:
            return 0
        for offset in range(0, old_size, 65536):
            length = min(65536, old_size - offset)
            self.uc.mem_write(destination + offset, bytes(self.uc.mem_read(address + offset, length)))
        self.free(address)
        return destination

    def report(self):
        return {"mapped_bytes": self.mapped_end - self.base, "live_allocations": len(self.blocks),
                "live_bytes": sum(block[0] for block in self.blocks.values())}
