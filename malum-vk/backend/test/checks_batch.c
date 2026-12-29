/* Passes and jobs that share a submission (mvk_batch.c) */
#include "checks.h"
#include "mvk_plugin.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

/* Passes that could be one with the pass before them (mvk_again.c) */
static void goes_on(void) {
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    const uint32_t h = filled(32 * 128, 0), other = filled(32 * 128, 0);
    struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(h, 80, 128, 2)}, e = d;
    e.color[0] = attachment(other, 80, 128, 1);
    const struct mvk_stats was = mvk_stats;
    expect(queued(&d, &t) && queued(&d, &t) && mvk_stats.again == was.again, "a pass that clears starts anew");
    d.color[0].load = 1;
    expect(queued(&d, &t) && mvk_stats.again == was.again + 1 && mvk_stats.again_together == was.again_together + 1,
           "one that loads the same target goes on");
    expect(queued(&e, &t) && queued(&d, &t) && mvk_stats.again == was.again + 1, "not after another target");
    mfrp_wait_cpu(h, 0);
    expect(queued(&d, &t) && mvk_stats.again == was.again + 2 && mvk_stats.again_together == was.again_together + 1,
           "after a job it goes on, but not together");
    expect(mfrp_finish(&t), "nothing failed");
    mvk_bo_release(h), mvk_bo_release(other);
}
/* CoreAnimation's option is found by its name, and is off again afterwards */
static void triple(void) {
    void *ca = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
    int (*get)(unsigned) = ca ? (int (*)(unsigned))dlsym(ca, "CAGetDebugOption") : NULL;
    const char *(*name)(unsigned) = ca ? (const char *(*)(unsigned))dlsym(ca, "CAGetDebugOptionEnvVariableName") : NULL;
    unsigned i = 0;
    while (name && name(i) && strcmp(name(i), "CA_FORCE_TRIPLE_BUFFERED_LATENCY"))
        i++;
    if (!get || !name || !name(i)) return; /* this macOS does not have it */
    expect(mvk_triple_set(true) && (get(i) & 1), "three pictures at a time: on");
    expect(mvk_triple_set(false) && !(get(i) & 1), "and off");
}
/* Passes that may run later share a submission; a target they share is copied once each way. */
bool queued(const struct mfrp_pass_desc *d, struct mfrp_ticket *ticket) {
    char why[300] = "";
    struct mfrp_pass *p = mfrp_pass_begin(d, why, sizeof why);
    if (!p) return false;
    if (ticket) mfrp_enqueue(p, ticket);
    return mfrp_pass_end(p, NULL, why, sizeof why);
}
bool pixels(uint32_t handle, uint32_t value) {
    struct mvk_bo bo;
    if (!mvk_bo_get(handle, &bo)) return false;
    for (unsigned i = 0; i < 32 * 32; i++)
        if (((uint32_t *)bo.map)[i] != value) return false;
    return true;
}
static void batched(void) {
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    const uint32_t h = filled(32 * 128, 0x5a), other = filled(32 * 128, 0);
    struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(h, 80, 128, 2)};
    const struct mvk_stats before = mvk_stats;
    expect(queued(&d, &t), "a queued clear");
    d.color[0].load = 1;
    expect(queued(&d, &t) && queued(&d, &t), "two queued passes on it");
    expect(mvk_stats.jobs == before.jobs && pixels(h, 0x5a5a5a5au), "nothing has run yet");
    mfrp_wait_cpu(other, 0);
    expect(mvk_stats.jobs == before.jobs, "a wait for another buffer runs nothing");
    mfrp_wait_cpu(h, 0);
    expect(mvk_stats.jobs - before.jobs == 1 && pixels(h, 0xffffffffu), "one submission for three passes");
    expect(mvk_stats.target_in == before.target_in && mvk_stats.target_out - before.target_out == 32 * 128,
           "no copy in after a clear, one copy out");
    expect(mfrp_finish(&t), "nothing failed");

    /* finish and the barriers run what is pending */
    d.color[0].load = 2;
    d.color[0].clear[0] = d.color[0].clear[1] = d.color[0].clear[2] = d.color[0].clear[3] = 0;
    expect(queued(&d, &t) && mfrp_finish(&t) && pixels(h, 0), "finish runs it");
    d.color[0].clear[3] = 1;
    expect(queued(&d, &t), "queued");
    mfrp_desktop_barrier();
    expect(pixels(h, 0xff000000u), "a barrier runs it");

    /* a pass that was not queued has run when it ends, after those before it */
    d.color[0] = attachment(h, 80, 128, 2);
    expect(queued(&d, &t), "queued");
    d.color[0] = attachment(other, 80, 128, 2);
    const uint64_t jobs = mvk_stats.jobs;
    expect(queued(&d, NULL) && pixels(h, 0xffffffffu) && pixels(other, 0xffffffffu) &&
               mvk_stats.jobs == jobs + 1,
           "a pass that was not queued takes the queued ones along");

    /* many passes: memory and pools stay bounded */
    for (unsigned i = 0; i < 100; i++)
        expect(queued(&d, &t), "one of many");
    expect(mfrp_finish(&t), "all of them ran");
    /* a NULL ticket: not queued */
    const uint64_t before_null = mvk_stats.jobs;
    struct mfrp_pass *now = mfrp_pass_begin(&d, (char[300]){0}, 300);
    if (now) mfrp_enqueue(now, NULL);
    expect(now && mfrp_pass_end(now, NULL, (char[300]){0}, 300) && mvk_stats.jobs == before_null + 1,
           "a pass enqueued without a ticket runs when it ends");
    mvk_batch_force(-1);
    mvk_bo_release(h), mvk_bo_release(other);
}
/* A target with depth and stencil, as a program draws its scene: the passes share the images, and memory gets both. */
static void with_depth(void) {
    enum { COLOUR = 32 * 128, PITCH = 160, BOTH = 32 * PITCH };
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    const uint32_t h = filled(COLOUR, 0), z = filled(BOTH, 0x11), one = filled(COLOUR, 0);
    struct mvk_bo bo = {0};
    mvk_bo_get(z, &bo);
    const float *depth = bo.map;
    const uint8_t *stencil = (const uint8_t *)bo.map + 32 * 128;
    struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(h, 80, 128, 2),
                               .depth = attachment(z, 260, PITCH, 2), .stencil = attachment(z, 260, PITCH, 2)};
    d.depth.clear[0] = 0.5, d.stencil.clear[1] = 7;
    const struct mvk_stats before = mvk_stats;
    expect(queued(&d, &t), "a queued clear of colour, depth and stencil");
    d.color[0].load = d.depth.load = d.stencil.load = 1;
    expect(queued(&d, &t) && queued(&d, &t), "two queued passes that load them");
    struct mfrp_pass_desc only = {.width = 32, .height = 32, .depth = attachment(z, 260, PITCH, 1), .stencil = attachment(z, 260, PITCH, 1)};
    expect(queued(&only, &t) && mvk_stats.jobs == before.jobs, "one without colour; nothing has run yet");
    mfrp_wait_cpu(z, 0);
    expect(mvk_stats.jobs - before.jobs == 1 && pixels(h, 0xffffffffu), "one submission for the four");
    expect(depth[0] == 0.5f && depth[32 * 32 - 1] == 0.5f && stencil[0] == 7 && stencil[32 * 32 - 1] == 7,
           "memory has the depth and the stencil");
    expect(mvk_stats.target_in == before.target_in && mvk_stats.target_out - before.target_out == COLOUR + BOTH,
           "no copy in, one copy out of each");

    /* drawn from in the same submission: the image serves, memory does not have it yet */
    struct mfrp_pipeline *read = plain_pipeline("v_full", "f_read");
    char why[300] = "";
    d.color[0].load = d.depth.load = d.stencil.load = 2, d.depth.clear[0] = 1;
    bool ok = queued(&d, &t);
    const struct mfrp_pass_desc shown = {.width = 32, .height = 32, .color[0] = attachment(one, 80, 128, 1)};
    struct mfrp_pass *p = read ? mfrp_pass_begin(&shown, why, sizeof why) : NULL;
    struct mfrp_draw_state st = {.pipeline = read, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7};
    st.fs.textures[0] = (struct mfcs_texture){.handle = z, .width = 32, .height = 32, .pitch = PITCH, .pixel_format = 260};
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    ok = ok && p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (p) mfrp_enqueue(p, &t);
    ok = p && mfrp_pass_end(p, NULL, why, sizeof why) && ok;
    expect(ok && depth[0] == 0.5f && mfrp_finish(&t) && pixels(one, 0xffffffffu), "the depth is sampled from the batch's image");
    mfrp_pipeline_destroy(read);

    /* not stored: not written back */
    d.color[0].load = d.depth.load = d.stencil.load = 2, d.depth.clear[0] = 0.25;
    d.depth.store = d.stencil.store = 0;
    const uint64_t out = mvk_stats.target_out;
    expect(queued(&d, &t) && mfrp_finish(&t) && mvk_stats.target_out - out == COLOUR, "depth that is not stored stays away");

    /* one plane loaded and the other cleared: a job of its own, and right */
    d.depth.store = d.stencil.store = 1, d.depth.load = 1;
    d.stencil.clear[1] = 9, d.depth.clear[0] = 0;
    mfrp_wait_cpu(z, 0);
    ((float *)bo.map)[5] = 0.75f;
    expect(queued(&d, &t) && mfrp_finish(&t) && depth[5] == 0.75f && stencil[5] == 9, "depth loaded and stencil cleared");

    /* the scene's depth as a single plane */
    d.stencil = (struct mfrp_attachment){0};
    d.depth = attachment(one, 252, 128, 2), d.depth.clear[0] = 0.125;
    mvk_bo_get(one, &bo);
    expect(queued(&d, &t) && mfrp_finish(&t) && ((float *)bo.map)[77] == 0.125f, "a depth texture without stencil");
    mvk_batch_force(-1);
    mvk_bo_release(h), mvk_bo_release(z), mvk_bo_release(one);
}
/* Partial draws into one target, sampled in between: memory ends up the same batched and not. */
struct mfrp_pipeline *plain_pipeline(const char *vs, const char *fs) {
    char why[300] = "";
    struct mfrp_pipeline_desc pd = {.vs_name = vs, .fs_name = fs, .rasterization_enabled = 1};
    pd.vs_bitcode = metal_bitcode(vs, &pd.vs_size);
    pd.fs_bitcode = metal_bitcode(fs, &pd.fs_size);
    if (!strcmp(vs, "v_plain")) {
        pd.has_vertex_desc = 1;
        pd.attr[0] = (struct mfrp_vertex_attr){31, 1, 0};
        pd.attr[1] = (struct mfrp_vertex_attr){31, 1, 16};
        pd.layout[1] = (struct mfrp_vertex_layout){32, 1, 1};
    }
    pd.color[0].pixel_format = 80;
    pd.color[0].write_mask = 15;
    pd.color[0].src_rgb = pd.color[0].src_a = 1;
    return mfrp_pipeline_create(&pd, why, sizeof why);
}
/* into 'target', loaded: a quad of the colour in 'vertices', or what 'source' holds, inside the scissor */
bool step(struct mfrp_pipeline *pl, uint32_t target, uint32_t vertices, uint32_t source,
                 const uint32_t scissor[4], struct mfrp_ticket *ticket) {
    char why[300] = "";
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(target, 80, 128, 1)};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    struct mfrp_draw_state st = {
        .pipeline = pl, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7, .has_scissor = 1};
    memcpy(st.scissor, scissor, sizeof st.scissor);
    if (vertices) st.vs.buffers[1].handle = vertices;
    if (source)
        st.fs.textures[0] = (struct mfcs_texture){
            .handle = source, .width = 32, .height = 32, .pitch = 128, .pixel_format = 80};
    const struct mfrp_draw dr = {
        .primitive = source ? 3 : 4, .vertex_count = source ? 3 : 4, .instance_count = 1};
    const bool drawn = p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (!drawn) printf("  %s\n", why);
    if (p) mfrp_enqueue(p, ticket);
    return p && mfrp_pass_end(p, NULL, why, sizeof why) && drawn;
}
uint32_t colour(float r, float g, float b) {
    const float corner[4][8] = {{-1, -1, 0, 1, r, g, b, 1},
                                {1, -1, 0, 1, r, g, b, 1},
                                {-1, 1, 0, 1, r, g, b, 1},
                                {1, 1, 0, 1, r, g, b, 1}};
    const uint32_t h = mvk_bo_create(sizeof corner);
    struct mvk_bo bo;
    if (mvk_bo_get(h, &bo)) memcpy(bo.map, corner, sizeof corner);
    return h;
}
static void batched_reads(void) {
    enum { SIZE = 32 * 128, TARGETS = 4 };
    static uint8_t seen[2][TARGETS][SIZE];
    struct mfrp_pipeline *quad = plain_pipeline("v_plain", "f_color"),
                         *copy = plain_pipeline("v_full", "f_read");
    const uint32_t red = colour(1, 0, 0), green = colour(0, 1, 0), blue = colour(0, 0, 1);
    const uint32_t all32[4] = {0, 0, 32, 32}, corner[4] = {0, 0, 8, 8}, far[4] = {20, 20, 8, 8},
                   across[4] = {4, 10, 24, 6}, low[4] = {0, 24, 32, 8};
    for (unsigned on = 0; on < 2; on++) {
        mvk_batch_force((int)on);
        struct mfrp_ticket t = {0};
        uint32_t x[TARGETS];
        for (unsigned i = 0; i < TARGETS; i++) {
            x[i] = mvk_bo_create(SIZE);
            struct mvk_bo bo;
            if (mvk_bo_get(x[i], &bo))
                for (unsigned k = 0; k < SIZE; k++)
                    ((uint8_t *)bo.map)[k] = (uint8_t)(k * 7 + i);
        }
        const struct mvk_stats before = mvk_stats;
        bool ok = quad && copy;
        ok = ok && step(quad, x[0], red, 0, corner, &t) && step(quad, x[0], green, 0, far, &t);
        ok = ok && step(copy, x[1], 0, x[0], all32, &t);  /* what the two drew, and what was there */
        ok = ok && step(quad, x[0], blue, 0, across, &t); /* the kept texture of it is old now */
        ok = ok && step(copy, x[2], 0, x[0], all32, &t);
        ok = ok && step(copy, x[3], 0, x[0], low, &t); /* the kept texture serves */
        ok = ok && mfrp_finish(&t);
        expect(ok, "a sequence of passes");
        if (on) {
            expect(mvk_stats.jobs - before.jobs == 1, "one submission for the sequence");
            expect(mvk_stats.kept_textures > before.kept_textures, "an unchanged texture is not read again");
        }
        for (unsigned i = 0; i < TARGETS; i++) {
            struct mvk_bo bo;
            if (mvk_bo_get(x[i], &bo)) memcpy(seen[on][i], bo.map, SIZE);
            mvk_bo_release(x[i]);
        }
    }
    mvk_batch_force(-1);
    for (unsigned i = 0; i < TARGETS; i++)
        expect(!memcmp(seen[0][i], seen[1][i], SIZE),
               i ? "a sampled target is the same batched and not"
                 : "a target drawn in parts is the same batched and not");
    expect(memcmp(seen[0][0], seen[0][2], SIZE) == 0, "the copy shows the target");
    mvk_bo_release(red), mvk_bo_release(green), mvk_bo_release(blue);
    mfrp_pipeline_destroy(quad);
    mfrp_pipeline_destroy(copy);
}
/* Draws of a pass that sample one texture share a view of it, but not with another swizzle */
static void views_shared(void) {
    char why[300] = "";
    struct mfrp_pipeline *copy = plain_pipeline("v_full", "f_read");
    const uint32_t from = filled(32 * 128, 0), to = filled(32 * 128, 0);
    struct mvk_bo f = {0}, t = {0};
    if (!copy || !mvk_bo_get(from, &f) || !mvk_bo_get(to, &t)) return expect(false, "a pipeline and memory");
    for (unsigned i = 0; i < 32 * 32; i++)
        ((uint32_t *)f.map)[i] = 0xff000000u | i * 0x050301;
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(to, 80, 128, 1)};
    const struct mvk_stats before = mvk_stats;
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    bool ok = p;
    for (uint32_t i = 0; i < 4; i++) { /* a quarter each, the second with red and blue exchanged */
        struct mfrp_draw_state st = {.pipeline = copy, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7,
                                     .has_scissor = 1, .scissor = {i * 8, 0, 8, 32}};
        st.fs.textures[0] = (struct mfcs_texture){.handle = from, .pitch = 128, .width = 32, .height = 32,
                                                  .pixel_format = 80, .swizzle = i == 1 ? 0x05020304 : 0};
        const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
        ok = ok && mfrp_draw(p, &st, &dr, why, sizeof why);
    }
    expect(ok && mfrp_pass_end(p, NULL, why, sizeof why), "four draws with one texture");
    expect(mvk_stats.views - before.views == 3, "the target and two of the texture");
    for (unsigned i = 0; ok && i < 32 * 32; i++) {
        const uint32_t c = ((uint32_t *)f.map)[i],
                       want = i % 32 / 8 == 1 ? (c & 0xff00ff00) | (c >> 16 & 0xff) | (c & 0xff) << 16 : c;
        ok = ((uint32_t *)t.map)[i] == want;
    }
    expect(ok, "each draw with the swizzle it asked for");
    if (why[0]) printf("  %s\n", why);
    mvk_bo_release(from), mvk_bo_release(to);
    mfrp_pipeline_destroy(copy);
}
/* A pass is open while the texture it drew with is freed, and its handle names another buffer. */
static void handle_named_again(void) {
    char why[300] = "";
    struct mfrp_pipeline *copy = plain_pipeline("v_full", "f_read");
    uint32_t from = filled(32 * 128, 0x11111111);
    const uint32_t to = filled(32 * 128, 0), first = from;
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(to, 80, 128, 1)};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    bool ok = copy && p, again = false;
    for (uint32_t i = 0; i < 4; i++) {
        struct mfrp_draw_state st = {.pipeline = copy, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7,
                                     .has_scissor = 1, .scissor = {i * 8, 0, 8, 32}};
        if (i == 2) {
            mvk_bo_release(from);
            from = filled(32 * 128, 0x22222222);
            again = from == first;
        }
        st.fs.textures[0] = (struct mfcs_texture){.handle = from, .pitch = 128, .width = 32, .height = 32, .pixel_format = 80};
        const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
        ok = ok && mfrp_draw(p, &st, &dr, why, sizeof why);
    }
    expect(ok && again && mfrp_pass_end(p, NULL, why, sizeof why), "a handle that names another buffer within a pass");
    mfrp_wait_cpu(to, 0);
    struct mvk_bo t = {0};
    ok = ok && mvk_bo_get(to, &t);
    for (unsigned i = 0; ok && i < 32 * 32; i++)
        ok = ((uint32_t *)t.map)[i] == (i % 32 < 16 ? 0x11111111 : 0x22222222);
    expect(ok, "each draw with the buffer the handle named then");
    if (why[0]) printf("  %s\n", why);
    mvk_bo_release(from), mvk_bo_release(to);
    mfrp_pipeline_destroy(copy);
}
/* The CPU's caches of a surface are flushed for the rows a pass uses, before and after it. */
static void flushed_rows(void) {
    mvk_coherent_force(0); /* a GPU that does not see them */
    enum { SIDE = 64, PITCH = 4 * SIDE };
    const uint32_t id = test_surface(SIDE, SIDE), h = id ? mvk_bo_import(id) : 0, red = colour(1, 0, 0);
    struct mfrp_pipeline *quad = plain_pipeline("v_plain", "f_color");
    expect(h && quad, "a surface as a buffer");
    for (unsigned on = 0; on < 2 && h && quad; on++) {
        mvk_batch_force((int)on);
        struct mfrp_ticket t = {0};
        char why[300] = "";
        const struct mfrp_pass_desc d = {.width = SIDE, .height = SIDE,
                                         .color[0] = {.pixel_format = 80, .handle = h, .width = SIDE,
                                                      .height = SIDE, .pitch = PITCH, .load = 1, .store = 1}};
        const uint64_t before = mvk_stats.flushed;
        for (unsigned k = 0; k < 2; k++) { /* rows 8 to 16, then 16 to 24 */
            struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
            struct mfrp_draw_state st = {.pipeline = quad, .viewport = {0, 0, SIDE, SIDE, 0, 1},
                                         .depth_compare = 7, .has_scissor = 1, .scissor = {0, 8 + 8 * k, SIDE, 8}};
            st.vs.buffers[1].handle = red;
            const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
            expect(p && mfrp_draw(p, &st, &dr, why, sizeof why), "a draw into the surface");
            if (p) mfrp_enqueue(p, &t);
            expect(p && mfrp_pass_end(p, NULL, why, sizeof why), "a pass into the surface");
        }
        expect(mfrp_finish(&t), "it ran");
        /* unbatched: each pass its rows, before and after; batched: once the rows of both */
        expect(mvk_stats.flushed - before == 2 * 16 * PITCH,
               on ? "batched, the rows of both passes are flushed once" : "only the rows drawn are flushed");
        const uint32_t *pixel = test_surface_memory();
        expect(pixel[SIDE * 8] == 0xffff0000u && pixel[SIDE * 23 + 63] == 0xffff0000u && !pixel[SIDE * 7] &&
                   !pixel[SIDE * 24],
               "what was drawn is in the surface");
    }
    mvk_batch_force(-1);
    mvk_bo_release(h), mvk_bo_release(red);
    mfrp_pipeline_destroy(quad);
    mvk_coherent_force(-1);
    expect(mvk_coherent(), "this Mac's CPU, which Lavapipe draws with, sees its own caches");
}
static _Atomic int barrier_done;
static void *barrier(void *arg) {
    (void)arg;
    mfrp_desktop_barrier();
    barrier_done = 1;
    return NULL;
}
/* WindowServer keeps a pass open over many calls: a barrier of another thread must not wait for its end, and
 * what passes before it drew has to be in memory when it returns, also what the open pass has read. */
