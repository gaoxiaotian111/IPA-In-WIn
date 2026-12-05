"""Stateful POSIX primitives for the current single guest-thread executor."""
import struct
import time
import os
from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_TPIDRRO_EL0

from .memory import GuestHeap


class PosixBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.attributes = {}
        self.mutexes = {}
        self.keys = {}
        self.once = {}
        self.conditions = {}
        self.thread = 0
        self.heap = GuestHeap(runtime.uc)
        self.errno_address = 0
        self.dispatch_once = set()
        self.guards = set()
        self.asl = {}
        self.pid = os.getpid()
        self.ppid = os.getppid()
        self.started_ns = time.time_ns()

    def initialize_thread(self):
        """Back Darwin's direct ARM64 TSD loads with the same API storage.

        libpthread's LP64 ABI places TSD at pthread + 224, with 256
        private slots and 256 public keys on iPhone devices.
        """
        self.thread = self.runtime.allocate(224 + 512 * 8)
        self.tsd_base = self.thread + 224
        self.runtime.write64(self.tsd_base, self.thread)
        self.runtime.write64(self.tsd_base + 8, self.errno())
        self.runtime.write64(self.tsd_base + 24, 1)  # Mach thread self slot.
        self.runtime.write64(self.tsd_base - 8, 1)  # pthread_threadid_np.
        self.runtime.uc.reg_write(UC_ARM64_REG_TPIDRRO_EL0, self.tsd_base)

    def errno(self, value=None):
        if not self.errno_address:
            self.errno_address = self.runtime.allocate(8)
        if value is not None:
            self.runtime.uc.mem_write(self.errno_address, struct.pack("<i", value))
        return self.errno_address

    def process_info(self):
        """iPhoneOS 16.5 ARM64 kinfo_proc; verified by the compiled C probe.

        Kernel pointers and unused legacy fields are zero, matching XNU's
        exported structure. IDs describe this isolated guest process only.
        No Darwin ptrace session exists; instruction logging is independent.
        """
        data = bytearray(648)
        struct.pack_into("<qi", data, 0, self.started_ns // 1_000_000_000,
                         self.started_ns // 1000 % 1_000_000)
        struct.pack_into("<I", data, 32, 0x4)  # P_LP64
        data[36] = 2  # SRUN: this query executes on the guest CPU.
        struct.pack_into("<i", data, 40, self.pid)
        name = self.runtime.info["CFBundleExecutable"].encode("utf-8")[:16]
        data[243:243 + len(name)] = name
        struct.pack_into("<IIII", data, 392, 501, 501, 501, 501)
        struct.pack_into("<IIh", data, 416, 1, 501, 1)
        struct.pack_into("<I", data, 428, 501)
        struct.pack_into("<iii", data, 560, self.ppid, self.pid, 0)
        struct.pack_into("<I", data, 572, 0xFFFFFFFF)  # NODEV, no controlling tty.
        return bytes(data)

    def sysctl(self, mib, old, oldlen, new, newlen):
        """Read the implemented virtual process/hardware namespace only."""
        if new:
            self.errno(1)  # EPERM: these nodes are read-only.
            return -1
        if newlen or len(mib) < 2 or len(mib) > 12:
            self.errno(22)
            return -1
        if old and not oldlen:
            self.errno(14)
            return -1
        process_query = mib[:2] == (1, 14)
        if process_query:
            if len(mib) == 3 and mib[2] == 0:  # KERN_PROC_ALL
                present = True
            elif len(mib) == 4 and mib[2] == 1:  # KERN_PROC_PID
                present = mib[3] == self.pid
            else:
                self.errno(22 if len(mib) < 3 or mib[2] in (0, 1) else 45)
                return -1
            data = self.process_info() if present else b""
        else:
            hardware = {(6, 3): struct.pack("<I", 1),  # one guest CPU executor
                        (6, 7): struct.pack("<I", 16384),
                        (6, 24): struct.pack("<Q", self.heap.limit),
                        (6, 4): struct.pack("<I", 1234)}
            data = hardware.get(mib)
            if data is None:
                self.errno(2)  # ENOENT: no such implemented node.
                return -1
        if not old:
            if oldlen:
                # XNU reserves space for five extra processes on a sizing query.
                self.runtime.write64(oldlen, len(data) + (5 * 648 if process_query else 0))
            return 0
        capacity = self.runtime.read64(oldlen)
        if capacity < len(data):
            # XNU's process/atomic scalar handlers do not copy partial records.
            self.runtime.write64(oldlen, 0)
            self.errno(12)
            return -1
        if data:
            self.runtime.uc.mem_write(old, data)
        self.runtime.write64(oldlen, len(data))
        return 0

    def handle(self, name, args):
        runtime = self.runtime
        result = 0
        if name in ("_sysctl", "_sysctlbyname"):
            try:
                if name == "_sysctl":
                    count = args[1] & 0xFFFFFFFF
                    if not 2 <= count <= 12:
                        self.errno(22)
                        result = -1
                    elif not args[0]:
                        self.errno(14)
                        result = -1
                    else:
                        mib = struct.unpack("<" + "i" * count, runtime.uc.mem_read(args[0], count * 4))
                        result = self.sysctl(mib, *args[2:6])
                else:
                    names = {"hw.ncpu": (6, 3), "hw.activecpu": (6, 3),
                             "hw.logicalcpu": (6, 3), "hw.logicalcpu_max": (6, 3),
                             "hw.physicalcpu": (6, 3), "hw.physicalcpu_max": (6, 3),
                             "hw.pagesize": (6, 7), "hw.memsize": (6, 24), "hw.byteorder": (6, 4)}
                    if not args[0]:
                        self.errno(14)
                        result = -1
                    else:
                        mib = names.get(runtime.cstring(args[0]))
                        if mib is None:
                            self.errno(2)
                            result = -1
                        else:
                            result = self.sysctl(mib, *args[1:5])
            except UcError:
                self.errno(14)
                result = -1
        elif name == "_getpid":
            result = self.pid
        elif name == "_getppid":
            result = self.ppid
        elif name in ("_getuid", "_geteuid"):
            result = 501  # Isolated mobile app identity, not the Windows account.
        elif name in ("_getgid", "_getegid"):
            result = 501
        elif name == "_asl_open":
            result = runtime.allocate(64)
            self.asl[result] = {"ident": runtime.cstring(args[0]) if args[0] else "",
                                "facility": runtime.cstring(args[1]) if args[1] else "", "filter": 255}
        elif name == "_asl_set_filter":
            if args[0] not in self.asl:
                result = -1
            else:
                result = self.asl[args[0]]["filter"]
                self.asl[args[0]]["filter"] = args[1]
        elif name == "_asl_close":
            self.asl.pop(args[0], None)
        elif name == "_getpagesize":
            result = 16384
        elif name == "___cxa_guard_acquire":
            if bytes(runtime.uc.mem_read(args[0], 1)) != b"\0":
                result = 0
            elif args[0] in self.guards:
                raise RuntimeError("Recursive C++ static initialization")
            else:
                self.guards.add(args[0])
                result = 1
        elif name in ("___cxa_guard_release", "___cxa_guard_abort"):
            if args[0] not in self.guards:
                raise RuntimeError("C++ guard released without acquiring it")
            self.guards.remove(args[0])
            if name.endswith("release"):
                runtime.uc.mem_write(args[0], b"\x01")
        elif name == "_gettimeofday":
            stamp = time.time_ns()
            if args[0]:
                runtime.uc.mem_write(args[0], struct.pack("<qi4x", stamp // 1_000_000_000, stamp // 1000 % 1_000_000))
            if args[1]:
                runtime.uc.mem_write(args[1], bytes(8))
        elif name == "_time":
            result = int(time.time())
            if args[0]:
                runtime.write64(args[0], result)
        elif name in ("_mach_absolute_time", "_mach_continuous_time"):
            result = time.monotonic_ns()
        elif name == "_mach_timebase_info":
            runtime.uc.mem_write(args[0], struct.pack("<II", 1, 1))
        elif name in ("_dispatch_once", "_dispatch_once_f"):
            token = args[0]
            if runtime.read64(token) == (1 << 64) - 1:
                result = 0
            elif token in self.dispatch_once:
                raise RuntimeError("Recursive dispatch_once would deadlock")
            else:
                self.dispatch_once.add(token)
                callback = args[2] if name.endswith("_f") else runtime.read64(args[1] + 16)
                context = args[1]

                def run_once():
                    try:
                        runtime.call(callback, (context,))
                        runtime.write64(token, (1 << 64) - 1)
                        return 0
                    finally:
                        self.dispatch_once.remove(token)

                runtime.deferred = run_once
                runtime.uc.emu_stop()
                return True
        elif name in ("_mbtowc_l", "_mbtowc"):
            if not args[1]:
                result = 0  # C/UTF-8 encodings have no shift state to reset.
            elif not args[2]:
                result = -1
            else:
                data = runtime.c_bytes(args[1], min(args[2], 4), False)
                if not data:
                    if args[0]:
                        runtime.uc.mem_write(args[0], bytes(4))
                    result = 0
                elif data[0] < 128:
                    if args[0]:
                        runtime.uc.mem_write(args[0], struct.pack("<I", data[0]))
                    result = 1
                else:
                    raise RuntimeError("Non-ASCII locale conversion requires a configured guest locale")
        elif name in ("_strlen", "_strnlen"):
            result = len(runtime.c_bytes(args[0], args[1], False) if name == "_strnlen" else runtime.c_bytes(args[0]))
        elif name in ("_strcmp", "_strncmp", "_strcasecmp", "_strncasecmp"):
            bounded = name in ("_strncmp", "_strncasecmp")
            left = runtime.c_bytes(args[0], args[2], False) if bounded else runtime.c_bytes(args[0])
            right = runtime.c_bytes(args[1], args[2], False) if bounded else runtime.c_bytes(args[1])
            if "casecmp" in name:
                left, right = left.lower(), right.lower()
            result = (left > right) - (left < right)
        elif name == "_memcmp":
            left = bytes(runtime.uc.mem_read(args[0], args[2]))
            right = bytes(runtime.uc.mem_read(args[1], args[2]))
            result = (left > right) - (left < right)
        elif name in ("_strchr", "_strrchr", "_memchr"):
            data = bytes(runtime.uc.mem_read(args[0], args[2])) if name == "_memchr" else runtime.c_bytes(args[0]) + b"\0"
            index = data.rfind(bytes([args[1] & 255])) if name == "_strrchr" else data.find(bytes([args[1] & 255]))
            result = args[0] + index if index >= 0 else 0
        elif name == "_strstr":
            index = runtime.c_bytes(args[0]).find(runtime.c_bytes(args[1]))
            result = args[0] + index if index >= 0 else 0
        elif name in ("_strcpy", "_strncpy", "_strlcpy", "_strcat", "_strdup"):
            bounded = name == "_strncpy"
            source = args[0] if name == "_strdup" else args[1]
            data = runtime.c_bytes(source, args[2], False) if bounded else runtime.c_bytes(source)
            destination = self.heap.allocate(len(data) + 1) if name == "_strdup" else args[0]
            if name == "_strcat":
                destination += len(runtime.c_bytes(destination))
            if name == "_strncpy":
                runtime.uc.mem_write(destination, data + bytes(args[2] - len(data)))
            elif name == "_strlcpy":
                if args[2]:
                    runtime.uc.mem_write(destination, data[:args[2] - 1] + b"\0")
            else:
                runtime.uc.mem_write(destination, data + b"\0")
            result = len(data) if name == "_strlcpy" else destination if name == "_strdup" else args[0]
        elif name == "_bzero":
            for offset in range(0, args[1], 65536):
                runtime.uc.mem_write(args[0] + offset, bytes(min(65536, args[1] - offset)))
        elif name in ("_malloc", "_calloc", "_realloc", "_free", "_malloc_size", "_malloc_good_size",
                    "__Znwm", "__Znam", "__ZdlPv", "__ZdaPv", "__ZdlPvm", "__ZdaPvm"):
            if name in ("_free", "__ZdlPv", "__ZdaPv", "__ZdlPvm", "__ZdaPvm"):
                self.heap.free(args[0])
            elif name == "_malloc_size":
                result = self.heap.blocks.get(args[0], (0, 0, 0))[1]
            elif name == "_malloc_good_size":
                result = (max(1, args[0]) + 15) & ~15
            elif name == "_realloc":
                result = self.heap.realloc(args[0], args[1])
            elif name == "_calloc":
                result = self.heap.allocate(args[0] * args[1], zero=True)
            else:
                result = self.heap.allocate(args[0])
                if not result and name.startswith("__Z"):
                    raise MemoryError("Guest C++ allocation failed")
        elif name == "_posix_memalign":
            alignment = args[1]
            if alignment < 8 or alignment & (alignment - 1):
                result = 22
            else:
                pointer = self.heap.allocate(args[2], alignment)
                result = 0 if pointer else 12
                if pointer:
                    runtime.write64(args[0], pointer)
        elif name == "___error":
            result = self.errno()
        elif name == "_pthread_mutexattr_init":
            runtime.uc.mem_write(args[0], bytes(16))
            self.attributes[args[0]] = {"type": 0, "protocol": 0}
        elif name in ("_pthread_mutexattr_settype", "_pthread_mutexattr_setprotocol"):
            if args[0] not in self.attributes or args[1] not in (0, 1, 2):
                result = 22
            else:
                self.attributes[args[0]]["type" if name.endswith("settype") else "protocol"] = args[1]
        elif name == "_pthread_mutexattr_destroy":
            result = 0 if self.attributes.pop(args[0], None) is not None else 22
        elif name == "_pthread_mutex_init":
            kind = self.attributes.get(args[1], {"type": 0})["type"] if args[1] else 0
            self.mutexes[args[0]] = [kind, 0]
            runtime.uc.mem_write(args[0], bytes(64))
        elif name == "_pthread_cond_init":
            self.conditions[args[0]] = 0
            runtime.uc.mem_write(args[0], bytes(48))
        elif name in ("_pthread_cond_broadcast", "_pthread_cond_signal", "_pthread_cond_destroy"):
            if args[0] not in self.conditions:
                if runtime.read64(args[0]) != 0x3CB0B1BB:
                    runtime.return_integer(22)
                    return True
                self.conditions[args[0]] = 0
            if name.endswith("destroy"):
                del self.conditions[args[0]]
            else:
                self.conditions[args[0]] += 1
        elif name in ("_pthread_mutex_lock", "_pthread_mutex_trylock", "_pthread_mutex_unlock", "_pthread_mutex_destroy"):
            if args[0] not in self.mutexes:
                signature = runtime.read64(args[0])
                static = {0x32AAABA7: 0, 0x32AAABA1: 1, 0x32AAABA2: 2, 0x32AAABA3: 0}
                if signature not in static:
                    runtime.return_integer(22)
                    return True
                self.mutexes[args[0]] = [static[signature], 0]
            mutex = self.mutexes[args[0]]
            if name.endswith("destroy"):
                if mutex[1]:
                    result = 16
                else:
                    del self.mutexes[args[0]]
            elif name.endswith("unlock"):
                if not mutex[1]:
                    result = 1
                else:
                    mutex[1] -= 1
            elif mutex[1] and mutex[0] != 2:
                if name.endswith("trylock"):
                    result = 16
                elif mutex[0] == 1:
                    result = 11  # Darwin EDEADLK
                else:
                    raise RuntimeError("Single guest thread would deadlock on a non-recursive mutex")
            else:
                mutex[1] += 1
        elif name == "_pthread_key_create":
            key = next((value for value in range(256, 512) if value not in self.keys), None)
            if key is None:
                result = 35  # Darwin EAGAIN: public key table exhausted.
            else:
                runtime.write64(args[0], key)
                self.keys[key] = args[1]
        elif name == "_pthread_key_delete":
            if args[0] not in self.keys:
                result = 22
            else:
                del self.keys[args[0]]
                runtime.write64(self.tsd_base + args[0] * 8, 0)
        elif name == "_pthread_getspecific":
            result = runtime.read64(self.tsd_base + args[0] * 8) if args[0] < 512 else 0
        elif name == "_pthread_setspecific":
            if args[0] not in self.keys:
                result = 22
            else:
                runtime.write64(self.tsd_base + args[0] * 8, args[1])
        elif name == "_pthread_self":
            result = self.thread
        elif name == "_pthread_equal":
            result = int(args[0] == args[1])
        elif name in ("_pthread_mach_thread_np", "_mach_thread_self"):
            result = 1  # Handle in the guest's single-thread Mach namespace.
        elif name == "_pthread_threadid_np":
            runtime.write64(args[1], 1)
        elif name == "_pthread_main_np":
            result = 1
        elif name == "_pthread_once":
            state = self.once.get(args[0])
            if state == "running":
                raise RuntimeError("Recursive pthread_once would deadlock")
            if state != "done":
                self.once[args[0]] = "running"

                def initialize():
                    try:
                        runtime.call(args[1])
                    except Exception:
                        self.once.pop(args[0], None)
                        raise
                    self.once[args[0]] = "done"
                    return 0

                runtime.deferred = initialize
                runtime.uc.emu_stop()
                return True
        elif name == "_getenv":
            # No host environment or host credentials leak into the guest.
            result = 0
        else:
            return False
        runtime.return_integer(result)
        return True
