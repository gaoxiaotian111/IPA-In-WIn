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

static void drawColor(DrawableView *view, CGSize size, MTLClearColor color) {
    CAMetalLayer *layer = (id)view.layer;
    layer.device = MTLCreateSystemDefaultDevice();
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = size;
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    id<MTLCommandBuffer> cmd = [[layer.device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = color;
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    dispatch_semaphore_t presented = dispatch_semaphore_create(0);
    [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
        if (shown != drawable || shown.presentedTime <= 0 || shown.presentedTime > CACurrentMediaTime()) abort();
        dispatch_semaphore_signal(presented);
    }];
    [cmd presentDrawable:drawable];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (dispatch_semaphore_wait(presented,dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC))) abort();
}

static void drawPattern(DrawableView *view) {
    CAMetalLayer *layer = (id)view.layer;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(4,4);
    // BGRA: red/green above white/yellow; asymmetric to catch image inversion.
    uint32_t pixels[16];
    for (unsigned y=0; y<4; ++y) for (unsigned x=0; x<4; ++x)
        pixels[y*4+x] = y<2 ? (x<2 ? 0xffff0000 : 0xff00ff00) : (x<2 ? 0xffffffff : 0xffffff00);
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:layer.pixelFormat
                                                                                 width:4 height:4 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    id<MTLTexture> source = [layer.device newTextureWithDescriptor:desc];
    [source replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:pixels bytesPerRow:16];
    id<MTLCommandBuffer> cmd = [[layer.device newCommandQueue] commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
              sourceSize:MTLSizeMake(4,4,1) toTexture:drawable.texture destinationSlice:0 destinationLevel:0
       destinationOrigin:MTLOriginMake(0,0,0)];
    [blit endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    [cmd waitUntilCompleted];
}

@interface OverlayDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation OverlayDelegate {
    DrawableView *_metal;
    UIView *_cover;
    UIWindow *_front;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    vc.view.backgroundColor = UIColor.greenColor;
    _metal = [[DrawableView alloc] initWithFrame:vc.view.bounds];
    _metal.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [vc.view addSubview:_metal];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    drawColor(_metal, CGSizeMake(195,422), MTLClearColorMake(0,0,1,1));

    // The base stays paused through both UIKit commits. A half-alpha panel
    // clips its oversized child, then entirely exposes the blue base again.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
        _cover = [[UIView alloc] initWithFrame:CGRectMake(40,60,80,80)];
        _cover.clipsToBounds = YES;
        UIView *tint = [[UIView alloc] initWithFrame:CGRectMake(-10,-10,100,100)];
        tint.backgroundColor = [UIColor colorWithRed:1 green:0 blue:0 alpha:0.5];
        [_cover addSubview:tint];
        [_metal.superview addSubview:_cover];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{
            [_cover removeFromSuperview];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{
                [self testMetalOverlay];
            });
        });
    });
}
- (void)testMetalOverlay {
    _cover = [[UIView alloc] initWithFrame:CGRectMake(40,60,80,80)];
    _cover.clipsToBounds = YES;
    DrawableView *upper = [[DrawableView alloc] initWithFrame:CGRectMake(-10,-10,100,100)];
    upper.opaque = NO;
    [_cover addSubview:upper];
    // Ordinary UIKit content can extend beyond an unclipped, empty parent.
    UIView *container = [[UIView alloc] initWithFrame:CGRectMake(50,50,0,0)];
    UIView *badge = [[UIView alloc] initWithFrame:CGRectMake(0,0,12,12)];
    badge.backgroundColor = UIColor.whiteColor;
    [container addSubview:badge];
    [upper addSubview:container];
    [_metal.superview addSubview:_cover];
    drawColor(upper, CGSizeMake(64,64), MTLClearColorMake(0,0.5,0,0.5));
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
        drawColor(_metal, CGSizeMake(195,422), MTLClearColorMake(1,0,0,1));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
            _front = [[UIWindow alloc] initWithFrame:self.window.bounds];
            _front.windowLevel = UIWindowLevelAlert;
            _front.backgroundColor = UIColor.clearColor;
            [_front addSubview:_cover];
            _front.hidden = NO;
            drawColor(upper, CGSizeMake(64,64), MTLClearColorMake(0,0,0.5,0.5));
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                _cover.alpha = 0.5;
                drawPattern(upper);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                    _front.hidden = YES;
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                        [self testFullFrameOverlay];
                    });
                });
            });
        });
    });
}
- (void)testFullFrameOverlay {
    UIView *background = [[UIView alloc] initWithFrame:_metal.bounds];
    background.backgroundColor = [UIColor colorWithRed:0 green:1 blue:0 alpha:0.5];
    [_metal.superview addSubview:background];
    DrawableView *upper = [[DrawableView alloc] initWithFrame:_metal.bounds];
    upper.opaque = NO;
    [_metal.superview addSubview:upper];
    drawColor(upper,CGSizeMake(195,422),MTLClearColorMake(0,0,0.5,0.5));
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
        // Reuse the background; only the drawable changes.
        drawColor(upper,CGSizeMake(195,422),MTLClearColorMake(0.5,0.5,0.5,0.5));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
            // Changing ordinary content must invalidate its cached bitmap.
            background.backgroundColor = [UIColor colorWithRed:0 green:0 blue:1 alpha:0.5];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                // Ordinary foreground stays above the GPU planes.
                UIView *front = [[UIView alloc] initWithFrame:_metal.bounds];
                front.backgroundColor = UIColor.yellowColor;
                [_metal.superview addSubview:front];
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                    [front removeFromSuperview];
                    [upper removeFromSuperview];
                    [background removeFromSuperview];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                        [self testNestedPlanes];
                    });
                });
            });
        });
    });
}
- (void)testNestedPlanes {
    DrawableView *parent = [[DrawableView alloc] initWithFrame:_metal.bounds];
    parent.opaque = NO;
    [_metal.superview addSubview:parent];
    drawColor(parent,CGSizeMake(195,422),MTLClearColorMake(0,0,0.5,0.5));
    UIView *middle = [[UIView alloc] initWithFrame:CGRectMake(20,30,160,160)];
    middle.backgroundColor = [UIColor colorWithRed:0 green:1 blue:0 alpha:0.5];
    [parent addSubview:middle];
    DrawableView *child = [[DrawableView alloc] initWithFrame:CGRectMake(40,60,80,80)];
    child.opaque = NO;
    [parent addSubview:child];
    drawColor(child,CGSizeMake(40,40),MTLClearColorMake(0.5,0.5,0,0.5));
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
        drawColor(child,CGSizeMake(40,40),MTLClearColorMake(0,0.5,0.5,0.5));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
            middle.backgroundColor = [UIColor colorWithRed:1 green:0 blue:0 alpha:0.5];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                child.hidden = YES;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                    [parent removeFromSuperview];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/2),dispatch_get_main_queue(),^{
                        puts("completed sibling and foreground window Metal presentations"); exit(0);
                    });
                });
            });
        });
    });
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(OverlayDelegate.class)); }
}
