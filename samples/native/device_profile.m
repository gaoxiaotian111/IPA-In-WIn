#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <stdio.h>
#include <string.h>
extern CFTypeRef MGCopyAnswer(CFStringRef key);
static int report_profile(void) {
    @autoreleasepool {
        char machine[64], board[64];
        size_t length = sizeof machine;
        if (sysctlbyname("hw.machine", machine, &length, NULL, 0)) return 1;
        length = sizeof board;
        if (sysctlbyname("hw.model", board, &length, NULL, 0)) return 2;
        char value[64];
        int mib[] = {CTL_HW, HW_MACHINE};
        length = sizeof value;
        if (sysctl(mib, 2, value, &length, NULL, 0) || strcmp(value, machine)) return 3;
        mib[1] = HW_MODEL;
        length = sizeof value;
        if (sysctl(mib, 2, value, &length, NULL, 0) || strcmp(value, board)) return 4;
        struct utsname kernel;
        if (uname(&kernel) || strcmp(kernel.machine, machine)) return 5;
        printf("uname and sysctl MIB agree with hw.machine=%s hw.model=%s\n", machine, board);
        uint32_t cpuFamily;
        length = sizeof cpuFamily;
        if (sysctlbyname("hw.cpufamily", &cpuFamily, &length, NULL, 0) || length != sizeof cpuFamily) return 6;
        id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
        if (!gpu) return 7;
        printf("hardware cpufamily=%08x Apple8=%d Apple9=%d Apple10=%d rateMap=%d\n",
               cpuFamily, [gpu supportsFamily:MTLGPUFamilyApple8], [gpu supportsFamily:(MTLGPUFamily)1009],
               [gpu supportsFamily:(MTLGPUFamily)1010], [gpu supportsRasterizationRateMapWithLayerCount:1]);
        UIDevice *device = UIDevice.currentDevice;
        UIScreen *screen = UIScreen.mainScreen;
        CGRect bounds = screen.bounds, native = screen.nativeBounds;
        CFStringRef product = MGCopyAnswer(CFSTR("ProductType"));
        CFStringRef kind = MGCopyAnswer(CFSTR("DeviceClass"));
        printf("profile machine=%s board=%s model=%s idiom=%ld traits=%ld MG=%s/%s screen=%.0fx%.0f pixels=%.0fx%.0f scale=%.0f\n",
               machine, board, device.model.UTF8String, (long)device.userInterfaceIdiom,
               (long)screen.traitCollection.userInterfaceIdiom,
               [(__bridge NSString *)product UTF8String], [(__bridge NSString *)kind UTF8String],
               bounds.size.width, bounds.size.height, native.size.width, native.size.height, screen.scale);
        if (product) CFRelease(product);
        if (kind) CFRelease(kind);
        return 0;
    }
}

@interface ProfileDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProfileDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    dispatch_async(dispatch_get_main_queue(), ^{
        UIWindow *window = self.window;
        UIView *view = window.rootViewController.view;
        [window layoutIfNeeded];
        CGSize w = window.bounds.size, v = view.bounds.size;
        UITraitCollection *traits = view.traitCollection;
        printf("layout window=%.0fx%.0f root=%.0fx%.0f idiom=%ld horizontal=%ld vertical=%ld orientation=%ld key=%d\n",
               w.width, w.height, v.width, v.height, (long)traits.userInterfaceIdiom,
               (long)traits.horizontalSizeClass, (long)traits.verticalSizeClass,
               (long)window.windowScene.interfaceOrientation, window.isKeyWindow);
        int status = report_profile();
        fflush(stdout);
        exit(status);
    });
}
@end
int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProfileDelegate.class));
    }
}