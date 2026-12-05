#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreImage/CoreImage.h>
#include <stdio.h>
#include <string.h>

// Private 21D61 Metal ABI used by the original CoreImage framework.
@interface NSObject (QueuePriority)
- (NSUInteger)getGPUPriority;
- (NSUInteger)getBackgroundGPUPriority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(uint16_t)offset;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(uint16_t)offset;
- (NSUInteger)maxTextureWidth2D;
- (NSUInteger)maxTextureHeight2D;
- (NSUInteger)maxComputeTextures;
- (NSUInteger)maxComputeSamplers;
- (NSUInteger)sharedMemorySize;
- (NSUInteger)dedicatedMemorySize;
@end

static int surface_pixels(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth:@16, (id)kIOSurfaceHeight:@16, (id)kIOSurfaceBytesPerElement:@4,
        @"IOSurfaceAllocateFromSuperbuffer":@1, @"IOSurfaceCacheMode":@0x300,
        @"IOSurfaceMapCacheAttribute":@1, @"IOSurfacePreallocPages":@YES, @"IOSurfaceProtectionOptions":@0});
    if (!surface) return 20;
    size_t row = IOSurfaceGetBytesPerRow(surface);
    if (IOSurfaceLock(surface,0,NULL)) return 21;
    memset(IOSurfaceGetBaseAddress(surface),0x5a,IOSurfaceGetAllocSize(surface));
    IOSurfaceUnlock(surface,0,NULL);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    id<MTLTexture> alias = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    if (!texture || texture.iosurface != surface || alias.iosurface != surface) return 22;
    uint8_t bytes[256];
    [alias getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    for (unsigned i=0;i<sizeof bytes;++i) if(bytes[i]!=0x5a) return 23;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=texture;
    pass.colorAttachments[0].loadAction=MTLLoadActionClear;
    pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    pass.colorAttachments[0].clearColor=MTLClearColorMake(0,1,0,1);
    id<MTLCommandBuffer> cb=[queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || IOSurfaceLock(surface,kIOSurfaceLockReadOnly,NULL)) return 24;
    const uint8_t *pixels=IOSurfaceGetBaseAddress(surface);
    for(unsigned y=0;y<16;++y) for(unsigned x=0;x<row;++x) {
        uint8_t expected=y<8 && x<32 ? (x%4==1 || x%4==3 ? 255 : 0) : 0x5a;
        if(pixels[y*row+x]!=expected) return 25;
    }
    IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,NULL);
    td.width=4; td.height=4;
    id<MTLTexture> small=[device newTextureWithDescriptor:td iosurface:surface plane:0];
    uint8_t red[64]; for(unsigned i=0;i<64;++i) red[i]=(i%4==0 || i%4==3)?255:0;
    [small replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:red bytesPerRow:16];
    [alias getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    for(unsigned y=0;y<8;++y) for(unsigned x=0;x<32;++x) {
        uint8_t expected=y<4 && x<16 ? red[x%16] : (x%4==1 || x%4==3 ? 255 : 0);
        if(bytes[y*32+x]!=expected) return 26;
    }
    // Different-sized views of one surface, ordered within one command buffer.
    cb=[queue commandBuffer];
    pass.colorAttachments[0].texture=texture;
    pass.colorAttachments[0].clearColor=MTLClearColorMake(0,1,0,1);
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    pass.colorAttachments[0].texture=small;
    pass.colorAttachments[0].clearColor=MTLClearColorMake(1,0,0,1);
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    [alias getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    for(unsigned y=0;y<8;++y) for(unsigned x=0;x<32;++x) {
        uint8_t expected=y<4 && x<16 ? red[x%16] : (x%4==1 || x%4==3 ? 255 : 0);
        if(bytes[y*32+x]!=expected) return 29;
    }
    // Unaligned buffer rows use the CPU-mediated blit path. Reading a larger
    // view afterwards must observe the copied pixels without losing padding.
    id<MTLBuffer> blitBuffer=[device newBufferWithBytes:red length:sizeof red options:MTLResourceStorageModeShared];
    cb=[queue commandBuffer];
    id<MTLBlitCommandEncoder> blit=[cb blitCommandEncoder];
    [blit copyFromTexture:small sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
        sourceSize:MTLSizeMake(4,4,1) toBuffer:blitBuffer destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
    [blit endEncoding]; [cb commit]; [cb waitUntilCompleted];
    if(memcmp(blitBuffer.contents,red,sizeof red)) return 30;
    cb=[queue commandBuffer]; blit=[cb blitCommandEncoder];
    [blit fillBuffer:blitBuffer range:NSMakeRange(0,sizeof red) value:0x33];
    [blit copyFromBuffer:blitBuffer sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64
        sourceSize:MTLSizeMake(4,4,1) toTexture:small destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [blit endEncoding]; [cb commit]; [cb waitUntilCompleted];
    [alias getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    for(unsigned y=0;y<8;++y) for(unsigned x=0;x<32;++x) {
        uint8_t expected=y<4 && x<16 ? 0x33 : (x%4==1 || x%4==3 ? 255 : 0);
        if(bytes[y*32+x]!=expected) return 31;
    }
    uint32_t old=99;
    if(IOSurfaceSetPurgeable(surface,kIOSurfacePurgeableVolatile,&old) || old!=0 ||
       IOSurfaceSetPurgeable(surface,kIOSurfacePurgeableKeepCurrent,&old) || old!=1 ||
       IOSurfaceSetPurgeable(surface,kIOSurfacePurgeableEmpty,&old) || old!=1 ||
       IOSurfaceSetPurgeable(surface,kIOSurfacePurgeableNonVolatile,&old) || old!=2) return 27;
    [alias getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    for(unsigned i=0;i<sizeof bytes;++i) if(bytes[i]) return 28;
    CFRelease(surface);
    puts("IOSurface Metal CPU/GPU aliases, subsize, padding and purgeability passed");
    return 0;
}

static int check_gaussian(CIContext *context, id<MTLDevice> device, id<MTLCommandQueue> queue) {
    enum { width = 64, height = 32, stride = width * 4 };
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> source = [device newTextureWithDescriptor:desc], target = [device newTextureWithDescriptor:desc];
    if (!source || !target) return 40;
    MTLRegion region = MTLRegionMake2D(0, 0, width, height);
    uint8_t pixels[height * stride];
    for (int reverse = 0; reverse <= 1; ++reverse) {
        for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
            uint8_t *p = pixels + y * stride + 4 * x;
            p[0] = p[1] = p[2] = ((x >= width/2) != reverse) ? 255 : 0;
            p[3] = 255;
        }
        [source replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:stride];
        CIImage *image = [CIImage imageWithMTLTexture:source options:@{kCIImageColorSpace:NSNull.null}];
        CIImage *blur = [[image imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:4.0];
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceLinearSRGB);
        [context render:blur toMTLTexture:target commandBuffer:buffer bounds:CGRectMake(0,0,width,height) colorSpace:space];
        CGColorSpaceRelease(space);
        [buffer commit]; [buffer waitUntilCompleted];
        if (buffer.status != MTLCommandBufferStatusCompleted) return 41;
        [target getBytes:pixels bytesPerRow:stride fromRegion:region mipmapLevel:0];
        int transition = 0, previous = -1;
        for (int x = 0; x < width; ++x) {
            uint8_t *p = pixels + (height/2)*stride + 4*x;
            int level = reverse ? 255 - p[0] : p[0];
            if (level < previous || p[0] != p[1] || p[0] != p[2] || p[3] != 255 ||
                (x < 4 && level > 1) || (x >= width-4 && level < 254)) return 42;
            previous = level;
            if (level > 25 && level < 230) ++transition;
        }
        printf("Gaussian edge reversed=%d transition=%d pixels\n", reverse, transition);
        if (transition < 4 || transition > 24) return 43;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (argc > 1 && !strcmp(argv[1], "surface")) return surface_pixels(device,queue);
        if (argc > 1 && !strcmp(argv[1], "invalid")) {
            [(id)queue setBackgroundGPUPriority:6];
            return 90;
        }
        // This backend cannot change an existing queue's GPU priority.
        // Rejection must be reported, while ordinary GPU work stays usable.
        if ([(id)queue getGPUPriority] != 1 || [(id)queue getBackgroundGPUPriority] != 3) return 30;
        for (NSUInteger priority = 0; priority < 6; ++priority) {
            if ([(id)queue setBackgroundGPUPriority:priority] ||
                [(id)queue setBackgroundGPUPriority:priority offset:65535]) return 1;
            if (priority != 3 && ([(id)queue setGPUPriority:priority] ||
                                 [(id)queue setGPUPriority:priority offset:65535])) return 1;
            if ([(id)queue getGPUPriority] != 1 || [(id)queue getBackgroundGPUPriority] != 3) return 31;
        }
        id<MTLBuffer> buffer = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder fillBuffer:buffer range:NSMakeRange(0, 64) value:0x5a];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return 2;
        for (unsigned i = 0; i < 64; ++i) if (((uint8_t *)buffer.contents)[i] != 0x5a) return 3;
        puts("Metal priority rejected; GPU fill 64/64 passed");
        if (argc > 1 && !strcmp(argv[1], "queue")) return 0;

        for (NSNumber *low in @[@NO, @YES]) {
            CIContext *context = [CIContext contextWithMTLDevice:device options:@{kCIContextPriorityRequestLow:low}];
            if (!context) return 4;
            CGSize input = context.inputImageMaximumSize, output = context.outputImageMaximumSize;
            if (input.width <= 0 || input.height <= 0 || output.width <= 0 || output.height <= 0 ||
                input.width > [(id)device maxTextureWidth2D] || input.height > [(id)device maxTextureHeight2D]) return 5;
            printf("CoreImage context low=%d input=%.0fx%.0f output=%.0fx%.0f\n",
                   low.boolValue, input.width, input.height, output.width, output.height);
            fflush(stdout);
            if (argc > 1 && !strcmp(argv[1], "gaussian")) {
                int error = check_gaussian(context,device,queue);
                if (error) return error;
            }
            if (argc > 1 && !strcmp(argv[1], "reduce")) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                    width:8 height:8 mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                id<MTLTexture> source = [device newTextureWithDescriptor:td];
                uint8_t data[256];
                for (unsigned i=0;i<64;++i) { data[4*i]=i==13?255:0; data[4*i+1]=0; data[4*i+2]=0; data[4*i+3]=255; }
                [source replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:data bytesPerRow:32];
                CIImage *image = [CIImage imageWithMTLTexture:source options:@{kCIImageColorSpace:[NSNull null]}];
                image = [image imageByApplyingFilter:@"CIAreaMaximum" withInputParameters:@{@"inputExtent":[CIVector vectorWithX:0 Y:0 Z:8 W:8]}];
                td.width=1; td.height=1;
                id<MTLTexture> target = [device newTextureWithDescriptor:td];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                CGColorSpaceRef outputSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                [context render:image toMTLTexture:target commandBuffer:cb bounds:CGRectMake(0,0,1,1) colorSpace:outputSpace];
                CGColorSpaceRelease(outputSpace);
                [cb commit]; [cb waitUntilCompleted];
                uint8_t pixel[4]={};
                [target getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
                printf("CoreImage area maximum pixel %u,%u,%u,%u\n",pixel[0],pixel[1],pixel[2],pixel[3]);
                if (pixel[0]!=255 || pixel[1] || pixel[2] || pixel[3]!=255) return 9;
            }
            if (argc > 1 && (!strcmp(argv[1], "render") || !strcmp(argv[1], "texture"))) {
                CIImage *red = [[CIImage imageWithColor:[CIColor colorWithRed:1 green:0 blue:0]]
                                imageByCroppingToRect:CGRectMake(0, 0, 8, 8)];
                CIImage *cyan = [red imageByApplyingFilter:@"CIColorInvert"];
                uint8_t pixels[8 * 8 * 4] = {};
                CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                [context render:cyan toBitmap:pixels rowBytes:32 bounds:CGRectMake(0, 0, 8, 8)
                          format:kCIFormatRGBA8 colorSpace:space];
                CGColorSpaceRelease(space);
                for (unsigned i = 0; i < 64; ++i)
                    if (pixels[i*4] > 1 || pixels[i*4+1] < 254 || pixels[i*4+2] < 254 || pixels[i*4+3] != 255) return 6;
                puts("CoreImage invert pixels 64/64 passed");
                if (!strcmp(argv[1], "texture")) {
                    uint8_t inputPixels[8 * 8 * 4];
                    for (unsigned i = 0; i < 64; ++i) {
                        inputPixels[4*i] = i % 8 < 4 ? 255 : 0;
                        inputPixels[4*i+1] = i % 8 < 4 ? 0 : 255;
                        inputPixels[4*i+2] = 0; inputPixels[4*i+3] = 255;
                    }
                    CGColorSpaceRef textureSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                    CIImage *image = [CIImage imageWithBitmapData:[NSData dataWithBytes:inputPixels length:sizeof inputPixels]
                        bytesPerRow:32 size:CGSizeMake(8,8) format:kCIFormatRGBA8 colorSpace:textureSpace];
                    image = [image imageByApplyingFilter:@"CIColorInvert"];
                    [context render:image toBitmap:pixels rowBytes:32 bounds:CGRectMake(0,0,8,8)
                        format:kCIFormatRGBA8 colorSpace:textureSpace];
                    CGColorSpaceRelease(textureSpace);
                    for (unsigned i = 0; i < 64; ++i) {
                        for (unsigned k = 0; k < 3; ++k)
                            if (abs((int)pixels[4*i+k] - (255-inputPixels[4*i+k])) > 1) return 7;
                        if (pixels[4*i+3] != 255) return 8;
                    }
                    puts("CoreImage texture invert pixels 64/64 passed");
                }
            }
            [context clearCaches];
        }
        return 0;
    }
}
