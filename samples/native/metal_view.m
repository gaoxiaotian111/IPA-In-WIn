#import <UIKit/UIKit.h>
#import <MetalKit/MetalKit.h>
#include <stdio.h>
#include <stdlib.h>

// Exercise MetalKit's own display-link factory, not an explicit CADisplayLink.
@interface ProbeDelegate : UIResponder <UIApplicationDelegate, MTKViewDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) MTKView *view;
@property(nonatomic, strong) id<MTLCommandQueue> queue;
@property(nonatomic) NSUInteger frames;
@property(nonatomic) BOOL started;
@end
@implementation ProbeDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    self.view = [[MTKView alloc] initWithFrame:CGRectMake(0, 0, 160, 120)
                                     device:MTLCreateSystemDefaultDevice()];
    self.queue = [self.view.device newCommandQueue];
    self.view.delegate = self;
    self.view.preferredFramesPerSecond = 30;
    self.view.paused = NO;
    [vc.view addSubview:self.view];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    if (self.started) return;
    self.started = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        NSUInteger automatic = self.frames;
        if (automatic < 5) { fprintf(stderr,"MTKView automatic callbacks=%lu\n",(unsigned long)automatic); exit(1); }
        self.view.paused = YES;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC/2), dispatch_get_main_queue(), ^{
            if (self.frames != automatic) exit(2);
            [self.view draw];
            if (self.frames != automatic+1) exit(3);
            self.view.preferredFramesPerSecond = 15;
            self.view.paused = NO;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                NSUInteger resumed = self.frames-automatic-1;
                self.view.paused = YES;
                if (resumed < 3) exit(4);
                printf("MTKView automatic=%lu paused=0 manual=1 resumed=%lu\n",(unsigned long)automatic,(unsigned long)resumed);
                exit(0);
            });
        });
    });
}
- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size {}
- (void)drawInMTKView:(MTKView *)view {
    ++self.frames;
    id<MTLCommandBuffer> cmd = [self.queue commandBuffer];
    MTLRenderPassDescriptor *pass = view.currentRenderPassDescriptor;
    if (!pass) { fprintf(stderr, "MTKView missing render pass\n"); exit(5); }
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cmd presentDrawable:view.currentDrawable];
    [cmd commit];
}
@end
int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class));
    }
}
