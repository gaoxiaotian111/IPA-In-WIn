#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Input { float2 xy [[attribute(0)]]; float4 color [[attribute(1)]]; };\n"
            "struct Vertex { float4 position [[position]]; float4 tint [[user(locn0)]]; };\n"
            "struct Fragment { float4 color [[color(0)]]; };\n"
            "vertex Vertex vert(Input stageIn [[stage_in]]) { Vertex v; v.position=float4(stageIn.xy,0,1); v.tint=stageIn.color; return v; }\n"
            "fragment Fragment frag(Vertex stageIn [[stage_in]]) { Fragment f; f.color=stageIn.tint; return f; }\n";
        NSError *error = nil;
        id<MTLLibrary> library = [dev newLibraryWithSource:source options:nil error:&error];
        if (!library) { puts(error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"blend-test";
        desc.fragmentFunction = [library newFunctionWithName:@"frag"];
        if ([dev newRenderPipelineStateWithDescriptor:desc error:&error] || !error) return 2;
        desc.vertexFunction = [library newFunctionWithName:@"vert"];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].bufferIndex = 2;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
        vd.attributes[1].bufferIndex = 2;
        vd.attributes[1].offset = 8;
        vd.layouts[2].stride = 12;
        desc.vertexDescriptor = vd;
        MTLRenderPipelineColorAttachmentDescriptor *color = desc.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        color.writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
        error = nil;
        id<MTLRenderPipelineState> first = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!first || first.device != dev || ![first.label isEqualToString:@"blend-test"]) {
            printf("first pipeline: %s\n",error.localizedDescription.UTF8String); return 3;
        }
        library = [dev newLibraryWithSource:source options:nil error:&error];
        desc.vertexFunction = [library newFunctionWithName:@"vert"];
        desc.fragmentFunction = [library newFunctionWithName:@"frag"];
        desc.label = @"second label";
        id<MTLRenderPipelineState> second = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!second || ![second.label isEqualToString:desc.label] || ![first.label isEqualToString:@"blend-test"]) return 4;
        color.pixelFormat = MTLPixelFormatBGRA8Unorm;
        color.blendingEnabled = NO;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        desc.rasterSampleCount = 4;
        if (![dev newRenderPipelineStateWithDescriptor:desc error:&error]) return 5;
        puts("Metal D3D12 PSO vertex layout, blend mask, multisample depth, separate libraries and labels verified");
    }
    return 0;
}
