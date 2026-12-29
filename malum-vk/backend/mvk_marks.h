/* On which buffers kept images may lie, for what is asked at every binding of every draw: "no" is certain, "yes" has
 * to be looked up. Game geometry never has one, and looking through all images took a tenth of Minecraft's time.
 * Changed with the batch's lock held, read also without it: whoever draws and whoever binds take turns by themselves. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct mvk_marks {
    uint64_t bits[16];
};
static inline unsigned mvk_mark(uint64_t buffer) {
    return (unsigned)(buffer * 0x9e3779b97f4a7c15ull >> 54);
}
static inline void mvk_marks_add(struct mvk_marks *m, uint64_t buffer) {
    __atomic_fetch_or(&m->bits[mvk_mark(buffer) / 64], 1ull << mvk_mark(buffer) % 64, __ATOMIC_RELEASE);
}
/* All at once, so that nobody reads marks that are still being collected */
static inline void mvk_marks_set(struct mvk_marks *m, const struct mvk_marks *to) {
    for (unsigned i = 0; i < 16; i++)
        __atomic_store_n(&m->bits[i], to->bits[i], __ATOMIC_RELEASE);
}
/* No image overlaps the buffer. Never said of a surface: two buffers may be one (mvk_bo.id) */
static inline bool mvk_marks_none(const struct mvk_marks *m, uint64_t buffer, uint32_t surface) {
    return !surface && !(__atomic_load_n(&m->bits[mvk_mark(buffer) / 64], __ATOMIC_ACQUIRE) >> mvk_mark(buffer) % 64 & 1);
}
