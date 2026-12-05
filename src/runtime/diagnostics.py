"""Read-only evidence for indirect calls through a null Mach-O import."""
import struct

from unicorn import UC_MEM_FETCH_UNMAPPED


def integer(value):
    return int(value, 0) if isinstance(value, str) else int(value)


def null_import_call(runtime, fault):
    """Recognize BL -> ADRP X16; LDR X16, [X16, #imm]; BR X16 -> NULL.

    This deliberately handles only the conventional arm64 import stub. An
    unreadable instruction, other call pattern, nonzero target or ambiguous
    binding yields no attribution. It never resolves or patches the import.
    """
    try:
        if (integer(fault["access"]) != UC_MEM_FETCH_UNMAPPED
                or integer(fault["address"]) != 0 or integer(fault["pc"]) != 0):
            return None
        link = integer(fault["registers"]["x30"])
        if not 4 <= link < 1 << 64 or link & 3:
            return None
        call = link - 4
        instruction, = struct.unpack("<I", runtime.uc.mem_read(call, 4))
        if instruction & 0xFC000000 != 0x94000000:
            return None
        displacement = instruction & 0x03FFFFFF
        if displacement & 0x02000000:
            displacement -= 1 << 26
        stub = call + (displacement << 2)
        if not 0 <= stub < 1 << 64:
            return None
        adrp, load, branch = struct.unpack("<III", runtime.uc.mem_read(stub, 12))
        if (adrp & 0x9F00001F != 0x90000010
                or load & 0xFFC003FF != 0xF9400210 or branch != 0xD61F0200):
            return None
        pages = ((adrp >> 5) & 0x7FFFF) << 2 | ((adrp >> 29) & 3)
        if pages & (1 << 20):
            pages -= 1 << 21
        pointer = (stub & ~4095) + (pages << 12) + ((load >> 10) & 0xFFF) * 8
        if not 0 <= pointer < (1 << 64) - 7:
            return None
        current, = struct.unpack("<Q", runtime.uc.mem_read(pointer, 8))
        if current:
            return None
        matches = []
        for owner in runtime.loader.images.values():
            for binding in owner.image.binding_records():
                if binding.address + owner.slide == pointer:
                    matches.append((owner, binding))
        if len(matches) != 1:
            return None
        owner, binding = matches[0]
        library = None
        if 0 < binding.ordinal <= len(owner.image.dylibs):
            library = owner.image.dylibs[binding.ordinal - 1].name
        return {"symbol": binding.symbol, "owner": owner.path, "weak": binding.weak,
                "library": library, "library_ordinal": binding.ordinal,
                "call_address": hex(call), "stub_address": hex(stub),
                "pointer_address": hex(pointer), "pointer_value": hex(current)}
    except Exception:
        # Diagnostics run inside the memory-fault hook. Damaged metadata or
        # inaccessible guest bytes must not replace the original guest fault.
        return None
