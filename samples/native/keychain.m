// SecItem* through the original Security.framework.
//   write: every operation, leaves items behind
//   read:  another process of the same App finds them
//   other: an App without the access group must not
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <stdio.h>
#include <string.h>

#define CHECK(...) do { if (!(__VA_ARGS__)) { printf("line %d: %s\n", __LINE__, #__VA_ARGS__); return 1; } } while (0)
#define STATUS(expression, wanted) do { OSStatus status_ = (expression); if (status_ != (wanted)) { \
    printf("line %d: %s = %d, expected %d\n", __LINE__, #expression, (int)status_, (int)(wanted)); return 1; } } while (0)

static NSMutableDictionary *password(NSString *service, NSString *account) {
    NSMutableDictionary *q = [@{(id)kSecClass: (id)kSecClassGenericPassword, (id)kSecAttrService: service} mutableCopy];
    q[(id)kSecAttrAccount] = account;
    return q;
}
static NSDictionary *with(NSDictionary *base, NSDictionary *more) {
    NSMutableDictionary *q = [base mutableCopy];
    [q addEntriesFromDictionary:more];
    return q;
}
static OSStatus add(NSDictionary *q) { return SecItemAdd((__bridge CFDictionaryRef)q, NULL); }
static OSStatus copy(NSDictionary *q, id *result) {
    CFTypeRef value = NULL;
    const OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)q, result ? &value : NULL);
    if (result) *result = CFBridgingRelease(value);
    return status;
}
static OSStatus update(NSDictionary *q, NSDictionary *to) { return SecItemUpdate((__bridge CFDictionaryRef)q, (__bridge CFDictionaryRef)to); }
static OSStatus erase(NSDictionary *q) { return SecItemDelete((__bridge CFDictionaryRef)q); }
static NSData *bytes(const char *text) { return [NSData dataWithBytes:text length:strlen(text)]; }

