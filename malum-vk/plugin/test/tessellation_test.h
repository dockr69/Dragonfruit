/* Metal's tessellation: post-tessellation vertex functions, drawPatches. plugin_test.m includes this.
 *
 * The patches bulge and their colours bend (plugin_test.metal), so the picture follows the tessellator's vertices.
 * Which diagonal a tessellator takes inside, and where exactly its edges cross a pixel, is each GPU's own matter:
 * the pictures are compared as averages over blocks of 16 x 16 pixels (1/255 is one pixel that one GPU covers and
 * the other does not), and may be 'apart' of those by 2: between an M4 Max and Lavapipe 1 was the most seen. */
enum { PATCH_SIDE = 256, PATCH_BLOCK = 16 };
struct factors_triangle {
    __fp16 edge[3], inside;
};
struct factors_quad {
    __fp16 edge[4], inside[2];
};
struct patch_point {
    float pos[2];
    uint8_t col[4];
};
struct patch_case {
    NSString *function;
    MTLTessellationPartitionMode partition;
    MTLTessellationFactorStepFunction step;
    NSUInteger max;                /* 0: the default */
    float scale;                   /* 0: not scaled */
    NSUInteger start, count;       /* patches */
    MTLCullMode cull;              /* with both windings, front clockwise */
    MTLWinding winding;
    NSUInteger factors_at;         /* byte offset of the factors */
    NSUInteger samples;            /* 0: one */
    bool from_kernel;              /* a kernel writes the factors, earlier in the same command buffer */
};
static void keep_blocks(id<MTLTexture> t) {
    static uint8_t px[PATCH_SIDE * PATCH_SIDE][4];
    [t getBytes:px bytesPerRow:PATCH_SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, PATCH_SIDE, PATCH_SIDE) mipmapLevel:0];
    for (unsigned y = 0; y < PATCH_SIDE; y += PATCH_BLOCK)
        for (unsigned x = 0; x < PATCH_SIDE; x += PATCH_BLOCK) {
            unsigned sum[4] = {0};
            for (unsigned j = 0; j < PATCH_BLOCK; j++)
                for (unsigned i = 0; i < PATCH_BLOCK; i++)
                    for (unsigned c = 0; c < 4; c++)
                        sum[c] += px[(y + j) * PATCH_SIDE + x + i][c];
            for (unsigned c = 0; c < 4; c++)
                keep(&(uint8_t){(uint8_t)((sum[c] + PATCH_BLOCK * PATCH_BLOCK / 2) / (PATCH_BLOCK * PATCH_BLOCK))}, 1);
        }
}
static MTLRenderPipelineDescriptor *patch_descriptor(NSString *function) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:function];
    d.fragmentFunction = [lib newFunctionWithName:@"tessellated_colour"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (![function isEqualToString:@"buffered_triangle"]) {
        MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
        v.attributes[0].format = MTLVertexFormatFloat2;
        v.attributes[1].format = MTLVertexFormatUChar4Normalized;
        v.attributes[1].offset = 8;
        v.layouts[0].stride = sizeof(struct patch_point);
        v.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        d.vertexDescriptor = v;
    }
    d.tessellationPartitionMode = MTLTessellationPartitionModeInteger; /* Metal's default is pow2 */
    return d;
}
/* Four patches in the four quarters of the target. A quad's points go round; a triangle's too. */
static void patch_points(id<MTLBuffer> points, unsigned corners) {
    struct patch_point *p = points.contents;
    static const float quad[4][2] = {{-0.38f, -0.38f}, {0.38f, -0.38f}, {0.38f, 0.38f}, {-0.38f, 0.38f}};
    static const float triangle[3][2] = {{-0.4f, -0.36f}, {0.42f, -0.34f}, {0.02f, 0.4f}};
    for (unsigned k = 0; k < 4; k++)
        for (unsigned i = 0; i < corners; i++) {
            const float *at = corners == 4 ? quad[i] : triangle[i];
            p[k * corners + i] = (struct patch_point){
                {at[0] + (k & 1 ? 0.5f : -0.5f), at[1] + (k & 2 ? -0.5f : 0.5f)},
                {(uint8_t)(i == 0 ? 255 : 40), (uint8_t)(i == 1 ? 255 : 40 * k), (uint8_t)(i == 2 ? 255 : 90), 255}};
        }
}
/* a 4 x 4 net over the target, its inner points pushed about */
static void bezier_points(id<MTLBuffer> points) {
    struct patch_point *p = points.contents;
    for (unsigned j = 0; j < 4; j++)
        for (unsigned i = 0; i < 4; i++)
            p[4 * j + i] = (struct patch_point){
                {-0.8f + 0.53f * i + (j == 1 || j == 2 ? 0.19f : 0), -0.8f + 0.53f * j + (i == 1 ? 0.35f : i == 2 ? -0.3f : 0)},
                {(uint8_t)(80 * i), (uint8_t)(80 * j), (uint8_t)((i ^ j) * 70), 255}};
}
/* writes 'count' half floats, from 'from', to 'to' */
static void factors_by_kernel(id<MTLCommandBuffer> cb, id<MTLBuffer> to, NSUInteger at, const void *from,
                              NSUInteger count) {
    NSError *e = nil;
    id<MTLComputePipelineState> p =
        [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"patch_factors"] error:&e];
    if (!need(p, @"factor kernel", e)) return;
    float wide[48];
    for (NSUInteger i = 0; i < count; i++)
        wide[i] = ((const __fp16 *)from)[i];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:to offset:at atIndex:0];
    [c setBytes:wide length:count * 4 atIndex:1];
    [c dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [c endEncoding];
}
static void draw_patches(const struct patch_case *k, const void *factors, size_t factor_bytes) {
    NSError *e = nil;
    const bool quad = [k->function isEqualToString:@"bulging_quad"];
    const bool buffered = [k->function isEqualToString:@"buffered_triangle"];
    const bool bezier = [k->function isEqualToString:@"bezier_quad"];
    const unsigned corners = bezier ? 16 : quad ? 4 : 3;
    MTLRenderPipelineDescriptor *d = patch_descriptor(k->function);
    d.tessellationPartitionMode = k->partition;
    d.tessellationFactorStepFunction = k->step;
    d.tessellationOutputWindingOrder = k->winding;
    if (k->max) d.maxTessellationFactor = k->max;
    d.tessellationFactorScaleEnabled = k->scale != 0;
    d.rasterSampleCount = k->samples ? k->samples : 1;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!need(p, @"patch pipeline", e)) return;
    id<MTLBuffer> points = buffer(16 * sizeof(struct patch_point), 0), f = buffer(k->factors_at + factor_bytes, 0);
    id<MTLTexture> target = texture(MTLPixelFormatRGBA8Unorm, PATCH_SIDE, PATCH_SIDE, false, MTLStorageModeShared);
    if (problem) return;
    if (bezier) bezier_points(points);
    else patch_points(points, corners);
    if (buffered) {
        float *c = points.contents;
        struct patch_point from[12];
        patch_points(points, 3);
        memcpy(from, points.contents, sizeof(from));
        for (unsigned i = 0; i < 12; i++)
            memcpy(c + 2 * i, from[i].pos, 8);
    }
    if (!k->from_kernel) memcpy((uint8_t *)f.contents + k->factors_at, factors, factor_bytes);
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = target;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (k->samples) {
        MTLTextureDescriptor *m = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:PATCH_SIDE
                                                                                    height:PATCH_SIDE
                                                                                 mipmapped:NO];
        m.textureType = MTLTextureType2DMultisample;
        m.sampleCount = k->samples;
        m.storageMode = MTLStorageModePrivate;
        m.usage = MTLTextureUsageRenderTarget;
        r.colorAttachments[0].texture = [dev newTextureWithDescriptor:m];
        if (!need(r.colorAttachments[0].texture, @"multisample texture", nil)) return;
        r.colorAttachments[0].resolveTexture = target;
        r.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (k->from_kernel) factors_by_kernel(cb, f, k->factors_at, factors, factor_bytes / 2);
    if (problem) return;
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:p];
    [c setVertexBuffer:points offset:0 atIndex:buffered ? 1 : 0];
    [c setFrontFacingWinding:MTLWindingClockwise];
    [c setCullMode:k->cull];
    [c setTessellationFactorBuffer:f offset:k->factors_at instanceStride:0];
    if (k->scale != 0) [c setTessellationFactorScale:k->scale];
    [c drawPatches:buffered ? 0 : corners patchStart:k->start patchCount:k->count patchIndexBuffer:nil
        patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    [c endEncoding];
    run(cb);
    if (!problem) keep_blocks(target);
}
static void triangle_factors(const struct patch_case *k, const float set[4][4]) {
    struct factors_triangle f[4];
    for (unsigned i = 0; i < 4; i++)
        f[i] = (struct factors_triangle){{set[i][0], set[i][1], set[i][2]}, set[i][3]};
    draw_patches(k, f, sizeof(f));
}
static void quad_factors(const struct patch_case *k, const float set[4][6]) {
    struct factors_quad f[4];
    for (unsigned i = 0; i < 4; i++)
        f[i] = (struct factors_quad){{set[i][0], set[i][1], set[i][2], set[i][3]}, {set[i][4], set[i][5]}};
    draw_patches(k, f, sizeof(f));
}
/* edges and insides that differ: a factor at the wrong side of the patch shows */
static const float whole_triangles[4][4] = {{4, 4, 4, 4}, {1, 3, 6, 4}, {7, 2, 1, 5}, {2.3f, 4.6f, 3.2f, 3.5f}};
static const float whole_quads[4][6] = {{4, 4, 4, 4, 4, 4}, {1, 3, 5, 7, 2, 6}, {8, 2, 3, 1, 6, 2},
                                        {2.3f, 4.6f, 3.2f, 1.4f, 3.5f, 4.2f}};
