#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:4 height:4 mipmapped:NO];
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = 4;
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msaa = [device newTextureWithDescriptor:d];
        d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = 3;
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> result = [device newTextureWithDescriptor:d];
        if (!msaa || !result) return 1;
        uint8_t sentinel[64], bytes[64];
        memset(sentinel, 0x46, sizeof(sentinel));
        MTLRegion region = MTLRegionMake2D(0,0,4,4);
        for (NSUInteger slice=0; slice<3; ++slice)
            [result replaceRegion:region mipmapLevel:1 slice:slice withBytes:sentinel bytesPerRow:16 bytesPerImage:64];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *color = pass.colorAttachments[0];
        color.texture = msaa;
        color.clearColor = MTLClearColorMake(1,0,1,1);
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionUnknown;
        color.resolveTexture = result;
        color.resolveLevel = 1;
        color.resolveSlice = 1;
        id<MTLRenderCommandEncoder> first = [commands renderCommandEncoderWithDescriptor:pass];
        [first setColorStoreActionOptions:MTLStoreActionOptionNone atIndex:0];
        [first setColorStoreAction:MTLStoreActionStoreAndMultisampleResolve atIndex:0];
        [first endEncoding];
        color.loadAction = MTLLoadActionLoad;
        color.storeAction = MTLStoreActionMultisampleResolve;
        color.resolveSlice = 2;
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        for (NSUInteger slice=0; slice<3; ++slice) {
            [result getBytes:bytes bytesPerRow:16 bytesPerImage:64 fromRegion:region mipmapLevel:1 slice:slice];
            if (!slice && memcmp(bytes, sentinel, 64)) return 2;
            const uint8_t magenta[] = {255,0,255,255};
            if (slice) for (NSUInteger i=0; i<16; ++i) if (memcmp(bytes + i*4, magenta, 4)) return 3;
        }
        puts("4x MSAA deferred store, preserved source, two array mip resolves and untouched slice verified");
    }
    return 0;
}
