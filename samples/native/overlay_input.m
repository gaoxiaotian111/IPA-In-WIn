#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#include <stdio.h>

@interface Stripes : UIView
@property(nonatomic) BOOL changed;
@end
@implementation Stripes
- (void)drawRect:(CGRect)rect {
    [UIColor.blackColor setFill]; UIRectFill(rect);
    [(_changed ? UIColor.redColor : UIColor.whiteColor) setFill];
    for (int x=0; x<CGRectGetMaxX(rect); x+=8) UIRectFill(CGRectMake(x,0,4,self.bounds.size.height));
}
@end

@interface MovingControl : UIView
@property(nonatomic,copy) dispatch_block_t open;
@end
@implementation MovingControl {
    CGPoint _start, _initial;
    BOOL _dragged;
    NSUInteger _moves;
    double _last, _longest;
    double _inputDelay;
#ifdef BUSY_INPUT
    BOOL _testedLoad;
    CGFloat _furthest;
    double _loadStart, _steadyGap;
#endif
}
- (void)touchesBegan:(NSSet *)touches withEvent:(UIEvent *)event {
    _start = [touches.anyObject locationInView:self.superview];
    _initial = self.center; _dragged = NO; _moves = 0; _longest = _inputDelay = 0; _last = CACurrentMediaTime();
#ifdef BUSY_INPUT
    _furthest = _start.x;
    if (!_testedLoad) {
        _testedLoad = YES;
        _loadStart = _last;
        puts("drag began before main thread load"); fflush(stdout);
        [NSThread sleepForTimeInterval:0.25];
    }
#endif
}
- (void)touchesMoved:(NSSet *)touches withEvent:(UIEvent *)event {
    CGPoint p = [touches.anyObject locationInView:self.superview];
#ifdef BUSY_INPUT
    for (UITouch *sample in [event coalescedTouchesForTouch:touches.anyObject])
        _furthest = MAX(_furthest,[sample locationInView:self.superview].x);
    _furthest = MAX(_furthest,p.x);
#endif
    self.center = CGPointMake(_initial.x+p.x-_start.x,_initial.y+p.y-_start.y);
    double now = CACurrentMediaTime();
#ifdef BUSY_INPUT
    if (_last > _loadStart + 0.5) _steadyGap = MAX(_steadyGap,now-_last);
#endif
    _longest = MAX(_longest,now-_last); _last=now;
    _inputDelay = MAX(_inputDelay,now-[touches.anyObject timestamp]);
    ++_moves; _dragged = YES;
}
- (void)touchesEnded:(NSSet *)touches withEvent:(UIEvent *)event {
#ifdef BUSY_INPUT
    if (_dragged) printf("drag furthest=%.1f steady_max_ms=%.1f\n",_furthest,1000*_steadyGap);
#endif
    if (_dragged) printf("drag moves=%lu max_ms=%.1f delay_ms=%.1f center=%.1f,%.1f\n",(unsigned long)_moves,1000*_longest,1000*_inputDelay,self.center.x,self.center.y);
    else self.open();
    fflush(stdout);
}
@end

@interface BaseDrawable : UIView
@end
@implementation BaseDrawable
+ (Class)layerClass { return CAMetalLayer.class; }
@end

