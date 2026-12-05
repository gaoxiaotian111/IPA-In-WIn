#import <UIKit/UIKit.h>
#import <objc/message.h>

// Negative compatibility probes. A real NSObject must reject UIView methods;
// this entry deliberately sends one after checking its declared capabilities.
id ProbeUIKitInvalidReceiver(void) {
    id object = [NSObject new];
    ((void (*)(id, SEL, NSString *))objc_msgSend)(object, @selector(setText:), @"not a label");
    return object;
}

id ProbeUIKitStateTitles(void) {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setTitle:@"Normal title" forState:UIControlStateNormal];
    [button setTitle:@"Disabled title" forState:UIControlStateDisabled];
    [button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [button setTitleColor:[UIColor blackColor] forState:UIControlStateDisabled];
    return button;
}

void ProbeUIKitSwitchState(UIButton *button, unsigned int action) {
    if (action == 0) button.enabled = NO;
    if (action == 1) button.enabled = YES;
    if (action == 2) {
        [button setTitle:nil forState:UIControlStateDisabled];
        [button setTitleColor:nil forState:UIControlStateDisabled];
        button.enabled = NO;
    }
}

NSString *ProbeUIKitCurrentTitle(UIButton *button) { return button.currentTitle; }

@interface ProbeGuestLabel : UILabel
- (long long)magic;
@end
@implementation ProbeGuestLabel
- (long long)magic { return 7; }
@end

id ProbeUIKitInheritedView(void) {
    ProbeGuestLabel *label = [[ProbeGuestLabel alloc] initWithFrame:CGRectMake(1, 2, 100, 50)];
    label.text = @"Guest subclass";
    label.alpha = 0.5;
    label.textColor = [UIColor whiteColor];
    return label;
}

void ProbeUIKitUnsupportedState(void) {
    [[UIButton buttonWithType:UIButtonTypeSystem] setTitle:@"Highlighted" forState:UIControlStateHighlighted];
}

void ProbeUIKitInvalidWindow(void) {
    ((void (*)(id, SEL))objc_msgSend)([NSObject new], @selector(makeKeyAndVisible));
}

void ProbeUIKitInvalidFont(void) {
    [UILabel new].font = (UIFont *)[NSObject new];
}

long long ProbeUIKitResponds(unsigned int index) {
    switch (index) {
    case 0: return [NSString respondsToSelector:@selector(length)];
    case 1: return [NSString instancesRespondToSelector:@selector(length)];
    case 2: return [[NSString new] respondsToSelector:@selector(stringWithFormat:)];
    case 3: return [NSString respondsToSelector:@selector(stringWithFormat:)];
    case 4: return [UILabel instancesRespondToSelector:@selector(setText:)];
    case 5: return [[UILabel new] respondsToSelector:@selector(setText:)];
    case 6: return [UILabel respondsToSelector:@selector(setText:)];
    case 7: return [[NSObject new] respondsToSelector:@selector(setText:)];
    case 8: return [ProbeGuestLabel instancesRespondToSelector:@selector(setText:)];
    case 9: return [ProbeGuestLabel instancesRespondToSelector:@selector(magic)];
    case 10: return [ProbeGuestLabel respondsToSelector:@selector(magic)];
    case 11: return [NSArray respondsToSelector:@selector(count)];
    case 12: return [NSObject respondsToSelector:@selector(init)];
    case 13: return [NSObject respondsToSelector:@selector(alloc)];
    case 14: return [[NSObject new] respondsToSelector:@selector(alloc)];
    default: return -1;
    }
}
