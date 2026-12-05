#import <Foundation/Foundation.h>
#import <objc/runtime.h>

NSCharacterSet *ProbeCharsetPredefined(int kind, BOOL mutable) {
    if (mutable) {
        if (kind == 0) return [NSMutableCharacterSet whitespaceCharacterSet];
        if (kind == 1) return [NSMutableCharacterSet whitespaceAndNewlineCharacterSet];
        return [NSMutableCharacterSet newlineCharacterSet];
    }
    if (kind == 0) return [NSCharacterSet whitespaceCharacterSet];
    if (kind == 1) return [NSCharacterSet whitespaceAndNewlineCharacterSet];
    return [NSCharacterSet newlineCharacterSet];
}
NSCharacterSet *ProbeCharsetCreate(NSString *characters, BOOL mutable) {
    return mutable ? [NSMutableCharacterSet characterSetWithCharactersInString:characters]
                   : [NSCharacterSet characterSetWithCharactersInString:characters];
}
NSCharacterSet *ProbeCharsetRange(NSUInteger first, NSUInteger length, BOOL mutable) {
    return mutable ? [NSMutableCharacterSet characterSetWithRange:NSMakeRange(first, length)]
                   : [NSCharacterSet characterSetWithRange:NSMakeRange(first, length)];
}
BOOL ProbeCharsetMember(NSCharacterSet *set, uint32_t value, BOOL wide) {
    return wide ? [set longCharacterIsMember:value] : [set characterIsMember:(unichar)value];
}
NSCharacterSet *ProbeCharsetInverted(NSCharacterSet *set) { return [set invertedSet]; }
NSCharacterSet *ProbeCharsetCopy(NSCharacterSet *set, BOOL mutable) { return mutable ? [set mutableCopy] : [set copy]; }
BOOL ProbeCharsetIsMutable(NSCharacterSet *set) { return [set isKindOfClass:[NSMutableCharacterSet class]]; }
void ProbeCharsetMutateString(NSMutableCharacterSet *set, NSString *characters, BOOL remove) {
    if (remove) [set removeCharactersInString:characters];
    else [set addCharactersInString:characters];
}
void ProbeCharsetMutateRange(NSMutableCharacterSet *set, NSUInteger first, NSUInteger length, BOOL remove) {
    if (remove) [set removeCharactersInRange:NSMakeRange(first, length)];
    else [set addCharactersInRange:NSMakeRange(first, length)];
}
void ProbeCharsetCombine(NSMutableCharacterSet *set, NSCharacterSet *other, BOOL intersect) {
    if (intersect) [set formIntersectionWithCharacterSet:other];
    else [set formUnionWithCharacterSet:other];
}
void ProbeCharsetInvertMutable(NSMutableCharacterSet *set) { [set invert]; }
BOOL ProbeCharsetSuperset(NSCharacterSet *set, NSCharacterSet *other) { return [set isSupersetOfSet:other]; }
BOOL ProbeCharsetEqual(NSCharacterSet *set, id other) { return [set isEqual:other]; }
BOOL ProbeCharsetPlane(NSCharacterSet *set, uint8_t plane) { return [set hasMemberInPlane:plane]; }
NSString *ProbeCharsetTrim(NSString *text, NSCharacterSet *set) { return [text stringByTrimmingCharactersInSet:set]; }
BOOL ProbeCharsetResponds(id receiver, const char *selector) { return [receiver respondsToSelector:sel_registerName(selector)]; }
id ProbeCharsetUnsupported(void) { return [NSCharacterSet decimalDigitCharacterSet]; }
