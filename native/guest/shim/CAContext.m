// Render-server boundary for Core Animation contexts.
//
// 21D61 QuartzCore +[CAContext remoteContextWithOptions:] (0x1894bb138)
// connects to CARenderServer (backboardd) through CA::Context::connect_remote;
// UIKit creates one for every window and stops with "Failed to create remote
// render context" when it gets nil. There is no render server here: layer
// trees are composited in-process (renderInContext for ordinary layers,
// CAMetalLayer drawables through D3D12). The replacement returns the real
// +[CAContext localContextWithOptions:] (0x1896b8e7c) with the same options,
// so the window keeps a genuine CAContext and layer tree.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <CoreFoundation/CoreFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIWindow.h>
#import <UIKit/UIScreen.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include "metal_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern void ipa_observe_pointer(void);
extern void ipa_pointer_window_committed(UIWindow *window);
extern BOOL ipa_select_metal_base(CAMetalLayer *layer);
extern id ipa_drawable_image(CAMetalLayer *layer);
extern BOOL ipa_present_overlay_texture(CAMetalLayer *layer, const IPAMetalOverlayBitmap *bitmap);
extern BOOL ipa_can_present_overlay_texture(CAMetalLayer *layer);
extern BOOL ipa_present_overlay_layers(NSArray *layers, IPAFilteredOverlayLayer *planes);

@interface UIWindow (IPAVisibleWindows)
+ (NSArray<UIWindow *> *)allWindowsIncludingInternalWindows:(BOOL)internal onlyVisibleWindows:(BOOL)visible;
@end

static IMP g_local_context;
static IMP g_layer_commit;
static IMP originalHierarchyDrawing;
static CGContextRef (*currentGraphicsContext)(void);
static __weak UIWindow *base; // the window that covers the frame: the bitmap has its coordinates
static BOOL dirty, rendering;
static CGContextRef bitmap;
static NSArray<CALayer *> *overlayRoots;
static BOOL overlayDirty;
static BOOL modelDirty = YES;
static __weak CAMetalLayer *cachedOverlayDrawable;
static NSHashTable<CALayer *> *changedLayers;
static NSArray *cachedPlaneItems;
static CGRect cachedPlaneBounds;
static CGFloat cachedPlaneScale;
static CGFloat targetScale; // pixels of the Metal picture below for one point

static Class windowClass;
static char shown; // the order in which windows became visible

static void unsupported(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
}

// 21D61 -[CALayer(CALayerPrivate) _didCommitLayer:] at 0x1893e4390.
// Preserve the original commit and schedule a repaint only for the layer tree
// of a window. The run loop observer coalesces multiple dirty layers.
static void didCommitLayer(CALayer *layer, SEL cmd, void *state) {
    ((void (*)(id, SEL, void *))g_layer_commit)(layer, cmd, state);
    if (![NSThread isMainThread] || rendering) return;
    for (CALayer *p = layer; p; p = p.superlayer) {
        if ([overlayRoots containsObject:p]) overlayDirty = modelDirty = YES;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            if (p == layer) ipa_pointer_window_committed((UIWindow *)p.delegate);
            dirty = YES;
            if (cachedPlaneItems) [changedLayers addObject:layer];
            break;
        }
    }
    // Moving/clipping a container also changes its overlay descendants.
    if (dirty && !overlayDirty)
        for (CALayer *overlay in overlayRoots)
            for (CALayer *p = overlay.superlayer; p; p = p.superlayer)
                if (p == layer) { overlayDirty = modelDirty = YES; return; }
}

// From the back to the front: by level, and in a level the window shown last is in front.
NSArray<UIWindow *> *ipa_visible_windows(void) {
    NSArray *windows = [windowClass allWindowsIncludingInternalWindows:YES onlyVisibleWindows:YES];
    return [windows sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(UIWindow *a, UIWindow *b) {
        if (a.windowLevel != b.windowLevel) return a.windowLevel < b.windowLevel ? NSOrderedAscending : NSOrderedDescending;
        const NSInteger first = [objc_getAssociatedObject(a,&shown) integerValue], second = [objc_getAssociatedObject(b,&shown) integerValue];
        return first < second ? NSOrderedAscending : first > second ? NSOrderedDescending : NSOrderedSame;
    }];
}
UIWindow *ipa_base_window(void) { return base; }

void ipa_overlay_frame_changed(CALayer *layer) {
    for (CALayer *p = layer; p; p = p.superlayer) {
        if (p.hidden || p.opacity <= 0) return;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            dirty = overlayDirty = YES;
            return;
        }
    }
}

static NSArray<CALayer *> *orderedChildren(CALayer *layer) {
    NSArray *children = layer.sublayers;
    if (children.count < 2) return children;
    return [children sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(CALayer *a, CALayer *b) {
        return a.zPosition < b.zPosition ? NSOrderedAscending : a.zPosition > b.zPosition ? NSOrderedDescending : NSOrderedSame;
    }];
}

static CALayer *visibleMetal(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return nil;
    if ([layer isKindOfClass:CAMetalLayer.class]) return layer;
    for (CALayer *child in orderedChildren(layer)) {
        CALayer *found = visibleMetal(child);
        if (found) return found;
    }
    return nil;
}

// CALayer compositing order is zPosition, then sublayer insertion order.
// Include sublayers of the drawable and the siblings above each ancestor.
static NSArray<CALayer *> *layersAbove(CALayer *metal, CALayer *root) {
    NSMutableArray *layers = [NSMutableArray array];
    CALayer *branch = nil;
    for (CALayer *p = metal; p; branch = p, p = p.superlayer) {
        NSArray *ordered = orderedChildren(p);
        BOOL above = branch == nil;
        for (CALayer *child in ordered) {
            if (above && !child.hidden && child.opacity > 0) [layers addObject:child];
            if (child == branch) above = YES;
        }
        if (p == root) break;
    }
    return layers;
}

