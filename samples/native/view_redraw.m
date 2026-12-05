// A view that is drawn again many times a second: Core Animation reuses its
// backing stores and asks the render side which ones it has released.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned drawn;
@interface BusyView : UIView
@end
@implementation BusyView
- (void)drawRect:(CGRect)rect {
    ++drawn;
    [[UIColor colorWithHue:(drawn % 100) / 100.0 saturation:1 brightness:1 alpha:1] setFill];
    UIRectFill(rect);
    [[NSString stringWithFormat:@"%u", drawn] drawAtPoint:CGPointMake(5,5) withAttributes:@{NSFontAttributeName: [UIFont systemFontOfSize:30]}];
}
@end

@interface RedrawDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation RedrawDelegate {
    BusyView *_large, *_small;
    unsigned _ticks;
    double _start, _last, _longest;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    _large = [[BusyView alloc] initWithFrame:CGRectMake(0,100,300,200)];
    _small = [[BusyView alloc] initWithFrame:CGRectMake(20,400,60,60)];
    _small.opaque = NO;
    [self.window.rootViewController.view addSubview:_large];
    [self.window.rootViewController.view addSubview:_small];
    [self.window makeKeyAndVisible];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return YES;
}
- (void)tick:(CADisplayLink *)link {
    const double now = CACurrentMediaTime();
    if (_last) _longest = fmax(_longest, now - _last); else _start = now;
    _last = now;
    for (int i = 0; i < 4; ++i) { // several commits in a frame
        [_large setNeedsDisplayInRect:CGRectMake(i * 10,0,100,100)];
        [_small setNeedsDisplay];
        [CATransaction flush];
    }
    if (++_ticks < 200) return;
    fprintf(stderr, "redraw: %.2f s, longest frame %.0f ms\n", now - _start, _longest * 1000);
    printf("%u draws, %s\n", drawn, _longest < 0.5 ? "no long wait" : "a long wait");
    exit(0);
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(RedrawDelegate.class)); }
}
