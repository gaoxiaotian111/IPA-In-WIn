#import <UIKit/UIKit.h>
#include <stdio.h>

static UILabel *probeLabel;

static void showProbe(UIWindow *window) {
    if (!window || window.hidden || window.windowLevel != UIWindowLevelNormal) return;
    if (!probeLabel) {
        probeLabel = [[UILabel alloc] init];
        probeLabel.text = @"THEOS TEST · 已加载";
        probeLabel.font = [UIFont boldSystemFontOfSize:18];
        probeLabel.textAlignment = NSTextAlignmentCenter;
        probeLabel.backgroundColor = [UIColor colorWithRed:1 green:0.82 blue:0 alpha:1];
        probeLabel.textColor = UIColor.blackColor;
        probeLabel.userInteractionEnabled = NO;
        probeLabel.isAccessibilityElement = NO;
    }
    if (probeLabel.superview == window) return;
    CGFloat x = window.safeAreaInsets.left + 12;
    CGFloat y = window.safeAreaInsets.top + 12;
    probeLabel.frame = CGRectMake(x, y, 220, 38);
    [window addSubview:probeLabel];
    fprintf(stderr, "THEOS_VISIBLE_PROBE label_added x=%.0f y=%.0f w=220 h=38\n",
            (double)x, (double)y);
}

__attribute__((constructor)) static void installVisibleProbe(void) {
    fputs("THEOS_VISIBLE_PROBE constructor\n", stderr);
    @autoreleasepool {
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:UIWindowDidBecomeKeyNotification object:nil queue:nil
                        usingBlock:^(NSNotification *note) {
            UIWindow *window = note.object;
            dispatch_async(dispatch_get_main_queue(), ^{ showProbe(window); });
        }];
        [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
                        usingBlock:^(NSNotification *note) {
            dispatch_async(dispatch_get_main_queue(), ^{
                for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
                    if (![scene isKindOfClass:UIWindowScene.class]) continue;
                    for (UIWindow *window in ((UIWindowScene *)scene).windows) {
                        if (window.isKeyWindow) showProbe(window);
                    }
                }
            });
        }];
    }
}
