#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Input { float2 xy [[attribute(0)]]; };\n"
            "struct V { float4 pos [[position]]; }; struct F { float4 color [[color(0)]]; };\n"
            "struct Position { float depth; }; struct Tint { float4 rgba; };\n"
            "vertex V vs(Input stageIn [[stage_in]], constant Position &p [[buffer(1)]])"
            " { V v; v.pos=float4(stageIn.xy,p.depth,1); return v; }\n"
            "fragment F fs(constant Tint &tint [[buffer(0)]], texture2d<float, access::sample> image [[texture(0)]],"
            " sampler filtering [[sampler(0)]]) { F f; f.color=image.sample(filtering,float2(0.5,0.5))*tint.rgba; return f; }\n";
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("library: %s\n",error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"fs"];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].bufferIndex = 2;
        vd.layouts[2].stride = 8;
        desc.vertexDescriptor = vd;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) { printf("pipeline: %s\n",error.localizedDescription.UTF8String); return 2; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> output = [dev newTextureWithDescriptor:td];
        td.pixelFormat = MTLPixelFormatDepth32Float;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depth = [dev newTextureWithDescriptor:td];
        td.width = td.height = 1; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> image = [dev newTextureWithDescriptor:td];
        const uint8_t texel[4] = {200,100,50,255};
        [image replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:texel bytesPerRow:4];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLCommandBuffer> cmd = [[dev newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = output;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear; pass.depthAttachment.clearDepth = 1;
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dd]];
        [enc setViewport:(MTLViewport){0,0,8,8,0,1}];
        const float vertices[] = {99,99,-1,-1,3,-1,-1,3};
        id<MTLBuffer> vb = [dev newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
        [enc setVertexBuffer:vb offset:8 atIndex:2];
        uint16_t indices[] = {99,0,1,2};
        id<MTLBuffer> ib = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
        float z = 0.5f, tint[] = {1,1,1,1};
        [enc setVertexBytes:&z length:4 atIndex:1];
        [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
        [enc setFragmentTexture:image atIndex:0];
        [enc setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [enc setScissorRect:(MTLScissorRect){1,1,6,6}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        tint[0] = tint[2] = 0;
        z = 0.75f;
        [enc setVertexBytes:&z length:4 atIndex:1];
        [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
        [enc setScissorRect:(MTLScissorRect){2,2,4,4}];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:2];
        z = 0.25f;
        [enc setVertexBytes:&z length:4 atIndex:1];
        [enc setScissorRect:(MTLScissorRect){3,3,2,2}];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:2];
        [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
        uint8_t pixels[8][8][4];
        [output getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
        for (unsigned y=0;y<8;++y) for (unsigned x=0;x<8;++x) {
            const uint8_t black[] = {0,0,0,255}, green[] = {0,100,0,255};
            const uint8_t *expected = x>=3 && x<5 && y>=3 && y<5 ? green :
                                      x>=1 && x<7 && y>=1 && y<7 ? texel : black;
            if (memcmp(expected,pixels[y][x],4)) {
                printf("pixel %u,%u: %u %u %u %u\n",x,y,pixels[y][x][0],pixels[y][x][1],pixels[y][x][2],pixels[y][x][3]);
                return 3;
            }
        }
        puts("Metal draw: all 64 GPU pixels verified across sampled triangle, indexed depth rejection and scissor");
    }
    return 0;
}
