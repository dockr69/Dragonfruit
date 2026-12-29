/* Compute pipelines and dispatches. A dispatch has run when mfcs_dispatch returns, unless the caller gave a ticket
 * and passes are batched. */
#include "mvk.h"
#include "vk_internal_exts.h"
#include "compiler/nir/nir.h"

struct kernel_key {
    struct air_vk_dispatch d;
    uint32_t storage, srgb, xr;
};
struct kernel_variant {
    struct kernel_variant *next;
    struct kernel_key key;
    struct mvk_set set;
    VkPipelineLayout layout;
    VkPipeline pipeline;
};
struct mfcs_pipeline {
    struct mvk_stage stage;
    pthread_mutex_t lock; /* the variants; held while one is compiled */
    struct kernel_variant *variants;
    bool simd;    /* uses SIMD-group functions */
    bool batched; /* a dispatch of it has joined a batch, which may not have run yet */
    char name[128];
};
int mfcs_init(uint32_t conn) {
    (void)conn; /* the driver opens the GPU itself */
    return mvk_open(NULL, 0);
}

struct mfcs_pipeline *mfcs_pipeline_create_linked(const void *bitcode, size_t size, const char *name,
                                                  const struct mf_air_constants *constants,
                                                  const struct mfrp_linked_function *linked,
                                                  unsigned linked_count, char *err, size_t err_size) {
    if (!mvk_open(err, err_size)) return NULL;
    struct mfcs_pipeline *p = calloc(1, sizeof *p);
    struct mf_air_varyings *none = calloc(1, sizeof *none);
    if (!p || !none) {
        free(p);
        free(none);
        return mvk_fail(err, err_size, "no memory"), NULL;
    }
    pthread_mutex_init(&p->lock, NULL);
    snprintf(p->name, sizeof p->name, "%s", name);
    char why[400] = "";
    p->stage.nir = mf_air_to_nir_linked(NULL, bitcode, size, name, constants,
                                        (const struct mf_air_linked_function *)linked, linked_count, none,
                                        &p->stage.info, why, sizeof why);
    mvk_stage_scan(&p->stage);
    p->simd = p->stage.nir && air_vk_simd(p->stage.nir, NULL);
    free(none);
    if (p->stage.nir && p->stage.info.stage != MESA_SHADER_COMPUTE) mvk_fail(why, sizeof why, "not a kernel");
    if (p->stage.nir && !why[0]) return p;
    mvk_fail(err, err_size, "%s: %s", name, why);
    mfcs_pipeline_destroy(p);
    return NULL;
}
struct mfcs_pipeline *mfcs_pipeline_create(const void *bitcode, size_t size, const char *name,
                                           const struct mf_air_constants *constants, char *err,
                                           size_t err_size) {
    return mfcs_pipeline_create_linked(bitcode, size, name, constants, NULL, 0, err, err_size);
}
struct mfcs_pipeline *mfcs_pipeline_create_raw(const void *bitcode, size_t size, const char *name,
                                               const uint64_t set[2], const uint8_t bytes[128][16], char *err,
                                               size_t err_size) {
    struct mf_air_constants c = {0};
    for (unsigned i = 0; i < MF_AIR_MAX_FUNCTION_CONSTANTS; i++)
        if (set[i / 64] >> i % 64 & 1) mf_air_constant_set(&c, i, bytes[i], MF_AIR_FC_BYTES);
    return mfcs_pipeline_create(bitcode, size, name, &c, err, err_size);
}
struct mfcs_pipeline *mfcs_pipeline_create_fc(const void *bitcode, size_t size, const char *name,
                                              const uint64_t set[2], const uint32_t value[128], char *err,
                                              size_t err_size) {
    struct mf_air_constants c = {0};
    for (unsigned i = 0; i < MF_AIR_MAX_FUNCTION_CONSTANTS; i++)
        if (set[i / 64] >> i % 64 & 1) mf_air_constant_set(&c, i, &value[i], sizeof value[i]);
    return mfcs_pipeline_create(bitcode, size, name, &c, err, err_size);
}
static void drop(struct kernel_variant *v) {
    vk.DestroyPipeline(gpu.dev, v->pipeline, NULL);
    vk.DestroyPipelineLayout(gpu.dev, v->layout, NULL);
    vk.DestroyDescriptorSetLayout(gpu.dev, v->set.dsl, NULL);
    free(v);
}
void mfcs_pipeline_destroy(struct mfcs_pipeline *p) {
    if (!p) return;
    if (p->batched) mvk_batch_flush(MVK_END_OTHER); /* what may still run it */
    for (struct kernel_variant *v = p->variants, *n; v; v = n) {
        n = v->next;
        drop(v);
    }
    ralloc_free(p->stage.nir);
    pthread_mutex_destroy(&p->lock);
    free(p);
}
static bool build(const struct mfcs_pipeline *p, struct kernel_variant *v, nir_shader *s, char *err,
                  size_t err_size) {
    const char *why = NULL;
    if (!air_vk_lower_compute(s, &p->stage.info, &v->key.d, &why)) return mvk_fail(err, err_size, "%s", why);
    if (s->info.shared_size > gpu.shared_size)
        return mvk_fail(err, err_size, "%u bytes of threadgroup memory, the GPU has %u", s->info.shared_size,
                        gpu.shared_size);
    air_vk_encode_srgb(s, v->key.srgb);
    air_vk_encode_xr(s, &(struct air_vk_xr){v->key.xr, v->key.xr, 0, 0, 0});
    if (!air_vk_lower(s, 0, 1, v->key.storage, &p->stage.info, &v->set.layout))
        return mvk_fail(err, err_size, "%s", v->set.layout.unsupported);
    VkDescriptorSetLayoutBinding b[AIR_VK_BINDINGS];
    const VkDescriptorSetLayoutCreateInfo dc = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = air_vk_bindings(&v->set.layout, VK_SHADER_STAGE_COMPUTE_BIT, b), .pBindings = b};
    MVK_TRY(vk.CreateDescriptorSetLayout(gpu.dev, &dc, NULL, &v->set.dsl), err, err_size);
    const VkPushConstantRange grid = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
    const VkPipelineLayoutCreateInfo lc = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                           .pSetLayouts = &v->set.dsl, .pushConstantRangeCount = 1,
                                           .pPushConstantRanges = &grid};
    MVK_TRY(vk.CreatePipelineLayout(gpu.dev, &lc, NULL, &v->layout), err, err_size);
    const VkPipelineShaderStageNirCreateInfoMESA nc = {
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, NULL, s};
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo size = {
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, (void *)&nc, gpu.subgroup};
    const VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                            .flags = v->key.d.whole[0] ? VK_PIPELINE_CREATE_DISPATCH_BASE_BIT : 0,
                                            .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                      v->set.layout.simd ? (const void *)&size : &nc, 0,
                                                      VK_SHADER_STAGE_COMPUTE_BIT, VK_NULL_HANDLE,
                                                      "main", NULL},
                                            .layout = v->layout};
    MVK_TRY(vk.CreateComputePipelines(gpu.dev, mvk_cache(), 1, &ci, NULL, &v->pipeline), err, err_size);
    mvk_cache_changed();
    return true;
}
static const struct kernel_variant *variant(struct mfcs_pipeline *p, const struct kernel_key *key, char *err,
                                            size_t err_size) {
    pthread_mutex_lock(&p->lock);
    struct kernel_variant *v = p->variants;
    while (v && memcmp(&v->key, key, sizeof *key))
        v = v->next;
    if (!v && (v = calloc(1, sizeof *v))) {
        memcpy(&v->key, key, sizeof *key);
        nir_shader *s = nir_shader_clone(NULL, p->stage.nir);
        char why[300] = "";
        if (build(p, v, s, why, sizeof why)) {
            v->next = p->variants;
            p->variants = v;
        } else {
            mvk_fail(err, err_size, "%s: %s", p->name, why);
            drop(v);
            v = NULL;
        }
        ralloc_free(s);
    }
    pthread_mutex_unlock(&p->lock);
    return v;
}
/* Dispatches of one size of threadgroup each, which make up the grid */
struct piece {
    const struct kernel_variant *v;
    uint32_t base[3], count[3]; /* threadgroups */
};
/* Usually one. The lanes of a SIMD-group must all be threads of the grid, so for a kernel that uses them an uneven
 * grid is the whole groups and, apart, the smaller ones at each edge. 0: no pipeline */
