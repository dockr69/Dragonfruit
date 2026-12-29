/* What kernels reach through argument buffers. Part of MalumV3DMetal.m, which is compiled as a whole.
 * As for draws (rvBindIndirect:), the address in the argument buffer is read here, on the CPU, and what it points to
 * is bound for the dispatch at the number the translated kernel reads it at. It has to be in a resource the encoder
 * was told of by useResource: or useHeap:, as Metal asks of the application. */
static MalumV3DBuffer *rv_list_records(id list);
static BOOL rv_list_take(id list, const MalumV3DComputeCommandEncoder *e, char *why, size_t len);

/* The encoder's bindings, to have them back after a dispatch or a command that has its own */
struct rv_cs_state {
    MalumV3DComputePipelineState *pso;
    MalumV3DBuffer *bufs[31];
    MalumV3DTexture *texs[16];
    id samps[16];
    uint8_t lod[16];
    NSUInteger offs[31], bytes[31], inl[12], tg[31], ib[2];
};
static void rv_cs_save(MalumV3DComputeCommandEncoder *e, struct rv_cs_state *s) {
    _Static_assert(sizeof(s->bufs) == sizeof(e->_boundBufs) && sizeof(s->texs) == sizeof(e->_boundTexs) &&
                       sizeof(s->samps) == sizeof(e->_boundSamps) && sizeof(s->lod) == sizeof(e->_sampLodSet) &&
                       sizeof(s->offs) == sizeof(e->_boundOffs) && sizeof(s->bytes) == sizeof(e->_csBytesLen) &&
                       sizeof(s->inl) == sizeof(e->_inlineLens) && sizeof(s->tg) == sizeof(e->_tgLen),
                   "the encoder's bindings");
    s->pso = [e->_pso retain];
    memcpy(s->bufs, e->_boundBufs, sizeof(s->bufs));
    memcpy(s->texs, e->_boundTexs, sizeof(s->texs));
    memcpy(s->samps, e->_boundSamps, sizeof(s->samps));
    memcpy(s->lod, e->_sampLodSet, sizeof(s->lod));
    memcpy(s->offs, e->_boundOffs, sizeof(s->offs));
    memcpy(s->bytes, e->_csBytesLen, sizeof(s->bytes));
    memcpy(s->inl, e->_inlineLens, sizeof(s->inl));
    memcpy(s->tg, e->_tgLen, sizeof(s->tg));
    s->ib[0] = e->_ibWidth;
    s->ib[1] = e->_ibHeight;
    for (int i = 0; i < 31; ++i)
        [s->bufs[i] retain];
    for (int i = 0; i < 16; ++i)
        [s->texs[i] retain], [s->samps[i] retain];
}
static void rv_cs_restore(MalumV3DComputeCommandEncoder *e, struct rv_cs_state *s) {
    [e setComputePipelineState:s->pso];
    [s->pso release];
    for (NSUInteger i = 0; i < 31; ++i) {
        [e setBuffer:s->bufs[i] offset:s->offs[i] atIndex:i];
        [s->bufs[i] release];
    }
    for (NSUInteger i = 0; i < 16; ++i) {
        [e setTexture:s->texs[i] atIndex:i];
        [s->texs[i] release];
        [e setSamplerState:s->samps[i] atIndex:i];
        [s->samps[i] release];
    }
    memcpy(e->_sampLodSet, s->lod, sizeof(s->lod)); /* the clamps themselves are still there */
    memcpy(e->_csBytesLen, s->bytes, sizeof(s->bytes));
    memcpy(e->_inlineLens, s->inl, sizeof(s->inl));
    memcpy(e->_tgLen, s->tg, sizeof(s->tg));
    e->_ibWidth = s->ib[0];
    e->_ibHeight = s->ib[1];
}