static void barrier_meanwhile(void) {
    struct mfrp_pipeline *quad = plain_pipeline("v_plain", "f_color"),
                         *copy = plain_pipeline("v_full", "f_read");
    const uint32_t red = colour(1, 0, 0), a = filled(32 * 128, 0), b = filled(32 * 128, 0);
    const uint32_t all32[4] = {0, 0, 32, 32};
    char why[300] = "";
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    expect(quad && copy && step(quad, a, red, 0, all32, &t) && pixels(a, 0), "a pass that is pending");
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(b, 80, 128, 1)};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    struct mfrp_draw_state st = {.pipeline = copy, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7};
    st.fs.textures[0] =
        (struct mfcs_texture){.handle = a, .width = 32, .height = 32, .pitch = 128, .pixel_format = 80};
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    expect(p && mfrp_draw(p, &st, &dr, why, sizeof why), "a pass that stays open and samples the target");
    pthread_t other;
    barrier_done = 0;
    const bool started = !pthread_create(&other, NULL, barrier, NULL);
    for (unsigned i = 0; i < 2000 && !barrier_done; i++)
        usleep(1000);
    expect(started && barrier_done, "a barrier of another thread does not wait for the open pass");
    expect(!barrier_done || pixels(a, 0xffff0000u), "and what was drawn before is in memory");
    if (p) mfrp_enqueue(p, &t);
    expect(p && mfrp_pass_end(p, NULL, why, sizeof why), "the open pass ends");
    if (started) pthread_join(other, NULL);
    expect(mfrp_finish(&t) && pixels(b, 0xffff0000u), "and shows what it read");
    mvk_batch_force(-1);
    mvk_bo_release(a), mvk_bo_release(b), mvk_bo_release(red);
    mfrp_pipeline_destroy(quad);
    mfrp_pipeline_destroy(copy);
    if (why[0]) printf("  %s\n", why);
}
/* The word 'noappgpu' refuses applications the GPU, as a full one does. Writes the switch file only where there is
 * none, and removes what it wrote. */
