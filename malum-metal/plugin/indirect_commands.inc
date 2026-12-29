/* Indirect command buffers. Part of MalumV3DMetal.m, which is compiled as a whole.
 * The CPU fills a list of draws or dispatches once and an encoder runs it as often as it likes. The list is kept as
 * it was given, with what it names retained, and -executeCommandsInBuffer: encodes each command like a direct one:
 * the commands are read then, so a list has to be filled before the encoder that runs it is told to. A kernel fills a
 * list through a buffer of its own (air_command_layout.h), which is read when its dispatch has run. */
#include "air_command_layout.h"
enum { RV_LIST_NONE, RV_LIST_DRAW, RV_LIST_INDEXED, RV_LIST_GROUPS, RV_LIST_THREADS };
enum { RV_LIST_DEPTH = 1, RV_LIST_BIAS = 2, RV_LIST_CLIP = 4, RV_LIST_CULL = 8, RV_LIST_WINDING = 16, RV_LIST_FILL = 32 };
struct rv_list_buffer {
    id buffer; /* retained */
    NSUInteger offset, stride;
};
struct rv_list_command {
    uint8_t kind;
    uint8_t state;          /* RV_LIST_DEPTH ...: set by the command */
    id pipeline, depth, index; /* retained */
    NSUInteger primitive, index_type, index_offset, start, count, instances, base_instance;
    NSInteger base_vertex;
    NSUInteger clip, cull, winding, fill;
    float bias[3];
    MTLSize grid, group;
    NSUInteger imageblock[2], threadgroup[31];
};
@interface MalumV3DIndirectCommandBuffer : NSObject {
  @public
    MalumV3DMTLDevice *_device;
    NSString *_label;
    NSUInteger _count, _types;
    NSUInteger _slots[2]; /* buffers of a command: vertex or kernel, and fragment */
    BOOL _ownPipeline, _ownBuffers;
    uint8_t _ownState; /* RV_LIST_DEPTH ...: taken from the commands, not from the encoder */
    struct rv_list_command *_commands;
    struct rv_list_buffer *_buffers; /* _slots[0] + _slots[1] for each command */
    MalumV3DBuffer *_records;        /* what kernels write, NULL until one is to */
}
- (id)rvCommand:(NSUInteger)at;
@end
/* One command of a list, to fill */
@interface MalumV3DIndirectCommand : NSObject {
  @public
    MalumV3DIndirectCommandBuffer *_list; /* retained */
    NSUInteger _at;
}
@end
static void rv_list_hold(id *to, id object) {
    [object retain];
    [*to release];
    *to = object;
}
static struct rv_list_buffer *rv_list_buffers(const MalumV3DIndirectCommandBuffer *l, NSUInteger at) {
    return l->_buffers + at * (l->_slots[0] + l->_slots[1]);
}
static void rv_list_reset(MalumV3DIndirectCommandBuffer *l, NSUInteger at) {
    struct rv_list_command *c = &l->_commands[at];
    struct rv_list_buffer *b = rv_list_buffers(l, at);
    [c->pipeline release];
    [c->depth release];
    [c->index release];
    memset(c, 0, sizeof(*c));
    for (NSUInteger i = 0; i < l->_slots[0] + l->_slots[1]; ++i)
        [b[i].buffer release];
    memset(b, 0, (l->_slots[0] + l->_slots[1]) * sizeof(*b));
}
static BOOL rv_list_range(const MalumV3DIndirectCommandBuffer *l, NSRange r) {
    return r.location <= l->_count && r.length <= l->_count - r.location;
}
static MalumV3DIndirectCommandBuffer *rv_list(id l) {
    return l && malum_is_cls(l, "MalumV3DIndirectCommandBuffer") ? (MalumV3DIndirectCommandBuffer *)l : nil;
}
static void rv_list_copy(MalumV3DIndirectCommandBuffer *to, NSUInteger at, const MalumV3DIndirectCommandBuffer *from,
                         NSUInteger n) {
    if (to == from && at == n) return;
    rv_list_reset(to, at);
    struct rv_list_command *c = &to->_commands[at];
    *c = from->_commands[n];
    [c->pipeline retain];
    [c->depth retain];
    [c->index retain];
    for (unsigned s = 0; s < 2; ++s)
        for (NSUInteger i = 0; i < to->_slots[s] && i < from->_slots[s]; ++i) {
            struct rv_list_buffer *b = &rv_list_buffers(to, at)[i + (s ? to->_slots[0] : 0)];
            *b = rv_list_buffers(from, n)[i + (s ? from->_slots[0] : 0)];
            [b->buffer retain];
        }
}

