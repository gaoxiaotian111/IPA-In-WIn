#import <Foundation/Foundation.h>

static NSError *lastError;

NSString *ProbeSandboxHome(void) { return NSHomeDirectory(); }
NSString *ProbeSandboxTemporary(void) { return NSTemporaryDirectory(); }
NSArray *ProbeSandboxSearch(NSUInteger kind, NSUInteger domains, BOOL expand) {
    return NSSearchPathForDirectoriesInDomains(kind, domains, expand);
}
NSArray *ProbeSandboxDirectoryURLs(NSUInteger kind, NSUInteger domains) {
    return [[NSFileManager defaultManager] URLsForDirectory:kind inDomains:domains];
}
NSURL *ProbeSandboxDirectoryURL(NSUInteger kind, NSUInteger domains, BOOL create) {
    lastError = nil;
    return [[NSFileManager defaultManager] URLForDirectory:kind inDomain:domains
                                       appropriateForURL:nil create:create error:&lastError];
}
NSString *ProbeSandboxURLPath(NSURL *url) { return [url path]; }
NSString *ProbeSandboxURLText(NSURL *url) { return [url absoluteString]; }
BOOL ProbeSandboxURLIsFile(NSURL *url) { return [url isFileURL]; }
NSInteger ProbeSandboxErrorCode(void) { return [lastError code]; }
long long ProbeSandboxDefault(long long value) {
    NSUserDefaults *store = [NSUserDefaults standardUserDefaults];
    if (value >= 0) [store setInteger:value forKey:@"sandbox-count"];
    return [store integerForKey:@"sandbox-count"];
}
