#include <metal_stdlib>
using namespace metal;

struct Settings {
    float weight;
    float3 origin;
    uint slice;
};
struct Pixel {
    float4 color [[color(0)]];
};

fragment Pixel check_sample(float4 position [[position]],
                            constant Settings& settings [[buffer(1)]],
                            texture2d_array<float, access::sample> image [[texture(2)]],
                            sampler filtering [[sampler(3)]]) {
    Pixel result;
    float2 uv = position.xy * settings.weight + settings.origin.xy;
    result.color = image.sample(filtering, uv, settings.slice);
    return result;
}
