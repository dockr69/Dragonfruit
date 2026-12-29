/* Large textures' images stay from one submission to the next, until something writes their memory (mvk_lasting.c). */
#include "checks.h"
#include "mvk_plugin.h"

enum { WIDE = 1024, HIGH = 2048, BYTES = WIDE * HIGH * 4 };
static struct mfrp_pipeline *quad, *copy;

static bool pass(uint32_t target, uint32_t pitch, struct mfrp_pipeline *pl, uint32_t vertices, uint32_t texture,
                 struct mfrp_ticket *ticket) {
    char why[300] = "";
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(target, 80, pitch, 1)};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    struct mfrp_draw_state st = {.pipeline = pl, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7};
    st.vs.buffers[1].handle = vertices;
    if (texture)
        st.fs.textures[0] = (struct mfcs_texture){
            .handle = texture, .width = WIDE, .height = HIGH, .pitch = WIDE * 4, .pixel_format = 80};
    const struct mfrp_draw dr = {.primitive = texture ? 3 : 4, .vertex_count = texture ? 3 : 4, .instance_count = 1};
    const bool drawn = p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (!drawn) printf("  %s\n", why);
    if (p) mfrp_enqueue(p, ticket);
    return p && mfrp_pass_end(p, NULL, why, sizeof why) && drawn;
}
/* A picture that shows the texture's corner: is it all of this colour, and was the texture read from its memory? */
static bool shows(uint32_t texture, uint32_t value, bool read) {
    const uint32_t target = mvk_bo_create(32 * 128);
    struct mfrp_ticket t = {0};
    const uint64_t before = mvk_stats.texture_in;
    const bool ran = pass(target, 128, copy, 0, texture, &t) && mfrp_finish(&t);
    const bool right = ran && pixels(target, value), was = mvk_stats.texture_in != before;
    if (!right || was != read) printf("  right %d, read %d\n", right, was);
    mvk_bo_release(target);
    return right && was == read;
}
static uint32_t texture(uint8_t value, bool own) {
    const uint32_t h = filled(BYTES, value);
    if (own) mvk_bo_texture(h);
    return h;
}
static void fill(uint32_t h, uint8_t value) {
    struct mvk_bo bo;
    if (mvk_bo_get(h, &bo)) memset(bo.map, value, BYTES);
}
/* An application's passes, which run one by one. */
static void in_an_application(uint32_t red) {
    mvk_batch_force(0);
    uint32_t h = texture(0x11, true);
    expect(shows(h, 0x11111111, true) && shows(h, 0x11111111, false) && shows(h, 0x11111111, false),
           "an application's texture is read once for several passes");
    mfrp_wait_cpu(h, 0);
    fill(h, 0x22);
    expect(shows(h, 0x22222222, true) && shows(h, 0x22222222, false), "again when the CPU has written it");
    expect(pass(h, WIDE * 4, quad, red, 0, NULL) && shows(h, 0xffff0000, true) && shows(h, 0xffff0000, false),
           "again when a pass has drawn into it");
    fill(h, 0x33);
    expect(shows(h, 0x33333333, true), "a write that nobody announced is noticed");

    /* another pass, and a write, while one is encoded */
    char why[300] = "";
    const uint32_t target = mvk_bo_create(32 * 128);
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(target, 80, 128, 1)};
    struct mfrp_draw_state st = {.pipeline = copy, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7};
    st.fs.textures[0] = (struct mfcs_texture){
        .handle = h, .width = WIDE, .height = HIGH, .pitch = WIDE * 4, .pixel_format = 80};
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    expect(p && mfrp_draw(p, &st, &dr, why, sizeof why), "a pass that samples it is begun");
    mfrp_wait_cpu(h, 0);
    fill(h, 0x44);
    expect(shows(h, 0x44444444, true), "a pass beside it sees what was written meanwhile");
    for (unsigned i = 0; i < 5000; i++)
        mvk_lasting_collect(mvk_lasting_next());
    expect(p && mfrp_pass_end(p, NULL, why, sizeof why) && pixels(target, 0x44444444),
           "and so does the pass that was begun before, whose image is still there");

    /* a pass that never runs fills nothing */
    mfrp_wait_cpu(h, 0);
    fill(h, 0x55);
    p = mfrp_pass_begin(&d, why, sizeof why);
    expect(p && mfrp_draw(p, &st, &dr, why, sizeof why), "a pass is begun");
    expect(shows(h, 0x55555555, true), "its image is nobody else's before it has run");
    mfrp_pass_abort(p);
    expect(shows(h, 0x55555555, false), "the other's is kept when it is given up");
    mvk_bo_release(target), mvk_bo_release(h);
    const uint32_t other = texture(0x66, false);
    mvk_direct_force(0);
    expect(shows(other, 0x66666666, true) && shows(other, 0x66666666, true),
           "a buffer the app can write is read each time");
    mvk_direct_force(1);
    expect(shows(other, 0x66666666, false), "or not copied at all: the GPU reads it where it is");
    fill(other, 0x77);
    expect(shows(other, 0x77777777, false), "with what the app has written since");
    mvk_direct_force(-1);
    mvk_bo_release(other);
    mvk_batch_force(1);
}
/* A large texture that an application draws into: the pass draws into its memory, and the next one samples it there. */
static bool draw_top(uint32_t h, uint32_t vertices, bool top, struct mfrp_ticket *t) {
    char why[300] = "";
    const struct mfrp_pass_desc d = {.width = WIDE, .height = HIGH, .color[0] = {.pixel_format = 80, .handle = h,
                                     .width = WIDE, .height = HIGH, .pitch = WIDE * 4, .load = 1, .store = 1}};
    const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
    struct mfrp_draw_state st = {.pipeline = quad, .viewport = {0, 0, WIDE, top ? HIGH / 2 : HIGH, 0, 1}, .depth_compare = 7};
    st.vs.buffers[1].handle = vertices;
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    const bool drew = p && mfrp_draw(p, &st, &dr, why, sizeof why);
    if (p) mfrp_enqueue(p, t);
    return p && mfrp_pass_end(p, NULL, why, sizeof why) && drew && mfrp_finish(t);
}
static bool memory_has(const uint32_t *px, uint32_t top, uint32_t bottom) {
    return px && px[0] == top && px[WIDE * HIGH / 2 - 1] == top && px[WIDE * HIGH / 2] == bottom && px[WIDE * HIGH - 1] == bottom;
}
/* An application's large target stays an image from one submission to the next (mvk_batch.c, "What stays"). */
static void drawn_and_stays(uint32_t red, uint32_t blue) {
    const uint32_t RED = 0xffff0000, BLUE = 0xff0000ff;
    const uint32_t h = texture(0x11, true), other = filled(WIDE * HIGH * 4, 0);
    struct mfrp_ticket t = {0};
    struct mvk_bo bo = {0}, seen = {0};
    if (!mvk_bo_get(h, &bo) || !mvk_bo_get(other, &seen)) return expect(false, "a target");
    const uint32_t *px = bo.map;
    const unsigned stayed = mvk_stays_count();
    expect(draw_top(h, red, false, &t) && mvk_stays_count() == stayed + 1, "a program's target stays");
    const struct mvk_stats before = mvk_stats;
    expect(draw_top(h, blue, true, &t) && draw_top(h, red, true, &t) && draw_top(h, blue, true, &t), "drawn on");
    expect(mvk_stats.target_in == before.target_in && mvk_stats.target_out == before.target_out, "without copies");
    expect(shows(h, BLUE, false), "it is sampled without a copy");
    mfrp_wait_resource(h);
    expect(memory_has(px, BLUE, RED), "a wait brings memory up to date, though nothing is pending");
    fill(h, 0x33);
    expect(draw_top(h, red, true, &t), "drawn after the CPU has written");
    mfrp_wait_cpu(h, 1);
    expect(memory_has(px, RED, 0x33333333), "over what the CPU wrote");
    /* its memory as a buffer: a copy */
    expect(draw_top(h, blue, false, &t), "drawn before a copy");
    const struct mvk_plugin_copy out = {.src = bo.address, .dst = seen.address, .src_row = WIDE, .dst_row = WIDE,
                                        .width = WIDE, .height = HIGH};
    expect(mvk_plugin_copy(&out) && memory_has(seen.map, BLUE, BLUE), "a copy reads what was drawn");
    mfrp_wait_cpu(other, 0);
    fill(other, 0x44);
    const struct mvk_plugin_copy in = {.src = seen.address, .dst = bo.address, .src_row = WIDE, .dst_row = WIDE,
                                       .width = WIDE, .height = HIGH};
    expect(draw_top(h, red, false, &t) && mvk_plugin_copy(&in) && draw_top(h, blue, true, &t), "drawn over a copy");
    mfrp_wait_cpu(h, 1);
    expect(memory_has(px, BLUE, 0x44444444), "it is under what is drawn");
    /* let go while memory is behind */
    expect(draw_top(h, red, false, &t), "drawn last");
    mvk_bo_release(h);
    expect(mvk_stays_count() == stayed, "it goes with its texture");
    mvk_bo_release(other);
}
/* Many targets: only some of them stay, for the batch has room for so many images. */
static void many_stay(uint32_t red) {
    enum { MANY = 400 };
    static uint32_t h[MANY];
    struct mfrp_ticket t = {0};
    unsigned drawn = 0, most = 0;
    uint64_t alone = 0;
    mvk_stays_force(1);
    for (unsigned i = 0; i < MANY; i++) {
        mvk_bo_texture(h[i] = filled(32 * 128, 0));
        drawn += pass(h[i], 128, quad, red, 0, &t) && mfrp_finish(&t);
        if (mvk_stays_count() > most) most = mvk_stays_count();
    }
    expect(drawn == MANY, "all of many targets are drawn");
    expect(most > 32 && most < 192, "some of them stay");
    alone = mvk_stats.jobs;
    expect(pass(h[0], 128, quad, red, 0, &t) && pass(h[MANY - 1], 128, quad, red, 0, &t) && mvk_stats.jobs == alone,
           "and passes still share a submission");
    expect(mfrp_finish(&t), "which runs");
    for (unsigned i = 0; i < MANY; i++)
        mvk_bo_release(h[i]);
    mvk_stays_force(-1);
}
/* Encoders side by side: only one pass at a time is batched. The other one's job reads and writes memory when it ends,
 * after what was batched and has ended meanwhile. */