static void refused_on_request(void) {
    static const char path[] = "/private/tmp/malum_vk";
    const bool before = mvk_plugin_apps();
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        printf("  %s exists: the refusal switch is not tested\n", path);
        return;
    }
    expect(write(fd, "noappgpu", 8) == 8, "a switch file");
    close(fd);
    usleep(1100000); /* switches are read again after a second */
    expect(before && !mvk_plugin_apps(), "applications are refused the GPU on request");
    unlink(path);
    usleep(1100000);
    expect(mvk_plugin_apps(), "and get it again");
}
static void *destroy(void *pipeline) {
    mfrp_pipeline_destroy(pipeline);
    return NULL;
}
/* A pipeline destroyed by another thread while a batch still has to run its draws, pending or still being encoded,
 * lives until they have run. */
static void destroyed_while_pending(void) {
    const uint32_t red = colour(1, 0, 0), a = filled(32 * 128, 0), all32[4] = {0, 0, 32, 32};
    mvk_batch_force(1);
    for (unsigned open = 0; open < 2; open++) {
        struct mfrp_pipeline *quad = plain_pipeline("v_plain", "f_color");
        struct mfrp_ticket t = {0};
        char why[300] = "";
        const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(a, 80, 128, 2)};
        struct mfrp_pass *p = NULL;
        const uint64_t gone = mvk_stats.destroyed;
        if (open) {
            p = mfrp_pass_begin(&d, why, sizeof why);
            struct mfrp_draw_state st = {
                .pipeline = quad, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7};
            st.vs.buffers[1].handle = red;
            const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
            expect(p && quad && mfrp_draw(p, &st, &dr, why, sizeof why), "a draw of an open pass");
        } else
            expect(quad && step(quad, a, red, 0, all32, &t), "a draw of a pending pass");
        pthread_t other;
        expect(!pthread_create(&other, NULL, destroy, quad) && !pthread_join(other, NULL), "destroyed");
        expect(mvk_stats.destroyed == gone,
               open ? "a pipeline of an open pass outlives its destruction" : "one of a pending pass does");
        if (p) mfrp_enqueue(p, &t);
        if (p) expect(mfrp_pass_end(p, NULL, why, sizeof why), "the open pass ends");
        expect(mfrp_finish(&t) && mvk_stats.destroyed == gone + 1, "and goes when the job has run");
        expect(pixels(a, 0xffff0000u), "having drawn");
    }
    mvk_batch_force(-1);
    mvk_bo_release(a), mvk_bo_release(red);
}
static bool barrier_overtook;
static pthread_t overtaking;
static void overtake(void) {
    mvk_batch_test_point = NULL;
    barrier_done = 0;
    if (pthread_create(&overtaking, NULL, barrier, NULL)) return;
    for (unsigned i = 0; i < 200 && !barrier_done; i++)
        usleep(1000);
    barrier_overtook = barrier_done;
}
/* What a pass drew counts as to be written back only once the pass is in the batch: a barrier of another thread in
 * between would write back an image whose commands have not run. */
