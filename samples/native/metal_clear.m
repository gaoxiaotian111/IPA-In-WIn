#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <string.h>

// The client uses only Apple's public Metal headers.
int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device.name.length || ![device conformsToProtocol:@protocol(MTLDevice)]) return 1;
        printf("Metal adapter %s\n", device.name.UTF8String);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (argc == 2 && (!strcmp(argv[1], "present") || !strcmp(argv[1], "stride"))) {
            int count = !strcmp(argv[1], "stride") ? 6 : 2;
            CAMetalLayer *layer = [CAMetalLayer layer];
            layer.device = device;
            layer.drawableSize = CGSizeMake(13, 7);
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            for (int frame = 0; frame < count; ++frame) {
                id<CAMetalDrawable> drawable = layer.nextDrawable;
                if (!drawable || drawable.layer != layer || drawable.texture.width != 13 || drawable.texture.height != 7)
                    return 5;
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = drawable.texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(1-(frame%2), frame%2, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
                [cb presentDrawable:drawable];
                [cb commit];
                [cb waitUntilCompleted];
            }
            printf("%d CAMetalLayer drawables presented\n",count);
            return 0;
        }
        for (unsigned bgra = 0; bgra < 2; ++bgra) {
            MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm width:13 height:7 mipmapped:NO];
            desc.storageMode = MTLStorageModeShared;
            desc.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
            id<MTLCommandBuffer> buffer = [queue commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
            [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
            pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 85.0/255.0, 0, 1);
            [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
            // Mutating the descriptor after encoding must not change either pass.
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
            [buffer commit];
            [buffer waitUntilCompleted];
            if (buffer.status != MTLCommandBufferStatusCompleted) return 2;
            unsigned char bytes[3][24];
            memset(bytes, 0x5a, sizeof(bytes));
            [texture getBytes:bytes bytesPerRow:sizeof(bytes[0]) fromRegion:MTLRegionMake2D(2, 1, 5, 3) mipmapLevel:0];
            unsigned char expected[] = {bgra ? 0 : 255, 85, bgra ? 255 : 0, 255};
            for (unsigned y = 0; y < 3; ++y) {
                for (unsigned x = 0; x < 5; ++x)
                    if (memcmp(bytes[y]+4*x, expected, 4)) {
                        const unsigned char *p = bytes[y]+4*x;
                        printf("pixel mismatch format %u at %u,%u read %u/%u/%u/%u\n",
                               bgra, x, y, p[0], p[1], p[2], p[3]);
                        return 3;
                    }
                for (unsigned x = 20; x < 24; ++x) if (bytes[y][x] != 0x5a) return 4;
            }
            printf("%s readback %u/%u/%u/%u 15 pixels, 12 padding bytes intact\n",
                   bgra ? "BGRA" : "RGBA", bytes[0][0], bytes[0][1], bytes[0][2], bytes[0][3]);
        }
        return 0;
    }
}
