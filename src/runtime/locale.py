"""Darwin's initial C locale, including the SDK-visible RuneLocale data ABI."""
import struct


DATA_SYMBOLS = frozenset(("__DefaultRuneLocale", "__CurrentRuneLocale", "___mb_cur_max"))
IMPORTS = frozenset("""
_setlocale ____mb_cur_max ___maskrune ____runetype ___tolower ___toupper ____tolower ____toupper
_isalnum _isalpha _isblank _iscntrl _isdigit _isgraph _islower _isprint _ispunct _isspace _isupper _isxdigit
_isascii _toascii _tolower _toupper __tolower __toupper _digittoint _ishexnumber _isnumber
_isideogram _isphonogram _isspecial _isrune
""".split())


def rune_type(value):
    if not 0 <= value < 128:
        return 0
    flags = 0x200 if value < 32 or value == 127 else 0
    if value in (9, 10, 11, 12, 13, 32):
        flags |= 0x4000
    if value in (9, 32):
        flags |= 0x20000
    if 32 <= value < 127:
        flags |= 0x40000
    if 33 <= value < 127:
        flags |= 0x800
        if 65 <= value <= 90 or 97 <= value <= 122:
            flags |= 0x100 | (0x8000 if value <= 90 else 0x1000)
        elif 48 <= value <= 57:
            flags |= 0x400
        else:
            flags |= 0x2000
    if 48 <= value <= 57:
        flags |= 0x10000 | (value - 48)
    elif 65 <= value <= 70:
        flags |= 0x10000 | (value - 55)
    elif 97 <= value <= 102:
        flags |= 0x10000 | (value - 87)
    return flags


class LocaleBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.rune = 0
        self.current = 0
        self.mb_cur_max = 0
        self.name = 0

    def resolve_data(self, name):
        if name not in DATA_SYMBOLS:
            return None
        if not self.rune:
            # sizeof/offsetof validated by locale_probe.c against iPhoneOS16.5.
            self.rune = self.runtime.allocate(3208)
            data = bytearray(3208)
            data[:8] = b"RuneMagA"
            data[8:13] = b"NONE\0"
            struct.pack_into("<i", data, 56, 0xFFFD)
            for value in range(256):
                struct.pack_into("<I", data, 60 + value * 4, rune_type(value))
                struct.pack_into("<i", data, 1084 + value * 4, value + 32 if 65 <= value <= 90 else value)
                struct.pack_into("<i", data, 2108 + value * 4, value - 32 if 97 <= value <= 122 else value)
            self.runtime.uc.mem_write(self.rune, bytes(data))
            self.current = self.runtime.allocate(8)
            self.runtime.write64(self.current, self.rune)
            self.mb_cur_max = self.runtime.allocate(4)
            self.runtime.uc.mem_write(self.mb_cur_max, struct.pack("<I", 1))
        return {"__DefaultRuneLocale": self.rune, "__CurrentRuneLocale": self.current,
                "___mb_cur_max": self.mb_cur_max}[name]

    @staticmethod
    def signed32(value):
        value &= 0xFFFFFFFF
        return value - (1 << 32) if value & (1 << 31) else value

    def handle(self, name, args):
        if name not in IMPORTS:
            return False
        value = self.signed32(args[0])
        kind = rune_type(value)
        masks = {"_isalnum": 0x500, "_isalpha": 0x100, "_isblank": 0x20000,
                 "_iscntrl": 0x200, "_isdigit": 0x400, "_isgraph": 0x800,
                 "_islower": 0x1000, "_isprint": 0x40000, "_ispunct": 0x2000,
                 "_isspace": 0x4000, "_isupper": 0x8000, "_isxdigit": 0x10000,
                 "_ishexnumber": 0x10000, "_isnumber": 0x400, "_isideogram": 0x80000,
                 "_isphonogram": 0x200000, "_isspecial": 0x100000, "_isrune": 0xFFFFFFF0}
        if name in masks:
            result = int(bool(kind & masks[name]))
        elif name in ("_tolower", "__tolower", "___tolower", "____tolower"):
            result = value + 32 if 65 <= value <= 90 else value
        elif name in ("_toupper", "__toupper", "___toupper", "____toupper"):
            result = value - 32 if 97 <= value <= 122 else value
        elif name == "_isascii":
            result = int(0 <= value < 128)
        elif name == "_toascii":
            result = value & 127
        elif name == "_digittoint":
            result = kind & 15
        elif name == "___maskrune":
            result = kind & args[1]
        elif name == "____runetype":
            result = 0  # Only uncached ranges; the C locale has none.
        elif name == "____mb_cur_max":
            result = 1
        elif name == "_setlocale":
            category = self.signed32(args[0])
            requested = self.runtime.cstring(args[1]) if args[1] else None
            if not 0 <= category <= 6:
                self.runtime.posix.errno(22)
                result = 0
            elif requested not in (None, "C", "POSIX", ""):
                self.runtime.posix.errno(2)
                result = 0
            else:
                if not self.name:
                    self.name = self.runtime.allocate(2)
                    self.runtime.uc.mem_write(self.name, b"C\0")
                result = self.name
        self.runtime.return_integer(result)
        return True