@implementation MalumV3DComputeCommandEncoder (Arguments)
- (void)rvFail:(const char *)m {
    if (!_cb) return;
    if (!_cb->_rvErr[0]) snprintf(_cb->_rvErr, sizeof(_cb->_rvErr), "%s", m);
    malum_public_log(m);
}
- (void)rvKeep:(id)r {
    if (!r) return;
    for (NSUInteger i = 0; i < _nkeep; ++i)
        if (_keep[i] == r) return;
    if (_nkeep == _capKeep) {
        const NSUInteger n = _capKeep ? 2 * _capKeep : 16;
        id *k = realloc(_keep, n * sizeof(id));
        if (!k) {
            [self rvFail:"no memory for the resources of an encoder"];
            return;
        }
        _keep = k;
        _capKeep = n;
    }
    _keep[_nkeep++] = [r retain];
    rv_cb_use(_cb, r);
}
/* The value of entry 'ident' of the argument buffer bound at 'buffer' */
- (BOOL)rvEntry:(unsigned)ident ofBuffer:(unsigned)buffer value:(uint64_t *)value {
    MalumV3DBuffer *b = _boundBufs[buffer];
    const uint8_t *field =
        _csBytesLen[buffer] ? rv_argument_entry(_csBytes[buffer], _csBytesLen[buffer], 0, ident)
        : b && rv_buf_cpu(b) ? rv_argument_entry(b->_contents, b->_length, _boundOffs[buffer], ident)
                             : NULL;
    if (field) memcpy(value, field, sizeof(*value));
    return field != NULL;
}
- (MalumV3DBuffer *)rvBufferAt:(uint64_t)value {
    for (NSUInteger k = _nkeep; k; --k) {
        id r = _keep[k - 1];
        MalumV3DBuffer *b = malum_is_cls(r, "MalumV3DBuffer") ? (MalumV3DBuffer *)r
                            : malum_is_cls(r, "MalumV3DHeap") ? ((MalumV3DHeap *)r)->_back
                                                              : nil;
        const uint64_t base = b ? [b gpuAddress] : 0;
        if (b && value >= base && value - base < b->_length) return b;
    }
    return nil;
}
/* Binds what the kernel's argument buffers name. NO: an entry names nothing the encoder knows. */
- (BOOL)rvBindArguments:(id *)lists {
    struct mfcs_pipeline *p = (struct mfcs_pipeline *)_pso->_mfcs;
    const uint32_t filled = mfcs_pipeline_lists(p);
    unsigned slot, buffer, ident;
    uint64_t value;
    char m[160];
    for (unsigned i = 0; mfcs_pipeline_indirect(p, i, &slot, &buffer, &ident); ++i) {
        if (![self rvEntry:ident ofBuffer:buffer value:&value]) goto unreadable;
        MalumV3DBuffer *to = nil;
        if (filled >> slot & 1) {
            for (NSUInteger k = _nkeep; value && k && !to; --k) {
                MalumV3DBuffer *records = rv_list_records(_keep[k - 1]);
                if (records && [records gpuAddress] == value) to = records, lists[slot] = _keep[k - 1];
            }
            if (!to) goto unknown;
        } else if (value && !(to = [self rvBufferAt:value])) {
            goto unknown;
        }
        [self setBuffer:to offset:to ? value - [to gpuAddress] : 0 atIndex:slot];
    }
    for (unsigned i = 0; mfcs_pipeline_indirect_texture(p, i, &slot, &buffer, &ident); ++i) {
        if (![self rvEntry:ident ofBuffer:buffer value:&value]) goto unreadable;
        MalumV3DTexture *to = nil;
        for (NSUInteger k = _nkeep; value && k && !to; --k) {
            MalumV3DTexture *t = malum_is_cls(_keep[k - 1], "MalumV3DTexture") ? _keep[k - 1] : nil;
            if (t && [t gpuResourceID] == value) to = t;
        }
        if (value && !to) goto unknown;
        [self setTexture:to atIndex:slot];
    }
#ifdef MALUM_GPU_VULKAN
    for (unsigned i = 0; mfcs_pipeline_indirect_sampler(p, i, &slot, &buffer, &ident); ++i) {
        if (![self rvEntry:ident ofBuffer:buffer value:&value]) goto unreadable;
        MalumV3DSamplerState *to = rv_sampler_with(value);
        if (!to) goto unknown;
        [self setSamplerState:to atIndex:slot];
    }
#endif
    return YES;
unreadable:
    snprintf(m, sizeof(m), "argument buffer %u of a kernel: entry %u is not readable", buffer, ident);
    [self rvFail:m];
    return NO;
unknown:
    snprintf(m, sizeof(m), "argument buffer %u of a kernel: entry %u is no resource the encoder uses", buffer, ident);
    [self rvFail:m];
    return NO;
}
/* YES: the kernel has argument buffers, and this was its dispatch */
- (BOOL)rvDispatchArguments:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg threads:(const MTLSize *)threads {
    struct mfcs_pipeline *p = (struct mfcs_pipeline *)_pso->_mfcs;
    unsigned slot, buffer, ident;
    if (_argumentsBound || (!mfcs_pipeline_indirect(p, 0, &slot, &buffer, &ident) &&
                            !mfcs_pipeline_indirect_texture(p, 0, &slot, &buffer, &ident) &&
                            !mfcs_pipeline_indirect_sampler(p, 0, &slot, &buffer, &ident)))
        return NO;
    struct rv_cs_state was;
    id lists[31] = {nil};
    char why[200];
    rv_cs_save(self, &was);
    if ([self rvBindArguments:lists]) {
        _argumentsBound = YES;
        [self rvDispatchAir:grid threadsPerThreadgroup:tg threads:threads];
        _argumentsBound = NO;
        for (unsigned i = 0; i < 31; ++i)
            if (lists[i] && !rv_list_take(lists[i], self, why, sizeof(why))) [self rvFail:why];
    }
    rv_cs_restore(self, &was);
    return YES;
}
@end
