"""Original IPA reads and confined, persistent per-app data file operations."""
from collections import OrderedDict
from dataclasses import dataclass
from datetime import datetime, timezone
import errno
import hashlib
import os
import posixpath
import stat
import struct
import zipfile

from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_SP


IMPORTS = frozenset("""
_open _open$NOCANCEL _read _read$NOCANCEL _pread _pread$NOCANCEL
_lseek _close _close$NOCANCEL _stat _stat$INODE64 _lstat _lstat$INODE64
_fstat _fstat$INODE64 _access _readlink
_write _write$NOCANCEL _mkdir _unlink _rename _rmdir
""".split())


class FileError(Exception):
    def __init__(self, number):
        self.number = number


@dataclass
class Entry:
    path: str
    info: zipfile.ZipInfo | None = None
    directory: bool = False
    link: bool = False
    host: object = None

    @property
    def size(self):
        return 0 if self.directory else self.host.stat().st_size if self.host is not None else self.info.file_size


@dataclass
class Descriptor:
    entry: Entry
    offset: int = 0
    stream: object = None
    flags: int = 0

    @property
    def size(self):
        # The handle survives unlink/rename, unlike its original pathname.
        return os.fstat(self.stream.fileno()).st_size if self.entry.host is not None and self.stream else self.entry.size