@implementation MalumV3DIndirectCommandBuffer
- (void)dealloc {
    for (NSUInteger i = 0; _commands && _buffers && i < _count; ++i)
        rv_list_reset(self, i);
    free(_commands);
    free(_buffers);
    [_records release];
    [_label release];
    [super dealloc];
}
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLIndirectCommandBuffer") == 0 || strcmp(pn, "MTLResource") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (id)device {
    return _device;
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)l {
    NSString *n = [l copy];
    [_label release];
    _label = n;
}
- (NSUInteger)size {
    return _count;
}
- (NSUInteger)allocatedSize {
    return _count * (sizeof(*_commands) + (_slots[0] + _slots[1]) * sizeof(*_buffers));
}
- (uint64_t)gpuResourceID {
    if (!_records) {
        const NSUInteger slots = _slots[0] + _slots[1], words = MF_COMMAND_BUFFERS + MF_BUFFER_WORDS * (slots + 1),
                         bytes = 4 * (MF_LIST_HEADER + words * (_count + 1));
        _records = bytes <= 0xffffffffu ? [_device newBufferWithLength:bytes options:0] : nil;
        uint32_t *w = _records ? (uint32_t *)rv_buf_cpu(_records) : NULL;
        if (!w) {
            [_records release];
            _records = nil;
            malum_public_log("indirect command buffer: no memory for commands from a kernel");
            return 0;
        }
        memset(w, 0, bytes);
        w[MF_LIST_WORDS] = (uint32_t)words;
        w[MF_LIST_COUNT] = (uint32_t)_count;
        w[MF_LIST_SLOTS] = (uint32_t)_slots[0];
        w[MF_LIST_FRAGMENT_SLOTS] = (uint32_t)_slots[1];
    }
    return [_records gpuAddress];
}
- (NSUInteger)storageMode {
    return 0;
}
- (NSUInteger)cpuCacheMode {
    return 0;
}
- (NSUInteger)hazardTrackingMode {
    return 2;
}
- (NSUInteger)resourceOptions {
    return [self hazardTrackingMode] << 8;
}
- (id)heap {
    return nil;
}
- (NSUInteger)heapOffset {
    return 0;
}
- (BOOL)isAliasable {
    return NO;
}
- (void)makeAliasable {
}
- (NSUInteger)setPurgeableState:(NSUInteger)s {
    return s;
}
- (int)setOwnerWithIdentity:(uint32_t)identity {
    return rv_set_owner(identity);
}
- (void)resetWithRange:(NSRange)r {
    if (!rv_list_range(self, r)) return;
    for (NSUInteger i = 0; i < r.length; ++i)
        rv_list_reset(self, r.location + i);
}
- (id)rvCommand:(NSUInteger)at {
    if (at >= _count) return nil;
    MalumV3DIndirectCommand *c = [[MalumV3DIndirectCommand alloc] init];
    c->_list = [self retain];
    c->_at = at;
    return [c autorelease];
}
- (id)indirectRenderCommandAtIndex:(NSUInteger)at {
    return [self rvCommand:at];
}
- (id)indirectComputeCommandAtIndex:(NSUInteger)at {
    return [self rvCommand:at];
}
@end