static CGAffineTransform toRoot(CALayer *layer, CALayer *root) {
    if (layer == root) return CGAffineTransformIdentity;
    CALayer *top = layer;
    while (top != root && top.superlayer && ![(id)top.delegate isKindOfClass:windowClass]) top=top.superlayer;
    UIWindow *other = top==root ? nil : (id)top.delegate;
    CALayer *to = [other isKindOfClass:windowClass] ? top : root;
    CGPoint a = [layer convertPoint:CGPointZero toLayer:to];
    CGPoint b = [layer convertPoint:CGPointMake(1,0) toLayer:to];
    CGPoint c = [layer convertPoint:CGPointMake(0,1) toLayer:to];
    if (to != root) {
        UIWindow *window = (id)root.delegate;
        a = [other convertPoint:a toWindow:window]; b = [other convertPoint:b toWindow:window]; c = [other convertPoint:c toWindow:window];
    }
    return CGAffineTransformMake(b.x-a.x,b.y-a.y,c.x-a.x,c.y-a.y,a.x,a.y);
}

static CGRect subtreeExtent(CALayer *layer) {
    CGRect extent = layer.bounds;
    if (!layer.masksToBounds) {
        for (CALayer *child in layer.sublayers) {
            if (!child.hidden && child.opacity > 0)
                extent = CGRectUnion(extent,[layer convertRect:subtreeExtent(child) fromLayer:child]);
        }
    }
    return extent;
}

// Build a detached model tree only along branches containing drawables.
// QuartzCore renders regular subtrees (including UIKit text and custom
// drawing), then applies group opacity, clipping and transforms to the result.
static CALayer *compositingLayer(CALayer *source, CGFloat scale) {
    CALayer *copy = [CALayer layer];
    copy.bounds = source.bounds;
    copy.anchorPoint = source.anchorPoint;
    copy.position = source.position;
    copy.zPosition = source.zPosition;
    copy.transform = source.transform;
    if (!visibleMetal(source)) {
        CGRect bounds = subtreeExtent(source);
        CGFloat wp = ceil(bounds.size.width * scale), hp = ceil(bounds.size.height * scale);
        if (wp <= 0 || hp <= 0) return copy;
        if (!isfinite(wp) || !isfinite(hp) || wp > 16384 || hp > 16384) unsupported("UIKit subtree bitmap dimensions");
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(NULL,wp,hp,8,(size_t)wp*4,space,kCGImageAlphaPremultipliedLast);
        CGColorSpaceRelease(space);
        if (!context) unsupported("UIKit subtree bitmap allocation");
        CGContextTranslateCTM(context,0,hp);
        CGContextScaleCTM(context,scale,-scale);
        CGContextTranslateCTM(context,-bounds.origin.x,-bounds.origin.y);
        [source renderInContext:context];
        CALayer *image = [CALayer layer];
        image.frame = bounds;
        image.contents = CFBridgingRelease(CGBitmapContextCreateImage(context));
        [copy addSublayer:image];
        CGContextRelease(context);
        return copy;
    }
    copy.opacity = source.opacity;
    copy.sublayerTransform = source.sublayerTransform;
    copy.masksToBounds = source.masksToBounds;
    copy.cornerRadius = source.cornerRadius;
    copy.maskedCorners = source.maskedCorners;
    copy.cornerCurve = source.cornerCurve;
    copy.backgroundColor = source.backgroundColor;
    copy.borderColor = source.borderColor;
    copy.borderWidth = source.borderWidth;
    copy.shadowColor = source.shadowColor;
    copy.shadowOffset = source.shadowOffset;
    copy.shadowOpacity = source.shadowOpacity;
    copy.shadowRadius = source.shadowRadius;
    copy.shadowPath = source.shadowPath;
    copy.contents = [source isKindOfClass:CAMetalLayer.class] ? ipa_drawable_image((CAMetalLayer *)source.modelLayer) : source.contents;
    copy.contentsScale = source.contentsScale;
    copy.contentsGravity = source.contentsGravity;
    copy.contentsRect = source.contentsRect;
    copy.contentsCenter = source.contentsCenter;
    if (source.mask) copy.mask = compositingLayer(source.mask,scale);
    for (CALayer *child in source.sublayers)
        if (!child.hidden && child.opacity > 0) [copy addSublayer:compositingLayer(child,scale)];
    return copy;
}

static void renderTree(CALayer *layer) {
    if (!visibleMetal(layer)) { [layer renderInContext:bitmap]; return; }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [compositingLayer(layer,base.screen.scale) renderInContext:bitmap];
    [CATransaction commit];
}

// UIView.h promises NO when any of the visible content is missing. The local
// CAContext has no remote render server for UIKitCore's CARenderServerSnapshot.
// Keep UIKit's implementation for render-server effects and other kinds of
// external content that this in-process compositor cannot reproduce.
static BOOL snapshotLayersAvailable(CALayer *layer, BOOL updates) {
    if (layer.hidden || layer.opacity == 0) return YES;
    if (layer.animationKeys.count || layer.filters.count || layer.backgroundFilters.count ||
        layer.compositingFilter || layer.geometryFlipped ||
        !CATransform3DIsAffine(layer.transform) || !CATransform3DIsAffine(layer.sublayerTransform))
        return NO;
    if ([layer isKindOfClass:CAMetalLayer.class]) {
        if (!ipa_drawable_image((CAMetalLayer *)layer.modelLayer)) return NO;
    } else {
        if (layer.class != CALayer.class && layer.class != objc_lookUpClass("UIWindowLayer") &&
            ![layer isKindOfClass:CAShapeLayer.class] && ![layer isKindOfClass:CAGradientLayer.class] &&
            ![layer isKindOfClass:CATextLayer.class]) return NO;
        if (updates) [layer displayIfNeeded];
    }
    if (layer.mask && !snapshotLayersAvailable(layer.mask,updates)) return NO;
    for (CALayer *child in layer.sublayers)
        if (!snapshotLayersAvailable(child,updates)) return NO;
    return YES;
}

