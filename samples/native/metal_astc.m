#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

// ASTC LDR void-extent blocks with UNORM16 color channels. All 49 GPU
// samples exercise a 7 by 7 image with four independently colored 6x6 blocks.
static void block(uint8_t *dst, uint8_t red, uint8_t green, uint8_t blue) {
    memset(dst, 255, 16);
    dst[0] = 0xfc;
    dst[1] = 0xfd;
    dst[8] = dst[9] = red;
    dst[10] = dst[11] = green;
    dst[12] = dst[13] = blue;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_6x6_LDR
            width:7 height:7 mipmapped:YES];
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = 2;
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        if (!texture || texture.pixelFormat != MTLPixelFormatASTC_6x6_LDR) return 1;
        uint8_t src[2][48], out[2][55], blue[16], white[16];
        memset(src, 0x99, sizeof src);
        block(src[0],255,255,0); block(src[0]+16,0,255,0);
        block(src[1],255,0,0); block(src[1]+16,0,0,0);
        block(blue,0,0,255); block(white,255,255,255);
        MTLRegion whole = MTLRegionMake2D(0,0,7,7);
        [texture replaceRegion:whole mipmapLevel:0 slice:1 withBytes:src bytesPerRow:48 bytesPerImage:0];
        [texture replaceRegion:MTLRegionMake2D(6,6,1,1) mipmapLevel:0 slice:1 withBytes:blue bytesPerRow:16 bytesPerImage:0];
        [texture replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:2 slice:0 withBytes:white bytesPerRow:16 bytesPerImage:0];
        memset(out, 0xa7, sizeof out);
        [texture getBytes:out bytesPerRow:sizeof out[0] bytesPerImage:0 fromRegion:whole mipmapLevel:0 slice:1];
        memcpy(src[1]+16, blue, sizeof blue);
        for (unsigned y = 0; y < 2; ++y) {
            if (memcmp(out[y], src[y], 32)) return 2;
            for (unsigned x = 32; x < sizeof out[y]; ++x) if (out[y][x] != 0xa7) return 3;
        }
        [texture getBytes:out bytesPerRow:16 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:2];
        if (memcmp(out, white, sizeof white)) return 4;

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        if (argc == 2 && !strcmp(argv[1], "blit")) {
            id<MTLBuffer> bytes = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
            id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
            [encoder copyFromBuffer:bytes sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:64
                sourceSize:MTLSizeMake(7,7,1) toTexture:texture destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            return 5;
        }
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void sampleBlocks(texture2d_array<float,access::sample> image [[texture(0)]],"
            "texture2d<float,access::write> output [[texture(1)]], sampler s [[sampler(0)]],"
            "uint3 p [[thread_position_in_grid]]) { output.write(image.sample(s,(float2(p.xy) + 0.5) / 7.0,1,level(0)),p.xy); }";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> pipeline = lib ? [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sampleBlocks"] error:&error] : nil;
        if (!pipeline) { printf("ASTC sampling shader: %s\n", error.localizedDescription.UTF8String); return 6; }
        MTLTextureDescriptor *target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:7 height:7 mipmapped:NO];
        target.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> output = [device newTextureWithDescriptor:target];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0]; [encoder setTexture:output atIndex:1];
        [encoder setSamplerState:[device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(7,7,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding]; [commands commit]; [commands waitUntilCompleted];
        uint8_t pixels[7][7][4];
        [output getBytes:pixels bytesPerRow:sizeof pixels[0] fromRegion:whole mipmapLevel:0];
        for (unsigned y = 0; y < 7; ++y) for (unsigned x = 0; x < 7; ++x) {
            uint8_t expected[4] = {x < 6 ? 255 : 0, y < 6 ? 255 : 0, x == 6 && y == 6 ? 255 : 0, 255};
            if (memcmp(pixels[y][x], expected, 4)) return 7;
        }
        // Copies of complete blocks into a smaller texture, as games do when they
        // drop or add mip levels: the last levels are smaller than one block.
        MTLTextureDescriptor *small = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_8x8_sRGB width:16 height:16 mipmapped:YES];
        id<MTLTexture> all = [device newTextureWithDescriptor:small];
        small.width = small.height = 8;
        small.mipmapLevelCount = 4;
        id<MTLTexture> half = [device newTextureWithDescriptor:small], loaded = [device newTextureWithDescriptor:small];
        uint8_t levels[4][16];
        id<MTLBuffer> bytes = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        for (unsigned i = 0; i < 4; ++i) {
            block(levels[i], 60 * i, 255, 10 * i);
            memcpy((uint8_t *)bytes.contents + i * 16, levels[i], 16);
            [all replaceRegion:MTLRegionMake2D(0,0,8 >> i,8 >> i) mipmapLevel:i + 1 withBytes:levels[i] bytesPerRow:16];
        }
        commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        for (unsigned i = 0; i < 4; ++i) {
            [blit copyFromTexture:all sourceSlice:0 sourceLevel:i + 1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                        toTexture:half destinationSlice:0 destinationLevel:i destinationOrigin:MTLOriginMake(0,0,0)];
            [blit copyFromBuffer:bytes sourceOffset:i * 16 sourceBytesPerRow:16 sourceBytesPerImage:16 sourceSize:MTLSizeMake(8,8,1)
                       toTexture:loaded destinationSlice:0 destinationLevel:i destinationOrigin:MTLOriginMake(0,0,0)];
        }
        [blit endEncoding]; [commands commit]; [commands waitUntilCompleted];
        source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void levels(texture2d<float,access::sample> a [[texture(0)]], texture2d<float,access::sample> b [[texture(1)]],"
            "device float4 *o [[buffer(0)]], sampler s [[sampler(0)]], uint i [[thread_position_in_grid]]) {"
            "o[2 * i] = a.sample(s, float2(0.9), level(i)); o[2 * i + 1] = b.sample(s, float2(0.9), level(i)); }";
        pipeline = [device newComputePipelineStateWithFunction:[[device newLibraryWithSource:source options:nil error:&error] newFunctionWithName:@"levels"] error:&error];
        if (!pipeline) { printf("level shader: %s\n", error.localizedDescription.UTF8String); return 8; }
        MTLSamplerDescriptor *by_level = [MTLSamplerDescriptor new];
        by_level.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLBuffer> colors = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
        commands = [queue commandBuffer];
        encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:half atIndex:0]; [encoder setTexture:loaded atIndex:1]; [encoder setBuffer:colors offset:0 atIndex:0];
        [encoder setSamplerState:[device newSamplerStateWithDescriptor:by_level] atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding]; [commands commit]; [commands waitUntilCompleted];
        const float *color = colors.contents;
        for (unsigned i = 0; i < 8; ++i) {
            const float red = 60 * (i / 2) / 255.f, linear = red <= 0.04045f ? red / 12.92f : powf((red + 0.055f) / 1.055f, 2.4f);
            if (fabsf(color[4 * i] - linear) > 0.002f || color[4 * i + 1] != 1 || color[4 * i + 3] != 1) { printf("level %u: %f, not %f\n", i / 2, color[4 * i], linear); return 9; }
        }
        puts("ASTC 6x6 LDR: 49 GPU samples, edge block update, padded compressed readback, mip and slice verified");
        return 0;
    }
}
