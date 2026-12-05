// The server half of SecTrust*. Security.framework (21D61) keeps its client
// half and calls the functions in gTrustd when that pointer is set, and trustd
// over XPC when it is not. The host builds and verifies the chain against the
// anchors of the system volume (trust_bridge.h). Policy checks of the leaf are
// Security's own code (SecTrustEvaluateLeafOnly). Results follow
// Security-61040 SecTrustServer.c.
// Not checked: revocation, certificate transparency, extended validation,
// maximum validity periods and Apple's pinning list. Missing intermediates are
// downloaded by the host when the device has a network.
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <dlfcn.h>

#include "trust_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);

typedef SecTrustResultType (*Evaluate)(CFArrayRef certificates, CFArrayRef anchors, bool anchors_only, bool keychains, CFArrayRef policies,
    CFArrayRef responses, CFArrayRef scts, CFArrayRef logs, CFAbsoluteTime time, CFArrayRef groups, CFArrayRef exceptions, CFDataRef token,
    uint64_t attribution, CFArrayRef *details, CFDictionaryRef *info, CFArrayRef *chain, CFErrorRef *error);
struct Trustd { // the first members of the original structure
    void *store[5];
    Evaluate evaluate;
    void *assets[14];
    uint64_t (*exception_reset_count)(CFErrorRef *error);
    void *others[64]; // NULL: the service is still asked over XPC
};

static void *required(const char *name) {
    void *address = dlsym(RTLD_DEFAULT, name);
    if (!address) ipa_bridge(2, (uintptr_t)name, 0, 0);
    return address;
}
static NSSet *words(NSString *text) { return [NSSet setWithArray:[text componentsSeparatedByString:@" "]]; }
static NSString *const directory = @"/System/Library/Security/Certificates.bundle/";

static NSData *system_anchors(void) {
    static NSData *table;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        table = [NSData dataWithContentsOfFile:[directory stringByAppendingString:@"certsTable.data"]];
        if (!table.length) ipa_bridge(2, (uintptr_t) "certificate trust without certsTable.data", 0, 0);
    });
    return table;
}
static NSSet<NSData *> *blocked_keys(void) { // SHA-1 of public keys
    static NSSet *keys;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ keys = [NSSet setWithArray:[NSArray arrayWithContentsOfFile:[directory stringByAppendingString:@"Blocked.plist"]] ?: @[]]; });
    return keys;
}

static NSData *encode(NSArray *certificates) {
    NSMutableData *all = [NSMutableData new];
    for (id certificate in certificates) {
        NSData *der = CFBridgingRelease(SecCertificateCopyData((__bridge SecCertificateRef)certificate));
        const uint32_t size = (uint32_t)der.length;
        [all appendBytes:&size length:4];
        [all appendData:der];
    }
    return all;
}

// Every option of the policies is either checked here, checked on the leaf by
// Security, or in the list of what this service does not check.
static BOOL review_options(NSArray *policies) { // whether the issuers must allow server authentication
    static NSSet *known;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        known = words(@"SSLHostname Email TemporalValidity WeakKeySize WeakSignature KeyUsage ExtendedKeyUsage SubjectCommonName "
                       "SubjectCommonNamePrefix SubjectOrganization SubjectOrganizationalUnit NotValidBefore EAPTrustedServerNames "
                       "LeafMarkerOid LeafMarkerOidWithoutValueCheck LeafMarkersProdAndQA NotCA NonEmptySubject KeySize "
                       "SignatureHashAlgorithms CertificatePolicy CriticalExtensions UnparseableExtension DuplicateExtension "
                       "BasicConstraints BasicConstraintsCA BasicConstraintsPathLen IdLinkage AnchorTrusted MissingIntermediate "
                       "BasicCertificateProcessing NameConstraints PolicyConstraints ServerAuthEKU SystemTrustedWeakHash "
                       "SystemTrustedWeakKey BlackListedKey BlackListedLeaf ValidRoot "
                       "GrayListedKey GrayListedLeaf Revocation RevocationResponseRequired RevocationOnline RevocationIfTrusted "
                       "RevocationDbIgnored NoNetworkAccess ExtendedValidation CTRequired SystemTrustedCTRequired NonTlsCTRequired "
                       "ValidityPeriodMaximums SystemTrustValidityPeriod OtherTrustValidityPeriod PinningRequired");
    });
    // SecPolicyGetOptions is not exported: CFRuntimeBase, _oid, _name, _options.
    CFStringRef (*oid)(SecPolicyRef) = required("SecPolicyGetOidString");
    BOOL server = NO;
    for (id policy in policies) {
        const void *const *members = (__bridge const void *)policy;
        if (members[2] != oid((__bridge SecPolicyRef)policy) || !members[4] || CFGetTypeID(members[4]) != CFDictionaryGetTypeID())
            ipa_bridge(2, (uintptr_t) "certificate policy layout", 0, 0);
        NSDictionary *all = (__bridge NSDictionary *)members[4];
        for (NSString *name in all) {
            if (![known containsObject:name]) ipa_bridge(2, (uintptr_t)[@"certificate policy option " stringByAppendingString:name].UTF8String, 0, 0);
            if ([name isEqual:@"ServerAuthEKU"]) server = YES;
        }
    }
    return server;
}

