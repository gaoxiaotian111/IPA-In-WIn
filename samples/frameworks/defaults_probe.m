#import <Foundation/Foundation.h>

static NSUserDefaults *defaults(NSString *suite) {
    return suite ? [[NSUserDefaults alloc] initWithSuiteName:suite] : [NSUserDefaults standardUserDefaults];
}

void ProbeDefaultsRegister(NSString *suite) {
    [defaults(suite) registerDefaults:@{@"fallback": @"registered", @"count": @99}];
}

long long ProbeDefaultsWrite(NSString *suite) {
    NSUserDefaults *store = defaults(suite);
    [store setObject:@"中文" forKey:@"name"];
    [store setBool:YES forKey:@"flag"];
    [store setInteger:-42 forKey:@"count"];
    [store setDouble:1.25 forKey:@"ratio"];
    [store setObject:@{@"items": @[@YES, @-7, @1.25], @"title": @"nested"} forKey:@"tree"];
    NSMutableArray *snapshot = [NSMutableArray arrayWithObject:@"before"];
    [store setObject:snapshot forKey:@"snapshot"];
    [snapshot addObject:@"after"];
    return [store synchronize];
}

NSString *ProbeDefaultsSummary(NSString *suite) {
    NSUserDefaults *store = defaults(suite);
    NSDictionary *tree = [store objectForKey:@"tree"];
    return [NSString stringWithFormat:@"%@|%d|%ld|%.2f|%@|%lu|%@|%@",
        [store stringForKey:@"name"], [store boolForKey:@"flag"], (long)[store integerForKey:@"count"],
        [store doubleForKey:@"ratio"], [tree objectForKey:@"title"],
        (unsigned long)[[store objectForKey:@"snapshot"] count],
        [store stringForKey:@"fallback"], [store stringForKey:@"count"]];
}

id ProbeDefaultsDictionary(NSString *suite) { return [defaults(suite) dictionaryRepresentation]; }
void ProbeDefaultsSetCount(NSString *suite, long long value) { [defaults(suite) setInteger:value forKey:@"count"]; }
void ProbeDefaultsRemove(NSString *suite) {
    NSUserDefaults *store = defaults(suite);
    [store setObject:nil forKey:@"name"];
    [store removeObjectForKey:@"count"];
}

NSString *ProbeDefaultsCoercions(void) {
    NSUserDefaults *store = [[NSUserDefaults alloc] init];
    [store setObject:@"17x" forKey:@"intString"];
    [store setObject:@"YES" forKey:@"boolString"];
    [store setObject:@"3.5e2" forKey:@"doubleString"];
    return [NSString stringWithFormat:@"%ld|%d|%.1f", (long)[store integerForKey:@"intString"],
        [store boolForKey:@"boolString"], [store doubleForKey:@"doubleString"]];
}

void ProbeDefaultsUnsupported(void) { [[NSUserDefaults standardUserDefaults] setObject:[NSObject new] forKey:@"bad"]; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-circular-container"
void ProbeDefaultsCycle(void) {
    NSMutableArray *cycle = [NSMutableArray array];
    [cycle addObject:cycle];
    [[NSUserDefaults standardUserDefaults] setObject:cycle forKey:@"cycle"];
}
#pragma clang diagnostic pop
void ProbeDefaultsBadKey(void) {
    [[NSUserDefaults standardUserDefaults] setObject:@{@1: @"value"} forKey:@"bad-key"];
}
