#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

@interface FrameObserver : NSObject
@property NSUInteger count;
@property CFTimeInterval previous;
@property CFTimeInterval interval;
@property BOOL invalid;
@end

@implementation FrameObserver
- (void)frame:(CADisplayLink *)sender {
    CFTimeInterval now = sender.timestamp, next = sender.targetTimestamp;
    if (now <= self.previous || next <= now || sender.duration <= 0 || ![NSThread isMainThread])
        self.invalid = YES;
    self.previous = now;
    self.interval = next - now;
    ++self.count;
}
@end

// A callback forwarded by NSProxy must run with the destination as self.
// Check object identity before accessing any receiver ivars.
static __weak id expectedReceiver;
static __weak CADisplayLink *expectedLink;
static unsigned forwarded, mismatches;

@interface ForwardedObserver : NSObject
- (void)frame:(CADisplayLink *)sender;
@end
@implementation ForwardedObserver
- (void)frame:(CADisplayLink *)sender {
    if (self != expectedReceiver || sender != expectedLink) ++mismatches;
    else ++forwarded;
}
@end

@interface FrameProxy : NSProxy {
    __weak ForwardedObserver *_observer;
    BOOL _fast;
}
- (instancetype)initWithObserver:(ForwardedObserver *)observer fast:(BOOL)fast;
@end
@implementation FrameProxy
- (instancetype)initWithObserver:(ForwardedObserver *)observer fast:(BOOL)fast {
    _observer = observer;
    _fast = fast;
    return self;
}
- (id)forwardingTargetForSelector:(SEL)action { return _fast ? _observer : nil; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)action { return [_observer methodSignatureForSelector:action]; }
- (void)forwardInvocation:(NSInvocation *)invocation { [invocation invokeWithTarget:_observer]; }
@end

static void pump(NSString *mode, NSTimeInterval seconds) {
    // Keep modes without sources alive until the observation window ends.
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
    NSTimer *endTimer = [[NSTimer alloc] initWithFireDate:end interval:0 repeats:NO block:^(NSTimer *t) {}];
    [[NSRunLoop mainRunLoop] addTimer:endTimer forMode:mode];
    while (end.timeIntervalSinceNow > 0) [[NSRunLoop mainRunLoop] runMode:mode beforeDate:end];
    [endTimer invalidate];
}

static int verifyForwardedFrames(void) {
    __attribute__((objc_precise_lifetime)) ForwardedObserver *observer = [ForwardedObserver new];
    expectedReceiver = observer;
    for (unsigned i = 0; i < 2; ++i) {
        FrameProxy *proxy = [[FrameProxy alloc] initWithObserver:observer fast:i == 0];
        CADisplayLink *link = [CADisplayLink displayLinkWithTarget:proxy selector:@selector(frame:)];
        expectedLink = link;
        forwarded = mismatches = 0;
        [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSDefaultRunLoopMode];
        pump(NSDefaultRunLoopMode, 0.3);
        [link invalidate];
        printf("%s forwarding: %u frames with original receiver and sender, %u mismatches\n",
               i == 0 ? "fast" : "invocation", forwarded, mismatches);
        if (!forwarded || mismatches) return 6;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "forwarding")) return verifyForwardedFrames();
        FrameObserver *observer = [FrameObserver new];
        CADisplayLink *link = [CADisplayLink displayLinkWithTarget:observer selector:@selector(frame:)];
        link.preferredFramesPerSecond = 30;
        [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSDefaultRunLoopMode];
        NSString *mode = @"IPAFrameTestMode";
        [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:mode];
        pump(mode, 0.5);
        if (observer.count < 5 || observer.invalid || fabs(observer.interval - 1.0/30) > 0.001) return 1;
        link.paused = YES;
        NSUInteger before = observer.count;
        pump(mode, 0.1);
        if (observer.count != before) return 2;
        [link removeFromRunLoop:[NSRunLoop mainRunLoop] forMode:mode];
        link.preferredFramesPerSecond = 15;
        link.paused = NO;
        pump(mode, 0.1);
        if (observer.count != before) return 3;
        pump(NSDefaultRunLoopMode, 0.4);
        if (observer.count <= before || fabs(observer.interval - 1.0/15) > 0.001) return 4;
        [link invalidate];
        before = observer.count;
        pump(NSDefaultRunLoopMode, 0.1);
        if (observer.count != before || observer.invalid) return 5;
        printf("display-link callbacks=%lu; 30/15 Hz targets, pause, modes and invalidation verified\n",
               (unsigned long)observer.count);
        return 0;
    }
}
