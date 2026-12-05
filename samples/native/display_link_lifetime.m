// CADisplayLink ownership: registration keeps the link alive, invalidation may
// be repeated, and all owned objects must be released when the link is gone.
// Observe the original objects through zeroing weak references; do not replace
// their classes or methods, or inspect QuartzCore's private storage.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <string.h>

enum { LastOwner, Repeated, Reentrant, RemoveLast, CaseCount };
static const char *caseNames[] = {"last-owner", "repeated", "reentrant", "remove-last"};
static const char lifetimeKey;
static __weak CADisplayLink *observedLinks[CaseCount];
static __weak id observedTargets[CaseCount];
static struct Counts {
    unsigned callbacks, targetDeallocs, tokenDeallocs, outerReturns;
    unsigned reentryEntered, reentryReturned, reentryDuringOuter;
    unsigned reentryUnavailable;
    BOOL outerActive;
} counts[CaseCount];

@interface LinkLifetimeToken : NSObject {
@public
    unsigned slot;
}
@end
@implementation LinkLifetimeToken
- (void)dealloc { ++counts[slot].tokenDeallocs; }
@end

@interface LifetimeTarget : NSObject {
@public
    unsigned slot;
    BOOL reenter;
}
@end
@implementation LifetimeTarget
- (void)frame:(CADisplayLink *)sender { ++counts[slot].callbacks; }
- (void)dealloc {
    struct Counts *c = &counts[slot];
    ++c->targetDeallocs;
    if (reenter) {
        // Do not send to a link whose own deallocation has already begun.
        // Some QuartzCore paths keep the target until link destruction. That
        // case cannot exercise a valid reentry and is reported as unavailable.
        __attribute__((objc_precise_lifetime)) CADisplayLink *liveLink = observedLinks[slot];
        if (!liveLink) { ++c->reentryUnavailable; return; }
        ++c->reentryEntered;
        if (c->outerActive) ++c->reentryDuringOuter;
        [liveLink invalidate];
        ++c->reentryReturned;
    }
}
@end

static CADisplayLink *makeRegisteredLink(unsigned slot, BOOL reenter) {
    LifetimeTarget *target = [LifetimeTarget new];
    target->slot = slot;
    target->reenter = reenter;
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:target selector:@selector(frame:)];
    observedLinks[slot] = link;
    observedTargets[slot] = target;
    LinkLifetimeToken *token = [LinkLifetimeToken new];
    token->slot = slot;
    objc_setAssociatedObject(link, &lifetimeKey, token, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSDefaultRunLoopMode];
    return link;
}

static void pump(NSTimeInterval seconds) {
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
    NSTimer *endTimer = [[NSTimer alloc] initWithFireDate:end interval:0 repeats:NO block:^(NSTimer *timer) {}];
    [NSRunLoop.mainRunLoop addTimer:endTimer forMode:NSDefaultRunLoopMode];
    while (end.timeIntervalSinceNow > 0)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:end];
    [endTimer invalidate];
}

// All temporary strong references produced by the weak loads end here, and
// their autoreleases drain before a later last-owner send. Keep this out of
// line so the diagnostic cannot accidentally extend the receiver's lifetime.
static __attribute__((noinline)) unsigned checkpoint(unsigned slot, const char *phase) {
    unsigned alive;
    @autoreleasepool {
        BOOL linkAlive = observedLinks[slot] != nil;
        BOOL targetAlive = observedTargets[slot] != nil;
        struct Counts *c = &counts[slot];
        alive = (linkAlive ? 1 : 0) | (targetAlive ? 2 : 0);
        printf("%s/%s: weak-link=%d weak-target=%d target-dealloc=%u token-dealloc=%u "
               "reentry=%u/%u during-outer=%u unavailable=%u\n", caseNames[slot], phase,
               linkAlive, targetAlive, c->targetDeallocs, c->tokenDeallocs,
               c->reentryEntered, c->reentryReturned, c->reentryDuringOuter, c->reentryUnavailable);
        fflush(stdout);
    }
    return alive;
}

static BOOL report(unsigned slot, unsigned expectedReturns, BOOL active, BOOL stopped,
                   BOOL held, BOOL targetReleasedOnInvalidate) {
    struct Counts *c = &counts[slot];
    BOOL reentryOk = c->reentryEntered == c->reentryReturned &&
        c->reentryDuringOuter <= c->reentryEntered;
    if (slot == Reentrant)
        reentryOk = reentryOk && c->reentryEntered + c->reentryUnavailable == 1;
    else
        reentryOk = reentryOk && c->reentryEntered == 0 && c->reentryUnavailable == 0;
    unsigned alive = checkpoint(slot, "after-drop");
    BOOL ok = active && stopped && held && alive == 0 && reentryOk &&
        c->outerReturns == expectedReturns && c->targetDeallocs == 1 && c->tokenDeallocs == 1 &&
        (slot == Reentrant || c->reentryDuringOuter == 0) &&
        (slot != RemoveLast || targetReleasedOnInvalidate);
    printf("%s: returns=%u target-dealloc=%u token-dealloc=%u reentry=%u/%u during-outer=%u "
           "unavailable=%u active=%d stopped=%d held=%d target-on-stop=%d weak-clear=%d %s\n",
           caseNames[slot], c->outerReturns, c->targetDeallocs, c->tokenDeallocs,
           c->reentryEntered, c->reentryReturned, c->reentryDuringOuter, c->reentryUnavailable,
           active, stopped, held, targetReleasedOnInvalidate, alive == 0, ok ? "PASS" : "FAIL");
    fflush(stdout);
    return ok;
}

