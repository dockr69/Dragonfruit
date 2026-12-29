/* Metal's tessellation in Vulkan's stages. The post-tessellation vertex function is the evaluation shader
 * (air_patch.c). Before it: a vertex shader that fetches one control point, [[stage_in]], and a control shader that
 * passes the points on and reads the patch's factors, half floats as Metal lays them out, from set 2.
 * Factors are limited here because maxTessellationFactor is the pipeline's; a patch with an edge factor that is not
 * above 0 is dropped by both APIs. */
#include "mvk.h"
#include <stddef.h>
#include "compiler/nir/nir_builder.h"

/* MTLTessellationPartitionMode, MTLTessellationFactorStepFunction */
enum { PARTITION_POW2, PARTITION_INTEGER, PARTITION_ODD, PARTITION_EVEN };
enum { STEP_CONSTANT, STEP_PER_PATCH };
/* MTLVertexStepFunction */
enum { VERTEX_CONSTANT = 0, VERTEX_PER_PATCH = 3, VERTEX_PER_CONTROL_POINT = 4 };
struct push {
    uint32_t at; /* of the first patch's factors in the bound range */
    float scale;
    uint32_t first; /* patchStart */
};

/* Metal's [[patch_id]] counts from patchStart, the primitive's number in Vulkan from 0 */
static bool from_start(nir_builder *b, nir_intrinsic_instr *i, void *data) {
    (void)data;
    if (i->intrinsic != nir_intrinsic_load_primitive_id) return false;
    b->cursor = nir_after_instr(&i->instr);
    nir_def *first = nir_load_push_constant(b, 1, 32, nir_imm_int(b, offsetof(struct push, first)), .base = 0,
                                            .range = sizeof(struct push));
    nir_def *id = nir_iadd(b, &i->def, first);
    nir_def_rewrite_uses_after(&i->def, id);
    return true;
}
static void copy(nir_builder *b, nir_deref_instr *to, nir_deref_instr *from) {
    nir_def *v = nir_load_deref(b, from);
    nir_store_deref(b, to, v, nir_component_mask(v->num_components));
}
static nir_variable *io(nir_shader *s, nir_variable_mode mode, const struct glsl_type *t, int location) {
    nir_variable *v = nir_variable_create(s, mode, t, "point");
    v->data.location = location;
    if (glsl_base_type_is_integer(glsl_get_base_type(glsl_without_array(t))))
        v->data.interpolation = INTERP_MODE_FLAT;
    return v;
}
static nir_shader *vertex_shader(const nir_shader *evaluation) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, evaluation->options, "patch points");
    nir_foreach_shader_in_variable(in, evaluation) {
        const struct glsl_type *t = glsl_get_array_element(in->type);
        const int attribute = in->data.location - VARYING_SLOT_VAR0;
        nir_variable *from = io(b.shader, nir_var_shader_in, t, VERT_ATTRIB_GENERIC0 + attribute),
                     *to = io(b.shader, nir_var_shader_out, t, in->data.location);
        copy(&b, nir_build_deref_var(&b, to), nir_build_deref_var(&b, from));
    }
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
    return b.shader;
}
static void tess_info(nir_shader *s, const struct mfrp_pipeline *p) {
    const struct mfrp_tessellation *t = &p->d.tess;
    s->info.tess._primitive_mode =
        p->stage[0].info.patch == MF_AIR_PATCH_QUAD ? TESS_PRIMITIVE_QUADS : TESS_PRIMITIVE_TRIANGLES;
    s->info.tess.spacing = t->partition <= PARTITION_INTEGER ? TESS_SPACING_EQUAL
                           : t->partition == PARTITION_ODD   ? TESS_SPACING_FRACTIONAL_ODD
                                                             : TESS_SPACING_FRACTIONAL_EVEN;
    /* the tessellator's domain has its origin where Vulkan's has, and the back end's viewport is turned over */
    s->info.tess.ccw = t->winding == 0;
}
/* the largest factor: Metal's fractional odd partitioning ends one below the limit */
static float limit(const struct mfrp_tessellation *t) {
    return (float)(t->partition == PARTITION_ODD && t->max > 1 ? t->max - 1 : t->max);
}
/* the next power of two, for 64 at most */
static nir_def *power(nir_builder *b, nir_def *x) {
    nir_def *p = nir_imm_float(b, 1);
    for (unsigned i = 0; i < 6; i++)
        p = nir_bcsel(b, nir_flt(b, p, x), nir_fmul_imm(b, p, 2), p);
    return p;
}
static nir_shader *control_shader(const struct mfrp_pipeline *p, unsigned points) {
    const nir_shader *evaluation = p->stage[0].nir;
    const bool quad = p->stage[0].info.patch == MF_AIR_PATCH_QUAD;
    nir_builder builder =
        nir_builder_init_simple_shader(MESA_SHADER_TESS_CTRL, evaluation->options, "patch factors");
    nir_builder *b = &builder;
    nir_shader *s = b->shader;
    s->info.tess.tcs_vertices_out = points;
    tess_info(s, p);
    nir_def *point = nir_load_invocation_id(b);
    nir_foreach_shader_in_variable(in, evaluation) {
        const struct glsl_type *t = glsl_array_type(glsl_get_array_element(in->type), points, 0);
        nir_variable *from = io(s, nir_var_shader_in, t, in->data.location),
                     *to = io(s, nir_var_shader_out, t, in->data.location);
        copy(b, nir_build_deref_array(b, nir_build_deref_var(b, to), point),
             nir_build_deref_array(b, nir_build_deref_var(b, from), point));
    }
    nir_def *index = nir_vulkan_resource_index(b, 3, 32, nir_imm_int(b, 0), .desc_set = 2, .binding = 0,
                                               .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    nir_def *buffer = nir_trim_vector(
        b, nir_load_vulkan_descriptor(b, 3, 32, index, .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER), 2);
    nir_def *push =
        nir_load_push_constant(b, 3, 32, nir_imm_int(b, 0), .base = 0, .range = sizeof(struct push));
    nir_def *record = p->d.tess.step == STEP_CONSTANT
                          ? nir_imm_int(b, 0)
                          : nir_iadd(b, nir_channel(b, push, 2), nir_load_primitive_id(b));
    /* MTLTriangleTessellationFactorsHalf: 3 edges, 1 inside; MTLQuadTessellationFactorsHalf: 4 and 2 */
    nir_def *at = nir_iadd(b, nir_channel(b, push, 0), nir_imul_imm(b, record, quad ? 12 : 8));
    nir_def *words = nir_load_ssbo(b, quad ? 3 : 2, 32, buffer, at, .align_mul = 4,
                                   .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
    const unsigned edges = quad ? 4 : 3, insides = quad ? 2 : 1;
    nir_variable *outer = nir_variable_create(s, nir_var_shader_out, glsl_array_type(glsl_float_type(), 4, 0),
                                              "outer"),
                 *inner = nir_variable_create(s, nir_var_shader_out, glsl_array_type(glsl_float_type(), 2, 0),
                                              "inner");
    outer->data.location = VARYING_SLOT_TESS_LEVEL_OUTER;
    inner->data.location = VARYING_SLOT_TESS_LEVEL_INNER;
    outer->data.patch = inner->data.patch = outer->data.compact = inner->data.compact = true;
    for (unsigned i = 0; i < 6; i++) {
        const unsigned half = i < 4 ? i : edges + i - 4;
        nir_def *level = nir_imm_float(b, 0);
        if (i < 4 ? i < edges : i - 4 < insides) {
            nir_def *word = nir_channel(b, words, half / 2);
            nir_def *factor = nir_f2f32(b, half & 1 ? nir_unpack_32_2x16_split_y(b, word)
                                                    : nir_unpack_32_2x16_split_x(b, word));
            factor = nir_fmul(b, factor, nir_channel(b, push, 1));
            /* not fmin alone: it would give a NaN the limit */
            nir_def *limited = nir_fmin(b, factor, nir_imm_float(b, limit(&p->d.tess)));
            if (p->d.tess.partition == PARTITION_POW2) limited = power(b, limited);
            level = nir_bcsel(b, nir_fgt_imm(b, factor, 0), limited, nir_imm_float(b, 0));
        }
        nir_variable *to = i < 4 ? outer : inner;
        nir_store_deref(b, nir_build_deref_array_imm(b, nir_build_deref_var(b, to), i < 4 ? i : i - 4), level,
                        1);
    }
    nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
    return s;
}
bool mvk_tess_prepare(struct mfrp_pipeline *p, char *err, size_t err_size) {
    const struct mfrp_tessellation *t = &p->d.tess;
    const struct mf_air_info *info = &p->stage[0].info;
    if (!gpu.tessellation) return mvk_fail(err, err_size, "the GPU driver has no tessellation");
    if (t->partition > PARTITION_EVEN)
        return mvk_fail(err, err_size, "tessellation partition mode %u", t->partition);
    if (t->step > STEP_PER_PATCH)
        return mvk_fail(err, err_size,
                        "tessellation factor step function %u is not supported (constant and per patch are)",
                        t->step);
    if (t->index_type) return mvk_fail(err, err_size, "indexed control points are not supported");
    if (t->format)
        return mvk_fail(err, err_size, "tessellation factor format %u is not supported", t->format);
    if (!t->max || t->max > 64) return mvk_fail(err, err_size, "a maxTessellationFactor of %u", t->max);
    if (t->partition == PARTITION_POW2 && t->max & (t->max - 1))
        return mvk_fail(err, err_size,
                        "maxTessellationFactor %u: it must be a power of two with pow2 partitioning", t->max);
    if (t->partition > PARTITION_INTEGER && t->max & 1)
        return mvk_fail(err, err_size,
                        "maxTessellationFactor %u: it must be even with fractional partitioning", t->max);
    for (unsigned i = 0; i < MFRP_MAX_ATTRS; i++) {
        if (!(info->vertex_input_mask >> i & 1)) continue;
        const uint8_t step = p->d.layout[p->d.attr[i].buffer].step_function;
        if (step == VERTEX_PER_PATCH)
            return mvk_fail(err, err_size, "vertex attribute %u: per-patch data is not supported", i);
        if (step != VERTEX_PER_CONTROL_POINT && step != VERTEX_CONSTANT)
            return mvk_fail(err, err_size, "vertex attribute %u: step function %u in a patch pipeline", i,
                            step);
    }
    /* without control points a patch is one vertex that nothing reads */
    const unsigned points = info->patch_points ? info->patch_points : 1;
    p->patch[0] = vertex_shader(p->stage[0].nir);
    p->patch[1] = control_shader(p, points);
    tess_info(p->stage[0].nir, p);
    nir_shader_intrinsics_pass(p->stage[0].nir, from_start, nir_metadata_control_flow, NULL);
    return true;
}
static uint32_t record_size(const struct mfrp_pipeline *p) {
    return p->stage[0].info.patch == MF_AIR_PATCH_QUAD ? 12 : 8;
}
static uint32_t points_of(const struct mfrp_pipeline *p) {
    return p->stage[0].info.patch_points ? p->stage[0].info.patch_points : 1;
}
/* the bytes of factors the draw reads; the sum of two 32-bit numbers times 12 fits */
static uint64_t factor_bytes(const struct mfrp_pipeline *p, const struct mfrp_draw *dr) {
    const uint64_t records =
        p->d.tess.step == STEP_CONSTANT ? 1 : (uint64_t)dr->vertex_start + dr->vertex_count;
    return records * record_size(p);
}
bool mvk_tess_fits(const struct mfrp_pipeline *p, const struct mfcs_buffer *factors,
                   const struct mfrp_draw *dr, char *err, size_t err_size) {
    if (((uint64_t)dr->vertex_start + dr->vertex_count) * points_of(p) > UINT32_MAX)
        return mvk_fail(err, err_size, "%s: too many patches", p->name);
    if (!factors->handle) return mvk_fail(err, err_size, "%s: no tessellation factor buffer is set", p->name);
    /* 'size' is what the MTLBuffer has from the offset on; its memory may go on */
    if (factors->offset % 4 || factor_bytes(p, dr) > factors->size)
        return mvk_fail(err, err_size,
                        "%s: the tessellation factor buffer at %u has %u bytes, the draw reads %llu", p->name,
                        factors->offset, factors->size, (unsigned long long)factor_bytes(p, dr));
    return true;
}
bool mvk_tess_draw(struct mvk_use *u, VkCommandBuffer cb, const struct mvk_variant *v,
                   const struct mfrp_pipeline *p, VkBuffer factors, uint64_t at, float scale,
                   const struct mfrp_draw *dr, char *err, size_t err_size) {
    const uint32_t points = points_of(p);
    const uint64_t need = factor_bytes(p, dr);
    VkDescriptorSet set = mvk_set_get(u, v->patch_set);
    if (!set) return mvk_fail(err, err_size, "%s: no memory for the tessellation factors", p->name);
    const uint64_t aligned = at & ~(uint64_t)255; /* more than any GPU asks for */
    const struct push push = {(uint32_t)(at - aligned), p->d.tess.scaled ? scale : 1, dr->vertex_start};
    const VkDescriptorBufferInfo bi = {factors, aligned, at - aligned + need};
    vk.UpdateDescriptorSets(
        gpu.dev, 1,
        &(VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi},
        0, NULL);
    vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, v->layout, 2, 1, &set, 0, NULL);
    vk.CmdPushConstants(cb, v->layout, MVK_PATCH_STAGES, 0, sizeof push, &push);
    vk.CmdDraw(cb, dr->vertex_count * points, 1, dr->vertex_start * points, 0);
    return true;
}