static NSDictionary *leaf_failures(NSArray *certificates, NSArray *policies, CFAbsoluteTime time) {
    OSStatus (*evaluate)(SecTrustRef, SecTrustResultType *) = required("SecTrustEvaluateLeafOnly");
    CFArrayRef (*copy_details)(SecTrustRef) = required("SecTrustCopyFilteredDetails");
    SecTrustRef leaf = NULL;
    SecTrustResultType result = kSecTrustResultInvalid;
    NSDictionary *failures;
    // Near the present a result is only valid after its verification time, and
    // reading the details of an invalid one would start a new evaluation.
    const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (time < now + 4500) time = MIN(time, now - .001);
    if (!SecTrustCreateWithCertificates((__bridge CFTypeRef)certificates[0], (__bridge CFTypeRef)policies, &leaf) &&
        !SecTrustSetVerifyDate(leaf, (__bridge CFDateRef)[NSDate dateWithTimeIntervalSinceReferenceDate:time]) && !evaluate(leaf, &result)) {
        NSArray *details = CFBridgingRelease(copy_details(leaf));
        failures = details.firstObject ?: @{};
        if (result != kSecTrustResultUnspecified && !failures.count) failures = nil;
    }
    if (leaf) CFRelease(leaf);
    return failures ?: @{@"BasicCertificateProcessing": @NO};
}

