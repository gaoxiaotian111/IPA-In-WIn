#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        for (NSUInteger format = 160; format <= 167; ++format) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
                width:16 height:8 mipmapped:YES];
            d.textureType = MTLTextureType2DArray;
            d.arrayLength = 2;
            d.storageMode = MTLStorageModeShared;
            d.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:d];
            if (tex.pixelFormat != format || tex.mipmapLevelCount != 5) return 1;
            uint8_t level0[64], level1[32], destination[65];
            for (unsigned i = 0; i < sizeof level0; ++i) level0[i] = i+format;
            for (unsigned i = 0; i < sizeof level1; ++i) level1[i] = i^format;
            [tex replaceRegion:MTLRegionMake2D(0,0,16,8) mipmapLevel:0 slice:1 withBytes:level0 bytesPerRow:0 bytesPerImage:0];
            [tex replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:4 slice:0 withBytes:level1 bytesPerRow:0 bytesPerImage:0];
            memset(destination, 0xee, sizeof destination);
            [tex getBytes:destination bytesPerRow:0 bytesPerImage:0 fromRegion:MTLRegionMake2D(0,0,16,8) mipmapLevel:0 slice:1];
            NSUInteger count = (format & 2) ? 64 : 32;
            if (memcmp(level0,destination,count) || destination[count] != 0xee) return 2;
            [tex getBytes:destination bytesPerRow:0 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:4];
            if (memcmp(level1,destination,32)) return 3;
        }
        puts("PVRTC all eight formats, slice one, 1x1 mip and original compressed bytes verified");
        return 0;
    }
}
