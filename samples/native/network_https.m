// NSURLSession over TLS and SecTrust, through the original CFNetwork and
// Security. Arguments: "chain" evaluates the certificate files that follow
// (leaf first) for the host name in front of them, "private" does the same for
// a chain that ends at an unknown root, "get" loads a URL.
#import <Foundation/Foundation.h>
#import <Security/Security.h>

static NSArray *load(NSArray<NSString *> *encoded) {
    NSMutableArray *all = [NSMutableArray new];
    for (NSString *text in encoded) {
        NSData *der = [[NSData alloc] initWithBase64EncodedString:text options:0];
        id certificate = der ? CFBridgingRelease(SecCertificateCreateWithData(NULL, (__bridge CFDataRef)der)) : nil;
        if (!certificate) { printf("certificate data is invalid\n"); exit(2); }
        [all addObject:certificate];
    }
    return all;
}

static void evaluate(const char *label, NSArray *certificates, NSString *host, NSArray *anchors, NSDate *date) {
    id policy = CFBridgingRelease(SecPolicyCreateSSL(true, (__bridge CFStringRef)host));
    SecTrustRef trust = NULL;
    OSStatus status = SecTrustCreateWithCertificates((__bridge CFArrayRef)certificates, (__bridge CFTypeRef)policy, &trust);
    if (status) { printf("%s create=%d\n", label, (int)status); return; }
    if (anchors) SecTrustSetAnchorCertificates(trust, (__bridge CFArrayRef)anchors);
    if (date) SecTrustSetVerifyDate(trust, (__bridge CFDateRef)date);
    CFErrorRef error = NULL;
    bool trusted = SecTrustEvaluateWithError(trust, &error);
    SecTrustResultType result = 99;
    SecTrustGetTrustResult(trust, &result);
    const long chain = SecTrustGetCertificateCount(trust);
    NSError *e = CFBridgingRelease(error);
    printf("%s trusted=%d result=%u chain=%ld error=%ld\n", label, trusted, result, chain, (long)e.code);
    if (e) fprintf(stderr, "%s: %s\n", label, e.description.UTF8String);
    CFRelease(trust);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSMutableArray<NSString *> *args = [NSMutableArray new];
        for (int i = 1; i < argc; ++i) [args addObject:@(argv[i])];
        if (args.count >= 3 && [args[0] isEqual:@"chain"]) {
            NSString *host = args[1];
            NSArray *certificates = load([args subarrayWithRange:NSMakeRange(2, args.count - 2)]);
            evaluate("valid", certificates, host, nil, nil);
            evaluate("host", certificates, @"wrong.example.org", nil, nil);
            evaluate("expired", certificates, host, nil, [NSDate dateWithTimeIntervalSince1970:2524608000]); // 2050
            evaluate("anchored", certificates, host, @[certificates.lastObject], nil);
            return 0;
        }
        if (args.count == 5 && [args[0] isEqual:@"private"]) {
            NSString *host = args[1];
            NSArray *certificates = load([args subarrayWithRange:NSMakeRange(2, 3)]), *anchors = @[certificates[2]];
            evaluate("unknown-root", certificates, host, nil, nil);
            evaluate("no-issuer", @[certificates[0]], host, nil, nil);
            evaluate("anchored", certificates, host, anchors, nil);
            evaluate("host", certificates, @"wrong.test", anchors, nil);
            evaluate("expired", certificates, host, anchors, [NSDate dateWithTimeIntervalSince1970:2524608000]); // 2050
            NSMutableData *changed = [[NSData alloc] initWithBase64EncodedString:args[2] options:0].mutableCopy;
            ((uint8_t *)changed.mutableBytes)[changed.length - 1] ^= 1; // in the signature
            evaluate("changed", @[load(@[[changed base64EncodedStringWithOptions:0]])[0], certificates[1]], host, anchors, nil);
            return 0;
        }
        if (args.count == 2 && [args[0] isEqual:@"get"]) {
            NSURLSessionConfiguration *settings = NSURLSessionConfiguration.ephemeralSessionConfiguration;
            settings.timeoutIntervalForRequest = 20;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            [[[NSURLSession sessionWithConfiguration:settings] dataTaskWithURL:[NSURL URLWithString:args[1]]
                completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                    printf("get status=%ld bytes=%d error=%ld\n", (long)[(NSHTTPURLResponse *)response statusCode],
                           data.length > 0, (long)error.code);
                    if (error) fprintf(stderr, "%s\n", error.description.UTF8String);
                    dispatch_semaphore_signal(done);
                }] resume];
            return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC)) ? 3 : 0;
        }
        return 64;
    }
}