static void dirty_with_the_pass(void) {
    struct mfrp_pipeline *quad = plain_pipeline("v_plain", "f_color");
    const uint32_t red = colour(1, 0, 0), a = filled(32 * 128, 0), all32[4] = {0, 0, 32, 32};
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    barrier_overtook = true;
    mvk_batch_test_point = overtake;
    expect(quad && step(quad, a, red, 0, all32, &t), "a pass");
    expect(!barrier_overtook, "a barrier of another thread waits until the pass is in the batch");
    pthread_join(overtaking, NULL);
    expect(mfrp_finish(&t) && pixels(a, 0xffff0000u), "and then its pixels are there");
    mvk_batch_force(-1);
    mvk_bo_release(a), mvk_bo_release(red);
    mfrp_pipeline_destroy(quad);
}
static unsigned marks, marked_rows;
static void mark(uint32_t sid, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    (void)sid, (void)w, (void)h, (void)x0, (void)x1;
    marks++;
    marked_rows = y1 - y0;
}
/* A tracked output is reported as drawn when it is: it does not end the batch by itself. */
static void tracked_output(void) {
    const uint32_t a = filled(32 * 128, 0);
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    char why[300] = "";
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(a, 80, 128, 2)};
    const uint64_t jobs = mvk_stats.jobs;
    for (unsigned i = 0; i < 2; i++) {
        struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
        if (!p) return expect(false, "a pass");
        mfrp_track_output(p, (struct mfrp_output){.sid = 1, .width = 32, .height = 32, .mark = mark});
        mfrp_enqueue(p, &t);
        expect(mfrp_pass_end(p, NULL, why, sizeof why), "a pass into a tracked output");
    }
    expect(mvk_stats.jobs == jobs && !marks, "queued like any other, and not yet reported");
    mfrp_desktop_barrier();
    expect(mvk_stats.jobs == jobs + 1 && marks == 2 && marked_rows == 32, "reported when the job has run");
    mvk_batch_force(-1);
    mvk_bo_release(a);
}
/* The CPU's cache maintenance, and its reads, wait for what writes the memory: not for what only reads it, as the
 * passes before the next one read the buffers it fills. */
