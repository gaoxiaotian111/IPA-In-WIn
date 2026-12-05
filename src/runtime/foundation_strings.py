"""Locale-independent NSString casing with CPython's Unicode full mappings."""
import unicodedata


class FoundationStringsBridge:
    INSTANCE_METHODS = frozenset(("uppercaseString", "lowercaseString"))
    LOCALE_METHODS = frozenset(("uppercaseStringWithLocale:", "lowercaseStringWithLocale:",
                                "capitalizedStringWithLocale:"))

    def __init__(self, runtime):
        self.runtime = runtime

    def handle(self, receiver, name, selector, args, is_class):
        if is_class or name not in ("NSString", "NSMutableString"):
            return False
        if selector in self.LOCALE_METHODS:
            raise RuntimeError("NSString locale-specific casing is not implemented: " + selector)
        if selector not in self.INSTANCE_METHODS:
            return False
        # str.upper/lower use native Unicode tables, full multi-scalar mappings
        # and Final_Sigma context. They never consult the process C locale or
        # the app's NSLocale setting. Python title() has different word-boundary
        # behavior from Foundation, so capitalizedString is not exposed here.
        text = self.runtime.string(receiver)
        value = text.upper() if selector == "uppercaseString" else text.lower()
        self.runtime.return_integer(self.runtime.string_object(value))
        return True

    @staticmethod
    def report():
        return {"unicode_version": unicodedata.unidata_version,
                "scope": "locale-independent Unicode full uppercase/lowercase mappings and Final_Sigma context",
                "compatibility": "Unicode version follows bundled CPython; not every iOS release uses the same Unicode data",
                "unsupported": ["capitalizedString", "locale-specific casing"]}
