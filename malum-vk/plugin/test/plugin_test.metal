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
/* SIMD-group functions: what each thread gets, which plugin_test.m works out again from the lanes it reports */
struct Lanes {
    uint simd, lane, width, simds, group, in_group, at_x, at_y, group_w, group_h, groups_x, groups_y;
    uint sum, low, high, before, product, broadcast, first, swapped, down, filled, quad, quad_third, any, all, ballot;
    uint is_first, odd_sum, ands, xors, halves, three, big;
};
kernel void lanes(device Lanes *out [[buffer(0)]], const device uint *in [[buffer(1)]], constant uint &width [[buffer(2)]],
                  uint2 p [[thread_position_in_grid]], uint2 g [[threadgroup_position_in_grid]],
                  uint2 gn [[threadgroups_per_grid]], uint2 size [[threads_per_threadgroup]],
                  uint i [[thread_index_in_threadgroup]], uint lane [[thread_index_in_simdgroup]],
                  uint simd [[simdgroup_index_in_threadgroup]], uint n [[threads_per_simdgroup]],
                  uint simds [[simdgroups_per_threadgroup]]) {
    const uint at = p.y * width + p.x, x = in[at];
    Lanes r = {simd, lane, n, simds, g.y * gn.x + g.x, i, p.x, p.y, size.x, size.y, gn.x, gn.y};
    r.sum = simd_sum(x);
    r.low = as_type<uint>(simd_min(as_type<int>(x)));
    r.high = uint(simd_max(float(x >> 12)));
    r.before = simd_prefix_exclusive_sum(x);
    r.product = simd_prefix_inclusive_product(x | 1);
    r.broadcast = simd_broadcast(x, ushort(1));
    r.swapped = simd_shuffle(x, ushort(lane ^ 1));
    r.down = simd_shuffle_down(x, ushort(1));
    r.filled = simd_shuffle_and_fill_down(x, ~x, ushort(3));
    r.quad = quad_sum(x);
    r.quad_third = quad_broadcast(x, ushort(2));
    r.any = simd_any(x % 23 == 0);
    r.all = simd_all(x % 23 != 0);
    r.ballot = uint(ulong(simd_vote::vote_t(simd_ballot(x & 4))));
    r.ands = simd_and(x | 0xffff);
    r.xors = simd_xor(x);
    r.halves = simd_sum(ushort(x));
    const uint3 three = simd_sum(uint3(x, x >> 1, x ^ 5));
    r.three = three.x ^ three.y ^ three.z;
    r.big = as_type<uint>(simd_max(half(x & 511)) == half(511) ? 1.0f : 0.0f);
    if (x & 2) {
        r.first = simd_broadcast_first(x);
        r.is_first = simd_is_first();
        r.odd_sum = simd_sum(x);
    }
    out[at] = r;
}
/* the sum of a threadgroup: by SIMD-groups first, then across the barrier */
kernel void group_sums(device uint *out [[buffer(0)]], const device uint *in [[buffer(1)]], constant uint &width [[buffer(2)]],
                       threadgroup uint *part [[threadgroup(0)]], uint2 p [[thread_position_in_grid]],
                       uint i [[thread_index_in_threadgroup]], uint simd [[simdgroup_index_in_threadgroup]],
                       uint simds [[simdgroups_per_threadgroup]]) {
    const uint mine = simd_sum(in[p.y * width + p.x]);
    if (simd_is_first()) part[simd] = mine;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint all = 0;
    for (uint k = 0; k < simds; k++)
        all += part[k];
    out[p.y * width + p.x] = all + i;
}
/* what a kernel reaches through an argument buffer */
struct Reached {
    device uint *sums [[id(0)]];
    const device uint *in [[id(1)]];
    texture2d<float> from [[id(2)]];
    texture2d<float, access::write> to [[id(3)]];
};
kernel void reach(constant Reached &r [[buffer(2)]], constant uint &add [[buffer(0)]],
                  uint2 p [[thread_position_in_grid]]) {
    const uint i = p.y * 32 + p.x;
    r.sums[i] += r.in[i] + add;
    r.to.write(r.from.read(p * 2).bgra, p);
}
/* lists of commands that a kernel fills */
struct Listed {
    command_buffer list [[id(0)]];
};
kernel void list_draws(constant Listed &l [[buffer(0)]], constant float4 *where [[buffer(1)]],
                       const device float4 *tint [[buffer(2)]], constant ushort *order [[buffer(3)]],
                       uint i [[thread_position_in_grid]]) {
    render_command c(l.list, i);
    c.set_vertex_buffer(where + 16 * i, 0);
    c.set_fragment_buffer(tint + 16 * i, 0);
    if (i % 4 == 1)
        c.draw_indexed_primitives(primitive_type::triangle, 3, order + 2, 1, 0, 0);
    else
        c.draw_primitives(primitive_type::triangle, 0, 3, 1, 0);
    if (i % 4 == 2) {
        c.reset();
        if (i > 4) {
            c.set_vertex_buffer(where, 0);
            c.set_fragment_buffer(tint + 16 * i, 0);
            c.draw_primitives(primitive_type::triangle, 0, 3, 1, 0);
        }
    }
}
kernel void list_dispatches(constant Listed &l [[buffer(0)]], device float *y [[buffer(1)]],
                            const device float *x [[buffer(2)]], constant float *a [[buffer(3)]],
                            uint i [[thread_position_in_grid]]) {
    compute_command c(l.list, i);
    c.set_kernel_buffer(y + 64 * i, 0);
    c.set_kernel_buffer(x + 128, 1);
    c.set_kernel_buffer(a + 64 * i, 2);
    c.set_barrier();
    if (i & 1)
        c.concurrent_dispatch_threads(uint3(70 + i, 1, 1), uint3(16, 1, 1));
    else
        c.concurrent_dispatch_threadgroups(uint3(3, 1, 1), uint3(32, 1, 1));
}
kernel void read_depth(device float *y [[buffer(0)]], depth2d<float> t [[texture(0)]],
                       uint2 p [[thread_position_in_grid]]) {
    y[p.y * 64 + p.x] = t.read(p);
}
/* an argument buffer with everything in it: constants of all sizes, samplers, arrays, a struct in a struct */
struct Inner {
    float3 shift [[id(0)]];
    texture2d<float> from [[id(1)]];
};
struct Whole {
    float4 tint [[id(0)]];
    half scale [[id(1)]];
    texture2d<float> from [[id(2)]];
    sampler how [[id(3)]];
    uint3 steps [[id(4)]];
    array<sampler, 2> more [[id(5)]];
    device float4 *out [[id(8)]];
    array<float, 5> weights [[id(10)]];
    array<Inner, 2> inner [[id(20)]];
    float2x3 turn [[id(30)]];
};
static float4 whole(constant Whole &w, float2 uv, uint i) {
    float4 c = w.from.sample(w.how, uv, level(0)) * w.tint * float(w.scale);
    c += w.inner[1].from.sample(w.more[1], uv * 1.7f, level(0)) * w.weights[i % 5];
    c += w.inner[0].from.sample(w.more[0], uv * 2.3f, level(0)) * w.weights[4];
    c.rgb += w.inner[i & 1].shift + w.turn * uv + float3(w.steps) / 64;
    return c;
}
kernel void whole_kernel(constant Whole &w [[buffer(3)]], uint2 p [[thread_position_in_grid]]) {
    const uint i = p.y * 32 + p.x;
    w.out[i] = whole(w, (float2(p) + 0.5f) / 32, i);
}
fragment float4 whole_fragment(float4 p [[position]], constant Whole &w [[buffer(3)]]) {
    return whole(w, p.xy / 96, uint(p.x)) * 0.25f;
}
/* the layout of an encoder made from descriptors */
struct Described {
    float3 a [[id(0)]];
    device float4 *out [[id(1)]];
    array<half2, 3> b [[id(2)]];
    float4x3 c [[id(7)]];
    uchar d [[id(9)]];
};
kernel void described_kernel(constant Described &w [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    w.out[i] = float4(w.a * i + w.c[i & 3], w.b[i % 3].y + w.d);
}

/* the arguments of indirect draws, as MoltenVK makes them on the GPU */
struct Counts { uint count, instances, start, base, instance; };
kernel void make_arguments(device Counts *indexed [[buffer(0)]], device uint4 *plain [[buffer(1)]],
                           const device uint *in [[buffer(2)]], constant uint &round [[buffer(3)]],
                           uint i [[thread_position_in_grid]]) {
    indexed[i] = Counts{in[i % 4] * 3, 1 + (i & 1), i % 2 * 3, i, round + i};
    plain[i] = uint4(3, i % 3, i * 3, round);
}
struct Placed { float4 at [[position]]; float4 tint; };
vertex Placed placed_vertex(uint v [[vertex_id]], uint n [[instance_id]], uint first [[base_instance]],
                            constant float4 &where [[buffer(0)]]) {
    const float2 corner = float2(v % 3 == 1, v % 3 == 2) * 0.3f;
    return {float4(where.xy + corner + float2(0.13f * (v / 3), 0.21f * n), 0.5f, 1),
            float4(0.1f * (n - first) + 0.2f, 0.08f * (first % 12), 0.1f * (v % 9), 1)};
}
fragment float4 placed_fragment(Placed in [[stage_in]]) {
    return in.tint;
}
kernel void fill_rows(device uint *to [[buffer(0)]], constant uint &value [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    to[i] = value + i % 7 * 0x100;
}

/* two values of 16 bits in a word, both ways; what is unpacked is counted in steps of its format */
kernel void pack_pairs(device uint4 *packed [[buffer(0)]], device int4 *steps [[buffer(1)]],
                       const device uint *in [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    const uint v = in[i];
    const float2 f = float2(as_type<short2>(v)) / 20000;
    packed[i] = uint4(pack_float_to_unorm2x16(f), pack_float_to_snorm2x16(f), pack_half_to_unorm2x16(half2(f)),
                      pack_half_to_snorm2x16(half2(f)));
    steps[2 * i] = int4(int2(rint(unpack_unorm2x16_to_float(v) * 65535)), int2(rint(unpack_snorm2x16_to_float(v) * 32767)));
    /* a half has 11 bits, and each GPU rounds to them in its own way */
    steps[2 * i + 1] = int4(int2(abs(float2(unpack_unorm2x16_to_half(v)) - unpack_unorm2x16_to_float(v)) < 1.0 / 2047),
                            int2(abs(float2(unpack_snorm2x16_to_half(v)) - unpack_snorm2x16_to_float(v)) < 1.0 / 2047));
}

/* entries of an argument buffer chosen at run time */
struct Picture {
    float4 tint [[id(0)]];
    texture2d<float> from [[id(1)]];
};
struct Chosen {
    array<texture2d<float>, 8> one [[id(0)]];
    array<Picture, 4> pictures [[id(8)]];
};
static float4 chosen(constant Chosen &c, uint i, float2 uv) {
    constexpr sampler s(filter::linear, address::repeat);
    float4 r = c.one[i % 8].sample(s, uv, level(0));
    r += c.one[(i + 3) % 8].read(uint2(uv * 15.0f));
    r += c.pictures[i % 4].from.sample(s, uv, level(0)) * c.pictures[i % 4].tint;
    r.a += float(c.one[i % 8].get_width() + c.one[i % 8].get_num_mip_levels()) / 64;
    return r;
}
/* bytes: the GPUs round floats each in their own way */
kernel void chosen_kernel(constant Chosen &c [[buffer(0)]], device uchar4 *out [[buffer(1)]],
                          constant uint &shift [[buffer(2)]], uint2 p [[thread_position_in_grid]]) {
    float4 r = chosen(c, p.x / 4 + p.y + shift, (float2(p) + 0.5f) / 32);
    float4 all = 0;
    for (uint k = 0; k < 8; k++) /* Apple's compiler leaves this a loop */
        all += c.one[k].read(uint2(p.x % 16, p.y % 16)) * float(k + 1);
    out[p.y * 32 + p.x] = uchar4(saturate(r * 0.25f + all / 64) * 255 + 0.5f);
}
/* the implicit level of detail, with a choice that is one for each 2 x 2 pixels */
fragment float4 chosen_fragment(float4 p [[position]], constant Chosen &c [[buffer(0)]]) {
    constexpr sampler s(filter::linear, mip_filter::linear, address::repeat);
    const uint i = uint(p.x) / 12 + uint(p.y) / 24;
    return c.one[i % 8].sample(s, p.xy / 40) * 0.6f + chosen(c, i, p.xy / 96) * 0.1f;
}
/* an index past the end: Metal does not say what that reads; the plug-in reads the last entry */
kernel void chosen_past(constant Chosen &c [[buffer(0)]], device float4 *out [[buffer(1)]],
                        uint i [[thread_position_in_grid]]) {
    out[i] = c.one[i + 8].read(uint2(0)) - c.one[7].read(uint2(0));
}
/* what is refused */
struct Sixteen {
    array<texture2d<float>, 16> all [[id(0)]];
};
kernel void chosen_too_many(constant Sixteen &c [[buffer(0)]], texture2d<float> also [[texture(0)]],
                            device float4 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    out[i] = c.all[i % 16].read(uint2(0)) + also.read(uint2(0));
}
struct Written {
    array<texture2d<float, access::write>, 2> to [[id(0)]];
};
kernel void chosen_write(constant Written &c [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    c.to[i % 2].write(float4(1), uint2(0));
}

/* samplers chosen at run time, alone and with a chosen texture, comparing too */
struct Ways {
    array<sampler, 4> how [[id(0)]];
    array<texture2d<float>, 2> from [[id(4)]];
    depth2d<float> deep [[id(6)]];
};
static float4 ways(constant Ways &w, uint i, float2 uv) {
    float4 r = w.from[0].sample(w.how[i % 4], uv, level(0));
    r += w.from[(i / 4) % 2].sample(w.how[(i + 1) % 4], uv * 1.3f, level(0));
    r.a = w.deep.sample_compare(w.how[i % 4], uv, 0.5f);
    return r * 0.5f;
}
kernel void ways_kernel(constant Ways &w [[buffer(0)]], device uchar4 *out [[buffer(1)]],
                        uint2 p [[thread_position_in_grid]]) {
    out[p.y * 32 + p.x] = uchar4(saturate(ways(w, p.x / 8 + p.y / 8, (float2(p) - 4) / 24)) * 255 + 0.5f);
}
fragment float4 ways_fragment(float4 p [[position]], constant Ways &w [[buffer(0)]]) {
    return ways(w, uint(p.x) / 12 + uint(p.y) / 12, p.xy / 40 - 0.3f);
}
struct Spread {
    array<device uint *, 2> to [[id(0)]];
};
kernel void chosen_buffer(constant Spread &c [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    c.to[i % 2][i] = i;
}

/* --- tessellation (tessellation_test.h) --- */
struct PatchPoint {
    float2 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
struct Tessellated {
    float4 pos [[position]];
    float4 col;
};
/* Bulges away from the patch's middle, and colours that no straight line follows: where the tessellator puts its
 * vertices shows in the outline and in the values inside. */
[[patch(triangle, 3)]] vertex Tessellated bulging_triangle(patch_control_point<PatchPoint> p [[stage_in]],
                                                           float3 b [[position_in_patch]], uint patch [[patch_id]]) {
    const float2 middle = (p[0].pos + p[1].pos + p[2].pos) / 3;
    const float2 at = p[0].pos * b.x + p[1].pos * b.y + p[2].pos * b.z;
    const float bulge = b.x * b.y + b.y * b.z + b.z * b.x;
    Tessellated o;
    o.pos = float4(middle + (at - middle) * (1 + bulge), 0.5, 1);
    o.col = float4(0.5 * (p[0].col.rgb * b.x + p[1].col.rgb * b.y + p[2].col.rgb * b.z) +
                       0.5 * float3(b.x * b.x, b.y * b.y, float(patch) / 8), 1);
    return o;
}
/* control points in the order: (u, v) = (0, 0), (1, 0), (1, 1), (0, 1). The sides bulge by different amounts. */
[[patch(quad, 4)]] vertex Tessellated bulging_quad(patch_control_point<PatchPoint> p [[stage_in]],
                                                   float2 t [[position_in_patch]], uint patch [[patch_id]]) {
    float2 at = 0;
    float4 col = 0;
    for (uint i = 0; i < p.size(); i++) {
        const float w = (i == 1 || i == 2 ? t.x : 1 - t.x) * (i >= 2 ? t.y : 1 - t.y);
        at += p[i].pos * w;
        col += p[i].col * w;
    }
    const float2 out = float2(t.x - 0.5, t.y - 0.5);
    Tessellated o;
    at.x += out.x * (p[1].pos.x - p[0].pos.x) * (out.x > 0 ? 0.8 : 0.4) * t.y * (1 - t.y);
    at.y += out.y * (p[3].pos.y - p[0].pos.y) * (out.y > 0 ? 0.6 : 0.2) * t.x * (1 - t.x);
    o.pos = float4(at, 0.5, 1);
    o.col = float4(0.5 * col.rgb + 0.5 * float3(t.x * t.x, t.y * t.y, float(patch) / 8), 1);
    return o;
}
/* without control points: the corners come from a buffer */
[[patch(triangle)]] vertex Tessellated buffered_triangle(float3 b [[position_in_patch]], uint patch [[patch_id]],
                                                         const device float2 *corner [[buffer(1)]]) {
    const float2 at = corner[3 * patch] * b.x + corner[3 * patch + 1] * b.y + corner[3 * patch + 2] * b.z;
    Tessellated o;
    o.pos = float4(at, 0.5, 1);
    o.col = float4(b.x * b.x, b.y * b.y, float(patch) / 8, 1);
    return o;
}
fragment float4 tessellated_colour(Tessellated in [[stage_in]]) {
    return in.col;
}
/* refused: per-patch data, and the instance */
struct PatchTint {
    patch_control_point<PatchPoint> p;
    float4 tint [[attribute(2)]];
};
[[patch(triangle, 3)]] vertex Tessellated tinted_triangle(PatchTint in [[stage_in]], float3 b [[position_in_patch]]) {
    Tessellated o;
    o.pos = float4(in.p[0].pos * b.x + in.p[1].pos * b.y + in.p[2].pos * b.z, 0.5, 1);
    o.col = in.tint;
    return o;
}
[[patch(triangle, 3)]] vertex Tessellated instanced_triangle(patch_control_point<PatchPoint> p [[stage_in]],
                                                             float3 b [[position_in_patch]],
                                                             uint instance [[instance_id]]) {
    Tessellated o;
    o.pos = float4(p[0].pos * b.x + p[1].pos * b.y + p[2].pos * b.z + float(instance), 0.5, 1);
    o.col = p[0].col;
    return o;
}
/* sixteen control points: a bicubic patch */
[[patch(quad, 16)]] vertex Tessellated bezier_quad(patch_control_point<PatchPoint> p [[stage_in]],
                                                   float2 t [[position_in_patch]]) {
    const float4 u = float4((1 - t.x) * (1 - t.x) * (1 - t.x), 3 * t.x * (1 - t.x) * (1 - t.x),
                            3 * t.x * t.x * (1 - t.x), t.x * t.x * t.x),
                 v = float4((1 - t.y) * (1 - t.y) * (1 - t.y), 3 * t.y * (1 - t.y) * (1 - t.y),
                            3 * t.y * t.y * (1 - t.y), t.y * t.y * t.y);
    float2 at = 0;
    float4 col = 0;
    for (uint i = 0; i < p.size(); i++) {
        at += p[i].pos * u[i % 4] * v[i / 4];
        col += p[i].col * u[i % 4] * v[i / 4];
    }
    Tessellated o;
    o.pos = float4(at, 0.5, 1);
    o.col = col;
    return o;
}
kernel void patch_factors(device half *to [[buffer(0)]], constant float *from [[buffer(1)]],
                          uint i [[thread_position_in_grid]]) {
    to[i] = half(from[i]);
}
