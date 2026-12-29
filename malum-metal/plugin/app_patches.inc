/* Tessellation in applications' render encoders: the factors, and drawPatches (the Vulkan back end, mvk_tess.c).
 * Part of MalumV3DMetal.m, which is compiled as a whole. Indexed and indirect patches, patch index buffers and
 * instances are refused. */
@implementation MalumV3DAppRenderEncoder (Patches)
/* instanceStride: only for step functions per instance, which pipelines refuse */
- (void)setTessellationFactorBuffer:(id)buf offset:(NSUInteger)off instanceStride:(NSUInteger)stride {
    (void)stride;
#ifdef MALUM_GPU_VULKAN
    memset(&_st.factors, 0, sizeof(_st.factors));
    if (!buf || !malum_is_cls(buf, "MalumV3DBuffer")) return;
    MalumV3DBuffer *b = (MalumV3DBuffer *)buf;
    rv_cb_use(_cb, buf);
    [self rvKeep:buf];
    uint32_t bh = 0;
    mf_gpu_va bva = 0;
    if (!rv_buf_gpu(b, &bh, &bva) || off > 0xffffffffu) {
        [self rvFail:"the tessellation factor buffer has no GPU memory there"];
        return;
    }
    rv_mirror_note(&_mir, b);
    _st.factors.handle = bh;
    _st.factors.owned_bo = rv_owned_buffer(b);
    _st.factors.alias = b->_iosurface ? IOSurfaceGetID(b->_iosurface) : 0;
    _st.factors.va = bva;
    _st.factors.offset = (uint32_t)off;
    _st.factors.size = off < b->_length ? (uint32_t)(b->_length - off) : 0;
#else
    (void)buf, (void)off;
#endif
}
- (void)setTessellationFactorScale:(float)scale {
#ifdef MALUM_GPU_VULKAN
    _st.factor_scale = scale;
#else
    (void)scale;
#endif
}
- (void)drawPatches:(NSUInteger)points
               patchStart:(NSUInteger)start
               patchCount:(NSUInteger)count
         patchIndexBuffer:(id)indices
   patchIndexBufferOffset:(NSUInteger)indicesAt
            instanceCount:(NSUInteger)instances
             baseInstance:(NSUInteger)base {
    (void)indicesAt;
#ifdef MALUM_GPU_VULKAN
    if (!count || !instances) return;
    if (indices) {
        [self rvFail:"drawPatches with a patch index buffer is not supported"];
    } else if (instances != 1 || base) {
        [self rvFail:"drawPatches of more than one instance, or from a base instance, is not supported"];
    } else if (points > 32 || start > 0xffffffffu || count > 0xffffffffu) {
        [self rvFail:"drawPatches: more than 32 control points, or too many patches"];
    } else {
        struct mfrp_draw dr;
        memset(&dr, 0, sizeof(dr));
        dr.primitive = 3; /* MTLPrimitiveTypeTriangle: the variant made ahead */
        dr.patches = 1;
        dr.patch_points = (uint8_t)points;
        dr.vertex_start = (uint32_t)start;
        dr.vertex_count = (uint32_t)count;
        dr.instance_count = 1;
        [self rvDraw:&dr];
    }
#else
    (void)points, (void)start, (void)count, (void)indices, (void)instances, (void)base;
    [self rvFail:"tessellation is not supported on V3D"];
#endif
}
- (void)drawPatches:(NSUInteger)points
         patchIndexBuffer:(id)indices
   patchIndexBufferOffset:(NSUInteger)indicesAt
           indirectBuffer:(id)arguments
     indirectBufferOffset:(NSUInteger)argumentsAt {
    (void)points, (void)indices, (void)indicesAt, (void)arguments, (void)argumentsAt;
    [self rvFail:"indirect drawPatches is not supported"];
}
- (void)drawIndexedPatches:(NSUInteger)points
                       patchStart:(NSUInteger)start
                       patchCount:(NSUInteger)count
                 patchIndexBuffer:(id)indices
           patchIndexBufferOffset:(NSUInteger)indicesAt
          controlPointIndexBuffer:(id)corners
    controlPointIndexBufferOffset:(NSUInteger)cornersAt
                    instanceCount:(NSUInteger)instances
                     baseInstance:(NSUInteger)base {
    (void)points, (void)start, (void)count, (void)indices, (void)indicesAt, (void)corners, (void)cornersAt,
        (void)instances, (void)base;
    [self rvFail:"drawIndexedPatches (indexed control points) is not supported"];
}
- (void)drawIndexedPatches:(NSUInteger)points
                 patchIndexBuffer:(id)indices
           patchIndexBufferOffset:(NSUInteger)indicesAt
          controlPointIndexBuffer:(id)corners
    controlPointIndexBufferOffset:(NSUInteger)cornersAt
                   indirectBuffer:(id)arguments
             indirectBufferOffset:(NSUInteger)argumentsAt {
    (void)points, (void)indices, (void)indicesAt, (void)corners, (void)cornersAt, (void)arguments, (void)argumentsAt;
    [self rvFail:"drawIndexedPatches (indexed control points) is not supported"];
}
@end
