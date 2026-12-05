#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct A {float2 xy [[attribute(0)]];}; struct V {float4 p [[position]];};"
            "vertex V vs(A a [[stage_in]]) { V v; v.p=float4(a.xy,0,1); return v; }"
            "fragment float4 fs(texture2d<float,access::sample> t [[texture(5)]],"
            " sampler s [[sampler(3)]], constant float4 &k [[buffer(2)]])"
            " { return k*t.sample(s,float2(0.5,0.5)); }";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"fs"];
        desc.vertexDescriptor = [MTLVertexDescriptor vertexDescriptor];
        desc.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat2;
        desc.vertexDescriptor.attributes[0].bufferIndex = 7;
        desc.vertexDescriptor.layouts[7].stride = 8;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!state) { printf("binding pipeline: %s\n",error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:2 height:2 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> image = [device newTextureWithDescriptor:td];
        uint8_t red[16] = {255,0,0,255,255,0,0,255,255,0,0,255,255,0,0,255}, green[] = {0,255,0,255};
        [image replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:red bytesPerRow:8];
        [image replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:1 withBytes:green bytesPerRow:4];
        td.width = 4; td.height = 2; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.maxAnisotropy = 4;
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];
        float xy[] = {10,10, -1,-1, 3,-1, -1,3}, tint[] = {0,0,0,0, 1,1,1,1};
        id<MTLBuffer> vertices = [device newBufferWithBytes:xy length:sizeof(xy) options:MTLResourceStorageModeShared];
        id<MTLBuffer> color = [device newBufferWithBytes:tint length:sizeof(tint) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cmds = [[device newCommandQueue] commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cmds renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:state];
        id<MTLBuffer> vertexSlots[] = {nil,vertices}, fragmentSlots[] = {nil,color};
        NSUInteger vertexOffsets[] = {0,8}, fragmentOffsets[] = {0,16};
        [enc setVertexBuffers:vertexSlots offsets:vertexOffsets withRange:NSMakeRange(6,2)];
        [enc setFragmentBuffers:fragmentSlots offsets:fragmentOffsets withRange:NSMakeRange(1,2)];
        id<MTLTexture> textures[] = {nil,image};
        [enc setFragmentTextures:textures withRange:NSMakeRange(4,2)];
        id<MTLSamplerState> samplers[] = {nil,sampler};
        float clamps[] = {0,1};
        [enc setFragmentSamplerStates:samplers lodMinClamps:clamps lodMaxClamps:clamps withRange:NSMakeRange(2,2)];
        [enc setScissorRect:(MTLScissorRect){0,0,2,2}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setFragmentSamplerStates:samplers withRange:NSMakeRange(2,2)];
        [enc setFragmentTextures:textures withRange:NSMakeRange(4,1)];
        [enc setScissorRect:(MTLScissorRect){2,0,2,2}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cmds commit]; [cmds waitUntilCompleted];
        uint8_t pixels[2][4][4];
        [target getBytes:pixels bytesPerRow:16 fromRegion:MTLRegionMake2D(0,0,4,2) mipmapLevel:0];
        for (unsigned y=0; y<2; ++y) for (unsigned x=0; x<4; ++x)
            if (memcmp(pixels[y][x], x<2 ? green : red, 4)) return 2;
        puts("nonzero Metal binding ranges, offsets, nil slots, LOD override and restoration verified");
    }
    return 0;
}
