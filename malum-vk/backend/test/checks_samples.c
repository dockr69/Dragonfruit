/* Textures with four samples per pixel: how long the samples last, and what must not be seen (mvk_samples.c) */
#include "checks.h"
#include "mvk_plugin.h"

enum { ROW = 32 * 4, ALL = ROW * 32, SAMPLES = 4 * ALL };
static const uint32_t white = 0xffffffff;
/* samples in 'from' at 'offset', resolved into 'to' */
static struct mfrp_pass_desc pass(uint32_t from, uint32_t offset, uint32_t to, uint8_t load) {
    struct mfrp_pass_desc d = {.width = 32, .height = 32, .samples = 4, .color[0] = attachment(from, 80, 2 * ROW, load)};
    d.color[0].offset = offset;
    d.color[0].resolve_handle = to;
    d.color[0].resolve_pitch = ROW;
    d.color[0].resolve = to != 0;
    return d;
}
static bool run(const struct mfrp_pass_desc *d) {
    char why[300] = "";
    struct mfrp_pass *p = mfrp_pass_begin(d, why, sizeof why);
    return p && mfrp_pass_end(p, NULL, why, sizeof why);
}
static struct mfcs_texture texture(uint32_t handle, uint32_t format) {
    return (struct mfcs_texture){.handle = handle, .width = 32, .height = 32, .pitch = 2 * ROW, .pixel_format = format,
                                 .kind = MFCS_TEX_2D_MS};
}
void checks_samples(void) {
    char why[300] = "";
    const uint32_t a = mvk_bo_create(2 * SAMPLES), b = mvk_bo_create(SAMPLES), to = filled(ALL, 0x5a);
    mvk_bo_texture(b);
    struct mfrp_pass_desc d = pass(a, 0, to, 1);
    expect(run(&d) && pixels(to, 0), "samples nothing has drawn yet are 0");
    d = pass(a, 0, 0, 2);
    struct mfrp_pass_desc read = pass(a, 0, to, 1);
    expect(run(&d) && run(&read) && pixels(to, white), "samples last from one pass to another");

    /* the store action, as set at the end of the pass */
    for (unsigned resolve = 0; resolve < 2; resolve++) {
        const uint32_t late = filled(ALL, 0x5a);
        read = pass(a, 0, late, 1);
        read.color[0].resolve = !resolve;
        struct mfrp_pass *p = mfrp_pass_begin(&read, why, sizeof why);
        expect(p && mfrp_pass_set_color_store(p, 0, 1, (uint8_t)resolve, why, sizeof why) &&
                   mfrp_pass_end(p, NULL, why, sizeof why) && pixels(late, resolve ? white : 0x5a5a5a5a),
               resolve ? "a resolve that the end of the pass asks for" : "no resolve when the end of the pass has none");
        mvk_bo_release(late);
    }

    /* copies: the box and nothing else */
    const struct mfcs_texture from = texture(a, 80), into = texture(b, 80);
    read = pass(b, 0, to, 1);
    expect(mvk_samples_copy(&from, 0, 0, &into, 8, 4, 16, 2, why, sizeof why) && run(&read), "samples are copied");
    struct mvk_bo bo;
    bool ok = mvk_bo_get(to, &bo);
    for (unsigned y = 0; ok && y < 32; y++)
        for (unsigned x = 0; ok && x < 32; x++)
            ok = ((uint32_t *)bo.map)[y * 32 + x] == (x >= 8 && x < 24 && y >= 4 && y < 6 ? white : 0);
    expect(ok, "a copy of samples fills its box only");
    expect(!mvk_samples_copy(&from, 20, 0, &into, 0, 0, 16, 2, why, sizeof why) &&
               !mvk_samples_copy(&from, 0, 0, &into, 0, 31, 16, 2, why, sizeof why) &&
               !mvk_samples_copy(&from, 0, UINT32_MAX, &into, 0, 0, 1, 2, why, sizeof why),
           "a copy of samples past a texture is refused");
    expect(!mvk_samples_copy(&from, 0, 0, &from, 8, 8, 4, 4, why, sizeof why), "a copy within one texture is refused");

    /* the texture's own memory as another format; as sRGB it is the same texture */
    d = pass(b, 0, to, 1);
    d.color[0].pixel_format = 55;
    expect(!run(&d), "samples as another pixel format are refused");
    d.color[0].pixel_format = 81;
    expect(run(&d), "samples as sRGB");

    /* a heap: the texture that overlaps another ends it, one beside it does not */
    d = pass(a, SAMPLES, to, 2);
    read = pass(a, 0, to, 1);
    expect(run(&d) && run(&read) && pixels(to, white), "a texture beside another in a heap");
    d = pass(a, SAMPLES / 2, 0, 2);
    expect(run(&d) && run(&read) && pixels(to, 0), "a texture over another in a heap");
    d = pass(a, SAMPLES + 4, to, 2);
    expect(!run(&d), "samples past the buffer are refused");
    d = pass(a, 0, to, 2);
    d.samples = 2;
    expect(!run(&d), "two samples per pixel are refused");
    mvk_bo_release(a), mvk_bo_release(b), mvk_bo_release(to);
}
