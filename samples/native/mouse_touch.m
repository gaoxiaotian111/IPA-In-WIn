#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

@interface TouchTarget : UIView
@end
@implementation TouchTarget {
    UITouch *_contact;
    BOOL _moved;
}
- (void)check:(UITouch *)touch event:(UIEvent *)event phase:(UITouchPhase)phase x:(CGFloat)x y:(CGFloat)y {
    CGPoint location = [touch locationInView:self];
    if (touch.phase != phase || touch.view != self || touch.window != self.window ||
        ![[event touchesForWindow:self.window] containsObject:touch] ||
        fabs(location.x-x) > 1 || fabs(location.y-y) > 1) {
        fprintf(stderr,"unexpected touch phase=%ld location=(%.2f,%.2f)\n",(long)touch.phase,location.x,location.y);
        exit(9);
    }
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    _contact = touches.anyObject;
    [self check:_contact event:event phase:UITouchPhaseBegan x:25 y:40];
    puts("mouse began"); fflush(stdout);
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *touch = touches.anyObject;
    if (touch != _contact) exit(10);
    [self check:touch event:event phase:UITouchPhaseMoved x:40 y:66];
    _moved = YES;
    puts("mouse moved"); fflush(stdout);
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *touch = touches.anyObject;
    if (!_moved || touch != _contact) exit(11);
    [self check:touch event:event phase:UITouchPhaseEnded x:40 y:66];
    self.backgroundColor = UIColor.greenColor;
    puts("mouse ended in target view"); fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{ exit(0); });
}
@end

@interface MouseDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation MouseDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    vc.view.backgroundColor = UIColor.blackColor;
    TouchTarget *target = [[TouchTarget alloc] initWithFrame:CGRectMake(20,60,120,120)];
    target.backgroundColor = UIColor.redColor;
    [vc.view addSubview:target];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    printf("mouse scene ready orientation=%ld\n", (long)self.window.windowScene.interfaceOrientation);
    fflush(stdout);
}
@end

int main(int argc,char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(MouseDelegate.class)); }
}
