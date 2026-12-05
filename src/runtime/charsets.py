"""Explicit Foundation character sets over Unicode scalars, not host isspace."""
from bisect import bisect_right
from dataclasses import dataclass


# Apple's CFUniChar.c isWhitespace/isNewline, including U+200B for Foundation.
# https://github.com/apple-oss-distributions/CF/blob/main/CFUniChar.c
WHITESPACE = ((0x9, 0x9), (0x20, 0x20), (0xA0, 0xA0), (0x1680, 0x1680),
              (0x2000, 0x200B), (0x202F, 0x202F), (0x205F, 0x205F), (0x3000, 0x3000))
NEWLINE = ((0xA, 0xD), (0x85, 0x85), (0x2028, 0x2029))
SCALARS = ((0, 0xD7FF), (0xE000, 0x10FFFF))


def normalize(ranges):
    clipped = []
    for first, last in ranges:
        for low, high in SCALARS:
            start, end = max(first, low), min(last, high)
            if start <= end:
                clipped.append((start, end))
    result = []
    for first, last in sorted(clipped):
        if result and first <= result[-1][1] + 1:
            result[-1] = (result[-1][0], max(result[-1][1], last))
        else:
            result.append((first, last))
    return tuple(result)


@dataclass(frozen=True)
class ScalarSet:
    ranges: tuple = ()

    def __post_init__(self):
        object.__setattr__(self, "ranges", normalize(self.ranges))
        object.__setattr__(self, "starts", tuple(first for first, _ in self.ranges))

    def contains(self, scalar):
        index = bisect_right(self.starts, scalar) - 1
        return index >= 0 and scalar <= self.ranges[index][1]

    def union(self, other):
        return ScalarSet(self.ranges + other.ranges)

    def intersection(self, other):
        result = []
        left = right = 0
        while left < len(self.ranges) and right < len(other.ranges):
            a, b = self.ranges[left], other.ranges[right]
            start, end = max(a[0], b[0]), min(a[1], b[1])
            if start <= end:
                result.append((start, end))
            if a[1] < b[1]:
                left += 1
            else:
                right += 1
        return ScalarSet(tuple(result))

    def inverted(self):
        result = []
        first = 0
        for start, end in self.ranges:
            if first < start:
                result.append((first, start - 1))
            first = end + 1
        if first <= 0x10FFFF:
            result.append((first, 0x10FFFF))
        return ScalarSet(tuple(result))


class CharacterSetBridge:
    PREDEFINED = {"whitespaceCharacterSet": ScalarSet(WHITESPACE),
                  "newlineCharacterSet": ScalarSet(NEWLINE),
                  "whitespaceAndNewlineCharacterSet": ScalarSet(WHITESPACE + NEWLINE)}
    CLASS_METHODS = frozenset((*PREDEFINED, "characterSetWithCharactersInString:", "characterSetWithRange:"))
    INSTANCE_METHODS = frozenset(("init", "characterIsMember:", "longCharacterIsMember:", "invertedSet",
                                  "copy", "copyWithZone:", "mutableCopy", "mutableCopyWithZone:",
                                  "isSupersetOfSet:", "hasMemberInPlane:", "isEqual:"))
    MUTABLE_METHODS = frozenset(("addCharactersInString:", "removeCharactersInString:",
                                 "addCharactersInRange:", "removeCharactersInRange:",
                                 "formUnionWithCharacterSet:", "formIntersectionWithCharacterSet:", "invert"))

    def __init__(self, runtime):
        self.runtime = runtime

    def state(self, address):
        runtime = self.runtime
        if not address or not runtime.is_kind(address, runtime.native_class("NSCharacterSet")):
            raise ValueError("Expected a non-nil NSCharacterSet")
        return runtime.objects[address].setdefault("charset", ScalarSet())

    def string_set(self, address):
        if not address or not self.runtime.is_kind(address, self.runtime.native_class("NSString")):
            raise ValueError("Character set construction requires a non-nil NSString")
        return ScalarSet(tuple((ord(char), ord(char)) for char in self.runtime.string(address)))

    @staticmethod
    def range_set(first, length):
        if first > 0x10FFFF or length > 0x110000 - first:
            raise ValueError("Character set range is outside Unicode")
        return ScalarSet(((first, first + length - 1),)) if length else ScalarSet()

    def create(self, state, mutable=False):
        runtime = self.runtime
        result = runtime.new_object(runtime.native_class("NSMutableCharacterSet" if mutable else "NSCharacterSet"))
        runtime.objects[result]["charset"] = state
        return result

    def handle(self, receiver, name, selector, args, is_class):
        runtime = self.runtime
        if not is_class and name in ("NSString", "NSMutableString") and selector == "stringByTrimmingCharactersInSet:":
            state = self.state(args[2])
            value = runtime.string(receiver)
            first, last = 0, len(value)
            while first < last and state.contains(ord(value[first])):
                first += 1
            while first < last and state.contains(ord(value[last - 1])):
                last -= 1
            runtime.return_integer(receiver if first == 0 and last == len(value) else runtime.string_object(value[first:last]))
            return True
        if name not in ("NSCharacterSet", "NSMutableCharacterSet"):
            return False
        mutable = name == "NSMutableCharacterSet"
        result = 0
        if is_class:
            if selector in self.PREDEFINED:
                state = self.PREDEFINED[selector]
            elif selector == "characterSetWithCharactersInString:":
                state = self.string_set(args[2])
            elif selector == "characterSetWithRange:":
                state = self.range_set(args[2], args[3])
            else:
                return False
            result = self.create(state, mutable)
        else:
            state = self.state(receiver)
            if selector == "init":
                runtime.objects[receiver]["charset"] = ScalarSet()
                result = receiver
            elif selector in ("characterIsMember:", "longCharacterIsMember:"):
                # unichar is one UTF-16 code unit. Surrogate halves do not
                # become a supplementary scalar; UTF32Char takes that scalar.
                value = args[2] & (0xFFFF if selector == "characterIsMember:" else 0xFFFFFFFF)
                result = state.contains(value)
            elif selector == "invertedSet":
                result = self.create(state.inverted())
            elif selector in ("copy", "copyWithZone:", "mutableCopy", "mutableCopyWithZone:"):
                result = self.create(state, selector.startswith("mutable"))
            elif selector == "isSupersetOfSet:":
                other = self.state(args[2])
                result = state.intersection(other) == other
            elif selector == "hasMemberInPlane:":
                plane = args[2] & 0xFF
                result = bool(state.intersection(ScalarSet(((plane << 16, (plane << 16) + 0xFFFF),))).ranges)
            elif selector == "isEqual:":
                result = bool(args[2] and runtime.is_kind(args[2], runtime.native_class("NSCharacterSet"))
                              and self.state(args[2]) == state)
            elif mutable and selector in self.MUTABLE_METHODS:
                if selector == "invert":
                    state = state.inverted()
                elif selector in ("formUnionWithCharacterSet:", "formIntersectionWithCharacterSet:"):
                    other = self.state(args[2])
                    state = state.union(other) if selector.startswith("formUnion") else state.intersection(other)
                else:
                    other = self.string_set(args[2]) if selector.endswith("String:") else self.range_set(args[2], args[3])
                    state = state.union(other) if selector.startswith("add") else state.intersection(other.inverted())
                runtime.objects[receiver]["charset"] = state
            else:
                return False
        runtime.return_integer(result)
        return True
