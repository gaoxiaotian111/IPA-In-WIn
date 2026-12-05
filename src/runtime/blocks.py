"""Copy and dispose Clang Blocks and forwarded byref captures."""
import struct


class BlockBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.blocks = {}
        self.byrefs = {}

    def flags(self, address, offset=8):
        return struct.unpack("<I", self.runtime.uc.mem_read(address + offset, 4))[0]

    def set_flags(self, address, value, offset=8):
        self.runtime.uc.mem_write(address + offset, struct.pack("<I", value))

    def copy(self, address):
        if not address:
            return 0
        runtime = self.runtime
        flags = self.flags(address)
        if flags & (1 << 28):
            return address
        if address in self.blocks:
            self.blocks[address] += 1
            return address
        descriptor = runtime.read64(address + 24)
        size = runtime.read64(descriptor + 8)
        if not 32 <= size <= 1024 * 1024:
            raise ValueError("Invalid Block descriptor size")
        copied = runtime.posix.heap.allocate(size)
        runtime.uc.mem_write(copied, bytes(runtime.uc.mem_read(address, size)))
        runtime.write64(copied, runtime.native_class("__NSConcreteMallocBlock"))
        self.set_flags(copied, flags | 1 << 24)
        self.blocks[copied] = 1
        if flags & (1 << 25):
            runtime.call(runtime.read64(descriptor + 16), (copied, address))
        return copied

    def copy_byref(self, address):
        runtime = self.runtime
        forwarded = runtime.read64(address + 8)
        if forwarded in self.byrefs:
            self.byrefs[forwarded] += 1
            return forwarded
        flags = self.flags(address, 16)
        size = self.flags(address, 20)
        if not 24 <= size <= 1024 * 1024:
            raise ValueError("Invalid Block byref size")
        copied = runtime.posix.heap.allocate(size)
        runtime.uc.mem_write(copied, bytes(runtime.uc.mem_read(address, size)))
        runtime.write64(address + 8, copied)
        runtime.write64(copied + 8, copied)
        self.set_flags(copied, flags | 1 << 24, 16)
        self.byrefs[copied] = 2  # One ownership for the stack capture and one block.
        if flags & (1 << 25):
            runtime.call(runtime.read64(address + 24), (copied, address))
        return copied

    def release(self, address):
        if address not in self.blocks:
            return 0
        self.blocks[address] -= 1
        if self.blocks[address] == 0:
            runtime = self.runtime
            if self.flags(address) & (1 << 25):
                runtime.call(runtime.read64(runtime.read64(address + 24) + 24), (address,))
            del self.blocks[address]
            runtime.posix.heap.free(address)
        return 0

    def dispose_byref(self, address):
        runtime = self.runtime
        address = runtime.read64(address + 8)
        if address in self.byrefs:
            self.byrefs[address] -= 1
            if not self.byrefs[address]:
                if self.flags(address, 16) & (1 << 25):
                    runtime.call(runtime.read64(address + 32), (address,))
                del self.byrefs[address]
                runtime.posix.heap.free(address)
        return 0

    def handle(self, name, args):
        runtime = self.runtime
        if name in ("_objc_retainBlock", "__Block_copy"):
            operation = lambda: self.copy(args[0])
        elif name == "__Block_release":
            operation = lambda: self.release(args[0])
        elif name == "__Block_object_assign":
            def operation():
                kind = args[2] & 0xF
                if kind == 8:
                    copied = self.copy_byref(args[1])
                elif kind == 7:
                    copied = self.copy(args[1])
                elif kind == 3:
                    copied = args[1]  # Objects currently have process-lifetime ownership.
                else:
                    raise ValueError(f"Unsupported Block field flags {args[2]:x}")
                runtime.write64(args[0], copied)
                return 0
        elif name == "__Block_object_dispose":
            def operation():
                kind = args[1] & 0xF
                if kind == 8:
                    return self.dispose_byref(args[0])
                if kind == 7:
                    return self.release(args[0])
                if kind == 3:
                    return 0
                raise ValueError(f"Unsupported Block dispose flags {args[1]:x}")
        else:
            return False
        runtime.deferred = operation
        runtime.uc.emu_stop()
        return True