static int write_items(void) {
    NSDictionary *token = password(@"login", @"player"), *want_data = @{(id)kSecReturnData: @YES};
    id got;
    STATUS(copy(with(token, want_data), &got), errSecItemNotFound);
    STATUS(erase(token), errSecItemNotFound);
    STATUS(update(token, @{(id)kSecValueData: bytes("x")}), errSecItemNotFound);
    STATUS(add(with(token, @{(id)kSecValueData: bytes("first")})), errSecSuccess);
    STATUS(add(with(token, @{(id)kSecValueData: bytes("again")})), errSecDuplicateItem);
    STATUS(copy(with(token, want_data), &got), errSecSuccess);
    CHECK([got isEqual:bytes("first")]);
    STATUS(copy(token, NULL), errSecSuccess);
    STATUS(update(token, @{(id)kSecValueData: bytes("second"), (id)kSecAttrLabel: @"name"}), errSecSuccess);
    STATUS(copy(with(token, @{(id)kSecReturnData: @YES, (id)kSecReturnAttributes: @YES}), &got), errSecSuccess);
    CHECK([got isKindOfClass:NSDictionary.class] && [got[(id)kSecValueData] isEqual:bytes("second")]);
    CHECK([got[(id)kSecAttrAccount] isEqual:@"player"] && [got[(id)kSecAttrLabel] isEqual:@"name"]);
    CHECK([got[(id)kSecAttrAccessible] isEqual:(id)kSecAttrAccessibleWhenUnlocked] && got[(id)kSecAttrCreationDate]);
    CHECK([got[(id)kSecAttrModificationDate] timeIntervalSinceDate:got[(id)kSecAttrCreationDate]] >= 0 && [got[(id)kSecAttrAccessGroup] length]);

    // Several items, their limit and references.
    for (NSString *account in @[@"a", @"b", @"C"])
        STATUS(add(with(password(@"many", account), @{(id)kSecValueData: [account dataUsingEncoding:NSUTF8StringEncoding],
               (id)kSecAttrAccessible: (id)kSecAttrAccessibleAfterFirstUnlock})), errSecSuccess);
    NSDictionary *many = @{(id)kSecClass: (id)kSecClassGenericPassword, (id)kSecAttrService: @"many"};
    STATUS(copy(with(many, @{(id)kSecMatchLimit: (id)kSecMatchLimitAll, (id)kSecReturnAttributes: @YES}), &got), errSecSuccess);
    CHECK([got count] == 3 && [[got valueForKey:(id)kSecAttrAccount] isEqual:@[@"a", @"b", @"C"]] && !got[0][(id)kSecValueData]);
    STATUS(copy(with(many, @{(id)kSecMatchLimit: @2, (id)kSecReturnData: @YES}), &got), errSecSuccess);
    CHECK([got isEqual:@[bytes("a"), bytes("b")]]);
    STATUS(copy(with(password(@"many", @"c"), want_data), &got), errSecItemNotFound);
    STATUS(copy(with(password(@"many", @"c"), @{(id)kSecReturnData: @YES, (id)kSecMatchCaseInsensitive: @YES}), &got), errSecSuccess);
    CHECK([got isEqual:bytes("C")]);
    id reference;
    STATUS(copy(with(password(@"many", @"b"), @{(id)kSecReturnPersistentRef: @YES}), &reference), errSecSuccess);
    STATUS(copy(@{(id)kSecValuePersistentRef: reference, (id)kSecReturnData: @YES}, &got), errSecSuccess);
    CHECK([got isEqual:bytes("b")]);
    STATUS(update(many, @{(id)kSecAttrAccount: @"same"}), errSecDuplicateItem); // none of them changes
    STATUS(copy(password(@"many", @"a"), NULL), errSecSuccess);
    STATUS(erase(password(@"many", @"b")), errSecSuccess);
    STATUS(copy(@{(id)kSecValuePersistentRef: reference, (id)kSecReturnData: @YES}, &got), errSecItemNotFound);

    // Synchronizable items are separate and only found on request.
    STATUS(add(with(token, @{(id)kSecValueData: bytes("cloud"), (id)kSecAttrSynchronizable: @YES})), errSecSuccess);
    STATUS(copy(with(token, want_data), &got), errSecSuccess);
    CHECK([got isEqual:bytes("second")]);
    STATUS(copy(with(token, @{(id)kSecAttrSynchronizable: @YES, (id)kSecReturnData: @YES}), &got), errSecSuccess);
    CHECK([got isEqual:bytes("cloud")]);
    STATUS(erase(with(token, @{(id)kSecAttrSynchronizable: (id)kSecAttrSynchronizableAny})), errSecSuccess);
    STATUS(copy(token, NULL), errSecItemNotFound);

    NSDictionary *site = @{(id)kSecClass: (id)kSecClassInternetPassword, (id)kSecAttrServer: @"example.org", (id)kSecAttrPort: @443,
                           (id)kSecAttrProtocol: (id)kSecAttrProtocolHTTPS, (id)kSecAttrAccount: @"player"};
    STATUS(add(with(site, @{(id)kSecValueData: bytes("web")})), errSecSuccess);
    STATUS(copy(with(site, want_data), &got), errSecSuccess);
    CHECK([got isEqual:bytes("web")]);
    STATUS(copy(with(site, @{(id)kSecAttrPort: @80}), NULL), errSecItemNotFound);

    STATUS(add(@{(id)kSecValueData: bytes("x")}), errSecParam);
    STATUS(add(with(token, @{(id)kSecAttrServer: @"x"})), errSecNoSuchAttr);
    STATUS(erase(with(token, @{(id)kSecMatchLimit: (id)kSecMatchLimitAll})), errSecParam);
    STATUS(add(with(token, @{(id)kSecAttrAccessGroup: @"another.group"})), errSecMissingEntitlement);
    STATUS(add(with(token, @{(id)kSecAttrAccessible: (id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly})), errSecAuthFailed);

    // A key made by the original software implementation, stored and loaded as an object.
    CFErrorRef error = NULL;
    NSData *tag = bytes("dev.ipaworkbench.key");
    NSDictionary *parameters = @{(id)kSecAttrKeyType: (id)kSecAttrKeyTypeECSECPrimeRandom, (id)kSecAttrKeySizeInBits: @256,
        (id)kSecPrivateKeyAttrs: @{(id)kSecAttrIsPermanent: @YES, (id)kSecAttrApplicationTag: tag}};
    id key = CFBridgingRelease(SecKeyCreateRandomKey((__bridge CFDictionaryRef)parameters, &error));
    if (!key) printf("key: %s\n", [(__bridge NSError *)error description].UTF8String);
    CHECK(key);
    STATUS(copy(@{(id)kSecClass: (id)kSecClassKey, (id)kSecAttrApplicationTag: tag, (id)kSecReturnRef: @YES}, &got), errSecSuccess);
    NSData *message = bytes("message");
    id signature = CFBridgingRelease(SecKeyCreateSignature((__bridge SecKeyRef)got, kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                                                           (__bridge CFDataRef)message, &error));
    id public = CFBridgingRelease(SecKeyCopyPublicKey((__bridge SecKeyRef)key));
    CHECK(signature && SecKeyVerifySignature((__bridge SecKeyRef)public, kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                                             (__bridge CFDataRef)message, (__bridge CFDataRef)signature, &error));
    // The usual way to clear everything at the first start.
    for (id cls in @[(id)kSecClassCertificate, (id)kSecClassIdentity]) STATUS(erase(@{(id)kSecClass: cls}), errSecItemNotFound);
    for (id cls in @[(id)kSecClassKey, (id)kSecClassGenericPassword, (id)kSecClassInternetPassword]) STATUS(erase(@{(id)kSecClass: cls}), errSecSuccess);

    STATUS(add(with(token, @{(id)kSecValueData: bytes("kept secret")})), errSecSuccess);
    puts("keychain write: passwords, references, synchronizable items, errors and a stored key verified");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        if (!strcmp(argv[1], "write")) return write_items();
        id got = nil;
        const OSStatus status = copy(with(password(@"login", @"player"), @{(id)kSecReturnData: @YES}), &got);
        if (!strcmp(argv[1], "other")) {
            STATUS(status, errSecItemNotFound);
            puts("keychain other: no access to the item");
            return 0;
        }
        STATUS(status, errSecSuccess);
        CHECK([got isEqual:bytes("kept secret")]);
        STATUS(erase(password(@"login", @"player")), errSecSuccess);
        puts("keychain read: the item survived the process");
        return 0;
    }
}
