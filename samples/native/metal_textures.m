#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

// Separate upload and readback strides expose accidental use of Metal pitch
// for D3D12's 256-byte rows. Distinct slice/mip patterns expose aliasing.
static int roundtrip(id<MTLTexture> texture, MTLRegion region, NSUInteger mip, NSUInteger slice,
                     NSUInteger rows, NSUInteger rowBytes, unsigned seed) {
    unsigned char source[512], expected[512], actual[512];
    NSUInteger srcRow = rowBytes+3, dstRow = rowBytes+5;
    NSUInteger srcImage = srcRow*rows+7, dstImage = dstRow*rows+9;
    if (srcImage*region.size.depth > sizeof source || dstImage*region.size.depth > sizeof actual) return 1;
    memset(source, 0x39, sizeof source);
    memset(actual, 0xcc, sizeof actual);
    memset(expected, 0xcc, sizeof expected);
    for (NSUInteger z = 0; z < region.size.depth; ++z)
        for (NSUInteger y = 0; y < rows; ++y)
            for (NSUInteger x = 0; x < rowBytes; ++x)
                source[z*srcImage+y*srcRow+x] = expected[z*dstImage+y*dstRow+x] = seed+z*75+y*13+x;
    [texture replaceRegion:region mipmapLevel:mip slice:slice withBytes:source bytesPerRow:srcRow bytesPerImage:srcImage];
    [texture getBytes:actual bytesPerRow:dstRow bytesPerImage:dstImage fromRegion:region mipmapLevel:mip slice:slice];
    return memcmp(actual, expected, sizeof actual) != 0;
}

static int depth_transfers(id<MTLDevice> device) {
    MTLTextureDescriptor *cubeDescriptor = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:
        MTLPixelFormatDepth16Unorm size:4 mipmapped:YES];
    cubeDescriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> cube = [device newTextureWithDescriptor:cubeDescriptor];
    if (!cube) return 9;
    // Write every face before reading any. Level 1 is 2x2 and level 2 is 1x1.
    for (NSUInteger face = 0; face < 6; ++face) {
        uint16_t words[2][3] = {{100+face, 200+face, 0}, {300+face, 400+face, 0}};
        uint16_t last = 500 + face;
        [cube replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:1 slice:face withBytes:words
                bytesPerRow:sizeof(words[0]) bytesPerImage:0];
        [cube replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:2 slice:face withBytes:&last
                bytesPerRow:sizeof(last) bytesPerImage:0];
    }
    for (NSUInteger face = 0; face < 6; ++face) {
        uint16_t words[2][4], last = 0;
        memset(words, 0xff, sizeof words);
        [cube getBytes:words bytesPerRow:sizeof(words[0]) bytesPerImage:0
                fromRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:1 slice:face];
        [cube getBytes:&last bytesPerRow:sizeof(last) bytesPerImage:0
                fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:2 slice:face];
        if (words[0][0] != 100+face || words[0][1] != 200+face || words[1][0] != 300+face ||
            words[1][1] != 400+face || words[0][2] != UINT16_MAX || words[0][3] != UINT16_MAX ||
            words[1][2] != UINT16_MAX || words[1][3] != UINT16_MAX || last != 500+face) return 10;
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
        MTLPixelFormatDepth32Float width:3 height:2 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> depth = [device newTextureWithDescriptor:d];
    if (!depth) return 11;
    float source[6] = {0.125f,0.25f,0.5f,0.625f,0.75f,0.875f}, result[6];
    MTLRegion region = MTLRegionMake2D(0,0,3,2);
    [depth replaceRegion:region mipmapLevel:0 withBytes:source bytesPerRow:3*sizeof(float)];
    [depth getBytes:result bytesPerRow:3*sizeof(float) fromRegion:region mipmapLevel:0];
    if (memcmp(source, result, sizeof result)) return 12;
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = 0.375;
    [[command renderCommandEncoderWithDescriptor:pass] endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return 13;
    [depth getBytes:result bytesPerRow:3*sizeof(float) fromRegion:region mipmapLevel:0];
    for (NSUInteger i = 0; i < 6; ++i) if (result[i] != 0.375f) return 14;
    puts("Depth16 six cube faces, two mips and row padding verified; Depth32 GPU clear read back as 0.375");
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:8 height:8 mipmapped:YES];
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = 2;
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> array = [device newTextureWithDescriptor:d];
        if (array.mipmapLevelCount != 4 || array.arrayLength != 2 || array.textureType != MTLTextureType2DArray) return 1;
        MTLRegion r = MTLRegionMake2D(1, 1, 2, 3);
        if (roundtrip(array, r, 1, 0, 3, 8, 10) || roundtrip(array, r, 1, 1, 3, 8, 100) ||
            roundtrip(array, r, 0, 0, 3, 8, 200)) return 2;
        unsigned char bytes[24];
        [array getBytes:bytes bytesPerRow:8 bytesPerImage:0 fromRegion:r mipmapLevel:1 slice:0];
        if (bytes[0] != 10 || bytes[23] != 43) return 3;
        d.textureType = MTLTextureTypeCubeArray;
        d.pixelFormat = MTLPixelFormatR16Float;
        id<MTLTexture> cubes = [device newTextureWithDescriptor:d];
        if (cubes.arrayLength != 2 || roundtrip(cubes, r, 1, 9, 3, 4, 17)) return 4;
        d.textureType = MTLTextureType3D;
        d.arrayLength = 1;
        d.depth = 4;
        d.pixelFormat = MTLPixelFormatR8Unorm;
        id<MTLTexture> volume = [device newTextureWithDescriptor:d];
        if (volume.depth != 4 || roundtrip(volume, MTLRegionMake3D(1,1,1,3,2,2), 0, 0, 2, 3, 13)) return 5;
        d.textureType = MTLTextureType1DArray;
        d.height = d.depth = 1;
        d.arrayLength = 3;
        if (roundtrip([device newTextureWithDescriptor:d], MTLRegionMake1D(1, 3), 1, 2, 1, 3, 45)) return 6;
        d.textureType = MTLTextureType2D;
        d.height = 8;
        d.arrayLength = 1;
        d.pixelFormat = (MTLPixelFormat)130; // MTLPixelFormatBC1_RGBA, on this 21D61 runtime.
        if (roundtrip([device newTextureWithDescriptor:d], MTLRegionMake2D(0,0,8,8), 0, 0, 2, 16, 71)) return 7;
        d.textureType = MTLTextureType2DMultisample;
        d.usage = MTLTextureUsageRenderTarget;
        d.pixelFormat = MTLPixelFormatDepth32Float;
        d.mipmapLevelCount = 1;
        d.storageMode = MTLStorageModePrivate;
        d.sampleCount = 4;
        if ([device newTextureWithDescriptor:d].sampleCount != 4) return 8;
        puts("Metal texture bytes, padding, mip/slice isolation, 1D array, cube array, 3D, BC1, 4x depth passed");
        return depth_transfers(device);
    }
}