class FileSystemBridge:
    CACHE_LIMIT = 32 * 1024 * 1024
    CACHE_FILE_LIMIT = 8 * 1024 * 1024

    def __init__(self, runtime):
        self.runtime = runtime
        self.archive = None
        self.entries = {}
        self.descriptors = {}
        self.cache = OrderedDict()
        self.cached_bytes = 0
        self.read_bytes = 0
        self.written_bytes = 0
        self.root = ""

    @staticmethod
    def host_error(exc):
        # errno values above 34 diverge between Darwin and Windows/Linux.
        mapping = {errno.ENAMETOOLONG: 63, errno.ENOTEMPTY: 66, errno.ELOOP: 62,
                   errno.ENOSYS: 78, errno.EOVERFLOW: 84, errno.ENOTSUP: 45}
        return FileError(mapping.get(exc.errno, exc.errno or 5))

    def is_bundle(self, path):
        self.mount()
        return (path == self.root or path.startswith(self.root + "/")
                or not path.startswith("/") and not self.runtime.sandbox)

    def host_path(self, path, allow_missing=False):
        """Validate every raw component before using a sandbox-backed path.

        Walking the raw spelling keeps missing/../file and file/../file from
        being normalized into successful paths. AppSandbox also rejects every
        Windows alias, link/reparse component and another app's guest root.
        """
        if not path:
            raise FileError(2)
        if len(path.encode("utf-8")) >= 1024:
            raise FileError(63)
        sandbox = self.runtime.sandbox
        if not sandbox:
            raise FileError(13)
        try:
            host = sandbox.resolve_guest(path)
            raw = path[len(sandbox.guest_home):] if path.startswith("/") else path
            parts = [part for part in raw.split("/") if part and part != "."]
            current = []
            for index, part in enumerate(parts):
                if part == "..":
                    current.pop()
                else:
                    current.append(part)
                component = sandbox.resolve_guest("/".join(current))
                last = index == len(parts) - 1
                if not last or path.endswith(("/", "/.")):
                    if not component.exists():
                        raise FileError(2)
                    if not component.is_dir():
                        raise FileError(20)
            if not allow_missing and not host.exists():
                raise FileError(2)
            return host
        except PermissionError:
            raise FileError(13) from None
        except OSError as exc:
            raise self.host_error(exc) from None

    def host_entry(self, path, allow_missing=False):
        host = self.host_path(path, allow_missing)
        sandbox = self.runtime.sandbox
        relative = host.relative_to(sandbox.root).as_posix()
        guest = sandbox.guest_home if relative == "." else sandbox.guest_home + "/" + relative
        return Entry(guest, directory=host.is_dir(), host=host)

    def mount(self):
        if self.archive:
            return
        archive = zipfile.ZipFile(self.runtime.path)
        prefix = self.runtime.loader.main_path
        self.root = "/Applications/" + prefix.split("/", 1)[1]
        self.entries[self.root] = Entry(self.root, directory=True)
        for info in archive.infolist():
            if not info.filename.startswith(prefix + "/"):
                continue
            relative = info.filename[len(prefix) + 1:].rstrip("/")
            parts = relative.split("/")
            if not relative or any(part in ("", ".", "..") or "\\" in part for part in parts):
                continue
            path = self.root + "/" + relative
            mode = info.external_attr >> 16
            self.entries[path] = Entry(path, info, info.is_dir() or stat.S_ISDIR(mode), stat.S_ISLNK(mode))
            while path != self.root:
                path = posixpath.dirname(path)
                self.entries.setdefault(path, Entry(path, directory=True))
        self.archive = archive

    def normalize(self, path, directory=None):
        if not path:
            raise FileError(2)
        if "\\" in path or "\0" in path:
            raise FileError(13)
        if len(path.encode("utf-8")) >= 1024:
            raise FileError(63)
        path = path if path.startswith("/") else (directory or self.root) + "/" + path
        normalized = posixpath.normpath(path)
        if normalized != self.root and not normalized.startswith(self.root + "/"):
            raise FileError(13)
        return normalized

    def resolve(self, path, follow=True, nofollow=False):
        self.mount()
        if not self.is_bundle(path):
            return self.host_entry(path)
        self.normalize(path)

        def parts(text):
            if text.startswith("/"):
                if text != self.root and not text.startswith(self.root + "/"):
                    raise FileError(13)
                text = text[len(self.root):]
            return [part for part in text.split("/") if part and part != "."]

        pending = parts(path)
        current = self.root
        links = 0
        while pending:
            if not self.entries[current].directory:
                raise FileError(20)
            component = pending.pop(0)
            if component == "..":
                if current == self.root:
                    raise FileError(13)
                current = posixpath.dirname(current)
                continue
            candidate = current + "/" + component
            entry = self.entries.get(candidate)
            if entry is None:
                raise FileError(2)
            if entry.link and (follow or pending):
                links += 1
                if nofollow or links > 40:
                    raise FileError(62)
                target = self.link_target(entry)
                self.normalize(target, current)
                if target.startswith("/"):
                    current = self.root
                pending = parts(target) + pending
            else:
                current = candidate
        entry = self.entries[current]
        if path.endswith(("/", "/.")) and not entry.directory:
            raise FileError(20)
        return entry

    def link_target(self, entry):
        if entry.size >= 1024:
            raise FileError(63)
        return self.archive.read(entry.info).decode("utf-8", "surrogateescape")

    def content(self, descriptor, offset, count):
        entry = descriptor.entry
        if descriptor.flags & 3 == 1:
            raise FileError(9)
        if entry.directory:
            raise FileError(21)
        if entry.host is None:
            count = min(count, max(0, entry.size - offset))
        if not count:
            return b""
        if entry.host is not None:
            if descriptor.stream is None:
                # NSData can read an Entry without adding a guest descriptor.
                descriptor.stream = self.open_host(self.host_path(entry.path), 0, 0)
            descriptor.stream.seek(offset)
            data = descriptor.stream.read(count)
        elif entry.size <= self.CACHE_FILE_LIMIT:
            if entry.path not in self.cache:
                data = self.archive.read(entry.info)
                while self.cache and self.cached_bytes + len(data) > self.CACHE_LIMIT:
                    _, old = self.cache.popitem(last=False)
                    self.cached_bytes -= len(old)
                self.cache[entry.path] = data
                self.cached_bytes += len(data)
            self.cache.move_to_end(entry.path)
            data = self.cache[entry.path][offset:offset + count]
        else:
            if descriptor.stream is None:
                descriptor.stream = self.archive.open(entry.info)
            descriptor.stream.seek(offset)
            data = descriptor.stream.read(count)
        self.read_bytes += len(data)
        return data

    @staticmethod
    def open_host(path, flags, mode):
        """Open binary host files; Windows handles permit POSIX unlink/rename."""
        access = flags & 3
        if os.name == "nt":
            import ctypes
            from ctypes import wintypes
            import msvcrt
            create = ctypes.WinDLL("kernel32", use_last_error=True).CreateFileW
            create.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                               wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
            create.restype = wintypes.HANDLE
            if flags & 0x200:
                disposition = 1 if flags & 0x800 else 2 if flags & 0x400 else 4
            else:
                disposition = 5 if flags & 0x400 else 3
            rights = 0x80000000 if access == 0 else 0x40000000 if access == 1 else 0xC0000000
            handle = create(str(path), rights, 7, None, disposition, 0x80, None)
            if handle == wintypes.HANDLE(-1).value:
                raise ctypes.WinError(ctypes.get_last_error())
            try:
                fd = msvcrt.open_osfhandle(handle, os.O_BINARY | (os.O_RDONLY if access == 0 else os.O_WRONLY if access == 1 else os.O_RDWR))
            except BaseException:
                ctypes.WinDLL("kernel32").CloseHandle(wintypes.HANDLE(handle))
                raise
        else:
            native = os.O_RDONLY if access == 0 else os.O_WRONLY if access == 1 else os.O_RDWR
            for guest, host in ((0x200, os.O_CREAT), (0x400, os.O_TRUNC), (0x800, os.O_EXCL)):
                if flags & guest:
                    native |= host
            fd = os.open(path, native, mode & 0o777)
        return os.fdopen(fd, "rb" if access == 0 else "wb" if access == 1 else "r+b", buffering=0)

    def open(self, path, flags, mode=0o666):
        self.mount()
        supported = 3 | 0x4 | 0x8 | 0x100 | 0x200 | 0x400 | 0x800 | 0x20000 | 0x100000 | 0x1000000 | 0x20000000
        if flags & ~supported:
            raise FileError(45)
        stream = None
        if self.is_bundle(path):
            self.normalize(path)
            if flags & (3 | 0x8 | 0x200 | 0x400):
                raise FileError(30)
            entry = self.resolve(path, nofollow=bool(flags & 0x20000000), follow=not bool(flags & 0x100))
            if entry.link:
                raise FileError(62)
        else:
            if flags & 3 == 3 or flags & 0x400 and not flags & 3:
                raise FileError(22)
            entry = self.host_entry(path, allow_missing=bool(flags & 0x200))
            if flags & 0x200 and flags & 0x800 and entry.host.exists():
                raise FileError(17)
            if flags & 0x100000 and not entry.directory:
                raise FileError(20)
            if entry.directory:
                if flags & 3 or flags & (0x200 | 0x400):
                    raise FileError(21)
            else:
                try:
                    stream = self.open_host(entry.host, flags, mode)
                except OSError as exc:
                    raise self.host_error(exc) from None
        if flags & 0x100000 and not entry.directory:
            raise FileError(20)
        descriptor = 3
        while descriptor in self.descriptors:
            descriptor += 1
        self.descriptors[descriptor] = Descriptor(entry, stream=stream, flags=flags)
        return descriptor

    def write(self, descriptor, data, offset=None):
        if not descriptor.flags & 3:
            raise FileError(9)
        if descriptor.entry.directory:
            raise FileError(21)
        if descriptor.entry.host is None:
            raise FileError(30)
        try:
            position = descriptor.offset if offset is None else offset
            if offset is None and descriptor.flags & 0x8:
                position = descriptor.size
            if position < 0:
                raise FileError(22)
            if position > (1 << 63) - 1 or len(data) > (1 << 63) - 1 - position:
                raise FileError(84)
            descriptor.stream.seek(position)
            count = descriptor.stream.write(data)
        except OSError as exc:
            raise self.host_error(exc) from None
        if offset is None:
            descriptor.offset = position + count
        self.written_bytes += count
        return count

    def descriptor(self, fd):
        if fd not in self.descriptors:
            raise FileError(9)
        return self.descriptors[fd]

    def metadata(self, entry, descriptor=None):
        # iPhoneOS16.5 ARM64 struct stat (144 bytes), checked by files_probe.c.
        data = bytearray(144)
        host = None
        if entry.host is not None:
            host = os.fstat(descriptor.stream.fileno()) if descriptor and descriptor.stream else entry.host.stat()
        if host:
            mode = (stat.S_IFDIR if entry.directory else stat.S_IFREG) | (host.st_mode & 0o777)
        else:
            mode = stat.S_IFDIR | 0o555 if entry.directory else stat.S_IFLNK | 0o777 if entry.link else stat.S_IFREG | 0o444
        if entry.info and not entry.link and not entry.directory:
            mode |= (entry.info.external_attr >> 16) & 0o111
        inode = host.st_ino & ((1 << 64) - 1) if host else int.from_bytes(hashlib.blake2b(entry.path.encode(), digest_size=8).digest(), "little")
        struct.pack_into("<IHHQII", data, 0, 2 if host else 1, mode, min(host.st_nlink, 65535) if host else 2 if entry.directory else 1, inode, 501, 501)
        stamp = int(datetime(*entry.info.date_time, tzinfo=timezone.utc).timestamp()) if entry.info else 0
        timestamps = ((host.st_atime_ns, host.st_mtime_ns, host.st_ctime_ns, getattr(host, "st_birthtime_ns", host.st_ctime_ns))
                      if host else (stamp * 10**9,) * 4)
        for offset, timestamp in zip((32, 48, 64, 80), timestamps):
            struct.pack_into("<qq", data, offset, *divmod(timestamp, 10**9))
        size = host.st_size if host and not entry.directory else entry.size
        struct.pack_into("<qqi", data, 96, size, (size + 511) // 512, 16384)
        return bytes(data)

    def mutate(self, operation, path, destination=None, mode=0o777):
        if self.is_bundle(path):
            self.normalize(path)
            raise FileError(30)
        # mkdir accepts a trailing slash on a new directory. A trailing '/.'
        # still requires that directory to exist, as with other path walks.
        lookup = path.rstrip("/") if operation == "mkdir" else path
        host = self.host_path(lookup, allow_missing=operation == "mkdir")
        if host == self.runtime.sandbox.root:
            raise FileError(16)
        if destination is not None:
            if self.is_bundle(destination):
                self.normalize(destination)
                raise FileError(18)  # EXDEV between the IPA and data mounts.
            target = self.host_path(destination, allow_missing=True)
            if target == self.runtime.sandbox.root:
                raise FileError(16)
        try:
            if operation == "mkdir":
                host.mkdir(mode=mode & 0o777)
            elif operation == "unlink":
                if host.is_dir():
                    raise FileError(21)
                host.unlink()
            elif operation == "rmdir":
                host.rmdir()
            elif operation == "rename":
                if host == target:
                    return
                if host.is_dir() and target.is_relative_to(host):
                    raise FileError(22)
                if target.exists():
                    if host.is_dir() != target.is_dir():
                        raise FileError(20 if host.is_dir() else 21)
                    if target.is_dir():
                        if next(target.iterdir(), None) is not None:
                            raise FileError(66)
                        # Windows cannot atomically replace an existing directory.
                        # Preserve both trees instead of deleting first on failure.
                        if os.name == "nt":
                            raise FileError(45)
                os.replace(host, target)
        except OSError as exc:
            raise self.host_error(exc) from None

    def close_all(self):
        for descriptor in self.descriptors.values():
            if descriptor.stream:
                descriptor.stream.close()
        self.descriptors.clear()
        self.cache.clear()
        self.cached_bytes = 0
        if self.archive:
            self.archive.close()
            self.archive = None
        self.entries.clear()

    def report(self):
        return {"mount": self.root, "open_descriptors": len(self.descriptors),
                "cached_bytes": self.cached_bytes, "read_bytes": self.read_bytes, "read_only": True,
                "sandbox_writable": bool(self.runtime.sandbox), "written_bytes": self.written_bytes}

    @staticmethod
    def signed(value):
        return value - (1 << 64) if value & (1 << 63) else value

    def handle(self, name, args):
        if name not in IMPORTS:
            return False
        name = name[1:].split("$", 1)[0]
        runtime = self.runtime
        result = 0
        try:
            if name in ("open", "stat", "lstat", "access", "readlink", "mkdir", "unlink", "rename", "rmdir") and not args[0]:
                raise FileError(14)
            if name == "open":
                flags = args[1] & 0xFFFFFFFF
                # Darwin arm64 passes the variadic mode argument on the stack.
                mode = struct.unpack("<I", runtime.uc.mem_read(runtime.uc.reg_read(UC_ARM64_REG_SP), 4))[0] if flags & 0x200 else 0o666
                result = self.open(runtime.cstring(args[0]), flags, mode)
            elif name in ("read", "pread"):
                descriptor = self.descriptor(args[0] & 0xFFFFFFFF)
                offset = self.signed(args[3]) if name == "pread" else descriptor.offset
                if offset < 0 or args[2] > (1 << 63) - 1:
                    raise FileError(22)
                data = self.content(descriptor, offset, args[2])
                if data:
                    runtime.uc.mem_write(args[1], data)
                result = len(data)
                if name == "read":
                    descriptor.offset += result
            elif name == "write":
                descriptor = self.descriptor(args[0] & 0xFFFFFFFF)
                if args[2] > (1 << 63) - 1:
                    raise FileError(22)
                # Bound each host allocation by the actual mapped guest bytes.
                # mem_read validates the buffer before any file mutation.
                data = bytes(runtime.uc.mem_read(args[1], args[2])) if args[2] else b""
                result = self.write(descriptor, data)
            elif name == "lseek":
                descriptor = self.descriptor(args[0] & 0xFFFFFFFF)
                if args[2] not in (0, 1, 2):
                    raise FileError(22)
                offset = self.signed(args[1]) + (0 if args[2] == 0 else descriptor.offset if args[2] == 1 else descriptor.size)
                if offset < 0:
                    raise FileError(22)
                if offset > (1 << 63) - 1:
                    raise FileError(84)
                descriptor.offset = result = offset
            elif name == "close":
                descriptor = self.descriptor(args[0] & 0xFFFFFFFF)
                if descriptor.stream:
                    descriptor.stream.close()
                del self.descriptors[args[0] & 0xFFFFFFFF]
            elif name in ("stat", "lstat", "fstat"):
                descriptor = self.descriptor(args[0] & 0xFFFFFFFF) if name == "fstat" else None
                entry = descriptor.entry if descriptor else self.resolve(runtime.cstring(args[0]), follow=name != "lstat")
                runtime.uc.mem_write(args[1], self.metadata(entry, descriptor))
            elif name == "access":
                entry = self.resolve(runtime.cstring(args[0]))
                mode = args[1] & 0xFFFFFFFF
                if mode & ~7:
                    raise FileError(22)
                metadata = struct.unpack_from("<H", self.metadata(entry), 4)[0]
                if ((mode & 2 and entry.host is None) or (mode & 4 and not metadata & 0o444)
                        or (mode & 2 and not metadata & 0o222) or (mode & 1 and not metadata & 0o111)):
                    raise FileError(13)
            elif name in ("mkdir", "unlink", "rename", "rmdir"):
                if name == "rename" and not args[1]:
                    raise FileError(14)
                self.mutate(name, runtime.cstring(args[0]), runtime.cstring(args[1]) if name == "rename" else None, args[1] if name == "mkdir" else 0o777)
            elif name == "readlink":
                entry = self.resolve(runtime.cstring(args[0]), follow=False)
                if not entry.link or args[2] == 0 or args[2] > (1 << 63) - 1:
                    raise FileError(22)
                data = self.link_target(entry).encode("utf-8", "surrogateescape")[:args[2]]
                runtime.uc.mem_write(args[1], data)
                result = len(data)
        except FileError as exc:
            runtime.posix.errno(exc.number)
            result = -1
        except UcError:
            runtime.posix.errno(14)
            result = -1
        except OSError as exc:
            runtime.posix.errno(self.host_error(exc).number)
            result = -1
        runtime.return_integer(result)
        return True
