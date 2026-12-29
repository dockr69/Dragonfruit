/* A mipmapped texture whose levels are drawn into and which is then sampled with all of them, as a game's atlas of
 * blocks is (mvk_mips.c). Every level is compared with what the CPU knows it has to hold. */
#include "checks.h"
#include "mvk_plugin.h"

enum { LEVELS = 5, BASE = 1024 };
static struct mfrp_pipeline *quad, *level_of;
static struct mfcs_texture whole; /* all levels */
static uint8_t *model;
static uint32_t offset_of[LEVELS], total;

static uint32_t side(unsigned l) {
    return BASE >> l;
}
static uint32_t *in_model(unsigned l) {
    return (uint32_t *)(model + offset_of[l]);
}
static uint32_t *in_memory(unsigned l) {
    struct mvk_bo bo;
    return mvk_bo_get(whole.handle, &bo) ? (uint32_t *)((uint8_t *)bo.map + offset_of[l]) : NULL;
}
static void rect(unsigned l, const uint32_t *r, uint32_t value) {
    for (uint32_t y = r[1]; y < r[3]; y++)
        for (uint32_t x = r[0]; x < r[2]; x++)
            in_model(l)[y * side(l) + x] = value;
}
/* The CPU fills a rectangle of a level, having waited. */
static void write(unsigned l, const uint32_t *r, uint32_t value) {
    mfrp_wait_cpu(whole.handle, 0);
    rect(l, r, value);
    for (uint32_t y = r[1]; y < r[3]; y++)
        memcpy(in_memory(l) + y * side(l) + r[0], in_model(l) + y * side(l) + r[0], 4 * (r[2] - r[0]));
}
/* A pass that draws one colour into a rectangle of a level. x0 and x1 in steps of 16, as the box is. */
static bool draw(unsigned l, const uint32_t *r, uint32_t vertices, uint32_t value, struct mfrp_ticket *t) {
    char why[300] = "";
    const struct mfrp_pass_desc d = {.width = side(l), .height = side(l), .color[0] = {.pixel_format = 80,
                                     .handle = whole.handle, .offset = offset_of[l], .width = side(l),
                                     .height = side(l), .pitch = 4 * side(l), .load = 1, .store = 1}};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    struct mfrp_draw_state st = {.pipeline = quad, .viewport = {0, 0, side(l), side(l), 0, 1}, .depth_compare = 7,
                                 .has_scissor = 1, .scissor = {r[0], r[1], r[2] - r[0], r[3] - r[1]}};
    st.vs.buffers[1].handle = vertices;
    const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
    const bool drawn = p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (p) mfrp_enqueue(p, t);
    const bool ok = p && mfrp_pass_end(p, NULL, why, sizeof why) && drawn;
    if (!ok) printf("  %s\n", why);
    rect(l, r, value);
    return ok;
}
/* What a view of the texture showed, and what it should have, once the passes have run */
struct shown {
    uint32_t out[LEVELS];
    uint8_t *expected;
    unsigned levels;
};
/* A pass for each level of the view: it reads the level into a buffer of its size. */
static bool show(struct shown *s, const struct mfcs_texture *view, struct mfrp_ticket *t) {
    bool ok = true;
    s->levels = view->levels;
    s->expected = malloc(total);
    memcpy(s->expected, model, total);
    for (unsigned l = 0; l < view->levels; l++) {
        char why[300] = "";
        s->out[l] = filled(4ull * side(l) * side(l), 0);
        const struct mfrp_pass_desc d = {.width = side(l), .height = side(l), .color[0] = {.pixel_format = 80,
                                         .handle = s->out[l], .width = side(l), .height = side(l),
                                         .pitch = 4 * side(l), .load = 2, .store = 1}};
        struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
        struct mfrp_draw_state st = {.pipeline = level_of, .viewport = {0, 0, side(l), side(l), 0, 1},
                                     .depth_compare = 7};
        const uint32_t level = l;
        st.fs.textures[0] = *view;
        st.fs.buffers[0].bytes = &level, st.fs.buffers[0].bytes_len = sizeof level;
        const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
        const bool drawn = p && mfrp_draw(p, &st, &dr, why, sizeof why);
        if (p) mfrp_enqueue(p, t);
        ok = p && mfrp_pass_end(p, NULL, why, sizeof why) && drawn && ok;
        if (why[0]) printf("  %s\n", why);
    }
    return ok;
}
/* swapped: the view reads red for blue */
static bool right(struct shown *s, bool swapped) {
    bool ok = true;
    for (unsigned l = 0; l < s->levels; l++) {
        struct mvk_bo bo;
        if (!mvk_bo_get(s->out[l], &bo)) return false;
        const uint32_t *got = bo.map, *want = (const uint32_t *)(s->expected + offset_of[l]);
        for (uint32_t i = 0; i < side(l) * side(l); i++) {
            const uint32_t v = want[i], w = swapped ? (v & 0xff00ff00u) | (v >> 16 & 0xff) | (v & 0xff) << 16 : v;
            if (got[i] == w) continue;
            if (ok) printf("  level %u pixel %u,%u is %08x, not %08x\n", l, i % side(l), i / side(l), got[i], w);
            ok = false;
        }
        mvk_bo_release(s->out[l]);
    }
    free(s->expected);
    return ok;
}
static bool sampled(const struct mfcs_texture *view, bool swapped, struct mfrp_ticket *t) {
    struct shown s;
    const bool ran = show(&s, view, t) && mfrp_finish(t);
    return right(&s, swapped) && ran;
}
static bool memory_has_all(void) {
    for (unsigned l = 0; l < LEVELS; l++)
        if (memcmp(in_memory(l), in_model(l), 4ull * side(l) * side(l))) return false;
    return true;
}
static void make(void) {
    total = 0;
    whole = (struct mfcs_texture){.width = BASE, .height = BASE, .pitch = 4 * BASE, .pixel_format = 80, .levels = LEVELS};
    for (unsigned l = 0; l < LEVELS; l++) {
        offset_of[l] = total;
        whole.level_offset[l] = l ? total : 0, whole.level_pitch[l] = 4 * side(l);
        total += 4 * side(l) * side(l);
    }
    model = malloc(total);
    whole.handle = filled(total, 0);
    mvk_bo_texture(whole.handle);
    for (unsigned l = 0; l < LEVELS; l++)
        write(l, (uint32_t[4]){0, 0, side(l), side(l)}, 0x01010101u * (l + 1));
}
/* The bytes of all outputs of one look at all levels */
static uint64_t outputs(void) {
    return total;
}
static uint64_t bytes(const uint32_t *r) {
    return 4ull * (r[2] - r[0]) * (r[3] - r[1]);
}
static const uint32_t A[4] = {16, 10, 64, 40}, B[4] = {32, 20, 48, 36}, C[4] = {0, 0, 16, 8}, D[4] = {64, 50, 96, 60};
/* A pass leaves white in memory for images of a level's size: a new one of that size may get it. */
static bool used_memory(unsigned l) {
    const uint32_t other = filled(4ull * side(l) * side(l), 0);
    struct mfrp_pass_desc d = {.width = side(l), .height = side(l), .color[0] = {.pixel_format = 80, .handle = other,
                               .width = side(l), .height = side(l), .pitch = 4 * side(l), .load = 2, .store = 1,
                               .clear = {1, 1, 1, 1}}};
    struct mfrp_ticket t = {0};
    const bool ok = queued(&d, &t) && mfrp_finish(&t);
    mvk_bo_release(other);
    return ok;
}
static void drawn_and_sampled(uint32_t red, uint32_t blue, uint32_t green) {
    const uint32_t RED = 0xffff0000u, BLUE = 0xff0000ffu, GREEN = 0xff00ff00u;
    struct mfrp_ticket t = {0};
    bool ok = true;
    for (unsigned l = 0; l < LEVELS; l++)
        ok = draw(l, A, red, RED, &t) && ok;
    expect(ok && sampled(&whole, false, &t), "all levels are drawn into and sampled");

    /* the next picture changes parts of some levels: the sampled image gets those, memory is not the way */
    struct mvk_stats was = mvk_stats;
    expect(draw(0, B, blue, BLUE, &t) && draw(1, C, green, GREEN, &t) && draw(3, B, blue, BLUE, &t) &&
               sampled(&whole, false, &t),
           "parts of some levels are drawn and sampled");
    expect(mvk_stats.texture_in == was.texture_in, "the texture is not read from memory again");
    /* level 3 is too small to stay, and goes to memory with the submission */
    expect(mvk_stats.target_out - was.target_out == outputs() + bytes(B), "only the small level is written back");
    expect(mvk_stats.levels_copied - was.levels_copied == bytes(B) + bytes(C) + bytes(B), "what was drawn is copied");
    was = mvk_stats;
    expect(sampled(&whole, false, &t) && mvk_stats.levels_copied == was.levels_copied &&
               mvk_stats.texture_in == was.texture_in && mvk_stats.target_out - was.target_out == outputs(),
           "nothing drawn: nothing copied");

    /* a small level's image goes with its submission: what it drew comes from memory, that box only */
    was = mvk_stats;
    expect(draw(3, A, green, GREEN, &t) && mfrp_finish(&t) && sampled(&whole, false, &t), "drawn, submitted, sampled");
    expect(mvk_stats.texture_in - was.texture_in == bytes(A) && mvk_stats.levels_copied == was.levels_copied,
           "from memory, and only what was drawn");
    /* the level's image is new and has the later box only: the older one is loaded into it first */
    expect(draw(3, A, blue, BLUE, &t) && mfrp_finish(&t) && used_memory(3) && draw(3, D, red, RED, &t) &&
               sampled(&whole, false, &t),
           "a box from before and one from after the level's image was made");
    /* memory changes after the image was made, by the write-back of what it has already */
    was = mvk_stats;
    expect(draw(2, (uint32_t[4]){0, 0, 256, 256}, red, RED, &t) && sampled(&whole, false, &t) &&
               sampled(&whole, false, &t),
           "a whole small level is drawn and sampled twice");
    expect(mvk_stats.stale == was.stale && mvk_stats.texture_in == was.texture_in, "and the image stays");

    mfrp_wait_cpu(whole.handle, 1);
    expect(memory_has_all(), "the CPU reads: memory has all levels");
    expect(sampled(&whole, false, &t), "sampled after that");

    write(2, D, 0x44444444u);
    write(0, C, 0x55555555u);
    expect(draw(0, D, red, RED, &t) && draw(2, C, blue, BLUE, &t) && sampled(&whole, false, &t),
           "drawn over what the CPU wrote, and sampled");
    expect(draw(1, A, blue, BLUE, &t), "drawn");
    write(4, C, 0x66666666u);
    expect(draw(4, B, red, RED, &t) && sampled(&whole, false, &t), "the CPU writes between a draw and the sampling");
    mfrp_wait_cpu(whole.handle, 1);
    expect(memory_has_all(), "and memory has both");
}
/* A kernel writes a part of level 1, between passes that draw. */
static void kernel_writes(uint32_t red, uint32_t green) {
    size_t length;
    const void *code = metal_bitcode("k_image", &length);
    char why[300] = "";
    struct mfcs_pipeline *k = mfcs_pipeline_create(code, length, "k_image", NULL, why, sizeof why);
    const uint32_t from = filled(32 * 128, 0x33);
    static struct mfcs_bindings b;
    b.textures[0] = (struct mfcs_texture){.handle = from, .width = 32, .height = 32, .pitch = 128, .pixel_format = 80};
    b.textures[1] = (struct mfcs_texture){.handle = whole.handle, .offset = offset_of[1], .width = side(1),
                                          .height = side(1), .pitch = 4 * side(1), .pixel_format = 80};
    b.samplers[0] = (struct mfcs_sampler){.valid = 1, .normalized = 1};
    struct mfrp_ticket t = {0};
    b.queue_behind = 1, b.ticket = &t;
    expect(draw(1, A, red, 0xffff0000u, &t) && draw(0, A, green, 0xff00ff00u, &t) && sampled(&whole, false, &t),
           "drawn and sampled before a kernel");
    expect(draw(1, D, green, 0xff00ff00u, &t), "drawn");
    expect(k && mfcs_dispatch(k, &b, (uint32_t[3]){4, 4, 1}, (uint32_t[3]){8, 8, 1}, NULL, why, sizeof why),
           "a kernel writes a level");
    rect(1, (uint32_t[4]){0, 0, 32, 32}, 0x33333333u);
    expect(sampled(&whole, false, &t), "what it wrote is sampled, over and beside what was drawn");
    if (why[0]) printf("  %s\n", why);
    mfcs_pipeline_destroy(k);
    mvk_bo_release(from);
}
/* A pass draws into a level while it samples the texture's level above it, as mipmaps are made. */
static void sampled_by_its_own_pass(uint32_t blue) {
    struct mfrp_ticket t = {0};
    char why[300] = "";
    expect(sampled(&whole, false, &t) && draw(0, D, blue, 0xff0000ffu, &t), "level 0 is drawn into");
    const struct mfrp_pass_desc d = {.width = side(1), .height = side(1), .color[0] = {.pixel_format = 80,
                                     .handle = whole.handle, .offset = offset_of[1], .width = side(1),
                                     .height = side(1), .pitch = 4 * side(1), .load = 1, .store = 1}};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    struct mfrp_draw_state st = {.pipeline = level_of, .viewport = {0, 0, side(1), side(1), 0, 1}, .depth_compare = 7,
                                 .has_scissor = 1, .scissor = {0, 0, 128, 128}};
    const uint32_t level = 0;
    st.fs.textures[0] = whole;
    st.fs.buffers[0].bytes = &level, st.fs.buffers[0].bytes_len = sizeof level;
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    const bool drawn = p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (p) mfrp_enqueue(p, &t);
    expect(p && mfrp_pass_end(p, NULL, why, sizeof why) && drawn, "a pass samples the texture it draws into");
    for (uint32_t y = 0; y < 128; y++)
        memcpy(in_model(1) + y * side(1), in_model(0) + y * side(0), 4 * 128);
    expect(sampled(&whole, false, &t), "and it is right afterwards");
}
/* A level is drawn into as a texture of another format: that is no level of this texture any more, only its bytes */
static void another_format(uint32_t red) {
    struct mfrp_ticket t = {0};
    char why[300] = "";
    expect(sampled(&whole, false, &t), "sampled");
    const struct mfrp_pass_desc d = {.width = side(2), .height = side(2), .color[0] = {.pixel_format = 70,
                                     .handle = whole.handle, .offset = offset_of[2], .width = side(2),
                                     .height = side(2), .pitch = 4 * side(2), .load = 1, .store = 1}};
    char name[] = "v_plain";
    struct mfrp_pipeline_desc pd = {.vs_name = name, .fs_name = "f_color", .rasterization_enabled = 1,
                                    .has_vertex_desc = 1, .attr = {{31, 1, 0}, {31, 1, 16}},
                                    .layout[1] = {32, 1, 1}, .color[0] = {.pixel_format = 70, .write_mask = 15,
                                                                          .src_rgb = 1, .src_a = 1}};
    pd.vs_bitcode = metal_bitcode(pd.vs_name, &pd.vs_size);
    pd.fs_bitcode = metal_bitcode(pd.fs_name, &pd.fs_size);
    struct mfrp_pipeline *rgba = mfrp_pipeline_create(&pd, why, sizeof why);
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    struct mfrp_draw_state st = {.pipeline = rgba, .viewport = {0, 0, side(2), side(2), 0, 1}, .depth_compare = 7};
    st.vs.buffers[1].handle = red;
    const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
    const bool drawn = rgba && p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (p) mfrp_enqueue(p, &t);
    expect(p && mfrp_pass_end(p, NULL, why, sizeof why) && drawn, "drawn as RGBA");
    /* red as RGBA is blue as BGRA */
    rect(2, (uint32_t[4]){0, 0, side(2), side(2)}, 0xff0000ffu);
    expect(sampled(&whole, false, &t), "its bytes are sampled");
    if (why[0]) printf("  %s\n", why);
    mfrp_pipeline_destroy(rgba);
}
/* Fewer levels, and another swizzle: images of their own of the same memory */
static void views(uint32_t red, uint32_t green) {
    struct mfrp_ticket t = {0};
    struct mfcs_texture fewer = whole, swapped = whole;
    fewer.levels = 3;
    swapped.swizzle = 4u | 3u << 8 | 2u << 16 | 5u << 24;
    expect(draw(0, A, red, 0xffff0000u, &t) && sampled(&whole, false, &t) && sampled(&fewer, false, &t) &&
               sampled(&swapped, true, &t),
           "three views of the texture");
    expect(draw(0, B, green, 0xff00ff00u, &t) && draw(2, B, red, 0xffff0000u, &t) && draw(4, C, green, 0xff00ff00u, &t) &&
               sampled(&fewer, false, &t),
           "one of them sees what is drawn");
    expect(draw(1, B, red, 0xffff0000u, &t) && sampled(&swapped, true, &t) && sampled(&whole, false, &t),
           "and the others, later");
}
/* The pictures that sample are in flight while the next ones draw, and while the texture is let go. */
static void in_flight(uint32_t red, uint32_t blue) {
    struct mfrp_ticket t = {0};
    struct shown first, second, third;
    expect(draw(0, A, red, 0xffff0000u, &t) && draw(2, A, red, 0xffff0000u, &t) && show(&first, &whole, &t) &&
               mvk_plugin_hand_over(),
           "a picture is handed over");
    expect(draw(0, B, blue, 0xff0000ffu, &t) && draw(2, B, blue, 0xff0000ffu, &t) && show(&second, &whole, &t) &&
               mvk_plugin_hand_over(),
           "and the next, which draws over");
    expect(draw(1, A, blue, 0xff0000ffu, &t) && draw(3, A, red, 0xffff0000u, &t) && show(&third, &whole, &t),
           "and one more");
    mvk_batch_released(whole.handle);
    mvk_bo_release(whole.handle);
    expect(mfrp_finish(&t), "the texture is gone meanwhile");
    expect(right(&first, false), "the first saw what it should");
    expect(right(&second, false), "the second");
    expect(right(&third, false), "the third");
}
void checks_mips(void) {
    mvk_batch_force(1);
    quad = plain_pipeline("v_plain", "f_color"), level_of = plain_pipeline("v_full", "f_level");
    const uint32_t red = colour(1, 0, 0), blue = colour(0, 0, 1), green = colour(0, 1, 0);
    make();
    drawn_and_sampled(red, blue, green);
    kernel_writes(red, green);
    sampled_by_its_own_pass(blue);
    another_format(red);
    views(red, green);
    in_flight(red, blue);
    free(model);
    mvk_bo_release(red), mvk_bo_release(blue), mvk_bo_release(green);
    mfrp_pipeline_destroy(quad), mfrp_pipeline_destroy(level_of);
    mvk_batch_force(-1);
}