// A small Metal control receives the contact itself, as a drawn menu does.
@interface PanelControl : MTKView
@property(nonatomic,copy) dispatch_block_t activated;
#ifdef BUSY_INPUT
- (void)consumePendingInput;
#endif
@end
@implementation PanelControl {
    UITouch *_pressed;
#ifdef BUSY_INPUT
    NSMutableArray<NSNumber *> *_phases;
    BOOL _isDown;
#endif
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    _pressed = touches.anyObject;
    CGPoint p = [_pressed locationInView:self];
    if (_pressed.view != self || _pressed.phase != UITouchPhaseBegan || fabs(p.x-20)>1 || fabs(p.y-12)>1) exit(12);
#ifdef BUSY_INPUT
    if (![event.allTouches containsObject:_pressed]) exit(14);
    puts("menu received down"); fflush(stdout);
    if (!_phases) _phases = [NSMutableArray new];
    [_phases addObject:@(UITouchPhaseBegan)];
#endif
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *released = touches.anyObject;
    if (released != _pressed || released.phase != UITouchPhaseEnded || ![[event touchesForView:self] containsObject:released]) exit(13);
    _pressed = nil;
#ifdef BUSY_INPUT
    puts("menu received up"); fflush(stdout);
    [_phases addObject:@(UITouchPhaseEnded)];
}
- (void)consumePendingInput {
    for (NSNumber *sample in _phases) {
        BOOL down = sample.integerValue == UITouchPhaseBegan;
        if (_isDown == down) exit(15);
        _isDown = down;
        if (!down) {
            self.clearColor = MTLClearColorMake(0,1,0,1);
            self.activated();
        }
    }
    [_phases removeAllObjects];
#else
    self.clearColor = MTLClearColorMake(0,1,0,1);
    [self draw]; self.activated();
#endif
}
@end
// This non-key window accepts touches over its controls and passes other
// events (including hit tests made without an event) through to the scene.
@interface TouchPanelWindow : UIWindow
@property(nonatomic) BOOL touchEventsOnly;
@end

