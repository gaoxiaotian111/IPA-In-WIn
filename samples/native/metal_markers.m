#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> input = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> output = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:4 height:4 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        if (!queue || !input || !output || !texture) return 1;
        id<MTLCommandBuffer> commands = [queue commandBufferWithUnretainedReferences];
        [commands pushDebugGroup:@"Frame 100%"];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        NSMutableString *label = [NSMutableString stringWithString:@"绿色纹理"];
        [blit pushDebugGroup:label];
        [label setString:@"changed after recording"];
        [commands pushDebugGroup:@"nested during blit encoding"];
        [blit fillBuffer:input range:NSMakeRange(0, 64) value:0x4b];
        [blit insertDebugSignpost:@"GPU fill complete"];
        [commands popDebugGroup];
        [blit copyFromBuffer:input sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64
                  sourceSize:MTLSizeMake(4,4,1) toTexture:texture destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0,0,0)];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(4,4,1) toBuffer:output destinationOffset:0 destinationBytesPerRow:16
      destinationBytesPerImage:64];
        [blit popDebugGroup];
        [blit endEncoding];
        [commands popDebugGroup];
        [commands commit];
        [commands waitUntilCompleted];
        uint8_t expected[64];
        memset(expected, 0x4b, sizeof(expected));
        if (commands.status != MTLCommandBufferStatusCompleted || memcmp(output.contents, expected, 64)) return 2;
        puts("nested command and encoder groups, signpost and 64 GPU bytes across transfer lists verified");
    }
    return 0;
}
