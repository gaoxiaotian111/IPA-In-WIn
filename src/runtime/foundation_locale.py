"""Deterministic NSLocale identifiers and components, separate from C locale."""
import re


# Values are CFLocaleKeys.c's exported string values, not the symbol names.
KEYS = {"_NSLocaleIdentifier": "kCFLocaleIdentifierKey",
        "_NSLocaleLanguageCode": "kCFLocaleLanguageCodeKey",
        "_NSLocaleCountryCode": "kCFLocaleCountryCodeKey",
        "_NSLocaleScriptCode": "kCFLocaleScriptCodeKey",
        "_NSLocaleVariantCode": "kCFLocaleVariantCodeKey"}
DATA_SYMBOLS = frozenset(KEYS)
PROPERTIES = {"localeIdentifier": KEYS["_NSLocaleIdentifier"],
              "languageCode": KEYS["_NSLocaleLanguageCode"],
              "countryCode": KEYS["_NSLocaleCountryCode"],
              "scriptCode": KEYS["_NSLocaleScriptCode"],
              "variantCode": KEYS["_NSLocaleVariantCode"]}


def components(identifier):
    """Parse the supported language/script/region/variant identifier subset.

    No host locale, ICU aliases, likely subtags, user overrides or locale
    keyword databases are consulted. Unsupported forms fail explicitly.
    """
    if not isinstance(identifier, str):
        raise ValueError("NSLocale identifier must be a string")
    if identifier == "":
        return {PROPERTIES["localeIdentifier"]: ""}
    parts = identifier.replace("-", "_").split("_")
    if not re.fullmatch(r"[A-Za-z]{2,3}", parts[0]):
        raise ValueError("Unsupported NSLocale identifier: " + identifier)
    language = parts.pop(0).lower()
    canonical = [language]
    values = {PROPERTIES["languageCode"]: language}
    if parts and re.fullmatch(r"[A-Za-z]{4}", parts[0]):
        script = parts.pop(0).title()
        canonical.append(script)
        values[PROPERTIES["scriptCode"]] = script
    if parts and re.fullmatch(r"[A-Za-z]{2}|[0-9]{3}", parts[0]):
        region = parts.pop(0).upper()
        canonical.append(region)
        values[PROPERTIES["countryCode"]] = region
    if parts and len(parts) == 1 and re.fullmatch(r"[A-Za-z0-9]{5,8}|[0-9][A-Za-z0-9]{3}", parts[0]):
        variant = parts.pop(0).upper()
        canonical.append(variant)
        values[PROPERTIES["variantCode"]] = variant
    if parts:
        raise ValueError("NSLocale extensions/keywords or identifier form are not implemented: " + identifier)
    values[PROPERTIES["localeIdentifier"]] = "_".join(canonical)
    return values


class FoundationLocaleBridge:
    CLASS_METHODS = frozenset(("currentLocale", "autoupdatingCurrentLocale", "systemLocale", "localeWithLocaleIdentifier:"))
    INSTANCE_METHODS = frozenset((*PROPERTIES, "initWithLocaleIdentifier:", "objectForKey:", "copy"))

    def __init__(self, runtime, identifier):
        self.runtime = runtime
        self.current = components(identifier)
        runtime.locale_identifier = self.current[PROPERTIES["localeIdentifier"]]
        self.constants = {}
        self.singletons = {}

    def resolve_data(self, name):
        if name not in KEYS:
            return None
        if name not in self.constants:
            pointer = self.runtime.allocate(8)
            self.runtime.write64(pointer, self.runtime.string_object(KEYS[name]))
            self.constants[name] = pointer
        return self.constants[name]

    def create(self, values, receiver=None):
        result = receiver or self.runtime.new_object(self.runtime.native_class("NSLocale"))
        self.runtime.objects[result]["locale_components"] = values.copy()
        return result

    def handle(self, receiver, name, selector, args, is_class):
        if name != "NSLocale":
            return False
        runtime = self.runtime
        if is_class and selector in ("currentLocale", "autoupdatingCurrentLocale", "systemLocale"):
            if selector not in self.singletons:
                values = components("") if selector == "systemLocale" else self.current
                self.singletons[selector] = self.create(values)
            result = self.singletons[selector]
        elif ((is_class and selector == "localeWithLocaleIdentifier:")
              or (not is_class and selector == "initWithLocaleIdentifier:")):
            if not args[2]:
                raise RuntimeError("NSLocale identifier cannot be nil")
            values = components(runtime.string(args[2]))
            result = self.create(values, None if is_class else receiver)
        elif not is_class and selector in (*PROPERTIES, "objectForKey:", "copy"):
            values = runtime.objects[receiver].get("locale_components")
            if values is None:
                raise RuntimeError("NSLocale requires initWithLocaleIdentifier:")
            if selector == "copy":
                result = receiver
            else:
                if selector == "objectForKey:":
                    if not args[2]:
                        raise RuntimeError("NSLocale objectForKey: requires a key")
                    key = runtime.string(args[2])
                    if key not in KEYS.values():
                        raise RuntimeError("NSLocale key requires an unimplemented locale database: " + key)
                else:
                    key = PROPERTIES[selector]
                value = values.get(key)
                result = runtime.string_object(value) if value is not None else 0
        else:
            return False
        runtime.return_integer(result)
        return True

    def report(self):
        return {"identifier": self.runtime.locale_identifier, "system_identifier": "",
                "policy": "fixed per Runtime; autoupdatingCurrentLocale uses the same fixed configuration",
                "scope": "identifier components only; no display names, ICU aliases, user overrides or locale database"}
