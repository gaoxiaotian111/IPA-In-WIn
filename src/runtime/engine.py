"""Execute iPhone ARM64 machine code with a small, explicit UIKit bridge.

Only implemented messages have behavior. Missing APIs fail with the call site.
The guest computes app state and runs every target/action callback.
"""
from collections import Counter, deque
import hashlib
import json
import plistlib
from pathlib import Path
import re
import secrets
import struct
import time
import zipfile

from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_INTR, UC_HOOK_MEM_INVALID, UC_PROT_EXEC
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP
import unicorn.arm64_const as arm

from .macho import MachO, UnsupportedBinary
from .package import read_ipa
from .loader import ImageLoader
from .posix import PosixBridge
from .signals import SignalBridge
from .foundation import FoundationBridge
from .foundation_locale import FoundationLocaleBridge
from .foundation_strings import FoundationStringsBridge
from .objc import ObjCBridge
from .blocks import BlockBridge
from .dispatch import DispatchBridge
from .formatting import format_guest, compare_strings
from .operations import OperationsBridge
from .uikit import UIKitBridge
from .cxx import CxxBridge, DATA_SYMBOLS, DATA as CXX_DATA
from .defaults import DefaultsBridge
from .sandbox import SandboxBridge
from .filesystem import FileSystemBridge
from .stdio import StdioBridge, DATA_SYMBOLS as STDIO_DATA, IMPORTS as STDIO_IMPORTS
from .watchdog import MONITOR
from .locale import LocaleBridge
from .atomics import AtomicBridge
from .vm import VirtualMemory
from .diagnostics import null_import_call

MASK = (1 << 64) - 1
XREGS = [getattr(arm, f"UC_ARM64_REG_X{i}") for i in range(31)]
DREGS = [getattr(arm, f"UC_ARM64_REG_D{i}") for i in range(8)]
SREGS = [getattr(arm, f"UC_ARM64_REG_S{i}") for i in range(8)]
HEAP = 0x6000000000
STACK = 0x7000000000
STUBS = 0x7F10000000
STOP = 0x7F20000000
REPLAY_IMPORT = object()


def signed(value):
    return value if value < (1 << 63) else value - (1 << 64)


class RuntimeFailure(RuntimeError):
    pass


