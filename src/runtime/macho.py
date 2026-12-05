"""Read the Mach-O information needed by the ARM64 experiment."""
from dataclasses import dataclass
import struct


class UnsupportedBinary(ValueError):
    pass


@dataclass
class Segment:
    name: str
    address: int
    size: int
    file_offset: int
    file_size: int
    protection: int


@dataclass
class Section:
    name: str
    segment: str
    address: int
    size: int


@dataclass(frozen=True)
class Binding:
    address: int
    symbol: str
    addend: int
    ordinal: int
    weak: bool


@dataclass(frozen=True)
class Dylib:
    name: str
    weak: bool = False
    reexport: bool = False


@dataclass(frozen=True)
class Export:
    address: int = 0
    flags: int = 0
    ordinal: int = 0
    import_name: str = ""


def uleb(data, offset):
    value = 0
    shift = 0
    while offset < len(data) and shift < 70:
        byte = data[offset]
        offset += 1
        value |= (byte & 127) << shift
        if not byte & 128:
            return value, offset
        shift += 7
    raise UnsupportedBinary("Malformed variable-length integer")


def sleb(data, offset):
    value, end = uleb(data, offset)
    bits = (end - offset) * 7
    if data[end - 1] & 64:
        value -= 1 << bits
    return value, end


class MachO:
    def __init__(self, data):
        if len(data) < 32:
            raise UnsupportedBinary("文件太短，无法读取 Mach-O")
        self.data = self._select_slice(data)
        magic, cpu, subtype, self.file_type, count, command_bytes, flags, _ = struct.unpack_from(
            "<8I", self.data)
        if magic != 0xFEEDFACF or cpu != 0x0100000C:
            raise UnsupportedBinary("首版仅支持 iPhone arm64 Mach-O；32 位和其他架构尚未实现")
        if subtype & 0xFFFFFF == 2:
            raise UnsupportedBinary("此文件使用 arm64e；指针认证尚未实现，请使用普通 arm64 切片")
        if 32 + command_bytes > len(self.data):
            raise UnsupportedBinary("Mach-O load commands 越界")
        self.segments = []
        self.sections = []
        self.symbols = {}
        self.exports = {}
        self.dylibs = []
        self.rpaths = []
        self.platform = None
        self.entry_offset = None
        self.dyld = None
        self.has_chained_fixups = False
        cursor = 32
        symtab = None
        export_trie = None
        for _ in range(count):
            command, size = struct.unpack_from("<II", self.data, cursor)
            if size < 8 or cursor + size > 32 + command_bytes:
                raise UnsupportedBinary("Malformed Mach-O load command")
            if command == 0x19:
                fields = struct.unpack_from("<16sQQQQIIII", self.data, cursor + 8)
                name, address, length, file_offset, file_length, _, protection, nsects, _ = fields
                self.segments.append(Segment(name.rstrip(b"\0").decode(), address, length,
                                             file_offset, file_length, protection))
                if file_offset + file_length > len(self.data) or file_length > length:
                    raise UnsupportedBinary("Segment exceeds file or memory bounds")
                for index in range(nsects):
                    pos = cursor + 72 + index * 80
                    if pos + 80 > cursor + size:
                        raise UnsupportedBinary("Section table exceeds load command")
                    secname, segname, addr, secsize = struct.unpack_from("<16s16sQQ", self.data, pos)
                    self.sections.append(Section(secname.rstrip(b"\0").decode(),
                                                 segname.rstrip(b"\0").decode(), addr, secsize))
            elif command == 2:
                symtab = struct.unpack_from("<4I", self.data, cursor + 8)
            elif command == 0x80000022 or command == 0x22:
                self.dyld = struct.unpack_from("<10I", self.data, cursor + 8)
            elif command == 0x80000028:
                self.entry_offset = struct.unpack_from("<Q", self.data, cursor + 8)[0]
            elif command == 0x32:
                self.platform = struct.unpack_from("<I", self.data, cursor + 8)[0]
            elif command == 0x25 and self.platform is None:
                self.platform = 2
            elif command in (0x21, 0x2C):
                if struct.unpack_from("<I", self.data, cursor + 16)[0]:
                    raise UnsupportedBinary("可执行文件仍加密，当前运行器无法执行该映像")
            elif command == 0x80000034:
                self.has_chained_fixups = True
            elif command in (0xC, 0x80000018, 0x8000001F, 0x80000023):
                string_offset = struct.unpack_from("<I", self.data, cursor + 8)[0]
                start = cursor + string_offset
                end = self.data.find(b"\0", start, cursor + size)
                if start >= cursor + size or end < 0:
                    raise UnsupportedBinary("Invalid dylib name")
                self.dylibs.append(Dylib(self.data[start:end].decode(), command == 0x80000018,
                                         command == 0x8000001F))
            elif command == 0x8000001C:
                start = cursor + struct.unpack_from("<I", self.data, cursor + 8)[0]
                end = self.data.find(b"\0", start, cursor + size)
                if end < 0:
                    raise UnsupportedBinary("Invalid rpath")
                self.rpaths.append(self.data[start:end].decode())
            elif command == 0x80000033:
                export_trie = struct.unpack_from("<II", self.data, cursor + 8)
            cursor += size
        if self.platform != 2:
            raise UnsupportedBinary(f"需要 iOS 真机二进制；此文件平台标记为 {self.platform}")
        if self.has_chained_fixups:
            raise UnsupportedBinary("此文件使用 chained fixups，首版只实现传统 dyld 绑定")
        if symtab:
            sym_offset, sym_count, strings_offset, strings_size = symtab
            if sym_offset + sym_count * 16 > len(self.data) or strings_offset + strings_size > len(self.data):
                raise UnsupportedBinary("Symbol table exceeds file")
            strings = self.data[strings_offset:strings_offset + strings_size]
            for index in range(sym_count):
                string_index, kind, section, _, value = struct.unpack_from(
                    "<IBBHQ", self.data, sym_offset + index * 16)
                if not kind & 0xE0 and (kind & 0x0E) in (0x2, 0xE) and string_index < len(strings):
                    end = strings.find(b"\0", string_index)
                    if end < 0:
                        raise UnsupportedBinary("Unterminated symbol name")
                    name = strings[string_index:end].decode("utf-8", "replace")
                    self.symbols[name] = value
                    if kind & 1:
                        self.exports[name] = Export(value, 2 if (kind & 0x0E) == 2 else 0)
        self.preferred_base = next((s.address for s in self.segments
                                    if s.name != "__PAGEZERO" and s.file_offset == 0 and s.file_size), 0)
        if export_trie is None and self.dyld:
            export_trie = self.dyld[8:10]
        if export_trie and export_trie[1]:
            self._read_exports(*export_trie)

    def _read_exports(self, offset, size):
        if offset + size > len(self.data):
            raise UnsupportedBinary("Export trie exceeds file")
        data = self.data[offset:offset + size]
        stack = [(0, "", frozenset())]
        nodes = 0
        while stack:
            position, prefix, ancestors = stack.pop()
            nodes += 1
            if nodes > 1_000_000 or position in ancestors or position >= len(data) or len(prefix) > 16384:
                raise UnsupportedBinary("Malformed export trie")
            terminal_size, cursor = uleb(data, position)
            terminal_end = cursor + terminal_size
            if terminal_end >= len(data):
                raise UnsupportedBinary("Export terminal exceeds trie")
            if terminal_size:
                flags, cursor = uleb(data, cursor)
                if flags & 8:
                    ordinal, cursor = uleb(data, cursor)
                    end = data.find(b"\0", cursor, terminal_end)
                    if end < 0:
                        raise UnsupportedBinary("Invalid reexport name")
                    self.exports[prefix] = Export(flags=flags, ordinal=ordinal,
                                                  import_name=data[cursor:end].decode())
                else:
                    address, cursor = uleb(data, cursor)
                    if (flags & 3) != 2:
                        address += self.preferred_base
                    self.exports[prefix] = Export(address, flags)
            cursor = terminal_end
            children = data[cursor]
            cursor += 1
            for _ in range(children):
                end = data.find(b"\0", cursor)
                if end < 0:
                    raise UnsupportedBinary("Invalid export edge")
                edge = data[cursor:end].decode()
                child, cursor = uleb(data, end + 1)
                stack.append((child, prefix + edge, ancestors | {position}))

    @staticmethod
    def _select_slice(data):
        magic = struct.unpack_from(">I", data)[0]
        if magic not in (0xCAFEBABE, 0xCAFEBABF):
            return data
        count = struct.unpack_from(">I", data, 4)[0]
        size = 32 if magic == 0xCAFEBABF else 20
        for index in range(count):
            position = 8 + index * size
            if position + size > len(data):
                raise UnsupportedBinary("Invalid universal Mach-O table")
            if size == 32:
                cpu, subtype, offset, length, _, _ = struct.unpack_from(">IIQQII", data, position)
            else:
                cpu, subtype, offset, length, _ = struct.unpack_from(">IIIII", data, position)
            if cpu == 0x0100000C and subtype & 0xFFFFFF == 0:
                if offset + length > len(data):
                    raise UnsupportedBinary("Mach-O slice exceeds file")
                return data[offset:offset + length]
        raise UnsupportedBinary("Universal binary 没有普通 arm64 切片")

    def entry(self):
        if self.entry_offset is not None:
            for segment in self.segments:
                if segment.file_offset <= self.entry_offset < segment.file_offset + segment.file_size:
                    return segment.address + self.entry_offset - segment.file_offset
        if "_main" in self.symbols:
            return self.symbols["_main"]
        raise UnsupportedBinary("找不到 LC_MAIN 或 _main 入口")

    def binding_records(self):
        if not self.dyld:
            return []
        result = []
        for index in (2, 4, 6):
            offset, size = self.dyld[index:index + 2]
            if offset + size > len(self.data):
                raise UnsupportedBinary("dyld bind data exceeds file")
            data = self.data[offset:offset + size]
            cursor, segment, location, kind, addend, symbol = 0, 0, 0, 1, 0, ""
            ordinal, weak = (-3 if index == 4 else 0), False

            def bind():
                if kind != 1 or not symbol or segment >= len(self.segments):
                    raise UnsupportedBinary("Unsupported or malformed dyld binding")
                target = self.segments[segment]
                actual = location & ((1 << 64) - 1)
                if actual + 8 > target.size:
                    raise UnsupportedBinary("dyld bind address outside segment")
                result.append(Binding(target.address + actual, symbol, addend, ordinal, weak))

            while cursor < len(data):
                byte = data[cursor]
                cursor += 1
                opcode, immediate = byte & 0xF0, byte & 0x0F
                if opcode == 0:
                    if index != 6:
                        break
                    segment, location, kind, addend, symbol = 0, 0, 1, 0, ""
                    ordinal, weak = 0, False
                elif opcode == 0x10:
                    ordinal = immediate
                elif opcode == 0x30:
                    ordinal = immediate - 16 if immediate else 0
                elif opcode == 0x20:
                    ordinal, cursor = uleb(data, cursor)
                elif opcode == 0x40:
                    end = data.index(0, cursor)
                    symbol = data[cursor:end].decode()
                    weak = bool(immediate & 1)
                    cursor = end + 1
                elif opcode == 0x50:
                    kind = immediate
                elif opcode == 0x60:
                    addend, cursor = sleb(data, cursor)
                elif opcode == 0x70:
                    segment = immediate
                    location, cursor = uleb(data, cursor)
                elif opcode == 0x80:
                    delta, cursor = uleb(data, cursor)
                    location += delta
                elif opcode == 0x90:
                    bind()
                    location += 8
                elif opcode == 0xA0:
                    bind()
                    delta, cursor = uleb(data, cursor)
                    location += 8 + delta
                elif opcode == 0xB0:
                    bind()
                    location += 8 + immediate * 8
                elif opcode == 0xC0:
                    count, cursor = uleb(data, cursor)
                    skip, cursor = uleb(data, cursor)
                    for _ in range(count):
                        bind()
                        location += 8 + skip
                else:
                    raise UnsupportedBinary(f"Unimplemented bind opcode 0x{opcode:x}")
        return result

    def bindings(self):
        return [(b.address, b.symbol, b.addend) for b in self.binding_records()]

    def rebases(self):
        if not self.dyld or not self.dyld[1]:
            return []
        offset, size = self.dyld[:2]
        if offset + size > len(self.data):
            raise UnsupportedBinary("Rebase data exceeds file")
        data = self.data[offset:offset + size]
        cursor, segment, location, kind = 0, 0, 0, 1
        result = []

        def emit(count, skip=0):
            nonlocal location
            if kind != 1 or segment >= len(self.segments) or count > 1_000_000:
                raise UnsupportedBinary("Unsupported rebase type or count")
            target = self.segments[segment]
            for _ in range(count):
                if location + 8 > target.size:
                    raise UnsupportedBinary("Rebase outside segment")
                result.append(target.address + location)
                location += 8 + skip

        while cursor < len(data):
            byte = data[cursor]
            cursor += 1
            opcode, immediate = byte & 0xF0, byte & 0x0F
            if opcode == 0:
                break
            if opcode == 0x10:
                kind = immediate
            elif opcode == 0x20:
                segment = immediate
                location, cursor = uleb(data, cursor)
            elif opcode == 0x30:
                delta, cursor = uleb(data, cursor)
                location += delta
            elif opcode == 0x40:
                location += immediate * 8
            elif opcode == 0x50:
                emit(immediate)
            elif opcode == 0x60:
                count, cursor = uleb(data, cursor)
                emit(count)
            elif opcode == 0x70:
                emit(1)
                delta, cursor = uleb(data, cursor)
                location += delta
            elif opcode == 0x80:
                count, cursor = uleb(data, cursor)
                skip, cursor = uleb(data, cursor)
                emit(count, skip)
            else:
                raise UnsupportedBinary(f"Unsupported rebase opcode 0x{opcode:x}")
        return result