static unsigned pieces(struct mfcs_pipeline *p, const struct kernel_key *all, const uint32_t count[3],
                       const uint32_t *grid, struct piece to[8], char *err, size_t err_size) {
    const bool split = p->simd && all->d.uneven;
    unsigned n = 0;
    for (unsigned at = 0; at < (split ? 8 : 1); at++) {
        struct piece *t = &to[n];
        struct kernel_key key = *all;
        bool any = true;
        *t = (struct piece){.count = {count[0], count[1], count[2]}};
        for (unsigned i = 0; split && i < 3; i++) {
            const uint32_t whole = grid[i] / all->d.local[i], rest = grid[i] % all->d.local[i];
            key.d.whole[i] = all->d.local[i];
            if (at >> i & 1) key.d.local[i] = rest;
            t->base[i] = at >> i & 1 ? whole : 0;
            t->count[i] = at >> i & 1 ? rest != 0 : whole;
            any &= t->count[i] != 0;
        }
        if (split) key.d.uneven = false;
        if (!any) continue;
        if (!(t->v = variant(p, &key, err, err_size))) return 0;
        n++;
    }
    return n;
}
/* The buffers a kernel may write: all it has but constants. false: it writes others, too, or too many to keep track of */
static bool written_buffers(const struct mvk_stage *s, const struct mfcs_bindings *b, uint32_t *mask) {
    *mask = 0;
    if (!s->stores) return __builtin_popcount(s->written) <= MVK_WRITTEN;
    if (s->reaches || s->info.indirect_count || s->info.indirect_texture_count || s->info.list_mask) return false;
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; i++)
        if (s->info.buffer_mask >> i & 1 && !s->extent[i] && b->buffers[i].handle && !b->buffers[i].bytes) *mask |= 1u << i;
    return __builtin_popcount(s->written) + __builtin_popcount(*mask) <= MVK_WRITTEN;
}
/* In 'cb', before the kernel: the batch's images of what it writes. After it has joined ('cb' NULL): it has written. */
static bool buffers_written(struct mvk_use *u, VkCommandBuffer cb, const struct mfcs_bindings *b, uint32_t mask) {
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; i++) {
        struct mvk_bo bo;
        uint64_t lo;
        if (!(mask >> i & 1) || !mvk_bo_get(b->buffers[i].handle, &bo) || !mvk_bo_at(&bo, b->buffers[i].va, &lo)) continue;
        lo += b->buffers[i].offset;
        if (!cb)
            mvk_batch_wrote(&bo, lo, bo.size);
        else if (!mvk_batch_copies(u, cb, &bo, lo, bo.size, true))
            return false;
        else
            mvk_use_range(u, bo.buffer, lo, bo.size, true);
    }
    return true;
}
int mfcs_dispatch(struct mfcs_pipeline *p, struct mfcs_bindings *b, const uint32_t groups[3],
                  const uint32_t local[3], const uint32_t *grid, char *err, size_t err_size) {
    if (err && err_size) err[0] = 0;
    b->queued = 0;
    if (!p) return mvk_fail(err, err_size, "no pipeline");
    if (p->stage.info.tile_rt_mask)
        return mvk_fail(err, err_size, "%s: tile functions are not supported yet", p->name);
    bool fits = true;
    for (unsigned i = 0; i < 3; i++)
        fits &=
            local[i] && local[i] <= gpu.threads && local[i] <= gpu.group[i]; /* so the product fits, too */
    if (!fits || (uint64_t)local[0] * local[1] * local[2] > gpu.threads)
        return mvk_fail(err, err_size, "%s: a threadgroup of %u x %u x %u", p->name, local[0], local[1],
                        local[2]);
    if (p->stage.info.imageblock_pixel_bytes && (b->imageblock_width > 1024 || b->imageblock_height > 1024))
        return mvk_fail(err, err_size, "%s: an imageblock of %u x %u", p->name, b->imageblock_width,
                        b->imageblock_height);
    struct kernel_key key;
    memset(&key, 0, sizeof key); /* compared with memcmp */
    uint32_t count[3];
    for (unsigned i = 0; i < 3; i++) {
        key.d.local[i] = local[i];
        count[i] = grid ? grid[i] / local[i] + (grid[i] % local[i] != 0) : groups[i];
        if (grid && grid[i] % local[i]) key.d.uneven = true;
    }
    if (!count[0] || !count[1] || !count[2]) return 1;
    if (count[0] > gpu.groups[0] || count[1] > gpu.groups[1] || count[2] > gpu.groups[2])
        return mvk_fail(err, err_size, "%s: %u x %u x %u threadgroups", p->name, count[0], count[1],
                        count[2]);
    if (p->stage.info.imageblock_pixel_bytes) {
        key.d.imageblock[0] = b->imageblock_width;
        key.d.imageblock[1] = b->imageblock_height;
    }
    for (unsigned i = 0; i < MFCS_MAX_TG_BUFFERS; i++) {
        if (!(p->stage.info.tg_buffer_mask >> i & 1)) continue;
        if (b->threadgroup_length[i] > MFCS_MAX_THREADGROUP_MEMORY)
            return mvk_fail(err, err_size, "%s: threadgroup buffer %u of %u bytes", p->name, i,
                            b->threadgroup_length[i]);
        key.d.threadgroup_length[i] = b->threadgroup_length[i];
    }
    key.storage = mvk_storage_mask(&p->stage, b->buffers, false);
    key.srgb = mvk_srgb_mask(&p->stage, b->textures);
    key.xr = mvk_xr_mask(&p->stage, b->textures);
    if (p->simd) key.d.lanes = gpu.lanes, key.d.subgroup = gpu.subgroup;
    struct piece piece[8];
    const unsigned n = pieces(p, &key, count, grid, piece, err, err_size);
    if (!n) return 0;
    /* Not waited for, where the caller allows it: it joins the batch like a pass (mvk_batch.c) */
    uint32_t stored;
    bool batched = written_buffers(&p->stage, b, &stored) && b->ticket && mvk_batch_on();
    struct mvk_use u;
    struct mvk_images images = {NULL};
    if (!mvk_use_begin(&u, err, err_size)) return 0;
    if (batched) {
        mvk_batch_hold(true); /* what it drops of the batch's images is in its own commands */
        batched = mvk_batch_begin(&u);
        if (!batched) mvk_batch_hold(false);
    }
    images.batched = batched;
    p->batched |= batched;
    if (mvk_passlog()) {
        char line[160];
        snprintf(line, sizeof line, "compute %s, %s", p->name, batched ? "batched" : "a job of its own");
        mvk_log(line);
    }
    if (!batched) mvk_batch_flush_known(); /* what is queued runs first */
    VkCommandBuffer cb[2] = {mvk_use_commands(&u), mvk_use_commands(&u)};
    VkDescriptorSet set[8];
    const struct mvk_bindings r = {b->buffers, b->textures, b->samplers, NULL};
    bool ok = (cb[0] && cb[1]) || mvk_fail(err, err_size, "no memory for commands");
    if (ok) mvk_barrier(cb[0]);
    for (unsigned k = 0; k < n && ok; k++)
        ok = mvk_bind(&u, &images, cb[0], &piece[k].v->set, &p->stage, &r, &set[k], err, err_size);
    if (ok && batched)
        ok = buffers_written(&u, cb[0], b, stored) || mvk_fail(err, err_size, "no memory to keep what it overwrites");
    if (ok) {
        mvk_barrier(cb[0]);
        for (unsigned k = 0; k < n; k++) {
            const struct kernel_variant *v = piece[k].v;
            const uint32_t *base = piece[k].base, *groups_here = piece[k].count;
            vk.CmdBindPipeline(cb[1], VK_PIPELINE_BIND_POINT_COMPUTE, v->pipeline);
            vk.CmdBindDescriptorSets(cb[1], VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &set[k], 0, NULL);
            if (key.d.uneven) vk.CmdPushConstants(cb[1], v->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, grid);
            vk.CmdDispatchBase(cb[1], base[0], base[1], base[2], groups_here[0], groups_here[1], groups_here[2]);
        }
        mvk_barrier(cb[1]);
        for (const struct mvk_image *i = images.first; i; i = i->next)
            if (i->written) mvk_image_store(cb[1], i, NULL);
        mvk_barrier(cb[1]);
    }
    if (ok && batched) {
        const struct mfrp_output none = {0};
        ok = mvk_batch_end(&u, cb, 2, b->ticket, &none, MVK_END_NONE, NULL, NULL);
        for (const struct mvk_image *i = images.first; i; i = i->next) {
            struct mvk_bo bo;
            uint64_t lo = 0, hi;
            if (!i->written || !mvk_bo_get(i->t.handle, &bo)) continue;
            hi = bo.size;
            mvk_image_range(&i->t, &bo, &lo, &hi);
            mvk_batch_wrote(&bo, lo, hi);
        }
        (void)buffers_written(&u, NULL, b, stored);
        b->queued = 1;
    } else if (batched)
        mvk_batch_abort();
    else if (ok)
        ok = mvk_batch_run_alone(&u, cb, 2, err, err_size);
    if (batched) mvk_batch_hold(false);
    mvk_images_drop(&images);
    mvk_use_end(&u);
    return ok;
}

