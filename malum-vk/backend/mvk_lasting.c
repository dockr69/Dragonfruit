/* Images of large textures that stay from one submission to the next (mvk.h). A desktop's wallpaper is 66 MB, or 88 MB
 * with its smaller levels, and was read into a new image for every picture.
 *
 * Which textures: those whose memory was made for a texture alone (mvk_bo_texture). The app has no pointer into it, so
 * whatever writes it is known here: a GPU job that names the memory as written (mvk_use_range), or as a buffer
 * (mvk_use_address), and the CPU, which waits for the GPU first (mvk_batch_wait, mvk_batch_wait_writes). Each ends the
 * image's use. Besides, words all over the memory are compared once per submission.
 *
 * A mipmapped one of a batched pass also outlives draws into its levels: it notes what was drawn of each, and gets that
 * from the targets' images when it is sampled next (mvk_mips.c).
 *
 * In an application passes are not batched, and several threads may encode them. There a pass that samples such an
 * image shares it (mvk_use_share), so it goes with its last user, and nobody but the pass that fills it gets it before
 * that pass has run (filled). A game samples the same few textures in every pass: Minecraft's blocks, 22 MB, were
 * copied 14 times a picture. */
#include "mvk.h"
#include "mvk_kept.h"

enum { MOST = 128, WORDS = 1024, IDLE = 240, APP_IDLE = 4000 /* passes */ };
static const uint64_t least = 4ull << 20, app_least = 64ull << 10, most_bytes = 768ull << 20;

static struct {
    pthread_mutex_t lock; /* no other is taken with it held */
    struct lasting {
        struct mvk_image img; /* image: none, the entry is free */
        VkDeviceMemory memory;
        uint64_t size, lo, hi, address, used, compared;
        uint32_t type;
        const uint8_t *map;
        bool gone; /* not handed out any more; destroyed when no job uses it */
        struct mvk_object *own; /* an application's: this list's share of the image, NULL: WindowServer's */
        const struct mvk_use *fills; /* the open pass that copies it from memory; NULL: it has run */
        uint32_t word[WORDS];
        uint32_t fed;                          /* levels whose memory lags behind, their words are not compared */
        uint32_t drawn, box[MFCS_MAX_LEVELS][4]; /* levels, and what of them the image lacks */
    } e[MOST];
    uint32_t count;
    uint64_t bytes, now; /* submissions */
} all = {.lock = PTHREAD_MUTEX_INITIALIZER, .now = 1};