static void tessellated_triangles(void) {
    struct patch_case k = {.function = @"bulging_triangle", .partition = MTLTessellationPartitionModeInteger,
                           .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4};
    triangle_factors(&k, whole_triangles);
    k.step = MTLTessellationFactorStepFunctionConstant; /* the first record for all */
    triangle_factors(&k, whole_triangles);
    k.function = @"buffered_triangle";
    k.step = MTLTessellationFactorStepFunctionPerPatch;
    triangle_factors(&k, whole_triangles);
}
static void tessellated_quads(void) {
    struct patch_case k = {.function = @"bulging_quad", .partition = MTLTessellationPartitionModeInteger,
                           .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4};
    quad_factors(&k, whole_quads);
    k.step = MTLTessellationFactorStepFunctionConstant;
    quad_factors(&k, whole_quads);
}
static void tessellated_fractions(void) {
    static const float triangles[4][4] = {{2.5f, 2.5f, 2.5f, 2.5f}, {3.4f, 5.7f, 1.2f, 4.5f},
                                          {6.6f, 2.2f, 4.4f, 3.1f}, {1, 1, 1, 1}};
    static const float quads[4][6] = {{2.5f, 2.5f, 2.5f, 2.5f, 2.5f, 2.5f}, {3.4f, 5.7f, 1.2f, 4.5f, 2.6f, 5.3f},
                                      {6.6f, 2.2f, 4.4f, 3.1f, 4.7f, 1.8f}, {1, 1, 1, 1, 1, 1}};
    for (int odd = 0; odd < 2; odd++) {
        struct patch_case k = {.function = @"bulging_triangle",
                               .partition = odd ? MTLTessellationPartitionModeFractionalOdd
                                                : MTLTessellationPartitionModeFractionalEven,
                               .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4};
        triangle_factors(&k, triangles);
        k.function = @"bulging_quad";
        quad_factors(&k, quads);
    }
}
/* The largest factor, what is past it, the factor's scale, and factors that drop their patch. */
static void tessellated_limits(void) {
    static const float large[4][4] = {{40, 40, 40, 40}, {0, 4, 4, 4}, {4, -1, 4, 4}, {3, 3, 3, 0.5f}};
    static const float quads[4][6] = {{40, 40, 40, 40, 40, 40}, {4, 4, 4, 0, 4, 4}, {4, 4, 4, 4, -2, 4},
                                      {(float)NAN, 4, 4, 4, 4, 4}};
    static const MTLTessellationPartitionMode modes[] = {MTLTessellationPartitionModeInteger,
                                                         MTLTessellationPartitionModeFractionalOdd,
                                                         MTLTessellationPartitionModeFractionalEven};
    for (unsigned m = 0; m < 3; m++)
        /* Metal takes an odd limit with integer partitioning only */
        /* small ones: a segment more or less moves a short side's outline the most */
        for (NSUInteger max = m ? 4 : 3; max <= 4; max++) {
            struct patch_case k = {.function = @"bulging_triangle", .partition = modes[m], .max = max,
                                   .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4};
            triangle_factors(&k, large);
            k.function = @"bulging_quad";
            quad_factors(&k, quads);
        }
    struct patch_case k = {.function = @"bulging_triangle", .partition = MTLTessellationPartitionModeInteger,
                           .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4, .scale = 1.75f};
    triangle_factors(&k, whole_triangles);
    k.scale = 0.3f, k.function = @"bulging_quad";
    quad_factors(&k, whole_quads);
}
/* Metal's default partitioning: a factor is rounded up to a power of two, after the scale. */
static void tessellated_powers(void) {
    static const float triangles[4][4] = {{1, 1.5f, 3, 1.5f}, {3, 5, 17, 3}, {5, 5, 5, 17}, {1.01f, 2.01f, 4.01f, 9}};
    static const float quads[4][6] = {{1, 1.5f, 3, 5, 1.5f, 3}, {17, 5, 3, 1.5f, 5, 1},
                                      {3, 3, 3, 3, 17, 1.5f}, {5, 9, 1, 2.5f, 3, 5}};
    static const float dropped[4][4] = {{0, 3, 3, 3}, {3, -1.5f, 3, 3}, {3, 3, (float)NAN, 3}, {3, 3, 3, 3}};
    static const float inside[4][4] = {{3, 3, 3, 0}, {3, 3, 3, -2}, {3, 3, 3, (float)NAN}, {5, 5, 5, 5}};
    static const float quad_dropped[4][6] = {{3, 3, 3, 0, 3, 3}, {3, 3, -5, 3, 3, 3},
                                             {(float)NAN, 3, 3, 3, 3, 3}, {3, 3, 3, 3, 0, (float)NAN}};
    static const NSUInteger limits[] = {0, 2, 8, 64};
    for (unsigned m = 0; m < 4; m++) {
        struct patch_case k = {.function = @"bulging_triangle", .partition = MTLTessellationPartitionModePow2,
                               .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4, .max = limits[m]};
        triangle_factors(&k, triangles);
        k.function = @"bulging_quad";
        quad_factors(&k, quads);
    }
    struct patch_case k = {.function = @"bulging_triangle", .partition = MTLTessellationPartitionModePow2,
                           .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4};
    triangle_factors(&k, dropped);
    triangle_factors(&k, inside);
    k.function = @"bulging_quad";
    quad_factors(&k, quad_dropped);
    k.scale = 1.75f; /* 3 becomes 5.25 and then 8, not 4 and then 7 */
    quad_factors(&k, quads);
    k.scale = 0.6f, k.function = @"bulging_triangle";
    triangle_factors(&k, triangles);
}
static const float one_bezier[4][6] = {{7, 5, 6, 4, 5, 6}};
static void tessellated_more(void) {
    struct patch_case k = {.function = @"bezier_quad", .partition = MTLTessellationPartitionModeInteger,
                           .step = MTLTessellationFactorStepFunctionPerPatch, .count = 1};
    quad_factors(&k, one_bezier);
    k.function = @"bulging_quad", k.count = 4, k.from_kernel = true;
    quad_factors(&k, whole_quads);
    k.function = @"bulging_triangle", k.factors_at = 40;
    triangle_factors(&k, whole_triangles);
    k.from_kernel = false, k.factors_at = 0, k.samples = 4;
    triangle_factors(&k, whole_triangles);
    k.function = @"bulging_quad";
    quad_factors(&k, whole_quads);
}
/* Which of the function's arguments a patch pipeline's reflection names, and where */
static void tessellation_reflection(void) {
    for (NSString *function in @[ @"bulging_triangle", @"buffered_triangle", @"bezier_quad" ]) {
        NSError *e = nil;
        MTLRenderPipelineReflection *r = nil;
        id p = [dev newRenderPipelineStateWithDescriptor:patch_descriptor(function)
                                                 options:MTLPipelineOptionBindingInfo
                                              reflection:&r
                                                   error:&e];
        if (!need(p, @"pipeline", e) || !need(r, @"reflection", nil)) return;
        NSMutableArray *lines = [NSMutableArray array];
        for (id<MTLBinding> b in r.vertexBindings)
            [lines addObject:[NSString stringWithFormat:@"%ld:%lu:%d", (long)b.type, (unsigned long)b.index, b.used]];
        NSString *all = [[lines sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" "];
        printf("     %s: %s: %s\n", dev.name.UTF8String, function.UTF8String, all.UTF8String);
        keep(all.UTF8String, strlen(all.UTF8String));
    }
}
/* patchStart, the factor buffer's offset, and which way the triangles go round */
static void tessellated_order(void) {
    struct patch_case k = {.function = @"bulging_triangle", .partition = MTLTessellationPartitionModeInteger,
                           .step = MTLTessellationFactorStepFunctionPerPatch, .start = 1, .count = 2,
                           .factors_at = 24};
    triangle_factors(&k, whole_triangles);
    k.function = @"bulging_quad", k.start = 2;
    quad_factors(&k, whole_quads);
    k.function = @"buffered_triangle", k.start = 1;
    triangle_factors(&k, whole_triangles);
    for (int w = 0; w < 4; w++) {
        struct patch_case c = {.function = w & 2 ? @"bulging_quad" : @"bulging_triangle",
                               .partition = MTLTessellationPartitionModeInteger,
                               .step = MTLTessellationFactorStepFunctionPerPatch, .count = 4,
                               .cull = MTLCullModeBack,
                               .winding = w & 1 ? MTLWindingCounterClockwise : MTLWindingClockwise};
        if (w & 2) quad_factors(&c, whole_quads);
        else triangle_factors(&c, whole_triangles);
    }
}
/* What the plug-in cannot do, it says; the Mac can. */
static void patch_refused(MTLRenderPipelineDescriptor *d, NSString *why) {
    NSError *e = nil;
    id p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!problem && (p || ![e.localizedDescription containsString:why]))
        problem = [NSString stringWithFormat:@"not refused with '%@': %@", why, e.localizedDescription];
}
/* A draw the plug-in cannot do fails its command buffer, saying why; the draw is never recorded. */
struct refused_draw {
    NSString *why;
    MTLTessellationFactorStepFunction step;
    NSUInteger points, start, count, instances, base, length, at; /* 0 points: 3, 0 count: 1, ... */
    bool no_factors, indexed, indirect, patch_indices, in_heap;
};
static void draw_refused(struct refused_draw k) {
    NSError *e = nil;
    MTLRenderPipelineDescriptor *d = patch_descriptor(@"bulging_triangle");
    d.tessellationFactorStepFunction = k.step;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    id<MTLBuffer> v = buffer(16 * sizeof(struct patch_point), 0), f = buffer(k.length ? k.length : 64, 0),
                  other = buffer(64, 0);
    id<MTLTexture> target = texture(MTLPixelFormatRGBA8Unorm, 32, 32, false, MTLStorageModeShared);
    id<MTLHeap> heap = nil;
    if (k.in_heap) { /* more memory than the buffer's follows it */
        MTLHeapDescriptor *h = [MTLHeapDescriptor new];
        h.size = 1 << 16;
        h.storageMode = MTLStorageModeShared;
        heap = [dev newHeapWithDescriptor:h];
        f = [heap newBufferWithLength:k.length options:MTLResourceStorageModeShared];
        if (!need(f, @"buffer in a heap", nil)) return;
    }
    if (!need(p, @"pipeline", e) || problem) return;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = target;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    const NSUInteger points = k.points ? k.points : 3, count = k.count ? k.count : 1,
                     instances = k.instances ? k.instances : 1;
    [c setRenderPipelineState:p];
    [c setVertexBuffer:v offset:0 atIndex:0];
    if (!k.no_factors) [c setTessellationFactorBuffer:f offset:k.at instanceStride:0];
    if (k.indexed)
        [c drawIndexedPatches:points patchStart:0 patchCount:count patchIndexBuffer:nil patchIndexBufferOffset:0
            controlPointIndexBuffer:other controlPointIndexBufferOffset:0 instanceCount:instances baseInstance:0];
    else if (k.indirect)
        [c drawPatches:points patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:other indirectBufferOffset:0];
    else
        [c drawPatches:points patchStart:k.start patchCount:count patchIndexBuffer:k.patch_indices ? other : nil
            patchIndexBufferOffset:0 instanceCount:instances baseInstance:k.base];
    [c endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (!problem && (cb.status != MTLCommandBufferStatusError || ![cb.error.description containsString:k.why]))
        problem = [NSString stringWithFormat:@"the draw is not refused with '%@': %@", k.why, cb.error];
}
/* The factor buffer must hold a record for every patch of the draw; a triangle's has 8 bytes. */
static void factor_bounds(void) {
    const MTLTessellationFactorStepFunction each = MTLTessellationFactorStepFunctionPerPatch;
    NSString *why = @"tessellation factor buffer";
    draw_refused((struct refused_draw){why, each, .count = 5, .length = 32});
    draw_refused((struct refused_draw){why, each, .count = 4, .length = 32, .at = 8});
    draw_refused((struct refused_draw){why, each, .count = 4, .length = 32, .start = 1});
    draw_refused((struct refused_draw){why, each, .count = 4, .length = 31});
    draw_refused((struct refused_draw){why, MTLTessellationFactorStepFunctionConstant, .length = 32, .at = 28});
    draw_refused((struct refused_draw){why, each, .length = 32, .at = 32});
    draw_refused((struct refused_draw){why, each, .length = 32, .at = 4096});
    draw_refused((struct refused_draw){why, each, .count = 5, .length = 32, .in_heap = true});
    draw_refused((struct refused_draw){why, each, .length = 32, .at = 2});
    draw_refused((struct refused_draw){why, each, .length = 32, .at = (NSUInteger)1 << 32});
    draw_refused((struct refused_draw){why, each, .length = 32, .at = NSUIntegerMax - 3});
    /* too large for the draw's 32 bits, and for 64 when multiplied with a record's size */
    why = @"too many patches";
    draw_refused((struct refused_draw){why, each, .start = 0xffffffffu, .count = 0xffffffffu});
    draw_refused((struct refused_draw){why, each, .count = NSUIntegerMax / 4});
    draw_refused((struct refused_draw){why, each, .start = NSUIntegerMax, .count = 2});
}
static void tessellation_refused(void) {
    if ([[(id)dev vendorName] hasPrefix:@"Apple"]) {
        keep("r", 1);
        return;
    }
    MTLRenderPipelineDescriptor *d = patch_descriptor(@"bulging_triangle");
    d.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
    d.maxTessellationFactor = 5;
    patch_refused(d, @"must be even");
    d = patch_descriptor(@"bulging_triangle");
    d.tessellationPartitionMode = MTLTessellationPartitionModePow2; /* the default */
    d.maxTessellationFactor = 12; /* the Mac's GPU asserts this, too */
    patch_refused(d, @"power of two");
    d = patch_descriptor(@"bulging_triangle");
    d.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt32;
    patch_refused(d, @"indexed control points");
    d = patch_descriptor(@"bulging_triangle");
    d.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerInstance;
    patch_refused(d, @"factor step function");
    d = patch_descriptor(@"bulging_triangle");
    d.vertexDescriptor.layouts[0].stepFunction = MTLVertexStepFunctionPerPatch;
    patch_refused(d, @"per-patch");
    d = patch_descriptor(@"tinted_triangle");
    d.vertexDescriptor.attributes[2].format = MTLVertexFormatFloat4;
    d.vertexDescriptor.attributes[2].bufferIndex = 2;
    d.vertexDescriptor.layouts[2].stride = 16;
    d.vertexDescriptor.layouts[2].stepFunction = MTLVertexStepFunctionPerPatch;
    patch_refused(d, @"per-patch");
    patch_refused(patch_descriptor(@"instanced_triangle"), @"instance_id");
    const MTLTessellationFactorStepFunction once = MTLTessellationFactorStepFunctionConstant;
    draw_refused((struct refused_draw){@"instance", once, .instances = 2});
    draw_refused((struct refused_draw){@"base instance", once, .base = 1});
    draw_refused((struct refused_draw){@"control points", once, .points = 4});
    draw_refused((struct refused_draw){@"factor buffer", once, .no_factors = true});
    draw_refused((struct refused_draw){@"drawIndexedPatches", once, .indexed = true});
    draw_refused((struct refused_draw){@"indirect drawPatches", once, .indirect = true});
    draw_refused((struct refused_draw){@"patch index buffer", once, .patch_indices = true});
    factor_bounds();
    keep("r", 1);
}
