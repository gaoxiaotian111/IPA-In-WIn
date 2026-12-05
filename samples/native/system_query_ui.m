// Exercise the original MobileGestalt library on UIKit's main queue.
// The test bundle supplies query.txt; this sample contains no device answer.
#import <UIKit/UIKit.h>
#include <stdio.h>
extern CFTypeRef MGCopyAnswer(CFStringRef question);

static void load_symbol(void) {
    puts("UIKit system image starting");
    fflush(stdout);
    UIImage *symbol = [UIImage systemImageNamed:@"plus"];
    if (!symbol) exit(3);
    printf("UIKit system image returned: %.0fx%.0f\n", symbol.size.width, symbol.size.height);
    fflush(stdout);
}

@interface SystemQueryDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation SystemQueryDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.whiteColor;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    static BOOL started;
    if (started) return;
    started = YES;
    dispatch_async(dispatch_get_main_queue(), ^{
        NSString *path = [NSBundle.mainBundle pathForResource:@"query" ofType:@"txt"];
        NSString *question = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:NULL];
        question = [question stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!question.length) exit(64);
#ifdef IMAGE_FIRST
        load_symbol();
#endif
        printf("UIKit main-queue query: %s\n", question.UTF8String);
        fflush(stdout);
        CFTypeRef answer = MGCopyAnswer((__bridge CFStringRef)question);
        if (!answer) exit(2);
        CFShow(answer);
        CFRelease(answer);
        puts("UIKit main-queue query returned");
        fflush(stdout);
#ifndef IMAGE_FIRST
        load_symbol();
#endif
        exit(0);
    });
}
@end
int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(SystemQueryDelegate.class));
    }
}
