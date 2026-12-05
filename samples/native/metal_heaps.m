#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        MTLResourceOptions opts = MTLResourceStorageModeShared;
        MTLSizeAndAlign b = [dev heapBufferSizeAndAlignWithLength:128 options:opts];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:8 height:4 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        MTLSizeAndAlign t = [dev heapTextureSizeAndAlignWithDescriptor:desc];
        if (b.size < 128 || t.size < 128 || !b.align || !t.align ||
            (b.align & (b.align-1)) || (t.align & (t.align-1))) return 1;
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.storageMode = MTLStorageModeShared;
        hd.size = ((b.size + t.align-1) & ~(t.align-1)) + t.size;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        if (!heap || heap.size < hd.size || heap.usedSize || heap.currentAllocatedSize < hd.size ||
            [heap maxAvailableSizeWithAlignment:b.align] != heap.size) return 2;
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> buffer = [heap newBufferWithLength:128 options:opts];
        __attribute__((objc_precise_lifetime)) id<MTLTexture> texture = [heap newTextureWithDescriptor:desc];
        if (!buffer || !texture || buffer.heap != heap || texture.heap != heap ||
            heap.usedSize != b.size+t.size || [heap newBufferWithLength:heap.size options:opts]) return 3;
        uint8_t src[128], dst[128];
        for (unsigned i = 0; i < sizeof src; ++i) src[i] = i*17;
        [texture replaceRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0 withBytes:src bytesPerRow:32];
        [texture getBytes:dst bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0];
        if (memcmp(src,dst,sizeof src)) return 4;
        [buffer makeAliasable];
        if (!buffer.isAliasable || heap.usedSize != t.size || [heap maxAvailableSizeWithAlignment:b.align] < b.size) return 5;
        @autoreleasepool {
            id<MTLBuffer> replacement = [heap newBufferWithLength:128 options:opts];
            if (!replacement || replacement.isAliasable || heap.usedSize != b.size+t.size) return 6;
            id<MTLCommandBuffer> cmd = [[dev newCommandQueue] commandBuffer];
            id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
            [enc fillBuffer:replacement range:NSMakeRange(0,128) value:0x79];
            [enc endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            for (unsigned i = 0; i < sizeof src; ++i) if (((uint8_t*)replacement.contents)[i] != 0x79) return 7;
        }
        if (heap.usedSize != t.size) return 8;
        puts("Metal heap layout, exhaustion, texture bytes, alias reuse, blit bytes, release accounting passed");
        return 0;
    }
}