static void words(const struct lasting *l, uint32_t *to) {
    const uint64_t step = (l->hi - l->lo) / WORDS & ~3ull;
    for (unsigned i = 0; i < WORDS; i++)
        memcpy(&to[i], l->map + ((l->lo + 3) & ~3ull) + step * i, 4);
}
static bool levels_kept(const struct lasting *l) {
    return !l->own && l->img.t.levels > 1 && l->img.t.kind == MFCS_TEX_2D && l->img.t.layers <= 1;
}
/* The words of memory are as they were, apart from levels whose memory lags behind what the image has */
static bool unchanged(const struct lasting *l) {
    uint32_t word[WORDS];
    words(l, word);
    const uint64_t step = (l->hi - l->lo) / WORDS & ~3ull;
    for (unsigned i = 0; i < WORDS; i++)
        if (word[i] != l->word[i] && !mvk_levels_hold(&l->img, l->fed, ((l->lo + 3) & ~3ull) + step * i)) return false;
    return true;
}
/* The entry of this texture whose memory nobody has written, or NULL. 'all.lock' is held. */
static struct lasting *entry(const struct mfcs_texture *t, const struct mvk_bo *bo, const struct mvk_use *app) {
    for (unsigned i = 0; i < MOST; i++) {
        struct lasting *l = &all.e[i];
        if (!l->img.image || l->gone || l->address != bo->address || !mvk_same_texture(&l->img.t, t)) continue;
        if (!l->own != !app || (l->fills && l->fills != app)) continue;
        if (l->compared != all.now) {
            l->compared = all.now;
            if (!unchanged(l)) {
                l->gone = true;
                MVK_COUNT(stale, 1);
                continue;
            }
        }
        return l;
    }
    return NULL;
}
struct mvk_image *mvk_lasting_find(const struct mfcs_texture *t, const struct mvk_bo *bo, struct mvk_use *app,
                                   struct mvk_image *copy) {
    struct mvk_image *found = NULL;
    if (!bo->texture) return NULL;
    pthread_mutex_lock(&all.lock);
    struct lasting *l = entry(t, bo, app);
    /* an image that lacks what was drawn into it, and that nobody is going to complete here */
    if (l && l->drawn) l->gone = true, l = NULL;
    if (l && (!app || mvk_use_share(app, l->own))) {
        l->used = all.now;
        found = &l->img;
        if (app) *copy = *found, found = copy;
    }
    pthread_mutex_unlock(&all.lock);
    return found;
}
bool mvk_lasting_keep(const struct mvk_image *img, struct mvk_object *o, const struct mvk_bo *bo, uint64_t lo,
                      uint64_t hi, struct mvk_use *app) {
    if (!bo->texture || !bo->map || hi > bo->size || hi - lo < (app ? app_least : least) ||
        mvk_switched("nolasting"))
        return false;
    struct mvk_use mine = {0};
    if (app && !mvk_use_share(&mine, o)) return false;
    struct lasting *l = NULL;
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST && !l && all.bytes + o->size <= most_bytes; i++)
        if (!all.e[i].img.image) l = &all.e[i];
    if (l) {
        l->img = *img;
        l->img.next = NULL;
        l->memory = o->memory, l->size = o->size, l->type = o->type;
        l->lo = lo, l->hi = hi, l->address = bo->address, l->map = bo->map;
        l->used = l->compared = all.now;
        l->gone = false;
        l->fed = l->drawn = 0;
        memset(l->box, 0, sizeof l->box);
        l->own = mine.objects, l->fills = app;
        words(l, l->word);
        if (!app)
            o->image = VK_NULL_HANDLE, o->memory = VK_NULL_HANDLE; /* the pass no longer destroys them */
        all.bytes += l->size;
        all.count++;
    }
    pthread_mutex_unlock(&all.lock);
    if (!l && app) mvk_objects_end(mine.objects);
    return l != NULL;
}
bool mvk_lasting_stale(const struct mvk_image *img) {
    bool current = false; /* not in the list any more: written as well */
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST && !current; i++)
        current = all.e[i].img.image == img->image && !all.e[i].gone;
    pthread_mutex_unlock(&all.lock);
    return !current;
}
void mvk_lasting_filled(const struct mvk_use *u, bool ran) {
    if (!__atomic_load_n(&all.count, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST; i++) {
        struct lasting *l = &all.e[i];
        if (!l->img.image || l->fills != u) continue;
        l->fills = NULL;
        if (!ran) l->gone = true;
    }
    pthread_mutex_unlock(&all.lock);
}
struct mvk_image *mvk_lasting_levels(const struct mfcs_texture *t, const struct mvk_bo *bo,
                                     uint32_t box[MFCS_MAX_LEVELS][4]) {
    pthread_mutex_lock(&all.lock);
    struct lasting *l = entry(t, bo, NULL);
    if (l) {
        memcpy(box, l->box, sizeof l->box);
        memset(l->box, 0, sizeof l->box);
        l->drawn = 0;
        l->used = all.now;
    }
    pthread_mutex_unlock(&all.lock);
    return l ? &l->img : NULL;
}
void mvk_lasting_fed(VkImage image, uint32_t levels) {
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST; i++)
        if (all.e[i].img.image == image) all.e[i].fed |= levels;
    pthread_mutex_unlock(&all.lock);
}
static void end(VkBuffer buffer, uint64_t address, uint64_t lo, uint64_t hi, bool every) {
    if (!__atomic_load_n(&all.count, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST; i++) {
        struct lasting *l = &all.e[i];
        if (l->img.image && (every || ((buffer ? l->img.buffer == buffer : l->address == address) && lo < l->hi &&
                                       l->lo < hi)))
            l->gone = true;
    }
    pthread_mutex_unlock(&all.lock);
}
static uint64_t writes;
void mvk_writes_note(void) {
    __atomic_fetch_add(&writes, 1, __ATOMIC_RELEASE);
}
uint64_t mvk_plugin_writes_stamp(void) {
    return __atomic_load_n(&writes, __ATOMIC_ACQUIRE);
}
void mvk_lasting_written(VkBuffer buffer, uint64_t lo, uint64_t hi) {
    mvk_writes_note();
    if (buffer) end(buffer, 0, lo, hi, false);
}
void mvk_lasting_back(VkBuffer buffer, uint64_t lo, uint64_t hi) {
    mvk_writes_note();
    if (!__atomic_load_n(&all.count, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST; i++) {
        struct lasting *l = &all.e[i];
        /* a mipmapped image has noted the draws this comes from, or has ended at them */
        if (l->img.image && !levels_kept(l) && l->img.buffer == buffer && lo < l->hi && l->lo < hi) l->gone = true;
    }
    pthread_mutex_unlock(&all.lock);
}
void mvk_lasting_drawn(const struct mvk_image *target, uint64_t lo, uint64_t hi, const uint32_t box[4]) {
    mvk_writes_note();
    if (!__atomic_load_n(&all.count, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST; i++) {
        struct lasting *l = &all.e[i];
        if (!l->img.image || l->img.buffer != target->buffer || lo >= l->hi || l->lo >= hi) continue;
        const int level = levels_kept(l) ? mvk_level_of(&l->img, target) : -1;
        if (level < 0)
            l->gone = true;
        else if (!empty(box)) {
            join(l->box[level], box);
            l->drawn |= 1u << level, l->fed |= 1u << level;
        }
    }
    pthread_mutex_unlock(&all.lock);
}
void mvk_lasting_touched(const struct mvk_bo *bo) {
    if (bo->texture) end(VK_NULL_HANDLE, bo->address, 0, UINT64_MAX, false);
}
void mvk_lasting_drop(void) {
    end(VK_NULL_HANDLE, 0, 0, 0, true);
}
uint64_t mvk_lasting_next(void) {
    pthread_mutex_lock(&all.lock);
    const uint64_t number = all.now++;
    pthread_mutex_unlock(&all.lock);
    return number;
}
void mvk_lasting_collect(uint64_t done) {
    if (!__atomic_load_n(&all.count, __ATOMIC_RELAXED)) return;
    struct lasting *old[MOST];
    unsigned n = 0;
    pthread_mutex_lock(&all.lock);
    for (unsigned i = 0; i < MOST; i++) {
        struct lasting *l = &all.e[i];
        if (l->img.image && !l->fills && l->used <= done &&
            (l->gone || all.now - l->used > (l->own ? APP_IDLE : IDLE)))
            l->gone = true, l->used = UINT64_MAX /* nobody else collects it */, old[n++] = l;
    }
    pthread_mutex_unlock(&all.lock);
    for (unsigned i = 0; i < n; i++) {
        if (old[i]->own)
            mvk_objects_end(old[i]->own); /* a pass that still samples it has a share of its own */
        else {
            vk.DestroyImage(gpu.dev, old[i]->img.image, NULL);
            mvk_memory_put(old[i]->memory, old[i]->size, old[i]->type);
        }
        pthread_mutex_lock(&all.lock);
        old[i]->img.image = VK_NULL_HANDLE;
        all.bytes -= old[i]->size;
        all.count--;
        pthread_mutex_unlock(&all.lock);
    }
}
