#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || !device.registryID || device.registryID != MTLCreateSystemDefaultDevice().registryID) return 1;
        printf("Metal adapter registry ID %llu\n", (unsigned long long)device.registryID);
        for (NSUInteger count = 0; count <= 16; ++count)
            if ([device supportsTextureSampleCount:count] != (count == 1 || count == 2 || count == 4))
                return 2;
        if ([device supportsTextureSampleCount:NSUIntegerMax]) return 3;
        if (![device supportsFamily:(MTLGPUFamily)1009] ||
            [device supportsFamily:(MTLGPUFamily)1010] || [device supportsFamily:MTLGPUFamilyMac2]) return 4;
        if (!device.programmableSamplePositionsSupported || !device.rasterOrderGroupsSupported ||
            device.argumentBuffersSupport != MTLArgumentBuffersTier2 ||
            !device.supportsShaderBarycentricCoordinates || !device.supportsQueryTextureLOD ||
            device.maxThreadgroupMemoryLength != 32 * 1024) return 5;
        // Build with the other iOS 14 deployment-target probes. On the 21D61
        // runtime this 16.4 getter must both exist and return YES.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        if (![device respondsToSelector:@selector(supportsBCTextureCompression)] ||
            !device.supportsBCTextureCompression) return 6;
#pragma clang diagnostic pop
        // Ask the backing device to validate the largest resource layout
        // without reserving several GiB of VRAM on the test machine.
        NSUInteger limit = device.maxBufferLength;
        if (!limit || limit == NSUIntegerMax) return 7;
        MTLSizeAndAlign layout = [device heapBufferSizeAndAlignWithLength:limit options:MTLResourceStorageModePrivate];
        if (!layout.align || layout.size < limit ||
            [device newBufferWithLength:limit + 1 options:MTLResourceStorageModePrivate] ||
            [device newBufferWithLength:NSUIntegerMax options:MTLResourceStorageModeShared]) return 8;
        id<MTLBuffer> buffer = [device newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        if (buffer.length != 65536 || !buffer.contents) return 9;
        volatile unsigned char *ends = buffer.contents;
        ends[0] = 0x35;
        ends[buffer.length - 1] = 0xa7;
        if (ends[0] != 0x35 || ends[buffer.length - 1] != 0xa7) return 10;
        MTLRasterizationRateLayerDescriptor *layer =
            [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(1, 1, 1)];
        layer.horizontalSampleStorage[0] = layer.verticalSampleStorage[0] = 1.0f;
        MTLRasterizationRateMapDescriptor *map = [MTLRasterizationRateMapDescriptor
            rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(16, 16, 1) layer:layer];
        if (map.layerCount != 1 || [device supportsRasterizationRateMapWithLayerCount:0] ||
            [device supportsRasterizationRateMapWithLayerCount:1] ||
            [device supportsRasterizationRateMapWithLayerCount:2] ||
            [device supportsRasterizationRateMapWithLayerCount:NSUIntegerMax] ||
            [device newRasterizationRateMapWithDescriptor:map]) return 11;
        puts("uniform rasterization; rate-map creation declined");
        if (device.counterSets.count) return 12;
        for (NSUInteger point = MTLCounterSamplingPointAtStageBoundary; point <= MTLCounterSamplingPointAtBlitBoundary; ++point)
            if ([device supportsCounterSampling:(MTLCounterSamplingPoint)point]) return 13;
        if ([device supportsCounterSampling:(MTLCounterSamplingPoint)NSUIntegerMax]) return 14;
        puts("no counter sets or encoder sampling points");
        if (device.readWriteTextureSupport != MTLReadWriteTextureTierNone) return 15;
        printf("maxBufferLength=%lu layout=%lu align=%lu; oversized allocations rejected\n",
               (unsigned long)limit, (unsigned long)layout.size, (unsigned long)layout.align);
        puts("Apple9 sample counts 1/2/4; programmable positions, raster groups, tier2, barycentrics, LOD, BC; 32768 bytes");
        return 0;
    }
}
