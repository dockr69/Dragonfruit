/* air_patch.h - what the AIR of a post-tessellation vertex function ([[patch]]) says, for air2nir.c. It becomes a
 * tessellation evaluation shader whose per-vertex input [[attribute(n)]] is at VARYING_SLOT_VAR0 + n. */
#ifndef AIR_PATCH_H
#define AIR_PATCH_H
#include <stdbool.h>
#include <stdint.h>
#include <llvm-c/Core.h>

#include "compiler/nir/nir_builder.h"

#include "air2nir.h"

enum { MF_AIR_PATCH_MEMBERS = 16 };

/* The control point argument: patch_control_point<T>, read through a function AIR declares and does not define. */
struct mf_air_patch {
    LLVMValueRef read; /* that function: (i32 control point, ptr) -> a struct of the members */
    unsigned members;
    nir_variable *member[MF_AIR_PATCH_MEMBERS];
};

/* 'node' is the !air.vertex entry. A null type: an ordinary vertex function. points 0: no control points. A message:
 * a patch that cannot be translated. */
const char *mf_air_patch_node(LLVMValueRef node, uint8_t *type, uint8_t *points);
/* The argument's metadata (air.patch_control_point_input): makes the inputs. mask and components: by attribute. A
 * message: it cannot. 'type_of' gives the NIR type of a member, NULL for one that cannot be an input. */
const char *mf_air_patch_points(struct mf_air_patch *p, nir_shader *s, LLVMValueRef *ops, unsigned n,
                                unsigned points, uint32_t *mask, uint8_t components[16],
                                const struct glsl_type *(*type_of)(LLVMTypeRef));
/* A call of p->read: the members of the point as the inputs hold them (32 bits), and each one's AIR type */
void mf_air_patch_read(const struct mf_air_patch *p, nir_builder *b, nir_def *point, nir_def **member,
                       LLVMTypeRef *type);
#endif