static struct mfrp_pass *begin_on(uint32_t h, uint32_t vertices, uint32_t high) {
    char why[300] = "";
    const struct mfrp_pass_desc d = {.width = WIDE, .height = HIGH, .color[0] = {.pixel_format = 80, .handle = h,
                                     .width = WIDE, .height = HIGH, .pitch = WIDE * 4, .load = 1, .store = 1}};
    const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
    struct mfrp_draw_state st = {.pipeline = quad, .viewport = {0, 0, WIDE, high, 0, 1}, .depth_compare = 7};
    st.vs.buffers[1].handle = vertices;
    struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
    if (p && mfrp_draw(p, &st, &dr, why, sizeof why)) return p;
    mfrp_pass_abort(p);
    return NULL;
}
static bool sampled_as(uint32_t h, uint32_t value) {
    const uint32_t target = filled(32 * 128, 0);
    struct mfrp_ticket t = {0};
    const bool right = pass(target, 128, copy, 0, h, &t) && mfrp_finish(&t) && pixels(target, value);
    mvk_bo_release(target);
    return right;
}
static void side_by_side(uint32_t red, uint32_t blue) {
    const uint32_t RED = 0xffff0000, BLUE = 0xff0000ff, GREEN = 0xff00ff00;
    const uint32_t h = texture(0x11, true), small = filled(32 * 128, 0), green = colour(0, 1, 0);
    char why[300] = "";
    struct mvk_bo bo;
    struct mfrp_ticket t = {0}, u = {0};
    const struct mfrp_pass_desc d = {.width = 32, .height = 32, .color[0] = attachment(small, 80, 128, 2)};
    for (unsigned draws = 0; draws < 2 && mvk_bo_get(h, &bo); draws++) {
        expect(draw_top(h, red, false, &t), "a texture stays, all red");
        struct mfrp_pass *x = mfrp_pass_begin(&d, why, sizeof why), *y = begin_on(h, blue, HIGH / 2);
        if (!x || !y) return expect(false, "two passes are open");
        mfrp_enqueue(x, &t), mfrp_enqueue(y, &t);
        expect(mfrp_pass_end(x, NULL, why, sizeof why), "the batched one ends");
        if (draws) {
            struct mfrp_pass *z = begin_on(h, green, HIGH);
            if (z) mfrp_enqueue(z, &u);
            expect(z && mfrp_pass_end(z, NULL, why, sizeof why), "a third one draws all of the texture");
        } else
            expect(sampled_as(h, RED), "a third one samples the texture");
        expect(mfrp_pass_end(y, NULL, why, sizeof why) && mfrp_finish(&t) && mfrp_finish(&u), "the other one ends");
        expect(sampled_as(h, BLUE), "what it drew is sampled");
        mfrp_wait_cpu(h, 1);
        expect(memory_has(bo.map, BLUE, draws ? GREEN : RED), "and is in memory, over what was there");
    }
    mvk_bo_release(h), mvk_bo_release(small), mvk_bo_release(green);
}
void checks_lasting(void) {
    mvk_batch_force(1);
    quad = plain_pipeline("v_plain", "f_color"), copy = plain_pipeline("v_full", "f_read");
    const uint32_t red = colour(1, 0, 0), blue = colour(0, 0, 1);
    uint32_t h = texture(0x11, true);
    expect(shows(h, 0x11111111, true), "a large texture is read");
    expect(shows(h, 0x11111111, false) && shows(h, 0x11111111, false), "once for several pictures");
    mfrp_wait_cpu(h, 0);
    fill(h, 0x22);
    expect(shows(h, 0x22222222, true) && shows(h, 0x22222222, false), "again when the CPU has written it");

    struct mfrp_ticket t = {0};
    expect(pass(h, WIDE * 4, quad, red, 0, &t) && shows(h, 0xffff0000, true),
           "again when a pass of the same picture has drawn into it");
    /* that picture ended with writing the target back, after it was read */
    expect(shows(h, 0xffff0000, true) && shows(h, 0xffff0000, false), "and once more after it");
    expect(pass(h, WIDE * 4, quad, blue, 0, &t) && mfrp_finish(&t) && shows(h, 0xff0000ff, true),
           "again when a pass of the picture before has");
    mvk_batch_force(0);
    expect(pass(h, WIDE * 4, quad, red, 0, &t) && mfrp_finish(&t), "a pass that is not batched");
    mvk_batch_force(1);
    expect(shows(h, 0xffff0000, true), "ends it as well");
    expect(shows(h, 0xffff0000, false), "and it is kept again");

    const uint64_t stale = mvk_stats.stale;
    fill(h, 0x33);
    expect(shows(h, 0x33333333, true) && mvk_stats.stale == stale + 1, "a write that nobody announced is noticed");
    mvk_bo_release(h);
    h = texture(0x44, true);
    expect(shows(h, 0x44444444, true), "a new texture is not taken for one that is gone");
    const uint32_t other = texture(0x55, false);
    mvk_direct_force(0);
    expect(shows(other, 0x55555555, true) && shows(other, 0x55555555, true), "a buffer the app can write is read each time");
    mvk_direct_force(1);
    expect(shows(other, 0x55555555, false), "or where it is, by an application's batch");
    fill(other, 0x66);
    expect(shows(other, 0x66666666, false), "with what was written since");
    mvk_direct_force(-1);
    expect(shows(h, 0x44444444, false), "beside the one that is kept");
    for (unsigned i = 0; i < 250; i++)
        mvk_lasting_collect(mvk_lasting_next());
    expect(shows(h, 0x44444444, true), "one that is not used for a while is given up");
    in_an_application(red);
    drawn_and_stays(red, blue);
    many_stay(red);
    side_by_side(red, blue);
    mvk_bo_release(h), mvk_bo_release(other), mvk_bo_release(red), mvk_bo_release(blue);
    mfrp_pipeline_destroy(quad), mfrp_pipeline_destroy(copy);
    mvk_batch_force(-1);
}
