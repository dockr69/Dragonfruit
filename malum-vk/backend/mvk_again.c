/* Counts the passes that go on where the pass before them ended: the same targets, all of them loaded. They could be
 * one pass, which saves a tiling GPU a store and a load of each target. 'again_together': no job ran in between
 * either, so nothing else has to change. An upper bound: a pass that samples what the one before it drew counts too. */
#include "mvk.h"

static struct {
    pthread_mutex_t lock;
    struct mfrp_attachment at[MFRP_MAX_RTS + 2];
    uint32_t width, height, layers;
    uint64_t jobs;
} before = {.lock = PTHREAD_MUTEX_INITIALIZER};

static bool same(const struct mfrp_attachment *a, const struct mfrp_attachment *b) {
    if (!a->handle || !a->pixel_format) return !b->handle || !b->pixel_format;
    return a->handle == b->handle && a->va == b->va && a->offset == b->offset && a->pixel_format == b->pixel_format &&
           a->width == b->width && a->height == b->height && a->pitch == b->pitch;
}
void mvk_again_count(const struct mfrp_pass_desc *d) {
    struct mfrp_attachment at[MFRP_MAX_RTS + 2] = {[MFRP_MAX_RTS] = d->depth, [MFRP_MAX_RTS + 1] = d->stencil};
    memcpy(at, d->color, sizeof d->color);
    const uint32_t layers = d->layers > 1 ? d->layers : 1;
    bool any = false, again = d->samples <= 1;
    pthread_mutex_lock(&before.lock);
    again = again && before.width == d->width && before.height == d->height && before.layers == layers;
    for (unsigned i = 0; i < MFRP_MAX_RTS + 2; i++) {
        again = again && same(&at[i], &before.at[i]);
        if (!at[i].handle || !at[i].pixel_format) continue;
        any = true;
        again = again && at[i].load == 1;
    }
    const uint64_t jobs = __atomic_load_n(&mvk_stats.jobs, __ATOMIC_RELAXED);
    if (any && again) {
        MVK_COUNT(again, 1);
        if (before.jobs == jobs) MVK_COUNT(again_together, 1);
    }
    memcpy(before.at, at, sizeof at);
    before.width = d->samples <= 1 ? d->width : 0; /* nothing goes on after four samples per pixel */
    before.height = d->height;
    before.layers = layers;
    before.jobs = jobs;
    pthread_mutex_unlock(&before.lock);
}