static BOOL drawHierarchy(UIView *view, SEL selector, CGRect destination, BOOL updates) {
    CGContextRef context = currentGraphicsContext();
    if (context && [NSThread isMainThread] && view.window && !CGRectIsEmpty(destination)) {
        if (updates) [view layoutIfNeeded];
        CALayer *layer = updates ? view.layer : view.layer.presentationLayer;
        CGRect bounds = layer.bounds;
        if (layer && !CGRectIsEmpty(bounds) && snapshotLayersAvailable(layer,updates)) {
            CGContextSaveGState(context);
            CGContextClipToRect(context,destination);
            CGContextTranslateCTM(context,destination.origin.x,destination.origin.y);
            CGContextScaleCTM(context,destination.size.width/bounds.size.width,destination.size.height/bounds.size.height);
            CGContextTranslateCTM(context,-bounds.origin.x,-bounds.origin.y);
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            CALayer *tree = visibleMetal(layer) ? compositingLayer(layer,view.window.screen.scale) : layer;
            [tree renderInContext:context];
            [CATransaction commit];
            CGContextRestoreGState(context);
            return YES;
        }
    }
    return ((BOOL (*)(id, SEL, CGRect, BOOL))originalHierarchyDrawing)(view,selector,destination,updates);
}

static void renderOverlay(CALayer *layer, CALayer *root) {
    CGContextSaveGState(bitmap);
    for (CALayer *p = layer; p; p = p.superlayer) {
        if (!CATransform3DIsAffine(p.transform) || (p != layer && !CATransform3DIsAffine(p.sublayerTransform)))
            unsupported("perspective UIKit overlay container");
        if (p != layer) {
            if (p.mask || p.opacity < 1) unsupported("masked or translucent UIKit overlay ancestor");
            if (p.masksToBounds) {
                CGAffineTransform t = toRoot(p,root);
                CGFloat radius = fmin(p.cornerRadius,fmin(p.bounds.size.width,p.bounds.size.height)*0.5);
                CGPathRef path = CGPathCreateWithRoundedRect(p.bounds,radius,radius,&t);
                CGContextAddPath(bitmap,path);
                CGContextClip(bitmap);
                CGPathRelease(path);
            }
        }
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
    CGContextConcatCTM(bitmap,toRoot(layer,root));
    renderTree(layer);
    CGContextRestoreGState(bitmap);
}

// A window in front of `to`, in its coordinates.
static void renderWindow(UIWindow *w, UIWindow *to) {
    CALayer *layer = w.layer;
    if (layer.opacity <= 0) return;
    if (!CATransform3DIsAffine(layer.transform)) { unsupported("perspective UIWindow"); return; }
    const CGPoint a = [w convertPoint:CGPointZero toWindow:to], b = [w convertPoint:CGPointMake(1,0) toWindow:to],
                  c = [w convertPoint:CGPointMake(0,1) toWindow:to];
    CGContextSaveGState(bitmap);
    CGContextConcatCTM(bitmap, CGAffineTransformMake(b.x-a.x,b.y-a.y,c.x-a.x,c.y-a.y,a.x,a.y));
    renderTree(layer);
    CGContextRestoreGState(bitmap);
}

// Recognize a plain full-frame drawable through transparent containers. Any
// clipping, decoration, sibling content or transform keeps the QuartzCore
// path. This is a layer-geometry optimization, independent of the application.
static BOOL emptyLayerTree(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return YES;
    // Unknown subclasses may draw without a contents image (e.g. CAShapeLayer).
    if (layer.class != CALayer.class && layer.class != objc_lookUpClass("UIWindowLayer")) return NO;
    if (layer.contents || layer.borderWidth || layer.shadowOpacity || layer.filters.count ||
        layer.backgroundFilters.count || layer.compositingFilter ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor) > 0)) return NO;
    for (CALayer *child in layer.sublayers) if (!emptyLayerTree(child)) return NO;
    return YES;
}

static CAMetalLayer *plainFullFrameDrawable(CALayer *layer, CALayer *root) {
    if (layer.hidden || layer.opacity != 1 || layer.mask || layer.cornerRadius || layer.borderWidth ||
        layer.shadowOpacity || layer.filters.count || layer.backgroundFilters.count || layer.compositingFilter ||
        layer.geometryFlipped || !CATransform3DIsIdentity(layer.sublayerTransform) ||
        !CATransform3DIsAffine(layer.transform) ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor) > 0)) return nil;
    CGAffineTransform t = toRoot(layer,root);
    if (fabs(t.a-1)>1e-6 || fabs(t.d-1)>1e-6 || fabs(t.b)>1e-6 || fabs(t.c)>1e-6) return nil;
    CGRect frame = CGRectApplyAffineTransform(layer.bounds,t);
    if (!CGRectEqualToRect(frame,root.bounds)) return nil;
    CAMetalLayer *found = [layer isKindOfClass:CAMetalLayer.class] ? (id)layer : nil;
    if (found) {
        if (![layer.contentsGravity isEqualToString:kCAGravityResize] ||
            !CGRectEqualToRect(layer.contentsRect,CGRectMake(0,0,1,1)) ||
            !CGRectEqualToRect(layer.contentsCenter,CGRectMake(0,0,1,1))) return nil;
    } else if (layer.contents || layer.class != CALayer.class) return nil;
    for (CALayer *child in layer.sublayers) {
        if (emptyLayerTree(child)) continue;
        if (found) return nil;
        found = plainFullFrameDrawable(child,root);
        if (!found) return nil;
    }
    return found;
}

// Split only branches with plain rectangular geometry. Ordinary subtrees are
// still rendered by QuartzCore, at their exact position between Metal planes.
// Effects spanning a Metal branch retain the reference compositor.
static BOOL isBackdrop(CALayer *layer) {
    static Class cls;
    if (!cls) cls = objc_lookUpClass("CABackdropLayer");
    return cls && [layer isKindOfClass:cls];
}