#if defined(BUSY_INPUT) && defined(OFFSET_WINDOW)
// Keep the same contact while both windows change their coordinate systems.
@interface GeometryControl : UIView
@end
@implementation GeometryControl {
    UITouch *_contact;
    CGPoint _windowCenter;
    CGAffineTransform _frontTransform, _baseTransform;
    BOOL _rotated;
}
- (void)record:(UITouch *)touch phase:(const char *)phase {
    UIWindow *base = UIApplication.sharedApplication.delegate.window;
    CGPoint local = [touch locationInView:self];
    CGPoint windowPoint = [self convertPoint:local toView:self.window];
    CGPoint screen = [self.window convertPoint:windowPoint toWindow:base];
    printf("geometry %s %.1f %.1f\n",phase,screen.x,screen.y); fflush(stdout);
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    _contact = touches.anyObject;
    _rotated = NO;
    _windowCenter = self.window.center;
    _frontTransform = self.window.transform;
    _baseTransform = UIApplication.sharedApplication.delegate.window.transform;
    self.window.center = CGPointMake(_windowCenter.x + 16,_windowCenter.y + 10);
    [CATransaction flush];
    puts("geometry window translated"); fflush(stdout);
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (_contact != touches.anyObject) exit(18);
    if (_rotated) { [self record:_contact phase:"moved"]; return; }
    [self record:_contact phase:"translated"];
    self.window.transform = CGAffineTransformRotate(_frontTransform,0.25);
    UIApplication.sharedApplication.delegate.window.transform = CGAffineTransformRotate(_baseTransform,0.16);
    _rotated = YES;
    [CATransaction flush];
    puts("geometry windows rotated"); fflush(stdout);
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (_contact != touches.anyObject) exit(19);
    [self record:_contact phase:"ended"];
    self.window.transform = _frontTransform;
    self.window.center = _windowCenter;
    UIApplication.sharedApplication.delegate.window.transform = _baseTransform;
    _contact = nil;
    [CATransaction flush];
    puts("geometry restored"); fflush(stdout);
}
@end
#endif
@implementation TouchPanelWindow
- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event {
    if (self.touchEventsOnly && (!event || event.type!=UIEventTypeTouches)) return nil;
    return [super hitTest:point withEvent:event];
}
@end
@interface OverlayDelegate : UIResponder <UIApplicationDelegate, MTKViewDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation OverlayDelegate {
    UIView *_base;
    Stripes *_stripes;
    UIVisualEffectView *_panel;
    UIWindow *_front;
    UIWindow *_notice;
#if defined(OFFSET_WINDOW) && !defined(BUSY_INPUT)
    UIView *_marker;
#ifdef LIVE_OVERLAY
    MTKView *_metalMarker;
#endif
#endif
    id<MTLCommandQueue> _queue;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[TouchPanelWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    self.window.rootViewController = vc;
#ifdef BUSY_INPUT
    MTKView *background = [[MTKView alloc] initWithFrame:vc.view.bounds device:MTLCreateSystemDefaultDevice()];
    background.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    background.clearColor = MTLClearColorMake(0,0,1,1);
    background.delegate = self;
    _base = background;
#else
    _base = [[BaseDrawable alloc] initWithFrame:vc.view.bounds];
#endif
    [vc.view addSubview:_base];
    _stripes = [[Stripes alloc] initWithFrame:CGRectMake(0,0,300,280)]; [vc.view addSubview:_stripes];
#ifdef LIVE_OVERLAY
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    MTKView *overlay = [[MTKView alloc] initWithFrame:vc.view.bounds device:device];
    overlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    overlay.opaque = NO; overlay.userInteractionEnabled = NO;
    overlay.clearColor = MTLClearColorMake(0,0,0,0);
    _queue = [device newCommandQueue];
    overlay.preferredFramesPerSecond = 120;
    overlay.delegate = self; [vc.view addSubview:overlay];
#endif
    MovingControl *ball = [[MovingControl alloc] initWithFrame:CGRectMake(30,60,40,40)];
    ball.backgroundColor = UIColor.purpleColor; ball.layer.cornerRadius = 20;
    ball.open = ^{ [self expand]; }; [vc.view addSubview:ball];
#if defined(OFFSET_WINDOW) && !defined(BUSY_INPUT)
    _marker = [[UIView alloc] initWithFrame:CGRectMake(256,210,16,16)];
    _marker.backgroundColor = UIColor.cyanColor;
    [vc.view addSubview:_marker];
#ifdef LIVE_OVERLAY
    _metalMarker = [[MTKView alloc] initWithFrame:CGRectMake(280,210,16,16) device:device];
    _metalMarker.framebufferOnly = NO;
    _metalMarker.clearColor = MTLClearColorMake(1,0,1,1);
    _metalMarker.paused = YES;
    _metalMarker.delegate = self;
    [vc.view addSubview:_metalMarker];
#endif
#endif
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size {}
- (void)drawInMTKView:(MTKView *)view {
#ifdef BUSY_INPUT
    if ([view isKindOfClass:PanelControl.class]) [(PanelControl *)view consumePendingInput];
#endif
    MTLRenderPassDescriptor *pass = view.currentRenderPassDescriptor;
    if (!pass) return;
    id<MTLCommandBuffer> cmd = [_queue commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
#if defined(OFFSET_WINDOW) && defined(LIVE_OVERLAY) && !defined(BUSY_INPUT)
    if (view == _metalMarker) {
        // The left half is yellow and the right half magenta. Clipping the
        // left half at the window edge must preserve the original sampling.
        id<MTLTexture> target = view.currentDrawable.texture;
        NSUInteger width = target.width / 2, height = target.height;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:target.pixelFormat
                                                                                         width:width height:height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> source = [view.device newTextureWithDescriptor:desc];
        NSMutableData *data = [NSMutableData dataWithLength:4 * width * height];
        uint32_t *pixels = data.mutableBytes;
        for (NSUInteger i = 0; i < width * height; ++i) pixels[i] = 0xffffff00; // BGRA
        [source replaceRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0 withBytes:pixels bytesPerRow:4*width];
        id<MTLBlitCommandEncoder> copy = [cmd blitCommandEncoder];
        [copy copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(width,height,1) toTexture:target destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0,0,0)];
        [copy endEncoding];
    }
#endif
    [cmd presentDrawable:view.currentDrawable]; [cmd commit];
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
#ifndef BUSY_INPUT
    CAMetalLayer *layer = (id)_base.layer;
    layer.device = MTLCreateSystemDefaultDevice(); layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = self.window.bounds.size;
    id<CAMetalDrawable> d = layer.nextDrawable;
    id<MTLCommandBuffer> cmd = [[layer.device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=d.texture; pass.colorAttachments[0].loadAction=MTLLoadActionClear;
    pass.colorAttachments[0].storeAction=MTLStoreActionStore; pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,1,1);
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding]; [cmd presentDrawable:d]; [cmd commit]; [cmd waitUntilCompleted];
#if defined(OFFSET_WINDOW) && defined(LIVE_OVERLAY)
    [_metalMarker draw];
#endif
#endif
    printf("overlay ready %.0fx%.0f orientation=%ld\n",self.window.bounds.size.width,self.window.bounds.size.height,
           (long)self.window.windowScene.interfaceOrientation); fflush(stdout);
}
- (void)expand {
    _panel = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleLight]];
    CGRect area = CGRectMake(64,110,168,112);
#ifdef OFFSET_WINDOW
    _front = [[TouchPanelWindow alloc] initWithWindowScene:self.window.windowScene];
    ((TouchPanelWindow *)_front).touchEventsOnly = YES;
    ((TouchPanelWindow *)self.window).touchEventsOnly = YES;
    _front.frame = area;
    _front.windowLevel = UIWindowLevelAlert;
    _front.rootViewController = [UIViewController new];
    _front.rootViewController.view.backgroundColor = UIColor.clearColor;
    _front.hidden = NO;
    _panel.frame = _front.bounds;
    [_front.rootViewController.view addSubview:_panel];
#else
    _panel.frame = area;
    [[self.window.rootViewController view] addSubview:_panel];
#endif
    UIButton *toggle = [UIButton buttonWithType:UIButtonTypeSystem];
    toggle.frame = CGRectMake(60,32,80,40); [toggle setTitle:@"Change" forState:UIControlStateNormal];
    [toggle addTarget:self action:@selector(change:) forControlEvents:UIControlEventTouchUpInside];
    [_panel.contentView addSubview:toggle];
    CAShapeLayer *mask = [CAShapeLayer layer];
    mask.frame = _panel.bounds;
    mask.path = [UIBezierPath bezierPathWithRoundedRect:mask.bounds cornerRadius:32].CGPath;
    _panel.layer.mask = mask;
#if defined(BUSY_INPUT) && defined(OFFSET_WINDOW)
    GeometryControl *geometry = [[GeometryControl alloc] initWithFrame:CGRectMake(112,68,26,26)];
    geometry.backgroundColor = UIColor.darkGrayColor;
    [_panel.contentView addSubview:geometry];
#endif
    PanelControl *control = [[PanelControl alloc] initWithFrame:CGRectMake(_panel.frame.origin.x+10,_panel.frame.origin.y+6,40,24)
                                                       device:MTLCreateSystemDefaultDevice()];
    if (!_queue) _queue = [control.device newCommandQueue];
#ifdef BUSY_INPUT
    control.paused = NO;
#else
    control.paused = YES;
#endif
    control.enableSetNeedsDisplay = NO;
    control.clearColor = MTLClearColorMake(1,0,0,1); control.delegate = self;
    [_panel.superview addSubview:control];
    control.activated = ^{
        static unsigned activations;
#if defined(OFFSET_WINDOW) && !defined(BUSY_INPUT)
        // A separate ordinary window sits above the blur and the Metal control.
        // It must stay sharp when the background below both windows changes.
        if (!self->_notice) {
            self->_marker.center = CGPointMake(-20,218);
#ifdef LIVE_OVERLAY
            self->_metalMarker.center = CGPointMake(0,218);
#endif
            UIWindow *notice = [[UIWindow alloc] initWithWindowScene:self.window.windowScene];
            notice.windowLevel = UIWindowLevelAlert + 1;
            notice.frame = CGRectMake(190,148,22,24);
            notice.rootViewController = [UIViewController new];
            notice.rootViewController.view.backgroundColor = UIColor.yellowColor;
            notice.userInteractionEnabled = NO;
            self->_notice = notice;
            notice.hidden = NO;
        }
#ifdef LIVE_OVERLAY
        else self->_metalMarker.center = CGPointMake(-40,218);
#endif
#endif
        printf("Metal control toggled %u\n",++activations); fflush(stdout);
    };
    [control draw];
    puts("panel expanded"); fflush(stdout);
}
- (void)change:(UIButton *)button {
#if defined(OFFSET_WINDOW) && !defined(BUSY_INPUT)
    _marker.center = CGPointMake(264,218);
#ifdef LIVE_OVERLAY
    _metalMarker.center = CGPointMake(288,218);
#endif
#endif
    _stripes.changed = YES; [_stripes setNeedsDisplay];
    [button setTitle:@"Changed" forState:UIControlStateNormal];
    puts("nested control changed"); fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),dispatch_get_main_queue(),^{ exit(0); });
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(OverlayDelegate.class)); }
}
