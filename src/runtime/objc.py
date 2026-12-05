"""Objective-C method metadata and mutation for loaded guest classes."""


def split_types(encoding):
    result = []
    index = 0

    def consume(position):
        while position < len(encoding) and encoding[position] in "rnNoORV":
            position += 1
        if position >= len(encoding):
            return position
        char = encoding[position]
        position += 1
        if char == "^":
            return consume(position)
        if char in "{[(":
            closing = {"{": "}", "[": "]", "(": ")"}[char]
            while position < len(encoding) and encoding[position] != closing:
                if encoding[position] == '"':
                    position = encoding.find('"', position + 1) + 1
                    if not position:
                        raise ValueError("Unterminated Objective-C quoted type")
                elif encoding[position] in "{[(^":
                    position = consume(position)
                else:
                    position += 1
            return position + 1
        if char == "@" and position < len(encoding):
            if encoding[position] == "?":
                return position + 1
            if encoding[position] == '"':
                return encoding.find('"', position + 1) + 1
        if char == "b":
            while position < len(encoding) and encoding[position].isdigit():
                position += 1
        return position

    while index < len(encoding):
        end = consume(index)
        if end <= index or end > len(encoding):
            raise ValueError("Malformed Objective-C type encoding")
        result.append(encoding[index:end])
        index = end
        while index < len(encoding) and encoding[index] in "0123456789+-":
            index += 1
    return result


class ObjCBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.handles = {}
        self.by_method = {}
        self.block_imps = {}
        self.associated = {}
        self.native_imps = {}
        self.synchronized = {}

    def normalize(self, address):
        return self.runtime.meta_to_class.get(address, address)

    def find(self, address, selector, class_method):
        runtime = self.runtime
        address = self.normalize(address)
        visited = set()
        key = "class_methods" if class_method else "methods"
        while address in runtime.classes and address not in visited:
            visited.add(address)
            if selector in runtime.classes[address].get(key, {}):
                return address, key, selector
            if runtime.classes[address]["native"] and selector in ("init", "class", "conformsToProtocol:") and not class_method:
                thunk = "__host_objc_imp_" + str(len(self.native_imps))
                self.native_imps[thunk] = selector
                imp = runtime.resolve_import(thunk)
                runtime.classes[address][key][selector] = imp
                signature = {"init": "@16@0:8", "class": "#16@0:8", "conformsToProtocol:": "B24@0:8@16"}[selector]
                pointer = runtime.allocate(len(signature) + 1)
                runtime.uc.mem_write(pointer, signature.encode() + b"\0")
                runtime.method_types[selector, imp] = pointer
                return address, key, selector
            address = runtime.classes[address]["super"]
        return None

    def method_handle(self, method):
        if method is None:
            return 0
        runtime = self.runtime
        if method not in self.by_method:
            address = runtime.allocate(24)
            owner, kind, name = method
            imp = runtime.classes[owner][kind][name]
            runtime.write64(address, runtime.selector(name))
            runtime.write64(address + 8, runtime.method_types.get((name, imp), 0))
            runtime.write64(address + 16, imp)
            self.handles[address] = method
            self.by_method[method] = address
        return self.by_method[method]

    def implementation(self, handle):
        owner, kind, name = self.handles[handle]
        return self.runtime.classes[owner][kind][name]

    def replace(self, handle, imp):
        owner, kind, name = self.handles[handle]
        runtime = self.runtime
        old = runtime.classes[owner][kind][name]
        runtime.classes[owner][kind][name] = imp
        runtime.write64(handle + 16, imp)
        runtime.method_cache.clear()
        return old

    def handle(self, name, args):
        runtime = self.runtime
        result = 0
        if name in self.native_imps:
            runtime.dispatch(args[0], self.native_imps[name], args, start_class=0)
            return True
        if name.startswith("__host_block_imp_") and name in self.block_imps:
            from .engine import XREGS
            from unicorn.arm64_const import UC_ARM64_REG_PC
            block = self.block_imps[name]
            runtime.uc.reg_write(XREGS[1], args[0])
            runtime.uc.reg_write(XREGS[0], block)
            runtime.uc.reg_write(UC_ARM64_REG_PC, runtime.read64(block + 16))
            return True
        if name == "_imp_implementationWithBlock":
            def build():
                block = runtime.blocks.copy(args[0])
                thunk = "__host_block_imp_" + str(len(self.block_imps))
                self.block_imps[thunk] = block
                return runtime.resolve_import(thunk)
            runtime.deferred = build
            runtime.uc.emu_stop()
            return True
        if name == "_objc_sync_enter":
            if args[0]:
                self.synchronized[args[0]] = self.synchronized.get(args[0], 0) + 1
        elif name == "_objc_sync_exit":
            if args[0]:
                count = self.synchronized.get(args[0], 0)
                if count:
                    self.synchronized[args[0]] = count - 1
                else:
                    result = -1
        elif name == "_objc_getAssociatedObject":
            result = self.associated.get((args[0], args[1]), 0)
        elif name == "_objc_setAssociatedObject":
            key = args[0], args[1]
            if not args[2]:
                self.associated.pop(key, None)
            elif args[3] & 3 == 3:
                def copy_association():
                    value = runtime.call(runtime.resolve_import("_objc_msgSend$copy"), (args[2], 0))
                    self.associated[key] = value
                    return 0
                runtime.deferred = copy_association
                runtime.uc.emu_stop()
                return True
            else:
                self.associated[key] = args[2]
        elif name == "_objc_removeAssociatedObjects":
            self.associated = {key: value for key, value in self.associated.items() if key[0] != args[0]}
        elif name == "_imp_getBlock":
            result = self.block_imps.get(runtime.imports.get(args[0]), 0)
        elif name in ("_class_getInstanceMethod", "_class_getClassMethod", "_class_getMethodImplementation"):
            method = self.find(args[0], runtime.cstring(args[1]), name == "_class_getClassMethod")
            handle = self.method_handle(method)
            result = self.implementation(handle) if handle and name == "_class_getMethodImplementation" else handle
        elif name == "_method_getImplementation":
            result = self.implementation(args[0]) if args[0] else 0
        elif name in ("_method_getNumberOfArguments", "_method_copyReturnType", "_method_copyArgumentType",
                      "_method_getReturnType", "_method_getArgumentType"):
            pointer = runtime.read64(args[0] + 8) if args[0] else 0
            types = split_types(runtime.cstring(pointer)) if pointer else []
            if name == "_method_getNumberOfArguments":
                result = max(0, len(types) - 1)
            else:
                argument = "Argument" in name
                index = args[1] + 1 if argument else 0
                data = (types[index] if index < len(types) else "").encode() + b"\0"
                if "copy" in name:
                    result = runtime.posix.heap.allocate(len(data))
                    runtime.uc.mem_write(result, data)
                else:
                    destination, length = (args[2], args[3]) if argument else (args[1], args[2])
                    if length:
                        runtime.uc.mem_write(destination, data[:length - 1] + b"\0")
        elif name in ("_method_getName", "_method_getTypeEncoding"):
            result = runtime.read64(args[0] + (8 if name.endswith("Encoding") else 0)) if args[0] else 0
        elif name == "_method_exchangeImplementations":
            if args[0] and args[1]:
                first, second = self.implementation(args[0]), self.implementation(args[1])
                self.replace(args[0], second)
                self.replace(args[1], first)
        elif name == "_method_setImplementation":
            result = self.replace(args[0], args[1])
        elif name in ("_class_addMethod", "_class_replaceMethod"):
            owner = self.normalize(args[0])
            class_method = owner != args[0]
            kind = "class_methods" if class_method else "methods"
            selector = runtime.cstring(args[1])
            cls = runtime.classes.get(owner)
            if cls:
                methods = cls.setdefault(kind, {})
                old = methods.get(selector, 0)
                if name == "_class_replaceMethod" or not old:
                    methods[selector] = args[2]
                    runtime.method_types[selector, args[2]] = args[3]
                    runtime.method_cache.clear()
                    result = old if name == "_class_replaceMethod" else 1
        else:
            return False
        runtime.return_integer(result)
        return True
