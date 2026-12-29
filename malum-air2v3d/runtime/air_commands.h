// SPDX-License-Identifier: MIT
// render_command and compute_command: what a kernel encodes into an indirect command buffer (air_command_layout.h).
#pragma once

#include "air_command_layout.h"
#include "compiler/nir/nir_builder.h"

/* An argument of a command function: a value, or a pointer into the buffer bound at 'binding' */
struct air_command_arg {
    nir_def *value; /* a pointer: the offset */
    int binding;    /* -1: a value */
};
static inline nir_def *air_list_load(nir_builder *b, unsigned list, nir_def *word) {
    return nir_load_ssbo(b, 1, 32, nir_imm_int(b, (int)list), nir_ishl_imm(b, word, 2), .align_mul = 4,
                         .align_offset = 0);
}
static inline void air_list_store(nir_builder *b, unsigned list, nir_def *word, nir_def *v) {
    nir_store_ssbo(b, v, nir_imm_int(b, (int)list), nir_ishl_imm(b, word, 2), .write_mask = 1, .align_mul = 4,
                   .align_offset = 0);
    b->shader->info.writes_memory = true;
}
/* The function 'name' (after "air.") for command 'at' of the list bound at 'list'; 'a': its other arguments.
 * Returns why it cannot be done, or NULL. */
static inline const char *air_command(nir_builder *b, const char *name, unsigned list, nir_def *at,
                                      const struct air_command_arg *a, unsigned n) {
    const bool draws = strstr(name, "_render_command") != NULL;
    if (!strncmp(name, "set_barrier_", 12) || !strncmp(name, "clear_barrier_", 14))
        return NULL; /* the commands run one after the other */
    nir_def *header[MF_LIST_HEADER];
    for (int i = 0; i < MF_LIST_HEADER; i++)
        header[i] = air_list_load(b, list, nir_imm_int(b, i));
    nir_def *record =
        nir_iadd_imm(b, nir_imul(b, nir_umin(b, at, header[MF_LIST_COUNT]), header[MF_LIST_WORDS]), MF_LIST_HEADER);
    nir_def *resets_at = nir_iadd_imm(b, record, MF_COMMAND_RESETS), *resets = air_list_load(b, list, resets_at);
    nir_def *tag = nir_ishl_imm(b, resets, 8);
    if (!strncmp(name, "reset_", 6)) {
        air_list_store(b, list, resets_at, nir_iadd_imm(b, resets, 1));
        return NULL;
    }
    const bool vertex = !strncmp(name, "set_vertex_buffer_", 18), kernel = !strncmp(name, "set_kernel_buffer_", 18),
               fragment = !strncmp(name, "set_fragment_buffer_", 20);
    if ((vertex || kernel) ? n == 3 : fragment && n == 2) {
        if (a[0].binding < 0) return "a buffer of an indirect command that is not one of the kernel's";
        nir_def *slots = header[MF_LIST_SLOTS], *fragment_slots = header[MF_LIST_FRAGMENT_SLOTS];
        nir_def *slot = a[n - 1].value, *end = nir_iadd(b, slots, fragment_slots);
        slot = nir_bcsel(b, nir_ult(b, slot, fragment ? fragment_slots : slots),
                         fragment ? nir_iadd(b, slots, slot) : slot, end);
        nir_def *to =
            nir_iadd_imm(b, nir_iadd(b, record, nir_imul_imm(b, slot, MF_BUFFER_WORDS)), MF_COMMAND_BUFFERS);
        air_list_store(b, list, nir_iadd_imm(b, to, MF_BUFFER_OFFSET), a[0].value);
        air_list_store(b, list, nir_iadd_imm(b, to, MF_BUFFER_STRIDE),
                       fragment ? nir_imm_int(b, -1) : nir_u2u32(b, a[1].value));
        air_list_store(b, list, nir_iadd_imm(b, to, MF_BUFFER_SET), nir_iadd_imm(b, tag, 1 + a[0].binding));
        return NULL;
    }
    nir_def *v[8] = {NULL};
    unsigned kind, count = 0;
    if (draws && !strncmp(name, "draw_primitives_", 16) && n == 5) {
        /* primitive, start, count, instances, base instance */
        kind = MF_COMMAND_DRAW;
        for (; count < n; count++)
            v[count] = a[count].value;
    } else if (draws && !strncmp(name, "draw_indexed_primitives_", 24) && n == 6) {
        /* primitive, count, indices, instances, base vertex, base instance */
        if (a[2].binding < 0) return "indices of an indirect command that are not in one of the kernel's buffers";
        kind = MF_COMMAND_INDEXED;
        v[0] = a[0].value;
        v[1] = a[1].value;
        v[2] = nir_imm_int(b, 1 + a[2].binding);
        v[3] = a[2].value;
        v[4] = a[3].value;
        v[5] = a[4].value;
        v[6] = a[5].value;
        const size_t len = strlen(name);
        v[7] = nir_imm_int(b, len > 3 && !strcmp(name + len - 3, "i32"));
        count = 8;
    } else if (!draws && !strncmp(name, "concurrent_dispatch_", 20) && n == 2) {
        kind = !strncmp(name + 20, "threads_", 8) ? MF_COMMAND_THREADS : MF_COMMAND_GROUPS;
        for (; count < 6; count++)
            v[count] = nir_channel(b, a[count / 3].value, count % 3);
    } else {
        return "not supported in an indirect command buffer that a kernel fills";
    }
    for (unsigned i = 0; i < count; i++)
        air_list_store(b, list, nir_iadd_imm(b, record, MF_COMMAND_VALUES + (int)i), nir_u2u32(b, v[i]));
    air_list_store(b, list, nir_iadd_imm(b, record, MF_COMMAND_KIND), nir_iadd_imm(b, tag, kind));
    return NULL;
}
