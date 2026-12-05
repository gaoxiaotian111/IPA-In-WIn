#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        MTLSamplerDescriptor *sampler = [MTLSamplerDescriptor new];
        sampler.minFilter = sampler.magFilter = MTLSamplerMinMagFilterLinear;
        sampler.mipFilter = MTLSamplerMipFilterLinear;
        sampler.maxAnisotropy = 4;
        sampler.sAddressMode = MTLSamplerAddressModeRepeat;
        sampler.tAddressMode = MTLSamplerAddressModeMirrorRepeat;
        sampler.rAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sampler.borderColor = MTLSamplerBorderColorOpaqueWhite;
        sampler.compareFunction = MTLCompareFunctionLessEqual;
        sampler.label = @"sampler A";
        id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:sampler];
        sampler.label = @"sampler B";
        if (s.device != dev || ![s.label isEqualToString:@"sampler A"] ||
            ![s conformsToProtocol:@protocol(MTLSamplerState)]) return 1;
        // Immutable sampler objects preserve every legal SDK filter choice
        // even on a host that has to materialize some filters at draw time.
        for (NSUInteger min = 0; min < 2; ++min) for (NSUInteger mag = 0; mag < 2; ++mag) {
            for (NSUInteger mip = 0; mip < 3; ++mip) {
                sampler.minFilter = min;
                sampler.magFilter = mag;
                sampler.mipFilter = mip;
                id<MTLSamplerState> variant = [dev newSamplerStateWithDescriptor:sampler];
                if (variant.device != dev || ![variant.label isEqual:@"sampler B"]) return 8;
            }
        }
        MTLDepthStencilDescriptor *depth = [MTLDepthStencilDescriptor new];
        depth.depthCompareFunction = MTLCompareFunctionGreaterEqual;
        depth.depthWriteEnabled = YES;
        MTLStencilDescriptor *stencil = [MTLStencilDescriptor new];
        stencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        stencil.depthStencilPassOperation = MTLStencilOperationReplace;
        stencil.readMask = 0x5a;
        depth.frontFaceStencil = stencil;
        depth.label = @"depth A";
        id<MTLDepthStencilState> d = [dev newDepthStencilStateWithDescriptor:depth];
        depth.label = @"depth B";
        if (d.device != dev || ![d.label isEqualToString:@"depth A"] ||
            ![d conformsToProtocol:@protocol(MTLDepthStencilState)]) return 2;
        id<MTLCommandQueue> q = [dev newCommandQueueWithMaxCommandBufferCount:1];
        id<MTLCommandBuffer> first = [q commandBuffer];
        dispatch_semaphore_t started = dispatch_semaphore_create(0), done = dispatch_semaphore_create(0);
        __block BOOL ok;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            dispatch_semaphore_signal(started);
            id<MTLCommandBuffer> second = [q commandBufferWithUnretainedReferences];
            ok = second && !second.retainedReferences;
            [second commit];
            dispatch_semaphore_signal(done);
        });
        if (!first.retainedReferences || dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 2*NSEC_PER_SEC))) return 3;
        if (!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20*NSEC_PER_MSEC))) return 4;
        [first commit];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2*NSEC_PER_SEC)) || !ok) return 5;
        id<MTLBuffer> buffer = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(buffer.contents, 0xbb, 16);
        if ([buffer setPurgeableState:MTLPurgeableStateVolatile] != MTLPurgeableStateNonVolatile ||
            [buffer setPurgeableState:MTLPurgeableStateKeepCurrent] != MTLPurgeableStateVolatile ||
            [buffer setPurgeableState:MTLPurgeableStateNonVolatile] != MTLPurgeableStateVolatile ||
            ((uint8_t *)buffer.contents)[15] != 0xbb ||
            [buffer setPurgeableState:MTLPurgeableStateEmpty] != MTLPurgeableStateNonVolatile ||
            [buffer setPurgeableState:MTLPurgeableStateNonVolatile] != MTLPurgeableStateEmpty) return 6;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:2 height:2 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if ([tex setPurgeableState:MTLPurgeableStateEmpty] != MTLPurgeableStateNonVolatile ||
            [tex setPurgeableState:MTLPurgeableStateNonVolatile] != MTLPurgeableStateEmpty) return 7;
        [tex replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:buffer.contents bytesPerRow:8];
        id<MTLCommandBuffer> optimize = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [optimize blitCommandEncoder];
        [blit optimizeContentsForGPUAccess:tex];
        [blit optimizeContentsForGPUAccess:tex slice:0 level:0];
        [blit endEncoding];
        [optimize commit];
        [optimize waitUntilCompleted];
        uint8_t readback[16];
        [tex getBytes:readback bytesPerRow:8 fromRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0];
        if (memcmp(readback, buffer.contents, 16)) return 8;
        puts("Metal sampler/depth states, descriptor label snapshots, one-slot queue and GPU retirement passed");
        return 0;
    }
}
