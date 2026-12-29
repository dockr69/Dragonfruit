/* air_patch.c - see air_patch.h. */
#include "air_patch.h"

#include <string.h>

static const char *string_of(LLVMValueRef v) {
    unsigned len;
    return v && LLVMIsAMDString(v) ? LLVMGetMDString(v, &len) : NULL;
}
/* the operands of a node, at most 'max'; 0: not a node, or more than that */
static unsigned operands(LLVMValueRef node, LLVMValueRef *ops, unsigned max) {
    if (!node || !LLVMIsAMDNode(node)) return 0;
    const unsigned n = LLVMGetMDNodeNumOperands(node);
    if (n > max) return 0;
    LLVMGetMDNodeOperands(node, ops);
    return n;
}
static int64_t integer(LLVMValueRef v, int64_t otherwise) {
    return v && LLVMIsAConstantInt(v) ? LLVMConstIntGetSExtValue(v) : otherwise;
}

const char *mf_air_patch_node(LLVMValueRef node, uint8_t *type, uint8_t *points) {
    *type = 0;
    *points = 0;
    LLVMValueRef top[8], ops[8];
    const unsigned n = operands(node, top, 8);
    for (unsigned i = 3; i < n; i++) {
        const unsigned m = operands(top[i], ops, 8);
        const char *what = m ? string_of(ops[0]) : NULL;
        if (!what || strcmp(what, "air.patch")) continue;
        const char *shape = m > 1 ? string_of(ops[1]) : NULL;
        *type = !shape                       ? 0
                : !strcmp(shape, "triangle") ? MF_AIR_PATCH_TRIANGLE
                : !strcmp(shape, "quad")     ? MF_AIR_PATCH_QUAD
                                             : 0;
        if (!*type) return "a patch that is neither a triangle nor a quad";
        if (m == 2) return NULL;
        const char *counted = string_of(ops[2]);
        const int64_t count = m == 4 ? integer(ops[3], -1) : -1;
        if (!counted || strcmp(counted, "air.patch_control_point") || count < 1 || count > 32)
            return "a patch with an unknown number of control points";
        *points = (uint8_t)count;
    }
    return NULL;
}

const char *mf_air_patch_points(struct mf_air_patch *p, nir_shader *s, LLVMValueRef *ops, unsigned n,
                                unsigned points, uint32_t *mask, uint8_t components[16],
                                const struct glsl_type *(*type_of)(LLVMTypeRef)) {
    static const char malformed[] = "a control point argument that is not understood";
    LLVMValueRef by[2];
    if (p->read) return "more than one control point argument";
    if (!points) return "control points without their number";
    if (n < 4 || operands(ops[2], by, 2) != 2 || !string_of(by[0]) ||
        strcmp(string_of(by[0]), "air.patch_control_point_function"))
        return malformed;
    LLVMValueRef fn = by[1];
    if (!fn || !LLVMIsAFunction(fn)) return malformed;
    LLVMTypeRef ret = LLVMGetReturnType(LLVMGlobalGetValueType(fn));
    if (LLVMGetTypeKind(ret) != LLVMStructTypeKind || LLVMCountStructElementTypes(ret) != n - 3 ||
        n - 3 > MF_AIR_PATCH_MEMBERS)
        return "control points of more than 16 members, or of a kind that is not understood";
    for (unsigned i = 0; i < n - 3; i++) {
        LLVMValueRef m[12];
        const unsigned k = operands(ops[3 + i], m, 12);
        const char *what = k > 1 ? string_of(m[0]) : NULL;
        const int64_t at = k > 1 ? integer(m[1], -1) : -1;
        const struct glsl_type *t = type_of(LLVMStructGetTypeAtIndex(ret, i));
        if (!what || strcmp(what, "air.location_index") || at < 0 || at >= 16 || !t || *mask >> at & 1)
            return "a control point member that is not a plain [[attribute(n)]] below 16";
        nir_variable *v = nir_variable_create(s, nir_var_shader_in, glsl_array_type(t, points, 0), "point");
        v->data.location = VARYING_SLOT_VAR0 + (int)at;
        p->member[i] = v;
        *mask |= 1u << at;
        components[at] = (uint8_t)glsl_get_vector_elements(t);
    }
    p->members = n - 3;
    p->read = fn;
    return NULL;
}

void mf_air_patch_read(const struct mf_air_patch *p, nir_builder *b, nir_def *point, nir_def **member,
                       LLVMTypeRef *type) {
    LLVMTypeRef ret = LLVMGetReturnType(LLVMGlobalGetValueType(p->read));
    for (unsigned i = 0; i < p->members; i++) {
        member[i] = nir_load_deref(b, nir_build_deref_array(b, nir_build_deref_var(b, p->member[i]), point));
        type[i] = LLVMStructGetTypeAtIndex(ret, i);
    }
}
