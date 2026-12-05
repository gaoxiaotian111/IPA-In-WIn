// A text field in a toolbar above a Metal view, as games use it to ask for a
// name: the keyboard is in a window of its own, in front of that of the App.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <stdlib.h>

@interface DrawableView : UIView
@end
@implementation DrawableView
+ (Class)layerClass { return CAMetalLayer.class; }
@end

@interface TextDelegate : UIResponder <UIApplicationDelegate, UITextFieldDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation TextDelegate {
    DrawableView *_metal;
    UITextField *_field;
    UIToolbar *_bar;
    UIWindow *_front;
#ifdef INPUT_STRESS
    unsigned _round;
    BOOL _awaitingHide;
    UIVisualEffectView *_effect;
#endif
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    _metal = [[DrawableView alloc] initWithFrame:vc.view.bounds];
    _metal.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [vc.view addSubview:_metal];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    for (NSString *name in @[UIKeyboardWillShowNotification, UIKeyboardDidShowNotification, UIKeyboardWillHideNotification, UIKeyboardDidHideNotification])
        [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) {
            const CGRect end = [note.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
            printf("%s %.0f,%.0f %.0fx%.0f\n", name.UTF8String, end.origin.x, end.origin.y, end.size.width, end.size.height);
            fflush(stdout);
#ifdef INPUT_STRESS
            if ([note.name isEqualToString:UIKeyboardDidHideNotification] && _awaitingHide) {
                _awaitingHide = NO;
                printf("input cycle %u complete\n", _round); fflush(stdout);
                if (_round < INPUT_STRESS) [self edit];
                else [self after:1.5 do:^{ puts("text input finished"); exit(0); }];
            }
#endif
        }];
    return YES;
}
- (void)draw {
    CAMetalLayer *layer = (id)_metal.layer;
    layer.device = MTLCreateSystemDefaultDevice();
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = CGSizeMake(390,844);
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    id<MTLCommandBuffer> cmd = [[layer.device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,1,1);
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    [cmd waitUntilCompleted];
}
- (void)after:(double)seconds do:(dispatch_block_t)block {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(seconds * NSEC_PER_SEC)),dispatch_get_main_queue(),block);
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    [self draw];
    [self windows];
}
- (void)edit {
    [self after:0.5 do:^{
#ifdef INPUT_STRESS
        ++_round;
#endif
        const CGFloat width = self.window.bounds.size.width;
        _bar = [[UIToolbar alloc] initWithFrame:CGRectMake(0,100,width,44)];
        _field = [[UITextField alloc] initWithFrame:CGRectMake(0,0,width - 120,30)];
        _field.delegate = self;
        _field.borderStyle = UITextBorderStyleRoundedRect;
        _field.autocorrectionType = UITextAutocorrectionTypeNo;
        _field.autocapitalizationType = UITextAutocapitalizationTypeNone;
#ifdef INPUT_STRESS
        // RenderBox renders this material while the system keyboard animates.
        _effect = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemMaterial]];
        _effect.frame = CGRectMake(20,160,width-40,110);
        UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(12,12,width-64,80)];
        label.text = @"Keyboard and material rendering";
        [_effect.contentView addSubview:label];
        [self.window.rootViewController.view addSubview:_effect];
        printf("input cycle %u opening\n", _round); fflush(stdout);
#endif
        _bar.items = @[[[UIBarButtonItem alloc] initWithCustomView:_field],
                       [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(done)]];
        [self.window.rootViewController.view addSubview:_bar];
        printf("first responder %d\n", [_field becomeFirstResponder]); fflush(stdout);
        [self after:2 do:^{
            printf("text field ready, key window %d, editing %d\n", self.window.isKeyWindow, _field.isFirstResponder); fflush(stdout); }];
    }];
}
- (BOOL)textField:(UITextField *)field shouldChangeCharactersInRange:(NSRange)range replacementString:(NSString *)text {
    printf("change %lu+%lu \"%s\"\n", (unsigned long)range.location, (unsigned long)range.length, text.UTF8String); fflush(stdout);
    return YES;
}
- (BOOL)textFieldShouldReturn:(UITextField *)field { [self done]; return NO; }
- (void)done {
    printf("text \"%s\"\n", _field.text.UTF8String); fflush(stdout);
#ifdef INPUT_STRESS
    if (![_field.text isEqualToString:@"hi"]) exit(71);
    _awaitingHide = YES;
#endif
    [_field resignFirstResponder];
    [_bar removeFromSuperview];
#ifdef INPUT_STRESS
    [_effect removeFromSuperview];
    return; // The next round starts only after UIKeyboardDidHideNotification.
#else
    [self after:1.5 do:^{ puts("text input finished"); exit(0); }];
#endif
}
// A window in front of the one with the drawable, half over a third.
- (void)windows {
    [self after:0.5 do:^{
        _front = [[UIWindow alloc] initWithFrame:CGRectMake(40,60,80,80)];
        _front.windowScene = self.window.windowScene;
        _front.windowLevel = UIWindowLevelAlert;
        _front.rootViewController = [UIViewController new];
        _front.rootViewController.view.backgroundColor = [UIColor colorWithRed:1 green:0 blue:0 alpha:0.5];
        UIWindow *behind = [[UIWindow alloc] initWithFrame:CGRectMake(80,60,80,80)]; // later, but at the level of the App
        behind.windowScene = self.window.windowScene;
        behind.backgroundColor = UIColor.greenColor;
        behind.hidden = NO;
        _front.hidden = NO;
        [self after:1 do:^{
            behind.hidden = YES;
            _front.hidden = YES;
            puts("two windows in front of a Metal drawable shown and hidden"); fflush(stdout);
            [self edit];
        }];
    }];
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(TextDelegate.class)); }
}
