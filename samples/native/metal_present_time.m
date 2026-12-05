#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.drawableSize = CGSizeMake(8, 8);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        CFTimeInterval previous = 0;
        for (NSUInteger i=0; i<3; ++i) {
            id<CAMetalDrawable> drawable = layer.nextDrawable;
            if (!drawable || drawable.presentedTime != 0) return 1;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = drawable.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(i==0, i==1, i==2, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
            dispatch_semaphore_t observed = dispatch_semaphore_create(0);
            __block CFTimeInterval reported;
            [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                if (shown == drawable) reported = shown.presentedTime;
                dispatch_semaphore_signal(observed);
            }];
            CFTimeInterval now = CACurrentMediaTime();
            CFTimeInterval deadline = i==1 ? previous + 0.12 : i==2 ? now + 0.08 : now;
            if (i==2) [cb presentDrawable:drawable atTime:deadline];
            else [cb presentDrawable:drawable afterMinimumDuration:0.12];
            [cb commit];
            [cb waitUntilCompleted];
            if (dispatch_semaphore_wait(observed, dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC))) return 2;
            if (reported != drawable.presentedTime || reported < deadline-0.000002 ||
                reported > CACurrentMediaTime()+0.000002 || reported <= previous) return 3;
            printf("frame %lu at %.6f deadline %.6f\n", (unsigned long)i, reported, deadline);
            previous = reported;
        }
        puts("three DXGI presents, minimum spacing, absolute deadline and drawable callbacks verified");
    }
    return 0;
}
