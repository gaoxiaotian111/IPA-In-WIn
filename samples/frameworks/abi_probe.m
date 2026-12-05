#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <string.h>

extern id objc_alloc_init(Class cls);
extern id objc_msgSendSuper2(struct objc_super *value, SEL selector, ...);

static uint64_t floatBits(float value) {
    union { float value; uint32_t bits; } result = { .value = value };
    return result.bits;
}

static uint64_t doubleBits(double value) {
    union { double value; uint64_t bits; } result = { .value = value };
    return result.bits;
}

uint64_t ABIStringFloatBits(unsigned int index) {
    const char *values[] = { "3.25", "-16.5", "16777217", "1e100", "invalid", "-0", "0.1" };
    return floatBits([[NSString stringWithUTF8String:values[index]] floatValue]);
}

uint64_t ABIStringDoubleBits(unsigned int index) {
    const char *values[] = { "3.25", "-16.5", "16777217", "1e100", "invalid", "-0", "0.1" };
    return doubleBits([[NSString stringWithUTF8String:values[index]] doubleValue]);
}

uint64_t ABINumberBits(unsigned int index) {
    switch (index) {
    case 0: return doubleBits([[NSNumber numberWithFloat:13.375f] doubleValue]);
    case 1: return floatBits([[NSNumber numberWithDouble:16777217.0] floatValue]);
    case 2: return floatBits([[NSNumber numberWithFloat:-7.125f] floatValue]);
    case 3: return doubleBits([[NSNumber numberWithDouble:3.141592653589793] doubleValue]);
    case 4: return doubleBits([[NSNumber numberWithFloat:-0.0f] doubleValue]);
    case 5: return floatBits([[NSNumber numberWithDouble:1e100] floatValue]);
    case 6: return floatBits([[NSNumber numberWithFloat:__builtin_inff()] floatValue]);
    default: return 0;
    }
}

long long ABIFloatArithmetic(void) {
    float stringValue = [@"3.25" floatValue];
    float numberValue = [[NSNumber numberWithFloat:-7.125f] floatValue];
    return (long long)((stringValue + numberValue) * 8.0f);
}

// The receiver is a function argument so Clang cannot replace the nil message
// with a constant. Seed D0 immediately before dispatch to expose stale returns.
uint64_t ABINilFloatBits(NSNumber *receiver) {
    uint64_t seed = 0x405ed00040e80000ULL;
    __asm__ volatile("fmov d0, %0" : : "r"(seed) : "v0");
    return floatBits([receiver floatValue]);
}

uint64_t ABINilDoubleBits(NSNumber *receiver) {
    uint64_t seed = 0x405ed00040e80000ULL;
    __asm__ volatile("fmov d0, %0" : : "r"(seed) : "v0");
    return doubleBits([receiver doubleValue]);
}

static long long initCount;
@interface ABIInitialized : NSObject {
    long long _value;
}
- (long long)value;
@end

@implementation ABIInitialized
- (id)init {
    self = [super init];
    if (self) {
        _value = 120 + ++initCount;
    }
    return self;
}
- (long long)value { return _value; }
@end

long long ABINewValue(void) { return [[ABIInitialized new] value]; }
long long ABIAllocInitValue(void) { return [(ABIInitialized *)objc_alloc_init(objc_getClass("ABIInitialized")) value]; }
long long ABIInitCount(void) { return initCount; }

uint64_t ABIMetaclassRelations(void) {
    Class root = objc_getClass("NSObject");
    Class rootMeta = object_getClass(root);
    Class string = objc_getClass("NSString");
    Class stringMeta = object_getClass(string);
    Class guest = objc_getClass("ABIInitialized");
    Class guestMeta = object_getClass(guest);
    uint64_t result = 0;
    result |= (uint64_t)(root != rootMeta) << 0;
    result |= (uint64_t)(class_getSuperclass(root) == Nil) << 1;
    result |= (uint64_t)(class_getSuperclass(rootMeta) == root) << 2;
    result |= (uint64_t)(object_getClass(rootMeta) == rootMeta) << 3;
    result |= (uint64_t)(class_getSuperclass(string) == root) << 4;
    result |= (uint64_t)(class_getSuperclass(stringMeta) == rootMeta) << 5;
    result |= (uint64_t)(object_getClass(stringMeta) == rootMeta) << 6;
    result |= (uint64_t)(class_getSuperclass(guest) == root) << 7;
    result |= (uint64_t)(class_getSuperclass(guestMeta) == rootMeta) << 8;
    result |= (uint64_t)(object_getClass(guestMeta) == rootMeta) << 9;
    result |= (uint64_t)(class_isMetaClass(rootMeta) && class_isMetaClass(stringMeta) && class_isMetaClass(guestMeta)) << 10;
    result |= (uint64_t)(!class_isMetaClass(root) && !class_isMetaClass(string) && !class_isMetaClass(guest)) << 11;
    result |= (uint64_t)(object_isClass(root) && object_isClass(rootMeta) && object_isClass(guest)) << 12;
    result |= (uint64_t)(strcmp(class_getName(guestMeta), "ABIInitialized") == 0) << 13;
    return result;
}

static long long superInitOrder[2], superCallCount[2];
@interface ABISuperParentA : NSObject
- (long long)abiValue:(long long)value;
@end
@interface ABISuperChildA : ABISuperParentA @end
@interface ABISuperParentB : NSObject
- (long long)abiValue:(long long)value;
@end
@interface ABISuperChildB : ABISuperParentB @end

@implementation ABISuperParentA
+ (void)initialize {
    if (self == objc_getClass("ABISuperParentA")) superInitOrder[0] = superInitOrder[0] * 10 + 1;
}
- (long long)abiValue:(long long)value { superCallCount[0]++; return value * 10 + 1; }
@end
@implementation ABISuperChildA
+ (void)initialize {
    if (self == objc_getClass("ABISuperChildA")) superInitOrder[0] = superInitOrder[0] * 10 + 2;
}
- (long long)abiValue:(long long)value { return -999; }
@end
@implementation ABISuperParentB
+ (void)initialize {
    if (self == objc_getClass("ABISuperParentB")) superInitOrder[1] = superInitOrder[1] * 10 + 1;
}
- (long long)abiValue:(long long)value { superCallCount[1]++; return value * 10 + 2; }
@end
@implementation ABISuperChildB
+ (void)initialize {
    if (self == objc_getClass("ABISuperChildB")) superInitOrder[1] = superInitOrder[1] * 10 + 2;
}
- (long long)abiValue:(long long)value { return -999; }
@end

// A freshly allocated receiver is supplied by the test without prior messages.
// Initialization must replay the original objc_super pointer and X2 argument.
long long ABISuperValue(id receiver, long long value) {
    struct objc_super target = { receiver, objc_getClass("ABISuperParentA") };
    return ((long long (*)(struct objc_super *, SEL, long long))objc_msgSendSuper)(
        &target, sel_registerName("abiValue:"), value);
}

long long ABISuper2Value(id receiver, long long value) {
    struct objc_super target = { receiver, objc_getClass("ABISuperChildB") };
    return ((long long (*)(struct objc_super *, SEL, long long))objc_msgSendSuper2)(
        &target, sel_registerName("abiValue:"), value);
}

long long ABISuperInitOrder(unsigned int index) { return superInitOrder[index]; }
long long ABISuperCallCount(unsigned int index) { return superCallCount[index]; }
