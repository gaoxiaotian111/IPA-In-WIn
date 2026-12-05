"""Small, explicit Itanium RTTI data bridge for Darwin's libc++ ABI.

Layout verified against LLVM libcxxabi llvmorg-15.0.7 private_typeinfo.h
and the installed iPhoneOS 16.5 libc++ typeinfo/stdexcept headers. Names and
equality are evaluated by guest libc++ inline code. This is not an unwinder.
"""
import struct

from unicorn import UC_PROT_READ


DATA = 0x6200000000
CLASS = "N10__cxxabiv117__class_type_infoE"
SINGLE = "N10__cxxabiv120__si_class_type_infoE"
SHIM = "N10__cxxabiv116__shim_type_infoE"
FUNDAMENTAL = "N10__cxxabiv123__fundamental_type_infoE"
MULTIPLE = "N10__cxxabiv121__vmi_class_type_infoE"
POINTER_BASE = "N10__cxxabiv117__pbase_type_infoE"
POINTER = "N10__cxxabiv119__pointer_type_infoE"
SHARED = "NSt3__114__shared_countE"
SHARED_WEAK = "NSt3__119__shared_weak_countE"
ASSOC_STATE = "NSt3__117__assoc_sub_stateE"
IOS_BASE = "NSt3__18ios_baseE"
IOS = "NSt3__19basic_iosIcNS_11char_traitsIcEEEE"
ISTREAM = "NSt3__113basic_istreamIcNS_11char_traitsIcEEEE"
OSTREAM = "NSt3__113basic_ostreamIcNS_11char_traitsIcEEEE"
IOSTREAM = "NSt3__114basic_iostreamIcNS_11char_traitsIcEEEE"
STREAMBUF = "NSt3__115basic_streambufIcNS_11char_traitsIcEEEE"

# These are standard-library types, independent of any app or bundle name.
BASES = {
    "St9type_info": None,
    SHIM: "St9type_info",
    CLASS: SHIM,
    SINGLE: CLASS,
    FUNDAMENTAL: SHIM,
    MULTIPLE: CLASS,
    POINTER_BASE: SHIM,
    POINTER: POINTER_BASE,
    "St9exception": None,
    "St11logic_error": "St9exception",
    "St13runtime_error": "St9exception",
    "St12length_error": "St11logic_error",
    "St12out_of_range": "St11logic_error",
    "St8bad_cast": "St9exception",
    "St9bad_alloc": "St9exception",
    "St20bad_array_new_length": "St9bad_alloc",
    "NSt3__111regex_errorE": "St13runtime_error",
    "NSt3__112system_errorE": "St13runtime_error",
    SHARED: None,
    SHARED_WEAK: None,
    ASSOC_STATE: SHARED,
    IOS_BASE: None,
    IOS: IOS_BASE,
    ISTREAM: None,
    OSTREAM: None,
    IOSTREAM: None,
    STREAMBUF: None,
}
FUNDAMENTALS = frozenset("v w b c a h s t i j l m x y n o f d e Dn Ds Di Du".split())
BASES.update({name: None for name in FUNDAMENTALS})
BASES["Pc"] = None

# offset_flags are the compiler's Itanium encoding, not object member offsets:
# low bit virtual, next bit public, signed upper bits offset or vtable slot.
# Verified with arm64-apple-ios14 Clang record/vtable dumps from the installed SDK.
VMI_BASES = {
    SHARED_WEAK: (0, ((SHARED, 0),)),  # private nonvirtual base at offset zero
    ISTREAM: (0, ((IOS, (-24 << 8) | 3),)),
    OSTREAM: (0, ((IOS, (-24 << 8) | 3),)),
    IOSTREAM: (2, ((ISTREAM, 2), (OSTREAM, (16 << 8) | 2))),
}
TYPE_VTABLES = (CLASS, SINGLE, FUNDAMENTAL, MULTIPLE, POINTER)
OBJECT_VTABLES = {
    "St12length_error": ("destroy", "delete", "what"),
    "St12out_of_range": ("destroy", "delete", "what"),
    ASSOC_STATE: ("destroy", "delete", "on_zero_shared", "execute"),
    STREAMBUF: ("destroy", "delete", "imbue", "setbuf", "seekoff", "seekpos", "sync",
                "showmanyc", "xsgetn", "underflow", "uflow", "pbackfail", "xsputn", "overflow"),
}
DATA_SYMBOLS = frozenset(
    ["__ZTI" + name for name in BASES]
    + ["__ZTS" + name for name in BASES]
    + ["__ZTV" + name for name in TYPE_VTABLES + tuple(OBJECT_VTABLES)]
)


class CxxBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.symbols = {}
        self.address_points = {}
        self.ready = False

    def resolve_data(self, name):
        if name not in DATA_SYMBOLS:
            return None
        if not self.ready:
            self.build_data()
        return self.symbols[name]

    def build_data(self):
        runtime = self.runtime
        runtime.uc.mem_map(DATA, 65536)
        cursor = DATA

        def reserve(size):
            nonlocal cursor
            result = cursor
            cursor += (size + 15) & ~15
            if cursor > DATA + 65536:
                raise RuntimeError("RTTI data region exhausted")
            return result

        for name, parent in BASES.items():
            size = 24 + len(VMI_BASES[name][1]) * 16 if name in VMI_BASES else 32 if name == "Pc" else 24 if parent else 16
            self.symbols["__ZTI" + name] = reserve(size)
            data = name.encode("ascii") + b"\0"
            self.symbols["__ZTS" + name] = reserve(len(data))
            runtime.uc.mem_write(self.symbols["__ZTS" + name], data)
        for kind in TYPE_VTABLES:
            table = reserve(10 * 8)
            self.symbols["__ZTV" + kind] = table
            self.address_points[kind] = table + 16
        for name, parent in BASES.items():
            address = self.symbols["__ZTI" + name]
            kind = (FUNDAMENTAL if name in FUNDAMENTALS else POINTER if name == "Pc" else
                    MULTIPLE if name in VMI_BASES else SINGLE if parent else CLASS)
            runtime.write64(address, self.address_points[kind])
            runtime.write64(address + 8, self.symbols["__ZTS" + name])
            if parent:
                runtime.write64(address + 16, self.symbols["__ZTI" + parent])
            elif name in VMI_BASES:
                flags, bases = VMI_BASES[name]
                runtime.uc.mem_write(address + 16, struct.pack("<II", flags, len(bases)))
                for index, (base, offset_flags) in enumerate(bases):
                    runtime.write64(address + 24 + index * 16, self.symbols["__ZTI" + base])
                    runtime.write64(address + 32 + index * 16, offset_flags)
            elif name == "Pc":
                runtime.write64(address + 16, 0)  # pointer qualifiers and padding
                runtime.write64(address + 24, self.symbols["__ZTIc"])
        for kind in TYPE_VTABLES:
            table = self.symbols["__ZTV" + kind]
            runtime.write64(table, 0)  # offset-to-top
            runtime.write64(table + 8, self.symbols["__ZTI" + kind])
            # LLVM's ABI keeps two destructor slots, two compatibility noops,
            # then can_catch, followed by three dynamic-cast search slots.
            entries = ("destroy", "delete", "noop", "noop", "can_catch",
                       "search_above", "search_below", "public_base")
            if kind in (FUNDAMENTAL, POINTER):
                entries = entries[:5]
            for index, method in enumerate(entries):
                runtime.write64(table + 16 + index * 8,
                                runtime.resolve_import("__host_cxx_typeinfo_" + method))
        for name, methods in OBJECT_VTABLES.items():
            table = reserve((2 + len(methods)) * 8)
            self.symbols["__ZTV" + name] = table
            runtime.write64(table, 0)
            runtime.write64(table + 8, self.symbols["__ZTI" + name])
            for index, method in enumerate(methods):
                runtime.write64(table + 16 + index * 8,
                                runtime.resolve_import("__host_cxx_object_" + name + "_" + method))
        runtime.uc.mem_protect(DATA, 65536, UC_PROT_READ)
        self.ready = True

    def same_type(self, first, second):
        if first == second:
            return True
        runtime = self.runtime
        first_name, second_name = runtime.read64(first + 8), runtime.read64(second + 8)
        if first_name == second_name:
            return True
        # The Darwin ARM64 libc++ ABI only string-compares names when both
        # explicitly carry the non-unique flag in their top bit.
        tag = 1 << 63
        return (bool(first_name & second_name & tag)
                and runtime.c_bytes(first_name & ~tag) == runtime.c_bytes(second_name & ~tag))

    def can_catch(self, wanted, thrown):
        runtime = self.runtime
        seen = set()
        while thrown:
            if thrown in seen:
                raise RuntimeError("Cyclic RTTI base hierarchy")
            seen.add(thrown)
            if self.same_type(wanted, thrown):
                return True
            vptr = runtime.read64(thrown)
            if vptr in (self.address_points[CLASS], self.address_points[FUNDAMENTAL]):
                return False
            if vptr == self.address_points[MULTIPLE]:
                _, count = struct.unpack("<II", runtime.uc.mem_read(thrown + 16, 8))
                if count != 1:
                    raise RuntimeError("RTTI catch through multiple inheritance is not implemented")
                offset_flags = runtime.read64(thrown + 32)
                if not offset_flags & 2:
                    return False  # A private base is not an exception handler match.
                if offset_flags & 1 or offset_flags >> 8:
                    raise RuntimeError("RTTI catch through virtual/offset bases is not implemented")
                thrown = runtime.read64(thrown + 24)
                continue
            if vptr != self.address_points[SINGLE]:
                raise RuntimeError("RTTI catch requires unsupported multiple/virtual inheritance")
            thrown = runtime.read64(thrown + 16)
        return False

    def handle(self, name, args):
        if name.startswith("__host_cxx_object_"):
            raise RuntimeError("C++ standard-library virtual method not implemented: " + name.removeprefix("__host_cxx_object_"))
        if not name.startswith("__host_cxx_typeinfo_"):
            return False
        method = name.removeprefix("__host_cxx_typeinfo_")
        if method == "noop":
            result = 0
        elif method == "can_catch":
            result = self.can_catch(args[0], args[1])
            # A public non-virtual base at offset zero keeps adjustedPtr intact.
        else:
            raise RuntimeError("C++ RTTI operation not implemented: " + method)
        self.runtime.return_integer(result)
        return True
