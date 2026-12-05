"""Property-list preferences with per-suite files and in-process registration."""
import hashlib
import json
import math
import os
from pathlib import Path
import re
import tempfile


class DefaultsBridge:
    CLASS_METHODS = frozenset(("standardUserDefaults",))
    INSTANCE_METHODS = frozenset(("init", "initWithSuiteName:", "objectForKey:", "stringForKey:", "boolForKey:",
                                  "integerForKey:", "doubleForKey:", "setObject:forKey:", "setBool:forKey:",
                                  "setInteger:forKey:", "setDouble:forKey:", "removeObjectForKey:", "registerDefaults:",
                                  "dictionaryRepresentation", "synchronize"))

    def __init__(self, runtime):
        self.runtime = runtime
        self.domains = {}
        self.registrations = {}
        self.objects = {}

    @classmethod
    def validate(cls, value, depth=0):
        if depth > 64:
            raise ValueError("Property-list nesting exceeds 64 levels")
        if isinstance(value, (str, bool, int)):
            return
        if isinstance(value, float) and math.isfinite(value):
            return
        if isinstance(value, list):
            for item in value:
                cls.validate(item, depth + 1)
            return
        if isinstance(value, dict) and all(isinstance(key, str) for key in value):
            for item in value.values():
                cls.validate(item, depth + 1)
            return
        raise ValueError("Preference file contains an unsupported property-list value")

    def unwrap(self, address, active=None, depth=0):
        runtime = self.runtime
        if not address:
            raise ValueError("nil is not a property-list value")
        if depth > 64:
            raise ValueError("Property-list nesting exceeds 64 levels")
        active = set() if active is None else active
        if address in active:
            raise ValueError("Cyclic property-list value")
        if runtime.is_kind(address, runtime.native_class("NSString")):
            return runtime.string(address)
        obj = runtime.objects.get(address, {})
        if "number" in obj:
            value = obj["number"]
            if isinstance(value, float) and not math.isfinite(value):
                raise ValueError("Non-finite preference numbers are not supported")
            return value
        active.add(address)
        try:
            if runtime.is_kind(address, runtime.native_class("NSArray")):
                return [self.unwrap(value, active, depth + 1) for value in obj.get("items", [])]
            if runtime.is_kind(address, runtime.native_class("NSDictionary")):
                result = {}
                for key, value in obj.get("entries", {}).values():
                    if not runtime.is_kind(key, runtime.native_class("NSString")):
                        raise ValueError("Preference dictionary keys must be NSString")
                    result[runtime.string(key)] = self.unwrap(value, active, depth + 1)
                return result
        finally:
            active.remove(address)
        raise ValueError("Unsupported preference property-list object: " + str(obj.get("kind", hex(address))))

    def domain(self, suite=None):
        runtime = self.runtime
        if suite == runtime.info.get("CFBundleIdentifier"):
            suite = None
        if suite in self.domains:
            return self.domains[suite]
        path = None
        if runtime.storage:
            filename = runtime.defaults_file.name if suite is None else "suite-" + hashlib.sha256(suite.encode("utf-8")).hexdigest() + ".json"
            root = runtime.storage.resolve()
            path = (runtime.sandbox.resolve_guest("Library/Preferences/" + filename)
                    if runtime.sandbox else root / filename)
            if not path.resolve().is_relative_to(root):
                raise ValueError("Preference path escapes its storage directory")
        values = runtime.defaults if suite is None else json.loads(path.read_text(encoding="utf-8")) if path and path.exists() else {}
        if not isinstance(values, dict):
            raise ValueError("Preference file must contain a dictionary")
        # Reject corrupt files before exposing partial values to guest code.
        self.validate(values)
        domain = {"values": values, "path": path}
        self.domains[suite] = domain
        return domain

    def flush(self, domain):
        path = domain["path"]
        if path is None:
            return
        if self.runtime.sandbox:
            self.runtime.sandbox.resolve_guest(path.relative_to(self.runtime.sandbox.root).as_posix())
        root = path.parent.resolve()
        if not path.resolve().is_relative_to(root):
            raise ValueError("Preference path escapes its storage directory")
        root.mkdir(parents=True, exist_ok=True)
        temporary = None
        try:
            with tempfile.NamedTemporaryFile("w", dir=root, prefix=".preferences-", suffix=".tmp", delete=False, encoding="utf-8") as stream:
                temporary = Path(stream.name)
                json.dump(domain["values"], stream, ensure_ascii=False, allow_nan=False, indent=2)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temporary, path)
        finally:
            if temporary and temporary.exists():
                temporary.unlink()

    def key(self, address):
        if not address or not self.runtime.is_kind(address, self.runtime.native_class("NSString")):
            raise ValueError("Preference key must be a non-nil NSString")
        return self.runtime.string(address)

    @staticmethod
    def integer(value):
        if isinstance(value, (bool, int, float)):
            return int(value)
        if isinstance(value, str):
            match = re.match(r"\s*[+-]?\d+", value)
            return int(match.group()) if match else 0
        return 0

    @staticmethod
    def double(value):
        if isinstance(value, (bool, int, float)):
            return float(value)
        if isinstance(value, str):
            match = re.match(r"\s*[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?", value)
            return float(match.group()) if match else 0.0
        return 0.0

    def handle(self, receiver, name, selector, args, is_class):
        if name != "NSUserDefaults":
            return False
        runtime = self.runtime
        result = 0
        if is_class:
            if selector != "standardUserDefaults":
                return False
            if name not in runtime.singleton_objects:
                runtime.singleton_objects[name] = runtime.new_object(receiver)
            result = runtime.singleton_objects[name]
            self.objects[result] = self.domain()
        else:
            if selector not in self.INSTANCE_METHODS:
                return False
            if selector in ("init", "initWithSuiteName:"):
                self.objects[receiver] = self.domain(self.key(args[2]) if selector.endswith("SuiteName:") and args[2] else None)
                result = receiver
            else:
                domain = self.objects.setdefault(receiver, self.domain())
                values = domain["values"]
                if selector == "dictionaryRepresentation":
                    result = runtime.foundation.wrap({**self.registrations, **values})
                elif selector == "registerDefaults:":
                    registered = self.unwrap(args[2])
                    if not isinstance(registered, dict):
                        raise ValueError("registerDefaults requires NSDictionary")
                    self.registrations.update(registered)
                elif selector == "synchronize":
                    self.flush(domain)
                    result = 1
                elif selector.startswith("set") or selector == "removeObjectForKey:":
                    # A fixed double argument uses d0, so its following key is
                    # x2; integer/object setter values occupy x2 themselves.
                    key = self.key(args[2] if selector in ("removeObjectForKey:", "setDouble:forKey:") else args[3])
                    if selector == "removeObjectForKey:" or (selector == "setObject:forKey:" and not args[2]):
                        values.pop(key, None)
                    else:
                        if selector == "setObject:forKey:":
                            value = self.unwrap(args[2])
                        elif selector == "setBool:forKey:":
                            value = bool(args[2])
                        elif selector == "setInteger:forKey:":
                            value = args[2] if args[2] < 1 << 63 else args[2] - (1 << 64)
                        else:
                            value = runtime.double_args()[0]
                            if not math.isfinite(value):
                                raise ValueError("Non-finite preference numbers are not supported")
                        values[key] = value
                    self.flush(domain)
                else:
                    key = self.key(args[2])
                    value = values.get(key, self.registrations.get(key))
                    if selector == "objectForKey:":
                        result = runtime.foundation.wrap(value) if value is not None else 0
                    elif selector == "stringForKey:":
                        if isinstance(value, (str, bool, int, float)):
                            result = runtime.string_object(str(int(value)) if isinstance(value, bool) else str(value))
                    elif selector == "integerForKey:":
                        result = self.integer(value)
                    elif selector == "boolForKey:":
                        result = bool(value) if isinstance(value, (bool, int, float)) else (value.lstrip().startswith(("y", "Y", "t", "T")) or bool(self.integer(value))) if isinstance(value, str) else False
                    elif selector == "doubleForKey:":
                        runtime.return_doubles((self.double(value),))
                        return True
        runtime.return_integer(result)
        return True
