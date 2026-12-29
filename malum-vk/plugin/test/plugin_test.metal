#include <metal_stdlib>
using namespace metal;

kernel void saxpy(device float *y [[buffer(0)]], const device float *x [[buffer(1)]], constant float &a [[buffer(2)]],
                  uint i [[thread_position_in_grid]]) {
    y[i] = a * x[i] + y[i];
}
/* two shifts that Apple's compiler joins to llvm.fshl or llvm.fshr */
kernel void turn(device uint *y [[buffer(0)]], const device uint *x [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    const uint n = i & 31, a = x[i], b = x[i ^ 1];
    const ushort h = ushort(a);
    y[4 * i] = (a << 7) | (a >> 25);
    y[4 * i + 1] = rotate(a, n);
    y[4 * i + 2] = (a << 13) | (b >> 19);
    y[4 * i + 3] = ushort((h << 5) | (h >> 11));
}
/* every pixel of every image of every level, one after the other */
kernel void unpack(device int4 *y [[buffer(0)]], constant float &scale [[buffer(1)]], constant uint4 &at [[buffer(2)]],
                   texture2d_array<float> t [[texture(0)]], uint3 p [[thread_position_in_grid]]) {
    y[at.x + (p.z * at.z + p.y) * at.y + p.x] = int4(round(t.read(p.xy, p.z, at.w) * scale));
}
kernel void unpack_3d(device int4 *y [[buffer(0)]], constant float &scale [[buffer(1)]], constant uint4 &at [[buffer(2)]],
                      texture3d<float> t [[texture(0)]], uint3 p [[thread_position_in_grid]]) {
    y[at.x + (p.z * at.z + p.y) * at.y + p.x] = int4(round(t.read(p, at.w) * scale));
}
kernel void paint(texture2d<float, access::write> out [[texture(0)]], texture2d<float> in [[texture(1)]],
                  uint2 p [[thread_position_in_grid]]) {
    out.write(in.read(p).bgra * 0.5 + float4(float2(p) / 64, 0, 0.5), p);
}
struct Vertex {
    float4 position [[attribute(0)]];
    float2 uv [[attribute(1)]];
};
struct Out {
    float4 position [[position]];
    float2 uv;
};
vertex Out quad_vertex(Vertex v [[stage_in]], constant float4 &move [[buffer(1)]]) {
    return {v.position * float4(move.xy, 1, 1) + float4(move.zw, 0, 0), v.uv};
}
fragment float4 quad_fragment(Out in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                              constant float4 &tint [[buffer(0)]]) {
    return t.sample(s, in.uv) * tint;
}

/* a triangle without upright or level edges but one, mirrored and at the depth that 'where' says */
vertex float4 slanted_vertex(uint i [[vertex_id]], constant float4 &where [[buffer(0)]]) {
    const float2 p[3] = {{-0.9, -0.8}, {0.7, -0.55}, {-0.15, 0.93}};
    return float4(p[i] * where.xy, where.z, 1);
}
/* one triangle per layer, each further right and deeper */
struct Layered {
    float4 position [[position]];
    uint layer [[render_target_array_index]];
};
vertex Layered layered_vertex(uint i [[vertex_id]], uint k [[instance_id]]) {
    const float2 p[3] = {{-0.9, -0.8}, {0.7, -0.55}, {-0.15, 0.93}};
    return {float4(p[i] + float2(0.1 * k, 0), 0.2 + 0.2 * k, 1), k};
}
fragment float4 flat_fragment(constant float4 &tint [[buffer(0)]]) {
    return tint;
}
struct Eight {
    float4 a [[color(0)]];
    float4 b [[color(1)]];
    float c [[color(2)]];
    float2 d [[color(3)]];
    uint e [[color(4)]];
    float4 f [[color(5)]];
    float4 g [[color(6)]];
    uint4 h [[color(7)]];
};
fragment Eight eight_fragment(float4 at [[position]]) {
    const uint x = uint(at.x), y = uint(at.y);
    return {float4(x & 1, y & 1, 1, 0), float4(0, 1, x & 1, 1), at.x * 3 + at.y, float2(at.x, -at.y), x * 1000 + y,
            float4(y & 1, 0, 1, 1), float4(0.2, 0.4, 0, 0.2), uint4(x, y, 7, 255)};
}
/* reads what is in two of them and swaps the channels */
fragment Eight eight_again(float4 at [[position]], float4 b [[color(1)]], float4 g [[color(6)]]) {
    return {float4(1), b.brga, 1, float2(1), 1, float4(1), g.bgra, uint4(1)};
}
