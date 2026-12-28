/* Large textures' images stay from one submission to the next, until something writes their memory (mvk_lasting.c). */
#include "checks.h"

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
static void drawn_in_place(uint32_t red, uint32_t blue) {
    for (int batch = 0; batch < 2; batch++) {
        mvk_batch_force(batch), mvk_direct_force(1);
        const uint32_t h = texture(0x11, true);
        const struct mvk_stats before = mvk_stats;
        struct mfrp_ticket t = {0};
        struct mvk_bo bo = {0};
        char why[300] = "";
        const struct mfrp_pass_desc d = {.width = WIDE, .height = HIGH, .color[0] = {.pixel_format = 80, .handle = h,
                                         .width = WIDE, .height = HIGH, .pitch = WIDE * 4, .load = 1, .store = 1}};
        const struct mfrp_draw dr = {.primitive = 4, .vertex_count = 4, .instance_count = 1};
        for (unsigned k = 0; k < 2; k++) {
            struct mfrp_pass *p = mfrp_pass_begin(&d, why, sizeof why);
            struct mfrp_draw_state st = {.pipeline = quad, .viewport = {0, 0, WIDE, k ? HIGH / 2 : HIGH, 0, 1}, .depth_compare = 7};
            st.vs.buffers[1].handle = k ? blue : red;
            const bool drew = p && mfrp_draw(p, &st, &dr, why, sizeof why);
            if (p) mfrp_enqueue(p, &t);
            expect(p && mfrp_pass_end(p, NULL, why, sizeof why) && drew && mfrp_finish(&t), "a pass draws into it");
        }
        expect(mvk_stats.target_in == before.target_in && mvk_stats.target_out == before.target_out, "without copies");
        const uint32_t *px = mvk_bo_get(h, &bo) ? bo.map : NULL;
        expect(px && px[0] == 0xff0000ff && px[WIDE * HIGH - 1] == 0xffff0000, "and memory has both passes");
        expect(shows(h, 0xff0000ff, false), "it is sampled without a copy");
        mvk_bo_release(h);
    }
    mvk_direct_force(-1), mvk_batch_force(1);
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
    drawn_in_place(red, blue);
    mvk_bo_release(h), mvk_bo_release(other), mvk_bo_release(red), mvk_bo_release(blue);
    mfrp_pipeline_destroy(quad), mfrp_pipeline_destroy(copy);
    mvk_batch_force(-1);
}
