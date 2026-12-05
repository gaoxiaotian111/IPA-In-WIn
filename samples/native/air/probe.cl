// One algorithm set, compiled twice: as AIR for the GPU (through the metallib
// path) and as arm64 code for the CPU. metal_air.m compares the two results.
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
#define CASES 22

struct Inner { uchar b[6]; short s; half2 h; };
struct Params {
    float4 m[4];
    float3 dir;
    float w;
    int k[5];
    struct Inner inner[3];
    uint flags;
};

#ifdef __SPIR__
#define AIR(name) __asm__("air." name) __attribute__((const))
float f_sin(float) AIR("fast_sin.f32");
float f_cos(float) AIR("fast_cos.f32");
float f_exp(float) AIR("fast_exp.f32");
float f_log(float) AIR("fast_log.f32");
float f_exp2(float) AIR("fast_exp2.f32");
float f_log2(float) AIR("fast_log2.f32");
float f_pow(float, float) AIR("fast_pow.f32");
float f_atan2(float, float) AIR("fast_atan2.f32");
float f_acos(float) AIR("fast_acos.f32");
float f_fmod(float, float) AIR("fast_fmod.f32");
float f_fract(float) AIR("fast_fract.f32");
float f_round(float) AIR("fast_round.f32");
float f_floor(float) AIR("fast_floor.f32");
float f_trunc(float) AIR("fast_trunc.f32");
float f_ceil(float) AIR("ceil.f32");
float f_sign(float) AIR("sign.f32");
float f_rsqrt(float) AIR("rsqrt.f32");
float f_sqrt(float) AIR("sqrt.f32");
float f_min(float, float) AIR("fmin.f32");
float f_max(float, float) AIR("fmax.f32");
float f_clamp(float, float, float) AIR("clamp.f32");
float f_mix(float, float, float) AIR("mix.f32");
float f_abs(float) AIR("fast_fabs.f32");
float3 f_mix3(float3, float3, float3) AIR("mix.v3f32");
float f_dot3(float3, float3) AIR("dot.v3f32");
float f_dot4(float4, float4) AIR("dot.v4f32");
half f_hfloor(half) AIR("floor.f16");
half f_hdot3(half3, half3) AIR("dot.v3f16");
half4 f_hclamp(half4, half4, half4) AIR("clamp.v4f16");
half f_to_half(float) AIR("convert.f.f16.f.f32");
float4 f_to_float4(half4) AIR("convert.f.v4f32.f.v4f16");
int f_to_int(float) AIR("convert.s.i32.f.f32");
uint f_to_uint(float) AIR("convert.u.i32.f.f32");
float f_from_int(int) AIR("convert.f.f32.s.i32");
float f_from_uint(uint) AIR("convert.f.f32.u.i32");
int i_popcount(int) AIR("popcount.i32");
int i_clz(int) AIR("clz.i32");
int i_ctz(int) AIR("ctz.i32");
int i_reverse(int) AIR("reverse_bits.i32");
int i_abs(int) AIR("abs.s.i32");
int i_smin(int, int) AIR("min.s.i32");
int i_smax(int, int) AIR("max.s.i32");
uint i_umin(uint, uint) AIR("min.u.i32");
uint i_umax(uint, uint) AIR("max.u.i32");
int i_clamp(int, int, int) AIR("clamp.s.i32");
uint any4(int4) __asm__("any4"), all4(int4) __asm__("all4"); // bodies from build_air_library.py
#define AS_TABLE constant
#else
float sinf(float); float cosf(float); float expf(float); float logf(float); float exp2f(float); float log2f(float);
float powf(float, float); float atan2f(float, float); float acosf(float); float fmodf(float, float); float roundf(float);
float floorf(float); float truncf(float); float ceilf(float); float sqrtf(float);
static uint any4(int4 m) { return (m.x | m.y | m.z | m.w) != 0; }
static uint all4(int4 m) { return m.x && m.y && m.z && m.w; }
static float f_sin(float x) { return sinf(x); }
static float f_cos(float x) { return cosf(x); }
static float f_exp(float x) { return expf(x); }
static float f_log(float x) { return logf(x); }
static float f_exp2(float x) { return exp2f(x); }
static float f_log2(float x) { return log2f(x); }
static float f_pow(float x, float y) { return powf(x, y); }
static float f_atan2(float y, float x) { return atan2f(y, x); }
static float f_acos(float x) { return acosf(x); }
static float f_fmod(float x, float y) { return fmodf(x, y); }
static float f_fract(float x) { return x - floorf(x); }
static float f_round(float x) { return roundf(x); }
static float f_floor(float x) { return floorf(x); }
static float f_trunc(float x) { return truncf(x); }
static float f_ceil(float x) { return ceilf(x); }
static float f_sign(float x) { return x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f; }
static float f_rsqrt(float x) { return 1.0f / sqrtf(x); }
static float f_sqrt(float x) { return sqrtf(x); }
static float f_min(float x, float y) { return x < y ? x : y; }
static float f_max(float x, float y) { return x > y ? x : y; }
static float f_clamp(float x, float a, float b) { return x < a ? a : x > b ? b : x; }
static float f_mix(float x, float y, float t) { return x + (y - x) * t; }
static float f_abs(float x) { return x < 0 ? -x : x; }
static float3 f_mix3(float3 x, float3 y, float3 t) { return x + (y - x) * t; }
static float f_dot3(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float f_dot4(float4 a, float4 b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
static half f_hfloor(half x) { return (half)floorf((float)x); }
static half f_hdot3(half3 a, half3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static half4 f_hclamp(half4 x, half4 a, half4 b) {
    for (int i = 0; i < 4; ++i) x[i] = x[i] < a[i] ? a[i] : x[i] > b[i] ? b[i] : x[i];
    return x;
}
static half f_to_half(float x) { return (half)x; }
static float4 f_to_float4(half4 x) { return (float4)((float)x.x, (float)x.y, (float)x.z, (float)x.w); }
static int f_to_int(float x) { return (int)x; }
static uint f_to_uint(float x) { return (uint)x; }
static float f_from_int(int x) { return (float)x; }
static float f_from_uint(uint x) { return (float)x; }
static int i_popcount(int v) { int n = 0; for (int i = 0; i < 32; ++i) n += (v >> i) & 1; return n; }
static int i_clz(int v) { int n = 0; while (n < 32 && !((uint)v >> (31 - n) & 1)) ++n; return n; }
static int i_ctz(int v) { int n = 0; while (n < 32 && !((uint)v >> n & 1)) ++n; return n; }
static int i_reverse(int v) { uint r = 0; for (int i = 0; i < 32; ++i) r |= ((uint)v >> i & 1) << (31 - i); return (int)r; }
static int i_abs(int v) { return v < 0 ? -v : v; }
static int i_smin(int a, int b) { return a < b ? a : b; }
static int i_smax(int a, int b) { return a > b ? a : b; }
static uint i_umin(uint a, uint b) { return a < b ? a : b; }
static uint i_umax(uint a, uint b) { return a > b ? a : b; }
static int i_clamp(int v, int a, int b) { return v < a ? a : v > b ? b : v; }
#endif

constant float table[7] = {0.5f, -1.25f, 3.0f, 8.0f, -0.75f, 2.5f, 16.0f};
constant uint pairs[3][2] = {{3u, 70000u}, {0xfffffffeu, 9u}, {5u, 12345678u}};

struct Hit { float3 where; float far; int steps; };
__attribute__((noinline)) static struct Hit march(float3 from, float3 dir, int limit) {
    struct Hit h = {from, 0.0f, 0};
    while (h.steps < limit) {
        const float d = f_sqrt(f_dot3(h.where, h.where)) - 1.0f;
        if (d < 0.01f) break;
        h.where += dir * d * 0.5f;
        h.far += d * 0.5f;
        ++h.steps;
    }
    return h;
}

static uint4 floats(float a, float b, float c, float d) { return as_uint4((float4)(a, b, c, d)); }
static uint4 ints(int a, int b, int c, int d) { return (uint4)((uint)a, (uint)b, (uint)c, (uint)d); }

// Cases whose words are floats; the others must be equal bit by bit.
#define FLOAT_CASES ((1u<<2)|(1u<<3)|(1u<<5)|(1u<<7)|(1u<<8)|(1u<<10)|(1u<<11)|(1u<<12)|(1u<<15)|(1u<<16)|(1u<<18)|(1u<<19))

static void run(global uint4 *out, constant struct Params *p, global const float4 *in, uint id) {
    const float4 v = in[id];
    const int a = (int)(id * 2654435761u), b = p->k[id % 5];
    global uint4 *o = out + id * CASES;
    o[0] = ints(a + b * 7, a / b, a % b, (a << (id & 31)) ^ (a >> 5));
    o[1] = (uint4)((uint)a / (uint)(b < 0 ? -b : b), (uint)a % 1000u, (uint)a >> (id & 31), ~(uint)a | 0x10u);
    const float3 cross3 = v.yzx * p->dir.zxy - v.zxy * p->dir.yzx;
    o[2] = floats(cross3.x, cross3.y, cross3.z, f_dot3(v.xyz, p->dir));
    const half4 h = (half4)(p->inner[id % 3].h, f_to_half(v.x * 0.125f), (half)1.5f);
    const half4 limited = f_hclamp(h * (half)2.0f + (half)0.25f, (half4)((half)-1.0f), (half4)((half)3.0f));
    const float4 wide = f_to_float4(limited);
    o[3] = floats(wide.x, wide.y, wide.z, (float)f_hdot3(h.xyz, limited.xyz) + (float)f_hfloor(h.z));
    int sum = 0, rounds = 0;
    for (int i = 0; i < (int)id; ++i) {
        if (i % 4 == 3) continue;
        for (int j = i; j > 0; j /= 2) { sum += j ^ p->k[j % 5]; ++rounds; if (sum > 5000) break; }
        if (sum < -5000) break;
    }
    o[4] = ints(sum, rounds, (int)id, 0);
    float picked;
    switch (id % 6) {
    case 0: picked = v.x + 1; break;
    case 1: picked = v.y * 2; break;
    case 2: case 5: picked = v.z - v.w; break;
    case 4: picked = table[id % 7]; break;
    default: picked = -3; break;
    }
    o[5] = floats(picked, v.x > v.y ? v.x : v.w, v.z >= 0 ? 1.0f : v.z, 0.0f);
    int local_array[9];
    for (int i = 0; i < 9; ++i) local_array[i] = p->k[i % 5] * i + (int)id;
    local_array[id % 9] = 77;
    local_array[(id * 5 + 1) % 9] -= 1000;
    int total = 0;
    for (int i = 0; i < 9; ++i) total = total * 3 + local_array[(i * 2) % 9];
    o[6] = ints(total, local_array[(id + 4) % 9], local_array[8], local_array[0]);
    o[7] = floats(table[id % 7], table[(id * 3 + 1) % 7], f_from_uint(pairs[id % 3][id & 1]), 1.0f);
    float4 transformed = (float4)(0.0f);
    for (int i = 0; i < 4; ++i) transformed += p->m[i] * v[i];
    const float4 column = p->m[id & 3];
    o[8] = floats(transformed.x, transformed.y, transformed.z + column[id % 4], f_dot4(column, v));
    const int4 mask = v < v.yzwx;
    o[9] = (uint4)((mask.x ? 1u : 0u) | (mask.y ? 2u : 0u) | (mask.z ? 4u : 0u) | (mask.w ? 8u : 0u), any4(mask), all4(mask),
                   (id > 3 && (p->flags & 4u) && v.x != v.y) ? 11u : 22u);
    const float x = v.x, y = f_abs(v.y) + 0.1f;
    o[10] = floats(f_sin(x), f_cos(x), f_exp(x * 0.25f), f_log(y));
    o[11] = floats(f_pow(y, 1.7f), f_atan2(v.y, v.x), f_fmod(x * 3, 2.5f), f_fract(v.z));
    o[12] = floats(f_exp2(x * 0.5f), f_log2(y), f_acos(f_clamp(x * 0.1f, -1, 1)), f_rsqrt(y));
    o[13] = ints(f_to_int(f_round(v.x * 2)), f_to_int(f_floor(v.y)), f_to_int(f_trunc(v.z * 3)), f_to_int(f_ceil(v.w)));
    o[14] = ints(i_popcount(a), i_clz(a >> (id & 15)), i_ctz(a << (id % 11)), i_reverse(a));
    o[15] = floats(f_min(v.x, v.y), f_max(v.z, v.w), f_mix(v.x, v.y, 0.3f), f_sign(v.w));
    const float3 mixed = f_mix3(v.xyz, p->dir, (float3)(0.25f, 0.5f, p->w));
    o[16] = floats(mixed.x, mixed.y, mixed.z, f_from_int(a));
    o[17] = ints(f_to_int(v.x * 100.0f), (int)f_to_uint(f_abs(v.y) * 1000.0f), i_abs(a), i_clamp(b, -3, 4));
    const struct Hit hit = march(v.xyz + (float3)(3, 3, 3), (float3)(-0.57735f, -0.57735f, -0.57735f), 5 + (int)(id % 20));
    o[18] = floats(hit.where.x, hit.where.y, hit.where.z, hit.far);
    o[19] = floats((float)(p->inner[id % 3].h.y), p->inner[2].s * 0.5f, p->inner[id % 3].b[id % 6] / 255.0f, (float)(a > b));
    // Small loads and stores.
    constant struct Inner *inner = &p->inner[id % 3];
    global uchar *bytes = (global uchar *)(o + 20);
    for (uint i = 0; i < 6; ++i) bytes[i] = (uchar)(inner->b[i] * 3 + id);
    *(global short *)(bytes + 6) = (short)(inner->s - (short)id);
    *(global half2 *)(bytes + 8) = inner->h * (half)0.5f;
    *(global uint *)(bytes + 12) = (uint)(ushort)inner->s << 16 | (uint)(uchar)(inner->b[id % 6] + inner->b[0]);
    o[21] = ints(i_smin(a, b), i_smax(a, b), (int)i_umin((uint)a, (uint)b), (int)i_umax((uint)a, (uint)b));
}

#ifdef __SPIR__
void probe(global uint4 *out, constant struct Params *p, global const float4 *in, uint id) { run(out, p, in, id); }
#else
int probe_setup(struct Params *p, float4 *in, int count) {
    if (!p) return sizeof(struct Params);
    for (int i = 0; i < 4; ++i) p->m[i] = (float4)(i + 1, i * 0.5f - 1, 2 - i, 0.25f * i);
    p->dir = (float3)(0.6f, -0.48f, 0.64f);
    p->w = 0.75f;
    const int k[5] = {3, -7, 11, 100, -1000};
    for (int i = 0; i < 5; ++i) p->k[i] = k[i];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 6; ++j) p->inner[i].b[j] = (uchar)(i * 50 + j * 31 + 7);
        p->inner[i].s = (short)(i * 12000 - 9000);
        p->inner[i].h = (half2)((half)(i + 0.5f), (half)(-i * 0.25f));
    }
    p->flags = 6;
    for (int i = 0; i < count; ++i) in[i] = (float4)(i * 0.37f - 4, 3 - i * 0.21f, (i % 7) * 0.9f - 2, (i % 5) - 2);
    return CASES;
}
uint probe_cpu(global uint4 *out, constant struct Params *p, global const float4 *in, uint id) { run(out, p, in, id); return FLOAT_CASES; }
#endif