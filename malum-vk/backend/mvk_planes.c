/* Depth and stencil that the image holds together and the memory apart: two textures, or the layers of a combined one,
 * each slice with both of its planes (mvk_texture.c). Vulkan takes one image for both attachments, D32_SFLOAT_S8_UINT,
 * and copies each of its planes from or to a buffer by itself. A plane the pass does not have is not copied. */
#include "mvk.h"

static bool plane(struct mvk_plane *p, struct mvk_use *u, const struct mfrp_attachment *a, bool stencil,
                  uint32_t layers, char *err, size_t err_size) {
    const char *name = stencil ? "stencil" : "depth";
    if (a->pixel_format != 260 && a->pixel_format != (stencil ? 253u : 252u))
        return mvk_fail(err, err_size, "%s of pixel format %u beside another texture is not supported", name,
                        a->pixel_format);
    struct mvk_bo bo;
    uint64_t base;
    if (!mvk_use_memory(u, a->handle, &bo) || !mvk_bo_at(&bo, a->va, &base))
        return mvk_fail(err, err_size, "%s attachment without memory", name);
    if (!a->width || !a->height || a->width > 16384 || a->height > 16384)
        return mvk_fail(err, err_size, "%s attachment of %u x %u", name, a->width, a->height);
    *p = (struct mvk_plane){.aspect = stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT,
                            .buffer = bo.buffer,
                            .offset = base + a->offset,
                            .pitch = a->pitch,
                            .width = a->width,
                            .height = a->height,
                            .bytes = stencil ? 1 : 4};
    if (a->pixel_format == 260) { /* all rows of depth, then all of stencil */
        if (a->pitch % 5) return mvk_fail(err, err_size, "rows of %u bytes for a combined texture", a->pitch);
        if (stencil) p->offset += (uint64_t)(a->pitch / 5 * 4) * a->height;
        p->pitch = a->pitch / 5 * p->bytes;
    }
    const uint64_t slice = (uint64_t)a->pitch * a->height, row = (uint64_t)a->width * p->bytes;
    p->apart = layers > 1 ? a->layer_stride : 0;
    if (p->pitch < row || p->pitch % p->bytes || p->offset % 4 ||
        (layers > 1 && (p->apart < slice || p->apart % 4)))
        return mvk_fail(err, err_size, "%s attachment: rows of %u bytes, layers %llu apart, from byte %llu",
                        name, p->pitch, (unsigned long long)p->apart, (unsigned long long)p->offset);
    if (p->offset + (uint64_t)(layers - 1) * p->apart + (uint64_t)(a->height - 1) * p->pitch + row > bo.size)
        return mvk_fail(err, err_size, "%s attachment reaches past its buffer", name);
    mvk_use_range(u, bo.buffer, 0, UINT64_MAX, true);
    return true;
}
/* box: NULL, the whole plane */
static uint64_t copy(VkCommandBuffer cb, const struct mvk_planes *z, const struct mvk_plane *p,
                     const uint32_t *box, bool store) {
    const uint32_t x = box ? box[0] : 0, y = box ? box[1] : 0, x1 = box ? box[2] : p->width,
                   y1 = box ? box[3] : p->height;
    if (x >= x1 || y >= y1) return 0;
    for (uint32_t k = 0; k < z->layers; k++) {
        const VkBufferImageCopy c = {p->offset + k * p->apart + (uint64_t)p->pitch * y +
                                         (uint64_t)p->bytes * x,
                                     p->pitch / p->bytes,
                                     0,
                                     {p->aspect, 0, k, 1},
                                     {(int32_t)x, (int32_t)y, 0},
                                     {x1 - x, y1 - y, 1}};
        if (store)
            vk.CmdCopyImageToBuffer(cb, z->image.image, VK_IMAGE_LAYOUT_GENERAL, p->buffer, 1, &c);
        else
            vk.CmdCopyBufferToImage(cb, p->buffer, z->image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return (uint64_t)(x1 - x) * (y1 - y) * p->bytes * z->layers;
}
bool mvk_planes_make(struct mvk_planes *z, struct mvk_use *u, VkCommandBuffer cb,
                     const struct mfrp_pass_desc *d, uint32_t width, uint32_t height, char *err,
                     size_t err_size) {
    if (d->samples > 1)
        return mvk_fail(
            err, err_size,
            "depth and stencil in different textures with four samples per pixel are not supported");
    z->layers = d->layers > 1 ? d->layers : 1;
    const struct mfrp_attachment *a[2] = {&d->depth, &d->stencil};
    uint32_t w = 0, h = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (!a[i]->pixel_format || !a[i]->handle) continue;
        if (!plane(&z->plane[i], u, a[i], i, z->layers, err, err_size)) return false;
        if (a[i]->width > w) w = a[i]->width;
        if (a[i]->height > h) h = a[i]->height;
    }
    const VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  .imageType = VK_IMAGE_TYPE_2D,
                                  .format = VK_FORMAT_D32_SFLOAT_S8_UINT,
                                  .extent = {w, h, 1},
                                  .mipLevels = 1,
                                  .arrayLayers = z->layers,
                                  .samples = VK_SAMPLE_COUNT_1_BIT,
                                  .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    const struct mvk_format *f = mvk_format(260);
    struct mvk_object *o = mvk_use_object(u);
    if (!o || !mvk_image_make(&ci, f->aspect, cb, o))
        return mvk_fail(err, err_size, "no memory for a depth and stencil image of %u x %u", w, h);
    z->image = (struct mvk_image){.t = {.width = w, .height = h, .pixel_format = 260, .layers = z->layers},
                                  .f = f,
                                  .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                  .image = o->image};
    for (unsigned i = 0; i < 2; i++) {
        struct mvk_plane *p = &z->plane[i];
        if (!p->aspect) continue;
        /* a plane larger than the pass is stored whole: what no draw reaches must be in the image too */
        const bool whole = p->width <= width && p->height <= height, load = a[i]->load == 1;
        p->boxed = load && whole && !mvk_copies_whole();
        if ((load && !p->boxed) || !whole) MVK_COUNT(target_in, copy(cb, z, p, NULL, false));
    }
    return true;
}
void mvk_planes_load_box(VkCommandBuffer cb, const struct mvk_planes *z, const uint32_t box[4]) {
    for (unsigned i = 0; i < 2; i++)
        if (z->plane[i].boxed) MVK_COUNT(target_in, copy(cb, z, &z->plane[i], box, false));
}
void mvk_planes_store(VkCommandBuffer cb, const struct mvk_planes *z, bool depth, bool stencil,
                      const uint32_t box[4]) {
    for (unsigned i = 0; i < 2; i++) {
        const struct mvk_plane *p = &z->plane[i];
        if (p->aspect && (i ? stencil : depth))
            MVK_COUNT(target_out, copy(cb, z, p, p->boxed ? box : NULL, true));
    }
}
