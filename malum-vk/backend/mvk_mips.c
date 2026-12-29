/* A mipmapped texture whose levels are drawn into one by one and which is then sampled with all of them: a game's
 * atlas of blocks, five passes of small quads a picture. The levels drawn into are images of the batch (mvk_batch.c),
 * the sampled texture is another image that stays (mvk_lasting.c), and gets from them what was drawn since it last had
 * it. Going through memory cost 2 to 2.5 ms of GPU time a picture.
 *
 * The sampled image holds what the texture holds, except in the boxes mvk_lasting.c notes for each level: draws into
 * a level note theirs there, any other write ends the image. A box is filled from the level's image if the batch still
 * has one, else from memory, which has been written back then. Memory is not written for sampling; the targets' images
 * stay newer than it, as for any other reader of them. */
#include "mvk.h"
#include "mvk_kept.h"

static uint32_t side(uint32_t v, unsigned level) {
    return v >> level ? v >> level : 1;
}
static uint64_t level_at(const struct mvk_image *w, unsigned l) {
    return w->base + (l ? w->t.level_offset[l] : w->t.offset);
}
static uint32_t level_pitch(const struct mvk_image *w, unsigned l) {
    return l ? w->t.level_pitch[l] : w->t.pitch;
}
int mvk_level_of(const struct mvk_image *whole, const struct mvk_image *part) {
    const struct mfcs_texture *w = &whole->t, *p = &part->t;
    if (part->buffer != whole->buffer || p->pixel_format != w->pixel_format || p->kind != MFCS_TEX_2D ||
        p->levels > 1 || p->layers > 1)
        return -1;
    for (unsigned l = 0; l < w->levels; l++)
        if (part->base + p->offset == level_at(whole, l) && p->pitch == level_pitch(whole, l) &&
            p->width == side(w->width, l) && p->height == side(w->height, l))
            return (int)l;
    return -1;
}
bool mvk_levels_hold(const struct mvk_image *whole, uint32_t levels, uint64_t at) {
    for (unsigned l = 0; l < whole->t.levels; l++)
        if (levels >> l & 1 && at >= level_at(whole, l) &&
            at < level_at(whole, l) + (uint64_t)level_pitch(whole, l) * side(whole->t.height, l))
            return true;
    return false;
}
/* Whether the levels can come from the targets' images: 'level' gets those. Not while a pass draws into one, nor if
 * memory lacks what some other kind of image has drawn there; then it is written back and read as before. */
static bool targets(const struct mfcs_texture *t, const struct mvk_bo *bo, uint64_t lo, uint64_t hi,
                    struct mvk_kept *level[MFCS_MAX_LEVELS]) {
    const struct mvk_format *f = mvk_format(t->pixel_format);
    struct mvk_image whole = {.t = *t, .buffer = bo->buffer};
    if (!bo->texture || t->levels < 2 || t->kind != MFCS_TEX_2D || t->layers > 1 || !f || f->block != 1 ||
        f->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !mvk_bo_at(bo, t->va, &whole.base))
        return false;
    unsigned n;
    struct mvk_kept *k = mvk_batch_images(&n);
    for (unsigned i = 0; i < n; i++, k++) {
        if (!k->live || !k->target || !overlaps(k, bo->buffer, bo->id, lo, hi)) continue;
        const int l = mvk_level_of(&whole, &k->img);
        if (l >= 0 && !k->open)
            level[l] = k;
        else if (k->open || !empty(k->dirty) || !empty(k->behind))
            return false;
    }
    return true;
}
bool mvk_mips_wanted(const struct mfcs_texture *t, const struct mvk_bo *bo, uint64_t lo, uint64_t hi) {
    struct mvk_kept *level[MFCS_MAX_LEVELS] = {0};
    return targets(t, bo, lo, hi, level);
}
static void from_target(VkCommandBuffer cb, const struct mvk_kept *k, const struct mvk_image *to, unsigned l,
                        const uint32_t *box) {
    const VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .srcOffset = {(int32_t)box[0], (int32_t)box[1], 0},
                           .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1},
                           .dstOffset = {(int32_t)box[0], (int32_t)box[1], 0},
                           .extent = {box[2] - box[0], box[3] - box[1], 1}};
    vk.CmdCopyImage(cb, k->img.image, VK_IMAGE_LAYOUT_GENERAL, to->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    MVK_COUNT(levels_copied, mvk_box_bytes(to, box));
}
static void from_memory(VkCommandBuffer cb, const struct mvk_image *to, unsigned l, const uint32_t *box) {
    const uint32_t pitch = level_pitch(to, l);
    const VkBufferImageCopy c = {level_at(to, l) + (uint64_t)pitch * box[1] + (uint64_t)to->f->bytes * box[0],
                                 pitch / to->f->bytes,
                                 0,
                                 {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1},
                                 {(int32_t)box[0], (int32_t)box[1], 0},
                                 {box[2] - box[0], box[3] - box[1], 1}};
    vk.CmdCopyBufferToImage(cb, to->buffer, to->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    MVK_COUNT(texture_in, mvk_box_bytes(to, box));
}
/* What 'box' says of each level, into 'to', from the level's target or from memory. What an earlier job in the queue
 * still reads of 'to' is read before this writes. */
static void bring(VkCommandBuffer cb, const struct mvk_image *to, struct mvk_kept *const *level,
                  const uint32_t box[MFCS_MAX_LEVELS][4]) {
    mvk_barrier(cb);
    for (unsigned l = 0; l < to->t.levels; l++)
        if (level[l] && !empty(box[l])) mvk_kept_read(cb, level[l], box[l]);
    mvk_barrier(cb);
    for (unsigned l = 0; l < to->t.levels; l++) {
        if (empty(box[l])) continue;
        if (level[l])
            from_target(cb, level[l], to, l, box[l]);
        else
            from_memory(cb, to, l, box[l]);
    }
    mvk_barrier(cb);
}
struct mvk_image *mvk_mips_sampled(VkCommandBuffer copy, const struct mfcs_texture *t, const struct mvk_bo *bo,
                                   uint64_t lo, uint64_t hi) {
    struct mvk_kept *level[MFCS_MAX_LEVELS] = {0};
    uint32_t box[MFCS_MAX_LEVELS][4] = {{0}};
    if (!targets(t, bo, lo, hi, level)) return NULL;
    struct mvk_image *img = mvk_lasting_levels(t, bo, box);
    if (!img) return NULL;
    uint32_t any = 0;
    for (unsigned l = 0; l < t->levels; l++)
        any |= !empty(box[l]);
    if (any) bring(copy, img, level, box);
    return img;
}
void mvk_mips_fill(VkCommandBuffer copy, const struct mvk_image *img, const struct mvk_bo *bo, uint64_t lo, uint64_t hi) {
    struct mvk_kept *level[MFCS_MAX_LEVELS] = {0};
    uint32_t box[MFCS_MAX_LEVELS][4] = {{0}}, fed = 0;
    mvk_batch_hold(true);
    if (targets(&img->t, bo, lo, hi, level)) {
        for (unsigned l = 0; l < img->t.levels; l++) {
            if (!level[l]) continue;
            join(box[l], level[l]->dirty);
            join(box[l], level[l]->behind);
            /* memory may get it only later (a job that is pending), so the words there are not to be compared */
            fed |= 1u << l;
        }
        if (fed) {
            bring(copy, img, level, box);
            mvk_lasting_fed(img->image, fed);
        }
    }
    mvk_batch_hold(false);
}
