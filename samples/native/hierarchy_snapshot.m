// Verify the last displayed UIView and the pending model over a Metal drawable.
#import <UIKit/UIKit.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

@interface SnapshotMetalView : UIView
@end
@implementation SnapshotMetalView
+ (Class)layerClass { return CAMetalLayer.class; }
@end

static BOOL captureMatches(UIView *panel, BOOL updates) {
    uint8_t rgba[96 * 48 * 4] = {0};
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(rgba,96,48,8,96*4,space,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (!context) return NO;
    CGContextTranslateCTM(context,0,48);
    CGContextScaleCTM(context,1,-1);
    UIGraphicsPushContext(context);
    BOOL complete = [panel drawViewHierarchyInRect:CGRectMake(8,4,60,40) afterScreenUpdates:updates];
    UIGraphicsPopContext();
    CGContextRelease(context);
    const uint8_t *row = rgba + 22*96*4;
    const uint8_t *background = row + 12*4, *metal = row + 60*4;
    printf("snapshot updates=%d complete=%d outside-alpha=%u background=%u,%u,%u,%u metal=%u,%u,%u,%u\n",
           updates,complete,row[1*4+3],background[0],background[1],background[2],background[3],
           metal[0],metal[1],metal[2],metal[3]);
    return complete && row[1*4+3]==0 && background[0]==(updates ? 0 : 255) &&
           background[1]==0 && background[2]==(updates ? 255 : 0) && background[3]==255 &&
           metal[0]==0 && metal[1]==255 && metal[2]==0 && metal[3]==255;
}

@interface SnapshotDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation SnapshotDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    UIView *panel = [[UIView alloc] initWithFrame:CGRectMake(22,12,60,40)];
    panel.backgroundColor = UIColor.redColor;
    [controller.view addSubview:panel];
    SnapshotMetalView *child = [[SnapshotMetalView alloc] initWithFrame:CGRectMake(24,0,36,40)];
    [panel addSubview:child];
    CAMetalLayer *metal = (id)child.layer;
    metal.device = MTLCreateSystemDefaultDevice();
    metal.drawableSize = CGSizeMake(36,40);
    id<CAMetalDrawable> drawable = metal.nextDrawable;
    id<MTLCommandBuffer> command = [[metal.device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,1,0,1);
    [[command renderCommandEncoderWithDescriptor:pass] endEncoding];
    [command presentDrawable:drawable];
    [command commit];
    [command waitUntilCompleted];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        panel.backgroundColor = UIColor.blueColor;
        BOOL displayed = captureMatches(panel,NO);
        BOOL updated = captureMatches(panel,YES);
        [CATransaction commit];
        exit(displayed && updated ? 0 : 3);
    });
    return YES;
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(SnapshotDelegate.class)); }
}
