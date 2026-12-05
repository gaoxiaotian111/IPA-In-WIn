#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stddef.h>
#include "display_config.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
static void missing(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
    __builtin_trap();
}

// QuartzCore 21D61, CALocalDisplay update block descriptor at 0x1de8fd218.
// CA::Display::Display::update (0x1894a04f0..0x1894a0638) initializes version
// 2, calls the block, then reads these fields. The mode words come from real
// CADisplayMode's internalRepresentation, not a host encoding.
typedef struct {
    uint32_t version, seed, connectionSeed;
    CFStringRef uuid, string1, string2;
    const uint64_t *modes;
    uint64_t count, current, preferred;
    void (*releaseModes)(const uint64_t *);
    double timing[3];
    uint32_t extra[2];
    bool flag;
} LocalDisplayInfo;
_Static_assert(offsetof(LocalDisplayInfo, modes) == 40 && offsetof(LocalDisplayInfo, flag) == 112, "21D61 ABI");

@interface NSObject (IPADisplay21D61)
+ (id)displayWithDisplayId:(unsigned)identifier name:(NSString *)name deviceName:(NSString *)deviceName
                    update:(BOOL (^)(id, LocalDisplayInfo *))update timings:(id)timings;
+ (id)displayModeWithWidth:(NSUInteger)width height:(NSUInteger)height refreshRate:(double)refreshRate;
- (uint64_t)internalRepresentation;
- (id)immutableCopy;
- (id)_display;
@end

static IPADisplayConfig config;
static id primary;
static NSArray *connected;
static uint64_t modeWord;
static IMP originalPointScale, originalPreferredScale;

static void ensurePrimary(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        ipa_bridge(1, (uintptr_t)&config, sizeof(config), 0);
        Class modeClass = objc_getClass("CADisplayMode");
        id mode = [modeClass displayModeWithWidth:config.width_points * config.scale
                                           height:config.height_points * config.scale refreshRate:config.refresh_hz];
        if (!mode) missing("+[CADisplayMode displayModeWithWidth:height:refreshRate:]");
        modeWord = [mode internalRepresentation];
        NSString *uuid = [NSString stringWithUTF8String:config.unique_id];
        NSString *deviceName = [NSString stringWithUTF8String:config.device_name];
        Class local = objc_getClass("CALocalDisplay");
        // query_displays compares name to "LCD" at 0x1894a0168 for the primary output.
        NSString *name = [NSString stringWithUTF8String:config.name];
        id display = [local displayWithDisplayId:config.display_id name:name deviceName:deviceName
            update:^BOOL(id sender, LocalDisplayInfo *info) {
                if (info->version != 2) missing("CALocalDisplayInfo.version");
                info->seed = info->connectionSeed = config.configuration_seed;
                // The update path releases the previous UUID and adopts the new
                // reference at 0x1894a13cc..0x1894a13dc.
                info->uuid = (CFStringRef)CFBridgingRetain(uuid);
                info->modes = &modeWord;
                info->count = 1;
                info->current = info->preferred = modeWord;
                return YES;
            } timings:nil];
        if (!display) missing("+[CALocalDisplay displayWithDisplayId:name:deviceName:update:timings:]");
        primary = [display immutableCopy];
        if (object_getClass(primary) != objc_getClass("CADisplay")) missing("-[CADisplay immutableCopy]");
        connected = @[primary];
    });
}

static id mainDisplay(id self, SEL cmd) { ensurePrimary(); return primary; }
static id displays(id self, SEL cmd) { ensurePrimary(); return connected; }

static NSUInteger pointScale(id self, SEL cmd) {
    if (self == primary) return config.scale;
    return ((NSUInteger (*)(id, SEL))originalPointScale)(self, cmd);
}

static NSUInteger preferredScale(id self, SEL cmd) {
    // -[CADisplayMode _display] returns the owning display (21D61 0x189502b80).
    if (primary && [self _display] == primary) return config.scale;
    return ((NSUInteger (*)(id, SEL))originalPreferredScale)(self, cmd);
}

static IMP replace(Method method, IMP impl, const char *name) {
    if (!method) missing(name);
    return method_setImplementation(method, impl);
}

void ipa_install_display(void) {
    Class display = objc_getClass("CADisplay");
    if (!display) missing("CADisplay");
    replace(class_getClassMethod(display, sel_registerName("mainDisplay")), (IMP)mainDisplay, "+[CADisplay mainDisplay]");
    replace(class_getClassMethod(display, sel_registerName("displays")), (IMP)displays, "+[CADisplay displays]");
    originalPointScale = replace(class_getInstanceMethod(display, sel_registerName("pointScale")),
                                 (IMP)pointScale, "-[CADisplay pointScale]");
    originalPreferredScale = replace(class_getInstanceMethod(objc_getClass("CADisplayMode"), sel_registerName("preferredScale")),
                                     (IMP)preferredScale, "-[CADisplayMode preferredScale]");
}
