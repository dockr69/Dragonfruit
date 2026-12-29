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
