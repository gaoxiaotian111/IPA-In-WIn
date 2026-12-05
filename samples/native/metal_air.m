// Precompiled Metal library: every kernel result is compared with the same
// algorithms compiled for the CPU, every pixel with a value known beforehand.
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

int probe_setup(void *params, void *inputs, int count);
uint32_t probe_cpu(void *out, const void *params, const void *inputs, uint32_t id);

static id<MTLDevice> dev;
static id<MTLLibrary> lib;
static id<MTLCommandQueue> queue;

static int fail(const char *what, NSError *error) {
    printf("%s: %s\n", what, error.localizedDescription.UTF8String);
    return 1;
}
static id<MTLComputePipelineState> kernel(NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> state = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
    if (!state) fail(name.UTF8String, error);
    return state;
}
static id<MTLTexture> target(MTLPixelFormat format, int size, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:size height:size mipmapped:NO];
    d.usage = usage;
    return [dev newTextureWithDescriptor:d];
}
static int near_word(uint32_t got, uint32_t want, float relative) {
    float a, b;
    memcpy(&a, &got, 4);
    memcpy(&b, &want, 4);
    return fabsf(a - b) <= 2e-5f + relative * fabsf(b); // fast math and the precision D3D12 asks of trigonometry
}

static int integer_sampling(void) {
    const uint32_t words[] = {0x12345678, 0x80000001, UINT32_MAX, 17};
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [dev newTextureWithDescriptor:desc];
    [input replaceRegion:MTLRegionMake2D(0,0,4,1) mipmapLevel:0 withBytes:words bytesPerRow:sizeof(words)];
    id<MTLBuffer> output = [dev newBufferWithLength:sizeof(words) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"integer_pixels"] error:&error];
    if (!pipeline) return fail("integer sampling pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setTexture:input atIndex:0];
    [enc setSamplerState:[dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] atIndex:0];
    [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    if (memcmp(output.contents, words, sizeof(words))) return puts("integer sampling pixel mismatch"), 1;
    puts("four point-sampled R32Uint texels retained all 32 bits");
    return 0;
}

static int gradient_sampling(void) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:4 mipmapped:YES];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> image = [dev newTextureWithDescriptor:desc];
    for (unsigned level=0; level<3; ++level) {
        unsigned width = 4 >> level;
        float values[16];
        for (unsigned i=0; i<width*width; ++i) values[i] = (float)(level*100 + i);
        [image replaceRegion:MTLRegionMake2D(0,0,width,width) mipmapLevel:level withBytes:values bytesPerRow:width*sizeof(float)];
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.mipFilter = MTLSamplerMipFilterNearest;
    NSError *error = nil;
    id<MTLComputePipelineState> state = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gradient_pixels"] error:&error];
    if (!state) return fail("gradient pipeline", error);
    id<MTLBuffer> output = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [command computeCommandEncoder];
    [enc setComputePipelineState:state]; [enc setTexture:image atIndex:0];
    [enc setSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0]; [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [command commit]; [command waitUntilCompleted];
    const float *actual = output.contents;
    if (actual[0]!=6 || actual[1]!=101) return printf("gradient texels %f and %f\n",actual[0],actual[1]),1;
    puts("AIR gradients selected mip levels 0 and 1 with a texel offset");
    return 0;
}

static int compute(void) {
    enum { count = 64 };
    const int size = probe_setup(NULL, NULL, 0);
    id<MTLBuffer> params = [dev newBufferWithLength:size options:0], inputs = [dev newBufferWithLength:count * 16 options:0];
    const int cases = probe_setup(params.contents, inputs.contents, count);
    id<MTLBuffer> out = [dev newBufferWithLength:count * cases * 16 options:0];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
    [e setComputePipelineState:kernel(@"probe")];
    [e setBuffer:out offset:0 atIndex:0];
    [e setBuffer:params offset:0 atIndex:1];
    [e setBuffer:inputs offset:0 atIndex:2];
    [e dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    // Variables shared by a threadgroup: 8 threads, 3 groups.
    id<MTLBuffer> shared = [dev newBufferWithLength:24 * 4 options:0], counters = [dev newBufferWithLength:8 options:0];
    [e setComputePipelineState:kernel(@"groups")];
    [e setBuffer:shared offset:0 atIndex:0];
    [e setBuffer:counters offset:0 atIndex:1];
    [e dispatchThreadgroups:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    // Mip level 1 is read, level 0 is sampled between its four middle texels.
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:YES];
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> from = [dev newTextureWithDescriptor:d];
    uint32_t level0[16], level1[4] = {0xff000001, 0xff000203, 0xff040005, 0x80060700};
    for (int i = 0; i < 16; ++i) level0[i] = 0xff000000;
    level0[5] = 0xff0000ff, level0[6] = 0xff00ff00, level0[9] = 0xffff0000, level0[10] = 0xffffffff;
    [from replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:level0 bytesPerRow:16];
    [from replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:1 withBytes:level1 bytesPerRow:8];
    id<MTLTexture> to = target(MTLPixelFormatRGBA8Unorm, 8, MTLTextureUsageShaderWrite);
    uint32_t pixels[64] = {0};
    [to replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:pixels bytesPerRow:32];
    id<MTLTexture> srgb = target(MTLPixelFormatRGBA8Unorm_sRGB, 8, MTLTextureUsageShaderWrite);
    [srgb replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:pixels bytesPerRow:32];
    MTLSamplerDescriptor *linear = [MTLSamplerDescriptor new];
    linear.minFilter = linear.magFilter = MTLSamplerMinMagFilterLinear;
    linear.mipFilter = MTLSamplerMipFilterNearest;
    [e setComputePipelineState:kernel(@"image")];
    [e setTexture:from atIndex:0];
    [e setTexture:to atIndex:1];
    [e setSamplerState:[dev newSamplerStateWithDescriptor:linear] atIndex:0];
    [e dispatchThreads:MTLSizeMake(7, 5, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [e setTexture:srgb atIndex:1];
    [e dispatchThreads:MTLSizeMake(7, 5, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [e endEncoding];
    [commands commit];
    [commands waitUntilCompleted];

    int wrong = 0;
    const uint32_t *got = out.contents;
    static uint32_t cpu[count * 128];
    if (cases > 32) return puts("more cases than the CPU buffer holds"), 1;
    for (uint32_t id = 0; id < count; ++id) {
        const uint32_t floats = probe_cpu(cpu, params.contents, inputs.contents, id);
        for (int i = 0; i < cases * 4; ++i) {
            const uint32_t value = got[id * cases * 4 + i], want = cpu[id * cases * 4 + i];
            if (value == want || ((floats >> (i / 4) & 1) && near_word(value, want, i == 15 ? 1.0f / 1024 : 6e-5f))) continue; // word 15 is a half
            float a, b;
            memcpy(&a, &value, 4);
            memcpy(&b, &want, 4);
            if (++wrong <= 40) printf("thread %u case %d word %d: gpu %08x (%g) cpu %08x (%g)\n", id, i / 4, i % 4, value, a, want, b);
        }
    }
    if (wrong) return printf("%d of %d words differ\n", wrong, count * cases * 4), 1;
    const uint32_t *s = shared.contents, *c = counters.contents;
    for (uint32_t id = 0; id < 24; ++id) {
        const uint32_t base = id / 8 * 8, sum = 8 * (base * 10 + 1) + 280;
        const uint32_t expect = sum + (((base + (id + 7) % 8) * 10 + 1) << 16) + id / 8 * 0x1000000;
        if (s[id] != expect) return printf("threadgroup word %u: %08x expected %08x\n", id, s[id], expect), 1;
    }
    if (c[0] != 276 || c[1] != 23) return printf("atomics %u %u\n", c[0], c[1]), 1;
    [to getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    for (int i = 0; i < 64; ++i) {
        const int x = i % 8, y = i / 8;
        const uint32_t expect = x >= 7 || y >= 5 ? 0 : x < 4 ? level1[(y & 1) * 2 + (x & 1)] : 0xff808080;
        if (pixels[i] != expect && !(expect == 0xff808080 && pixels[i] == 0xff7f7f7f))
            return printf("image %d,%d: %08x expected %08x\n", x, y, pixels[i], expect), 1;
    }
    [srgb getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    for (int i = 0; i < 64; ++i) {
        const int x = i % 8, y = i / 8;
        if (x >= 7 || y >= 5) {
            if (pixels[i]) return printf("sRGB write outside grid at %d,%d\n", x, y), 1;
            continue;
        }
        const uint32_t source = level1[(y & 1) * 2 + (x & 1)];
        for (int k = 0; k < 4; ++k) {
            const double v = x < 4 ? ((source >> (8 * k)) & 255) / 255.0 : k == 3 ? 1.0 : 0.5;
            const double encoded = k == 3 ? v : v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
            const int expected = (int)lround(encoded * 255), got = (pixels[i] >> (8 * k)) & 255;
            if (abs(got - expected) > 1)
                return printf("sRGB %d,%d channel %d: %d expected %d\n", x, y, k, got, expected), 1;
        }
    }
    puts("AIR compute matched linear and sRGB texture bytes including alpha and grid edges");
    return 0;
}

static id<MTLRenderPipelineState> pipeline(NSString *fragment, MTLPixelFormat depth, NSError **error) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vertex_main"];
    d.fragmentFunction = fragment ? [lib newFunctionWithName:fragment] : nil;
    if (fragment) d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.depthAttachmentPixelFormat = depth;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat3;
    v.attributes[1].format = MTLVertexFormatUChar4Normalized;
    v.attributes[1].offset = 12;
    v.layouts[0].stride = 16;
    d.vertexDescriptor = v;
    return [dev newRenderPipelineStateWithDescriptor:d options:0 reflection:nil error:error];
}

struct Corner { float x, y, z; uint32_t color; };
static int point_sprites(void) {
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"point_vertex"];
    desc.fragmentFunction = [lib newFunctionWithName:@"point_fragment"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) return fail("point sprite pipeline", error);
    MTLTextureDescriptor *targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:8 mipmapped:NO];
    targetDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [dev newTextureWithDescriptor:targetDesc];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:2];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    uint8_t pixels[8][16][4];
    [target getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0,0,16,8) mipmapLevel:0];
    for (int y=0; y<8; ++y) for (int x=0; x<16; ++x) {
        int first = x>=2 && x<6 && y>=2 && y<6, second = x>=11 && x<13 && y>=3 && y<5;
        int expected[4] = {0};
        if (first || second) {
            int size = first ? 4 : 2;
            expected[0] = (int)lroundf(255*(x-(first?2:11)+0.5f)/size);
            expected[1] = (int)lroundf(255*(y-(first?2:3)+0.5f)/size);
            expected[2] = first ? 64 : 191;
            expected[3] = 255;
        }
        for (int k=0; k<4; ++k) if (abs(pixels[y][x][k]-expected[k])>1) {
            printf("point sprite %d,%d channel %d got %u expected %d\n", x,y,k,pixels[y][x][k],expected[k]);
            return 1;
        }
    }
    puts("4x4 and 2x2 point sprites, fragment coordinates and untouched pixels verified");
    return 0;
}

static int render(void) {
    NSError *error = nil;
    if (pipeline(@"unlinked", 0, &error)) return puts("a fragment input without a vertex output was accepted"), 1;
    if (![error.localizedDescription containsString:@"user(missing)"]) return fail("link error", error);
    id<MTLRenderPipelineState> depth_only = pipeline(nil, MTLPixelFormatDepth32Float, &error), textured = pipeline(@"textured", 0, &error),
        blend = pipeline(@"blend", 0, &error), shadow = pipeline(@"shadow", 0, &error);
    if (!depth_only || !textured || !blend || !shadow) return fail("pipeline", error);
    // Two quads of four corners. The second, yellow one is drawn through a base vertex.
    const struct Corner quads[8] = {{-1, -1, 0, 0}, {-1, 1, 0, 0}, {1, -1, 0, 0}, {1, 1, 0, 0},
        {-1, -1, 0, 0xff00ffff}, {-1, 1, 0, 0xff00ffff}, {1, -1, 0, 0xff00ffff}, {1, 1, 0, 0xff00ffff}};
    const uint16_t strip[4] = {0, 1, 2, 3};
    id<MTLBuffer> vertices = [dev newBufferWithBytes:quads length:sizeof(quads) options:0];
    id<MTLBuffer> indices = [dev newBufferWithBytes:strip length:sizeof(strip) options:0];
    id<MTLTexture> map = target(MTLPixelFormatDepth32Float, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> color = target(MTLPixelFormatRGBA8Unorm, 16, MTLTextureUsageRenderTarget);
    id<MTLTexture> lit = target(MTLPixelFormatRGBA8Unorm, 16, MTLTextureUsageRenderTarget);
    id<MTLTexture> image = target(MTLPixelFormatRGBA8Unorm, 2, MTLTextureUsageShaderRead);
    const uint32_t texels[4] = {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff};
    [image replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    MTLDepthStencilDescriptor *writes = [MTLDepthStencilDescriptor new];
    writes.depthWriteEnabled = YES;
    MTLSamplerDescriptor *compare = [MTLSamplerDescriptor new];
    compare.compareFunction = MTLCompareFunctionLess;
    id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], less = [dev newSamplerStateWithDescriptor:compare];

    id<MTLCommandBuffer> commands = [queue commandBuffer];
    // Depth 0.25 on the left half (instance 1 moves the quad by -1), cleared to 1 on the right.
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.depthAttachment.texture = map;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.clearDepth = 1;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
    const float offsets[8] = {9, 9, 9, 9, -1, 0, 0.25f, 0}, none[4] = {0, 0, 0, 0};
    [e setRenderPipelineState:depth_only];
    [e setDepthStencilState:[dev newDepthStencilStateWithDescriptor:writes]];
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:offsets length:sizeof(offsets) atIndex:2];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:1];
    [e endEncoding];

    pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    e = [commands renderCommandEncoderWithDescriptor:pass];
    const float white[4] = {1, 1, 1, 1}, tint[4] = {0.25f, 0, 0.5f, 0};
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:none length:sizeof(none) atIndex:2];
    [e setRenderPipelineState:textured];
    [e setFragmentTexture:image atIndex:3];
    [e setFragmentSamplerState:nearest atIndex:1];
    [e setFragmentBytes:white length:sizeof(white) atIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:4 indexType:MTLIndexTypeUInt16 indexBuffer:indices
           indexBufferOffset:0 instanceCount:1 baseVertex:4 baseInstance:0];
    // Two draws, each reads the colour that the previous one left.
    [e setRenderPipelineState:blend];
    [e setScissorRect:(MTLScissorRect){0, 8, 16, 8}];
    [e setFragmentBytes:tint length:sizeof(tint) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];

    pass.colorAttachments[0].texture = lit;
    e = [commands renderCommandEncoderWithDescriptor:pass];
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:none length:sizeof(none) atIndex:2];
    [e setRenderPipelineState:shadow];
    [e setFragmentTexture:map atIndex:0];
    [e setFragmentSamplerState:less atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    [commands commit];
    [commands waitUntilCompleted];

    uint32_t pixels[256];
    [color getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (int i = 0; i < 256; ++i) {
        const int x = i % 16, y = i / 16;
        const uint32_t got = pixels[i], yellow = texels[(y < 8) * 2 + (x >= 8)] & 0xffff; // v grows upwards
        if (y >= 8) { // below * 0.5 + tint, twice
            for (int k = 0; k < 3; ++k) {
                const float below = (yellow >> (8 * k) & 255) / 255.0f, want = (below * 0.5f + tint[k]) * 0.5f + tint[k];
                if (fabsf((got >> (8 * k) & 255) - want * 255) > 1.01f) return printf("blend %d,%d: %08x\n", x, y, got), 1;
            }
        } else if (x < 2 && y < 2) {
            if (got) return printf("discard %d,%d: %08x\n", x, y, got), 1;
        } else {
            if ((got & 0xffffff) != yellow) return printf("textured %d,%d: %08x expected %08x\n", x, y, got, yellow), 1;
            if (got >> 24 != 4 && got >> 24 != 5) // the first vertex of each triangle, from base vertex 4
                return printf("flat vertex id %d,%d: %08x\n", x, y, got), 1;
        }
    }
    [lit getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (int i = 0; i < 256; ++i) {
        const uint32_t expect = i % 16 < 8 ? 0xffff0000 : 0xffff00ff; // 0.5 < 0.25 is dark, 0.5 < 1 is lit
        if (pixels[i] != expect) return printf("shadow %d,%d: %08x expected %08x\n", i % 16, i / 16, pixels[i], expect), 1;
    }
    return 0;
}

// Relocate a valid test library's bitcode past 4 GiB. No padding is written.
// Reuse the compute/pixel tests after unlink to exercise deferred shader reads.
static id<MTLLibrary> largeLibrary(NSData *bytes, NSError **error) {
    if (bytes.length < 88) return nil;
    const uint8_t *src = bytes.bytes;
    uint64_t code, length;
    memcpy(&code, src + 72, 8);
    memcpy(&length, src + 80, 8);
    if (code < 88 || code > bytes.length || length != bytes.length - code) return nil;
    NSMutableData *directory = [NSMutableData dataWithBytes:src length:code];
    const uint64_t far = UINT64_C(0x100000000) + code;
    const uint64_t size = far + length;
    memcpy((uint8_t *)directory.mutableBytes + 16, &size, 8);
    memcpy((uint8_t *)directory.mutableBytes + 72, &far, 8);
    NSString *path = @"/private/var/tmp/test-large.metallib";
    int fd = open(path.fileSystemRepresentation, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd < 0) return nil;
    BOOL ok = pwrite(fd, directory.bytes, code, 0) == code &&
              pwrite(fd, src + code, length, far) == length;
    if (close(fd)) ok = NO;
    id<MTLLibrary> library = ok ? [dev newLibraryWithFile:path error:error] : nil;
    if (unlink(path.fileSystemRepresentation)) return nil;
    return library;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        NSError *error = nil;
        NSString *path = [NSBundle.mainBundle pathForResource:@"default" ofType:@"metallib"];
        lib = [dev newDefaultLibrary];
        if (!lib || ![dev newLibraryWithFile:path error:&error]) return fail("library", error);
        NSData *bytes = [NSData dataWithContentsOfFile:path];
        dispatch_data_t data = dispatch_data_create(bytes.bytes, bytes.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        if ([dev newLibraryWithData:data error:&error].functionNames.count != 12) return fail("library data", error);
        if ([dev newLibraryWithData:dispatch_data_create("MTLBx", 5, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&error] || !error)
            return puts("damaged library accepted"), 1;
        if (argc == 2 && !strcmp(argv[1], "large")) {
            lib = largeLibrary(bytes, &error);
            if (!lib || lib.functionNames.count != 12) return fail("large file", error);
        }
        if ([lib newFunctionWithName:@"none"] || [lib newFunctionWithName:@"textured"].functionType != MTLFunctionTypeFragment ||
            [lib newFunctionWithName:@"probe"].functionType != MTLFunctionTypeKernel) return puts("function lookup"), 1;
        if (argc == 2 && !strcmp(argv[1], "points")) return point_sprites();
        if (argc == 2 && !strcmp(argv[1], "gradient")) return gradient_sampling();
        if (integer_sampling() || gradient_sampling() || compute() || render()) return 1;
        puts("precompiled library: 5632 kernel words equal to the CPU, 576 pixels verified");
        return 0;
    }
}
