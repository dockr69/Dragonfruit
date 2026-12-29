/* Indirect command buffers, and argument buffers of kernels. plugin_test.m includes this. */
static id<MTLRenderPipelineState> listed_pipeline(MTLColorWriteMask mask) {
    NSError *e = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"flat_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.colorAttachments[0].writeMask = mask;
    d.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (need(p, @"pipeline", e) && !p.supportIndirectCommandBuffers) problem = @"a pipeline without indirect commands";
    return p;
}
static id<MTLIndirectCommandBuffer> listed(MTLIndirectCommandType types, bool inherit, NSUInteger n) {
    MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
    d.commandTypes = types;
    d.inheritPipelineState = d.inheritBuffers = inherit;
    if (!inherit) d.maxVertexBufferBindCount = d.maxFragmentBufferBindCount = d.maxKernelBufferBindCount = 3;
    id<MTLIndirectCommandBuffer> l = [dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:n options:0];
    if (need(l, @"indirect command buffer", nil) && l.size != n) problem = @"an indirect command buffer of another size";
    return l;
}
static void listed_draws(void) {
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    id<MTLRenderPipelineState> all = listed_pipeline(MTLColorWriteMaskAll), red = listed_pipeline(MTLColorWriteMaskRed);
    id<MTLBuffer> where = buffer(8 * 256, 0), tint = buffer(8 * 256, 0), order = buffer(64, 0), range = buffer(64, 0);
    const MTLIndirectCommandType both = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    id<MTLIndirectCommandBuffer> own = listed(both, false, 8), copy = listed(both, false, 8), bare = listed(both, true, 4);
    if (problem) return;
    for (int i = 0; i < 8; i++) {
        const float s = 1.0f - 0.11f * i, w[4] = {i & 1 ? s : -s, i & 2 ? s : -s, 0.5, 0},
                    c[4] = {0.2f * (i & 3), i & 4 ? 1 : 0.4f, 0.2f * (i % 5), 1};
        memcpy((char *)where.contents + 256 * i, w, 16), memcpy((char *)tint.contents + 256 * i, c, 16);
    }
    memcpy(order.contents, (uint16_t[]){9, 9, 1, 2, 0, 4, 3, 5}, 16);
    memcpy(range.contents, (uint32_t[]){0, 0, 5, 2}, 16);
    for (int i = 0; i < 8; i++) {
        id<MTLIndirectRenderCommand> c = [own indirectRenderCommandAtIndex:i];
        [c setRenderPipelineState:i == 3 ? red : all];
        [c setVertexBuffer:where offset:256 * i atIndex:0];
        [c setFragmentBuffer:tint offset:256 * i atIndex:0];
        if (i & 1)
            [c drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:order
                   indexBufferOffset:i == 5 ? 10 : 4 instanceCount:1 baseVertex:i == 5 ? -3 : 0 baseInstance:0];
        else
            [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    }
    [[own indirectRenderCommandAtIndex:2] reset];
    [[bare indirectRenderCommandAtIndex:1] drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3
                                            instanceCount:1 baseInstance:0];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = t;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b resetCommandsInBuffer:copy withRange:NSMakeRange(0, 8)];
    [b copyIndirectCommandBuffer:own sourceRange:NSMakeRange(6, 2) destination:copy destinationIndex:1];
    [b optimizeIndirectCommandBuffer:copy withRange:NSMakeRange(0, 8)];
    [b endEncoding];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c useResources:(id<MTLResource>[]){where, tint, order} count:3 usage:MTLResourceUsageRead
             stages:MTLRenderStageVertex | MTLRenderStageFragment];
    [c executeCommandsInBuffer:own withRange:NSMakeRange(0, 5)];
    [c executeCommandsInBuffer:own indirectBuffer:range indirectBufferOffset:8];
    [c executeCommandsInBuffer:copy withRange:NSMakeRange(0, 8)];
    [c setRenderPipelineState:all]; /* the encoder's own for the one that inherits */
    [c setVertexBytes:(float[]){0.2f, 0.2f, 0.5f, 0} length:16 atIndex:0];
    [c setFragmentBytes:(float[]){1, 1, 0, 1} length:16 atIndex:0];
    [c executeCommandsInBuffer:bare withRange:NSMakeRange(1, 1)];
    [c endEncoding];
    run(cb);
    if (!problem) keep_texture(t, 0);
}
static id<MTLComputePipelineState> listed_kernel(NSString *name, bool runs_in_list) {
    NSError *e = nil;
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [lib newFunctionWithName:name];
    d.supportIndirectCommandBuffers = runs_in_list;
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&e];
    need(p, @"pipeline", e);
    return p;
}
/* an argument buffer for 'name', where the kernel reads it, with room for all of it */
static id<MTLArgumentEncoder> arguments(NSString *name, NSUInteger index, id<MTLBuffer> *to) {
    id<MTLArgumentEncoder> a = [[lib newFunctionWithName:name] newArgumentEncoderWithBufferIndex:index];
    *to = buffer(1024, 0);
    if (need(a, @"argument encoder", nil)) [a setArgumentBuffer:*to offset:256];
    return a;
}
static void kernel_arguments(void) {
    id<MTLComputePipelineState> p = listed_kernel(@"reach", false);
    id<MTLBuffer> sums = buffer(8192, 3), in = buffer(8192, 5), ab;
    id<MTLTexture> from = checkers(false),
                   to = texture(MTLPixelFormatRGBA8Unorm, 32, 32, false, MTLStorageModeShared);
    id<MTLArgumentEncoder> a = arguments(@"reach", 2, &ab);
    if (problem) return;
    [a setBuffer:sums offset:1024 atIndex:0];
    [a setBuffer:in offset:64 atIndex:1];
    [a setTexture:from atIndex:2];
    [a setTexture:to atIndex:3];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:ab offset:256 atIndex:2];
    [c useResource:sums usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [c useResources:(id<MTLResource>[]){in, from} count:2 usage:MTLResourceUsageRead];
    [c useResource:to usage:MTLResourceUsageWrite];
    for (uint32_t i = 1; i < 3; i++) {
        [c setBytes:&i length:4 atIndex:0];
        [c dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [c memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    [c endEncoding];
    run(cb);
    keep(sums.contents, 8192);
    if (!problem) keep_texture(to, 0);
}
static void filled_draws(void) {
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    id<MTLRenderPipelineState> all = listed_pipeline(MTLColorWriteMaskAll);
    id<MTLComputePipelineState> fill = listed_kernel(@"list_draws", false);
    id<MTLBuffer> where = buffer(8 * 256, 0), tint = buffer(8 * 256, 0), order = buffer(64, 0), ab;
    MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
    d.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    d.inheritPipelineState = YES;
    d.maxVertexBufferBindCount = d.maxFragmentBufferBindCount = 2;
    id<MTLIndirectCommandBuffer> list = [dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:8 options:0];
    id<MTLArgumentEncoder> a = arguments(@"list_draws", 0, &ab);
    if (!need(list, @"indirect command buffer", nil) || problem) return;
    [a setIndirectCommandBuffer:list atIndex:0];
    for (int i = 0; i < 8; i++) {
        const float s = 1.0f - 0.11f * i, w[4] = {i & 1 ? s : -s, i & 2 ? s : -s, 0.5, 0},
                    c[4] = {0.2f * (i & 3), i & 4 ? 1 : 0.4f, 0.2f * (i % 5), 1};
        memcpy((char *)where.contents + 256 * i, w, 16), memcpy((char *)tint.contents + 256 * i, c, 16);
    }
    memcpy(order.contents, (uint16_t[]){9, 9, 1, 2, 0}, 10);
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = t;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b resetCommandsInBuffer:list withRange:NSMakeRange(0, 8)];
    [b endEncoding];
    id<MTLComputeCommandEncoder> k = [cb computeCommandEncoder];
    [k setComputePipelineState:fill];
    [k setBuffer:ab offset:256 atIndex:0];
    [k setBuffer:where offset:0 atIndex:1];
    [k setBuffer:tint offset:0 atIndex:2];
    [k setBuffer:order offset:0 atIndex:3];
    [k useResource:list usage:MTLResourceUsageWrite];
    [k dispatchThreads:MTLSizeMake(7, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [k endEncoding];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:all];
    [c useResources:(id<MTLResource>[]){where, tint, order} count:3 usage:MTLResourceUsageRead
             stages:MTLRenderStageVertex | MTLRenderStageFragment];
    [c executeCommandsInBuffer:list withRange:NSMakeRange(0, 8)];
    [c endEncoding];
    run(cb);
    if (!problem) keep_texture(t, 0);
}
static void filled_dispatches(void) {
    id<MTLComputePipelineState> fill = listed_kernel(@"list_dispatches", false), p = listed_kernel(@"saxpy", true);
    id<MTLBuffer> x = buffer(4096, 0), y = buffer(4096, 0), a = buffer(1024, 0), ab;
    MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
    d.commandTypes = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    d.inheritPipelineState = YES;
    d.maxKernelBufferBindCount = 3;
    id<MTLIndirectCommandBuffer> list = [dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:4 options:0];
    id<MTLArgumentEncoder> e = arguments(@"list_dispatches", 0, &ab);
    if (!need(list, @"indirect command buffer", nil) || problem) return;
    [e setIndirectCommandBuffer:list atIndex:0];
    [list resetWithRange:NSMakeRange(0, 4)];
    for (int i = 0; i < 1024; i++)
        ((float *)x.contents)[i] = i, ((float *)y.contents)[i] = 1000 - i;
    for (int i = 0; i < 4; i++)
        *(float *)((char *)a.contents + 256 * i) = i + 0.5f;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:fill];
    [c setBuffer:ab offset:256 atIndex:0];
    [c setBuffer:y offset:512 atIndex:1];
    [c setBuffer:x offset:0 atIndex:2];
    [c setBuffer:a offset:0 atIndex:3];
    [c useResource:list usage:MTLResourceUsageWrite];
    [c dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [c endEncoding];
    c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c useResources:(id<MTLResource>[]){x, y, a} count:3 usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [c executeCommandsInBuffer:list withRange:NSMakeRange(0, 4)];
    [c endEncoding];
    run(cb);
    keep(y.contents, 4096);
}
static void listed_dispatches(void) {
    id<MTLComputePipelineState> p = listed_kernel(@"saxpy", true);
    id<MTLBuffer> x = buffer(4096, 0), y = buffer(4096, 0), a = buffer(1024, 0);
    id<MTLIndirectCommandBuffer> own =
        listed(MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads, false, 4);
    if (problem) return;
    for (int i = 0; i < 1024; i++)
        ((float *)x.contents)[i] = i, ((float *)y.contents)[i] = 1000 - i;
    for (int i = 0; i < 4; i++) {
        *(float *)((char *)a.contents + 256 * i) = i + 0.5f;
        id<MTLIndirectComputeCommand> c = [own indirectComputeCommandAtIndex:i];
        [c setComputePipelineState:p];
        [c setKernelBuffer:y offset:256 * i atIndex:0];
        [c setKernelBuffer:x offset:512 atIndex:1];
        [c setKernelBuffer:a offset:256 * i atIndex:2];
        if (i & 1)
            [c concurrentDispatchThreads:MTLSizeMake(77, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        else
            [c concurrentDispatchThreadgroups:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [c setBarrier];
    }
    [own resetWithRange:NSMakeRange(2, 1)];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    const float last = 3;
    [c useResources:(id<MTLResource>[]){x, y, a} count:3 usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [c executeCommandsInBuffer:own withRange:NSMakeRange(0, 4)];
    [c memoryBarrierWithScope:MTLBarrierScopeBuffers];
    [c setComputePipelineState:p];
    [c setBuffer:y offset:2048 atIndex:0];
    [c setBuffer:x offset:0 atIndex:1];
    [c setBytes:&last length:4 atIndex:2];
    [c dispatchThreads:MTLSizeMake(100, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    [c endEncoding];
    run(cb);
    keep(y.contents, 4096);
}
/* what the struct Whole of plugin_test.metal holds, for the function 'name' */
static id<MTLBuffer> whole_arguments(NSString *name, id<MTLBuffer> out, id<MTLTexture> t, id<MTLTexture> u) {
    id<MTLBuffer> ab;
    id<MTLArgumentEncoder> a = arguments(name, 3, &ab);
    if (problem) return nil;
    if (a.encodedLength > 768) {
        problem = @"an argument buffer larger than its struct";
        return nil;
    }
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.supportArgumentBuffers = YES;
    id<MTLSamplerState> s[3];
    for (int i = 0; i < 3; i++) {
        d.minFilter = d.magFilter = i ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
        d.sAddressMode = i == 1 ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeMirrorRepeat;
        s[i] = [dev newSamplerStateWithDescriptor:d];
    }
    memcpy([a constantDataAtIndex:0], (float[]){0.5, 0.25, 0.75, 1}, 16);
    *(__fp16 *)[a constantDataAtIndex:1] = 0.75;
    [a setTexture:t atIndex:2];
    [a setSamplerState:s[0] atIndex:3];
    memcpy([a constantDataAtIndex:4], (uint32_t[]){3, 9, 27}, 12);
    [a setSamplerStates:(id<MTLSamplerState>[]){s[1], s[2]} withRange:NSMakeRange(5, 2)];
    [a setBuffer:out offset:256 atIndex:8];
    for (int i = 0; i < 5; i++)
        *(float *)[a constantDataAtIndex:10 + i] = 0.1f * (i + 1);
    for (int i = 0; i < 2; i++) {
        memcpy([a constantDataAtIndex:20 + 2 * i], (float[]){0.01f * i, 0.125, 0.25f * i}, 12);
        [a setTexture:i ? u : t atIndex:21 + 2 * i];
    }
    memcpy([a constantDataAtIndex:30], (float[]){0.1, 0.2, 0.3, 0, 0.3, 0.1, 0.05, 0}, 32);
    return ab;
}
/* colours in floats, to 1/64: GPUs filter in steps of their own */
static void keep_floats(id<MTLBuffer> b, NSUInteger from) {
    for (NSUInteger i = from / 4; !problem && i < b.length / 4; i++) {
        const uint8_t v = (uint8_t)lrintf(fmaxf(fminf(((float *)b.contents)[i], 3.9f), 0) * 64);
        keep(&v, 1);
    }
}
static void whole_kernels(void) {
    id<MTLTexture> t = checkers(false), u = checkers(true);
    id<MTLBuffer> out = buffer(32 * 32 * 16 + 256, 0), ab = whole_arguments(@"whole_kernel", out, t, u);
    id<MTLComputePipelineState> p = listed_kernel(@"whole_kernel", false);
    if (problem) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:ab offset:256 atIndex:3];
    [c useResource:out usage:MTLResourceUsageWrite];
    [c useResources:(id<MTLResource>[]){t, u} count:2 usage:MTLResourceUsageRead];
    [c dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [c endEncoding];
    run(cb);
    keep_floats(out, 256);
}
static void whole_draws(void) {
    NSError *e = nil;
    id<MTLTexture> to = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared), t = checkers(false),
                   u = checkers(true);
    id<MTLBuffer> out = buffer(1024, 0), ab = whole_arguments(@"whole_fragment", out, t, u);
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"whole_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!need(p, @"pipeline", e) || problem) return;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = to;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:p];
    [c setVertexBytes:(float[]){1, 1, 0.5, 0} length:16 atIndex:0];
    [c setFragmentBuffer:ab offset:256 atIndex:3];
    [c useResources:(id<MTLResource>[]){t, u, out} count:3 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [c endEncoding];
    run(cb);
    if (!problem) keep_texture(to, 1);
}
static void described_arguments(void) {
    static const struct {
        MTLDataType type;
        NSUInteger index, length;
    } have[] = {{MTLDataTypeFloat4x3, 7, 0}, {MTLDataTypeFloat3, 0, 0}, {MTLDataTypeUChar, 9, 0},
                {MTLDataTypePointer, 1, 0},  {MTLDataTypeHalf2, 2, 3}};
    NSMutableArray *all = [NSMutableArray array];
    for (int i = 0; i < 5; i++) {
        MTLArgumentDescriptor *d = [MTLArgumentDescriptor argumentDescriptor];
        d.dataType = have[i].type;
        d.index = have[i].index;
        d.arrayLength = have[i].length;
        d.access = have[i].type == MTLDataTypePointer ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
        [all addObject:d];
    }
    [all sortUsingDescriptors:@[[NSSortDescriptor sortDescriptorWithKey:@"index" ascending:YES]]];
    id<MTLArgumentEncoder> a = [dev newArgumentEncoderWithArguments:all];
    id<MTLComputePipelineState> p = listed_kernel(@"described_kernel", false);
    if (!need(a, @"argument encoder", nil) || problem) return;
    id<MTLBuffer> out = buffer(4096, 0), ab = buffer(3 * a.encodedLength, 0);
    [a setArgumentBuffer:ab startOffset:0 arrayElement:2];
    memcpy([a constantDataAtIndex:0], (float[]){1, 2, 3}, 12);
    [a setBuffer:out offset:0 atIndex:1];
    for (int i = 0; i < 3; i++)
        memcpy([a constantDataAtIndex:2 + i], (__fp16[]){1, i + 0.5}, 4);
    for (int i = 0; i < 4; i++)
        memcpy((float *)[a constantDataAtIndex:7] + 4 * i, (float[]){i, 10 * i, 100 * i}, 12);
    *(uint8_t *)[a constantDataAtIndex:9] = 200;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:ab offset:2 * a.encodedLength atIndex:0];
    [c useResource:out usage:MTLResourceUsageWrite];
    [c dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    [c endEncoding];
    run(cb);
    keep(out.contents, 4096);
}
/* copies between passes of one command buffer: each sees what was drawn before it, and nothing later */
static void blits_between_passes(void) {
    id<MTLRenderPipelineState> p = listed_pipeline(MTLColorWriteMaskAll);
    id<MTLTexture> a = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModePrivate),
                   b = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared),
                   c = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    id<MTLBuffer> rows = buffer(96 * 400 + 64, 1), tint = buffer(1024, 0), more = buffer(1024, 9);
    if (problem) return;
    for (int i = 0; i < 4; i++)
        memcpy((char *)more.contents + 256 * i, (float[]){0.2f * i, 1 - 0.3f * i, i & 1, 1}, 16);
    const MTLSize all = {96, 96, 1}, part = {40, 30, 1};
    const MTLOrigin zero = {0, 0, 0};
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int i = 0; i < 4; i++) {
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromBuffer:more sourceOffset:256 * i toBuffer:tint destinationOffset:0 size:16]; /* the pass's colour */
        [e endEncoding];
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = a;
        r.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
        const float s = 0.9f - 0.2f * i;
        [d setRenderPipelineState:p];
        [d setVertexBytes:(float[]){i & 1 ? s : -s, i & 2 ? s : -s, 0.5, 0} length:16 atIndex:0];
        [d setFragmentBuffer:tint offset:0 atIndex:0];
        [d drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [d endEncoding];
        e = [cb blitCommandEncoder];
        if (i == 0) [e copyFromTexture:a toTexture:b];
        if (i == 1)
            [e copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toBuffer:rows
                     destinationOffset:64 destinationBytesPerRow:400 destinationBytesPerImage:0];
        if (i == 2) /* over what has been drawn, and drawn over next */
            [e copyFromBuffer:rows sourceOffset:64 + 4 * 400 sourceBytesPerRow:400 sourceBytesPerImage:0 sourceSize:part
                          toTexture:a destinationSlice:0 destinationLevel:0 destinationOrigin:(MTLOrigin){20, 50, 0}];
        if (i == 3) {
            [e copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:all toTexture:c
                     destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
            [e copyFromTexture:c sourceSlice:0 sourceLevel:0 sourceOrigin:(MTLOrigin){30, 40, 0} sourceSize:part
                         toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:(MTLOrigin){5, 6, 0}];
            [e copyFromBuffer:rows sourceOffset:64 toBuffer:rows destinationOffset:20000 size:4000];
        }
        [e endEncoding];
    }
    run(cb);
    if (problem) return;
    keep_texture(b, 0), keep_texture(c, 0);
    keep(rows.contents, rows.length), keep(tint.contents, 1024);
}
/* events: signalled between passes, waited for by the next command buffer and by the CPU, when the passes have run */
static void signals_between_passes(void) {
    id<MTLRenderPipelineState> p = listed_pipeline(MTLColorWriteMaskAll);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModePrivate);
    id<MTLBuffer> rows = buffer(4 * 96 * 384, 1);
    id<MTLSharedEvent> shared = [dev newSharedEvent];
    id<MTLEvent> own = [dev newEvent];
    if (!need(shared, @"shared event", nil) || !need(own, @"event", nil) || problem) return;
    for (int i = 0; i < 4 && !problem; i++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (i) [cb encodeWaitForEvent:own value:i];
        for (int k = 0; k < 2; k++) {
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
            r.colorAttachments[0].texture = t;
            r.colorAttachments[0].loadAction = i + k ? MTLLoadActionLoad : MTLLoadActionClear;
            r.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
            const float s = 0.9f - 0.1f * (2 * i + k);
            [d setRenderPipelineState:p];
            [d setVertexBytes:(float[]){k ? s : -s, i & 1 ? s : -s, 0.5, 0} length:16 atIndex:0];
            [d setFragmentBytes:(float[]){0.25f * i, k, 0.5f, 1} length:16 atIndex:0];
            [d drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [d endEncoding];
            if (!k) {
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:(MTLOrigin){0, 0, 0}
                               sourceSize:(MTLSize){96, 96, 1} toBuffer:rows destinationOffset:i * 96 * 384
                    destinationBytesPerRow:384 destinationBytesPerImage:0];
                [e endEncoding];
                [cb encodeSignalEvent:shared value:i + 1];
            }
        }
        [cb encodeSignalEvent:own value:i + 1];
        [cb commit];
        for (int ms = 0; shared.signaledValue < (uint64_t)i + 1 && ms < 5000; ms++)
            usleep(1000);
        if (shared.signaledValue != (uint64_t)i + 1) problem = @"an event that is not signalled";
        keep((char *)rows.contents + i * 96 * 384, 96 * 384); /* the copy before the signal has run */
    }
}
/* A pass's constants, copied there by the pass before or the command buffer before. At offset 16 the CPU may have to move
 * them for the GPU, which it must not do before that copy has run. Nothing waits in between. */
static void constants_copied_by_the_gpu(void) {
    id<MTLRenderPipelineState> p = listed_pipeline(MTLColorWriteMaskAll);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    id<MTLBuffer> tint = buffer(1024, 0), more = buffer(4096, 9);
    if (problem) return;
    for (int i = 0; i < 9; i++)
        memcpy((char *)more.contents + 256 * i, (float[]){0.1f * i, 1 - 0.1f * i, i & 1, 1}, 16);
    id<MTLCommandBuffer> cb = nil;
    for (int i = 0; i < 9; i++) {
        if (!cb) cb = [queue commandBuffer];
        if (i) {
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
            r.colorAttachments[0].texture = t;
            r.colorAttachments[0].loadAction = i > 1 ? MTLLoadActionLoad : MTLLoadActionClear;
            r.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
            [d setRenderPipelineState:p];
            [d setVertexBytes:(float[]){-0.9f + 0.2f * i, 0.8f - 0.2f * i, 0.5, 0} length:16 atIndex:0];
            [d setFragmentBuffer:tint offset:16 atIndex:0];
            [d drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [d endEncoding];
        }
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder]; /* the next pass's */
        [e copyFromBuffer:more sourceOffset:256 * i toBuffer:tint destinationOffset:16 size:16];
        [e endEncoding];
        if (i == 8)
            run(cb);
        else if (i % 3 != 1)
            [cb commit], cb = nil;
    }
    if (!problem) keep_texture(t, 0), keep(tint.contents, 1024);
}
static void finish(id<MTLCommandBuffer> committed) {
    [committed waitUntilCompleted];
    if ((committed.status != MTLCommandBufferStatusCompleted || committed.error) && !problem)
        problem = [NSString stringWithFormat:@"command buffer: status %lu, %@", (unsigned long)committed.status, committed.error];
}
/* command buffers of two queues, each waits for the one before on the GPU; then one that waits for the CPU */
static void waits_in_flight(void) {
    id<MTLRenderPipelineState> p = listed_pipeline(MTLColorWriteMaskAll);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    id<MTLBuffer> words = buffer(1024, 3), out = buffer(1024, 0);
    id<MTLCommandQueue> other = [dev newCommandQueue];
    id<MTLSharedEvent> e = [dev newSharedEvent];
    if (!need(other, @"queue", nil) || !need(e, @"event", nil) || problem) return;
    id<MTLCommandBuffer> cb = nil;
    for (int i = 0; i < 12; i++) {
        cb = [i & 1 ? other : queue commandBuffer];
        if (i) [cb encodeWaitForEvent:e value:i];
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = t;
        r.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
        [d setRenderPipelineState:p];
        [d setVertexBytes:(float[]){-0.9f + 0.15f * i, 0.8f - 0.13f * i, 0.5, 0} length:16 atIndex:0];
        [d setFragmentBytes:(float[]){0.08f * i, i & 1, 1 - 0.08f * i, 1} length:16 atIndex:0];
        [d drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [d endEncoding];
        [cb encodeSignalEvent:e value:i + 1];
        [cb commit];
    }
    finish(cb);
    if (problem) return;
    keep_texture(t, 0);
    cb = [queue commandBuffer];
    [cb encodeWaitForEvent:e value:20]; /* nobody has promised that */
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromBuffer:words sourceOffset:0 toBuffer:out destinationOffset:0 size:1024];
    [b endEncoding];
    [cb commit];
    usleep(20000);
    if (cb.status >= MTLCommandBufferStatusCompleted) problem = @"it did not wait for the event";
    memset(words.contents, 7, 1024);
    e.signaledValue = 20;
    finish(cb);
    keep(out.contents, 1024);
}
/* A command buffer waits for a value that one committed later, on another queue, signals; the ones after it draw over it.
 * They are in order. */
static void catches_up(void) {
    id<MTLRenderPipelineState> p = listed_pipeline(MTLColorWriteMaskAll);
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    id<MTLCommandQueue> other = [dev newCommandQueue];
    id<MTLEvent> e = [dev newEvent];
    if (!need(other, @"queue", nil) || !need(e, @"event", nil) || problem) return;
    id<MTLCommandBuffer> cb = nil;
    for (int i = 0; i < 14; i++) {
        cb = [queue commandBuffer];
        if (i == 1) [cb encodeWaitForEvent:e value:1];
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = t;
        r.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
        [d setRenderPipelineState:p];
        [d setVertexBytes:(float[]){0.8f - 0.12f * i, -0.9f + 0.13f * i, 0.5, 0} length:16 atIndex:0];
        [d setFragmentBytes:(float[]){1 - 0.07f * i, i & 1, 0.07f * i, 1} length:16 atIndex:0];
        [d drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [d endEncoding];
        [cb commit];
        if (i == 3) {
            id<MTLCommandBuffer> signals = [other commandBuffer];
            [signals encodeSignalEvent:e value:1];
            [signals commit];
        }
    }
    finish(cb);
    if (!problem) keep_texture(t, 0);
}
/* A kernel makes the arguments that the pass after it draws with, round after round, and the CPU waits for none of it.
 * Between them another kernel writes the buffer that the target lies in. */
static void arguments_from_the_gpu(void) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"placed_vertex"];
    pd.fragmentFunction = [lib newFunctionWithName:@"placed_fragment"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    id<MTLComputePipelineState> make = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"make_arguments"] error:&err],
                                fill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_rows"] error:&err];
    if (!need(p, @"pipeline", err) || !need(make, @"kernel", err) || !need(fill, @"kernel", err)) return;
    id<MTLBuffer> indexed = buffer(20 * 8 + 32, 0), plain = buffer(16 * 8, 0), in = buffer(16, 0), order = buffer(64, 0),
                  rows = buffer(96 * 512, 0);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:96 height:96 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = rows.storageMode;
    id<MTLTexture> t = [rows newTextureWithDescriptor:td offset:0 bytesPerRow:512];
    if (!need(t, @"texture of a buffer", nil) || problem) return;
    memcpy(in.contents, (uint32_t[]){1, 2, 0, 3}, 16);
    for (int i = 0; i < 32; i++)
        ((uint16_t *)order.contents)[i] = (uint16_t)(i % 12);
    id<MTLCommandBuffer> cb = nil;
    for (uint32_t round = 0; round < 5; round++) {
        if (!cb) cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
        [c setComputePipelineState:make];
        [c setBuffer:indexed offset:32 atIndex:0];
        [c setBuffer:plain offset:0 atIndex:1];
        [c setBuffer:in offset:0 atIndex:2];
        [c setBytes:&round length:4 atIndex:3];
        [c dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        if (round == 0 || round == 3) { /* over what the rounds before have drawn, half of it */
            const uint32_t value = 0xff000040u + round;
            [c setComputePipelineState:fill];
            [c setBuffer:rows offset:round ? 48 * 512 : 0 atIndex:0];
            [c setBytes:&value length:4 atIndex:1];
            [c dispatchThreads:MTLSizeMake((round ? 48 : 96) * 128, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        [c endEncoding];
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = t;
        r.colorAttachments[0].loadAction = MTLLoadActionLoad;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
        [d setRenderPipelineState:p];
        for (int i = 0; i < 8; i++) {
            [d setVertexBytes:(float[]){-0.95f + 0.2f * i, -0.9f + 0.3f * round, 0, 0} length:16 atIndex:0];
            [d drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:order
                   indexBufferOffset:6 * (i & 1) indirectBuffer:indexed indirectBufferOffset:32 + 20 * i];
            [d setVertexBytes:(float[]){0.8f - 0.25f * i, 0.6f - 0.2f * round, 0, 0} length:16 atIndex:0];
            [d drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:plain indirectBufferOffset:16 * i];
        }
        [d endEncoding];
        if (round == 4)
            run(cb);
        else if (round & 1)
            [cb commit], cb = nil;
    }
    if (problem) return;
    keep(rows.contents, rows.length), keep(indexed.contents, indexed.length), keep(plain.contents, plain.length);
}
/* Arguments that other command buffers write while the encoder that draws with them is open. What the first draw of
 * the encoder sees is the GPU's affair, so only the later ones are kept. */
static void arguments_meanwhile(void) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"placed_vertex"];
    pd.fragmentFunction = [lib newFunctionWithName:@"placed_fragment"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!need(p, @"pipeline", err)) return;
    id<MTLBuffer> none = buffer(32, 0), some = buffer(32, 0), order = buffer(64, 0);
    id<MTLTexture> first = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared),
                   second = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    if (problem) return;
    memset(none.contents, 0, 32),     memcpy(some.contents, (uint32_t[]){3, 1, 0, 0, 0}, 20);
    for (int i = 0; i < 32; i++)
        ((uint16_t *)order.contents)[i] = (uint16_t)(i % 12);
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = first;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer], other = [queue commandBuffer];
    id<MTLRenderCommandEncoder> d = [cb renderCommandEncoderWithDescriptor:r];
    [d setRenderPipelineState:p];
    [d setScissorRect:(MTLScissorRect){0, 0, 8, 96}];
    for (int i = 0; i < 6; i++) {
        if (i == 2) { /* before it in the queue */
            id<MTLBlitCommandEncoder> b = [other blitCommandEncoder];
            [b copyFromBuffer:some sourceOffset:0 toBuffer:none destinationOffset:0 size:20];
            [b endEncoding];
            [other commit];
            [d setScissorRect:(MTLScissorRect){8, 0, 88, 96}];
        }
        [d setVertexBytes:(float[]){-0.6f + 0.25f * i, -0.5f + 0.2f * i, 0, 0} length:16 atIndex:0];
        [d drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:order
               indexBufferOffset:0 indirectBuffer:none indirectBufferOffset:0];
    }
    [d endEncoding];
    run(cb);
    uint32_t seen[96 * 96] = {0};
    [first getBytes:seen bytesPerRow:384 fromRegion:MTLRegionMake2D(0, 0, 96, 96) mipmapLevel:0];
    for (int i = 0; i < 96 * 96; i++)
        if (i % 96 < 8) seen[i] = 0;
    [second replaceRegion:MTLRegionMake2D(0, 0, 96, 96) mipmapLevel:0 withBytes:seen bytesPerRow:384];
    if (!problem) keep_texture(second, 0);
}
/* The address of a buffer that a command buffer in flight writes, and a texture over it: what it wrote is there afterwards */
static void address_in_flight(void) {
    id<MTLBuffer> from = buffer(96 * 512, 5), to = buffer(96 * 512, 0);
    id<MTLTexture> out = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:96 height:96 mipmapped:NO];
    td.storageMode = to.storageMode;
    if (problem) return;
    for (int i = 0; i < 3 && !problem; i++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromBuffer:from sourceOffset:512 * i toBuffer:to destinationOffset:512 * 30 * i size:512 * 30];
        [e endEncoding];
        [cb commit];
        const char *seen = to.contents;
        id<MTLTexture> over = [to newTextureWithDescriptor:td offset:0 bytesPerRow:512];
        id<MTLCommandBuffer> next = [queue commandBuffer];
        e = [next blitCommandEncoder];
        [e copyFromTexture:over sourceSlice:0 sourceLevel:0 sourceOrigin:(MTLOrigin){0, 0, 0} sourceSize:(MTLSize){96, 96, 1}
                 toTexture:out destinationSlice:0 destinationLevel:0 destinationOrigin:(MTLOrigin){0, 0, 0}];
        [e endEncoding];
        [next commit];
        finish(cb);
        keep(seen, 96 * 512);
        finish(next);
        keep_texture(out, 0);
        memset(from.contents, 40 + i, from.length); /* nothing reads it now */
    }
}
static void packed_pairs(void) {
    NSError *e = nil;
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"pack_pairs"]
                                                                       error:&e];
    id<MTLBuffer> packed = buffer(256 * 16, 0), steps = buffer(256 * 32, 0), in = buffer(256 * 4, 0);
    if (!need(p, @"pipeline", e) || problem) return;
    static const uint32_t ends[] = {0, 0xffffffff, 0x7fff8000, 0x80017fff};
    for (uint32_t i = 0; i < 256; i++)
        ((uint32_t *)in.contents)[i] = i < 4 ? ends[i] : i * 0x9e3779b9u;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:packed offset:0 atIndex:0];
    [c setBuffer:steps offset:0 atIndex:1];
    [c setBuffer:in offset:0 atIndex:2];
    [c dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [c endEncoding];
    run(cb);
    keep(packed.contents, 256 * 16);
    keep(steps.contents, 256 * 32);
}
/* Eight textures, each of its own size and colour, and four of them again in structs with a tint */
static void choose_textures(id<MTLArgumentEncoder> a, __strong id<MTLTexture> *t) {
    for (int k = 0; k < 8; k++) {
        const NSUInteger side = k & 1 ? 32 : 16;
        t[k] = texture(MTLPixelFormatRGBA8Unorm, side, side, true, MTLStorageModeShared);
        if (problem) return;
        for (NSUInteger level = 0; level < t[k].mipmapLevelCount; level++) {
            const NSUInteger w = side >> level;
            uint32_t px[32 * 32];
            for (NSUInteger i = 0; i < w * w; i++)
                px[i] = 0xff000000u | (uint32_t)(k * 31 + level * 17) | (uint32_t)(i % w * 7) << 8 |
                        (uint32_t)(i / w * 5 + k * 9) << 16;
            [t[k] replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:level withBytes:px bytesPerRow:4 * w];
        }
        [a setTexture:t[k] atIndex:k];
    }
    for (int k = 0; k < 4; k++) { /* a struct has two ids */
        const float tint[4] = {0.25f * k, 1 - 0.2f * k, 0.5f, 0.3f};
        memcpy([a constantDataAtIndex:8 + 2 * k], tint, sizeof(tint));
        [a setTexture:t[7 - k] atIndex:9 + 2 * k];
    }
}
/* the plug-in has to say why it cannot run 'name' (the Mac can) */
static void refused(NSString *name, NSString *why) {
    if ([[(id)dev vendorName] hasPrefix:@"Apple"]) return;
    NSError *e = nil;
    id p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&e];
    if (!problem && (p || ![e.localizedDescription containsString:why]))
        problem = [NSString stringWithFormat:@"%@ is not refused with '%@': %@", name, why, e.localizedDescription];
}
static void chosen_kernels(void) {
    id<MTLComputePipelineState> p = listed_kernel(@"chosen_kernel", false);
    id<MTLBuffer> out = buffer(32 * 32 * 16, 0), ab;
    id<MTLArgumentEncoder> a = arguments(@"chosen_kernel", 0, &ab);
    id<MTLTexture> t[8];
    if (problem) return;
    choose_textures(a, t);
    if (problem) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:ab offset:256 atIndex:0];
    [c useResources:(id<MTLResource>[]){t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]} count:8
              usage:MTLResourceUsageRead];
    [c setBuffer:out offset:0 atIndex:1];
    [c setBytes:(uint32_t[]){1} length:4 atIndex:2];
    [c dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [c endEncoding];
    run(cb);
    keep(out.contents, out.length);
    refused(@"chosen_too_many", @"there are not that many free texture slots of 16");
    refused(@"chosen_write", @"writing a texture chosen at run time is not supported");
    refused(@"chosen_buffer", @"only a texture or a sampler can be chosen at run time");
    if (problem || [[(id)dev vendorName] hasPrefix:@"Apple"]) return;
    p = listed_kernel(@"chosen_past", false);
    if (problem) return;
    cb = [queue commandBuffer];
    c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:ab offset:256 atIndex:0];
    [c useResources:(id<MTLResource>[]){t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]} count:8
              usage:MTLResourceUsageRead];
    [c setBuffer:out offset:0 atIndex:1];
    [c dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [c endEncoding];
    run(cb);
    for (int i = 0; i < 64 * 4 && !problem && !getenv("MALUM_TEST_RUNS_ONLY"); i++) /* the fake draws nothing */
        if (((float *)out.contents)[i] != 0) problem = @"past the end is not the last entry";
}
static void chosen_draws(void) {
    NSError *e = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"chosen_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    id<MTLTexture> target = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared), t[8];
    id<MTLBuffer> ab;
    if (!need(p, @"pipeline", e)) return;
    id<MTLArgumentEncoder> a = arguments(@"chosen_fragment", 0, &ab);
    if (problem) return;
    choose_textures(a, t);
    if (problem) return;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = target;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:p];
    [c useResources:(id<MTLResource>[]){t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]} count:8
              usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [c setVertexBytes:(float[]){-0.9f, -0.9f, 0.5, 0} length:16 atIndex:0];
    [c setFragmentBuffer:ab offset:256 atIndex:0];
    [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [c endEncoding];
    run(cb);
    if (!problem) keep_texture(target, 0);
}
/* four ways to sample, two textures and a depth texture, in an argument buffer for 'name' */
static void choose_samplers(id<MTLArgumentEncoder> a, __strong id<MTLTexture> *t, __strong id<MTLSamplerState> *how,
                            id<MTLCommandBuffer> cb) {
    for (int k = 0; k < 4; k++) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.minFilter = d.magFilter = k & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.sAddressMode = d.tAddressMode = k & 2 ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
        d.compareFunction = k < 2 ? MTLCompareFunctionLess : MTLCompareFunctionGreater;
        d.supportArgumentBuffers = YES;
        how[k] = [dev newSamplerStateWithDescriptor:d]; /* the argument buffer does not keep it */
        [a setSamplerState:how[k] atIndex:k];
    }
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:8 height:8 mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    t[0] = checkers(false);
    t[1] = texture(MTLPixelFormatRGBA8Unorm, 8, 8, false, MTLStorageModeShared);
    t[2] = [dev newTextureWithDescriptor:dd];
    id<MTLBuffer> depths = buffer(8 * 8 * 4, 0);
    if (!need(t[2], @"depth texture", nil) || problem) return;
    uint32_t px[64];
    for (int i = 0; i < 64; i++)
        px[i] = 0xff000000u | (uint32_t)i * 4 | (uint32_t)(i % 3) * 100 << 8,
        ((float *)depths.contents)[i] = i % 5 / 4.0f;
    [t[1] replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:px bytesPerRow:32];
    [a setTexture:t[0] atIndex:4];
    [a setTexture:t[1] atIndex:5];
    [a setTexture:t[2] atIndex:6];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromBuffer:depths sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256 sourceSize:MTLSizeMake(8, 8, 1)
            toTexture:t[2] destinationSlice:0 destinationLevel:0 destinationOrigin:(MTLOrigin){0, 0, 0}];
    [b endEncoding];
}
static void chosen_samplers(void) {
    id<MTLComputePipelineState> p = listed_kernel(@"ways_kernel", false);
    NSError *e = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"slanted_vertex"];
    d.fragmentFunction = [lib newFunctionWithName:@"ways_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> draw = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!need(draw, @"pipeline", e) || problem) return;
    id<MTLTexture> target = texture(MTLPixelFormatRGBA8Unorm, 96, 96, false, MTLStorageModeShared), t[3], u[3];
    id<MTLSamplerState> how[4], also[4];
    id<MTLBuffer> out = buffer(32 * 32 * 4, 0), ab, fab;
    id<MTLArgumentEncoder> a = arguments(@"ways_kernel", 0, &ab), f = arguments(@"ways_fragment", 0, &fab);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (problem) return;
    choose_samplers(a, t, how, cb);
    if (!problem) choose_samplers(f, u, also, cb);
    if (problem) return;
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setBuffer:ab offset:256 atIndex:0];
    [c useResources:(id<MTLResource>[]){t[0], t[1], t[2]} count:3 usage:MTLResourceUsageRead];
    [c setBuffer:out offset:0 atIndex:1];
    [c dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [c endEncoding];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = target;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> v = [cb renderCommandEncoderWithDescriptor:r];
    [v setRenderPipelineState:draw];
    [v useResources:(id<MTLResource>[]){u[0], u[1], u[2]} count:3 usage:MTLResourceUsageRead
             stages:MTLRenderStageFragment];
    [v setVertexBytes:(float[]){-0.9f, -0.9f, 0.5, 0} length:16 atIndex:0];
    [v setFragmentBuffer:fab offset:256 atIndex:0];
    [v drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [v endEncoding];
    run(cb);
    keep(out.contents, out.length);
    if (!problem) keep_texture(target, 0);
}