class Runtime:
    def __init__(self, ipa, storage=None, trace=False, screen_size=(390, 700), screen_scale=2.0, sandbox=None, locale_identifier="en_US"):
        self.path = Path(ipa)
        self.info, data = read_ipa(self.path)
        self.sandbox = sandbox
        if sandbox and sandbox.bundle_id != self.info.get("CFBundleIdentifier"):
            raise ValueError("App data container identity does not match the IPA")
        self.binary_sha256 = hashlib.sha256(data).hexdigest()
        self.image = MachO(data)
        self.screen_size = tuple(screen_size)
        self.screen_scale = screen_scale
        self.uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        self.uc.mem_map(HEAP, 16 * 1024 * 1024)
        self.object_mapped_end = HEAP + 16 * 1024 * 1024
        self.object_heap_limit = 512 * 1024 * 1024
        self.object_allocations = 0
        self.uc.mem_map(STACK, 2 * 1024 * 1024)
        self.uc.mem_map(STUBS, 1024 * 1024)
        # A function import is executable code, never a stand-in data object.
        # Host mem_write still installs SVC instructions; guest loads fail.
        self.uc.mem_protect(STUBS, 1024 * 1024, UC_PROT_EXEC)
        self.uc.mem_map(STOP, 4096)
        self.next_heap = HEAP
        self.next_stub = STUBS
        self.imports = {}
        self.import_addresses = {}
        self.data_imports = {}
        self.objects = {}
        self.classes = {}
        self.meta_to_class = {}
        self.class_names = {}
        self.skipped_categories = []
        self.protocols = {}
        self.selectors = {}
        self.singleton_objects = {}
        self.instructions = 0
        self.trace = trace
        self.bridge_callbacks = 0
        self.cpu_calls = 0
        self.cpu_seconds = 0.0
        self.method_cache = {}
        self.class_initialization = {}
        self.method_types = {}
        self.selector_names = {}
        self.message_calls = Counter()
        self.import_calls = Counter()
        self.guest_calls = Counter()
        self.recent_pcs = deque(maxlen=20)
        self.recent_imports = deque(maxlen=24)
        self.failure = None
        self.last_error_call = None
        self.memory_fault = None
        self.window = None
        self.delegate = None
        self.pending_launch = None
        self.deferred = None
        self.call_depth = 0
        self.atexit_callbacks = []
        self.uncaught_exception_handler = 0
        self.logs = deque(maxlen=100)
        self.posix = PosixBridge(self)
        self.posix.initialize_thread()
        self.signals = SignalBridge(self)
        self.atomics = AtomicBridge(self)
        self.vm = VirtualMemory(self, reserved=((HEAP, HEAP + self.object_heap_limit),
                                                (self.posix.heap.base, self.posix.heap.base + self.posix.heap.limit),
                                                (CXX_DATA, CXX_DATA + 65536),
                                                (STACK, STACK + 2 * 1024 * 1024),
                                                (STUBS, STUBS + 1024 * 1024), (STOP, STOP + 4096))
                                + tuple((segment.address, segment.address + segment.size)
                                        for segment in self.image.segments if segment.name == "__PAGEZERO"))
        self.filesystem = FileSystemBridge(self)
        self.stdio = StdioBridge(self)
        self.locale = LocaleBridge(self)
        self.foundation_locale = FoundationLocaleBridge(self, locale_identifier)
        self.foundation_strings = FoundationStringsBridge(self)
        self.foundation = FoundationBridge(self)
        self.objc = ObjCBridge(self)
        self.blocks = BlockBridge(self)
        self.dispatch_queues = DispatchBridge(self)
        self.operations = OperationsBridge(self)
        self.uikit = UIKitBridge(self)
        self.cxx = CxxBridge(self)
        self.preferences = DefaultsBridge(self)
        self.sandbox_bridge = SandboxBridge(self)
        self.storage = sandbox.preferences if sandbox else Path(storage) if storage else None
        self.defaults = {}
        self.defaults_file = None
        if self.storage:
            bundle = re.sub(r"[^A-Za-z0-9_.-]", "_", self.info.get("CFBundleIdentifier", "app"))
            self.defaults_file = sandbox.preference_path() if sandbox else self.storage / (bundle + ".json")
            if self.defaults_file.exists():
                self.defaults = json.loads(self.defaults_file.read_text(encoding="utf-8"))
        self.loader = ImageLoader(self)
        self.loader.prepare(self.loader.main_path + "/" + self.info["CFBundleExecutable"], self.image, main=True)
        # Keep the JIT hot path inside Unicorn. Python is entered only for
        # imported system APIs unless detailed instruction tracing was requested.
        self.uc.hook_add(UC_HOOK_INTR, self.on_interrupt)
        if self.trace:
            self.uc.hook_add(UC_HOOK_CODE, self.on_instruction)
        self.uc.hook_add(UC_HOOK_MEM_INVALID, self.on_invalid_memory)
        self.entry_context = self.uc.context_save()

    def read64(self, address):
        return struct.unpack("<Q", self.uc.mem_read(address, 8))[0]

    def write64(self, address, value):
        self.uc.mem_write(address, struct.pack("<Q", value & MASK))

    def c_bytes(self, address, limit=16 * 1024 * 1024, require_null=True):
        if not address:
            return b""
        chars = bytearray()
        while len(chars) < limit:
            start = address + len(chars)
            size = min(4096 - (start & 4095), limit - len(chars))
            block = bytes(self.uc.mem_read(start, size))
            end = block.find(b"\0")
            if end >= 0:
                chars.extend(block[:end])
                return bytes(chars)
            chars.extend(block)
        if require_null:
            raise RuntimeFailure("字符串没有终止符")
        return bytes(chars)

    def cstring(self, address):
        return self.c_bytes(address, 65536).decode("utf-8", "replace")

    def allocate(self, size=256):
        if not 0 <= size <= self.object_heap_limit:
            raise RuntimeFailure("Invalid runtime object allocation size")
        result = self.next_heap
        end = result + ((max(1, size) + 15) & ~15)
        if end > HEAP + self.object_heap_limit:
            raise RuntimeFailure("Runtime object arena exhausted its 512 MiB limit")
        if end > self.object_mapped_end:
            mapped_end = (end + 65535) & ~65535
            self.uc.mem_map(self.object_mapped_end, mapped_end - self.object_mapped_end)
            self.object_mapped_end = mapped_end
        self.next_heap = end
        self.object_allocations += 1
        return result

    def selector(self, name):
        if name not in self.selectors:
            data = name.encode() + b"\0"
            address = self.allocate(len(data))
            self.uc.mem_write(address, data)
            self.selectors[name] = address
        return self.selectors[name]

    def native_class(self, name):
        if name in self.class_names:
            return self.class_names[name]
        address = self.allocate()
        meta = self.allocate()
        parents = {"UIButton": "UIControl", "UIControl": "UIView", "UILabel": "UIView",
                   "UIWindow": "UIView", "UIView": "UIResponder", "UIViewController": "UIResponder",
                   "UIApplication": "UIResponder", "UIResponder": "NSObject", "NSMutableDictionary": "NSDictionary",
                   "NSMutableArray": "NSArray", "NSMutableString": "NSString", "NSNumber": "NSValue",
                   "NSMutableCharacterSet": "NSCharacterSet"}
        self.classes[address] = {"name": name, "native": True, "methods": {}, "super": 0, "meta": meta}
        self.class_names[name] = address
        self.meta_to_class[meta] = address
        if name != "NSObject":
            self.classes[address]["super"] = self.native_class(parents.get(name, "NSObject"))
        parent = self.classes[address]["super"]
        root_meta = self.classes[self.class_names["NSObject"]]["meta"]
        self.write64(address, meta)
        self.write64(address + 8, parent)
        self.write64(meta, root_meta)
        self.write64(meta + 8, self.classes[parent]["meta"] if parent else address)
        return address

    def is_kind(self, receiver, wanted):
        address = receiver if receiver in self.classes else self.class_of(receiver)
        while address in self.classes:
            if address == wanted:
                return True
            address = self.classes[address]["super"]
        return False

    def native_base(self, address):
        visited = set()
        while address in self.classes and address not in visited:
            visited.add(address)
            cls = self.classes[address]
            if cls["native"]:
                return cls["name"]
            address = cls["super"]
        return "NSObject"

    def responds(self, receiver, selector, instances=False):
        if not receiver:
            return False
        if not instances and self.lookup_method(receiver, selector):
            return True
        is_class = receiver in self.classes and not instances
        generic = {"class", "conformsToProtocol:", "isKindOfClass:", "respondsToSelector:"}
        generic |= {"alloc", "new", "instancesRespondToSelector:", "load", "initialize"} if is_class else {"init"}
        if selector in generic:
            return True
        if self.uikit.responds(receiver, selector, instances):
            return True
        if is_class:
            table = {
                "NSString": {"stringWithFormat:", "stringWithUTF8String:", "stringWithCString:encoding:"},
                "NSBundle": {"mainBundle", "bundleWithPath:"},
                "NSDictionary": {"dictionary", "dictionaryWithObjects:forKeys:count:"},
                "NSMutableDictionary": {"dictionaryWithCapacity:"},
                "NSArray": {"array", "arrayWithObject:", "arrayWithObjects:count:"},
                "NSData": {"data", "dataWithContentsOfFile:", "dataWithContentsOfFile:options:error:", "dataWithBytes:length:"},
                "NSMutableArray": {"arrayWithCapacity:"},
                "NSUserDefaults": self.preferences.CLASS_METHODS,
                "NSFileManager": self.sandbox_bridge.CLASS_METHODS,
                "NSLocale": self.foundation_locale.CLASS_METHODS,
                "NSCharacterSet": self.foundation.charsets.CLASS_METHODS,
                "NSOperationQueue": {"mainQueue", "currentQueue"},
            }
        else:
            table = {
                "NSString": {"initWithFormat:", "initWithFormat:arguments:", "length", "UTF8String", "isEqualToString:", "hasPrefix:", "hasSuffix:", "stringByAppendingString:",
                             "integerValue", "intValue", "longLongValue", "boolValue", "doubleValue", "floatValue", "compare:", "compare:options:", "copy",
                             "rangeOfString:", "componentsSeparatedByString:", "substringFromIndex:", "substringToIndex:", "substringWithRange:", "stringByTrimmingCharactersInSet:"} | self.foundation_strings.INSTANCE_METHODS,
                "NSBundle": {"bundlePath", "isLoaded", "load", "principalClass", "infoDictionary", "objectForInfoDictionaryKey:",
                             "resourcePath", "resourceURL", "pathForResource:ofType:", "pathForResource:ofType:inDirectory:",
                             "URLForResource:withExtension:", "URLForResource:withExtension:subdirectory:"},
                "NSData": {"initWithContentsOfFile:", "initWithContentsOfFile:options:error:", "initWithBytes:length:",
                           "length", "bytes", "subdataWithRange:", "copy"},
                "NSDictionary": {"objectForKey:", "objectForKeyedSubscript:", "count", "allKeys", "allValues", "copy", "mutableCopy", "countByEnumeratingWithState:objects:count:"},
                "NSMutableDictionary": {"initWithCapacity:", "setObject:forKey:", "setObject:forKeyedSubscript:", "removeObjectForKey:", "removeAllObjects"},
                "NSArray": {"count", "firstObject", "lastObject", "objectAtIndex:", "objectAtIndexedSubscript:", "copy", "mutableCopy", "enumerateObjectsUsingBlock:", "countByEnumeratingWithState:objects:count:"},
                "NSMutableArray": {"initWithCapacity:", "addObject:", "addObjectsFromArray:", "containsObject:", "indexOfObject:", "removeObject:", "removeAllObjects", "removeLastObject", "removeObjectAtIndex:"},
                "NSUserDefaults": self.preferences.INSTANCE_METHODS,
                "NSFileManager": self.sandbox_bridge.INSTANCE_METHODS,
                "NSLocale": self.foundation_locale.INSTANCE_METHODS,
                "NSCharacterSet": self.foundation.charsets.INSTANCE_METHODS,
                "NSMutableCharacterSet": self.foundation.charsets.MUTABLE_METHODS,
                "NSOperationQueue": {"name", "setName:", "maxConcurrentOperationCount", "setMaxConcurrentOperationCount:", "underlyingQueue", "setUnderlyingQueue:", "operationCount", "addOperationWithBlock:", "isSuspended", "setSuspended:"},
            }
        address = receiver if receiver in self.classes else self.class_of(receiver)
        while address in self.classes:
            cls = self.classes[address]
            if instances and selector in cls["methods"]:
                return True
            if selector in table.get(cls["name"], set()):
                return True
            address = cls["super"]
        return False

    def resolve_optional_import(self, name):
        if name in STDIO_DATA or name in STDIO_IMPORTS:
            return self.resolve_import(name)
        if name in DATA_SYMBOLS:
            return self.cxx.resolve_data(name)
        from .availability import NATIVE_CLASSES, SUPPORTED_IMPORTS
        for prefix in ("_OBJC_CLASS_$_", "_OBJC_METACLASS_$_"):
            if name.startswith(prefix):
                class_name = name[len(prefix):]
                address = self.class_names.get(class_name)
                if class_name in NATIVE_CLASSES or (address and not self.classes[address]["native"]):
                    return self.resolve_import(name)
                return 0
        if name in SUPPORTED_IMPORTS or name.startswith("_objc_msgSend$"):
            return self.resolve_import(name)
        return 0

    def find_class(self, name):
        from .availability import NATIVE_CLASSES
        if name in self.class_names:
            return self.class_names[name]
        return self.native_class(name) if name in NATIVE_CLASSES else 0

    def resolve_import(self, name):
        atomic_code = self.atomics.resolve(name)
        if atomic_code is not None:
            return atomic_code
        locale_data = self.locale.resolve_data(name)
        if locale_data is not None:
            return locale_data
        foundation_locale_data = self.foundation_locale.resolve_data(name)
        if foundation_locale_data is not None:
            return foundation_locale_data
        stream_data = self.stdio.resolve_data(name)
        if stream_data is not None:
            return stream_data
        data = self.cxx.resolve_data(name)
        if data is not None:
            return data
        if name.startswith(("__ZTI", "__ZTS", "__ZTV")):
            raise UnsupportedBinary("尚未实现 C++ ABI 数据符号: " + name)
        if name == "___stack_chk_guard":
            if name not in self.data_imports:
                pointer = self.allocate(8)
                self.write64(pointer, secrets.randbits(56) << 8)
                self.data_imports[name] = pointer
            return self.data_imports[name]
        for prefix in ("_OBJC_CLASS_$_", "_OBJC_METACLASS_$_"):
            if name.startswith(prefix):
                cls = self.native_class(name[len(prefix):])
                return self.classes[cls]["meta"] if prefix == "_OBJC_METACLASS_$_" else cls
        if name == "___CFConstantStringClassReference":
            return self.native_class("NSString")
        if name == "__dispatch_main_q":
            return self.dispatch_queues.main
        notification_names = {
            "UIApplicationDidFinishLaunchingNotification", "UIApplicationDidBecomeActiveNotification",
            "UIApplicationWillResignActiveNotification", "UIApplicationDidEnterBackgroundNotification",
            "UIApplicationWillEnterForegroundNotification", "UIApplicationWillTerminateNotification",
            "UIApplicationDidReceiveMemoryWarningNotification", "UIDeviceOrientationDidChangeNotification",
            "UIWindowDidBecomeKeyNotification", "UIWindowDidBecomeVisibleNotification", "UIWindowDidResignKeyNotification",
        }
        if name.removeprefix("_") in notification_names:
            if name not in self.data_imports:
                pointer = self.allocate(8)
                self.write64(pointer, self.string_object(name[1:]))
                self.data_imports[name] = pointer
            return self.data_imports[name]
        if name in ("__NSConcreteGlobalBlock", "__NSConcreteStackBlock",
                    "__objc_empty_cache", "__objc_empty_vtable"):
            return self.native_class(name)
        return self.allocate_import_stub(name, b"\x01\x00\x00\xd4")  # svc #0 enters the host API bridge

    def allocate_import_stub(self, name, code, bridged=True):
        if name not in self.import_addresses:
            address = self.next_stub
            end = address + len(code)
            if not code or len(code) % 4 or end > STUBS + 1024 * 1024:
                raise RuntimeFailure("Import stub space exhausted or invalid ARM64 code length")
            self.uc.mem_write(address, code)
            self.next_stub = end
            self.import_addresses[name] = address
            if bridged:
                self.imports[address] = name
        return self.import_addresses[name]

    def load_methods(self, methods):
        entries = {}
        if not methods:
            return entries
        stride, count = struct.unpack("<II", self.uc.mem_read(methods, 8))
        relative, direct_selectors = bool(stride & 0x80000000), bool(stride & 0x40000000)
        stride &= 0xFFFF
        if stride < (12 if relative else 24) or count > 10000:
            raise UnsupportedBinary("无效 Objective-C method list")
        for index in range(count):
            item = methods + 8 + stride * index
            if relative:
                name_delta, type_delta, imp_delta = struct.unpack("<iii", self.uc.mem_read(item, 12))
                name_address = item + name_delta
                if not direct_selectors:
                    name_address = self.read64(name_address)
                selector = self.cstring(name_address)
                imp = item + 8 + imp_delta
                entries[selector] = imp
                self.method_types[selector, imp] = item + 4 + type_delta
            else:
                selector, imp = self.cstring(self.read64(item)), self.read64(item + 16)
                entries[selector] = imp
                self.method_types[selector, imp] = self.read64(item + 8)
        return entries

    def load_classes(self, image, slide=0):
        loads = []
        for section in image.sections:
            if section.name != "__objc_classlist":
                continue
            for offset in range(0, section.size, 8):
                address = self.read64(section.address + slide + offset)
                ro = self.read64(address + 32) & ~7
                name = self.cstring(self.read64(ro + 24))
                meta = self.read64(address)
                meta_ro = self.read64(meta + 32) & ~7
                class_methods = self.load_methods(self.read64(meta_ro + 32))
                instance_size = struct.unpack("<I", self.uc.mem_read(ro + 8, 4))[0]
                if not 8 <= instance_size <= 16 * 1024 * 1024:
                    raise UnsupportedBinary(f"Invalid Objective-C instance size {instance_size}: {name}")
                self.classes[address] = {"name": name, "native": False, "meta": meta,
                                         "instance_size": instance_size,
                                         "protocols": self.protocol_list(self.read64(ro + 40)),
                                         "methods": self.load_methods(self.read64(ro + 32)),
                                         "class_methods": class_methods,
                                         "super": self.read64(address + 8)}
                self.class_names[name] = address
                self.meta_to_class[meta] = address
                if "load" in class_methods:
                    loads.append((address, class_methods["load"]))
        return loads

    def load_categories(self, image, slide=0):
        loads = []
        for section in image.sections:
            if section.name != "__objc_catlist":
                continue
            for offset in range(0, section.size, 8):
                category = self.read64(section.address + slide + offset)
                cls = self.read64(category + 8)
                if not cls:
                    self.skipped_categories.append(self.cstring(self.read64(category)))
                    continue
                if cls not in self.classes:
                    raise UnsupportedBinary(f"Category target class is unavailable: 0x{cls:x}")
                instance_methods = self.load_methods(self.read64(category + 16))
                class_methods = self.load_methods(self.read64(category + 24))
                self.classes[cls]["methods"].update(instance_methods)
                self.classes[cls].setdefault("protocols", set()).update(self.protocol_list(self.read64(category + 32)))
                self.classes[cls].setdefault("class_methods", {}).update(class_methods)
                if "load" in class_methods:
                    loads.append((cls, class_methods["load"]))
        return loads

    def protocol_list(self, address, visited=None):
        if not address:
            return set()
        visited = set() if visited is None else visited
        count = self.read64(address)
        if count > 10000:
            raise UnsupportedBinary("Invalid Objective-C protocol count")
        names = set()
        for index in range(count):
            protocol = self.read64(address + 8 + index * 8)
            if protocol in visited:
                continue
            visited.add(protocol)
            name = self.cstring(self.read64(protocol + 8))
            self.protocols[name] = protocol
            names.add(name)
            names.update(self.protocol_list(self.read64(protocol + 16), visited))
        return names

    def conforms(self, receiver, protocol):
        name = self.cstring(self.read64(protocol + 8)) if protocol else ""
        address = receiver if receiver in self.classes else self.class_of(receiver)
        visited = set()
        while address in self.classes and address not in visited:
            visited.add(address)
            cls = self.classes[address]
            if name in cls.get("protocols", ()):
                return True
            address = cls["super"]
        return False

    def new_object(self, class_address):
        cls = self.classes.get(class_address)
        if cls is None:
            raise RuntimeFailure(f"未知 Objective-C class 0x{class_address:x}")
        address = self.allocate(max(256, cls.get("instance_size", 256)))
        self.write64(address, class_address)
        self.objects[address] = {"class": class_address, "kind": cls["name"], "frame": (0, 0, 0, 0),
                                 "children": [], "backgroundColor": None, "text": "",
                                 "textColor": "#ffffff", "font": (17, False), "textAlignment": 0,
                                 "bounds": (0, 0, 0, 0), "alpha": 1.0, "hidden": False,
                                 "clipsToBounds": False, "userInteractionEnabled": cls["name"] != "UILabel",
                                 "enabled": True, "numberOfLines": 1, "lineBreakMode": 4, "superview": 0}
        if cls["name"] == "UIViewController":
            view = self.new_object(self.native_class("UIView"))
            self.set_frame(self.objects[view], (0, 0, *self.screen_size))
            self.objects[address]["view"] = view
        return address

    def string_object(self, value):
        address = self.new_object(self.native_class("NSString"))
        self.objects[address]["text"] = value
        return address

    @staticmethod
    def set_frame(obj, frame):
        obj["frame"] = tuple(frame)
        obj["bounds"] = (*obj["bounds"][:2], *frame[2:])

    def return_doubles(self, values):
        for register, value in zip(DREGS, values):
            self.uc.reg_write(register, struct.unpack("<Q", struct.pack("<d", value))[0])
        self.uc.reg_write(UC_ARM64_REG_PC, self.uc.reg_read(XREGS[30]))

    def return_floats(self, values):
        for register, value in zip(SREGS, values):
            try:
                packed = struct.pack("<f", value)
            except OverflowError:
                packed = struct.pack("<f", float("-inf") if value < 0 else float("inf"))
            self.uc.reg_write(register, struct.unpack("<I", packed)[0])
        self.uc.reg_write(UC_ARM64_REG_PC, self.uc.reg_read(XREGS[30]))

    def detach_view(self, address):
        obj = self.objects[address]
        parent = obj["superview"]
        if parent:
            self.objects[parent]["children"].remove(address)
            obj["superview"] = 0

    def add_view(self, parent, child):
        ancestor = parent
        while ancestor:
            if ancestor == child:
                raise RuntimeFailure("UIView 层级不能包含循环")
            ancestor = self.objects[ancestor]["superview"]
        self.detach_view(child)
        self.objects[parent]["children"].append(child)
        self.objects[child]["superview"] = parent

    def bundle(self, guest_path=None):
        # Guest paths name real entries in the IPA; no archive extraction or
        # Windows path is exposed to the guest here.
        with zipfile.ZipFile(self.path) as archive:
            main_info = next(name for name in archive.namelist()
                             if re.fullmatch(r"Payload/[^/]+\.app/Info\.plist", name))
            main_prefix = main_info.rsplit("/", 1)[0]
            main_path = "/Applications/" + main_prefix.split("/", 1)[1]
            guest_path = guest_path or main_path
            if guest_path != main_path and not guest_path.startswith(main_path + "/"):
                return 0
            prefix = main_prefix + guest_path[len(main_path):]
            if prefix + "/Info.plist" not in archive.namelist():
                return 0
            metadata = plistlib.loads(archive.read(prefix + "/Info.plist"))
        key = ("NSBundle", guest_path)
        if key not in self.singleton_objects:
            address = self.new_object(self.native_class("NSBundle"))
            self.objects[address].update(bundle_path=guest_path, bundle_prefix=prefix,
                                         bundle_loaded=guest_path == main_path, bundle_info=metadata)
            self.singleton_objects[key] = address
        return self.singleton_objects[key]

    def load_bundle(self, obj):
        path = obj["bundle_prefix"] + "/" + obj["bundle_info"]["CFBundleExecutable"]
        self.loader.load(path)
        obj["bundle_loaded"] = True
        return 1

    def string(self, address):
        if address in self.objects:
            return self.objects[address]["text"]
        if not address:
            return ""
        # Constant CFString layout on arm64: isa, flags, pointer, length.
        flags = self.read64(address + 8)
        pointer = self.read64(address + 16)
        length = self.read64(address + 24)
        if length > 1024 * 1024:
            raise RuntimeFailure("无效的 NSString 长度")
        utf16 = bool(flags & 0x10)
        raw = bytes(self.uc.mem_read(pointer, length * (2 if utf16 else 1)))
        return raw.decode("utf-16le" if utf16 else "utf-8", "replace")

    def class_of(self, address):
        if address in self.classes:
            return address
        if address in self.objects:
            return self.objects[address]["class"]
        return self.read64(address)

    def initialize_class(self, address):
        state = self.class_initialization.get(address)
        if state in ("initializing", "initialized") or address not in self.classes:
            return
        self.class_initialization[address] = "initializing"
        try:
            self.initialize_class(self.classes[address]["super"])
            method = self.lookup_method(address, "initialize")
            if method:
                self.guest_calls["initialize"] += 1
                self.call(method, (address, self.selector("initialize")))
            self.class_initialization[address] = "initialized"
        except Exception:
            self.class_initialization.pop(address, None)
            raise

    def allocate_initialized(self, address):
        obj = self.call(self.resolve_import("_objc_msgSend$alloc"), (address, 0))
        return self.call(self.resolve_import("_objc_msgSend$init"), (obj, 0))

    def lookup_method(self, receiver, selector, start_class=None):
        is_class = receiver in self.classes
        address = start_class if start_class is not None else receiver if is_class else self.class_of(receiver)
        cache_key = (address, selector, is_class)
        if cache_key in self.method_cache:
            return self.method_cache[cache_key]
        visited = set()
        while address in self.classes and address not in visited:
            visited.add(address)
            cls = self.classes[address]
            methods = cls.get("class_methods", {}) if is_class else cls["methods"]
            if selector in methods:
                method = methods[selector]
                self.method_cache[cache_key] = method
                return method
            address = cls["super"]
        self.method_cache[cache_key] = None
        return None

    def on_instruction(self, uc, address, size, userdata):
        self.instructions += 1
        self.recent_pcs.append(address)

    def on_interrupt(self, uc, interrupt, userdata):
        address = uc.reg_read(UC_ARM64_REG_PC) - 4
        if address in self.imports:
            self.bridge_callbacks += 1
            name = self.imports[address]
            self.recent_imports.append({"symbol": name, "lr": hex(uc.reg_read(XREGS[30]))})
            self.import_calls[name] += 1
            try:
                self.handle_import(name)
            except Exception as exc:
                self.last_error_call = {"name": name, "arguments": [hex(value) for value in self.args()],
                                        "lr": hex(uc.reg_read(XREGS[30]))}
                self.failure = f"{name}: {exc}; LR=0x{uc.reg_read(XREGS[30]):x}"
                uc.emu_stop()
        else:
            self.failure = f"尚未实现客户程序中断 {interrupt}，PC=0x{address:x}"
            uc.emu_stop()

    def on_invalid_memory(self, uc, access, address, size, value, userdata):
        self.memory_fault = {"access": access, "address": hex(address), "size": size,
                             "pc": hex(uc.reg_read(UC_ARM64_REG_PC)),
                             "registers": {"x" + str(index): hex(uc.reg_read(register)) for index, register in enumerate(XREGS)}}
        self.failure = f"无效内存访问 type={access}, address=0x{address:x}, PC=0x{uc.reg_read(UC_ARM64_REG_PC):x}"
        imported = null_import_call(self, self.memory_fault)
        if imported:
            self.memory_fault["imported_symbol"] = imported["symbol"]
            self.memory_fault["import_context"] = imported
            self.failure += f"; 空导入指针: {imported['symbol']} (owner={imported['owner']}, weak={imported['weak']})"
        if STUBS <= address < STUBS + 1024 * 1024 and access != 24:
            symbol = self.imports.get(address & ~3, "unknown")
            self.failure += f"; 函数导入不能作为数据读取: {symbol}"
        return False

    def args(self):
        return [self.uc.reg_read(reg) for reg in XREGS[:8]]

    def double_args(self):
        return [struct.unpack("<d", struct.pack("<Q", self.uc.reg_read(reg)))[0] for reg in DREGS]

    def float_args(self):
        return [struct.unpack("<f", struct.pack("<I", self.uc.reg_read(reg)))[0] for reg in SREGS]

    def return_integer(self, result=0):
        self.uc.reg_write(XREGS[0], int(result) & MASK)
        self.uc.reg_write(UC_ARM64_REG_PC, self.uc.reg_read(XREGS[30]))

    def handle_import(self, name):
        args = self.args()
        if name == "___stack_chk_fail":
            raise RuntimeFailure("Guest stack protector detected corrupted stack")
        if (self.sandbox_bridge.handle_import(name, args) or self.locale.handle(name, args) or self.atomics.handle(name, args) or self.vm.handle(name, args) or self.stdio.handle(name, args) or self.filesystem.handle(name, args) or self.cxx.handle(name, args) or self.signals.handle(name, args) or self.posix.handle(name, args) or self.objc.handle(name, args) or
                self.blocks.handle(name, args) or self.dispatch_queues.handle(name, args)):
            return
        if name.startswith("_objc_msgSend$"):
            selector = name.split("$", 1)[1]
            self.dispatch(args[0], selector, args)
        elif name == "_objc_msgSend":
            if args[1] not in self.selector_names:
                self.selector_names[args[1]] = self.cstring(args[1])
            self.dispatch(args[0], self.selector_names[args[1]], args)
        elif name in ("_objc_msgSendSuper", "_objc_msgSendSuper2"):
            receiver, current = self.read64(args[0]), self.read64(args[0] + 8)
            class_address = receiver if receiver in self.classes else self.class_of(receiver)
            if class_address in self.classes and class_address not in self.class_initialization:
                # Replay needs the original objc_super pointer, before X0 is
                # changed to the receiver for the eventual guest IMP.
                def initialize_super_receiver():
                    self.initialize_class(class_address)
                    return REPLAY_IMPORT
                self.deferred = initialize_super_receiver
                self.uc.emu_stop()
                return
            if receiver in self.classes:
                current = self.meta_to_class.get(current, current)
            start_class = self.classes.get(current, {}).get("super", 0) if name.endswith("Super2") else current
            args[0] = receiver
            self.uc.reg_write(XREGS[0], receiver)
            self.dispatch(receiver, self.cstring(args[1]), args, start_class)
        elif name in ("_objc_getClass", "_objc_lookUpClass", "_NSClassFromString"):
            class_name = self.string(args[0]) if name == "_NSClassFromString" else self.cstring(args[0])
            self.return_integer(self.find_class(class_name))
        elif name == "_objc_getMetaClass":
            cls = self.find_class(self.cstring(args[0]))
            self.return_integer(self.classes[cls].get("meta", cls) if cls else 0)
        elif name == "_class_getName":
            cls = self.classes.get(self.objc.normalize(args[0]))
            self.return_integer(self.selector(cls["name"] if cls else "nil"))
        elif name == "_class_isMetaClass":
            self.return_integer(args[0] in self.meta_to_class)
        elif name == "_object_isClass":
            self.return_integer(args[0] in self.classes or args[0] in self.meta_to_class)
        elif name in ("_sel_registerName", "_sel_getUid"):
            self.return_integer(self.selector(self.cstring(args[0])))
        elif name == "_sel_getName":
            self.return_integer(args[0])
        elif name == "_NSStringFromSelector":
            self.return_integer(self.string_object(self.cstring(args[0])) if args[0] else 0)
        elif name == "_NSSelectorFromString":
            self.return_integer(self.selector(self.string(args[0])) if args[0] else 0)
        elif name == "_NSGetUncaughtExceptionHandler":
            self.return_integer(self.uncaught_exception_handler)
        elif name == "_NSSetUncaughtExceptionHandler":
            self.uncaught_exception_handler = args[0]
            self.return_integer()
        elif name == "_sel_isEqual":
            self.return_integer(self.cstring(args[0]) == self.cstring(args[1]))
        elif name == "_class_getSuperclass":
            parent = self.read64(args[0] + 8) if args[0] else 0
            self.return_integer(parent)
        elif name == "_objc_getProtocol":
            self.return_integer(self.protocols.get(self.cstring(args[0]), 0))
        elif name == "_NSProtocolFromString":
            self.return_integer(self.protocols.get(self.string(args[0]), 0))
        elif name == "_protocol_getName":
            self.return_integer(self.read64(args[0] + 8) if args[0] else 0)
        elif name == "_NSStringFromProtocol":
            self.return_integer(self.string_object(self.cstring(self.read64(args[0] + 8))))
        elif name == "_NSStringFromClass":
            self.return_integer(self.string_object(self.classes[self.objc.normalize(args[0])]["name"]) if args[0] else 0)
        elif name == "_class_conformsToProtocol":
            self.return_integer(self.conforms(args[0], args[1]))
        elif name == "_object_getClass":
            if args[0] in self.classes:
                self.return_integer(self.classes[args[0]].get("meta", args[0]))
            elif args[0] in self.meta_to_class:
                self.return_integer(self.read64(args[0]))
            else:
                self.return_integer(self.class_of(args[0]) if args[0] else 0)
        elif name == "_objc_opt_respondsToSelector":
            self.return_integer(self.responds(args[0], self.cstring(args[1])))
        elif name == "_objc_opt_isKindOfClass":
            self.return_integer(self.is_kind(args[0], args[1]) if args[0] else 0)
        elif name == "_objc_opt_class":
            self.return_integer(self.class_of(args[0]) if args[0] else 0)
        elif name == "_objc_alloc":
            self.dispatch(args[0], "alloc", args)
        elif name == "_objc_alloc_init":
            self.deferred = lambda: self.allocate_initialized(args[0])
            self.uc.emu_stop()
        elif name == "_objc_autoreleasePoolPush":
            self.return_integer(self.allocate())
        elif name in ("_objc_autoreleasePoolPop", "_objc_release"):
            self.return_integer()
        elif name in ("_objc_retain", "_objc_autorelease", "_objc_retainAutoreleasedReturnValue",
                      "_objc_autoreleaseReturnValue", "_objc_retainAutoreleaseReturnValue", "_objc_retainAutorelease",
                      "_objc_unsafeClaimAutoreleasedReturnValue"):
            self.return_integer(args[0])
        elif name in ("_objc_storeStrong", "_objc_storeWeak", "_objc_initWeak"):
            self.write64(args[0], args[1])
            self.return_integer(args[1] if name != "_objc_storeStrong" else 0)
        elif name in ("_objc_loadWeak", "_objc_loadWeakRetained"):
            self.return_integer(self.read64(args[0]))
        elif name == "_objc_destroyWeak":
            self.write64(args[0], 0)
            self.return_integer()
        elif name == "_UIApplicationMain":
            class_name = self.string(args[3])
            if class_name not in self.class_names:
                raise RuntimeFailure(f"找不到 AppDelegate 类 {class_name}")
            self.delegate = self.new_object(self.class_names[class_name])
            application = self.new_object(self.native_class("UIApplication"))
            self.pending_launch = (self.delegate, application)
            self.return_integer(0)
        elif name in ("_memcpy", "_memmove"):
            self.uc.mem_write(args[0], bytes(self.uc.mem_read(args[1], args[2])))
            self.return_integer(args[0])
        elif name == "_memset":
            self.uc.mem_write(args[0], bytes([args[1] & 255]) * args[2])
            self.return_integer(args[0])
        elif name == "___cxa_atexit":
            self.atexit_callbacks.append(tuple(args[:3]))
            self.return_integer(0)
        elif name in ("_NSLog", "_NSLogv"):
            stack = args[1] if name == "_NSLogv" else self.uc.reg_read(UC_ARM64_REG_SP)
            def log_message():
                self.logs.append(format_guest(self, self.string(args[0]), stack))
                return 0
            self.deferred = log_message
            self.uc.emu_stop()
        elif name == "__dyld_register_func_for_add_image":
            self.deferred = lambda: self.loader.register_add_image(args[0])
            self.uc.emu_stop()
        elif name == "__dyld_image_count":
            self.return_integer(len(self.loader.images))
        elif name == "_getsectiondata":
            image = next((image for image in self.loader.images.values()
                          if image.image.preferred_base + image.slide == args[0]), None)
            segment_name, section_name = self.cstring(args[1]), self.cstring(args[2])
            section = next((section for section in image.image.sections
                            if section.name == section_name and section.segment == segment_name), None) if image else None
            if args[3]:
                self.write64(args[3], section.size if section else 0)
            self.return_integer(section.address + image.slide if section else 0)
        elif name in ("__dyld_get_image_header", "__dyld_get_image_vmaddr_slide", "__dyld_get_image_name"):
            images = list(self.loader.images.values())
            result = 0
            if args[0] < len(images):
                image = images[args[0]]
                if name == "__dyld_get_image_header":
                    result = image.image.preferred_base + image.slide
                elif name == "__dyld_get_image_vmaddr_slide":
                    result = image.slide
                else:
                    data = ("/" + image.path).encode() + b"\0"
                    result = self.allocate(len(data))
                    self.uc.mem_write(result, data)
            self.return_integer(result)
        else:
            raise RuntimeFailure(f"尚未实现外部函数 {name}")

    def dispatch(self, receiver, selector, args, start_class=None):
        self.message_calls[selector] += 1
        if not receiver:
            for register in DREGS[:4]:
                self.uc.reg_write(register, 0)
            self.uc.reg_write(XREGS[1], 0)
            self.return_integer(0)
            return
        class_address = receiver if receiver in self.classes else self.class_of(receiver)
        if class_address in self.classes and class_address not in self.class_initialization:
            def initialize_before_message():
                self.initialize_class(class_address)
                return REPLAY_IMPORT
            self.deferred = initialize_before_message
            self.uc.emu_stop()
            return
        method = self.lookup_method(receiver, selector, start_class)
        if method:
            self.guest_calls[selector] += 1
            self.uc.reg_write(XREGS[1], self.selector(selector))
            self.uc.reg_write(UC_ARM64_REG_PC, method)
            return
        cls = self.classes.get(self.class_of(receiver))
        if not cls:
            raise RuntimeFailure(f"未知 receiver 0x{receiver:x}, selector={selector}")
        name = self.native_base(start_class if start_class else class_address)
        is_class = receiver in self.classes
        obj = self.objects.get(receiver)
        if name in ("__NSConcreteGlobalBlock", "__NSConcreteStackBlock", "__NSConcreteMallocBlock") and selector == "copy":
            self.deferred = lambda: self.blocks.copy(receiver)
            self.uc.emu_stop()
            return
        if name == "NSString" and not is_class and obj is None:
            obj = {"class": self.class_of(receiver), "kind": name, "text": self.string(receiver)}
            self.objects[receiver] = obj
        if (self.sandbox_bridge.handle_objc(receiver, name, selector, args, is_class)
                or self.foundation_locale.handle(receiver, name, selector, args, is_class)
                or self.foundation_strings.handle(receiver, name, selector, args, is_class)
                or self.preferences.handle(receiver, name, selector, args, is_class)
                or self.operations.handle(receiver, name, selector, args, is_class)
                or self.foundation.handle(receiver, name, selector, args, is_class)):
            return
        doubles = self.double_args()
        result = 0
        if is_class and selector == "new":
            self.deferred = lambda: self.allocate_initialized(receiver)
            self.uc.emu_stop()
            return
        elif is_class and selector == "alloc":
            result = self.new_object(receiver)
        elif is_class and selector in ("load", "initialize"):
            # NSObject's inherited default hooks have no implementation body.
            # Any guest implementation was already selected by lookup_method.
            result = 0
        elif is_class and selector == "instancesRespondToSelector:":
            result = self.responds(receiver, self.cstring(args[2]), instances=True)
        elif is_class and name == "UIButton" and selector == "buttonWithType:":
            result = self.new_object(receiver)
        elif is_class and name == "UIColor":
            result = self.new_object(receiver)
            if selector == "colorWithRed:green:blue:alpha:":
                channels = [max(0, min(255, round(value * 255))) for value in doubles[:4]]
                rgb = "".join(f"{value:02x}" for value in channels[:3])
                self.objects[result]["color"] = "#" + (f"{channels[3]:02x}" if channels[3] != 255 else "") + rgb
            elif selector in ("whiteColor", "blackColor"):
                self.objects[result]["color"] = "#ffffff" if selector == "whiteColor" else "#000000"
            elif selector == "clearColor":
                self.objects[result]["color"] = "#00000000"
            else:
                raise RuntimeFailure(f"UIColor {selector} 尚未实现")
        elif is_class and name == "UIFont" and selector in ("systemFontOfSize:", "boldSystemFontOfSize:"):
            result = self.new_object(receiver)
            self.objects[result]["font"] = (doubles[0], selector.startswith("bold"))
        elif name in ("NSString", "NSMutableString") and selector in ("stringWithFormat:", "initWithFormat:", "initWithFormat:arguments:"):
            pattern = self.string(args[2])
            stack = args[3] if selector.endswith("arguments:") else self.uc.reg_read(UC_ARM64_REG_SP)
            def create_formatted_string():
                text = format_guest(self, pattern, stack)
                if is_class:
                    return self.string_object(text)
                obj["text"] = text
                return receiver
            self.deferred = create_formatted_string
            self.uc.emu_stop()
            return
        elif is_class and name == "NSString" and selector in ("stringWithUTF8String:", "stringWithCString:encoding:"):
            if selector == "stringWithCString:encoding:" and args[3] != 4:
                raise RuntimeFailure("Only NSUTF8StringEncoding is currently supported")
            result = self.string_object(self.cstring(args[2])) if args[2] else 0
        elif obj and name == "NSString" and selector == "length":
            result = len(self.string(receiver).encode("utf-16le")) // 2
        elif obj and name == "NSString" and selector == "copy":
            result = receiver
        elif obj and name == "NSString" and selector in ("integerValue", "intValue", "longLongValue", "boolValue"):
            text = self.string(receiver).lstrip()
            match = re.match(r"[+-]?\d+", text)
            value = int(match.group()) if match else 0
            if selector == "boolValue":
                result = bool(value) or text.startswith(("y", "Y", "t", "T"))
            else:
                result = value
        elif obj and name == "NSString" and selector in ("doubleValue", "floatValue"):
            match = re.match(r"\s*[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?", self.string(receiver))
            values = (float(match.group()) if match else 0.0,)
            (self.return_floats if selector == "floatValue" else self.return_doubles)(values)
            return
        elif obj and name == "NSString" and selector == "rangeOfString:":
            source, needle = self.string(receiver), self.string(args[2])
            position = source.find(needle)
            location = len(source[:position].encode("utf-16le")) // 2 if position >= 0 else (1 << 63) - 1
            length = len(needle.encode("utf-16le")) // 2 if position >= 0 else 0
            self.uc.reg_write(XREGS[1], length)
            self.return_integer(location)
            return
        elif obj and name == "NSString" and selector == "componentsSeparatedByString:":
            text, separator = self.string(receiver), self.string(args[2])
            result = self.new_object(self.native_class("NSArray"))
            self.objects[result]["items"] = [self.string_object(part) for part in (text.split(separator) if separator else [text])]
        elif obj and name == "NSString" and selector in ("substringFromIndex:", "substringToIndex:", "substringWithRange:"):
            source = self.string(receiver).encode("utf-16le")
            if selector == "substringFromIndex:":
                start, end = args[2] * 2, len(source)
            elif selector == "substringToIndex:":
                start, end = 0, args[2] * 2
            else:
                start, end = args[2] * 2, (args[2] + args[3]) * 2
            if start > end or end > len(source):
                raise RuntimeFailure("NSString substring range out of bounds")
            result = self.string_object(source[start:end].decode("utf-16le"))
        elif obj and name == "NSString" and selector in ("isEqualToString:", "hasPrefix:", "hasSuffix:"):
            left, right = self.string(receiver), self.string(args[2])
            result = left == right if selector == "isEqualToString:" else left.startswith(right) if selector == "hasPrefix:" else left.endswith(right)
        elif obj and name == "NSString" and selector in ("compare:", "compare:options:"):
            result = compare_strings(self.string(receiver), self.string(args[2]), args[3] if selector.endswith("options:") else 0)
        elif obj and name == "NSString" and selector == "UTF8String":
            if "utf8_pointer" not in obj:
                data = self.string(receiver).encode("utf-8") + b"\0"
                obj["utf8_pointer"] = self.allocate(len(data))
                self.uc.mem_write(obj["utf8_pointer"], data)
            result = obj["utf8_pointer"]
        elif is_class and name == "UIScreen" and selector == "mainScreen":
            if name not in self.singleton_objects:
                self.singleton_objects[name] = self.new_object(receiver)
            result = self.singleton_objects[name]
        elif is_class and name == "NSBundle" and selector in ("mainBundle", "bundleWithPath:"):
            result = self.bundle(self.string(args[2]) if selector == "bundleWithPath:" else None)
        elif obj and name == "NSBundle" and selector == "bundlePath":
            result = self.string_object(obj["bundle_path"])
        elif obj and name == "NSBundle" and selector in ("infoDictionary", "objectForInfoDictionaryKey:"):
            if selector == "objectForInfoDictionaryKey:":
                value = obj["bundle_info"].get(self.string(args[2]))
                result = self.foundation.wrap(value) if value is not None else 0
            else:
                if "info_dictionary" not in obj:
                    obj["info_dictionary"] = self.foundation.wrap(obj["bundle_info"])
                result = obj["info_dictionary"]
        elif obj and name == "NSBundle" and selector == "isLoaded":
            result = obj["bundle_loaded"]
        elif obj and name == "NSBundle" and selector == "load":
            if not obj["bundle_loaded"]:
                self.deferred = lambda: self.load_bundle(obj)
                self.uc.emu_stop()
                return
            result = 1
        elif obj and name == "NSBundle" and selector == "principalClass":
            name = obj["bundle_info"].get("NSPrincipalClass", "")
            result = self.class_names.get(name, 0)
        elif obj and name == "NSString" and selector == "stringByAppendingString:":
            result = self.string_object(self.string(receiver) + self.string(args[2]))
        elif obj and name == "UIScreen" and selector in ("bounds", "nativeBounds", "scale", "nativeScale"):
            if selector in ("scale", "nativeScale"):
                self.return_doubles((self.screen_scale,))
            else:
                scale = self.screen_scale if selector == "nativeBounds" else 1
                self.return_doubles((0, 0, *(value * scale for value in self.screen_size)))
            return
        elif obj and selector == "init":
            result = receiver
        elif selector == "conformsToProtocol:":
            result = self.conforms(receiver, args[2])
        elif selector == "class":
            result = receiver if is_class else self.class_of(receiver)
        elif selector == "respondsToSelector:":
            result = self.responds(receiver, self.cstring(args[2]))
        elif selector == "isKindOfClass:":
            result = self.is_kind(receiver, args[2])
        elif self.uikit.handle(receiver, selector, args, is_class):
            return
        else:
            raise RuntimeFailure(f"尚未实现 {'+' if is_class else '-'}[{name} {selector}]")
        self.return_integer(result)

    def call(self, address, values=()):
        if self.call_depth >= 8:
            raise RuntimeFailure("Guest initialization recursion exceeds eight stack regions")
        self.failure = None
        self.recent_pcs.clear()
        self.uc.context_restore(self.entry_context)
        self.uc.reg_write(UC_ARM64_REG_SP, STACK + 0x1FF000 - self.call_depth * 0x20000)
        self.uc.reg_write(XREGS[30], STOP)
        for index, value in enumerate(values):
            self.uc.reg_write(XREGS[index], value & MASK)
        self.cpu_calls += 1
        self.call_depth += 1
        remaining = 3.0
        try:
            while True:
                started = time.perf_counter()
                deadline = MONITOR.arm(self.uc, remaining)
                try:
                    self.uc.emu_start(address, STOP, timeout=0,
                                      count=250_000 if self.trace else 0)
                except UcError as exc:
                    self.failure = self.failure or str(exc)
                    raise RuntimeFailure(self.failure) from exc
                finally:
                    timed_out = MONITOR.disarm(deadline)
                    elapsed = time.perf_counter() - started
                    remaining -= elapsed
                    self.cpu_seconds += elapsed
                if self.failure:
                    raise RuntimeFailure(self.failure)
                if timed_out or remaining <= 0:
                    self.failure = f"执行未正常返回，达到时间/指令上限；PC=0x{self.uc.reg_read(UC_ARM64_REG_PC):x}"
                    raise RuntimeFailure(self.failure)
                if self.deferred:
                    operation, self.deferred = self.deferred, None
                    context = self.uc.context_save()
                    try:
                        result = operation()
                    except Exception as exc:
                        self.failure = str(exc)
                        raise RuntimeFailure(self.failure) from exc
                    finally:
                        self.uc.context_restore(context)
                    if result is REPLAY_IMPORT:
                        address = self.uc.reg_read(UC_ARM64_REG_PC) - 4
                        self.uc.reg_write(UC_ARM64_REG_PC, address)
                        continue
                    self.return_integer(result)
                    address = self.uc.reg_read(UC_ARM64_REG_PC)
                    if address != STOP:
                        continue
                if self.uc.reg_read(UC_ARM64_REG_PC) != STOP:
                    self.failure = f"执行未正常返回，达到时间/指令上限；PC=0x{self.uc.reg_read(UC_ARM64_REG_PC):x}"
                    raise RuntimeFailure(self.failure)
                return signed(self.uc.reg_read(XREGS[0]))
        finally:
            self.call_depth -= 1

    def start(self):
        self.loader.initialize(self.loader.main)
        executable = ("/Applications/" + self.loader.main.path.split("/", 1)[1]).encode() + b"\0"
        name = self.allocate(len(executable))
        self.uc.mem_write(name, executable)
        argv = self.allocate(24)
        self.write64(argv, name)
        self.call(self.image.entry(), (1, argv, argv + 8, argv + 16))
        if not self.pending_launch:
            raise RuntimeFailure("程序未通过 UIApplicationMain 创建应用")
        delegate, application = self.pending_launch
        selector = "application:didFinishLaunchingWithOptions:"
        method = self.lookup_method(delegate, selector)
        if not method:
            raise RuntimeFailure("AppDelegate 启动回调尚不可用")
        self.guest_calls[selector] += 1
        self.call(method, (delegate, self.selector(selector), application, 0))
        if not self.window:
            raise RuntimeFailure("App 未创建可见 UIWindow")

    def activate(self, button_address):
        button = self.objects[button_address]
        target, selector = button["action"]
        method = self.lookup_method(target, selector)
        if not method:
            raise RuntimeFailure(f"找不到按钮回调 {selector}")
        self.guest_calls[selector] += 1
        self.call(method, (target, self.selector(selector), button_address))

    def close(self):
        self.dispatch_queues.on_pending = None
        self.filesystem.close_all()

    def scene(self):
        if not self.window:
            return {"background": "#101622", "size": self.screen_size, "views": [], "root": None}
        window = self.objects[self.window]
        controller = self.objects.get(window.get("rootViewController"))
        root_address = controller["view"] if controller else self.window
        root = self.objects[root_address]
        views = []

        def snapshot(address, origin=(0, 0)):
            obj = self.objects[address]
            node = {key: value for key, value in obj.items() if key != "children"}
            node["address"] = address
            x, y, width, height = obj["frame"]
            world = (origin[0] + x, origin[1] + y, width, height)
            if address != root_address:
                views.append({**node, "frame": world, "children": tuple(obj["children"])})
            child_origin = (world[0] - obj["bounds"][0], world[1] - obj["bounds"][1])
            node["children"] = [snapshot(child, child_origin) for child in obj["children"]]
            return node

        tree = snapshot(root_address)
        return {"background": root["backgroundColor"] or "#101622", "size": self.screen_size,
                "root": tree, "views": views}

    def report(self):
        return {"ipa": self.path.name, "bundle": self.info.get("CFBundleIdentifier"),
                "display_name": self.info.get("CFBundleDisplayName") or self.info.get("CFBundleName") or self.path.stem,
                "screen_size": self.screen_size, "screen_scale": self.screen_scale,
                "binary_sha256": self.binary_sha256,
                "images": self.loader.report(),
                "unavailable_class_categories": self.skipped_categories,
                "memory_fault": self.memory_fault,
                "c_heap": self.posix.heap.report(),
                "virtual_memory": self.vm.report(),
                "filesystem": self.filesystem.report(),
                "signals": self.signals.report(),
                "foundation_locale": self.foundation_locale.report(),
                "foundation_strings": self.foundation_strings.report(),
                "sandbox": self.sandbox.report() if self.sandbox else None,
                "object_arena": {"mapped_bytes": self.object_mapped_end - HEAP,
                                 "allocated_bytes": self.next_heap - HEAP,
                                 "allocations": self.object_allocations,
                                 "lifetime": "process"},
                "entry": hex(self.image.entry()), "architecture": "arm64", "platform": "iOS",
                "instructions": self.instructions if self.trace else None,
                "execution_mode": "instruction_trace" if self.trace else "native_jit",
                "bridge_callbacks": self.bridge_callbacks, "cpu_calls": self.cpu_calls,
                "cpu_seconds": self.cpu_seconds, "imports": dict(self.import_calls),
                "objc_messages": dict(self.message_calls),
                "guest_methods": dict(self.guest_calls), "scene": self.scene(),
                "failure": self.failure, "last_error_call": self.last_error_call,
                "logs": list(self.logs),
                "recent_imports": list(self.recent_imports),
                "recent_pcs": [hex(pc) for pc in self.recent_pcs]}
