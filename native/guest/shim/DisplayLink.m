// Public CADisplayLink.h: one run loop, multiple modes, retained while
// registered. The virtual screen's refresh clock is phased to Mach time.
// Keep QuartzCore's original link object, frame-rate preferences and target
// validation. Supply the refresh source normally registered by CARenderServer.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include "display_config.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
static const char stateKey;
static BOOL unlockFrameRate; // the user's setting: run at the screen's rate whatever rate the app asks for
static double screenRefresh;

// Minimum presentation intervals follow the same setting.
CFTimeInterval ipa_frame_duration(CFTimeInterval requested) {
    return unlockFrameRate && screenRefresh > 0 ? fmin(requested, 1.0 / screenRefresh) : requested;
}
static IMP createLink;
static IMP createDisplayLink;

@interface IPALinkState : NSObject
@property(nonatomic, strong) id target;
@property(nonatomic) SEL action;
@property(nonatomic, strong) NSRunLoop *loop;
@property(nonatomic, strong) NSMutableSet<NSString *> *modes;
@property(nonatomic, strong) NSTimer *timer;
@property(nonatomic, strong) CADisplayLink *registeredLink;
@property(nonatomic) double refresh, timestamp, next;
@property(nonatomic) BOOL paused, invalidated;
@end
@implementation IPALinkState
@end

@interface IPAVirtualDisplayLink : CADisplayLink
@end

@implementation IPAVirtualDisplayLink
- (IPALinkState *)ipaState { return objc_getAssociatedObject(self, &stateKey); }
- (void)ipaArm:(IPALinkState *)state {
    __attribute__((objc_precise_lifetime)) CADisplayLink *keepAlive = self;
    [state.timer invalidate];
    state.timer = nil;
    if (state.invalidated || !state.target || state.paused || !state.modes.count) return;
    double requested = 0;
    if ([self respondsToSelector:@selector(preferredFrameRateRange)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        CAFrameRateRange range = super.preferredFrameRateRange;
#pragma clang diagnostic pop
        requested = range.preferred > 0 ? range.preferred : range.maximum;
    }
    if (requested <= 0) requested = super.preferredFramesPerSecond;
    if (requested <= 0) requested = state.refresh;
    if (unlockFrameRate) requested = state.refresh;
    double stride = fmax(1, round(state.refresh / requested));
    double interval = stride / state.refresh;
    double now = CACurrentMediaTime();
    double first = (floor(now / interval) + 1) * interval;
    NSTimer *timer = [NSTimer timerWithTimeInterval:interval repeats:YES block:^(NSTimer *fired) {
        id target;
        SEL action;
        @synchronized (state) {
            if (state.invalidated || state.timer != fired || state.paused) return;
            double now = CACurrentMediaTime();
            double time = unlockFrameRate ? now : floor(now / interval) * interval;
            if (time <= state.timestamp) return;
            state.timestamp = time;
            state.next = time + interval;
            target = state.target;
            action = state.action;
        }
        // CADisplayLink.h delivers a selector to its target. Objective-C
        // dispatch also resolves a proxy's actual receiver for the message.
        ((void (*)(id, SEL, CADisplayLink *))objc_msgSend)(target, action, self);
        // Like an adaptive refresh screen: a frame that took longer than one
        // refresh is followed at once, without waiting for the next tick.
        if (unlockFrameRate) @synchronized (state) {
            if (state.timer == fired) fired.fireDate = [NSDate dateWithTimeIntervalSinceNow:
                fmax(0, state.timestamp + interval - CACurrentMediaTime())];
        }
    }];
    timer.fireDate = [NSDate dateWithTimeIntervalSinceNow:fmax(0, first - now)];
    state.timer = timer;
    for (NSString *mode in state.modes) [state.loop addTimer:timer forMode:mode];
}
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
    IPALinkState *s = self.ipaState;
    @synchronized (s) {
        if (s.invalidated || !s.target || !runloop || !mode || [s.modes containsObject:mode]) return;
        if (s.loop && runloop != s.loop)
            [NSException raise:NSInvalidArgumentException format:@"CADisplayLink already has a run loop"];
        s.loop = runloop;
        s.registeredLink = self;
        [s.modes addObject:mode];
        if (s.timer) [runloop addTimer:s.timer forMode:mode];
        else [self ipaArm:s];
    }
}
- (void)removeFromRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
    // CADisplayLink.h: removing the last mode releases the registration's
    // reference. ARC's precise lifetime keeps the receiver alive to return.
    __attribute__((objc_precise_lifetime)) CADisplayLink *keepAlive = self;
    IPALinkState *s = self.ipaState;
    @synchronized (s) {
        if (runloop != s.loop || ![s.modes containsObject:mode]) return;
        [s.modes removeObject:mode];
        [self ipaArm:s];
        if (!s.modes.count) { s.loop = nil; s.registeredLink = nil; }
    }
}
- (void)invalidate {
    // The timer block and registeredLink may hold the last references. An
    // ordinary strong local can be released early by ARC; precise lifetime
    // keeps QuartzCore's original object alive through its own cleanup.
    __attribute__((objc_precise_lifetime)) CADisplayLink *keepAlive = self;
    __attribute__((objc_precise_lifetime)) id retiredTarget;
    IPALinkState *s = self.ipaState;
    @synchronized (s) {
        if (s.invalidated) return;
        s.invalidated = YES;
        retiredTarget = s.target;
        s.target = nil;
        [s.timer invalidate];
        s.timer = nil;
        s.loop = nil;
        [s.modes removeAllObjects];
        s.registeredLink = nil;
    }
    // Retain the original system cleanup, outside the state lock. The target
    // remains alive through it; its eventual deallocation can safely reenter.
    [super invalidate];
}
- (CFTimeInterval)timestamp { IPALinkState *s=self.ipaState; @synchronized (s) { return s.timestamp; } }
- (CFTimeInterval)targetTimestamp { IPALinkState *s=self.ipaState; @synchronized (s) { return s.next; } }
- (CFTimeInterval)duration { return 1.0 / self.ipaState.refresh; }
- (BOOL)isPaused { IPALinkState *s=self.ipaState; @synchronized (s) { return s.paused; } }
- (void)setPaused:(BOOL)paused {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { if (s.paused != paused) { s.paused = paused; [self ipaArm:s]; } }
}
- (void)setPreferredFramesPerSecond:(NSInteger)value {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { [super setPreferredFramesPerSecond:value]; [self ipaArm:s]; }
}
- (void)setPreferredFrameRateRange:(CAFrameRateRange)value {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { [super setPreferredFrameRateRange:value]; [self ipaArm:s]; }
}
- (void)setFrameInterval:(NSInteger)value {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { [super setFrameInterval:value]; [self ipaArm:s]; }
}
@end