#define RV_COMMAND (&_list->_commands[_at])
@implementation MalumV3DIndirectCommand
- (void)dealloc {
    [_list release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLIndirectRenderCommand") == 0 || strcmp(pn, "MTLIndirectComputeCommand") == 0))
        return YES;
    return [super conformsToProtocol:aProtocol];
}
- (void)reset {
    rv_list_reset(_list, _at);
}
- (void)rvSetBuffer:(id)b offset:(NSUInteger)o stride:(NSUInteger)st stage:(unsigned)s index:(NSUInteger)i {
    if (i >= _list->_slots[s]) {
        malum_public_log("indirect command: a buffer beyond the descriptor's bind count is left out");
        return;
    }
    struct rv_list_buffer *to = &rv_list_buffers(_list, _at)[i + (s ? _list->_slots[0] : 0)];
    rv_list_hold(&to->buffer, b);
    to->offset = o;
    to->stride = st;
}
- (void)setRenderPipelineState:(id)p {
    rv_list_hold(&RV_COMMAND->pipeline, p);
}
- (void)setComputePipelineState:(id)p {
    rv_list_hold(&RV_COMMAND->pipeline, p);
}
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o stride:RV_NSU_MAX stage:0 index:i];
}
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o stride:st stage:0 index:i];
}
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o stride:RV_NSU_MAX stage:1 index:i];
}
- (void)setKernelBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o stride:RV_NSU_MAX stage:0 index:i];
}
- (void)setKernelBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    [self rvSetBuffer:b offset:o stride:st stage:0 index:i];
}
- (void)drawPrimitives:(NSUInteger)pt
           vertexStart:(NSUInteger)vs
           vertexCount:(NSUInteger)vc
         instanceCount:(NSUInteger)ic
          baseInstance:(NSUInteger)bi {
    struct rv_list_command *c = RV_COMMAND;
    c->kind = RV_LIST_DRAW;
    c->primitive = pt;
    c->start = vs;
    c->count = vc;
    c->instances = ic;
    c->base_instance = bi;
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst
                   baseVertex:(NSInteger)bv
                 baseInstance:(NSUInteger)bi {
    struct rv_list_command *c = RV_COMMAND;
    rv_list_hold(&c->index, ib);
    c->kind = RV_LIST_INDEXED;
    c->primitive = pt;
    c->index_type = it;
    c->index_offset = ibo;
    c->count = ic;
    c->instances = inst;
    c->base_vertex = bv;
    c->base_instance = bi;
}
- (void)concurrentDispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    RV_COMMAND->kind = RV_LIST_GROUPS;
    RV_COMMAND->grid = grid;
    RV_COMMAND->group = tg;
}
- (void)concurrentDispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    RV_COMMAND->kind = RV_LIST_THREADS;
    RV_COMMAND->grid = grid;
    RV_COMMAND->group = tg;
}
/* The commands of a list run one after the other: each sees what those before it wrote. */
- (void)setBarrier {
}
- (void)clearBarrier {
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h {
    RV_COMMAND->imageblock[0] = w;
    RV_COMMAND->imageblock[1] = h;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i {
    if (i < 31) RV_COMMAND->threadgroup[i] = n;
}
- (void)setStageInRegion:(MTLRegion)r {
    (void)r; /* compute pipelines with stage input are refused when they are made */
}
- (void)setDepthStencilState:(id)s {
    rv_list_hold(&RV_COMMAND->depth, s);
    RV_COMMAND->state |= RV_LIST_DEPTH;
}
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c {
    RV_COMMAND->bias[0] = b;
    RV_COMMAND->bias[1] = s;
    RV_COMMAND->bias[2] = c;
    RV_COMMAND->state |= RV_LIST_BIAS;
}
- (void)setDepthClipMode:(NSUInteger)m {
    RV_COMMAND->clip = m;
    RV_COMMAND->state |= RV_LIST_CLIP;
}
- (void)setCullMode:(NSUInteger)m {
    RV_COMMAND->cull = m;
    RV_COMMAND->state |= RV_LIST_CULL;
}
- (void)setFrontFacingWinding:(NSUInteger)w {
    RV_COMMAND->winding = w;
    RV_COMMAND->state |= RV_LIST_WINDING;
}
- (void)setTriangleFillMode:(NSUInteger)m {
    RV_COMMAND->fill = m;
    RV_COMMAND->state |= RV_LIST_FILL;
}
@end

static MalumV3DBuffer *rv_list_records(id list) {
    const MalumV3DIndirectCommandBuffer *l = rv_list(list);
    return l ? l->_records : nil;
}
/* What a kernel wrote for command 'at': 'w' */
static BOOL rv_list_take_one(MalumV3DIndirectCommandBuffer *l, NSUInteger at, const uint32_t *w,
                             const MalumV3DComputeCommandEncoder *e) {
    const uint32_t resets = w[MF_COMMAND_RESETS], *v = w + MF_COMMAND_VALUES;
    MalumV3DIndirectCommand *c = [l rvCommand:at];
    BOOL ok = YES;
    if (resets) rv_list_reset(l, at);
    for (NSUInteger i = 0; i < l->_slots[0] + l->_slots[1]; ++i) {
        const uint32_t *b = w + MF_COMMAND_BUFFERS + MF_BUFFER_WORDS * i, from = (b[MF_BUFFER_SET] & 0xff) - 1;
        if (!b[MF_BUFFER_SET] || b[MF_BUFFER_SET] >> 8 != (resets & 0xffffff)) continue;
        if (from >= 31 || !e->_boundBufs[from]) {
            ok = NO;
            continue;
        }
        struct rv_list_buffer *to = &rv_list_buffers(l, at)[i];
        rv_list_hold(&to->buffer, e->_boundBufs[from]);
        to->offset = e->_boundOffs[from] + b[MF_BUFFER_OFFSET];
        to->stride = b[MF_BUFFER_STRIDE] == ~0u ? RV_NSU_MAX : b[MF_BUFFER_STRIDE];
    }
    if (!w[MF_COMMAND_KIND] || w[MF_COMMAND_KIND] >> 8 != (resets & 0xffffff)) return ok;
    const MTLSize grid = {v[0], v[1], v[2]}, group = {v[3], v[4], v[5]};
    switch (w[MF_COMMAND_KIND] & 0xff) {
    case MF_COMMAND_DRAW:
        [c drawPrimitives:v[0] vertexStart:v[1] vertexCount:v[2] instanceCount:v[3] baseInstance:v[4]];
        return ok;
    case MF_COMMAND_INDEXED: {
        const uint32_t from = v[2] - 1;
        if (from >= 31 || !e->_boundBufs[from]) return NO;
        [c drawIndexedPrimitives:v[0]
                      indexCount:v[1]
                       indexType:v[7]
                     indexBuffer:e->_boundBufs[from]
               indexBufferOffset:e->_boundOffs[from] + v[3]
                   instanceCount:v[4]
                      baseVertex:(int32_t)v[5]
                    baseInstance:v[6]];
        return ok;
    }
    case MF_COMMAND_GROUPS:
        [c concurrentDispatchThreadgroups:grid threadsPerThreadgroup:group];
        return ok;
    case MF_COMMAND_THREADS:
        [c concurrentDispatchThreads:grid threadsPerThreadgroup:group];
        return ok;
    default:
        return NO;
    }
}
/* The commands a kernel wrote with the bindings of 'e', after its dispatch */
static BOOL rv_list_take(id list, const MalumV3DComputeCommandEncoder *e, char *why, size_t len) {
    MalumV3DIndirectCommandBuffer *l = rv_list(list);
    uint32_t *w = l && l->_records ? (uint32_t *)rv_buf_cpu(l->_records) : NULL;
    if (!w) {
        snprintf(why, len, "indirect command buffer: the commands from a kernel are not readable");
        return NO;
    }
    /* not from the header: the kernel could have written there */
    const NSUInteger slots = l->_slots[0] + l->_slots[1], words = MF_COMMAND_BUFFERS + MF_BUFFER_WORDS * (slots + 1);
    NSUInteger bad = 0;
    for (NSUInteger i = 0; i <= l->_count; ++i) {
        uint32_t *c = w + MF_LIST_HEADER + words * i;
        BOOL any = c[MF_COMMAND_KIND] || c[MF_COMMAND_RESETS];
        for (NSUInteger k = 0; k < slots && !any; ++k)
            any = c[MF_COMMAND_BUFFERS + MF_BUFFER_WORDS * k + MF_BUFFER_SET] != 0;
        if (!any) continue;
        if (i < l->_count) bad += !rv_list_take_one(l, i, c, e);
        memset(c, 0, words * 4);
    }
    if (bad)
        snprintf(why, len, "indirect command buffer: %lu commands from a kernel name no buffer", (unsigned long)bad);
    return !bad;
}

/* nil where a list would need commands that do not exist here: patches and meshes */
static id rv_list_new(MalumV3DMTLDevice *device, id desc, NSUInteger count) {
    enum { DRAWS = 1 | 2, DISPATCHES = 32 | 64 };
    const NSUInteger types = rv_msg_u(desc, @selector(commandTypes), 0);
    const BOOL draws = types && !(types & ~(NSUInteger)DRAWS), work = types && !(types & ~(NSUInteger)DISPATCHES);
    if ((!draws && !work) || !count || count > 1u << 24) {
        char m[160];
        snprintf(m, sizeof(m), "indirect command buffer: %lu commands of the types 0x%lx are not supported",
                 (unsigned long)count, (unsigned long)types);
        malum_public_log(m);
        return nil;
    }
    MalumV3DIndirectCommandBuffer *l = [[MalumV3DIndirectCommandBuffer alloc] init];
    l->_device = device;
    l->_count = count;
    l->_types = types;
    l->_ownPipeline = !rv_msg_u(desc, @selector(inheritPipelineState), 0);
    l->_ownBuffers = !rv_msg_u(desc, @selector(inheritBuffers), 0);
    if (l->_ownBuffers) {
        const NSUInteger most[2] = {draws ? rv_msg_u(desc, @selector(maxVertexBufferBindCount), 0)
                                          : rv_msg_u(desc, @selector(maxKernelBufferBindCount), 0),
                                    draws ? rv_msg_u(desc, @selector(maxFragmentBufferBindCount), 0) : 0};
        for (unsigned s = 0; s < 2; ++s)
            l->_slots[s] = most[s] < 31 ? most[s] : 31;
    }
    /* macOS 26: YES unless the program says otherwise */
    l->_ownState = (rv_msg_u(desc, @selector(inheritDepthStencilState), 1) ? 0 : RV_LIST_DEPTH) |
                   (rv_msg_u(desc, @selector(inheritDepthBias), 1) ? 0 : RV_LIST_BIAS) |
                   (rv_msg_u(desc, @selector(inheritDepthClipMode), 1) ? 0 : RV_LIST_CLIP) |
                   (rv_msg_u(desc, @selector(inheritCullMode), 1) ? 0 : RV_LIST_CULL) |
                   (rv_msg_u(desc, @selector(inheritFrontFacingWinding), 1) ? 0 : RV_LIST_WINDING) |
                   (rv_msg_u(desc, @selector(inheritTriangleFillMode), 1) ? 0 : RV_LIST_FILL);
    l->_commands = calloc(count, sizeof(*l->_commands));
    l->_buffers = calloc(count * (l->_slots[0] + l->_slots[1]) + 1, sizeof(*l->_buffers));
    if (l->_commands && l->_buffers) return l;
    [l release];
    return nil;
}

@implementation MalumV3DAppRenderEncoder (IndirectCommands)
- (void)rvRunCommand:(const struct rv_list_command *)c of:(const MalumV3DIndirectCommandBuffer *)l {
    const struct rv_list_buffer *b = rv_list_buffers(l, (NSUInteger)(c - l->_commands));
    if (l->_ownPipeline) [self setRenderPipelineState:c->pipeline];
    if (l->_ownBuffers)
        for (unsigned s = 0; s < 2; ++s)
            for (NSUInteger i = 0; i < MFCS_MAX_BUFFERS; ++i) {
                const struct rv_list_buffer *from = i < l->_slots[s] ? &b[i + (s ? l->_slots[0] : 0)] : NULL;
                [self rvSetBuffer:from ? from->buffer : nil offset:from ? from->offset : 0 index:i stage:(int)s];
                if (from && from->buffer) [self rvSetStride:from->stride index:i stage:(int)s];
            }
    const uint8_t own = c->state & l->_ownState;
    if (own & RV_LIST_DEPTH) [self setDepthStencilState:c->depth];
    if (own & RV_LIST_BIAS) [self setDepthBias:c->bias[0] slopeScale:c->bias[1] clamp:c->bias[2]];
    if (own & RV_LIST_CLIP) [self setDepthClipMode:c->clip];
    if (own & RV_LIST_CULL) [self setCullMode:c->cull];
    if (own & RV_LIST_WINDING) [self setFrontFacingWinding:c->winding];
    if (own & RV_LIST_FILL) [self setTriangleFillMode:c->fill];
    if (c->kind == RV_LIST_INDEXED)
        [self drawIndexedPrimitives:c->primitive
                         indexCount:c->count
                          indexType:c->index_type
                        indexBuffer:c->index
                  indexBufferOffset:c->index_offset
                      instanceCount:c->instances
                         baseVertex:c->base_vertex
                       baseInstance:c->base_instance];
    else
        [self drawPrimitives:c->primitive
                 vertexStart:c->start
                 vertexCount:c->count
               instanceCount:c->instances
                baseInstance:c->base_instance];
}
- (void)executeCommandsInBuffer:(id)list withRange:(NSRange)r {
    const MalumV3DIndirectCommandBuffer *l = rv_list(list);
    if (!l || !rv_list_range(l, r)) {
        [self rvFail:"indirect command buffer: no such commands"];
        return;
    }
    /* the encoder's own state is back afterwards */
    const struct mfrp_draw_state was = _st;
    MalumV3DBuffer *objects[2][MFCS_MAX_BUFFERS];
    _Static_assert(sizeof(objects) == sizeof(_bufObj), "the encoder's buffers");
    memcpy(objects, _bufObj, sizeof(objects));
    for (NSUInteger i = 0; i < r.length && !_failed; ++i) {
        const struct rv_list_command *c = &l->_commands[r.location + i];
        if (c->kind != RV_LIST_DRAW && c->kind != RV_LIST_INDEXED) continue;
        [self rvRunCommand:c of:l];
        _st = was;
        memcpy(_bufObj, objects, sizeof(objects));
    }
}
- (void)executeCommandsInBuffer:(id)list indirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o {
    const uint32_t *a = (const uint32_t *)rv_indirect_args(self, b, o, 8);
    if (a) [self executeCommandsInBuffer:list withRange:(NSRange){a[0], a[1]}];
}
@end

@implementation MalumV3DComputeCommandEncoder (IndirectCommands)
- (void)executeCommandsInBuffer:(id)list withRange:(NSRange)r {
    const MalumV3DIndirectCommandBuffer *l = rv_list(list);
    if (!l || !rv_list_range(l, r)) {
        [self rvFail:"indirect command buffer: no such commands"];
        return;
    }
    struct rv_cs_state was;
    rv_cs_save(self, &was);
    for (NSUInteger n = 0; n < r.length; ++n) {
        const struct rv_list_command *c = &l->_commands[r.location + n];
        const struct rv_list_buffer *b = rv_list_buffers(l, r.location + n);
        if (c->kind != RV_LIST_GROUPS && c->kind != RV_LIST_THREADS) continue;
        if (l->_ownPipeline) [self setComputePipelineState:c->pipeline];
        for (NSUInteger i = 0; l->_ownBuffers && i < 31; ++i)
            [self setBuffer:i < l->_slots[0] ? b[i].buffer : nil offset:i < l->_slots[0] ? b[i].offset : 0 atIndex:i];
        memcpy(_tgLen, c->threadgroup, sizeof(_tgLen));
        _ibWidth = c->imageblock[0];
        _ibHeight = c->imageblock[1];
        if (!_pso)
            [self rvFail:"indirect command buffer: a dispatch without a pipeline"];
        else if (c->kind == RV_LIST_THREADS)
            [self dispatchThreads:c->grid threadsPerThreadgroup:c->group];
        else
            [self dispatchThreadgroups:c->grid threadsPerThreadgroup:c->group];
    }
    rv_cs_restore(self, &was);
}
- (void)executeCommandsInBuffer:(id)list indirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o {
    MalumV3DBuffer *buf = b && malum_is_cls(b, "MalumV3DBuffer") ? (MalumV3DBuffer *)b : nil;
    if (!buf || (o & 3u) || buf->_length < 8 || o > buf->_length - 8 || !rv_buf_cpu(buf)) {
        [self rvFail:"indirect command buffer: no range at this place of the buffer"];
        return;
    }
    const uint32_t *a = (const uint32_t *)((const uint8_t *)buf->_contents + o);
    [self executeCommandsInBuffer:list withRange:(NSRange){a[0], a[1]}];
}
@end

@implementation MalumV3DBlitCommandEncoder (IndirectCommands)
- (void)resetCommandsInBuffer:(id)list withRange:(NSRange)r {
    MalumV3DIndirectCommandBuffer *l = rv_list(list);
    if (l && rv_list_range(l, r))
        [l resetWithRange:r];
    else
        rv_blit_fail(_cb, "resetCommandsInBuffer", "no such commands");
}
- (void)copyIndirectCommandBuffer:(id)source
                      sourceRange:(NSRange)r
                      destination:(id)destination
                 destinationIndex:(NSUInteger)at {
    MalumV3DIndirectCommandBuffer *from = rv_list(source), *to = rv_list(destination);
    if (!from || !to || !rv_list_range(from, r) || !rv_list_range(to, (NSRange){at, r.length})) {
        rv_blit_fail(_cb, "copyIndirectCommandBuffer", "no such commands");
        return;
    }
    const BOOL back = from == to && at > r.location; /* the ranges may overlap */
    for (NSUInteger k = 0; k < r.length; ++k) {
        const NSUInteger i = back ? r.length - 1 - k : k;
        rv_list_copy(to, at + i, from, r.location + i);
    }
}
/* A hint. There is nothing to gain: the commands are encoded one by one. */
- (void)optimizeIndirectCommandBuffer:(id)list withRange:(NSRange)r {
    (void)list;
    (void)r;
}
@end

@implementation MalumV3DArgumentEncoder (IndirectCommands)
- (void)setIndirectCommandBuffer:(id)list atIndex:(NSUInteger)i {
    uint8_t *field = argument_field(self, i);
    if (field) malum_encode(field, rv_list(list) ? [rv_list(list) gpuResourceID] : 0);
}
- (void)setIndirectCommandBuffers:(const id *)lists withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setIndirectCommandBuffer:lists ? lists[i] : nil atIndex:r.location + i];
}
@end
