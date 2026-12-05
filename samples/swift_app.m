#import <UIKit/UIKit.h>
#include <stdint.h>

extern int64_t ProbeSwiftArithmetic(int64_t a, int64_t b);

@interface SwiftProbeDelegate : UIResponder <UIApplicationDelegate> {
    UIWindow *_window;
    UILabel *_result;
    long long _value;
}
@end

@implementation SwiftProbeDelegate
- (void)updateResult {
    long long answer = ProbeSwiftArithmetic(_value, 7);
    _result.text = [NSString stringWithFormat:@"Swift: 3 × %lld + 7 = %lld", _value, answer];
}
- (void)increase:(id)sender { _value += 1; [self updateResult]; }
- (void)decrease:(id)sender { _value -= 1; [self updateResult]; }
- (void)reset:(id)sender { _value = 0; [self updateResult]; }

- (void)addButton:(NSString *)title y:(CGFloat)y action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    button.frame = CGRectMake(28, y, 334, 50);
    button.backgroundColor = [UIColor colorWithRed:0.15 green:0.24 blue:0.45 alpha:1];
    [button setTitle:title forState:UIControlStateNormal];
    [button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [_window.rootViewController.view addSubview:button];
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    _window = [[UIWindow alloc] initWithFrame:CGRectMake(0, 0, 390, 700)];
    _window.rootViewController = [UIViewController new];
    _window.rootViewController.view.backgroundColor =
        [UIColor colorWithRed:0.09 green:0.14 blue:0.23 alpha:1];

    UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(28, 45, 334, 46)];
    title.text = @"iPhone ARM64 Swift";
    title.font = [UIFont boldSystemFontOfSize:25];
    title.textColor = [UIColor whiteColor];
    title.textAlignment = NSTextAlignmentCenter;
    [_window.rootViewController.view addSubview:title];

    UILabel *caption = [[UILabel alloc] initWithFrame:CGRectMake(28, 106, 334, 48)];
    caption.text = @"Swift machine code · Objective-C UI";
    caption.font = [UIFont systemFontOfSize:14];
    caption.textColor = [UIColor whiteColor];
    caption.textAlignment = NSTextAlignmentCenter;
    [_window.rootViewController.view addSubview:caption];

    _result = [[UILabel alloc] initWithFrame:CGRectMake(20, 190, 350, 80)];
    _result.font = [UIFont boldSystemFontOfSize:24];
    _result.textColor = [UIColor whiteColor];
    _result.textAlignment = NSTextAlignmentCenter;
    [_window.rootViewController.view addSubview:_result];
    [self updateResult];
    [self addButton:@"+ 1" y:320 action:@selector(increase:)];
    [self addButton:@"− 1" y:390 action:@selector(decrease:)];
    [self addButton:@"Reset" y:460 action:@selector(reset:)];
    [_window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"SwiftProbeDelegate");
    }
}
