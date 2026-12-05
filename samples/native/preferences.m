#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSUserDefaults *prefs = [[NSUserDefaults alloc] initWithSuiteName:@"dev.ipaworkbench.preferences"];
        NSString *key = @"sample-value";
        [prefs setObject:@"checked" forKey:key];
        if (![prefs synchronize]) return 1;
        NSString *value = [prefs stringForKey:key];
        if (![value isEqualToString:@"checked"]) return 2;
        puts(value.UTF8String);
        return 0;
    }
}