// UIKit puts the backdrop below the tint, content and controls. A mask on
// any enclosing view applies to both the backdrop and its ordinary content.
static CALayer *leadingBackdrop(CALayer *layer) {
    if (isBackdrop(layer)) return layer.filters.count ? layer : nil;
    if (layer.contents || layer.borderWidth || layer.shadowOpacity ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor)>0)) return nil;
    for (CALayer *child in orderedChildren(layer)) {
        if (!emptyLayerTree(child)) return leadingBackdrop(child);
    }
    return nil;
}

static BOOL hasBackdrop(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return NO;
    if (isBackdrop(layer) && layer.filters.count) return YES;
    for (CALayer *child in layer.sublayers) if (hasBackdrop(child)) return YES;
    return NO;
}

static void renderCoverage(CALayer *effect, CALayer *root, CGFloat scale) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *child = nil;
    for (CALayer *p = effect; p; p = p.superlayer) {
        CALayer *copy = [CALayer layer];
        copy.bounds = p.bounds; copy.anchorPoint = p.anchorPoint; copy.position = p.position;
        copy.transform = p.transform; copy.sublayerTransform = p.sublayerTransform;
        copy.masksToBounds = p.masksToBounds; copy.cornerRadius = p.cornerRadius;
        copy.maskedCorners = p.maskedCorners; copy.cornerCurve = p.cornerCurve; copy.opacity = p.opacity;
        if (p.mask) copy.mask = compositingLayer(p.mask,scale);
        if (child) [copy addSublayer:child];
        else {
            CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
            CGFloat components[] = {1,1};
            CGColorRef white = CGColorCreate(gray,components);
            copy.backgroundColor = white;
            CGColorRelease(white); CGColorSpaceRelease(gray);
        }
        child = copy;
        if (p == root) break;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            CGContextConcatCTM(bitmap,toRoot(p,root));
            break;
        }
    }
    [child renderInContext:bitmap];
    [CATransaction commit];
}

// The last bitmap of one plane. Its memory is used again, because new memory
// of the size of the screen costs more than the drawing.
@interface IPAPlaneBitmap : NSObject {
@public
    CGContextRef context;
    NSArray *key;
}
@end
@implementation IPAPlaneBitmap
- (void)dealloc { if (context) CGContextRelease(context); }
@end
static NSMapTable<CALayer *, IPAPlaneBitmap *> *planeBitmaps;

