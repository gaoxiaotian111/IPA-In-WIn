#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        uint8_t initial[128], expected[128];
        for (unsigned i=0;i<128;++i) initial[i] = i;
        id<MTLBuffer> input = [dev newBufferWithBytes:initial length:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> private = [dev newBufferWithLength:128 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> output = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        memset(output.contents,0xcf,128);
        memset(expected,0xcf,128);
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
        d.textureType = MTLTextureType2DArray; d.arrayLength = 2;
        d.storageMode = MTLStorageModePrivate; d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:d];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
        [enc copyFromBuffer:input sourceOffset:0 toBuffer:private destinationOffset:0 size:128];
        [enc copyFromBuffer:private sourceOffset:4 sourceBytesPerRow:20 sourceBytesPerImage:0 sourceSize:MTLSizeMake(3,2,1)
              toTexture:tex destinationSlice:1 destinationLevel:1 destinationOrigin:MTLOriginMake(1,1,0) options:MTLBlitOptionNone];
        [enc copyFromTexture:tex sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(1,1,0) sourceSize:MTLSizeMake(3,2,1)
              toBuffer:output destinationOffset:8 destinationBytesPerRow:24 destinationBytesPerImage:0];
        [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
        memcpy(expected+8,initial+4,12); memcpy(expected+32,initial+24,12);
        if (memcmp(expected,output.contents,128)) return 1;
        d.textureType = MTLTextureType2D; d.arrayLength=1; d.width=16; d.height=8;
        d.pixelFormat = MTLPixelFormatPVRTC_RGBA_4BPP;
        tex = [dev newTextureWithDescriptor:d];
        cmd = [queue commandBuffer]; enc = [cmd blitCommandEncoder];
        [enc copyFromBuffer:input sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:0 sourceSize:MTLSizeMake(16,8,1)
              toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0) options:MTLBlitOptionRowLinearPVRTC];
        [enc copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,8,1)
              toBuffer:output destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:0 options:MTLBlitOptionNone];
        [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
        // 4 x 2 words; Y is the low Morton bit. Compare each original word.
        const unsigned linearForTwiddled[8] = {0,4,1,5,2,6,3,7};
        for (unsigned i=0;i<8;++i)
            if (memcmp((const uint8_t*)output.contents+i*8,initial+linearForTwiddled[i]*8,8)) return 2;
        puts("Metal texture blit ordered shared/private buffers, padded subregion and PVRTC Morton words verified");
        return 0;
    }
}
