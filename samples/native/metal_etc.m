#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void channel(uint8_t *out, uint8_t base) {
    out[0] = base;
    out[1] = 0; // table 0, multiplier zero has unit scale in EAC R11
    uint64_t selectors = 0;
    for (unsigned x = 0; x < 4; ++x)
        for (unsigned y = 0; y < 4; ++y)
            selectors = (selectors << 3) | ((x + 3*y) & 7);
    for (unsigned i = 0; i < 6; ++i) out[2+i] = selectors >> (40-8*i);
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        NSError *error = nil;
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void readPixels(texture2d<float,access::sample> image [[texture(0)]],"
            "device float4 *out [[buffer(0)]], sampler s [[sampler(0)]],uint3 p [[thread_position_in_grid]]) {"
            "out[5*p.y+p.x]=image.sample(s,(float2(p.xy)+0.5)/float2(5,3),level(0)); }";
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"readPixels"] error:&error];
        if (!pipeline) return 1;
        const unsigned formats[] = {170,172,174,176,178,179,180,181,182,183};
        for (unsigned i = 0; i < sizeof(formats)/sizeof(formats[0]); ++i) {
            const unsigned f = formats[i];
            MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:5 height:3 mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
            if (!texture || texture.pixelFormat != f) return 2;
            unsigned bytes = f >= 174 && f <= 179 ? 16 : 8;
            uint8_t src[40] = {}, got[40];
            for (unsigned j = 0; j < 2; ++j) {
                uint8_t *b = src + j*bytes;
                if (f < 178) {
                    channel(b, f == 172 || f == 176 ? (j ? 20 : 128) : (j ? 20 : 100));
                    if (bytes == 16) channel(b+8, 40);
                } else {
                    if (f < 180) { b[0] = 128; b += 8; }
                    if (f >= 182) {
                        // First block is opaque differential, second uses transparent selector 2.
                        b[0] = b[1] = b[2] = 0x78;
                        if (j) b[4] = b[5] = 0xff;
                        else b[3] = 2;
                    } else b[0] = b[1] = b[2] = j ? 0x33 : 0x77;
                }
            }
            MTLRegion region = MTLRegionMake2D(0,0,5,3);
            [texture replaceRegion:region mipmapLevel:0 withBytes:src bytesPerRow:sizeof(src)];
            memset(got, 0xac, sizeof(got));
            [texture getBytes:got bytesPerRow:sizeof(got) fromRegion:region mipmapLevel:0];
            if (memcmp(got, src, 2*bytes) || got[2*bytes] != 0xac) return 3;
            id<MTLTexture> copied = [device newTextureWithDescriptor:desc];
            id<MTLBuffer> packed = [device newBufferWithLength:80 options:MTLResourceStorageModeShared];
            uint8_t *packed_bytes = packed.contents;
            memset(packed_bytes, 0xac, 80);
            memcpy(packed_bytes, src, 2*bytes);
            id<MTLCommandBuffer> transfer = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [transfer blitCommandEncoder];
            [blit copyFromBuffer:packed sourceOffset:0 sourceBytesPerRow:2*bytes sourceBytesPerImage:2*bytes
                sourceSize:MTLSizeMake(5,3,1) toTexture:copied destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [blit copyFromTexture:copied sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                sourceSize:MTLSizeMake(5,3,1) toBuffer:packed destinationOffset:40 destinationBytesPerRow:2*bytes destinationBytesPerImage:2*bytes];
            [blit endEncoding]; [transfer commit]; [transfer waitUntilCompleted];
            if (memcmp(packed_bytes + 40, src, 2*bytes) || packed_bytes[40+2*bytes] != 0xac) return 5;
            id<MTLBuffer> sampled = [device newBufferWithLength:15*16 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:pipeline]; [enc setTexture:copied atIndex:0];
            [enc setBuffer:sampled offset:0 atIndex:0]; [enc setSamplerState:sampler atIndex:0];
            [enc dispatchThreads:MTLSizeMake(5,3,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
            const float *actual = sampled.contents;
            for (unsigned y = 0; y < 3; ++y) for (unsigned x = 0; x < 5; ++x) {
                float expected[4] = {0,0,0,1};
                if (f < 178) {
                    const int modifier[] = {-3,-6,-9,-15,2,5,8,14};
                    const int m = modifier[((x%4) + 3*y) & 7];
                    const int signed_channel = f == 172 || f == 176;
                    const int red = x == 4 ? 20 : signed_channel ? -127 : 100;
                    expected[0] = signed_channel ? fmaxf(-1,(8*red+m)/1023.f) : (8*red+4+m)/2047.f;
                    if (bytes == 16) expected[1] = signed_channel ? (320+m)/1023.f : (324+m)/2047.f;
                } else {
                    float c = (f >= 182 ? (x == 4 ? 0 : 125) : x == 4 ? 53 : 121)/255.f;
                    if (f & 1) c = c <= 0.04045f ? c/12.92f : powf((c+0.055f)/1.055f,2.4f);
                    expected[0] = expected[1] = expected[2] = c;
                    expected[3] = f < 180 ? 128/255.f : f >= 182 && x == 4 ? 0 : 1;
                }
                for (unsigned k = 0; k < 4; ++k) if (!(fabsf(*actual++ - expected[k]) < (f < 178 ? 0.00006f : 0.001f))) {
                    printf("format %u pixel %u,%u channel %u got %f expected %f\n",f,x,y,k,actual[-1],expected[k]);
                    return 4;
                }
            }
        }
        puts("ten ETC2/EAC formats, 150 GPU pixels, edge blocks and compressed bytes verified");
    }
    return 0;
}
