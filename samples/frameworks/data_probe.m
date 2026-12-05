#import <Foundation/Foundation.h>

static NSError *lastError;

static NSString *string(const char *text) { return text ? [NSString stringWithUTF8String:text] : nil; }

const char *ProbeDataResource(int which, const char *name, const char *extension, const char *directory) {
    NSBundle *bundle = [NSBundle mainBundle];
    NSString *path;
    if (which == 0) path = [bundle pathForResource:string(name) ofType:string(extension)];
    else if (which == 1) path = [bundle pathForResource:string(name) ofType:string(extension) inDirectory:string(directory)];
    else if (which == 2) path = [[bundle URLForResource:string(name) withExtension:string(extension)] path];
    else path = [[bundle URLForResource:string(name) withExtension:string(extension) subdirectory:string(directory)] path];
    return [path UTF8String];
}
const char *ProbeDataResourceRoot(int url) {
    return [(url ? [[[NSBundle mainBundle] resourceURL] path] : [[NSBundle mainBundle] resourcePath]) UTF8String];
}
id ProbeDataLoad(const char *path, int mode) {
    if (mode == 0) return [NSData dataWithContentsOfFile:string(path)];
    if (mode == 1) return [[NSData alloc] initWithContentsOfFile:string(path)];
    lastError = nil;
    return mode == 2 ? [NSData dataWithContentsOfFile:string(path) options:0 error:&lastError]
                     : [[NSData alloc] initWithContentsOfFile:string(path) options:NSDataReadingUncached error:&lastError];
}
id ProbeDataCopy(const void *bytes, NSUInteger length, int instance) {
    return instance ? [[NSData alloc] initWithBytes:bytes length:length] : [NSData dataWithBytes:bytes length:length];
}
NSUInteger ProbeDataLength(NSData *data) { return [data length]; }
const void *ProbeDataBytes(NSData *data) { return [data bytes]; }
id ProbeDataSubrange(NSData *data, NSUInteger location, NSUInteger length) {
    return [data subdataWithRange:NSMakeRange(location, length)];
}
NSInteger ProbeDataErrorCode(void) { return [lastError code]; }
const char *ProbeDataErrorDomain(void) { return [[lastError domain] UTF8String]; }
NSInteger ProbeDataUnderlyingCode(void) { return [[[lastError userInfo] objectForKey:@"NSUnderlyingError"] code]; }
const char *ProbeDataUnderlyingDomain(void) { return [[[[lastError userInfo] objectForKey:@"NSUnderlyingError"] domain] UTF8String]; }