/* A surface that is let go and wanted again, as WindowServer does for every picture, is not mapped again. */
static void keeps_imports(void) {
    const uint32_t id = test_surface(32, 32), other = test_surface(32, 32);
    const uint64_t before = mvk_stats.imports;
    mvk_batch_force(2);
    uint32_t h = mvk_bo_import(id);
    struct mvk_bo first, again;
    expect(h && mvk_bo_get(h, &first) && mvk_stats.imports == before + 1, "an import");
    const uint32_t second = mvk_bo_import(id);
    expect(second && mvk_stats.imports == before + 2, "one that is in use is not handed out twice");
    mvk_bo_release(h);
    expect(!mvk_bo_get(h, &again) || again.buffer != first.buffer, "its handle is gone");
    h = mvk_bo_import(id);
    expect(h && mvk_bo_get(h, &again) && again.buffer == first.buffer && again.address != first.address &&
               mvk_stats.imports == before + 2,
           "the same mapping, a new address");
    const uint32_t o = mvk_bo_import(other);
    expect(o && mvk_stats.imports == before + 3, "another surface is mapped");
    mvk_batch_force(0);
    mvk_bo_release(h), mvk_bo_release(second), mvk_bo_release(o);
    h = mvk_bo_import(id);
    expect(h && mvk_stats.imports == before + 4, "without batching nothing is kept");
    mvk_batch_force(1);
    mvk_bo_release(h);
    h = mvk_bo_import(id);
    expect(h && mvk_stats.imports == before + 5, "nor in a program: nothing would let go of it once it is idle");
    mvk_bo_release(h);
    mvk_batch_force(-1);
}
/* A job fails that something else than the end of a command buffer has asked for: the command buffer is told. */
static VKAPI_ATTR VkResult VKAPI_CALL no_submit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    (void)q, (void)n, (void)s, (void)f;
    return VK_ERROR_DEVICE_LOST;
}
static void tells_who_failed(void) {
    mvk_batch_force(1);
    const uint32_t a = filled(32 * 128, 0), b = filled(32 * 128, 0);
    struct mfrp_ticket t = {0}, u = {0};
    struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(a, 80, 128, 2)};
    expect(queued(&d, &t), "a pass of one command buffer");
    d.color[0] = attachment(b, 80, 128, 2);
    expect(queued(&d, &u), "and of another");
    const __typeof__(vk.QueueSubmit) works = vk.QueueSubmit;
    vk.QueueSubmit = no_submit;
    mfrp_wait_cpu(a, 1);
    vk.QueueSubmit = works;
    expect(!mfrp_finish(&t) && !mfrp_finish(&u), "both hear that the job failed, which a wait has submitted");
    expect(queued(&d, &t) && mfrp_finish(&t) && pixels(b, 0xffffffffu), "the next one runs");
    mvk_batch_force(-1);
    mvk_bo_release(a), mvk_bo_release(b);
}
static void waits_for_writers(void) {
    struct mfrp_pipeline *quad = plain_pipeline("v_plain", "f_color");
    const uint32_t red = colour(1, 0, 0), a = filled(32 * 128, 0), all32[4] = {0, 0, 32, 32};
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    const uint64_t jobs = mvk_stats.jobs;
    expect(quad && step(quad, a, red, 0, all32, &t), "a pass that reads a vertex buffer");
    mvk_plugin_sync(red);
    mfrp_wait_cpu(red, 1);
    mfrp_wait_queued_access(red, 0, 1);
    mfrp_wait_queued_access(a, 0, 1);
    expect(mvk_stats.jobs == jobs, "what only reads a buffer does not run for its cache maintenance");
    mfrp_wait_cpu(0, 1);
    expect(mvk_stats.jobs == jobs, "nor for a buffer in host memory: no pass writes that");
    mvk_plugin_sync(a);
    expect(mvk_stats.jobs == jobs + 1 && pixels(a, 0xffff0000u), "what writes it does");
    expect(step(quad, a, red, 0, all32, &t), "another pass");
    mfrp_wait_cpu(a, 1);
    expect(mvk_stats.jobs == jobs + 2, "and for a read by the CPU");
    expect(step(quad, a, red, 0, all32, &t), "another");
    mfrp_wait_cpu(red, 0);
    expect(mvk_stats.jobs == jobs + 3, "a write by the CPU waits for readers too");
    expect(mfrp_finish(&t), "nothing failed");
    mvk_batch_force(-1);
    mvk_bo_release(a), mvk_bo_release(red);
    mfrp_pipeline_destroy(quad);
}
static void *destroy_kernel(void *pipeline) {
    mfcs_pipeline_destroy(pipeline);
    return NULL;
}
/* A kernel destroyed by another thread while the batch still has to run its dispatch: it has run when the destruction
 * returns. */
