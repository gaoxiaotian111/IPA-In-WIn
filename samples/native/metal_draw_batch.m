#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V {float4 position [[position]];}; struct F {float4 color [[color(0)]];};"
            "struct Input {float2 xy [[attribute(0)]];};\n"
            "vertex V vert(Input p [[stage_in]]) {V v; v.position=float4(p.xy,0,1);return v;}\n"
            "fragment F frag(texture2d<float,access::sample> t [[texture(0)]],sampler s [[sampler(0)]])"
            "{F f; f.color=t.sample(s,float2(0.5));return f;}";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:msl options:nil error:&error];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vert"];
        pd.fragmentFunction = [lib newFunctionWithName:@"frag"];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8;
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!pipeline) { printf("batch pipeline: %s\n",error.localizedDescription.UTF8String); return 1; }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const float vertices[] = {-1,-1,3,-1,-1,3};
        id<MTLBuffer> positions = [device newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
        const uint8_t rgba[2][4] = {{31,71,203,255},{246,117,52,255}};
        id<MTLTexture> samples[2];
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        for (unsigned i = 0; i < 2; ++i) {
            samples[i] = [device newTextureWithDescriptor:desc];
            [samples[i] replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:rgba[i] bytesPerRow:4];
        }
        desc.width = 72;
        desc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> output = [device newTextureWithDescriptor:desc];
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = output;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        double start = CACurrentMediaTime();
        for (unsigned frame = 0; frame < 10; ++frame) @autoreleasepool {
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:positions offset:0 atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            for (unsigned x = 0; x < 72; ++x) {
                [enc setScissorRect:(MTLScissorRect){x,0,1,1}];
                [enc setFragmentTexture:samples[(x+frame)%2] atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
            uint8_t pixels[72][4];
            [output getBytes:pixels bytesPerRow:sizeof(pixels) fromRegion:MTLRegionMake2D(0,0,72,1) mipmapLevel:0];
            for (unsigned x = 0; x < 72; ++x)
                if (memcmp(pixels[x],rgba[(x+frame)%2],4)) { printf("batch mismatch at %u,%u\n",frame,x); return 2; }
        }
        printf("720 independent descriptor bindings verified in %.1f ms\n",(CACurrentMediaTime()-start)*1000);
        // Change each texture from an attachment to a shader input and back,
        // without a clear, copy or command-list boundary between passes.
        id<MTLCommandBuffer> pingPong = [queue commandBuffer];
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        for (unsigned i = 0; i < 3; ++i) {
            pass.colorAttachments[0].texture = samples[(i+1)%2];
            id<MTLRenderCommandEncoder> enc = [pingPong renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:positions offset:0 atIndex:0];
            [enc setFragmentTexture:samples[i%2] atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [pingPong commit]; [pingPong waitUntilCompleted];
        for (unsigned i = 0; i < 2; ++i) {
            uint8_t pixel[4];
            [samples[i] getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
            if (memcmp(pixel,rgba[0],4)) return 3;
        }
        puts("alternating render-target and shader-input roles verified");
    }
    return 0;
}
