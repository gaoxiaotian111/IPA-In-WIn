// Independently linked executables exercise the first display APIs.
#include <stdio.h>

#if defined(PROBE_SCREEN)
#import <UIKit/UIKit.h>
int main(void) {
    puts("querying UIScreen.mainScreen");
    fflush(stdout);
    UIScreen *screen = UIScreen.mainScreen;
    if (!screen) return 1;
    CGRect bounds = screen.bounds;
    CGRect native = screen.nativeBounds;
    printf("screen %.0fx%.0f scale %.2f native %.0fx%.0f scale %.2f\n",
           bounds.size.width, bounds.size.height, screen.scale, native.size.width,
           native.size.height, screen.nativeScale);
    fflush(stdout);
    printf("max Hz %ld\n", (long)screen.maximumFramesPerSecond);
    return bounds.size.width <= 0 || bounds.size.height <= 0 || screen.scale <= 0;
}
#elif defined(PROBE_SCREEN_CLIENTS)
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/runtime.h>
// Read-only probes. Selectors verified in the 21D61 cache: QuartzCore
// 0x189481128 / 0x18949fc68, UIKitServices 0x196a6f2ec.
@interface NSObject (DisplayClients21D61)
+ (NSArray *)displays;
+ (id)mainDisplay;
+ (id)defaultContext;
- (id)immutableCopy;
- (id)currentMode;
- (id)preferredMode;
- (NSArray *)availableModes;
- (NSUInteger)preferredScale;
- (unsigned)pointScale;
- (unsigned)displayId;
- (CGRect)bounds;
- (NSString *)uniqueId;
- (NSString *)deviceName;
- (NSString *)name;
- (NSUInteger)width;
- (NSUInteger)height;
- (double)refreshRate;
@end
int main(void) {
    @autoreleasepool {
        Class display = objc_lookUpClass("CADisplay");
        Class context = objc_lookUpClass("UISDisplayContext");
        if (!display || !context) {
            fprintf(stderr, "missing class %s\n", display ? "UISDisplayContext" : "CADisplay");
            return 2;
        }
        NSArray *screens = [display displays];
        printf("CADisplay.displays count=%lu\n", (unsigned long)screens.count);
        fflush(stdout);
        id primary = [display mainDisplay];
        printf("CADisplay.mainDisplay present=%d\n", primary != nil);
        fflush(stdout);
        if (primary) {
            id snapshot = [primary immutableCopy];
            id mode = [snapshot currentMode];
            CGRect bounds = [snapshot bounds];
            printf("class %s shared=%d id=%u name=%s device=%s uuid=%s\n",
                   class_getName(object_getClass(primary)), screens.firstObject == primary,
                   [snapshot displayId], [[snapshot name] UTF8String], [[snapshot deviceName] UTF8String],
                   [[snapshot uniqueId] UTF8String]);
            printf("bounds %.0fx%.0f pointScale=%u mode %lux%lu scale=%lu Hz=%.0f modes=%lu selected=%d\n",
                   bounds.size.width, bounds.size.height, [snapshot pointScale], (unsigned long)[mode width],
                   (unsigned long)[mode height], (unsigned long)[mode preferredScale], [mode refreshRate],
                   (unsigned long)[[snapshot availableModes] count], [mode isEqual:[snapshot preferredMode]] &&
                   [[snapshot availableModes] containsObject:mode]);
        }
        printf("UISDisplayContext.defaultContext present=%d\n", [context defaultContext] != nil);
        return 0;
    }
}
#elif defined(PROBE_LAYER)
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
int main(void) {
#if defined(PRELOAD_COLORSYNC)
    // Diagnostic variant: ColorSync already loaded, as in a full UIKit app.
    if (!dlopen("/System/Library/PrivateFrameworks/ColorSync.framework/ColorSync", RTLD_NOW)) return 3;
#endif
    puts("rendering a red CALayer into an 8x8 RGBA bitmap");
    fflush(stdout);
    unsigned char pixels[8 * 8 * 4] = {0};
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    if (!space) return 1;
    CGContextRef ctx = CGBitmapContextCreate(pixels, 8, 8, 8, 32, space,
                                            kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    const CGFloat rgba[] = {1, 0, 0, 1};
    CGColorRef red = CGColorCreate(space, rgba);
    if (!ctx || !red) {
        printf("bitmap context %s, red color %s\n", ctx ? "created" : "null", red ? "created" : "null");
        if (ctx) CGContextRelease(ctx);
        if (red) CGColorRelease(red);
        CGColorSpaceRelease(space);
        return 2;
    }
    CALayer *layer = [CALayer layer];
    layer.bounds = CGRectMake(0, 0, 8, 8);
    layer.backgroundColor = red;
    [layer renderInContext:ctx];
    CGColorRelease(red);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    const unsigned char *center = pixels + (4 * 8 + 4) * 4;
    printf("center RGBA %u %u %u %u\n", center[0], center[1], center[2], center[3]);
    return !(center[0] == 255 && center[1] == 0 && center[2] == 0 && center[3] == 255);
}
#elif defined(PROBE_DLOPEN)
#include <dlfcn.h>
// Asks the real dyld to open one system library by path and prints dyld's
// own diagnostic, e.g. which paths it tried and why each failed.
int main(void) {
    const char *path = "/System/Library/PrivateFrameworks/ColorSync.framework/ColorSync";
    void *h = dlopen(path, RTLD_NOW);
    printf("dlopen %s -> %s\n", path, h ? "loaded" : dlerror());
    return h == NULL;
}
#elif defined(PROBE_METAL)
#import <Metal/Metal.h>
int main(void) {
    puts("querying MTLCreateSystemDefaultDevice");
    fflush(stdout);
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) { puts("no Metal device"); return 1; }
    printf("Metal device %s\n", device.name.UTF8String);
    return 0;
}
#endif
