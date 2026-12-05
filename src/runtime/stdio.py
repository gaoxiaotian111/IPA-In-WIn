"""Darwin standard FILE streams and bounded C formatting into guest buffers."""
import struct
import re

from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_SP

from .formatting import format_guest
from .filesystem import FileError


DATA_SYMBOLS = frozenset(("___stdinp", "___stdoutp", "___stderrp", "___sF"))
IMPORTS = frozenset("""
_printf _vprintf _fprintf _vfprintf _snprintf _vsnprintf _sprintf _vsprintf
___snprintf_chk ___vsnprintf_chk ___sprintf_chk ___vsprintf_chk
_puts _putchar _fputs _fputc _fwrite _fflush _fileno _feof _ferror _clearerr
___swbuf ___srget _write _write$NOCANCEL
_fopen _fopen$UNIX2003 _fread _fseek _fseeko _ftell _ftello _rewind _fclose
_setvbuf _setbuf _fgetc _getc _getchar _getc_unlocked _putc _putc_unlocked
""".split())


class StdioBridge:
    MAX_IO_BYTES = 64 * 1024 * 1024

    def __init__(self, runtime):
        self.runtime = runtime
        self.streams = {}
        self.symbols = {}

    def prepare(self):
        if self.symbols:
            return
        runtime = self.runtime
        # iPhoneOS 16.5 arm64 __sFILE is 152 bytes. Buffers are deliberately
        # unbuffered, so inline putc/getc fall back into __swbuf/__srget.
        array = runtime.allocate(152 * 3)
        self.symbols["___sF"] = array
        for fd, name in enumerate(("___stdinp", "___stdoutp", "___stderrp")):
            stream = array + fd * 152
            self.initialize_stream(stream, fd, fd == 0)
            pointer = runtime.allocate(8)
            runtime.write64(pointer, stream)
            self.symbols[name] = pointer

    def initialize_stream(self, stream, fd, readable, writable=None, append=False):
        runtime = self.runtime
        self.streams[stream] = {"fd": fd, "readable": readable, "writable": not readable if writable is None else writable,
                                "append": append, "direction": None, "eof": False, "error": False, "closed": False}
        self.update_flags(stream)
        runtime.uc.mem_write(stream + 18, struct.pack("<h", fd if fd <= 32767 else -1))
        runtime.write64(stream + 48, stream)
        for offset, callback in ((56, "close"), (64, "read"), (72, "seek"), (80, "write")):
            runtime.write64(stream + offset, runtime.resolve_import("__host_stdio_" + callback))

    def resolve_data(self, name):
        if name not in DATA_SYMBOLS:
            return None
        self.prepare()
        return self.symbols[name]

    def standard(self, fd):
        self.prepare()
        return next(address for address, info in self.streams.items() if info["fd"] == fd)

    def stream(self, address):
        if address not in self.streams or self.streams[address]["closed"]:
            raise FileError(9)
        return self.streams[address]

    def fail(self, stream, number):
        if stream in self.streams and not self.streams[stream]["closed"]:
            self.streams[stream]["error"] = True
            self.update_flags(stream)
        self.runtime.posix.errno(number)
        return -1

    @staticmethod
    def int32(value):
        value &= 0xFFFFFFFF
        return value - (1 << 32) if value & (1 << 31) else value

    @staticmethod
    def int64(value):
        return value - (1 << 64) if value & (1 << 63) else value

    def read(self, stream, count):
        info = self.stream(stream)
        if not info["readable"]:
            raise FileError(9)
        if not count:
            return b""
        if count < 0 or count > (1 << 63) - 1:
            raise FileError(22)
        if count > self.MAX_IO_BYTES:
            raise FileError(12)
        if info["eof"]:
            return b""
        info["direction"] = "read"
        if info["fd"] == 0:
            data = b""  # Offline runtime has no interactive terminal input.
        else:
            descriptor = self.runtime.filesystem.descriptor(info["fd"])
            data = self.runtime.filesystem.content(descriptor, descriptor.offset, count)
            descriptor.offset += len(data)
        if len(data) < count:
            info["eof"] = True
        self.update_flags(stream)
        return data

    def seek(self, stream, offset, whence):
        info = self.stream(stream)
        if info["fd"] < 3:
            raise FileError(29)
        descriptor = self.runtime.filesystem.descriptor(info["fd"])
        if whence not in (0, 1, 2):
            raise FileError(22)
        position = offset + (0 if whence == 0 else descriptor.offset if whence == 1 else descriptor.size)
        if position < 0:
            raise FileError(22)
        if position > (1 << 63) - 1:
            raise FileError(84)
        descriptor.offset = position
        info["eof"] = False
        self.update_flags(stream)
        return position

    def close(self, stream):
        info = self.stream(stream)
        try:
            if info["fd"] >= 3:
                descriptor = self.runtime.filesystem.descriptor(info["fd"])
                try:
                    if descriptor.stream:
                        descriptor.stream.close()
                finally:
                    del self.runtime.filesystem.descriptors[info["fd"]]
        finally:
            info["closed"] = True
            self.runtime.uc.mem_write(stream + 16, bytes(2))
        return 0

    def write(self, stream, data):
        info = self.stream(stream)
        if not info["writable"]:
            raise FileError(9)
        info["direction"] = "write"
        self.update_flags(stream)
        if info["fd"] >= 3:
            descriptor = self.runtime.filesystem.descriptor(info["fd"])
            return self.runtime.filesystem.write(descriptor, data)
        if data:
            self.runtime.logs.append(data.decode("utf-8", "replace"))
        return len(data)

    def flush(self, stream):
        if not stream:
            failure = None
            for address, info in self.streams.items():
                if not info["closed"] and info["writable"]:
                    try:
                        self.flush(address)
                    except FileError as exc:
                        failure = exc.number
                        self.fail(address, failure)
                    except OSError as exc:
                        failure = self.runtime.filesystem.host_error(exc).number
                        self.fail(address, failure)
            if failure is not None:
                raise FileError(failure)
            return 0
        info = self.stream(stream)
        if info["fd"] >= 3:
            descriptor = self.runtime.filesystem.descriptor(info["fd"])
            if descriptor.stream:
                descriptor.stream.flush()
        return 0

    def update_flags(self, stream):
        info = self.stream(stream)
        flags = 2  # __SNBF: these streams perform unbuffered host I/O.
        if info["readable"] and info["writable"]:
            flags |= 0x10  # __SRW, plus the current read/write direction.
            flags |= 4 if info["direction"] == "read" else 8 if info["direction"] == "write" else 0
        else:
            flags |= 4 if info["readable"] else 8
        flags |= 0x100 if info["append"] else 0
        flags |= 0x20 if info["eof"] else 0
        flags |= 0x40 if info["error"] else 0
        self.runtime.uc.mem_write(stream + 16, struct.pack("<H", flags))

    def handle(self, name, args):
        runtime = self.runtime
        if name not in IMPORTS and not name.startswith("__host_stdio_"):
            return False
        if name in ("_fopen", "_fopen$UNIX2003", "_fread", "_fseek", "_fseeko", "_ftell", "_ftello", "_rewind", "_fclose", "_setvbuf", "_setbuf",
                    "_fgetc", "_getc", "_getchar", "_getc_unlocked", "___srget", "_putc", "_putc_unlocked",
                    "_fwrite", "_fputs", "_fputc", "___swbuf", "_fflush", "_fileno", "_feof", "_ferror", "_clearerr") or name.startswith("__host_stdio_"):
            return self.handle_file(name, args)
        result = 0
        if name in ("_printf", "_vprintf", "_fprintf", "_vfprintf", "_snprintf", "_vsnprintf", "_sprintf", "_vsprintf",
                    "___snprintf_chk", "___vsnprintf_chk", "___sprintf_chk", "___vsprintf_chk"):
            fortified = name.endswith("_chk")
            variadic_list = name in ("_vprintf", "_vfprintf", "_vsnprintf", "_vsprintf", "___vsnprintf_chk", "___vsprintf_chk")
            bounded = name in ("_snprintf", "_vsnprintf", "___snprintf_chk", "___vsnprintf_chk")
            buffer = bounded or name in ("_sprintf", "_vsprintf", "___sprintf_chk", "___vsprintf_chk")
            prefix = (4 if bounded else 3) if fortified else 2 if bounded else 1 if buffer or name in ("_fprintf", "_vfprintf") else 0
            pattern = runtime.c_bytes(args[prefix]).decode("latin1")
            arguments = args[prefix + 1] if variadic_list else runtime.uc.reg_read(UC_ARM64_REG_SP)
            destination = args[0] if buffer else None
            stream = args[0] if name in ("_fprintf", "_vfprintf") else self.standard(1)
            size = args[1] if bounded else None
            object_limit = args[3 if bounded else 2] if fortified else (1 << 64) - 1
            if fortified and bounded and size > object_limit:
                raise RuntimeError("Fortified snprintf destination bound exceeds object size")

            def print_formatted():
                data = format_guest(runtime, pattern, arguments, byte_mode=True)
                if buffer:
                    if fortified and not bounded and len(data) + 1 > object_limit:
                        raise RuntimeError("Fortified sprintf output exceeds destination object size")
                    if size is None or size:
                        runtime.uc.mem_write(destination, (data if size is None else data[:size - 1]) + b"\0")
                    return len(data)
                try:
                    return self.write(stream, data)
                except FileError as exc:
                    return self.fail(stream, exc.number)
                except OSError as exc:
                    return self.fail(stream, runtime.filesystem.host_error(exc).number)

            runtime.deferred = print_formatted
            runtime.uc.emu_stop()
            return True
        stream = 0
        try:
            if name == "_puts":
                stream = self.standard(1)
                result = 0 if self.write(stream, runtime.c_bytes(args[0]) + b"\n") >= 0 else -1
            elif name in ("_write", "_write$NOCANCEL"):
                if args[0] not in (1, 2):
                    return runtime.filesystem.handle(name, args)
                stream = self.standard(args[0])
                if args[2] > self.MAX_IO_BYTES:
                    raise FileError(12)
                result = self.write(stream, bytes(runtime.uc.mem_read(args[1], args[2])) if args[2] else b"")
            elif name == "_putchar":
                stream = self.standard(1)
                result = args[0] & 255 if self.write(stream, bytes([args[0] & 255])) == 1 else -1
            else:
                raise RuntimeError("Standard FILE operation not implemented: " + name)
        except FileError as exc:
            result = self.fail(stream, exc.number)
        except UcError:
            result = self.fail(stream, 14)
        except OSError as exc:
            result = self.fail(stream, runtime.filesystem.host_error(exc).number)
        runtime.return_integer(result)
        return True

    def handle_file(self, name, args):
        runtime = self.runtime
        result = 0
        stream = args[0]
        try:
            if name in ("_fopen", "_fopen$UNIX2003"):
                stream = 0
                if not args[0] or not args[1]:
                    raise FileError(14)
                mode = runtime.cstring(args[1])
                if not re.fullmatch(r"[rwa][b+ex]*", mode) or any(mode.count(flag) > 1 for flag in "b+ex"):
                    raise FileError(22)
                if "x" in mode and mode[0] != "w":
                    raise FileError(22)
                flags = (2 if "+" in mode else 0 if mode[0] == "r" else 1)
                flags |= {"r": 0, "w": 0x200 | 0x400, "a": 0x200 | 0x8}[mode[0]]
                flags |= 0x800 if "x" in mode else 0
                flags |= 0x1000000 if "e" in mode else 0
                fd = runtime.filesystem.open(runtime.cstring(args[0]), flags)
                if mode[0] == "a":
                    descriptor = runtime.filesystem.descriptor(fd)
                    descriptor.offset = descriptor.size
                result = runtime.allocate(152)
                self.initialize_stream(result, fd, mode[0] == "r" or "+" in mode,
                                       mode[0] != "r" or "+" in mode, mode[0] == "a")
            elif name == "_fread":
                stream = args[3]
                if args[1] and args[2]:
                    count = args[1] * args[2]
                    if count > (1 << 63) - 1:
                        raise FileError(22)
                    data = self.read(stream, count)
                    if data:
                        runtime.uc.mem_write(args[0], data)
                    result = len(data) // args[1]
            elif name == "_fwrite":
                stream = args[3]
                if args[1] and args[2]:
                    count = args[1] * args[2]
                    if count > (1 << 63) - 1:
                        raise FileError(22)
                    if count > self.MAX_IO_BYTES:
                        raise FileError(12)
                    written = self.write(stream, bytes(runtime.uc.mem_read(args[0], count)))
                    if written < count:
                        self.fail(stream, 5)
                    result = written // args[1]
            elif name == "_fputs":
                stream = args[1]
                data = runtime.c_bytes(args[0])
                result = 0 if self.write(stream, data) == len(data) else self.fail(stream, 5)
            elif name in ("_fputc", "___swbuf"):
                stream = args[1]
                result = args[0] & 255 if self.write(stream, bytes([args[0] & 255])) == 1 else self.fail(stream, 5)
            elif name == "_fflush":
                result = self.flush(stream)
            elif name in ("_fileno", "_feof", "_ferror", "_clearerr"):
                info = self.stream(stream)
                if name == "_fileno":
                    result = info["fd"]
                elif name == "_clearerr":
                    info.update(eof=False, error=False)
                    self.update_flags(stream)
                else:
                    result = info["eof" if name == "_feof" else "error"]
            elif name in ("_fseek", "_fseeko", "__host_stdio_seek"):
                position = self.seek(stream, self.int64(args[1]), self.int32(args[2]))
                result = position if name.startswith("__host") else 0
            elif name in ("_ftell", "_ftello"):
                info = self.stream(stream)
                if info["fd"] < 3:
                    raise FileError(29)
                result = runtime.filesystem.descriptor(info["fd"]).offset
            elif name == "_rewind":
                self.seek(stream, 0, 0)
                self.stream(stream).update(eof=False, error=False)
                self.update_flags(stream)
            elif name in ("_fclose", "__host_stdio_close"):
                result = self.close(stream)
            elif name in ("_setvbuf", "_setbuf"):
                self.stream(stream)
                if (name == "_setvbuf" and self.int32(args[2]) != 2) or (name == "_setbuf" and args[1]):
                    raise FileError(45)
                # These streams already use the SDK fallback callbacks for
                # every byte, so _IONBF is an actual behavior, not a promise.
            elif name == "__host_stdio_read":
                count = self.int32(args[2])
                data = self.read(stream, count)
                if data:
                    runtime.uc.mem_write(args[1], data)
                result = len(data)
            elif name == "__host_stdio_write":
                count = self.int32(args[2])
                if count < 0:
                    raise FileError(22)
                if count > self.MAX_IO_BYTES:
                    raise FileError(12)
                result = self.write(stream, bytes(runtime.uc.mem_read(args[1], count)) if count else b"")
            elif name in ("_fgetc", "_getc", "_getc_unlocked", "_getchar", "___srget"):
                stream = self.standard(0) if name == "_getchar" else stream
                data = self.read(stream, 1)
                result = data[0] if data else -1
            elif name in ("_putc", "_putc_unlocked"):
                stream = args[1]
                result = args[0] & 255 if self.write(stream, bytes([args[0] & 255])) >= 0 else -1
            else:
                raise RuntimeError("Standard FILE operation not implemented: " + name)
        except FileError as exc:
            self.fail(stream, exc.number)
            result = 0 if name in ("_fopen", "_fopen$UNIX2003", "_fread", "_fwrite") else -1
        except UcError:
            self.fail(stream, 14)
            result = 0 if name in ("_fopen", "_fopen$UNIX2003", "_fread", "_fwrite") else -1
        except OSError as exc:
            self.fail(stream, runtime.filesystem.host_error(exc).number)
            result = 0 if name in ("_fopen", "_fopen$UNIX2003", "_fread", "_fwrite") else -1
        runtime.return_integer(result)
        return True
