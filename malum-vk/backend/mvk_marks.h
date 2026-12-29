/* On which buffers kept images may lie, for what is asked at every binding of every draw: "no" is certain, "yes" has
 * to be looked up. Game geometry never has one, and looking through all images took a tenth of Minecraft's time. */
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
    m->bits[mvk_mark(buffer) / 64] |= 1ull << mvk_mark(buffer) % 64;
}
/* No image overlaps the buffer. Never said of a surface: two buffers may be one (mvk_bo.id) */
static inline bool mvk_marks_none(const struct mvk_marks *m, uint64_t buffer, uint32_t surface) {
    return !surface && !(m->bits[mvk_mark(buffer) / 64] >> mvk_mark(buffer) % 64 & 1);
}
