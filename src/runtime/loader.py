"""Map related Mach-O images into one guest address space and initialize them."""
from dataclasses import dataclass, field
import posixpath
import zipfile

from .macho import MachO, UnsupportedBinary


@dataclass
class LoadedImage:
    path: str
    image: MachO
    slide: int
    dependencies: list = field(default_factory=list)
    state: str = "collected"
    rebases: int = 0
    bindings: int = 0
    initializers: int = 0
    objc_loads: list = field(default_factory=list)
    objc_class_load_count: int = 0
    error: str | None = None


class ImageLoader:
    def __init__(self, runtime):
        self.runtime = runtime
        with zipfile.ZipFile(runtime.path) as archive:
            self.files = frozenset(archive.namelist())
        self.main_path = next(name for name in self.files if name.startswith("Payload/")
                              and name.count("/") == 2 and name.endswith("/Info.plist"))[:-11]
        self.images = {}
        self.main = None
        self.next_base = 0x200000000
        self.add_image_callbacks = []

    def resolve_path(self, name, owner):
        directory = posixpath.dirname(owner.path)

        def expand(value):
            return value.replace("@executable_path", self.main_path).replace("@loader_path", directory)

        if name.startswith("@rpath/"):
            runpaths = owner.image.rpaths + (self.main.image.rpaths if self.main else [])
            candidates = [expand(path) + name[6:] for path in runpaths]
            candidates.append(self.main_path + "/Frameworks/" + name[7:])
        else:
            candidates = [expand(name)]
        for path in candidates:
            path = posixpath.normpath(path)
            if path.startswith(self.main_path + "/") and path in self.files:
                return path
        return None

    @staticmethod
    def system_library(name):
        return name.startswith(("/System/Library/", "/usr/lib/", "@rpath/libswift"))

    def collect(self, path, image=None, main=False):
        if path in self.images:
            existing = self.images[path]
            if existing.state == "failed":
                raise UnsupportedBinary(existing.error)
            return existing
        if image is None:
            with zipfile.ZipFile(self.runtime.path) as archive:
                image = MachO(archive.read(path))
        segments = [s for s in image.segments if s.name != "__PAGEZERO" and s.size]
        if not segments:
            raise UnsupportedBinary("Image has no mapped segments: " + path)
        low = min(s.address & ~4095 for s in segments)
        high = max((s.address + s.size + 4095) & ~4095 for s in segments)
        slide = 0 if main else self.next_base - low
        if not main:
            self.next_base += high - low + 0x10000
        record = LoadedImage(path, image, slide)
        self.images[path] = record
        if main:
            self.main = record
        try:
            for dependency in image.dylibs:
                target = self.resolve_path(dependency.name, record)
                if target:
                    child = self.collect(target)
                elif self.system_library(dependency.name) or dependency.weak:
                    child = None
                else:
                    raise UnsupportedBinary(f"缺少嵌入式依赖：{dependency.name}（{path}）")
                record.dependencies.append((dependency, child))
        except Exception as exc:
            record.state = "failed"
            record.error = f"依赖收集失败 {path}: {exc}"
            raise UnsupportedBinary(record.error) from exc
        return record

    def prepare(self, path, image=None, main=False):
        record = self.collect(path, image, main)
        batch = [item for item in self.images.values() if item.state == "collected"]
        try:
            self.prepare_batch(batch)
        except Exception as exc:
            # Mapped memory and registered metadata are not rolled back. A
            # failed batch must never be reused as if it were fully prepared.
            for item in batch:
                item.state = "failed"
                item.error = f"映像准备失败 {item.path}: {exc}"
            raise UnsupportedBinary(f"映像准备失败 {path}: {exc}") from exc
        return record

    def prepare_batch(self, batch):
        runtime = self.runtime
        # All addresses/exports are allocated before any pointer is bound. This
        # also handles ordinary cycles without partially resolving an image.
        for item in batch:
            for segment in item.image.segments:
                if segment.name == "__PAGEZERO" or not segment.size:
                    continue
                start = (segment.address & ~4095) + item.slide
                end = ((segment.address + segment.size + 4095) & ~4095) + item.slide
                if end - start > 256 * 1024 * 1024:
                    raise UnsupportedBinary("Single image segment exceeds 256 MiB")
                runtime.uc.mem_map(start, end - start)
                runtime.uc.mem_write(segment.address + item.slide,
                                     item.image.data[segment.file_offset:segment.file_offset + segment.file_size])
            item.state = "mapped"
        for item in batch:
            for address in item.image.rebases():
                address += item.slide
                runtime.write64(address, runtime.read64(address) + item.slide)
                item.rebases += 1
            for binding in item.image.binding_records():
                target = self.resolve_binding(item, binding)
                runtime.write64(binding.address + item.slide, target + binding.addend)
                item.bindings += 1
        for item in batch:
            item.objc_loads.extend(runtime.load_classes(item.image, item.slide))
            item.objc_class_load_count = len(item.objc_loads)
        for item in batch:
            item.objc_loads.extend(runtime.load_categories(item.image, item.slide))
            for segment in item.image.segments:
                if segment.name != "__PAGEZERO" and segment.size:
                    start = (segment.address & ~4095) + item.slide
                    end = ((segment.address + segment.size + 4095) & ~4095) + item.slide
                    runtime.uc.mem_protect(start, end - start, segment.protection)
            item.state = "bound"
        runtime.method_cache.clear()
        for item in batch:
            for callback in tuple(self.add_image_callbacks):
                runtime.call(callback, (item.image.preferred_base + item.slide, item.slide))

    def register_add_image(self, callback):
        self.add_image_callbacks.append(callback)
        for item in tuple(self.images.values()):
            self.runtime.call(callback, (item.image.preferred_base + item.slide, item.slide))
        return 0

    def export(self, image, name, visited=None, optional=False):
        visited = set() if visited is None else visited
        key = (image.path, name)
        if key in visited:
            return None
        visited.add(key)
        symbol = image.image.exports.get(name)
        if symbol:
            if symbol.flags & 8:
                if not 1 <= symbol.ordinal <= len(image.dependencies):
                    raise UnsupportedBinary("Invalid reexport ordinal")
                dependency, target = image.dependencies[symbol.ordinal - 1]
                imported = symbol.import_name or name
                if target:
                    return self.export(target, imported, visited, optional)
                return (self.runtime.resolve_optional_import(imported) if optional
                        else self.runtime.resolve_import(imported))
            if (symbol.flags & 3) == 1 or symbol.flags & 0x10:
                raise UnsupportedBinary("TLS/resolver export is not yet supported: " + name)
            return symbol.address + (0 if (symbol.flags & 3) == 2 else image.slide)
        for dependency, target in image.dependencies:
            if dependency.reexport and target:
                found = self.export(target, name, visited, optional)
                if found is not None:
                    return found
        return None

    def resolve_binding(self, owner, binding):
        if binding.ordinal > 0:
            if binding.ordinal > len(owner.dependencies):
                raise UnsupportedBinary("Binding library ordinal exceeds dependency list")
            dependency, target = owner.dependencies[binding.ordinal - 1]
            if target:
                found = self.export(target, binding.symbol, optional=binding.weak)
            elif self.system_library(dependency.name):
                return (self.runtime.resolve_optional_import(binding.symbol) if binding.weak
                        else self.runtime.resolve_import(binding.symbol))
            else:
                found = None
        elif binding.ordinal in (0, -1):
            found = self.export(owner if binding.ordinal == 0 else self.main, binding.symbol, optional=binding.weak)
        elif binding.ordinal == -3:
            # Weak definitions are coalesced across images, but an actual
            # strong definition wins even if a weak image was loaded first.
            candidates = []
            for image in self.images.values():
                definition = image.image.exports.get(binding.symbol)
                if definition is not None:
                    if definition.flags & 8:
                        raise UnsupportedBinary("Weak coalescing through a reexport is not implemented: " + binding.symbol)
                    candidates.append((bool(definition.flags & 4), image))
            found = None
            if not any(not weak for weak, _ in candidates):
                found = self.runtime.resolve_optional_import(binding.symbol) or None
            for _, image in sorted(candidates, key=lambda entry: entry[0]):
                if found is not None:
                    break
                found = self.export(image, binding.symbol, optional=True)
                if found is not None:
                    break
            if found is None:
                found = self.runtime.resolve_optional_import(binding.symbol) or None
        elif binding.ordinal == -2:
            found = next((address for image in self.images.values()
                          if (address := self.export(image, binding.symbol, optional=binding.weak)) is not None), None)
            if found is None:
                return (self.runtime.resolve_optional_import(binding.symbol) if binding.weak
                        else self.runtime.resolve_import(binding.symbol))
        else:
            raise UnsupportedBinary(f"Unsupported binding library ordinal: {binding.ordinal}")
        if found is None:
            if binding.weak:
                return 0
            raise UnsupportedBinary(f"嵌入式依赖缺少导出 {binding.symbol}（{owner.path}）")
        return found

    def initialize(self, image):
        if image.state in ("initialized", "initializing"):
            return
        if image.state == "failed":
            raise UnsupportedBinary(image.error)
        image.state = "initializing"
        try:
            for _, dependency in image.dependencies:
                if dependency:
                    self.initialize(dependency)
            for receiver, method in self.ordered_objc_loads(image):
                self.runtime.call(method, (receiver, self.runtime.selector("load")))
                image.initializers += 1
            for section in image.image.sections:
                if section.name == "__mod_init_func":
                    for offset in range(0, section.size, 8):
                        self.runtime.call(self.runtime.read64(section.address + image.slide + offset))
                        image.initializers += 1
            image.state = "initialized"
        except Exception as exc:
            image.state = "failed"
            image.error = f"初始化失败 {image.path}: {exc}"
            raise UnsupportedBinary(image.error) from exc

    def ordered_objc_loads(self, image):
        """Preserve category order, but always send a superclass +load first."""
        classes = image.objc_loads[:image.objc_class_load_count]
        categories = image.objc_loads[image.objc_class_load_count:]
        methods = dict(classes)
        ordered, visited, pending = [], set(), set()

        def visit(receiver):
            if receiver in visited:
                return
            if receiver in pending:
                raise UnsupportedBinary("Objective-C superclass cycle during +load")
            pending.add(receiver)
            parent = self.runtime.classes[receiver]["super"]
            ancestors = {receiver}
            while parent in self.runtime.classes and parent not in methods:
                if parent in ancestors:
                    raise UnsupportedBinary("Objective-C superclass cycle during +load")
                ancestors.add(parent)
                parent = self.runtime.classes[parent]["super"]
            if parent in methods:
                visit(parent)
            pending.remove(receiver)
            visited.add(receiver)
            ordered.append((receiver, methods[receiver]))

        for receiver, _ in classes:
            visit(receiver)
        return ordered + categories

    def load(self, path):
        record = self.prepare(path)
        self.initialize(record)
        return record

    def report(self):
        return [{"path": item.path, "slide": hex(item.slide), "state": item.state,
                 "rebases": item.rebases, "bindings": item.bindings,
                 "initializers": item.initializers, "error": item.error}
                for item in self.images.values()]
