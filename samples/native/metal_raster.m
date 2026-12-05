#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Attr { float2 xy [[attribute(0)]]; uchar4 tint [[attribute(1)]]; };"
            "struct V { float4 p [[position]]; float4 rgba; };"
            "struct Camera { uint index; float4x4 transforms[2]; float4 color; };"
            "vertex V vs(Attr a [[stage_in]], constant Camera &camera [[buffer(1)]]) {"
            " float4x4 projection = camera.transforms[0] * camera.transforms[camera.index];"
            " return (V){.rgba=camera.color * (float4(a.tint) / 255.0), .p=projection * float4(a.xy * 0.5,0.5,1)}; }"
            "fragment float4 fs(V v [[stage_in]], texture2d<half> image [[texture(0)]]) {"
            " constexpr sampler s(coord::normalized, min_filter::nearest, mag_filter::linear, mip_filter::linear);"
            " return v.rgba * image.sample(s, float2(0.5)); }";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"fs"];
        desc.vertexDescriptor = [MTLVertexDescriptor vertexDescriptor];
        desc.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat2;
        desc.vertexDescriptor.attributes[1].format = MTLVertexFormatUChar4;
        desc.vertexDescriptor.attributes[1].offset = 8;
        desc.vertexDescriptor.layouts[0].stride = 12;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!state) { printf("raster shader: %s\n", error.localizedDescription.UTF8String); return 1; }
        desc.rasterizationEnabled = NO;
        id<MTLRenderPipelineState> discard = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!discard) { printf("discard pipeline: %s\n", error.localizedDescription.UTF8String); return 4; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        td.pixelFormat = MTLPixelFormatDepth16Unorm;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depth = [device newTextureWithDescriptor:td];
        MTLTextureDescriptor *paletteDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:2 height:1 mipmapped:NO];
        paletteDesc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> palette = [device newTextureWithDescriptor:paletteDesc];
        const uint8_t texels[] = {255,0,255,255, 255,128,255,255};
        [palette replaceRegion:MTLRegionMake2D(0,0,2,1) mipmapLevel:0 withBytes:texels bytesPerRow:8];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 0.5;
        pass.depthAttachment.storeAction = MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> enc = [commands renderCommandEncoderWithDescriptor:pass];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess;
        dd.depthWriteEnabled = YES;
        [enc setDepthStencilState:[device newDepthStencilStateWithDescriptor:dd]];
        [enc setRenderPipelineState:state];
        [enc setFragmentTexture:palette atIndex:0];
        struct { float xy[2]; uint8_t tint[4]; } vertices[] = {
            {{-1,-1}, {255,127,0,255}}, {{3,-1}, {255,127,0,255}}, {{-1,3}, {255,127,0,255}}
        };
        struct { uint32_t index, padding[3]; float transforms[2][16], color[4]; } camera = {
            1, {0}, {{1,0,0,0, 0,1,0,0, 0,0,1,0, 0.5f,0,0,1},
                     {2,0,0,0, 0,2,0,0, 0,0,1,0, 0,0,0,1}}, {1,0,0,1}
        };
        [enc setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
        // A nearer discarded triangle would occlude the subsequent color draws if it wrote D16.
        camera.transforms[1][14] = -0.4f;
        [enc setVertexBytes:&camera length:sizeof(camera) atIndex:1];
        [enc setRenderPipelineState:discard];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        camera.transforms[1][14] = 0;
        [enc setRenderPipelineState:state];
        [enc setVertexBytes:&camera length:sizeof(camera) atIndex:1];
        [enc setDepthBias:8 slopeScale:1 clamp:0.01f];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        camera.color[0] = 0; camera.color[1] = 1;
        [enc setVertexBytes:&camera length:sizeof(camera) atIndex:1];
        [enc setScissorRect:(MTLScissorRect){0,0,4,8}];
        [enc setDepthBias:-8 slopeScale:0 clamp:-0.01f];
        [enc setTriangleFillMode:MTLTriangleFillModeFill];
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Repeat after the live draws with a distinct color and a passing depth.
        camera.transforms[1][14] = -0.4f;
        camera.color[1] = 0;
        [enc setVertexBytes:&camera length:sizeof(camera) atIndex:1];
        [enc setRenderPipelineState:discard];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setDepthStoreAction:MTLStoreActionDontCare];
        [enc endEncoding]; [commands commit]; [commands waitUntilCompleted];
        uint8_t pixels[8][8][4];
        [target getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
        for (unsigned y=0; y<8; ++y) for (unsigned x=0; x<8; ++x) {
            const uint8_t expected[] = {0, x>=2 && x<4?32:0, 0, 255};
            if (memcmp(expected, pixels[y][x], 4)) {
                printf("raster pixel %u,%u RGBA %u/%u/%u/%u, expected 0/%u/0/255\n",
                    x,y,pixels[y][x][0],pixels[y][x][1],pixels[y][x][2],pixels[y][x][3],expected[1]);
                return 2;
            }
        }
        puts("64 D16 depth bias pixels, float4x4 projection and uchar4 vertex color verified");
    }
    return 0;
}
