"""Immutable NSData and NSBundle resources backed by the real IPA filesystem."""
import posixpath
from urllib.parse import quote

from .filesystem import FileError


class DataBridge:
    def __init__(self, runtime):
        self.runtime = runtime

    def create(self, data, receiver=None):
        runtime = self.runtime
        address = receiver or runtime.new_object(runtime.native_class("NSData"))
        obj = runtime.objects[address]
        previous = obj.pop("data_pointer", None)
        if previous:
            runtime.posix.heap.free(previous)
        obj["data"] = bytes(data)
        return address

    def file_url(self, path):
        runtime = self.runtime
        address = runtime.new_object(runtime.native_class("NSURL"))
        runtime.objects[address]["url"] = "file://" + quote(path, safe="/")
        return address

    def read_file(self, path, options):
        # MappedIfSafe may legally fall back to copying; Uncached bypasses the
        # VFS content cache. MappedAlways would require real guest VM mapping.
        if options & ~3:
            raise RuntimeError("NSData reading options require unsupported mapped I/O")
        filesystem = self.runtime.filesystem
        try:
            fd = filesystem.open(path, 0)
            descriptor = filesystem.descriptor(fd)
            try:
                entry = descriptor.entry
                if entry.directory:
                    raise FileError(21)
                # An opened file may be renamed or removed by another handle.
                # Its size and bytes must both come from this same handle.
                size = descriptor.size
                if size > self.runtime.posix.heap.limit:
                    raise FileError(12)
                if options & 2 and entry.host is None:
                    data = filesystem.archive.read(entry.info)
                    filesystem.read_bytes += len(data)
                    return data
                return filesystem.content(descriptor, 0, size)
            finally:
                try:
                    if descriptor.stream:
                        descriptor.stream.close()
                finally:
                    del filesystem.descriptors[fd]
        except OSError as exc:
            raise filesystem.host_error(exc) from None

    def error(self, number, path):
        runtime = self.runtime
        underlying = runtime.new_object(runtime.native_class("NSError"))
        runtime.objects[underlying].update(domain="NSPOSIXErrorDomain", code=number)
        error = runtime.new_object(runtime.native_class("NSError"))
        info = runtime.foundation.wrap({"NSFilePath": path})
        key = runtime.string_object("NSUnderlyingError")
        runtime.objects[info]["entries"][runtime.foundation.key(key)] = (key, underlying)
        code = 260 if number in (2, 20) else 257 if number == 13 else 256
        runtime.objects[error].update(domain="NSCocoaErrorDomain", code=code, user_info=info)
        return error

    @staticmethod
    def relative_path(value):
        if not value:
            return True
        return not value.startswith("/") and "\\" not in value and "\0" not in value and ".." not in value.split("/")

    def resource(self, bundle, name, extension, directory):
        runtime = self.runtime
        root = bundle["bundle_path"]
        filesystem = runtime.filesystem
        filesystem.mount()
        if not all(self.relative_path(value) for value in (name, extension, directory)):
            return None
        if extension and "/" in extension:
            return None
        filename = (name or "") + (("." + extension) if extension else "")
        roots = [root]
        # iOS flattened bundles normally place resources at their root. Honor
        # an actual Resources directory and development localization if present.
        if root + "/Resources" in filesystem.entries:
            roots.append(root + "/Resources")
        development = bundle["bundle_info"].get("CFBundleDevelopmentRegion")
        if development and self.relative_path(development):
            roots += [base + "/" + development + ".lproj" for base in roots[:]]
        for base in roots:
            base = posixpath.join(base, directory or "")
            if name:
                candidates = [posixpath.join(base, filename)]
            elif extension:
                candidates = [path for path, entry in filesystem.entries.items()
                              if posixpath.dirname(path) == base and not entry.directory and path.endswith("." + extension)]
            else:
                return None
            for candidate in candidates:
                try:
                    entry = filesystem.resolve(candidate)
                    if entry.path == root or entry.path.startswith(root + "/"):
                        return candidate
                except FileError:
                    continue
        return None

    def handle(self, receiver, name, selector, args, is_class):
        runtime = self.runtime
        result = 0
        if name == "NSBundle" and not is_class:
            bundle = runtime.objects[receiver]
            if selector in ("resourcePath", "resourceURL"):
                path = bundle["bundle_path"]
                try:
                    entry = runtime.filesystem.resolve(path)
                    if entry.directory:
                        result = runtime.string_object(path) if selector == "resourcePath" else self.file_url(path)
                except FileError:
                    pass
            elif selector in ("pathForResource:ofType:", "pathForResource:ofType:inDirectory:",
                              "URLForResource:withExtension:", "URLForResource:withExtension:subdirectory:"):
                resource_name = runtime.string(args[2]) if args[2] else None
                extension = runtime.string(args[3]) if args[3] else None
                directory = runtime.string(args[4]) if selector.count(":") == 3 and args[4] else None
                path = self.resource(bundle, resource_name, extension, directory)
                if path:
                    result = self.file_url(path) if selector.startswith("URL") else runtime.string_object(path)
            else:
                return False
        elif name == "NSData":
            file_initializers = {"dataWithContentsOfFile:", "initWithContentsOfFile:",
                                 "dataWithContentsOfFile:options:error:", "initWithContentsOfFile:options:error:"}
            if selector in file_initializers:
                path = runtime.string(args[2]) if args[2] else ""
                options = args[3] if selector.count(":") == 3 else 0
                error_pointer = args[4] if selector.count(":") == 3 else 0
                try:
                    data = self.read_file(path, options)
                    result = self.create(data, None if is_class else receiver)
                except FileError as exc:
                    runtime.posix.errno(exc.number)
                    if error_pointer:
                        runtime.write64(error_pointer, self.error(exc.number, path))
            elif selector in ("dataWithBytes:length:", "initWithBytes:length:"):
                if args[3] > runtime.posix.heap.limit:
                    raise RuntimeError("NSData byte length exceeds the guest memory budget")
                if args[3] and not args[2]:
                    raise RuntimeError("NSData cannot copy nonempty data from a null pointer")
                data = runtime.uc.mem_read(args[2], args[3]) if args[3] else b""
                result = self.create(data, None if is_class else receiver)
            elif is_class and selector == "data":
                result = self.create(b"")
            elif not is_class:
                obj = runtime.objects[receiver]
                data = obj.setdefault("data", b"")
                if selector == "length":
                    result = len(data)
                elif selector == "bytes":
                    if data and "data_pointer" not in obj:
                        pointer = runtime.posix.heap.allocate(len(data))
                        if not pointer:
                            raise MemoryError("NSData byte storage allocation failed")
                        runtime.uc.mem_write(pointer, data)
                        obj["data_pointer"] = pointer
                    result = obj.get("data_pointer", 0)
                elif selector == "subdataWithRange:":
                    start, length = args[2:4]
                    if start > len(data) or length > len(data) - start:
                        raise RuntimeError("NSData subdata range out of bounds")
                    result = self.create(data[start:start + length])
                elif selector == "copy":
                    result = receiver
                else:
                    return False
            else:
                return False
        else:
            return False
        runtime.return_integer(result)
        return True
