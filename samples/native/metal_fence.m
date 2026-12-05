#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> src = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> dst = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
        MTLCommandBufferDescriptor *descriptor = [MTLCommandBufferDescriptor new];
        id<MTLCommandBuffer> first = [queue commandBufferWithDescriptor:descriptor];
        descriptor.retainedReferences = NO;
        id<MTLCommandBuffer> second = [queue commandBufferWithDescriptor:descriptor];
        descriptor.retainedReferences = YES;
        if (!first || !second || !first.retainedReferences || second.retainedReferences ||
            first.errorOptions != MTLCommandBufferErrorOptionNone || second.errorOptions != MTLCommandBufferErrorOptionNone) return 10;
        [first enqueue];
        if (first.status != MTLCommandBufferStatusEnqueued) return 1;
        id<MTLBlitCommandEncoder> fill = [first blitCommandEncoder];
        [fill fillBuffer:src range:NSMakeRange(0, 32) value:0x4a];
        [fill endEncoding];
        id<MTLBlitCommandEncoder> copy = [second blitCommandEncoder];
        [copy copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:32];
        [copy endEncoding];
        dispatch_semaphore_t entered = dispatch_semaphore_create(0), leave = dispatch_semaphore_create(0);
        __block unsigned scheduled = 0, completed = 0;
        [second addScheduledHandler:^(id<MTLCommandBuffer> cb) {
            if (cb == second && cb.status == MTLCommandBufferStatusScheduled) scheduled = 1;
        }];
        [second addScheduledHandler:^(id<MTLCommandBuffer> cb) {
            if (scheduled == 1 && cb == second) scheduled = 2;
        }];
        [second addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            if (cb.status == MTLCommandBufferStatusCompleted && !cb.error &&
                ((const uint8_t *)dst.contents)[31] == 0x4a) completed = 1;
            dispatch_semaphore_signal(entered);
            dispatch_semaphore_wait(leave, dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC));
        }];
        [second addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            if (cb == second && completed == 1) completed = 2;
        }];
        [second commit];
        if (second.status != MTLCommandBufferStatusCommitted) return 2;
        [first commit];
        [second waitUntilScheduled];
        if (scheduled != 2 || dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC))) return 3;
        dispatch_semaphore_t returned = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            [second waitUntilCompleted];
            dispatch_semaphore_signal(returned);
        });
        if (!dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 20*NSEC_PER_MSEC))) return 4;
        dispatch_semaphore_signal(leave);
        if (dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC)) || completed != 2) return 5;
        [first waitUntilCompleted];
        for (unsigned i=0; i<32; ++i) if (((uint8_t*)dst.contents)[i] != 0x4a) return 6;
        puts("Metal fences: enqueue order, scheduled handlers, GPU copy, callback completion and cross-thread waiter verified");
    }
    return 0;
}
