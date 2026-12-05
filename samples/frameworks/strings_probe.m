#import <Foundation/Foundation.h>

const char *ProbeStringsCase(const char *source, int upper) {
    NSString *text = [NSString stringWithUTF8String:source];
    return [(upper ? [text uppercaseString] : [text lowercaseString]) UTF8String];
}
NSString *ProbeStringsResult(const char *source, int upper) {
    NSString *text = [NSString stringWithUTF8String:source];
    return upper ? [text uppercaseString] : [text lowercaseString];
}
NSUInteger ProbeStringsLength(NSString *text) { return [text length]; }
const char *ProbeStringsBytes(NSString *text) { return [text UTF8String]; }
const char *ProbeStringsConstant(void) { return [@"Straße 中文 οσ" uppercaseString].UTF8String; }
unsigned long ProbeStringsAvailability(void) {
    return ([NSString instancesRespondToSelector:@selector(uppercaseString)] ? 1 : 0)
        | ([NSString instancesRespondToSelector:@selector(lowercaseString)] ? 2 : 0)
        | ([NSString instancesRespondToSelector:@selector(capitalizedString)] ? 4 : 0)
        | ([NSString instancesRespondToSelector:@selector(uppercaseStringWithLocale:)] ? 8 : 0);
}
const char *ProbeStringsLocale(const char *source, int upper) {
    NSString *text = [NSString stringWithUTF8String:source];
    NSLocale *turkish = [NSLocale localeWithLocaleIdentifier:@"tr_TR"];
    return [(upper ? [text uppercaseStringWithLocale:turkish] : [text lowercaseStringWithLocale:turkish]) UTF8String];
}
