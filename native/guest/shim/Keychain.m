// The server half of SecItem*. Security.framework (21D61) keeps its client
// half: it prepares queries and converts keys, certificates and results, then
// calls the functions in gSecurityd when that pointer is set and securityd over
// XPC when it is not (0x190728620 add, 0x190669278 copy, 0x19066fe3c update,
// 0x190729948 delete). Attribute rules follow Security-61040 SecItemServer.c.
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>

#include "keychain_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);

struct Securityd { // the first members of the original structure
    bool (*add)(CFDictionaryRef attributes, void *client, CFTypeRef *result, CFErrorRef *error);
    bool (*copy)(CFDictionaryRef query, void *client, CFTypeRef *result, CFErrorRef *error);
    bool (*update)(CFDictionaryRef query, CFDictionaryRef attributes, void *client, CFErrorRef *error);
    bool (*erase)(CFDictionaryRef query, void *client, CFErrorRef *error);
    void *others[256]; // NULL: the service is still asked over XPC
};

static bool fail(CFErrorRef *error, OSStatus status) {
    if (error) *error = CFErrorCreate(NULL, kCFErrorDomainOSStatus, status, NULL);
    return false;
}
static void *required(const char *name) {
    void *address = dlsym(RTLD_DEFAULT, name);
    if (!address) ipa_bridge(2, (uintptr_t)name, 0, 0);
    return address;
}
static void unsupported(NSString *what) {
    ipa_bridge(2, (uintptr_t)[@"keychain " stringByAppendingString:what].UTF8String, 0, 0);
}

// Access groups of the process: the first one is the default for new items.
static NSArray<NSString *> *access_groups(void) {
    static NSArray *groups;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        CFTypeRef (*create)(CFAllocatorRef) = required("SecTaskCreateFromSelf");
        CFTypeRef (*entitlement)(CFTypeRef, CFStringRef, CFErrorRef *) = required("SecTaskCopyValueForEntitlement");
        id task = CFBridgingRelease(create(NULL));
        NSMutableOrderedSet *all = [NSMutableOrderedSet new];
        for (NSString *name in @[@"keychain-access-groups", @"application-identifier", @"com.apple.security.application-groups"]) {
            id value = task ? CFBridgingRelease(entitlement((__bridge CFTypeRef)task, (__bridge CFStringRef)name, NULL)) : nil;
            for (id group in [value isKindOfClass:NSArray.class] ? value : value ? @[value] : @[])
                if ([group isKindOfClass:NSString.class] && [group length]) [all addObject:group];
        }
        // An installed App always has an application identifier. A package
        // without one in its signature gets its bundle identifier.
        if (!all.count && NSBundle.mainBundle.bundleIdentifier) [all addObject:NSBundle.mainBundle.bundleIdentifier];
        groups = all.array;
    });
    return groups;
}

static NSSet *words(NSString *text) { return [NSSet setWithArray:[text componentsSeparatedByString:@" "]]; }
// The attributes an item of a class can have, and those that make it unique.
static NSDictionary<NSString *, NSSet *> *known(void) {
    static NSDictionary *all;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *common = @" agrp pdmn accc sync tomb musr vwht tkid cdat mdat sha1 UUID persistref labl alis";
        NSString *password = @" desc icmt crtr type scrp invi nega cusi prot";
        all = @{@"genp": words([@"acct svce gena" stringByAppendingFormat:@"%@%@", password, common]),
                @"inet": words([@"acct sdmn srvr ptcl atyp port path" stringByAppendingFormat:@"%@%@", password, common]),
                @"cert": words([@"ctyp cenc subj issr slnr skid pkhh" stringByAppendingString:common]),
                @"keys": words([@"kcls perm priv modi klbl atag crtr type bsiz esiz sdat edat sens asen extr next "
                                 "encr decr drve sign vrfy snrc vyrc wrap unwp" stringByAppendingString:common]),
                @"idnt": words([@"ctyp cenc subj issr slnr skid pkhh kcls perm priv modi klbl atag crtr type bsiz esiz sdat edat sens "
                                 "asen extr next encr decr drve sign vrfy snrc vyrc wrap unwp" stringByAppendingString:common])};
    });
    return all;
}
static NSArray *unique_attributes(NSString *class) {
    return [@{@"genp": @"acct svce", @"inet": @"acct sdmn srvr ptcl atyp port path", @"cert": @"ctyp issr slnr",
              @"keys": @"kcls klbl atag crtr type bsiz esiz sdat edat"}[class] componentsSeparatedByString:@" "];
}
static id number_value(NSString *name, id value) {
    static NSSet *numbers;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ numbers = words(@"sync tomb crtr type scrp invi nega cusi port ctyp cenc kcls perm priv modi bsiz esiz "
                                             "sens asen extr next encr decr drve sign vrfy snrc vyrc wrap unwp"); });
    if (![numbers containsObject:name]) return value;
    if ([value isKindOfClass:NSString.class] && [[@([value longLongValue]) stringValue] isEqual:value]) return @([value longLongValue]);
    if (CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) return @([value intValue]);
    return value;
}