static CADisplayLink *prepareLink(CADisplayLink *link, id target, SEL action) {
    if (!link) return nil;
    // The public factory may call the display-specific factory internally.
    if (object_getClass(link) == IPAVirtualDisplayLink.class) return link;
    if (object_getClass(link) != CADisplayLink.class ||
        class_getInstanceSize(IPAVirtualDisplayLink.class) != class_getInstanceSize(CADisplayLink.class)) {
        ipa_bridge(2, (uintptr_t)"CADisplayLink concrete class layout", 0, 0);
        return nil;
    }
    IPADisplayConfig config = {};
    ipa_bridge(1, (uintptr_t)&config, sizeof config, 0);
    IPALinkState *state = [IPALinkState new];
    state.target = target;
    state.action = action;
    state.refresh = config.refresh_hz;
    state.modes = [NSMutableSet set];
    objc_setAssociatedObject(link, &stateKey, state, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    object_setClass(link, IPAVirtualDisplayLink.class);
    return link;
}

static CADisplayLink *virtualLink(id cls, SEL cmd, id target, SEL action) {
    return prepareLink(((id (*)(id, SEL, id, SEL))createLink)(cls, cmd, target, action), target, action);
}

// 21D61 +[CADisplayLink displayLinkWithDisplay:target:selector:] at
// 0x1894c95d8, Objective-C encoding @40@0:8@16@24:32. MTKView calls this
// factory directly, so both entry points must attach the refresh source.
static CADisplayLink *virtualDisplayLink(id cls, SEL cmd, id display, id target, SEL action) {
    return prepareLink(((id (*)(id, SEL, id, id, SEL))createDisplayLink)(cls, cmd, display, target, action),
                       target, action);
}

void ipa_install_display_link(void) {
    IPADisplayConfig config = {};
    ipa_bridge(1, (uintptr_t)&config, sizeof config, 0);
    unlockFrameRate = config.unlock_frame_rate != 0;
    screenRefresh = config.refresh_hz;
    Method factory = class_getClassMethod(CADisplayLink.class, @selector(displayLinkWithTarget:selector:));
    if (!factory) { ipa_bridge(2, (uintptr_t)"+[CADisplayLink displayLinkWithTarget:selector:]", 0, 0); return; }
    createLink = method_setImplementation(factory, (IMP)virtualLink);
    Method displayFactory = class_getClassMethod(CADisplayLink.class,
        sel_registerName("displayLinkWithDisplay:target:selector:"));
    if (displayFactory) createDisplayLink = method_setImplementation(displayFactory, (IMP)virtualDisplayLink);
}