/* --- questions the plug-in asks ------------------------------------------ */
uint32_t mfcs_simd_width(void) {
    return gpu.dev ? gpu.lanes : 32;
}
uint32_t mfcs_pipeline_max_threads(const struct mfcs_pipeline *p) {
    (void)p;
    return gpu.threads;
}
uint32_t mfcs_pipeline_most_threads(const struct mfcs_pipeline *p) {
    (void)p;
    return gpu.threads;
}
uint32_t mfcs_pipeline_static_shared(const struct mfcs_pipeline *p) {
    return p ? p->stage.nir->info.shared_size : 0;
}
uint32_t mfcs_pipeline_tg_buffer_mask(const struct mfcs_pipeline *p) {
    return p ? p->stage.info.tg_buffer_mask : 0;
}
uint32_t mfcs_pipeline_tg_buffer_size(const struct mfcs_pipeline *p, unsigned n) {
    return p && n < MFCS_MAX_TG_BUFFERS ? p->stage.info.tg_buffer_size[n] : 0;
}
uint32_t mfcs_pipeline_imageblock_pixel_bytes(const struct mfcs_pipeline *p) {
    return p ? p->stage.info.imageblock_pixel_bytes : 0;
}
uint32_t mfcs_pipeline_tile_rt_mask(const struct mfcs_pipeline *p) {
    return p ? p->stage.info.tile_rt_mask : 0;
}
uint32_t mfcs_pipeline_tex_write_mask(const struct mfcs_pipeline *p) {
    return p ? p->stage.written : 0;
}
int mfcs_pipeline_indirect(const struct mfcs_pipeline *p, unsigned i, unsigned *slot, unsigned *buffer, unsigned *id) {
    const struct mf_air_info *info = &p->stage.info;
    return mvk_indirect(info->indirect, info->indirect_count, i, slot, buffer, id);
}
int mfcs_pipeline_indirect_texture(const struct mfcs_pipeline *p, unsigned i, unsigned *slot, unsigned *buffer,
                                   unsigned *id) {
    const struct mf_air_info *info = &p->stage.info;
    return mvk_indirect(info->indirect_texture, info->indirect_texture_count, i, slot, buffer, id);
}
int mfcs_pipeline_indirect_sampler(const struct mfcs_pipeline *p, unsigned i, unsigned *slot, unsigned *buffer,
                                   unsigned *id) {
    const struct mf_air_info *info = &p->stage.info;
    return mvk_indirect(info->indirect_sampler, info->indirect_sampler_count, i, slot, buffer, id);
}
uint32_t mfcs_pipeline_lists(const struct mfcs_pipeline *p) {
    return p->stage.info.list_mask;
}
void mfcs_pipeline_set_exact_sampling(struct mfcs_pipeline *p, uint32_t mask) {
    (void)p, (void)mask; /* the A690 filters these formats in more than 16 bits */
}
