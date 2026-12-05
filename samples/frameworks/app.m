#import <UIKit/UIKit.h>
@interface ProbeFramework : NSObject
+ (long long)compute:(long long)input;
@end

@interface DynamicDelegate : UIResponder <UIApplicationDelegate> {
    UIWindow *_window;
    UILabel *_result;
    Class _calculator;
    NSBundle *_bundle;
    long long _value;
}
@end
@implementation DynamicDelegate
- (void)updateResult {
    _result.text = [NSString stringWithFormat:@"3 x %lld + 17 = %lld", _value, [_calculator compute:_value]];
}
- (void)increase:(id)sender { _value += 1; [self updateResult]; }
- (void)reload:(id)sender { [_bundle load]; [self updateResult]; }
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    CGRect screen = [UIScreen mainScreen].bounds;
    _window = [[UIWindow alloc] initWithFrame:screen];
    _window.rootViewController = [UIViewController new];
    UIView *root = _window.rootViewController.view;
    root.backgroundColor = [UIColor colorWithRed:0.06 green:0.1 blue:0.2 alpha:1];
    NSString *path = [[[NSBundle mainBundle] bundlePath] stringByAppendingString:@"/Frameworks/ProbeFramework.framework"];
    _bundle = [NSBundle bundleWithPath:path];
    [_bundle load];
    _calculator = [_bundle principalClass];
    _value = 5;
    _result = [[UILabel alloc] initWithFrame:CGRectMake(20, 90, screen.size.width - 40, 90)];
    _result.textColor = [UIColor whiteColor];
    _result.textAlignment = NSTextAlignmentCenter;
    [root addSubview:_result];
    [self updateResult];
    UIButton *increase = [UIButton buttonWithType:UIButtonTypeSystem];
    increase.frame = CGRectMake(30, 230, 300, 55);
    [increase setTitle:@"+ 1" forState:UIControlStateNormal];
    [increase addTarget:self action:@selector(increase:) forControlEvents:UIControlEventTouchUpInside];
    [root addSubview:increase];
    UIButton *reload = [UIButton buttonWithType:UIButtonTypeSystem];
    reload.frame = CGRectMake(30, 310, 300, 55);
    [reload setTitle:@"Reload framework" forState:UIControlStateNormal];
    [reload addTarget:self action:@selector(reload:) forControlEvents:UIControlEventTouchUpInside];
    [root addSubview:reload];
    [_window makeKeyAndVisible];
    return YES;
}
@end
int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"DynamicDelegate"); }
}
