"""OSAtomic ARM64 thunks plus a permission-checked reference bridge.

Normal integer operations run inside Unicorn without a Python callback.
The fallback enables differential tests and spinlock deadlock diagnostics.
This remains one guest executor; it does not create parallel guest threads.
"""

from .atomic_code import CODE

OPERATIONS = {}
for width in (32, 64):
    for action in ("Add", "Increment", "Decrement"):
        for suffix in ("", "Barrier"):
            OPERATIONS[f"_OSAtomic{action}{width}{suffix}"] = (action, width, False)
for action in ("Or", "And", "Xor"):
    for original in (False, True):
        for suffix in ("", "Barrier"):
            OPERATIONS[f"_OSAtomic{action}32{'Orig' if original else ''}{suffix}"] = (action, 32, original)
for kind, width in (("32", 32), ("64", 64), ("Int", 32), ("Long", 64), ("Ptr", 64)):
    for suffix in ("", "Barrier"):
        OPERATIONS[f"_OSAtomicCompareAndSwap{kind}{suffix}"] = ("CAS", width, False)
for action in ("Set", "Clear"):
    for suffix in ("", "Barrier"):
        OPERATIONS[f"_OSAtomicTestAnd{action}{suffix}"] = ("Bit" + action, 8, True)
IMPORTS = frozenset(OPERATIONS) | frozenset(("_OSMemoryBarrier", "_OSSpinLockLock", "_OSSpinLockUnlock", "_OSSpinLockTry"))


class AtomicBridge:
    native_code_enabled = True

    def __init__(self, runtime):
        self.runtime = runtime
        self.native_code_enabled = type(self).native_code_enabled

    def resolve(self, name):
        code = CODE.get(name) if self.native_code_enabled else None
        return self.runtime.allocate_import_stub(name, code, bridged=False) if code else None

    def check_access(self, address, size, permission):
        cursor, end = address, address + size
        for start, finish, permissions in self.runtime.uc.mem_regions():
            if finish < cursor:
                continue
            if start > cursor or not permissions & permission:
                break
            cursor = min(end, finish + 1)
            if cursor == end:
                return
        operation = "read" if permission == 1 else "write"
        raise RuntimeError(f"OSAtomic {operation} violates guest memory protection at 0x{address:x}")

    def read(self, address, width):
        if address % (width // 8):
            raise RuntimeError("OSAtomic requires a naturally aligned address")
        self.check_access(address, width // 8, 1)
        return int.from_bytes(self.runtime.uc.mem_read(address, width // 8), "little")

    def write(self, address, width, value):
        self.check_access(address, width // 8, 2)
        mask = (1 << width) - 1
        self.runtime.uc.mem_write(address, (value & mask).to_bytes(width // 8, "little"))

    def handle(self, name, args):
        if name not in IMPORTS:
            return False
        result = 0
        if name == "_OSMemoryBarrier":
            pass
        elif name.startswith("_OSSpinLock"):
            old = self.read(args[0], 32)
            if name.endswith("Unlock"):
                self.write(args[0], 32, 0)
            elif old and name.endswith("Lock"):
                raise RuntimeError("Single guest thread would deadlock on an acquired OSSpinLock")
            elif name.endswith("Try"):
                result = int(old == 0)
                if result:
                    self.write(args[0], 32, 1)
            else:
                self.write(args[0], 32, 1)
        else:
            action, width, original = OPERATIONS[name]
            if action.startswith("Bit"):
                bit = args[0] & 0xFFFFFFFF
                address = args[1] + (bit >> 3)
                mask = 0x80 >> (bit & 7)
                old = self.read(address, 8)
                new = old | mask if action == "BitSet" else old & ~mask
                result = int(bool(old & mask))
            elif action == "CAS":
                address = args[2]
                old = self.read(address, width)
                mask = (1 << width) - 1
                result = int(old == args[0] & mask)
                if not result:
                    self.runtime.return_integer(0)
                    return True
                new = args[1]
            else:
                address = args[0] if action in ("Increment", "Decrement") else args[1]
                old = self.read(address, width)
                operand = args[0]
                if action == "Add":
                    new = old + operand
                elif action == "Increment":
                    new = old + 1
                elif action == "Decrement":
                    new = old - 1
                elif action == "Or":
                    new = old | operand
                elif action == "And":
                    new = old & operand
                else:
                    new = old ^ operand
                result = old if original else new
                result &= (1 << width) - 1
            self.write(address, width, new)
        self.runtime.return_integer(result)
        return True
