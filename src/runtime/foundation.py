"""Foundation collections with explicit guest object identities."""
import time
from urllib.parse import urlsplit, unquote, quote
from .data import DataBridge
from .charsets import CharacterSetBridge


class FoundationBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.data = DataBridge(runtime)
        self.charsets = CharacterSetBridge(runtime)

    def key(self, address):
        runtime = self.runtime
        if not address:
            raise ValueError("Dictionary key cannot be nil")
        if address in runtime.objects and "number" in runtime.objects[address]:
            return ("number", runtime.objects[address]["number"])
        cls = runtime.classes.get(runtime.class_of(address), {})
        if cls.get("name") in ("NSString", "NSMutableString", "___CFConstantStringClassReference"):
            return ("string", runtime.string(address))
        return ("object", address)

    def wrap(self, value):
        runtime = self.runtime
        if isinstance(value, str):
            return runtime.string_object(value)
        if isinstance(value, (bool, int, float)):
            result = runtime.new_object(runtime.native_class("NSNumber"))
            runtime.objects[result]["number"] = value
            return result
        if isinstance(value, list):
            result = runtime.new_object(runtime.native_class("NSArray"))
            runtime.objects[result]["items"] = [self.wrap(item) for item in value]
            return result
        if isinstance(value, dict):
            result = runtime.new_object(runtime.native_class("NSDictionary"))
            entries = {}
            for key, item in value.items():
                address = self.wrap(key)
                entries[self.key(address)] = (address, self.wrap(item))
            runtime.objects[result]["entries"] = entries
            return result
        if isinstance(value, bytes):
            result = runtime.new_object(runtime.native_class("NSData"))
            runtime.objects[result]["data"] = value
            return result
        raise ValueError("Unsupported property-list value: " + type(value).__name__)

    def handle(self, receiver, name, selector, args, is_class):
        runtime = self.runtime
        if (self.data.handle(receiver, name, selector, args, is_class)
                or self.charsets.handle(receiver, name, selector, args, is_class)):
            return True
        result = 0
        dictionaries = ("NSDictionary", "NSMutableDictionary")
        arrays = ("NSArray", "NSMutableArray")
        if not is_class and name in dictionaries + arrays and selector == "countByEnumeratingWithState:objects:count:":
            obj = runtime.objects[receiver]
            values = list(obj.get("items", [])) if name in arrays else [pair[0] for pair in obj.get("entries", {}).values()]
            index = runtime.read64(args[2])
            if "mutation_pointer" not in obj:
                obj["mutation_pointer"] = runtime.allocate(8)
            count = min(args[4], max(0, len(values) - index))
            for offset, value in enumerate(values[index:index + count]):
                runtime.write64(args[3] + offset * 8, value)
            runtime.write64(args[2], index + count)
            runtime.write64(args[2] + 8, args[3])
            runtime.write64(args[2] + 16, obj["mutation_pointer"])
            runtime.return_integer(count)
            return True
        if name == "UIDevice":
            if is_class and selector == "currentDevice":
                if name not in runtime.singleton_objects:
                    runtime.singleton_objects[name] = runtime.new_object(receiver)
                result = runtime.singleton_objects[name]
            elif not is_class:
                tablet = min(runtime.screen_size) >= 700
                values = {"name": "IPA Workbench", "model": "iPad" if tablet else "iPhone",
                          "localizedModel": "iPad" if tablet else "iPhone", "systemName": "iOS", "systemVersion": "16.5"}
                if selector in values:
                    result = runtime.string_object(values[selector])
                elif selector == "userInterfaceIdiom":
                    result = int(tablet)
                elif selector == "orientation":
                    result = 3 if runtime.screen_size[0] > runtime.screen_size[1] else 1
                else:
                    return False
            else:
                return False
        elif name == "NSURLSessionConfiguration" and is_class and selector in ("ephemeralSessionConfiguration", "defaultSessionConfiguration"):
            result = runtime.new_object(receiver)
            runtime.objects[result]["ephemeral"] = selector.startswith("ephemeral")
        elif name == "NSURLSession" and is_class and selector in ("sessionWithConfiguration:", "sessionWithConfiguration:delegate:delegateQueue:"):
            result = runtime.new_object(receiver)
            runtime.objects[result].update(configuration=args[2], delegate=args[3] if selector.count(":") > 1 else 0,
                                          delegateQueue=args[4] if selector.count(":") > 1 else 0)
        elif name == "NSURLSession" and not is_class and selector == "dataTaskWithURL:":
            result = runtime.new_object(runtime.native_class("NSURLSessionDataTask"))
            runtime.objects[result].update(url=args[2], session=receiver, task_state=1, task_error=0)
        elif name == "NSURLSession" and not is_class and selector == "finishTasksAndInvalidate":
            runtime.objects[receiver]["invalidated"] = True
        elif name == "NSURLSessionDataTask" and not is_class:
            task = runtime.objects[receiver]
            if selector in ("resume", "cancel"):
                session = runtime.objects[task["session"]]
                if session.get("delegate"):
                    raise RuntimeError("Network task delegate callbacks are not yet supported")
                # The offline runtime reports a real offline failure, never a
                # fabricated response or success. No host network is contacted.
                error = runtime.new_object(runtime.native_class("NSError"))
                runtime.objects[error].update(domain="NSURLErrorDomain", code=-999 if selector == "cancel" else -1009)
                task.update(task_state=3, task_error=error)
            elif selector == "state":
                result = task["task_state"]
            elif selector == "error":
                result = task["task_error"]
            else:
                return False
        elif name == "NSError" and not is_class:
            if selector == "code":
                result = runtime.objects[receiver]["code"]
            elif selector == "domain":
                result = runtime.string_object(runtime.objects[receiver]["domain"])
            elif selector == "userInfo":
                obj = runtime.objects[receiver]
                if "user_info" not in obj:
                    obj["user_info"] = self.wrap({})
                result = obj["user_info"]
            else:
                return False
        elif name == "NSURL":
            if is_class and selector in ("URLWithString:", "fileURLWithPath:"):
                text = runtime.string(args[2])
                if selector == "fileURLWithPath:":
                    text = "file://" + quote(text, safe="/")
                try:
                    urlsplit(text)
                except ValueError:
                    runtime.return_integer(0)
                    return True
                result = runtime.new_object(receiver)
                runtime.objects[result]["url"] = text
            elif not is_class and "url" in runtime.objects[receiver]:
                text = runtime.objects[receiver]["url"]
                parsed = urlsplit(text)
                properties = {"absoluteString": text, "scheme": parsed.scheme, "host": parsed.hostname,
                              "path": unquote(parsed.path), "query": parsed.query,
                              "lastPathComponent": unquote(parsed.path.rsplit("/", 1)[-1])}
                if selector in properties:
                    value = properties[selector]
                    result = runtime.string_object(value) if value is not None else 0
                elif selector == "isFileURL":
                    result = parsed.scheme == "file"
                elif selector == "pathComponents":
                    path = unquote(parsed.path)
                    parts = (["/"] if path.startswith("/") else []) + [part for part in path.split("/") if part]
                    result = runtime.new_object(runtime.native_class("NSArray"))
                    runtime.objects[result]["items"] = [runtime.string_object(part) for part in parts]
                else:
                    return False
            else:
                return False
        elif name == "NSDate":
            if is_class and selector in ("date", "dateWithTimeIntervalSince1970:", "dateWithTimeIntervalSinceNow:"):
                result = runtime.new_object(receiver)
                interval = runtime.double_args()[0]
                stamp = interval if selector == "dateWithTimeIntervalSince1970:" else time.time() + (interval if selector.endswith("Now:") else 0)
                runtime.objects[result]["timestamp"] = stamp
            elif not is_class and selector in ("timeIntervalSince1970", "timeIntervalSinceReferenceDate", "timeIntervalSinceNow"):
                stamp = runtime.objects[receiver]["timestamp"]
                offset = 978307200 if selector == "timeIntervalSinceReferenceDate" else time.time() if selector == "timeIntervalSinceNow" else 0
                runtime.return_doubles((stamp - offset,))
                return True
            else:
                return False
        elif name == "NSNotificationCenter":
            if is_class and selector == "defaultCenter":
                if name not in runtime.singleton_objects:
                    runtime.singleton_objects[name] = runtime.new_object(receiver)
                result = runtime.singleton_objects[name]
            elif not is_class:
                observers = runtime.objects[receiver].setdefault("observers", [])
                if selector == "addObserver:selector:name:object:":
                    observers.append({"target": args[2], "action": runtime.cstring(args[3]),
                                      "name": runtime.string(args[4]) if args[4] else None, "object": args[5]})
                elif selector == "addObserverForName:object:queue:usingBlock:":
                    if args[4]:
                        raise RuntimeError("Notification observer queue scheduling is not yet implemented")
                    def add_block():
                        block = runtime.blocks.copy(args[5])
                        token = runtime.new_object(runtime.native_class("NSObject"))
                        observers.append({"target": token, "block": block,
                                          "name": runtime.string(args[2]) if args[2] else None, "object": args[3]})
                        return token
                    runtime.deferred = add_block
                    runtime.uc.emu_stop()
                    return True
                elif selector in ("removeObserver:", "removeObserver:name:object:"):
                    observers[:] = [entry for entry in observers if not (entry["target"] == args[2]
                                     and (selector == "removeObserver:" or
                                          ((not args[3] or runtime.string(args[3]) == entry["name"]) and
                                           (not args[4] or args[4] == entry["object"]))))]
                elif selector in ("postNotificationName:object:", "postNotificationName:object:userInfo:"):
                    event_name = runtime.string(args[2])
                    notification = runtime.new_object(runtime.native_class("NSNotification"))
                    runtime.objects[notification].update(name=args[2], notification_object=args[3],
                                                         userInfo=args[4] if selector.endswith("userInfo:") else 0)
                    targets = [entry for entry in observers if (entry["name"] is None or entry["name"] == event_name)
                               and (not entry["object"] or entry["object"] == args[3])]

                    def notify():
                        for entry in targets:
                            if "block" in entry:
                                block = entry["block"]
                                runtime.call(runtime.read64(block + 16), (block, notification))
                            else:
                                target, action = entry["target"], entry["action"]
                                method = runtime.lookup_method(target, action)
                                if not method:
                                    raise RuntimeError("Notification observer method missing: " + action)
                                runtime.call(method, (target, runtime.selector(action), notification))
                        return 0

                    runtime.deferred = notify
                    runtime.uc.emu_stop()
                    return True
                else:
                    return False
            else:
                return False
        elif name == "NSNotification" and not is_class:
            if selector in ("name", "object", "userInfo"):
                result = runtime.objects[receiver]["notification_object" if selector == "object" else selector]
            else:
                return False
        elif name == "NSNumber":
            if is_class and selector.startswith("numberWith"):
                type_name = selector[len("numberWith"):-1]
                if type_name == "Float":
                    value = runtime.float_args()[0]
                elif type_name == "Double":
                    value = runtime.double_args()[0]
                elif type_name == "Bool":
                    value = int(bool(args[2]))
                else:
                    bits = {"Char": 8, "UnsignedChar": 8, "Short": 16, "UnsignedShort": 16,
                            "Int": 32, "UnsignedInt": 32, "Long": 64, "UnsignedLong": 64,
                            "LongLong": 64, "UnsignedLongLong": 64, "Integer": 64, "UnsignedInteger": 64}.get(type_name)
                    if bits is None:
                        return False
                    value = args[2] & ((1 << bits) - 1)
                    if not type_name.startswith("Unsigned") and value >= (1 << (bits - 1)):
                        value -= 1 << bits
                result = runtime.new_object(receiver)
                runtime.objects[result]["number"] = value
            elif not is_class and "number" in runtime.objects[receiver]:
                value = runtime.objects[receiver]["number"]
                if selector in ("floatValue", "doubleValue"):
                    (runtime.return_floats if selector == "floatValue" else runtime.return_doubles)((float(value),))
                    return True
                if selector in ("intValue", "integerValue", "unsignedIntegerValue", "longLongValue", "unsignedLongLongValue", "unsignedIntValue"):
                    result = int(value)
                elif selector == "boolValue":
                    result = int(bool(value))
                elif selector in ("stringValue", "description"):
                    result = runtime.string_object(str(value))
                else:
                    return False
            else:
                return False
        elif name == "NSNull" and is_class and selector == "null":
            if "NSNull" not in runtime.singleton_objects:
                runtime.singleton_objects["NSNull"] = runtime.new_object(receiver)
            result = runtime.singleton_objects["NSNull"]
        elif name in dictionaries:
            if is_class and selector in ("dictionary", "dictionaryWithCapacity:", "dictionaryWithObjects:forKeys:count:"):
                result = runtime.new_object(receiver)
                entries = runtime.objects[result].setdefault("entries", {})
                if selector == "dictionaryWithObjects:forKeys:count:":
                    for index in range(args[4]):
                        key = runtime.read64(args[3] + index * 8)
                        value = runtime.read64(args[2] + index * 8)
                        if not value:
                            raise ValueError("Dictionary value cannot be nil")
                        entries[self.key(key)] = (key, value)
            elif not is_class:
                obj = runtime.objects[receiver]
                entries = obj.setdefault("entries", {})
                if selector in ("init", "initWithCapacity:"):
                    result = receiver
                elif selector in ("setObject:forKey:", "setObject:forKeyedSubscript:"):
                    key = self.key(args[3])
                    if not args[2]:
                        if selector == "setObject:forKeyedSubscript:":
                            entries.pop(key, None)
                        else:
                            raise ValueError("Dictionary value cannot be nil")
                    else:
                        entries[key] = (args[3], args[2])
                elif selector in ("objectForKey:", "objectForKeyedSubscript:"):
                    result = entries.get(self.key(args[2]), (0, 0))[1] if args[2] else 0
                elif selector == "removeObjectForKey:":
                    entries.pop(self.key(args[2]), None)
                elif selector == "removeAllObjects":
                    entries.clear()
                elif selector == "count":
                    result = len(entries)
                elif selector in ("copy", "mutableCopy"):
                    result = runtime.new_object(runtime.native_class("NSDictionary" if selector == "copy" else "NSMutableDictionary"))
                    runtime.objects[result]["entries"] = entries.copy()
                elif selector in ("allKeys", "allValues"):
                    result = runtime.new_object(runtime.native_class("NSArray"))
                    index = 0 if selector == "allKeys" else 1
                    runtime.objects[result]["items"] = [pair[index] for pair in entries.values()]
                else:
                    return False
            else:
                return False
        elif name in arrays:
            if is_class and selector in ("array", "arrayWithCapacity:", "arrayWithObject:", "arrayWithObjects:count:"):
                result = runtime.new_object(receiver)
                items = runtime.objects[result].setdefault("items", [])
                if selector == "arrayWithObject:":
                    if not args[2]:
                        raise ValueError("Array object cannot be nil")
                    items.append(args[2])
                elif selector == "arrayWithObjects:count:":
                    items.extend(runtime.read64(args[2] + index * 8) for index in range(args[3]))
            elif not is_class:
                items = runtime.objects[receiver].setdefault("items", [])
                if selector == "enumerateObjectsUsingBlock:":
                    captured_items = list(items)
                    block = args[2]

                    def enumerate_items():
                        stop = runtime.allocate(8)
                        for index, item in enumerate(captured_items):
                            runtime.call(runtime.read64(block + 16), (block, item, index, stop))
                            if bytes(runtime.uc.mem_read(stop, 1)) != b"\0":
                                break
                        return 0

                    runtime.deferred = enumerate_items
                    runtime.uc.emu_stop()
                    return True
                if selector in ("init", "initWithCapacity:"):
                    result = receiver
                elif selector == "count":
                    result = len(items)
                elif selector == "addObject:":
                    if not args[2]:
                        raise ValueError("Array object cannot be nil")
                    items.append(args[2])
                elif selector == "addObjectsFromArray:":
                    items.extend(runtime.objects[args[2]]["items"])
                elif selector in ("containsObject:", "indexOfObject:", "removeObject:"):
                    wanted = self.key(args[2])
                    index = next((index for index, item in enumerate(items) if self.key(item) == wanted), None)
                    if selector == "containsObject:":
                        result = int(index is not None)
                    elif selector == "indexOfObject:":
                        result = index if index is not None else (1 << 63) - 1
                    else:
                        items[:] = [item for item in items if self.key(item) != wanted]
                elif selector in ("objectAtIndex:", "objectAtIndexedSubscript:"):
                    result = items[args[2]]
                elif selector in ("firstObject", "lastObject"):
                    result = items[0 if selector == "firstObject" else -1] if items else 0
                elif selector == "removeAllObjects":
                    items.clear()
                elif selector == "removeLastObject":
                    if items:
                        items.pop()
                elif selector == "removeObjectAtIndex:":
                    items.pop(args[2])
                elif selector in ("copy", "mutableCopy"):
                    result = runtime.new_object(runtime.native_class("NSArray" if selector == "copy" else "NSMutableArray"))
                    runtime.objects[result]["items"] = items.copy()
                else:
                    return False
            else:
                return False
        else:
            return False
        if not is_class and name in dictionaries + arrays and selector in (
                "setObject:forKey:", "setObject:forKeyedSubscript:", "removeObjectForKey:",
                "removeAllObjects", "addObject:", "addObjectsFromArray:", "removeObject:",
                "removeLastObject", "removeObjectAtIndex:"):
            obj = runtime.objects[receiver]
            if "mutation_pointer" in obj:
                pointer = obj["mutation_pointer"]
                runtime.write64(pointer, runtime.read64(pointer) + 1)
        runtime.return_integer(result)
        return True
