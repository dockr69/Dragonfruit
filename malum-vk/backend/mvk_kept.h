/* The images the batch keeps (mvk_batch.c), for what else reads them (mvk_mips.c). All with the batch's lock held. */
#pragma once
#include "mvk.h"

/* x0, y0, x1, y1; empty: x0 >= x1 */
struct mvk_kept {
    struct mvk_image img;
    uint64_t lo, hi;  /* the bytes of the buffer the image copies */
    uint32_t surface; /* the buffer's surface id, or 0 */
    bool live, target;
    bool open;              /* a target of the pass being encoded */
    uint32_t valid[4];      /* the image has what memory has, or newer */
    uint32_t dirty[4];      /* newer than memory, from passes that have ended */
    uint32_t open_dirty[4]; /* from earlier segments of the pass being encoded */
    bool stays, touched;    /* touched: a pass of this batch draws into it */
    bool want;              /* memory gets what it lacks with the next submission */
    uint32_t behind[4];     /* newer than memory, from jobs that are submitted */
    uint64_t used;          /* batch.number */
    struct mvk_use own;     /* its image and buffer */
};

static inline bool empty(const uint32_t *b) {
    return b[0] >= b[2] || b[1] >= b[3];
}
static inline void join(uint32_t *to, const uint32_t *b) {
    if (empty(b)) return;
    if (empty(to)) {
        memcpy(to, b, 16);
        return;
    }
    if (b[0] < to[0]) to[0] = b[0];
    if (b[1] < to[1]) to[1] = b[1];
    if (b[2] > to[2]) to[2] = b[2];
    if (b[3] > to[3]) to[3] = b[3];
}
/* Two imports of one surface are two buffers: with the same surface they count as the same memory, all of it. */
static inline bool overlaps(const struct mvk_kept *k, VkBuffer buffer, uint32_t surface, uint64_t lo, uint64_t hi) {
    if (k->img.buffer == buffer) return lo < k->hi && k->lo < hi;
    return surface && k->surface == surface;
}
/* The array of them: 'count' entries, live or not */
struct mvk_kept *mvk_batch_images(unsigned *count);
/* The image gets what it lacks of 'box' from memory (in 'copy') and is in use now. */
void mvk_kept_read(VkCommandBuffer copy, struct mvk_kept *k, const uint32_t *box);
