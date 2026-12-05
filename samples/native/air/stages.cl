// GPU-only functions for metal_air.m: shared threadgroup memory and atomics,
// textures, and the vertex and fragment stages. Structures are returned through
// a pointer here; build_air_library.py adds entry points with Metal's signatures.
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
typedef global struct texture_opaque *texture;
typedef constant struct sampler_opaque *sampler;
#define AIR(name) __asm__("air." name)
void barrier_group(int flags, int scope) AIR("wg.barrier") __attribute__((convergent));
uint add_shared(local uint *, uint, int, int) AIR("atomic.local.add.u.i32");
uint add_device(global uint *, uint, int, int) AIR("atomic.global.add.u.i32");
uint max_device(global uint *, uint, int, int) AIR("atomic.global.max.u.i32");
float4 read_2d(texture, int2, int) AIR("read_texture_2d.v4f32");
void write_2d(texture, int2, float4, int) AIR("write_texture_2d.v4f32");
float4 sample_2d(texture, sampler, float2, bool, int2, bool, float) AIR("sample_texture_2d.v4f32");
uint4 sample_uint(texture, sampler, float2, bool, int2, bool, float) AIR("sample_texture_2d.v4i32");
float4 sample_grad(texture, sampler, float2, float2, float2, float, bool, int2, int) AIR("sample_texture_2d_grad.v4f32");
void gradient_pixels(texture t, sampler s, global float *out, uint index) {
    // Four texels at level 0. A gradient of one half selects level 1.
    float slope = index ? 0.5f : 0.125f;
    out[index] = sample_grad(t, s, (float2)(0.375f), (float2)(slope,0), (float2)(0,slope),
                             0, true, (int2)(1,0), 0).x;
}
void integer_pixels(texture t, sampler s, global uint *out, uint index) {
    float2 uv = (float2)((index + 0.5f) / 4.0f, 0.5f);
    out[index] = sample_uint(t, s, uv, false, (int2)(0), true, 0).x;
}
float compare_2d(texture, sampler, int, float2, float, bool, int2, bool, float) AIR("sample_compare_depth_2d.f32");
void discard_fragment(void) AIR("discard_fragment");
float dfdx(float) AIR("dfdx.f32");

// Every thread adds to shared memory, waits, and reads what its neighbour wrote.
void groups(global uint *out, global uint *counters, uint id, uint lane, uint3 group, uint3 size, local uint *slots, local uint *sum) {
    slots[lane] = id * 10 + 1;
    if (lane == 0) *sum = 0;
    barrier_group(2, 1);
    add_shared(sum, slots[(lane + 1) % size.x], 0, 1);
    barrier_group(2, 1);
    out[id] = *sum + (slots[(lane + size.x - 1) % size.x] << 16) + group.x * 0x1000000;
    add_device(counters, id, 0, 2);
    max_device(counters + 1, id ^ 5, 0, 2);
}
// Reads level 1, samples level 0 between texels, and writes both.
void image(texture from, texture to, sampler s, uint2 p) {
    const float4 a = read_2d(from, (int2)(p.x & 1, p.y & 1), 1);
    const float4 b = sample_2d(from, s, (float2)(0.5f, 0.5f), true, (int2)(0, 0), true, 0.0f);
    write_2d(to, (int2)(p.x, p.y), p.x < 4 ? a : b, 0);
}

struct Vertex { float4 position; float2 uv; float3 color; uint id; };
struct PointVertex { float4 position; float size; float tone; };
void point_vertex_body(struct PointVertex *out, uint id) {
    out->position = id ? (float4)(0.5f,0,0.5f,1) : (float4)(-1,0,1,2);
    out->size = id ? 2 : 4;
    out->tone = id ? 0.75f : 0.25f;
}
void point_fragment_body(half4 *out, float2 uv, float tone) {
    *out = (half4)((half)uv.x,(half)uv.y,(half)tone,(half)1);
}
// position and colour from [[stage_in]], an offset for each instance from a buffer
void vertex_body(struct Vertex *out, float3 position, half4 color, constant float4 *offsets, uint vid, uint iid) {
    out->position = (float4)(position + offsets[iid].xyz, 1.0f);
    out->uv = position.xy * 0.5f + 0.5f;
    out->color = (float3)(color.x, color.y, color.z);
    out->id = vid + iid * 100;
}
void textured_body(half4 *out, float4 position, float3 color, float2 uv, uint id, texture t, sampler s, constant float4 *tint) {
    const float4 c = sample_2d(t, s, uv, true, (int2)(0, 0), false, 0.0f);
    if (position.x < 2.0f && position.y < 2.0f) discard_fragment();
    const float slope = dfdx(position.x); // 1 everywhere
    const float4 r = (float4)(c.xyz * color * slope, 1.0f) * *tint;
    *out = (half4)((half)r.x, (half)r.y, (half)r.z, (half)(id / 255.0f));
}
// framebuffer fetch: programmable blending of the colour below
void blend_body(half4 *out, half4 below, constant float4 *tint) {
    *out = below * (half)0.5f + (half4)((half)tint->x, (half)tint->y, (half)tint->z, (half)0.5f);
}
void shadow_body(half4 *out, float4 position, texture depth, sampler s) {
    const float lit = compare_2d(depth, s, 1, position.xy * (1.0f / 16), 0.5f, true, (int2)(0, 0), true, 0.0f);
    *out = (half4)((half)lit, (half)position.z, (half)position.w, (half)1.0f);
}void unlinked_body(half4 *out, float3 missing) { *out = (half4)((half)missing.x); }
