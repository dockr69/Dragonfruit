/* SIMD-group functions. The width of a SIMD-group is the GPU's, so the bytes of two GPUs differ: each result is held
 * against what the CPU works out for the lanes that the threads report. plugin_test.m includes this. */
struct lanes {
    uint32_t simd, lane, width, simds, group, in_group, at_x, at_y, group_w, group_h, groups_x, groups_y;
    uint32_t sum, low, high, before, product, broadcast, first, swapped, down, filled, quad, quad_third, any, all, ballot;
    uint32_t is_first, odd_sum, ands, xors, halves, three, big;
};
static uint32_t lane_input(uint32_t i) { return (i * 2654435761u) ^ (i * 40503u >> 7); }
static id<MTLBuffer> lane_run(NSString *name, size_t each, MTLSize grid, MTLSize group, NSUInteger *width) {
    NSError *e = nil;
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&e];
    const uint32_t n = (uint32_t)(grid.width * grid.height), w = (uint32_t)grid.width;
    id<MTLBuffer> in = buffer(n * 4, 0), out = buffer(n * each, 0);
    if (!need(p, @"pipeline", e) || problem) return nil;
    for (uint32_t i = 0; i < n; i++)
        ((uint32_t *)in.contents)[i] = lane_input(i);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:out offset:0 atIndex:0];
    [c setBuffer:in offset:0 atIndex:1];
    [c setBytes:&w length:4 atIndex:2];
    [c setThreadgroupMemoryLength:1024 atIndex:0];
    [c dispatchThreads:grid threadsPerThreadgroup:group];
    [c endEncoding];
    run(cb);
    *width = p.threadExecutionWidth;
    return problem ? nil : out;
}
static void lane_check(MTLSize grid, MTLSize group) {
    NSUInteger width = 0;
    const struct lanes *all = [lane_run(@"lanes", sizeof *all, grid, group, &width) contents];
    const uint32_t n = (uint32_t)(grid.width * grid.height);
    keep(&n, 4);
    if (!all || getenv("MALUM_TEST_RUNS_ONLY")) return;
    const uint32_t across = (uint32_t)((grid.width + group.width - 1) / group.width),
                   down = (uint32_t)((grid.height + group.height - 1) / group.height);
    for (uint32_t i = 0; i < n && !problem; i++) {
        const struct lanes *o = all + i;
        const uint32_t px = i % (uint32_t)grid.width, py = i / (uint32_t)grid.width, gx = px / (uint32_t)group.width,
                       gy = py / (uint32_t)group.height;
        const uint32_t gw = (uint32_t)MIN(group.width, grid.width - gx * group.width),
                       gh = (uint32_t)MIN(group.height, grid.height - gy * group.height);
        uint32_t x[64], set = 0, odd = 0, r = 0;
        for (uint32_t k = 0; k < n; k++) /* the threads of its SIMD-group */
            if (all[k].group == o->group && all[k].simd == o->simd && all[k].lane < 32) {
                r += set >> all[k].lane & 1; /* two on one lane */
                set |= 1u << all[k].lane;
                x[all[k].lane] = lane_input(k);
                odd |= (x[all[k].lane] >> 1 & 1) << all[k].lane;
            }
        struct lanes w = *o;
        w.width = (uint32_t)width;
        w.group = gy * across + gx;
        w.in_group = (py - gy * (uint32_t)group.height) * gw + px - gx * (uint32_t)group.width;
        w.at_x = px, w.at_y = py, w.group_w = gw, w.group_h = gh, w.groups_x = across, w.groups_y = down;
        w.sum = w.high = w.before = w.quad = w.any = w.ballot = w.odd_sum = w.xors = w.halves = 0;
        w.product = w.all = 1, w.low = INT32_MAX, w.ands = ~0u;
        uint32_t three[3] = {0}, most = 0;
        for (uint32_t l = 0; l < 32; l++) {
            if (!(set >> l & 1)) continue;
            const uint32_t v = x[l];
            w.sum += v, w.xors ^= v, w.ands &= v | 0xffff, w.halves = (uint16_t)(w.halves + v);
            three[0] += v, three[1] += v >> 1, three[2] += v ^ 5;
            if ((int32_t)v < (int32_t)w.low) w.low = v;
            w.high = MAX(w.high, v >> 12), most = MAX(most, v & 511);
            if (l < o->lane) w.before += v;
            if (l <= o->lane) w.product *= v | 1;
            if (l / 4 == o->lane / 4) w.quad += v;
            w.any |= v % 23 == 0, w.all &= v % 23 != 0;
            w.ballot |= (v >> 2 & 1) << l;
            if (odd >> l & 1) w.odd_sum += v;
        }
        w.three = three[0] ^ three[1] ^ three[2];
        w.big = most == 511 ? 0x3f800000 : 0;
#define LANE(at, field) if ((at) < 32 && set >> (at) & 1) w.field = x[at]
        LANE(1u, broadcast);
        LANE(o->lane ^ 1, swapped);
        LANE(o->lane + 1, down);
        LANE((o->lane & ~3u) + 2, quad_third);
        if (o->lane + 3 < width) {
            LANE(o->lane + 3, filled);
        } else if (set >> (o->lane + 3 - width) & 1)
            w.filled = ~x[o->lane + 3 - width];
        w.first = w.is_first = 0;
        if (odd >> o->lane & 1)
            w.first = x[__builtin_ctz(odd)], w.is_first = o->lane == (uint32_t)__builtin_ctz(odd);
        else
            w.odd_sum = 0;
        r += o->lane >= width || o->simd >= o->simds;
        for (uint32_t k = 0; k < sizeof w / 4 && !problem; k++)
            if (((uint32_t *)&w)[k] != ((const uint32_t *)o)[k])
                problem = [NSString stringWithFormat:@"thread %u, %u of %lu x %lu in %lu x %lu, SIMD-group %u lane %u: "
                                                     @"word %u is %#x, not %#x", px, py, (unsigned long)grid.width,
                                                     (unsigned long)grid.height, (unsigned long)group.width,
                                                     (unsigned long)group.height, o->simd, o->lane, k,
                                                     ((const uint32_t *)o)[k], ((uint32_t *)&w)[k]];
        if (r && !problem) problem = @"SIMD-groups that overlap or are too large";
    }
}
static void simd_lanes(void) {
    lane_check(MTLSizeMake(256, 1, 1), MTLSizeMake(64, 1, 1));
    if (!problem) lane_check(MTLSizeMake(320, 1, 1), MTLSizeMake(160, 1, 1));
    if (!problem) lane_check(MTLSizeMake(300, 1, 1), MTLSizeMake(64, 1, 1)); /* a smaller last group */
    if (!problem) lane_check(MTLSizeMake(40, 15, 1), MTLSizeMake(12, 6, 1)); /* smaller ones at two edges */
}
static void simd_sums(void) {
    const uint32_t gw = 12, gh = 6, w = 40, h = 15;
    NSUInteger width = 0;
    const uint32_t *got = [lane_run(@"group_sums", 4, MTLSizeMake(w, h, 1), MTLSizeMake(gw, gh, 1), &width) contents];
    if (!got) return;
    for (uint32_t i = 0; i < w * h; i++) {
        const uint32_t x0 = i % w / gw * gw, y0 = i / w / gh * gh, x1 = MIN(x0 + gw, w), y1 = MIN(y0 + gh, h);
        uint32_t sum = (i / w - y0) * (x1 - x0) + i % w - x0;
        for (uint32_t y = y0; y < y1; y++)
            for (uint32_t x = x0; x < x1; x++)
                sum += lane_input(y * w + x);
        if (sum != got[i] && !problem && !getenv("MALUM_TEST_RUNS_ONLY"))
            problem = [NSString stringWithFormat:@"thread %u: %#x, not %#x", i, got[i], sum];
    }
    keep(&w, 4);
}
