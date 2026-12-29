/* Textures with four samples per pixel (mvk.h). Vulkan copies no such image from or to a buffer, and nobody but the
 * GPU reads one, so the image is the texture: made when a pass or a function first names it, and destroyed with the
 * memory the plug-in made for it. In a heap, a texture over another's memory ends the other. */
#include "mvk.h"
#include "mvk_plugin.h"

struct samples {
    struct samples *next;
    uint64_t address, lo, hi; /* the buffer's, and the texture's bytes in it */
    struct mfcs_texture t;
    struct mvk_object o; /* the image; every job that uses it shares it */
    bool drawn;          /* a job has prepared the image: it has a layout and contents */
};
static struct samples *all;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* With the lock: takes *at out. */
static void end(struct samples **at) {
    struct samples *s = *at;
    *at = s->next;
    if (!s->o.shared || !__atomic_sub_fetch(s->o.shared, 1, __ATOMIC_ACQ_REL)) {
        vk.DestroyImage(gpu.dev, s->o.image, NULL);
        mvk_memory_put(s->o.memory, s->o.size, s->o.type);
        free(s->o.shared);
    }
    free(s);
}
void mvk_samples_forget(uint64_t address) {
    if (!__atomic_load_n(&all, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&lock);
    for (struct samples **s = &all; *s;)
        if ((*s)->address == address)
            end(s);
        else
            s = &(*s)->next;
    pthread_mutex_unlock(&lock);
}
void mvk_samples_drawn(VkImage image) {
    pthread_mutex_lock(&lock);
    for (struct samples *s = all; s; s = s->next)
        if (s->o.image == image) s->drawn = true;
    pthread_mutex_unlock(&lock);
}
/* A view may read colours as sRGB or not, and the depth alone of depth and stencil */
static bool viewed_as(const struct mfcs_texture *t, uint32_t format) {
    return t->pixel_format == format || (t->pixel_format == 260 && format == 252) ||
           mvk_linear(mvk_format(t->pixel_format)->vk) == mvk_linear(mvk_format(format)->vk);
}
static bool make(struct samples *s, const struct mvk_format *f, VkCommandBuffer cb) {
    const bool colour = f->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    /* the formats of its views, or the driver could not compress it */
    VkFormat views[2] = {f->vk};
    uint32_t n = 1;
    if (f->mtl == 70 || f->mtl == 71) views[0] = VK_FORMAT_R8G8B8A8_UNORM, views[n++] = VK_FORMAT_R8G8B8A8_SRGB;
    if (f->mtl == 80 || f->mtl == 81) views[0] = VK_FORMAT_B8G8R8A8_UNORM, views[n++] = VK_FORMAT_B8G8R8A8_SRGB;
    const VkImageFormatListCreateInfo list = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, n, views};
    const VkImageCreateInfo ci = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &list,
        .flags = n > 1 ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = {s->t.width, s->t.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_4_BIT,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (colour ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
                         : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)};
    return mvk_format_samples(f->vk, ci.usage) && mvk_image_make(&ci, f->aspect, cb, &s->o);
}
/* What the memory held before must not be seen, whoever's it was. */
static void clear(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect) {
    const VkImageSubresourceRange all_of_it = {aspect, 0, 1, 0, 1};
    if (aspect == VK_IMAGE_ASPECT_COLOR_BIT)
        vk.CmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, &(VkClearColorValue){0}, 1, &all_of_it);
    else
        vk.CmdClearDepthStencilImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, &(VkClearDepthStencilValue){0}, 1, &all_of_it);
    mvk_barrier(cb);
}
struct mvk_image *mvk_samples_get(struct mvk_images *l, struct mvk_use *u, VkCommandBuffer copy,
                                  const struct mfcs_texture *t, const struct mvk_bo *bo, char *err, size_t err_size) {
#define FAIL(...) return mvk_fail(err, err_size, __VA_ARGS__), NULL
    const struct mvk_format *f = mvk_format(t->pixel_format);
    uint64_t base;
    if (!f || f->block != 1) FAIL("four samples of pixel format %u are not supported", t->pixel_format);
    if (!t->width || !t->height || t->width > 16384 || t->height > 16384 || t->layers > 1 || t->levels > 1)
        FAIL("four samples per pixel: %u x %u, %u layers, %u levels", t->width, t->height, t->layers, t->levels);
    if (!mvk_bo_at(bo, t->va, &base)) FAIL("texture of %u x %u: not at its address", t->width, t->height);
    /* depth alone, as mfcs_bind_depth_plane names it, has another pitch: the pixels decide */
    const uint64_t lo = base + t->offset, row = 2ull * t->width * (t->pixel_format == 260 ? 5 : f->bytes),
                   hi = lo + row * 2 * t->height;
    if (hi > bo->size) FAIL("a texture of %u x %u with four samples reaches past its buffer", t->width, t->height);
    struct mvk_image *i = calloc(1, sizeof *i);
    if (!i) FAIL("no memory for a texture of %u x %u", t->width, t->height);
    bool ok = false, other = false;
    pthread_mutex_lock(&lock);
    struct samples *s = NULL;
    for (struct samples **at = &all; *at;) {
        struct samples *k = *at;
        if (k->address != bo->address || k->hi <= lo || hi <= k->lo) {
            at = &k->next;
        } else if (k->lo == lo && k->t.width == t->width && k->t.height == t->height &&
                   viewed_as(&k->t, t->pixel_format)) {
            s = k;
            at = &k->next;
        } else if (bo->texture) { /* no other texture is here: a view that this cannot make */
            other = true;
            break;
        } else
            end(at);
    }
    if (!s && !other && (s = calloc(1, sizeof *s))) {
        s->address = bo->address, s->lo = lo, s->hi = hi, s->t = *t;
        s->next = all;
        __atomic_store_n(&all, s, __ATOMIC_RELAXED);
        if (!make(s, f, copy)) {
            end(&all);
            s = NULL;
        }
    }
    if (s) {
        const VkImageAspectFlags aspect = mvk_format(s->t.pixel_format)->aspect;
        if (!s->drawn) {
            mvk_image_begin(copy, s->o.image, aspect);
            clear(copy, s->o.image, aspect);
        }
        ok = mvk_use_share(u, &s->o);
        *i = (struct mvk_image){.next = l->first, .t = *t, .f = f, .image = s->o.image, .buffer = bo->buffer,
                                .base = base, .direct = true};
        i->usage = VK_IMAGE_USAGE_SAMPLED_BIT | (aspect == VK_IMAGE_ASPECT_COLOR_BIT
                                                     ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
                                                     : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        if (s->t.pixel_format == 260) i->f = mvk_format(260); /* a view names the image's format */
    }
    pthread_mutex_unlock(&lock);
    if (ok) return l->first = i;
    free(i);
    if (other) FAIL("a texture with four samples as pixel format %u is not supported", t->pixel_format);
    FAIL("the GPU driver has no image with four samples of %u x %u, format %u", t->width, t->height, t->pixel_format);
#undef FAIL
}
bool mvk_samples_copy(const struct mfcs_texture *from, uint32_t x, uint32_t y, const struct mfcs_texture *to,
                      uint32_t to_x, uint32_t to_y, uint32_t w, uint32_t h, char *err, size_t err_size) {
    if (x > from->width || w > from->width - x || y > from->height || h > from->height - y || to_x > to->width ||
        w > to->width - to_x || to_y > to->height || h > to->height - to_y || from->kind != MFCS_TEX_2D_MS ||
        to->kind != MFCS_TEX_2D_MS)
        return mvk_fail(err, err_size, "a copy of samples outside of its textures");
    struct mvk_use u;
    struct mvk_images list = {0};
    mvk_batch_flush(MVK_END_OTHER);
    bool ok = mvk_use_begin(&u, err, err_size);
    if (!ok) return false;
    VkCommandBuffer cb = mvk_use_commands(&u);
    const struct mvk_image *a = cb ? mvk_image_get(&list, &u, cb, from, 0, true, err, err_size) : NULL,
                           *b = a ? mvk_image_get(&list, &u, cb, to, 0, true, err, err_size) : NULL;
    ok = b && a->image != b->image && a->f->aspect == b->f->aspect && a->f->bytes == b->f->bytes;
    if (b && !ok) mvk_fail(err, err_size, "a copy of samples within one texture, or of different sizes");
    if (ok) {
        const VkImageSubresourceLayers layer = {a->f->aspect, 0, 0, 1};
        mvk_barrier(cb);
        vk.CmdCopyImage(cb, a->image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1,
                        &(VkImageCopy){layer, {(int32_t)x, (int32_t)y, 0}, layer, {(int32_t)to_x, (int32_t)to_y, 0},
                                       {w, h, 1}});
        mvk_barrier(cb);
        ok = mvk_batch_run_alone(&u, &cb, 1, err, err_size);
        if (ok) mvk_samples_drawn(a->image), mvk_samples_drawn(b->image);
    }
    mvk_images_drop(&list);
    mvk_use_end(&u);
    return ok;
}