@interface IPAKeychainQuery : NSObject {
@public
    NSString *cls;
    NSMutableDictionary *attributes; // by four-letter name, and v_Data
    BOOL data, all_attributes, ref, persistent, any_sync, sized;
    NSStringCompareOptions compare;
    int64_t row;       // from a persistent reference, or 0
    NSUInteger limit;
}
@end
@implementation IPAKeychainQuery
@end

static IPAKeychainQuery *parse(CFDictionaryRef source, CFErrorRef *error) {
    IPAKeychainQuery *q = [IPAKeychainQuery new];
    NSDictionary *from = (__bridge NSDictionary *)source;
    q->attributes = [NSMutableDictionary new];
    q->limit = 1;
    q->cls = from[(id)kSecClass];
    NSData *reference = from[(id)kSecValuePersistentRef];
    if (reference) {
        uint64_t row;
        if (![reference isKindOfClass:NSData.class] || reference.length != 12) return fail(error, errSecItemNotFound), nil;
        NSString *cls = [[NSString alloc] initWithBytes:reference.bytes length:4 encoding:NSASCIIStringEncoding];
        if (q->cls && ![q->cls isEqual:cls]) return fail(error, errSecItemNotFound), nil;
        q->cls = cls;
        memcpy(&row, (const char *)reference.bytes + 4, 8);
        q->row = (int64_t)CFSwapInt64BigToHost(row);
    }
    if (![q->cls isKindOfClass:NSString.class] || !known()[q->cls]) return fail(error, errSecParam), nil;
    NSSet *allowed = known()[q->cls];
    for (NSString *name in from) {
        id value = from[name];
        if ([name isEqual:(id)kSecClass] || [name isEqual:(id)kSecValuePersistentRef]) continue;
        if ([name isEqual:(id)kSecReturnData]) q->data = [value boolValue];
        else if ([name isEqual:(id)kSecReturnAttributes]) q->all_attributes = [value boolValue];
        else if ([name isEqual:(id)kSecReturnRef]) q->ref = [value boolValue];
        else if ([name isEqual:(id)kSecReturnPersistentRef]) q->persistent = [value boolValue];
        else if ([name isEqual:(id)kSecMatchLimit]) {
            q->sized = YES;
            if ([value isEqual:(id)kSecMatchLimitAll]) q->limit = NSUIntegerMax;
            else if ([value isKindOfClass:NSNumber.class] && [value longLongValue] > 0) q->limit = [value unsignedIntegerValue];
            else if (![value isEqual:(id)kSecMatchLimitOne]) return fail(error, errSecParam), nil;
        } else if ([name isEqual:(id)kSecMatchCaseInsensitive]) q->compare |= [value boolValue] ? NSCaseInsensitiveSearch : 0;
        else if ([name isEqual:(id)kSecValueData]) {
            if (![value isKindOfClass:NSData.class] && value != NSNull.null) return fail(error, errSecParam), nil;
            q->attributes[name] = value;
        } else if ([name hasPrefix:@"u_"] || [name isEqual:@"nleg"]) continue; // prompts and contexts of the client
        else if ([name hasPrefix:@"m_"] || [name hasPrefix:@"v_"] || [name hasPrefix:@"r_"]) unsupported([@"query key " stringByAppendingString:name]);
        else if (![allowed containsObject:name]) return fail(error, errSecNoSuchAttr), nil;
        else if ([name isEqual:(id)kSecAttrSynchronizable] && [value isEqual:(id)kSecAttrSynchronizableAny]) q->any_sync = YES;
        else q->attributes[name] = number_value(name, value);
    }
    NSString *group = q->attributes[(id)kSecAttrAccessGroup];
    if (!access_groups().count || (group && ![access_groups() containsObject:group])) return fail(error, errSecMissingEntitlement), nil;
    return q;
}

