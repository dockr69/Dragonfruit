/* How a kernel leaves the commands it encodes in an indirect command buffer: 32-bit words, written by the translated
 * kernel (air_commands.h) and read by the CPU after the dispatch (malum-metal/plugin/kernel_arguments.inc). A buffer
 * is named by the kernel's own binding, not by its address, so a list cannot name memory the kernel was not given. */
#pragma once
enum {
    /* the list: these words, then 'count' records of 'words' words and one more for commands beyond the end */
    MF_LIST_WORDS,
    MF_LIST_COUNT,
    MF_LIST_SLOTS, /* buffers of a command: vertex or kernel, */
    MF_LIST_FRAGMENT_SLOTS, /* and fragment */
    MF_LIST_HEADER,
    /* a record: */
    MF_COMMAND_KIND = 0, /* MF_COMMAND_NONE ...; the kernel set nothing: 0 */
    MF_COMMAND_RESETS,   /* how often the kernel reset the command: what it set before does not count */
    MF_COMMAND_VALUES,   /* 8 words by kind, see below */
    MF_COMMAND_BUFFERS = MF_COMMAND_VALUES + 8,
    /* a buffer, one more than there are for numbers beyond the end */
    MF_BUFFER_SET = 0, /* (resets << 8) + 1 + binding; 0: not set */
    MF_BUFFER_OFFSET,
    MF_BUFFER_STRIDE, /* ~0: none */
    MF_BUFFER_WORDS,
};
/* MF_COMMAND_KIND holds one of these and the resets before it, as MF_BUFFER_SET does */
enum {
    MF_COMMAND_NONE,
    MF_COMMAND_DRAW,    /* primitive, start, count, instances, base instance */
    MF_COMMAND_INDEXED, /* primitive, count, 1 + binding of the indices, their offset, instances, base vertex, base
                         * instance, 0: 16 bits or 1: 32 bits */
    MF_COMMAND_GROUPS,  /* threadgroups (3), threads per threadgroup (3) */
    MF_COMMAND_THREADS, /* threads (3), threads per threadgroup (3) */
};
