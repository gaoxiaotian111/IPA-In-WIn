#import <UIKit/UIKit.h>

@interface RenderDelegate : UIResponder <UIApplicationDelegate> {
    UIWindow *_window;
    UIView *_panel;
    UIView *_marker;
    UIView *_moving;
    UILabel *_status;
    long long _clicks;
    BOOL _changed;
}
@end

@implementation RenderDelegate
- (UIView *)box:(CGRect)frame color:(UIColor *)color parent:(UIView *)parent {
    UIView *view = [[UIView alloc] initWithFrame:frame];
    view.backgroundColor = color;
    [parent addSubview:view];
    return view;
}

- (UIButton *)button:(NSString *)text frame:(CGRect)frame parent:(UIView *)parent action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    button.frame = frame;
    button.backgroundColor = [UIColor colorWithRed:0.2 green:0.3 blue:0.5 alpha:1];
    [button setTitle:text forState:UIControlStateNormal];
    [button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [parent addSubview:button];
    return button;
}

- (void)tap:(id)sender {
    _clicks += 1;
    _status.text = [NSString stringWithFormat:@"Clicks: %lld", _clicks];
}

- (void)change:(id)sender {
    _changed = !_changed;
    _panel.clipsToBounds = !_changed;
    _marker.hidden = !_changed;
    CGPoint center = _moving.center;
    _moving.center = CGPointMake(_changed ? 155 : 55, center.y);
}

- (void)toggleInput:(id)sender {
    _panel.userInteractionEnabled = !_panel.userInteractionEnabled;
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    CGRect screen = [UIScreen mainScreen].bounds;
    // Exercise floating-point returns from both CGRect and CGFloat APIs.
    CGFloat density = [UIScreen mainScreen].scale;
    CGRect native = [UIScreen mainScreen].nativeBounds;
    _window = [[UIWindow alloc] initWithFrame:screen];
    UIViewController *controller = [UIViewController new];
    controller.view.frame = screen;
    _window.rootViewController = controller;
    UIView *root = controller.view;
    root.backgroundColor = [UIColor colorWithRed:16.0/255 green:32.0/255 blue:48.0/255 alpha:1];

    UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(20, 15, screen.size.width - 40, 45)];
    title.textColor = [UIColor whiteColor];
    title.font = [UIFont boldSystemFontOfSize:18];
    title.textAlignment = NSTextAlignmentCenter;
    title.text = [NSString stringWithFormat:@"%lld x %lld @%lld / %lld", (long long)screen.size.width,
                  (long long)screen.size.height, (long long)density, (long long)native.size.width];
    [root addSubview:title];

    _panel = [self box:CGRectMake(20, 80, 220, 130) color:[UIColor blackColor] parent:root];
    CGRect bounds = _panel.bounds;
    bounds.origin = CGPointMake(10, 5);
    _panel.bounds = bounds;
    _panel.clipsToBounds = YES;
    [self box:CGRectMake(10, 5, 90, 60) color:[UIColor colorWithRed:1 green:0 blue:0 alpha:1] parent:_panel];
    [self box:CGRectMake(180, 95, 80, 80) color:[UIColor colorWithRed:0 green:0 blue:1 alpha:1] parent:_panel];
    [self button:@"Tap nested" frame:CGRectMake(20, 75, 150, 40) parent:_panel action:@selector(tap:)];

    UIView *group = [self box:CGRectMake(screen.size.width - 120, 80, 100, 120)
                        color:[UIColor colorWithRed:1 green:0 blue:0 alpha:1] parent:root];
    group.alpha = 0.5;
    [self box:CGRectMake(20, 20, 60, 60) color:[UIColor colorWithRed:0 green:0 blue:1 alpha:1] parent:group];

    _marker = [self box:CGRectMake(20, 235, 80, 35)
                  color:[UIColor colorWithRed:1 green:1 blue:0 alpha:1] parent:root];
    _marker.hidden = YES;
    UILabel *text = [[UILabel alloc] initWithFrame:CGRectMake(20, 285, 250, 100)];
    text.text = @"UIKit multiline\n中文与 English\nthird line";
    text.numberOfLines = 0;
    text.lineBreakMode = NSLineBreakByWordWrapping;
    text.textColor = [UIColor whiteColor];
    text.font = [UIFont systemFontOfSize:18];
    [root addSubview:text];
    _moving = [self box:CGRectMake(20, 410, 70, 45)
                  color:[UIColor colorWithRed:0 green:1 blue:0 alpha:1] parent:root];
    _status = [[UILabel alloc] initWithFrame:CGRectMake(20, 470, 250, 40)];
    _status.text = @"Clicks: 0";
    _status.textColor = [UIColor whiteColor];
    [root addSubview:_status];
    [self button:@"Toggle input" frame:CGRectMake(20, screen.size.height - 125, screen.size.width - 40, 40)
          parent:root action:@selector(toggleInput:)];
    [self button:@"Change layout" frame:CGRectMake(20, screen.size.height - 70, screen.size.width - 40, 45)
          parent:root action:@selector(change:)];
    [_window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"RenderDelegate"); }
}