// Makes accc and pdmn agree. The virtual device has no passcode, so items that need one cannot exist.
static bool protect(NSMutableDictionary *item, CFErrorRef *error) {
    id control = item[(id)kSecAttrAccessControl];
    if (control) {
        if ([control isKindOfClass:NSData.class]) {
            CFTypeRef (*create)(CFAllocatorRef, CFDataRef, CFErrorRef *) = required("SecAccessControlCreateFromData");
            control = CFBridgingRelease(create(NULL, (__bridge CFDataRef)control, error));
            if (!control) return false;
        }
        CFTypeRef (*protection)(CFTypeRef) = required("SecAccessControlGetProtection");
        CFDictionaryRef (*constraints)(CFTypeRef) = required("SecAccessControlGetConstraints");
        NSDictionary *conditions = (__bridge NSDictionary *)constraints((__bridge CFTypeRef)control);
        if ([conditions isKindOfClass:NSDictionary.class]) for (id operation in conditions)
            if (![conditions[operation] isEqual:@YES]) return fail(error, errSecAuthFailed); // YES: allowed without any check
        item[(id)kSecAttrAccessible] = (__bridge id)protection((__bridge CFTypeRef)control);
    }
    NSString *accessible = item[(id)kSecAttrAccessible] ?: (id)kSecAttrAccessibleWhenUnlocked;
    if ([accessible isEqual:(id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly]) return fail(error, errSecAuthFailed);
    if (![words(@"ak ck dk aku cku dku") containsObject:accessible]) return fail(error, errSecParam);
    item[(id)kSecAttrAccessible] = accessible;
    SecAccessControlRef plain = SecAccessControlCreateWithFlags(NULL, (__bridge CFTypeRef)accessible, 0, error);
    if (!plain) return false;
    CFDataRef (*encode)(CFTypeRef) = required("SecAccessControlCopyData");
    item[(id)kSecAttrAccessControl] = CFBridgingRelease(encode(plain));
    CFRelease(plain);
    return true;
}

static void append_change(NSMutableData *changes, int64_t row, NSString *cls, NSDictionary *item) {
    IPAKeychainChange change = {.id = row};
    memcpy(change.item_class, cls.UTF8String, 4);
    NSData *group = nil, *list = nil;
    if (item) {
        // The unique attributes with their types, in a fixed order.
        NSMutableArray *key = [NSMutableArray new];
        for (NSString *name in [unique_attributes(cls) arrayByAddingObjectsFromArray:@[(id)kSecAttrAccessGroup, (id)kSecAttrSynchronizable]])
            [key addObject:item[name] ?: @""];
        NSData *bytes = [NSPropertyListSerialization dataWithPropertyList:key format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
        list = [NSPropertyListSerialization dataWithPropertyList:item format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
        if (!bytes || !list) unsupported(@"attribute value that is not a property list");
        CC_SHA256(bytes.bytes, (CC_LONG)bytes.length, change.primary_key);
        group = [item[(id)kSecAttrAccessGroup] dataUsingEncoding:NSUTF8StringEncoding];
        change.size = list.length;
        change.group_size = (uint32_t)group.length;
    }
    [changes appendBytes:&change length:sizeof change];
    if (group) [changes appendData:group], [changes appendData:list];
}
static int64_t commit(NSData *changes, CFErrorRef *error) { // 0 with an error
    const int64_t row = (int64_t)ipa_bridge(IPAKeychainCommit, (uintptr_t)changes.bytes, changes.length, 0);
    if (row > 0) return row;
    fail(error, row ? errSecIO : errSecDuplicateItem);
    return 0;
}

static bool equal(id stored, id wanted, NSStringCompareOptions compare) {
    if (compare && [stored isKindOfClass:NSString.class] && [wanted isKindOfClass:NSString.class])
        return [stored compare:wanted options:compare] == NSOrderedSame;
    return [stored isEqual:wanted];
}
// Calls `each` for the matching items until it returns NO. False on a storage error.
static bool search(IPAKeychainQuery *q, CFErrorRef *error, BOOL (^each)(int64_t row, NSMutableDictionary *item)) {
    NSString *group = q->attributes[(id)kSecAttrAccessGroup];
    NSMutableData *groups = [NSMutableData new], *records = [NSMutableData dataWithLength:16384];
    for (NSString *name in group ? @[group] : access_groups()) [groups appendBytes:name.UTF8String length:strlen(name.UTF8String) + 1];
    IPAKeychainRequest request = {(uintptr_t)groups.bytes, groups.length, 0, 0, {0}, 0};
    memcpy(request.item_class, q->cls.UTF8String, 4);
    int64_t size;
    for (;;) {
        request.records = (uintptr_t)records.mutableBytes;
        request.capacity = records.length;
        size = (int64_t)ipa_bridge(IPAKeychainLoad, (uintptr_t)&request, 0, 0);
        if (size < 0) return fail(error, errSecIO);
        if ((uint64_t)size <= records.length) break;
        records.length = (NSUInteger)size;
    }
    for (const char *p = records.bytes, *end = p + size; p < end;) {
        IPAKeychainRecord record;
        memcpy(&record, p, sizeof record);
        p += sizeof record;
        NSData *list = [NSData dataWithBytesNoCopy:(void *)p length:record.size freeWhenDone:NO];
        p += record.size;
        if (q->row && q->row != record.id) continue;
        NSMutableDictionary *item = [NSPropertyListSerialization propertyListWithData:list options:NSPropertyListMutableContainers format:NULL error:NULL];
        BOOL match = item != nil;
        for (NSString *name in q->attributes) {
            if (!match) break;
            if ([name isEqual:(id)kSecAttrAccessControl]) continue;
            match = equal(item[name], q->attributes[name], q->compare);
        }
        if (match && !q->any_sync && !q->row && !q->attributes[(id)kSecAttrSynchronizable]) match = ![item[(id)kSecAttrSynchronizable] boolValue];
        if (match && !each(record.id, item)) break;
    }
    return true;
}

static id result_for(IPAKeychainQuery *q, int64_t row, NSDictionary *item) {
    char bytes[12];
    const uint64_t big = CFSwapInt64HostToBig((uint64_t)row);
    memcpy(bytes, q->cls.UTF8String, 4);
    memcpy(bytes + 4, &big, 8);
    NSData *reference = [NSData dataWithBytes:bytes length:12];
    if (q->data && !q->all_attributes && !q->ref && !q->persistent) return item[(id)kSecValueData] ?: [NSData data];
    if (q->persistent && !q->all_attributes && !q->ref && !q->data) return reference;
    NSMutableDictionary *result = q->all_attributes || q->ref ? [item mutableCopy] : [NSMutableDictionary new];
    result[(id)kSecValueData] = q->data || q->ref ? item[(id)kSecValueData] : nil;
    if (q->ref) result[(id)kSecClass] = q->cls;
    if (q->persistent) result[(id)kSecValuePersistentRef] = reference;
    return result;
}
static BOOL returns_something(IPAKeychainQuery *q) { return q->data || q->all_attributes || q->ref || q->persistent; }

// An identity is a certificate whose private key is also stored.
static bool identity(IPAKeychainQuery *q, CFErrorRef *error) {
    NSMutableSet *labels = [NSMutableSet new];
    __block BOOL found = NO;
    IPAKeychainQuery *keys = [IPAKeychainQuery new], *certificates = [IPAKeychainQuery new];
    keys->cls = @"keys", certificates->cls = @"cert";
    keys->any_sync = certificates->any_sync = YES;
    keys->attributes = [@{(id)kSecAttrKeyClass: @1} mutableCopy];
    certificates->attributes = [NSMutableDictionary new];
    if (!search(keys, error, ^BOOL(int64_t row, NSMutableDictionary *item) {
            if (item[(id)kSecAttrApplicationLabel]) [labels addObject:item[(id)kSecAttrApplicationLabel]];
            return YES;
        }) || !search(certificates, error, ^BOOL(int64_t row, NSMutableDictionary *item) {
            return !(found = item[@"pkhh"] && [labels containsObject:item[@"pkhh"]]);
        })) return false;
    if (found) unsupported(@"stored identity (certificate with private key)");
    return fail(error, errSecItemNotFound);
}

static bool item_add(CFDictionaryRef attributes, void *client, CFTypeRef *result, CFErrorRef *error) {
    @autoreleasepool {
        if (result) *result = NULL;
        IPAKeychainQuery *q = parse(attributes, error);
        if (!q) return false;
        if (q->row || q->sized || q->any_sync) return fail(error, errSecParam);
        if ([q->cls isEqual:@"idnt"]) unsupported(@"adding an identity");
        NSMutableDictionary *item = q->attributes;
        for (NSString *name in item.allKeys) if (item[name] == NSNull.null) [item removeObjectForKey:name];
        if ([q->cls isEqual:@"cert"] && !item[(id)kSecAttrIssuer]) {
            CFDictionaryRef (*describe)(SecCertificateRef) = required("SecCertificateCopyAttributeDictionary");
            SecCertificateRef certificate = SecCertificateCreateWithData(NULL, (__bridge CFDataRef)(item[(id)kSecValueData] ?: [NSData data]));
            if (!certificate) return fail(error, errSecParam);
            NSDictionary *described = CFBridgingRelease(describe(certificate));
            CFRelease(certificate);
            for (NSString *name in described)
                if ([known()[@"cert"] containsObject:name] && !item[name]) item[name] = number_value(name, described[name]);
        }
        if (!protect(item, error)) return false;
        for (NSString *name in unique_attributes(q->cls)) if (!item[name] && ([q->cls isEqual:@"genp"] || [q->cls isEqual:@"inet"]))
            item[name] = [name isEqual:@"port"] || [name isEqual:@"ptcl"] ? @0 : @"";
        NSDate *now = [NSDate date];
        item[(id)kSecAttrAccessGroup] = item[(id)kSecAttrAccessGroup] ?: access_groups()[0];
        item[(id)kSecAttrSynchronizable] = item[(id)kSecAttrSynchronizable] ?: @0;
        item[(id)kSecAttrCreationDate] = item[(id)kSecAttrCreationDate] ?: now;
        item[(id)kSecAttrModificationDate] = item[(id)kSecAttrModificationDate] ?: now;
        item[@"tomb"] = @0;
        NSMutableData *changes = [NSMutableData new];
        append_change(changes, 0, q->cls, item);
        const int64_t row = commit(changes, error);
        if (row && result && returns_something(q)) *result = CFBridgingRetain(result_for(q, row, item));
        return row != 0;
    }
}

static bool item_copy(CFDictionaryRef query, void *client, CFTypeRef *result, CFErrorRef *error) {
    @autoreleasepool {
        if (result) *result = NULL;
        IPAKeychainQuery *q = parse(query, error);
        if (!q) return false;
        if ([q->cls isEqual:@"idnt"]) return identity(q, error);
        NSMutableArray *found = [NSMutableArray new];
        if (!search(q, error, ^BOOL(int64_t row, NSMutableDictionary *item) {
                [found addObject:result_for(q, row, item)];
                return found.count < q->limit;
            })) return false;
        if (!found.count) return fail(error, errSecItemNotFound);
        if (result && returns_something(q)) *result = CFBridgingRetain(q->limit == 1 ? found[0] : found);
        return true;
    }
}

static bool item_update(CFDictionaryRef query, CFDictionaryRef attributes, void *client, CFErrorRef *error) {
    @autoreleasepool {
        IPAKeychainQuery *q = parse(query, error);
        if (!q) return false;
        NSMutableDictionary *with = [(__bridge NSDictionary *)attributes mutableCopy];
        if (returns_something(q) || q->sized || !with.count || with[(id)kSecClass]) return fail(error, errSecParam);
        if ([q->cls isEqual:@"idnt"]) return identity(q, error);
        with[(id)kSecClass] = q->cls;
        IPAKeychainQuery *change = parse((__bridge CFDictionaryRef)with, error);
        if (!change) return false;
        if (change->row || returns_something(change) || change->sized || change->any_sync) return fail(error, errSecParam);
        NSMutableData *changes = [NSMutableData new];
        NSDate *now = [NSDate date];
        __block bool ok = true;
        if (!search(q, error, ^BOOL(int64_t row, NSMutableDictionary *item) {
                if (change->attributes[(id)kSecAttrAccessible]) [item removeObjectForKey:(id)kSecAttrAccessControl];
                for (NSString *name in change->attributes) {
                    id value = change->attributes[name];
                    if (value == NSNull.null) [item removeObjectForKey:name];
                    else item[name] = value;
                }
                if (!change->attributes[(id)kSecAttrModificationDate]) item[(id)kSecAttrModificationDate] = now;
                if ((ok = protect(item, error))) append_change(changes, row, q->cls, item);
                return ok;
            }) || !ok) return false;
        return changes.length ? commit(changes, error) != 0 : fail(error, errSecItemNotFound);
    }
}

static bool item_delete(CFDictionaryRef query, void *client, CFErrorRef *error) {
    @autoreleasepool {
        IPAKeychainQuery *q = parse(query, error);
        if (!q) return false;
        if (returns_something(q) || q->sized) return fail(error, errSecParam);
        if ([q->cls isEqual:@"idnt"]) return identity(q, error);
        NSMutableData *changes = [NSMutableData new];
        if (!search(q, error, ^BOOL(int64_t row, NSMutableDictionary *item) { append_change(changes, row, q->cls, nil); return YES; })) return false;
        return changes.length ? commit(changes, error) != 0 : fail(error, errSecItemNotFound);
    }
}

void ipa_install_keychain(void) {
    static struct Securityd server = {item_add, item_copy, item_update, item_delete, {0}};
    struct Securityd **slot = dlsym(RTLD_DEFAULT, "gSecurityd");
    if (slot && !*slot) *slot = &server;
}