static SecTrustResultType trust_evaluate(CFArrayRef certificates, CFArrayRef anchors, bool anchors_only, bool keychains, CFArrayRef policies,
    CFArrayRef responses, CFArrayRef scts, CFArrayRef logs, CFAbsoluteTime time, CFArrayRef groups, CFArrayRef exceptions, CFDataRef token,
    uint64_t attribution, CFArrayRef *out_details, CFDictionaryRef *out_info, CFArrayRef *out_chain, CFErrorRef *error) {
    @autoreleasepool {
        NSArray *given = (__bridge NSArray *)certificates, *rules = (__bridge NSArray *)policies;
        if (!given.count) {
            if (error) *error = CFErrorCreate(NULL, kCFErrorDomainOSStatus, errSecParam, NULL);
            return kSecTrustResultInvalid;
        }
        if (!rules.count) rules = @[CFBridgingRelease(SecPolicyCreateBasicX509())];
        NSData *encoded = encode(given), *own = encode((__bridge NSArray *)anchors), *system = anchors_only ? nil : system_anchors();
        NSMutableData *bytes = [NSMutableData dataWithLength:16384];
        IPATrustRequest request = {(uintptr_t)encoded.bytes, encoded.length, (uintptr_t)own.bytes, own.length, (uintptr_t)system.bytes, system.length,
                                   0, 0, (int64_t)(time + kCFAbsoluteTimeIntervalSince1970), review_options(rules)};
        uint64_t size;
        for (;;) {
            request.chain = (uintptr_t)bytes.mutableBytes;
            request.capacity = bytes.length;
            size = ipa_bridge(IPATrustVerify, (uintptr_t)&request, 0, 0);
            if (size <= bytes.length) break;
            bytes.length = (NSUInteger)size;
        }
        NSMutableArray *chain = [NSMutableArray new], *details = [NSMutableArray new];
        static const struct { uint32_t flag; const char *check; } checks[] = {
            {IPATrustNoAnchor, "AnchorTrusted"}, {IPATrustNoIssuer, "MissingIntermediate"}, {IPATrustExpired, "TemporalValidity"},
            {IPATrustNotCA, "BasicConstraints"}, {IPATrustPathLength, "BasicConstraintsPathLen"}, {IPATrustNames, "NameConstraints"},
            {IPATrustExtension, "CriticalExtensions"}, {IPATrustInvalid, "BasicCertificateProcessing"}, {IPATrustServerUsage, "ServerAuthEKU"},
            {IPATrustWeakSignature, "WeakSignature"}, {IPATrustWeakKey, "WeakKeySize"}, {IPATrustOldSignature, "SystemTrustedWeakHash"},
            {IPATrustOldKey, "SystemTrustedWeakKey"},
        };
        CFDataRef (*key_digest)(SecCertificateRef) = required("SecCertificateCopyPublicKeySHA1Digest");
        CFDataRef (*digest)(SecCertificateRef) = required("SecCertificateGetSHA1Digest");
        CFAbsoluteTime (*not_after)(SecCertificateRef) = required("SecCertificateNotValidAfter");
        const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent(), leeway = 4500; // the window of an original result
        CFAbsoluteTime until = now + leeway;
        BOOL failed = NO, fatal = NO;
        for (const char *p = bytes.bytes, *end = p + size; p < end;) {
            IPATrustCertificate link;
            memcpy(&link, p, sizeof link);
            p += sizeof link;
            SecCertificateRef certificate = SecCertificateCreateWithData(NULL, (__bridge CFDataRef)[NSData dataWithBytes:p length:link.size]);
            p += link.size;
            if (!certificate) ipa_bridge(2, (uintptr_t) "certificate that only the host can read", 0, 0);
            NSMutableDictionary *failures = chain.count ? [NSMutableDictionary new] : [leaf_failures(given, rules, time) mutableCopy];
            for (size_t i = 0; i < sizeof checks / sizeof checks[0]; ++i) if (link.errors & checks[i].flag) failures[@(checks[i].check)] = @NO;
            NSData *key = CFBridgingRelease(key_digest(certificate));
            if (key && [blocked_keys() containsObject:key]) failures[chain.count ? @"BlackListedKey" : @"BlackListedLeaf"] = @NO;
            NSArray *allowed = (__bridge NSArray *)exceptions;
            if (chain.count < allowed.count) {
                NSDictionary *exception = allowed[chain.count];
                if ([exception[@"SHA1Digest"] isEqual:(__bridge NSData *)digest(certificate)])
                    for (NSString *check in failures.allKeys) if ([exception[check] isEqual:failures[check]]) [failures removeObjectForKey:check];
            }
            failed |= failures.count != 0;
            for (NSString *check in @[@"WeakSignature", @"WeakKeySize", @"BlackListedKey", @"BlackListedLeaf"]) fatal |= failures[check] != nil;
            if (not_after(certificate) > now) until = MIN(until, not_after(certificate));
            [chain addObject:CFBridgingRelease(certificate)];
            [details addObject:failures];
        }
        if (!chain.count) { // the leaf cannot be used at all
            [chain addObject:given[0]];
            [details addObject:@{@"BasicCertificateProcessing": @NO}];
            failed = YES;
        }
        *out_chain = CFBridgingRetain(chain);
        *out_details = CFBridgingRetain(details);
        *out_info = CFBridgingRetain(@{@"TrustResultNotBefore": [NSDate dateWithTimeIntervalSinceReferenceDate:now - leeway],
                                       @"TrustResultNotAfter": [NSDate dateWithTimeIntervalSinceReferenceDate:until]});
        return fatal ? kSecTrustResultFatalTrustFailure : failed ? kSecTrustResultRecoverableTrustFailure
             : exceptions ? kSecTrustResultProceed : kSecTrustResultUnspecified;
    }
}
static uint64_t exception_reset_count(CFErrorRef *error) { return 0; } // never reset on this device

void ipa_install_trust(void) {
    static struct Trustd server = {{0}, trust_evaluate, {0}, exception_reset_count, {0}};
    struct Trustd **slot = dlsym(RTLD_DEFAULT, "gTrustd");
    if (slot && !*slot) *slot = &server;
}
