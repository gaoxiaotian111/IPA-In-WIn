#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void add(device uint *out [[buffer(3)]], constant uint &step [[buffer(1)]],"
            "uint3 gid [[thread_position_in_grid]], uint3 lid [[thread_position_in_threadgroup]],"
            "uint width [[threads_per_simdgroup]]) {"
            "out[gid.x] = out[gid.x] + step + lid.x + width; }\n"
            "kernel void paint(texture2d<float, access::write> image [[texture(2)]],"
            "texture2d<float, access::sample> colors [[texture(4)]], sampler s [[sampler(1)]],"
            "uint3 p [[thread_position_in_grid]]) { image.write(colors.sample(s,float2(0.5),level(0)),p.xy); }";
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        id<MTLFunction> add = [lib newFunctionWithName:@"add"], paint = [lib newFunctionWithName:@"paint"];
        if (!add || !paint || add.functionType != MTLFunctionTypeKernel) {
            printf("library %s\n",error.localizedDescription.UTF8String); return 1;
        }
        id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:add error:&error];
        MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
        pd.computeFunction = paint;
        pd.label = @"write pixels";
        pd.maxTotalThreadsPerThreadgroup = 16;
        id<MTLComputePipelineState> pixels = [dev newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&error];
        if (!pipeline || !pixels || pipeline.maxTotalThreadsPerThreadgroup < 8 ||
            pixels.maxTotalThreadsPerThreadgroup != 16 || ![pixels.label isEqualToString:pd.label]) return 2;
        unsigned width = (unsigned)pipeline.threadExecutionWidth;
        if (!width || width > pipeline.maxTotalThreadsPerThreadgroup) return 2;
        uint32_t initial[22];
        for (unsigned i = 0; i < 22; ++i) initial[i] = 1000+i;
        id<MTLBuffer> out = [dev newBufferWithBytes:initial length:sizeof(initial) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:8 height:4 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> texture = [dev newTextureWithDescriptor:desc];
        uint32_t image[32] = {};
        [texture replaceRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0 withBytes:image bytesPerRow:32];
        MTLTextureDescriptor *mips = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:2 height:2 mipmapped:YES];
        mips.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> colors = [dev newTextureWithDescriptor:mips];
        uint32_t green[] = {0xff00ff00,0xff00ff00,0xff00ff00,0xff00ff00}, red = 0xff0000ff;
        [colors replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:green bytesPerRow:8];
        [colors replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:1 withBytes:&red bytesPerRow:4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        uint32_t step = 7;
        [encoder setBytes:&step length:4 atIndex:1];
        id<MTLBuffer> buffers[] = {nil,out};
        NSUInteger offsets[] = {0,4};
        [encoder setBuffers:buffers offsets:offsets withRange:NSMakeRange(2,2)];
        [encoder dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        step = 13;
        [encoder setBytes:&step length:4 atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(17,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [encoder setComputePipelineState:pixels];
        id<MTLTexture> textures[] = {texture,nil,colors};
        [encoder setTextures:textures withRange:NSMakeRange(2,3)];
        id<MTLSamplerState> samplers[] = {nil,sampler};
        [encoder setSamplerStates:samplers withRange:NSMakeRange(0,2)];
        float lo[] = {0,1}, hi[] = {0,1};
        [encoder setSamplerStates:samplers lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(0,2)];
        [encoder dispatchThreads:MTLSizeMake(7,3,1) threadsPerThreadgroup:MTLSizeMake(4,2,1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return 3;
        for (unsigned i = 0; i < 22; ++i) {
            uint32_t expected = initial[i];
            if (i >= 1 && i <= 16) expected += 7+(i-1)%4+width;
            if (i >= 1 && i <= 17) expected += 13+(i-1)%8+width;
            uint32_t value = ((uint32_t *)out.contents)[i];
            if (value != expected) { printf("buffer %u: %u expected %u\n",i,value,expected); return 4; }
        }
        [texture getBytes:image bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0];
        for (unsigned i = 0; i < 32; ++i) {
            uint32_t expected = i%8 < 7 && i/8 < 3 ? 0xff0000ffu : 0;
            if (image[i] != expected) { printf("pixel %u: %x expected %x\n",i,image[i],expected); return 5; }
        }
        printf("compute two group shapes, 22 buffer words and 32 texture pixels verified; SIMD width %u\n", width);
        return 0;
    }
}