static CGContextRef planeContext(CALayer *layer, size_t width, size_t height) {
    if (!planeBitmaps) planeBitmaps = [NSMapTable weakToStrongObjectsMapTable];
    IPAPlaneBitmap *plane = [planeBitmaps objectForKey:layer];
    if (!plane) [planeBitmaps setObject:plane = [IPAPlaneBitmap new] forKey:layer];
    plane->key = nil;
    if (plane->context && CGBitmapContextGetWidth(plane->context) == width && CGBitmapContextGetHeight(plane->context) == height) {
        CGContextClearRect(plane->context,CGRectMake(0,0,width,height));
        return plane->context;
    }
    if (plane->context) CGContextRelease(plane->context);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    plane->context = CGBitmapContextCreate(NULL,width,height,8,width*4,space,kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    return plane->context;
}

static NSString *numbers(CGFloat a, CGFloat b, CGFloat c, CGFloat d) {
    return [NSString stringWithFormat:@"%.3f %.3f %.3f %.3f",a,b,c,d];
}
static NSArray *colorKey(CGColorRef color) { return @[@(color ? CGColorGetAlpha(color) : 0)]; }

// Everything that gives the coverage of an effect its shape, relative to the
// effect: equal keys have the same bitmap, wherever the effect is on the
// screen. nil when a mask draws more than one path. A coverage without any
// shape, the whole of the effect at one opacity, has `uniform` set.
// `outline` is the path of a single mask without any other shape, in the
// coordinates of the window.
static NSArray *coverageKey(CALayer *effect, CALayer *root, CGRect frame, CGFloat scale, CGFloat *uniform, CGPathRef *outline) {
    CAShapeLayer *only = nil;
    CGAffineTransform place = CGAffineTransformIdentity;
    unsigned shapes = 0;
    const CGAffineTransform inverse = CGAffineTransformInvert(toRoot(effect,root));
    NSMutableArray *key = [NSMutableArray arrayWithObjects:@(frame.size.width*scale),@(frame.size.height*scale),nil];
    const CGPoint origin = CGPointApplyAffineTransform(frame.origin,inverse);
    BOOL shaped = NO;
    CGFloat opacity = 1;
    void (^add)(CALayer *, CGAffineTransform) = ^(CALayer *p, CGAffineTransform t) {
        [key addObject:[NSString stringWithFormat:@"%.3f %.3f %.3f %.3f %.3f %.3f %@ %.3f %lu %@ %.4f %d",t.a,t.b,t.c,t.d,t.tx,t.ty,
                        numbers(p.bounds.origin.x,p.bounds.origin.y,p.bounds.size.width,p.bounds.size.height),p.cornerRadius,(unsigned long)p.maskedCorners,p.cornerCurve,p.opacity,p.masksToBounds]];
    };
    for (CALayer *p = effect; p; p = p.superlayer) {
        const CGAffineTransform t = toRoot(p,root), relative = CGAffineTransformConcat(t,inverse);
        opacity *= p.opacity;
        if (p.mask) {
            CALayer *mask = p.mask;
            if (![mask isKindOfClass:CAShapeLayer.class] || mask.sublayers.count || mask.mask || mask.contents) return nil;
            CAShapeLayer *shape = (id)mask;
            if (shape.shadowOpacity || shape.borderWidth || shape.lineDashPattern) return nil;
            add(mask,CGAffineTransformConcat(CGAffineTransformMakeTranslation(mask.position.x,mask.position.y),relative));
            [key addObject:@[numbers(mask.anchorPoint.x,mask.anchorPoint.y,0,0),@(mask.transform.m11),@(mask.transform.m12),@(mask.transform.m21),
                             @(mask.transform.m22),@(mask.transform.m41),@(mask.transform.m42),
                             colorKey(shape.fillColor),colorKey(shape.strokeColor),colorKey(shape.backgroundColor),
                             @(shape.lineWidth),shape.fillRule ?: @"",@(shape.strokeStart),@(shape.strokeEnd)]];
            CGPathRef path = shape.path ? CGPathCreateCopy(shape.path) : NULL;
            [key addObject:path ? CFBridgingRelease(path) : NSNull.null];
            shaped = YES;
            ++shapes;
            if (path && shape.fillColor && !shape.strokeColor && !shape.backgroundColor && !mask.masksToBounds && !mask.cornerRadius &&
                CATransform3DIsAffine(mask.transform)) {
                only = shape;
                const CGRect b = mask.bounds;
                place = CGAffineTransformMakeTranslation(-b.origin.x-mask.anchorPoint.x*b.size.width,-b.origin.y-mask.anchorPoint.y*b.size.height);
                place = CGAffineTransformConcat(place,CATransform3DGetAffineTransform(mask.transform));
                place = CGAffineTransformConcat(place,CGAffineTransformMakeTranslation(mask.position.x,mask.position.y));
                place = CGAffineTransformConcat(place,t);
            }
        }
        if (p != effect && p.masksToBounds) {
            const BOOL outside = p.cornerRadius || t.b || t.c || !CGRectContainsRect(CGRectInset(CGRectApplyAffineTransform(p.bounds,t),-0.01,-0.01),frame);
            if (outside) { add(p,relative); shaped = YES; ++shapes; }
        } else if (p == effect) {
            if (p.cornerRadius || t.b || t.c) { add(p,CGAffineTransformIdentity); shaped = YES; ++shapes; }
        }
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
    *uniform = shaped ? -1 : opacity;
    *outline = NULL;
    if (shapes == 1 && only) {
        *outline = CGPathCreateCopyByTransformingPath(only.path,&place);
        *uniform = opacity * only.opacity * CGColorGetAlpha(only.fillColor);
        if ([only.fillRule isEqualToString:kCAFillRuleEvenOdd]) *uniform = -2 - *uniform;
    }
    [key addObject:[NSString stringWithFormat:@"%.2f %.2f %.4f",origin.x*scale,origin.y*scale,opacity]];
    return key;
}

static BOOL appendOverlayPlanes(CALayer *layer, CALayer *root, NSMutableArray *items) {
    if (emptyLayerTree(layer)) return YES;
    if (!visibleMetal(layer)) {
        CALayer *effect = leadingBackdrop(layer);
        // Split a plain container when another child must be drawn before a
        // backdrop, or when sibling effect views sample each other's output.
        if (!isBackdrop(layer) && !layer.mask && layer.opacity==1 && !layer.contents && !layer.borderWidth &&
            !layer.shadowOpacity && !layer.filters.count && !layer.backgroundFilters.count && !layer.compositingFilter &&
            (!layer.backgroundColor || CGColorGetAlpha(layer.backgroundColor)==0) &&
            (layer.class==CALayer.class || [(id)layer.delegate isKindOfClass:windowClass])) {
            NSUInteger effects=0;
            for (CALayer *child in layer.sublayers) if (hasBackdrop(child)) ++effects;
            if (effects>1 || (effects && !effect)) {
                for (CALayer *child in orderedChildren(layer)) if (!appendOverlayPlanes(child,root,items)) return NO;
                return items.count <= 128;
            }
        }
        if (effect) [items addObject:effect];
        if (layer != effect) [items addObject:layer];
        return YES;
    }
    if (layer.hidden || layer.opacity != 1 || layer.mask || layer.cornerRadius || layer.borderWidth ||
        layer.shadowOpacity || layer.filters.count || layer.backgroundFilters.count || layer.compositingFilter ||
        layer.geometryFlipped || !CATransform3DIsIdentity(layer.sublayerTransform) ||
        !CATransform3DIsAffine(layer.transform) ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor)>0)) return NO;
    CGAffineTransform t = toRoot(layer,root);
    if (fabs(t.a-1)>1e-6 || fabs(t.d-1)>1e-6 || fabs(t.b)>1e-6 || fabs(t.c)>1e-6) return NO;
    CGRect frame = CGRectApplyAffineTransform(layer.bounds,t);
    if ([layer isKindOfClass:CAMetalLayer.class]) {
        // A drawable outside the window contributes no pixels. Its children
        // can still extend into the window when it does not clip them.
        CGRect visible = CGRectIntersection(root.bounds,frame);
        if (!CGRectIsEmpty(visible)) {
            if (![layer.contentsGravity isEqualToString:kCAGravityResize] ||
                !CGRectEqualToRect(layer.contentsRect,CGRectMake(0,0,1,1)) ||
                !CGRectEqualToRect(layer.contentsCenter,CGRectMake(0,0,1,1)) ||
                !ipa_can_present_overlay_texture((id)layer)) return NO;
            for (CALayer *p = layer.superlayer; p; p = p.superlayer) {
                if (p.mask || p.opacity != 1 ||
                    (p.masksToBounds && (p.cornerRadius || !CGRectContainsRect(CGRectApplyAffineTransform(p.bounds,toRoot(p,root)),visible)))) return NO;
                if (p == root) break;
            }
            [items addObject:layer];
        }
    } else if (layer.contents || (layer.class != CALayer.class && ![(id)layer.delegate isKindOfClass:windowClass])) return NO;
    for (CALayer *child in orderedChildren(layer)) if (!appendOverlayPlanes(child,root,items)) return NO;
    return items.count <= 128;
}

static BOOL needsRaster(CALayer *item) {
    for (CALayer *p=item; p; p=p.superlayer) if ([changedLayers containsObject:p]) return YES;
    for (CALayer *changed in changedLayers)
        for (CALayer *p=changed; p; p=p.superlayer) if (p==item) return YES;
    return NO;
}

