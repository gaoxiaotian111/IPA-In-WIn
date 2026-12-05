#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm_sRGB
            width:4 height:4 mipmapped:YES];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [device newTextureWithDescriptor:d];
        MTLRegion region = MTLRegionMake2D(0,0,2,2);
        const uint8_t src[] = {10,128,0xac,0xac,64,255};
        uint8_t readback[6] = {0,0,0xac,0xac,0,0};
        [texture replaceRegion:region mipmapLevel:1 withBytes:src bytesPerRow:4];
        [texture getBytes:readback bytesPerRow:4 fromRegion:region mipmapLevel:1];
        if (memcmp(src,readback,sizeof(src))) return 1;

        id<MTLBuffer> bytes = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(bytes.contents,0xac,32);
        id<MTLTexture> copy = [device newTextureWithDescriptor:d];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0)
            sourceSize:MTLSizeMake(2,2,1) toBuffer:bytes destinationOffset:4 destinationBytesPerRow:4 destinationBytesPerImage:8];
        [blit endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
        if (memcmp((uint8_t*)bytes.contents+4,src,6)) return 2;
        cmd = [queue commandBuffer]; blit = [cmd blitCommandEncoder];
        [blit copyFromBuffer:bytes sourceOffset:4 sourceBytesPerRow:4 sourceBytesPerImage:8 sourceSize:MTLSizeMake(2,2,1)
            toTexture:copy destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding]; [cmd commit]; [cmd waitUntilCompleted];

        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = copy;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.5,0.7,0.8,0.2);
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        cmd = [queue commandBuffer]; [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
        [cmd commit]; [cmd waitUntilCompleted];
        uint8_t clear = 0;
        [copy getBytes:&clear bytesPerRow:1 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
        if (clear != 187 && clear != 188) return 3;

        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void probe(texture2d<float,access::sample> t [[texture(0)]], sampler s [[sampler(0)]], "
            "device float4 *out [[buffer(0)]], uint3 p [[thread_position_in_grid]]) { "
            "out[p.x]=t.sample(s,float2((p.x+0.5)/2,0.25),level(1)); "
            "out[p.x+2]=t.sample(s,float2(0.5,0.25),level(1)); out[p.x+4]=t.sample(s,float2(0.5),level(0)); }";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"probe"] error:&error];
        if (!pipeline) return 4;
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLBuffer> samples = [device newBufferWithLength:6*16 options:MTLResourceStorageModeShared];
        cmd = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:pipeline]; [enc setTexture:copy atIndex:0];
        [enc setSamplerState:[device newSamplerStateWithDescriptor:sd] atIndex:0]; [enc setBuffer:samples offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
        const float *p = samples.contents;
        const float dark = 10.f/(255*12.92f), mid = powf((128.f/255+0.055f)/1.055f,2.4f);
        const float expected[] = {dark,mid,(dark+mid)/2,(dark+mid)/2,0.5f,0.5f};
        for (unsigned i=0; i<6; ++i,p+=4) {
            if (!(fabsf(p[0]-expected[i]) < 0.005f && p[1]==0 && p[2]==0 && p[3]==1)) {
                printf("sample %u: %f %f %f %f\n",i,p[0],p[1],p[2],p[3]); return 5;
            }
        }
        puts("R8 sRGB padded transfers, mip samples, linear filtering and render clear verified");
    }
    return 0;
}
