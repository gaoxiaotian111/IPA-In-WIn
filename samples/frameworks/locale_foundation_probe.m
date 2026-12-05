#import <Foundation/Foundation.h>

static NSString *key(int which) {
    switch (which) {
        case 0: return NSLocaleIdentifier;
        case 1: return NSLocaleLanguageCode;
        case 2: return NSLocaleCountryCode;
        case 3: return NSLocaleScriptCode;
        case 4: return NSLocaleVariantCode;
        default: return nil;
    }
}
NSLocale *ProbeFoundationLocaleCurrent(int which) {
    return which == 0 ? [NSLocale currentLocale] : which == 1 ? [NSLocale autoupdatingCurrentLocale] : [NSLocale systemLocale];
}
NSLocale *ProbeFoundationLocaleCreate(const char *identifier, int instance) {
    NSString *value = identifier ? [NSString stringWithUTF8String:identifier] : nil;
    return instance ? [[NSLocale alloc] initWithLocaleIdentifier:value] : [NSLocale localeWithLocaleIdentifier:value];
}
const char *ProbeFoundationLocaleComponent(NSLocale *locale, int which) {
    switch (which) {
        case 0: return [[locale localeIdentifier] UTF8String];
        case 1: return [[locale languageCode] UTF8String];
        case 2: return [[locale countryCode] UTF8String];
        case 3: return [[locale scriptCode] UTF8String];
        case 4: return [[locale variantCode] UTF8String];
        default: return nil;
    }
}
const char *ProbeFoundationLocaleKey(int which) { return [key(which) UTF8String]; }
const char *ProbeFoundationLocaleObject(NSLocale *locale, int which) { return [[locale objectForKey:key(which)] UTF8String]; }
const char *ProbeFoundationLocaleLiteral(NSLocale *locale, const char *key) {
    return [[locale objectForKey:[NSString stringWithUTF8String:key]] UTF8String];
}
unsigned long ProbeFoundationLocaleMethods(void) {
    return ([NSLocale respondsToSelector:@selector(currentLocale)] ? 1 : 0)
        | ([NSLocale respondsToSelector:@selector(localeWithLocaleIdentifier:)] ? 2 : 0)
        | ([NSLocale instancesRespondToSelector:@selector(countryCode)] ? 4 : 0)
        | ([NSLocale instancesRespondToSelector:@selector(objectForKey:)] ? 8 : 0)
        | ([NSLocale instancesRespondToSelector:@selector(displayNameForKey:value:)] ? 16 : 0);
}
const char *ProbeFoundationLocaleDisplay(NSLocale *locale) {
    return [[locale displayNameForKey:NSLocaleCountryCode value:@"US"] UTF8String];
}