static CGRect overlayPlaneFrame(CALayer *layer, CALayer *root, CGRect bounds, CGFloat scale) {
    const BOOL metal = [layer isKindOfClass:CAMetalLayer.class];
    const BOOL bounded = !layer.shadowOpacity && !layer.filters.count &&
        (layer.masksToBounds || (layer.class == CALayer.class && !layer.sublayers.count));
    if (!metal && !bounded && !(isBackdrop(layer) && layer.filters.count)) return bounds;
    CGRect extent = CGRectApplyAffineTransform(layer.bounds,toRoot(layer,root));
    CGRect frame = CGRectIntersection(bounds,extent);
    // A Metal plane and the coverage of an effect move without being drawn again.
    if (CGRectIsEmpty(frame) || ((metal || isBackdrop(layer)) && CGRectContainsRect(bounds,extent))) return frame;
    CGRect pixels = CGRectIntegral(CGRectApplyAffineTransform(frame,CGAffineTransformMakeScale(scale,scale)));
    return CGRectApplyAffineTransform(pixels,CGAffineTransformMakeScale(1/scale,1/scale));
}

static BOOL presentOverlayPlanes(NSArray *roots, CALayer *root) {
    NSMutableArray *candidates = [NSMutableArray array];
    // roots includes the windows above the drawable, back to front. An
    // ordinary window is another plane over the already filtered result.
    // toRoot maps its own coordinate system into the drawable's window.
    for (CALayer *layer in roots) {
        if ([(id)layer.delegate isKindOfClass:windowClass] && !CATransform3DIsAffine(layer.transform)) return NO;
        if (!appendOverlayPlanes(layer,root,candidates)) return NO;
    }
    if (!candidates.count || candidates.count>128) return NO;
    const CGRect bounds = base.bounds;
    const CGFloat scale = base.screen.scale;
    const size_t w = llround(bounds.size.width*scale), h = llround(bounds.size.height*scale);
    if (!w || !h || w>16384 || h>16384) return NO;
    CGRect frames[128];
    NSMutableArray *items = [NSMutableArray arrayWithCapacity:candidates.count];
    for (CALayer *layer in candidates) {
        CGRect frame = overlayPlaneFrame(layer,root,bounds,scale);
        if (CGRectIsEmpty(frame)) continue;
        frames[items.count] = frame;
        [items addObject:layer];
    }
    // Bitmap slots follow visible plane order. Removing or reinserting a
    // plane must invalidate the slots of the siblings that move with it.
    if (!items.count) {
        ipa_bridge(10,0,0,0);
        cachedPlaneItems = nil;
        cachedOverlayDrawable = nil;
        [changedLayers removeAllObjects];
        return YES;
    }
    const BOOL rebuild = ![cachedPlaneItems isEqualToArray:items] || (modelDirty && !changedLayers.count) ||
                         !CGRectEqualToRect(cachedPlaneBounds,bounds) || cachedPlaneScale != scale;
    IPAFilteredOverlayLayer planes[128] = {};
    NSMutableArray *textures = [NSMutableArray array];
    rendering = YES;
    if (rebuild) for (CALayer *layer in planeBitmaps.keyEnumerator.allObjects)
        if ([items indexOfObjectIdenticalTo:layer] == NSNotFound) [planeBitmaps removeObjectForKey:layer];
    for (NSUInteger i=0; i<items.count; ++i) {
        CALayer *layer = items[i];
        const BOOL metal = [layer isKindOfClass:CAMetalLayer.class];
        const BOOL effect = isBackdrop(layer) && layer.filters.count;
        CGRect frame = frames[i];
        CGRect drawableFrame = metal ? CGRectApplyAffineTransform(layer.bounds,toRoot(layer,root)) : CGRectZero;
        const BOOL clippedDrawable = metal && !CGRectContainsRect(bounds,drawableFrame);
        [textures addObject:metal && !clippedDrawable ? layer : NSNull.null];
        IPAMetalOverlayLayer *plane = &planes[i].plane;
        plane->x = (frame.origin.x-bounds.origin.x)/bounds.size.width;
        plane->y = (frame.origin.y-bounds.origin.y)/bounds.size.height;
        plane->width = frame.size.width/bounds.size.width;
        plane->height = frame.size.height/bounds.size.height;
        if (effect) {
            planes[i].backdrop = 1; planes[i].saturation = 1;
            for (id filter in layer.filters) {
                NSString *type = [filter valueForKey:@"type"];
                if ([type isEqual:@"gaussianBlur"]) {
                    CGFloat radius = [[filter valueForKey:@"inputRadius"] doubleValue];
                    planes[i].sigma_x = radius/bounds.size.width;
                    planes[i].sigma_y = radius/bounds.size.height;
                } else if ([type isEqual:@"colorSaturate"]) {
                    planes[i].saturation = [[filter valueForKey:@"inputAmount"] doubleValue];
                } else { rendering = NO; return NO; }
            }
        }
        if (!clippedDrawable && metal) continue;
        size_t pw=llround(frame.size.width*scale), ph=llround(frame.size.height*scale);
        CGContextRef context = NULL;
        if (effect) {
            // No finer than the picture that it covers.
            const CGFloat coverageScale = fmin(scale,fmax(targetScale,0.25));
            pw = ceil(frame.size.width*coverageScale); ph = ceil(frame.size.height*coverageScale);
            CGFloat uniform = -1;
            CGPathRef outline = NULL;
            NSArray *key = coverageKey(layer,root,frame,coverageScale,&uniform,&outline);
            IPAPlaneBitmap *kept = [planeBitmaps objectForKey:layer];
            if (key && kept && kept->context && [kept->key isEqual:key]) {
                if (outline) CGPathRelease(outline);
                if (!rebuild) continue;
                context = kept->context;
                pw = CGBitmapContextGetWidth(context); ph = CGBitmapContextGetHeight(context);
            } else {
                if (uniform >= 0 && !outline) pw = ph = 1;
                if (!pw || !ph || !(context = planeContext(layer,pw,ph))) {
                    if (outline) CGPathRelease(outline);
                    rendering = NO; return NO;
                }
                CGContextSaveGState(context);
                if (outline) {
                    const BOOL evenOdd = uniform < 0;
                    CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,pw/frame.size.width,-(CGFloat)ph/frame.size.height);
                    CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
                    CGContextSetGrayFillColor(context,1,evenOdd ? -2-uniform : uniform);
                    CGContextAddPath(context,outline);
                    if (evenOdd) CGContextEOFillPath(context); else CGContextFillPath(context);
                    CGPathRelease(outline);
                } else if (uniform >= 0) {
                    CGContextSetGrayFillColor(context,1,uniform);
                    CGContextFillRect(context,CGRectMake(0,0,1,1));
                } else {
                    CGContextRef previous = bitmap; bitmap = context;
                    CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,pw/frame.size.width,-(CGFloat)ph/frame.size.height);
                    CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
                    renderCoverage(layer,root,coverageScale);
                    bitmap = previous;
                }
                CGContextRestoreGState(context);
                ((IPAPlaneBitmap *)[planeBitmaps objectForKey:layer])->key = key;
            }
        } else {
            if (!clippedDrawable && !rebuild && !needsRaster(layer)) continue;
            if (!pw || !ph || !(context = planeContext(layer,pw,ph))) { rendering = NO; return NO; }
            CGContextSaveGState(context);
            CGContextRef previous = bitmap; bitmap = context;
            CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,scale,-scale);
            CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
            CGImageRef image = NULL;
            if (clippedDrawable) {
                // The plane bitmap covers the intersection, but texture coordinates
                // still span the original drawable. Child layers are separate planes.
                image = (__bridge CGImageRef)ipa_drawable_image((CAMetalLayer *)layer);
                if (image) {
                    CGContextTranslateCTM(context,CGRectGetMinX(drawableFrame),CGRectGetMaxY(drawableFrame));
                    CGContextScaleCTM(context,1,-1);
                    CGContextDrawImage(context,(CGRect){CGPointZero,drawableFrame.size},image);
                }
            } else renderOverlay(layer,root);
            bitmap = previous;
            CGContextRestoreGState(context);
            if (clippedDrawable && !image) { rendering = NO; return NO; }
        }
        plane->bitmap = (IPAMetalOverlayBitmap){(uintptr_t)CGBitmapContextGetData(context),(uint32_t)pw,(uint32_t)ph};
    }
    const BOOL success = ipa_present_overlay_layers(textures,planes);
    if (success) {
        cachedPlaneItems = [items copy]; cachedPlaneBounds = bounds; cachedPlaneScale = scale;
        modelDirty = NO; cachedOverlayDrawable = nil; [changedLayers removeAllObjects];
    }
    rendering = NO;
    return success;
}

