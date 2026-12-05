#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSString *vertex = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Attr { float2 xy [[attribute(0)]]; };"
            "struct Out { float4 p [[position]]; float4 extra [[user(extra0)]];"
            " float2 uv [[user(texcoord0)]]; float4 tint [[user(color1)]]; };"
            "vertex Out vs(Attr a [[stage_in]]) { Out v; v.p=float4(a.xy,0,1); v.extra=float4(0.75);"
            " v.uv=a.xy*0.5+0.5; v.tint=float4(0,1,0,1); return v; }";
        NSString *fragment = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct In { float4 green [[user(color1)]]; float2 location [[user(texcoord0)]]; };"
            "struct Out { float4 rgba [[color(0)]]; };"
            "fragment Out fs(In i [[stage_in]],float4 p [[position]]) { Out v;"
            " v.rgba=i.location.x<0.5?float4(1,0,0,1):i.green; v.rgba.b=p.y>2?1:0; return v; }";
        NSError *error = nil;
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [[device newLibraryWithSource:vertex options:nil error:&error] newFunctionWithName:@"vs"];
        desc.fragmentFunction = [[device newLibraryWithSource:fragment options:nil error:&error] newFunctionWithName:@"fs"];
        desc.vertexDescriptor = [MTLVertexDescriptor vertexDescriptor];
        desc.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat2;
        desc.vertexDescriptor.layouts[0].stride = 8;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pso || ![device newRenderPipelineStateWithDescriptor:desc error:&error]) {
            printf("link error: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:8 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        float xy[] = {-1,-1, 3,-1, -1,3};
        [encoder setVertexBytes:xy length:sizeof(xy) atIndex:0];
        [encoder setRenderPipelineState:pso];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        uint8_t pixels[4][8][4];
        [target getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0];
        for (unsigned y=0; y<4; ++y) for (unsigned x=0; x<8; ++x) {
            uint8_t expected[] = {x<4?255:0, x<4?0:255, y<2?0:255, 255};
            if (memcmp(pixels[y][x], expected, 4)) return 2;
        }
        puts("32 pixels verified with reordered fragment inputs, omitted vertex output and raster position");
    }
    return 0;
}
