// A game-like background that keeps presenting from its own thread, as a render
// thread does. A menu library is inserted by the test and works above it.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <stdio.h>

@interface GameView : UIView
@end
@implementation GameView
+ (Class)layerClass { return CAMetalLayer.class; }
@end

@interface MenuHostDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation MenuHostDelegate {
    GameView *_game;
    CADisplayLink *_link;
    double _last;
    double _longest;
    unsigned _ticks;
    double _report;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    _game = [[GameView alloc] initWithFrame:self.window.bounds];
    _game.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [controller.view addSubview:_game];
    [self.window makeKeyAndVisible];
    CAMetalLayer *layer = (id)_game.layer;
    layer.device = MTLCreateSystemDefaultDevice();
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.contentsScale = 1; layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(self.window.bounds.size.width,self.window.bounds.size.height);
    [NSThread detachNewThreadWithBlock:^{ [self render:layer]; }];
    _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    _link.preferredFramesPerSecond = 120;
    [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    printf("menu host %.0fx%.0f\n",self.window.bounds.size.width,self.window.bounds.size.height); fflush(stdout);
    return YES;
}
// How regularly the main thread gets to work, which is where a menu draws.
- (void)tick:(CADisplayLink *)link {
    double now = CACurrentMediaTime();
    if (_last) _longest = MAX(_longest,now-_last);
    _last = now; ++_ticks;
    if (!_report) _report = now;
    if (now - _report >= 1) {
        printf("main %u Hz longest %.1f ms\n",_ticks,1000*_longest); fflush(stdout);
        _ticks = 0; _longest = 0; _report = now;
    }
}
- (void)render:(CAMetalLayer *)layer {
    id<MTLCommandQueue> queue = [layer.device newCommandQueue];
    // A checkerboard that moves, so that a blur and a stale background both show.
    const NSUInteger width = layer.drawableSize.width, height = layer.drawableSize.height, cell = 24, wide = width + 2 * cell;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:layer.pixelFormat width:wide height:height mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> board = [layer.device newTextureWithDescriptor:d];
    NSMutableData *data = [NSMutableData dataWithLength:4 * wide * height];
    uint32_t *pixels = data.mutableBytes;
    for (NSUInteger y = 0; y < height; ++y)
        for (NSUInteger x = 0; x < wide; ++x) pixels[y * wide + x] = (x / cell + y / cell) % 2 ? 0xffffcc33 : 0xff193399;
    [board replaceRegion:MTLRegionMake2D(0,0,wide,height) mipmapLevel:0 withBytes:pixels bytesPerRow:4*wide];
    double begin = CACurrentMediaTime(), next = begin;
    for (;;) @autoreleasepool {
        id<CAMetalDrawable> drawable = layer.nextDrawable;
        if (!drawable) continue;
        const NSUInteger shift = (NSUInteger)((CACurrentMediaTime() - begin) * 60) % (2 * cell);
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLBlitCommandEncoder> copy = [cmd blitCommandEncoder];
        [copy copyFromTexture:board sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(shift,0,0)
                   sourceSize:MTLSizeMake(width,height,1) toTexture:drawable.texture destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0,0,0)];
        [copy endEncoding];
[cmd presentDrawable:drawable]; [cmd commit];
        next += 1.0/60;
        double now = CACurrentMediaTime();
        if (next > now) [NSThread sleepForTimeInterval:next-now]; else next = now;
    }
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(MenuHostDelegate.class)); }
}
