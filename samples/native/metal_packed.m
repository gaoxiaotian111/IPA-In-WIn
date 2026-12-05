#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void copyColor(texture2d<float,access::sample> image [[texture(0)]],"
            "texture2d<float,access::write> output [[texture(1)]], sampler s [[sampler(0)]],"
            "uint3 p [[thread_position_in_grid]]) { output.write(image.sample(s,float2(0.75,0.75),level(0)),p.xy); }";
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"copyColor"]
                                                                                     error:&error];
        if (!pipeline) { printf("packed sampling pipeline: %s\n",error.localizedDescription.UTF8String); return 1; }
        MTLPixelFormat formats[] = {MTLPixelFormatB5G6R5Unorm, MTLPixelFormatA1BGR5Unorm,
                                    MTLPixelFormatABGR4Unorm, MTLPixelFormatBGR5A1Unorm};
        uint16_t words[] = {0xfc01,0x127a,0x197a,0xed43};
        const uint8_t rgba[][4] = {{255,130,8,255},{16,74,239,0},{17,153,119,170},{222,82,25,255}};
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:1 height:1 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> output = [device newTextureWithDescriptor:desc];
        for (unsigned i = 0; i < 4; ++i) {
            desc.width = desc.height = 2;
            desc.usage = MTLTextureUsageShaderRead;
            desc.pixelFormat = formats[i];
            id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
            uint16_t pixels[] = {1,2,0xbeef,3,words[i],0xfeed};
            uint16_t actual[] = {0,0,0xbeef,0,0,0xfeed};
            [texture replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:pixels bytesPerRow:6];
            [texture getBytes:actual bytesPerRow:6 fromRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0];
            if (memcmp(pixels,actual,sizeof(actual))) return 2;
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:pipeline];
            [enc setTexture:texture atIndex:0];
            [enc setTexture:output atIndex:1];
            [enc setSamplerState:sampler atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
            uint8_t sampled[4];
            [output getBytes:sampled bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
            printf("format %lu RGBA %u/%u/%u/%u\n",(unsigned long)formats[i],sampled[0],sampled[1],sampled[2],sampled[3]);
            for (unsigned c = 0; c < 4; ++c) if (abs((int)sampled[c]-rgba[i][c]) > 1) return 3;
        }
        puts("four packed 16-bit formats verified by GPU samples and padded readback");
    }
    return 0;
}
