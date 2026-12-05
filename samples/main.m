#import <UIKit/UIKit.h>

#ifndef DEMO_KIND
#define DEMO_KIND 1
#endif

// This function is executed as iPhone ARM64 machine code by the Windows host.
__attribute__((used, visibility("default")))
long long ProbeArithmetic(long long a, long long b) {
    return (long long)((unsigned long long)a * 3ULL + (unsigned long long)b);
}

// Volatile prevents replacing the workload with a compile-time shortcut.
__attribute__((used, noinline, visibility("default")))
unsigned long long ProbeLoop(unsigned long long count, unsigned long long seed) {
    volatile unsigned long long state = seed;
    for (unsigned long long index = 0; index < count; index++) {
        state = state * 1664525ULL + 1013904223ULL;
    }
    return state;
}

@interface ProbeDelegate : UIResponder <UIApplicationDelegate> {
    UIWindow *_window;
    UILabel *_result;
    long long _value;
}
@end

@implementation ProbeDelegate

- (void)addButton:(NSString *)title y:(CGFloat)y action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    button.frame = CGRectMake(28, y, 334, 50);
    button.backgroundColor = [UIColor colorWithRed:0.15 green:0.24 blue:0.45 alpha:1];
    [button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [button setTitle:title forState:UIControlStateNormal];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [_window.rootViewController.view addSubview:button];
}

- (void)updateResult {
#if DEMO_KIND == 3
    long long answer = ProbeArithmetic(_value, 7);
    _result.text = [NSString stringWithFormat:@"3 × %lld + 7 = %lld", _value, answer];
#else
    _result.text = [NSString stringWithFormat:@"%lld", _value];
#endif
}

- (void)increase:(id)sender {
    _value += 1;
    [self updateResult];
}

- (void)decrease:(id)sender {
    _value -= 1;
    [self updateResult];
}

- (void)reset:(id)sender {
    _value = 0;
    [self updateResult];
}

- (void)changeColor:(id)sender {
    _value += 1;
    long long color = _value % 3;
    if (color == 1) {
        _window.rootViewController.view.backgroundColor =
            [UIColor colorWithRed:0.16 green:0.30 blue:0.25 alpha:1];
        _result.text = @"Green";
    } else if (color == 2) {
        _window.rootViewController.view.backgroundColor =
            [UIColor colorWithRed:0.28 green:0.19 blue:0.35 alpha:1];
        _result.text = @"Purple";
    } else {
        _window.rootViewController.view.backgroundColor =
            [UIColor colorWithRed:0.09 green:0.14 blue:0.23 alpha:1];
        _result.text = @"Blue";
    }
}

- (BOOL)application:(UIApplication *)application
        didFinishLaunchingWithOptions:(NSDictionary *)options {
    _window = [[UIWindow alloc] initWithFrame:CGRectMake(0, 0, 390, 700)];
    UIViewController *controller = [UIViewController new];
    _window.rootViewController = controller;
    controller.view.backgroundColor =
        [UIColor colorWithRed:0.09 green:0.14 blue:0.23 alpha:1];

    UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(28, 45, 334, 46)];
    title.textColor = [UIColor whiteColor];
    title.font = [UIFont boldSystemFontOfSize:27];
    title.textAlignment = NSTextAlignmentCenter;
#if DEMO_KIND == 1
    title.text = @"ARM64 Counter";
#elif DEMO_KIND == 2
    title.text = @"ARM64 Colors";
#else
    title.text = @"ARM64 Arithmetic";
#endif
    [controller.view addSubview:title];

    UILabel *caption = [[UILabel alloc] initWithFrame:CGRectMake(28, 105, 334, 30)];
    caption.text = @"iPhone app running on Windows";
    caption.textColor = [UIColor colorWithRed:0.65 green:0.72 blue:0.84 alpha:1];
    caption.textAlignment = NSTextAlignmentCenter;
    caption.font = [UIFont systemFontOfSize:14];
    [controller.view addSubview:caption];

    _result = [[UILabel alloc] initWithFrame:CGRectMake(20, 174, 350, 90)];
    _result.textColor = [UIColor whiteColor];
    _result.font = [UIFont boldSystemFontOfSize:DEMO_KIND == 3 ? 26 : 40];
    _result.textAlignment = NSTextAlignmentCenter;
    [controller.view addSubview:_result];

#if DEMO_KIND == 2
    _result.text = @"Blue";
    [self addButton:@"Change color" y:310 action:@selector(changeColor:)];
#else
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    _value = [defaults integerForKey:@"value"];
    [self updateResult];
    [self addButton:@"+ 1" y:310 action:@selector(increase:)];
    [self addButton:@"− 1" y:378 action:@selector(decrease:)];
    [self addButton:@"Reset" y:446 action:@selector(reset:)];
    [self addButton:@"Save value" y:514 action:@selector(saveValue:)];
#endif
    [_window makeKeyAndVisible];
    return YES;
}

- (void)saveValue:(id)sender {
    [[NSUserDefaults standardUserDefaults] setInteger:_value forKey:@"value"];
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"ProbeDelegate");
    }
}