static void kernel_destroyed_while_pending(void) {
    size_t length;
    const void *code = metal_bitcode("pectin_generate_mip", &length);
    char why[300] = "";
    struct mfcs_pipeline *half =
        mfcs_pipeline_create(code, length, "pectin_generate_mip", NULL, why, sizeof why);
    const uint32_t from = filled(32 * 128, 0x33), to = filled(16 * 64, 0);
    mvk_batch_force(1);
    struct mfrp_ticket t = {0};
    static struct mfcs_bindings b;
    b.textures[0] =
        (struct mfcs_texture){.handle = from, .width = 32, .height = 32, .pitch = 128, .pixel_format = 80};
    b.textures[1] =
        (struct mfcs_texture){.handle = to, .width = 16, .height = 16, .pitch = 64, .pixel_format = 80};
    b.samplers[0] = (struct mfcs_sampler){.valid = 1, .min_linear = 1, .mag_linear = 1, .normalized = 1};
    b.queue_behind = 1;
    b.ticket = &t;
    const uint32_t groups[3] = {2, 2, 1}, local[3] = {8, 8, 1};
    const uint64_t jobs = mvk_stats.jobs;
    expect(half && mfcs_dispatch(half, &b, groups, local, NULL, why, sizeof why) && b.queued &&
               mvk_stats.jobs == jobs,
           "a queued dispatch");
    pthread_t other;
    expect(!pthread_create(&other, NULL, destroy_kernel, half) && !pthread_join(other, NULL), "destroyed");
    struct mvk_bo bo;
    expect(mvk_stats.jobs == jobs + 1 && mvk_bo_get(to, &bo) && *(uint8_t *)bo.map == 0x33,
           "its dispatch ran while it lived");
    expect(mfrp_finish(&t), "nothing failed");
    mvk_batch_force(-1);
    mvk_bo_release(from), mvk_bo_release(to);
    if (why[0]) printf("  %s\n", why);
}
/* A kernel joins a batch only if it writes no buffers: every way of writing one must be seen. */
enum buffer_write {
    PLAIN,
    ATOMIC,
    SWAP,
    GLOBAL,
    GLOBAL_ATOMIC,
    GLOBAL_SWAP,
    IMAGE_ATOMIC,
    BINDLESS,
    WRITES,
    NONE
};
static bool stores(enum buffer_write how) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, NULL, "writes");
    nir_def *zero = nir_imm_int(&b, 0), *address = nir_imm_int64(&b, 0), *at = nir_imm_ivec4(&b, 0, 0, 0, 0);
    switch (how) {
    case PLAIN:
        nir_store_ssbo(&b, zero, zero, zero, .write_mask = 1, .align_mul = 4);
        break;
    case ATOMIC:
        nir_ssbo_atomic(&b, 32, zero, zero, zero, .atomic_op = nir_atomic_op_iadd);
        break;
    case SWAP:
        nir_ssbo_atomic_swap(&b, 32, zero, zero, zero, zero, .atomic_op = nir_atomic_op_cmpxchg);
        break;
    case GLOBAL:
        nir_store_global(&b, zero, address, .write_mask = 1, .align_mul = 4);
        break;
    case GLOBAL_ATOMIC:
        nir_global_atomic(&b, 32, address, zero, .atomic_op = nir_atomic_op_iadd);
        break;
    case GLOBAL_SWAP:
        nir_global_atomic_swap(&b, 32, address, zero, zero, .atomic_op = nir_atomic_op_cmpxchg);
        break;
    case IMAGE_ATOMIC:
        nir_image_atomic(&b, 32, zero, at, zero, zero, .image_dim = GLSL_SAMPLER_DIM_2D,
                         .format = PIPE_FORMAT_R32_UINT, .atomic_op = nir_atomic_op_iadd);
        break;
    case BINDLESS:
        nir_bindless_image_store(&b, zero, at, zero, nir_imm_ivec4(&b, 0, 0, 0, 0), zero,
                                 .image_dim = GLSL_SAMPLER_DIM_2D);
        break;
    default:
        nir_load_ssbo(&b, 1, 32, zero, zero, .align_mul = 4);
        break;
    }
    struct mvk_stage stage = {.nir = b.shader};
    mvk_stage_scan(&stage);
    ralloc_free(b.shader);
    return stage.stores;
}
static void buffer_writes_seen(void) {
    for (unsigned how = PLAIN; how < WRITES; how++) {
        if (!stores(how)) printf("  write %u is not seen\n", how);
        expect(stores(how), "a kernel that writes a buffer");
    }
    expect(!stores(NONE), "one that only reads");
}
/* The memory of a 4K half-float picture is used again for the next one. */
static void keeps_memory(void) {
    mvk_batch_force(1);
    const uint32_t type = gpu.memory_type;
    uint64_t size = 3840ull * 2160 * 8, again = size;
    const VkDeviceMemory first = mvk_memory_get(&size, type);
    const uint64_t before = mvk_stats.memories;
    mvk_memory_put(first, size, type);
    const VkDeviceMemory second = mvk_memory_get(&again, type);
    expect(first && second == first && mvk_stats.memories == before, "a 4K picture's memory is kept");
    mvk_memory_put(second, again, type);
    mvk_batch_force(-1);
}
void checks_batch(void) {
    keeps_memory();
    buffer_writes_seen();
    kernel_destroyed_while_pending();
    keeps_imports();
    tells_who_failed();
    waits_for_writers();
    batched();
    goes_on();
    triple();
    with_depth();
    batched_reads();
    views_shared();
    handle_named_again();
    barrier_meanwhile();
    destroyed_while_pending();
    dirty_with_the_pass();
    tracked_output();
    refused_on_request();
    flushed_rows();
}
