"""Foundation formatting from Darwin ARM64's stack-based variadic arguments."""
import re
import struct
import unicodedata


TOKEN = re.compile(r"%(?:(\d+)\$)?([-+ #0]*)(\*|\d+)?(?:\.(\*|\d*))?(hh|ll|[hlqztjL])?([@diuoxXfFeEgGaAcCsSpn%])")


def compare_strings(left, right, options=0):
    if options & ~(1 | 2 | 64):
        raise RuntimeError(f"Unsupported NSString comparison options: 0x{options:x}")
    if not options & 2:
        left, right = unicodedata.normalize("NFD", left), unicodedata.normalize("NFD", right)
    if options & 1:
        left, right = left.casefold(), right.casefold()
    if options & 64:
        def parts(text):
            return [(1, int(part)) if index % 2 else (0, part) for index, part in enumerate(re.split(r"([0-9]+)", text))]
        left, right = parts(left), parts(right)
    return (left > right) - (left < right)


def format_guest(runtime, pattern, arguments, byte_mode=False):
    """Consume 8-byte vararg slots; reject unsupported syntax instead of losing it."""
    cursor = arguments

    def take():
        nonlocal cursor
        value = runtime.read64(cursor)
        cursor += 8
        return value

    def signed(value, bits):
        value &= (1 << bits) - 1
        return value - (1 << bits) if value & (1 << (bits - 1)) else value

    def describe(address):
        if not address:
            return "(null)"
        cls = runtime.classes.get(runtime.class_of(address), {})
        if cls.get("name") in ("NSString", "NSMutableString"):
            return runtime.string(address)
        obj = runtime.objects.get(address, {})
        if "number" in obj:
            return str(obj["number"])
        method = runtime.lookup_method(address, "description")
        if method:
            result = runtime.call(method, (address, runtime.selector("description")))
            return runtime.string(result)
        return f"<{cls.get('name', 'NSObject')}: 0x{address:x}>"

    output = []
    offset = 0
    while offset < len(pattern):
        start = pattern.find("%", offset)
        if start < 0:
            output.append(pattern[offset:].encode("latin1") if byte_mode else pattern[offset:])
            break
        output.append(pattern[offset:start].encode("latin1") if byte_mode else pattern[offset:start])
        match = TOKEN.match(pattern, start)
        if not match:
            raise RuntimeError("Unsupported format near " + repr(pattern[start:start + 24]))
        position, flags, width, precision, length, kind = match.groups()
        offset = match.end()
        if kind == "%":
            output.append(b"%" if byte_mode else "%")
            continue
        if position or kind in "naA" or length == "L" or (length and kind in "sScC@"):
            raise RuntimeError("Unsupported format specifier " + match.group())
        if byte_mode and kind in "@SC":
            raise RuntimeError("Unsupported C format specifier " + match.group())
        width = signed(take(), 32) if width == "*" else int(width or 0)
        if width < 0:
            flags += "-"
            width = -width
        precision = signed(take(), 32) if precision == "*" else int(precision or 0) if precision is not None else None
        if precision is not None and precision < 0:
            precision = None
        if width > 1_000_000 or (precision is not None and precision > 1_000_000):
            raise RuntimeError("Excessive formatted field length")
        value = take()
        if kind in "diuoxX":
            bits = 8 if length == "hh" else 16 if length == "h" else 64 if length in ("l", "ll", "q", "z", "t", "j") else 32
            number = signed(value, bits) if kind in "di" else value & ((1 << bits) - 1)
            sign = "-" if number < 0 else "+" if "+" in flags and kind in "di" else " " if " " in flags and kind in "di" else ""
            digits = format(abs(number), {"o": "o", "x": "x", "X": "X"}.get(kind, "d"))
            if precision == 0 and number == 0:
                digits = ""
            if precision is not None:
                digits = digits.rjust(precision, "0")
            prefix = "0" if kind == "o" and "#" in flags and not digits.startswith("0") else "0" + kind if kind in "xX" and "#" in flags and number else ""
            if "0" in flags and "-" not in flags and precision is None:
                digits = digits.rjust(max(0, width - len(sign + prefix)), "0")
            text = sign + prefix + digits
        elif kind in "fFeEgG":
            number = struct.unpack("<d", struct.pack("<Q", value))[0]
            specification = "%" + flags + str(width or "") + ("." + str(precision) if precision is not None else "") + kind
            text = specification % number
        elif kind == "p":
            text = "0x" + format(value, "x")
        elif kind == "@":
            text = describe(value)
            width = 0  # Foundation object descriptions ignore field formatting.
        elif kind == "s":
            data = (runtime.c_bytes(value, precision, False) if precision is not None else runtime.c_bytes(value)) if value else b"(null)"
            text = data if byte_mode else data.decode("utf-8", "replace")
            if not byte_mode:
                width = max(0, width - len(data)) + len(text) if value else 0
        elif kind == "S":
            units = bytearray()
            if value:
                while precision is None or len(units) // 2 < precision:
                    unit = bytes(runtime.uc.mem_read(value + len(units), 2))
                    if unit == b"\0\0":
                        break
                    units.extend(unit)
                    if len(units) > 131072:
                        raise RuntimeError("Unterminated UTF-16 format argument")
            text = units.decode("utf-16le", "replace") if value else "(null)"
            width = max(0, width - len(units) // 2) + len(text) if value else 0
        else:
            text = bytes([value & 255]) if byte_mode else chr(value & (65535 if kind == "C" else 255))
            if kind == "C":
                width = 0
        if byte_mode and isinstance(text, str):
            text = text.encode("ascii")
        output.append(text.ljust(width) if "-" in flags else text.rjust(width))
    return b"".join(output) if byte_mode else "".join(output)
