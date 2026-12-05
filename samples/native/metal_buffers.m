#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        uint8_t bytes[64], expected[64];
        for (unsigned i=0; i<sizeof bytes; ++i) bytes[i] = i;
        id<MTLBuffer> src = [dev newBufferWithBytes:bytes length:sizeof bytes options:MTLResourceStorageModeShared];
        memset(bytes, 0xa1, sizeof bytes);
        id<MTLBuffer> dst = [dev newBufferWithBytes:bytes length:sizeof bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> tmp = [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate];
        if (tmp.contents || tmp.storageMode != MTLStorageModePrivate || src.length != 64 ||
            src.device != dev || ![src conformsToProtocol:@protocol(MTLBuffer)] || !dst.contents ||
            ((uint8_t *)src.contents)[6] != 6) return 1;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        [blit copyFromBuffer:src sourceOffset:4 toBuffer:tmp destinationOffset:0 size:32];
        [blit fillBuffer:tmp range:NSMakeRange(8,8) value:0xff];
        [blit copyFromBuffer:tmp sourceOffset:0 toBuffer:dst destinationOffset:20 size:32];
        [blit endEncoding];
        if (memcmp(dst.contents, bytes, sizeof bytes)) return 2;
        // A CPU write after encoding and before commit must reach the GPU.
        ((uint8_t *)src.contents)[7] = 0xcd;
        memcpy(expected, bytes, sizeof expected);
        memcpy(expected + 20, (const uint8_t *)src.contents + 4, 32);
        memset(expected + 28, 0xff, 8);
        [cmd commit];
        [cmd waitUntilCompleted];
        if (memcmp(dst.contents, expected, sizeof expected)) return 3;
        // The next submission consumes shared bytes written back by the first.
        cmd = [queue commandBuffer];
        blit = [cmd blitCommandEncoder];
        [blit copyFromBuffer:dst sourceOffset:20 toBuffer:src destinationOffset:32 size:16];
        [blit endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (memcmp((const uint8_t *)src.contents+32, expected+20, 16)) return 4;
        puts("Metal buffers shared/private, independent initial bytes, commit-time writes, ordered GPU copy/fill and fence readback passed");
        return 0;
    }
}
