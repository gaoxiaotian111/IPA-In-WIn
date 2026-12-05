// Scene acceptance sample: a plain UIKit App launched by the scene host.
// Prints the launch callbacks UIKit delivers once the host creates its scene,
// then renders its own window with the real QuartzCore renderInContext: and
// reports pixel counts before exiting.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

@interface SceneAppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

static void report_window(UIWindow* window) {
    const CGSize size = window.bounds.size;
    const size_t w = (size_t)size.width, h = (size_t)size.height;
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, w * 4, space,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (!ctx) {
        printf("bitmap context failed\n");
        exit(3);
    }
    CGContextTranslateCTM(ctx, 0, h);
    CGContextScaleCTM(ctx, 1, -1);
    [window.layer renderInContext:ctx];
    const uint8_t* p = CGBitmapContextGetData(ctx);
    size_t red = 0, white = 0;
    for (size_t i = 0; i < w * h; i++, p += 4) {
        if (p[0] > 200 && p[1] < 60 && p[2] < 60) red++;
        if (p[0] > 200 && p[1] > 200 && p[2] > 200) white++;
    }
    CGContextRelease(ctx);
    printf("window rendered %zux%zu red=%zu white=%zu\n", w, h, red, white);
}

@implementation SceneAppDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    UIScreen* screen = UIScreen.mainScreen;
    printf("didFinishLaunching screen=%gx%g scale=%g\n", screen.bounds.size.width, screen.bounds.size.height, screen.scale);
    self.window = [[UIWindow alloc] initWithFrame:screen.bounds];
    UIViewController* root = [UIViewController new];
    root.view.backgroundColor = UIColor.redColor;
    UILabel* label = [[UILabel alloc] initWithFrame:CGRectMake(20, 100, 200, 60)];
    label.text = @"弓箭手";
    label.font = [UIFont boldSystemFontOfSize:40];
    label.textColor = UIColor.whiteColor;
    [root.view addSubview:label];
    self.window.rootViewController = root;
    [self.window makeKeyAndVisible];
    UIWindowScene* scene = self.window.windowScene;
    printf("window scene=%s session=%s\n", scene ? "yes" : "no",
           scene.session.persistentIdentifier.UTF8String ?: "-");
    fflush(stdout);
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication*)application {
    printf("didBecomeActive state=%ld\n", (long)application.applicationState);
    report_window(self.window);
    fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        self.window.rootViewController.view.backgroundColor = UIColor.greenColor;
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 900 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        exit(0);
    });
}
@end

static void report_exception(NSException* exception) {
    fprintf(stderr, "[sceneapp] uncaught %s: %s\n%s\n", exception.name.UTF8String, exception.reason.UTF8String,
            [exception.callStackSymbols componentsJoinedByString:@"\n"].UTF8String);
    fflush(stderr);
}

int main(int argc, char** argv) {
    @autoreleasepool {
        NSSetUncaughtExceptionHandler(report_exception);
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([SceneAppDelegate class]));
    }
}
