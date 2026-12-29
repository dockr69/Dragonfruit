/* Entries of argument buffers that the shader chooses at run time. plugin_test.m includes this. */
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