static BOOL lastOwner(void) {
    struct Counts *c = &counts[LastOwner];
    __unsafe_unretained CADisplayLink *unowned = nil;
    @autoreleasepool {
        CADisplayLink *owned = makeRegisteredLink(LastOwner, NO);
        unowned = owned;
    }
    // Drain creation and callback temporaries before the unsafe send. The
    // checkpoint drains its own temporary weak loads before returning.
    @autoreleasepool { pump(0.25); }
    BOOL held = checkpoint(LastOwner, "before-invalidate") == 3;
    unsigned before = c->callbacks;
    if (held) {
        @autoreleasepool {
            [unowned invalidate];
            ++c->outerReturns;
        }
    }
    BOOL cleaned = checkpoint(LastOwner, "after-invalidate") == 0;
    @autoreleasepool { pump(0.10); }
    return report(LastOwner, 1, before > 0, c->callbacks == before, held, cleaned);
}

static BOOL repeated(void) {
    struct Counts *c = &counts[Repeated];
    BOOL active, stopped, held, cleaned;
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) CADisplayLink *link;
        @autoreleasepool { link = makeRegisteredLink(Repeated, NO); }
        @autoreleasepool { pump(0.25); }
        unsigned before = c->callbacks;
        active = before > 0 && c->targetDeallocs == 0;
        held = checkpoint(Repeated, "before-invalidate") == 3;
        @autoreleasepool {
            [link invalidate];
            ++c->outerReturns;
        }
        // Observe target cleanup timing separately from the explicit owner's
        // lifetime. The native implementation may defer target destruction.
        unsigned afterFirst = checkpoint(Repeated, "after-first-invalidate");
        held = held && (afterFirst & 1) != 0;
        cleaned = (afterFirst & 2) == 0 && c->targetDeallocs == 1;
        @autoreleasepool {
            [link invalidate];
            ++c->outerReturns;
            [link invalidate];
            ++c->outerReturns;
            pump(0.10);
        }
        stopped = c->callbacks == before;
        unsigned beforeDrop = checkpoint(Repeated, "before-drop");
        held = held && (beforeDrop & 1) != 0;
        cleaned = cleaned && (beforeDrop & 2) == 0 && c->targetDeallocs == 1;
    }
    return report(Repeated, 3, active, stopped, held, cleaned);
}

static BOOL reentrant(void) {
    struct Counts *c = &counts[Reentrant];
    BOOL active, stopped, held, cleaned;
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) CADisplayLink *link;
        @autoreleasepool { link = makeRegisteredLink(Reentrant, YES); }
        @autoreleasepool { pump(0.25); }
        unsigned before = c->callbacks;
        active = before > 0 && c->targetDeallocs == 0;
        held = checkpoint(Reentrant, "before-invalidate") == 3;
        @autoreleasepool {
            c->outerActive = YES;
            [link invalidate];
            ++c->outerReturns;
            c->outerActive = NO;
        }
        unsigned afterInvalidate = checkpoint(Reentrant, "after-invalidate");
        held = held && (afterInvalidate & 1) != 0;
        cleaned = (afterInvalidate & 2) == 0 && c->targetDeallocs == 1;
        @autoreleasepool { pump(0.10); }
        stopped = c->callbacks == before;
        held = held && (checkpoint(Reentrant, "before-drop") & 1) != 0;
    }
    return report(Reentrant, 1, active, stopped, held, cleaned);
}

static BOOL removeLast(void) {
    struct Counts *c = &counts[RemoveLast];
    __unsafe_unretained CADisplayLink *unowned = nil;
    @autoreleasepool {
        CADisplayLink *owned = makeRegisteredLink(RemoveLast, NO);
        unowned = owned;
    }
    @autoreleasepool { pump(0.25); }
    BOOL held = checkpoint(RemoveLast, "before-remove") == 3;
    unsigned before = c->callbacks;
    if (held) {
        @autoreleasepool {
            // The single registered mode owns the link. Removing it must be
            // safe even when it drops the receiver's final retained owner.
            [unowned removeFromRunLoop:NSRunLoop.mainRunLoop forMode:NSDefaultRunLoopMode];
            ++c->outerReturns;
        }
    }
    BOOL cleaned = checkpoint(RemoveLast, "after-remove") == 0;
    @autoreleasepool { pump(0.10); }
    return report(RemoveLast, 1, before > 0, c->callbacks == before, held, cleaned);
}

int main(int argc, char **argv) {
    BOOL (*cases[])(void) = {lastOwner, repeated, reentrant, removeLast};
    int selected = -1;
    if (argc > 2) return 64;
    if (argc == 2) {
        for (unsigned i = 0; i < CaseCount; ++i)
            if (!strcmp(argv[1], caseNames[i])) selected = (int)i;
        if (selected < 0) {
            fprintf(stderr, "usage: display_link_lifetime [last-owner|repeated|reentrant|remove-last]\n");
            return 64;
        }
    }
    @autoreleasepool {
        for (unsigned i = 0; i < CaseCount; ++i) {
            if (selected >= 0 && (unsigned)selected != i) continue;
            printf("display-link lifetime: %s begin\n", caseNames[i]);
            fflush(stdout);
            if (!cases[i]()) return (int)i + 1;
        }
    }
    puts("display-link lifetime: all selected cases passed");
    return 0;
}
