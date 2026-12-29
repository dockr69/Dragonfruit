/* SIMD-group functions of a kernel. Apple's GPUs have SIMD-groups of 32 threads, and programs count on it. The A690's
 * subgroups are larger (64), so one holds two SIMD-groups: SIMD-group k of a subgroup is its lanes k * 32 to
 * k * 32 + 31, and what works across a subgroup is kept within those. */
#include "air_vk.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

static bool across_lanes(const nir_intrinsic_instr *i) {
    switch (i->intrinsic) {
    case nir_intrinsic_load_subgroup_id:
    case nir_intrinsic_load_subgroup_invocation:
    case nir_intrinsic_load_subgroup_size:
    case nir_intrinsic_load_num_subgroups:
    case nir_intrinsic_elect:
    case nir_intrinsic_vote_any:
    case nir_intrinsic_vote_all:
    case nir_intrinsic_ballot:
    case nir_intrinsic_reduce:
    case nir_intrinsic_inclusive_scan:
    case nir_intrinsic_exclusive_scan:
    case nir_intrinsic_read_first_invocation:
    case nir_intrinsic_shuffle:
    case nir_intrinsic_shuffle_xor:
    case nir_intrinsic_shuffle_up:
    case nir_intrinsic_shuffle_down:
        return true;
    default:
        return false;
    }
}
bool air_vk_simd(const nir_shader *s, bool *ballot) {
    bool any = false;
    nir_foreach_block(block, nir_shader_get_entrypoint((nir_shader *)s)) nir_foreach_instr(in, block) {
        if (in->type != nir_instr_type_intrinsic) continue;
        const nir_intrinsic_instr *i = nir_instr_as_intrinsic(in);
        any |= across_lanes(i);
        if (ballot) *ballot |= i->intrinsic == nir_intrinsic_ballot;
    }
    return any;
}
struct lanes {
    uint32_t n, subgroup; /* lanes of a SIMD-group and of a subgroup */
    uint32_t threads;     /* of a threadgroup */
};
/* The lane of the subgroup where this thread's SIMD-group begins */
static nir_def *first_lane(nir_builder *b, const struct lanes *l) {
    return nir_iand_imm(b, nir_load_subgroup_invocation(b), ~(uint64_t)(l->n - 1));
}
/* The active threads of the SIMD-group with 'x', a bit each */
static nir_def *ballot(nir_builder *b, const struct lanes *l, nir_def *x) {
    nir_def *all = nir_ballot(b, 4, 32, x), *first = first_lane(b, l);
    nir_def *word = nir_vector_extract(b, all, nir_ushr_imm(b, first, 5));
    if (l->n == 32) return word;
    return nir_iand_imm(b, nir_ushr(b, word, nir_iand_imm(b, first, 31)), (1u << l->n) - 1);
}
/* A reduction or a scan of the whole subgroup for each of its SIMD-groups, in which the other lanes change nothing:
 * the driver has fast code for these, and none for a part of a subgroup. */
static nir_def *reduction(nir_builder *b, const struct lanes *l, const nir_intrinsic_instr *i) {
    const nir_op op = nir_intrinsic_reduction_op(i);
    nir_def *x = i->src[0].ssa, *which = nir_udiv_imm(b, nir_load_subgroup_invocation(b), l->n), *r = NULL;
    nir_const_value same = nir_alu_binop_identity(op, x->bit_size);
    nir_def *nothing = nir_build_imm(b, 1, x->bit_size, &same);
    for (uint32_t k = 0; k < l->subgroup / l->n; k++) {
        nir_def *mine = nir_ieq_imm(b, which, k), *v = nir_bcsel(b, mine, x, nothing);
        if (i->intrinsic == nir_intrinsic_reduce)
            v = nir_reduce(b, v, .reduction_op = op);
        else if (i->intrinsic == nir_intrinsic_inclusive_scan)
            v = nir_inclusive_scan(b, v, .reduction_op = op);
        else
            v = nir_exclusive_scan(b, v, .reduction_op = op);
        r = r ? nir_bcsel(b, mine, v, r) : v;
    }
    return r;
}
static bool simd_group(nir_builder *b, nir_intrinsic_instr *i, void *data) {
    const struct lanes *l = data;
    const uint32_t groups = l->subgroup / l->n;
    b->cursor = nir_before_instr(&i->instr);
    nir_def *r;
    switch (i->intrinsic) {
    case nir_intrinsic_load_subgroup_size:
        r = nir_imm_int(b, (int)l->n);
        break;
    case nir_intrinsic_load_num_subgroups:
        r = nir_imm_int(b, (int)DIV_ROUND_UP(l->threads, l->n));
        break;
    case nir_intrinsic_load_subgroup_invocation:
        r = nir_iand_imm(b, nir_load_subgroup_invocation(b), l->n - 1);
        break;
    case nir_intrinsic_load_subgroup_id:
        r = nir_iadd(b, nir_imul_imm(b, nir_load_subgroup_id(b), groups),
                     nir_udiv_imm(b, nir_load_subgroup_invocation(b), l->n));
        break;
    case nir_intrinsic_ballot:
        r = ballot(b, l, i->src[0].ssa);
        break;
    case nir_intrinsic_vote_any:
        r = nir_ine_imm(b, ballot(b, l, i->src[0].ssa), 0);
        break;
    case nir_intrinsic_vote_all:
        r = nir_ieq_imm(b, ballot(b, l, nir_inot(b, i->src[0].ssa)), 0);
        break;
    case nir_intrinsic_elect:
        r = nir_ieq(b, nir_iand_imm(b, nir_load_subgroup_invocation(b), l->n - 1),
                    nir_find_lsb(b, ballot(b, l, nir_imm_true(b))));
        break;
    case nir_intrinsic_read_first_invocation:
        r = nir_shuffle(b, i->src[0].ssa,
                        nir_iadd(b, first_lane(b, l), nir_find_lsb(b, ballot(b, l, nir_imm_true(b)))));
        break;
    case nir_intrinsic_shuffle:
        /* never the lanes of another SIMD-group */
        r = nir_shuffle(b, i->src[0].ssa,
                        nir_iadd(b, first_lane(b, l), nir_iand_imm(b, i->src[1].ssa, l->n - 1)));
        break;
    case nir_intrinsic_reduce:
        if (nir_intrinsic_cluster_size(i)) return false; /* a quad: four neighbours in any case */
        FALLTHROUGH;
    case nir_intrinsic_inclusive_scan:
    case nir_intrinsic_exclusive_scan:
        if (groups == 1) return false;
        r = reduction(b, l, i);
        break;
    default:
        return false; /* shuffles by a distance: beyond the SIMD-group Metal defines no result */
    }
    nir_def_replace(&i->def, r);
    return true;
}
void air_vk_lower_simd(nir_shader *s, uint32_t lanes, uint32_t subgroup) {
    struct lanes l = {lanes, subgroup,
                      s->info.workgroup_size[0] * s->info.workgroup_size[1] * s->info.workgroup_size[2]};
    NIR_PASS(_, s, nir_lower_subgroups,
             &(nir_lower_subgroups_options){.ballot_components = 4, .ballot_bit_size = 32, .lower_to_scalar = true});
    NIR_PASS(_, s, nir_shader_intrinsics_pass, simd_group, nir_metadata_control_flow, &l);
}