static void present(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info) {
    if (!dirty || rendering) return;
    dirty = NO;
    NSArray<UIWindow *> *windows = ipa_visible_windows();
    if (!windows.count) { base = nil; cachedPlaneItems = nil; ipa_select_metal_base(nil); return; }
    CALayer *metal = nil;
    UIWindow *current = windows.firstObject;
    for (UIWindow *w in windows) {
        metal = visibleMetal(w.layer);
        if (metal) { current = w; break; }
    }
    if (base != current) {
        base = current;
        ipa_pointer_window_committed(current);
    }
    if (ipa_select_metal_base((CAMetalLayer *)metal)) { cachedPlaneItems = nil; overlayDirty = modelDirty = YES; }
    CALayer *root = current.layer;
    // Windows in front of the drawable are part of the overlay.
    NSArray<UIWindow *> *front = [windows subarrayWithRange:NSMakeRange([windows indexOfObject:current] + 1, windows.count - [windows indexOfObject:current] - 1)];
    NSMutableArray *layers = metal ? [layersAbove(metal,root) mutableCopy] : nil;
    const NSUInteger inside = layers.count;
    for (UIWindow *w in front) if (w.alpha > 0) [layers addObject:w.layer];
    if (metal && !layers.count) {
        cachedPlaneItems = nil;
        if (overlayRoots.count) ipa_bridge(10,0,0,0);
        overlayRoots = nil;
        overlayDirty = NO;
        modelDirty = YES;
        cachedOverlayDrawable = nil;
        return;
    }
    if (metal && !overlayDirty && [overlayRoots isEqualToArray:layers]) return;
    if (![overlayRoots isEqualToArray:layers]) modelDirty = YES;
    overlayRoots = layers;
    overlayDirty = NO;
    // A last, full-frame Metal plane can stay on the GPU, above a cached
    // QuartzCore bitmap. Other orderings retain the complete bitmap path.
    CAMetalLayer *direct = nil;
    NSUInteger directIndex = NSNotFound;
    if (metal) for (NSUInteger i = 0; i < layers.count; ++i) {
        if (emptyLayerTree(layers[i])) continue;
        if (direct) { direct = nil; break; }
        if (i < inside) {
            direct = plainFullFrameDrawable(layers[i],root);
            if (direct) {
                for (CALayer *p = ((CALayer *)layers[i]).superlayer; p; p = p.superlayer) {
                    if (p.hidden || p.opacity != 1 || p.mask || p.geometryFlipped ||
                        !CATransform3DIsAffine(p.transform) || !CATransform3DIsIdentity(p.sublayerTransform) ||
                        (p.masksToBounds && (p.cornerRadius || !CGRectContainsRect(CGRectApplyAffineTransform(p.bounds,toRoot(p,root)),root.bounds)))) {
                        direct = nil; break;
                    }
                    if (p == root) break;
                }
                directIndex = i;
            }
        }
        // A second drawable below this one would also need an independently
        // changing snapshot; the one-plane fast path cannot cache it.
        if (!direct && visibleMetal(layers[i])) break;
    }
    if (direct && !ipa_can_present_overlay_texture(direct)) direct = nil;
    if (direct) for (CALayer *layer in layers) if (hasBackdrop(layer)) { direct = nil; break; }
    if (direct && direct == cachedOverlayDrawable && !modelDirty) {
        if (ipa_present_overlay_texture(direct,NULL)) return;
    }
    if (metal && root.bounds.size.width > 0) targetScale = ((CAMetalLayer *)metal).drawableSize.width / root.bounds.size.width;
    if (!direct && metal && ((CAMetalLayer *)metal).device && presentOverlayPlanes(layers,root)) return;
    cachedPlaneItems = nil;
    const CGRect bounds = current.bounds;
    const CGFloat scale = current.screen.scale;
    const CGFloat wp = bounds.size.width * scale, hp = bounds.size.height * scale;
    if (!isfinite(wp) || !isfinite(hp) || wp < 1 || hp < 1 || wp > 16384 || hp > 16384) {
        unsupported("UIWindow bitmap dimensions"); return;
    }
    const size_t w = (size_t)llround(wp), h = (size_t)llround(hp);
    if (!bitmap || CGBitmapContextGetWidth(bitmap) != w || CGBitmapContextGetHeight(bitmap) != h) {
        if (bitmap) CGContextRelease(bitmap);
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        bitmap = CGBitmapContextCreate(NULL, w, h, 8, w*4, space,
                                       kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(space);
        if (!bitmap) { unsupported("UIWindow CGBitmapContextCreate"); return; }
    }
    rendering = YES;
    CGContextClearRect(bitmap, CGRectMake(0, 0, w, h));
    CGContextSaveGState(bitmap);
    CGContextTranslateCTM(bitmap, 0, h);
    CGContextScaleCTM(bitmap, scale, -scale);
    CGContextTranslateCTM(bitmap, -bounds.origin.x, -bounds.origin.y);
    if (metal) {
        for (NSUInteger i = 0; i < inside; ++i) {
            if (direct && (i == directIndex || emptyLayerTree(layers[i]))) continue;
            renderOverlay(layers[i],root);
        }
    } else [root renderInContext:bitmap];
    for (UIWindow *w in front) if (!direct || !emptyLayerTree(w.layer)) renderWindow(w,current);
    CGContextRestoreGState(bitmap);
    if (direct) {
        IPAMetalOverlayBitmap background = {(uintptr_t)CGBitmapContextGetData(bitmap),(uint32_t)w,(uint32_t)h};
        if (ipa_present_overlay_texture(direct,&background)) {
            cachedOverlayDrawable = direct;
            modelDirty = NO;
            rendering = NO;
            return;
        }
        // The drawable changed after the eligibility check. Complete the
        // bitmap with that last visible plane before publishing the fallback.
        CGContextSaveGState(bitmap);
        CGContextTranslateCTM(bitmap,0,h);
        CGContextScaleCTM(bitmap,scale,-scale);
        CGContextTranslateCTM(bitmap,-bounds.origin.x,-bounds.origin.y);
        renderOverlay(layers[directIndex],root);
        CGContextRestoreGState(bitmap);
    }
    cachedOverlayDrawable = nil;
    modelDirty = NO;
    ipa_bridge(metal ? 10 : 6, (uintptr_t)CGBitmapContextGetData(bitmap), w, h);
    rendering = NO;
}

static void observeWindows(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        windowClass = objc_lookUpClass("UIWindow");
        Method draw = class_getInstanceMethod(objc_lookUpClass("UIView"),@selector(drawViewHierarchyInRect:afterScreenUpdates:));
        currentGraphicsContext = dlsym(RTLD_DEFAULT,"UIGraphicsGetCurrentContext");
        if (draw && currentGraphicsContext) originalHierarchyDrawing = method_setImplementation(draw,(IMP)drawHierarchy);
        changedLayers = [NSHashTable weakObjectsHashTable];
        if (![windowClass respondsToSelector:@selector(allWindowsIncludingInternalWindows:onlyVisibleWindows:)]) {
            unsupported("+[UIWindow allWindowsIncludingInternalWindows:onlyVisibleWindows:]"); return;
        }
        SEL sel = sel_registerName("_didCommitLayer:");
        Method commit = class_getInstanceMethod(CALayer.class, sel);
        if (!commit) { unsupported("-[CALayer _didCommitLayer:]"); return; }
        g_layer_commit = method_setImplementation(commit, (IMP)didCommitLayer);
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:@"UIWindowDidBecomeVisibleNotification" object:nil queue:nil
            usingBlock:^(NSNotification *note) {
                if (![NSThread isMainThread]) { unsupported("UIWindow visibility off main thread"); return; }
                static NSInteger count;
                objc_setAssociatedObject(note.object, &shown, @(++count), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                ipa_observe_pointer();
                dirty = YES;
                present(NULL, 0, NULL);
            }];
        for (NSString *name in @[@"UIWindowDidBecomeHiddenNotification", @"UIWindowDidBecomeKeyNotification"]) // the front window changes
            [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) { dirty = YES; }];
        CFRunLoopObserverRef obs = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting | kCFRunLoopExit,
                                                            true, INT_MAX, present, NULL);
        CFRunLoopAddObserver(CFRunLoopGetMain(), obs, kCFRunLoopCommonModes);
        CFRelease(obs);
    });
}

static id remoteContextWithOptions(id self, SEL cmd, NSDictionary *options) {
    id context = ((id (*)(id, SEL, NSDictionary *))g_local_context)(self, sel_registerName("localContextWithOptions:"), options);
    if (context && [NSThread isMainThread] && ipa_bridge(5, 0, 0, 0)) observeWindows();
    return context;
}

void ipa_install_context(void) {
    Class context = objc_lookUpClass("CAContext");
    if (!context) return; // a process without QuartzCore
    Method remote = class_getClassMethod(context, sel_registerName("remoteContextWithOptions:"));
    Method local = class_getClassMethod(context, sel_registerName("localContextWithOptions:"));
    if (!remote || !local) {
        ipa_bridge(2, (uintptr_t)"+[CAContext remoteContextWithOptions:/localContextWithOptions:]", 0, 0);
        __builtin_trap();
    }
    g_local_context = method_getImplementation(local);
    method_setImplementation(remote, (IMP)remoteContextWithOptions);
}
