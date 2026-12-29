/* Copies between buffers and textures' memory that join the batch like a pass. A program's blit encoders were waited
 * for before: Minecraft has six a picture, and spent a third of its time there. Off: 'blitwait'. */
#include "mvk.h"
#include "mvk_plugin.h"

enum { REGIONS = 256 };

bool mvk_plugin_blits(void) {
    return mvk_batch_on() && !mvk_batch_wanted() && !mvk_switched("blitwait");
}
bool mvk_plugin_writes(uint32_t handle) {
    return mvk_batch_writes(handle);
}
/* The bytes from 'at' on that the rows take; false: they are not inside the buffer */
static bool extent(const struct mvk_bo *bo, uint64_t at, uint64_t pitch, uint64_t bytes, uint64_t rows, uint64_t *end) {
    if (at > bo->size || bytes > bo->size - at) return false;
    if (rows > 1 && (pitch < bytes || pitch > (bo->size - at - bytes) / (rows - 1))) return false;
    *end = at + (rows - 1) * pitch + bytes;
    return true;
}
bool mvk_plugin_blit(const struct mvk_plugin_blit *c, struct mfrp_ticket *ticket) {
    if (!ticket || !c->bytes || !c->rows || !mvk_plugin_blits()) return false;
    struct mvk_use u;
    struct mvk_bo from, to;
    uint64_t src, dst, src_end, dst_end;
    if (!mvk_use_begin(&u, NULL, 0)) return false;
    if (!mvk_use_memory(&u, c->src, &from) || !mvk_use_memory(&u, c->dst, &to) || !mvk_bo_at(&from, c->src_at, &src) ||
        !mvk_bo_at(&to, c->dst_at, &dst) || !extent(&from, src, c->src_pitch, c->bytes, c->rows, &src_end) ||
        !extent(&to, dst, c->dst_pitch, c->bytes, c->rows, &dst_end) ||
        /* Vulkan leaves open what a copy onto itself does */
        ((from.buffer == to.buffer || (from.id && from.id == to.id)) && src < dst_end && dst < src_end)) {
        mvk_use_end(&u);
        return false;
    }
    mvk_batch_hold(true);
    const bool begun = mvk_batch_begin(&u);
    const VkCommandBuffer cb = begun ? mvk_use_commands(&u) : VK_NULL_HANDLE;
    bool ok = cb != VK_NULL_HANDLE;
    /* the target last: what its images have newer is given up there */
    ok = ok && mvk_batch_copies(&u, cb, &from, src, src_end, false) && mvk_batch_copies(&u, cb, &to, dst, dst_end, true);
    if (ok) {
        mvk_barrier(cb);
        const bool whole = c->rows == 1 || (c->src_pitch == c->bytes && c->dst_pitch == c->bytes);
        const uint64_t rows = whole ? 1 : c->rows, bytes = whole ? c->bytes * c->rows : c->bytes;
        VkBufferCopy part[REGIONS];
        for (uint64_t y = 0; y < rows;) {
            uint32_t n = 0;
            for (; n < REGIONS && y < rows; n++, y++)
                part[n] = (VkBufferCopy){src + y * c->src_pitch, dst + y * c->dst_pitch, bytes};
            vk.CmdCopyBuffer(cb, from.buffer, to.buffer, n, part);
        }
        mvk_barrier(cb);
        mvk_use_range(&u, from.buffer, src, src_end, false);
        mvk_use_range(&u, to.buffer, dst, dst_end, true);
        const struct mfrp_output none = {0};
        ok = mvk_batch_end(&u, &cb, 1, ticket, &none, MVK_END_NONE, NULL, NULL);
        mvk_batch_wrote(&to, dst, dst_end);
    } else if (begun)
        mvk_batch_abort();
    mvk_batch_hold(false);
    mvk_use_end(&u);
    return ok;
}
