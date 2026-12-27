/* What a layered pass and a pass with depth and stencil in two textures refuse (mvk_pass.c, mvk_planes.c) */
#include "checks.h"

enum { ROW = 32 * 4, SLICE = ROW * 32 };
static bool runs(const struct mfrp_pass_desc *d) {
    char why[300] = "";
    struct mfrp_pass *p = mfrp_pass_begin(d, why, sizeof why);
    return p && mfrp_pass_end(p, NULL, why, sizeof why);
}
/* 32x32, 'layers' slices of 'pitch' * 32 bytes */
static struct mfrp_attachment slices(uint32_t handle, uint32_t format, uint32_t pitch) {
    struct mfrp_attachment a = attachment(handle, format, pitch, 2);
    a.layer_stride = pitch * 32;
    return a;
}
static void layered(void) {
    const uint32_t h = mvk_bo_create(3 * SLICE), ms = mvk_bo_create(16 * SLICE);
    struct mfrp_pass_desc d = {.width = 32, .height = 32, .layers = 3, .color[0] = slices(h, 80, ROW)};
    expect(runs(&d), "a layered pass");
    d.layers = 4;
    expect(!runs(&d), "layers past the buffer are refused");
    d.layers = 2049;
    expect(!runs(&d), "more than 2048 layers are refused");
    d.layers = 2, d.color[0].layer_stride = SLICE + ROW;
    expect(!runs(&d), "layers with room between them are refused");
    d.color[0] = slices(ms, 80, 2 * ROW), d.samples = 4;
    expect(!runs(&d), "layers with four samples per pixel are refused");
    mvk_bo_release(h), mvk_bo_release(ms);
}
static void two_textures(void) {
    const uint32_t z = mvk_bo_create(SLICE), s = mvk_bo_create(32 * 32), ms = mvk_bo_create(16 * SLICE);
    struct mfrp_pass_desc d = {
        .width = 32, .height = 32, .depth = attachment(z, 252, ROW, 1), .stencil = attachment(s, 253, 32, 1)};
    expect(runs(&d), "depth and stencil in two textures");
    d.depth.pixel_format = 250;
    expect(!runs(&d), "16-bit depth beside a stencil texture is refused");
    d.depth.pixel_format = 252, d.stencil.pitch = 16;
    expect(!runs(&d), "stencil rows shorter than the texture are refused");
    d.stencil.pitch = 32, d.stencil.offset = 4;
    expect(!runs(&d), "a stencil plane past its buffer is refused");
    d.stencil.offset = 2, d.stencil.height = 31;
    expect(!runs(&d), "a plane that does not begin at a word is refused");
    d = (struct mfrp_pass_desc){.width = 32,
                                .height = 32,
                                .samples = 4,
                                .depth = attachment(ms, 252, 2 * ROW, 2),
                                .stencil = attachment(ms, 253, 64, 2)};
    d.stencil.offset = 8 * SLICE;
    expect(!runs(&d), "two textures with four samples per pixel are refused");
    mvk_bo_release(z), mvk_bo_release(s), mvk_bo_release(ms);
}
/* A function that reads the target draws into no layered pass */
static void reads_the_target(void) {
    struct mfrp_pipeline *pl = plain_pipeline("v_full", "f_fetch");
    const uint32_t h = mvk_bo_create(2 * SLICE);
    for (unsigned layers = 1; layers <= 2; layers++) {
        const struct mfrp_pass_desc d = {
            .width = 32, .height = 32, .layers = layers, .color[0] = slices(h, 80, ROW)};
        struct mfrp_draw_state st = {.pipeline = pl, .viewport = {0, 0, 32, 32, 0, 1}, .depth_compare = 7};
        const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
        char why[300] = "";
        struct mfrp_pass *p = pl ? mfrp_pass_begin(&d, why, sizeof why) : NULL;
        const bool drew = p && mfrp_draw(p, &st, &dr, why, sizeof why);
        expect(drew == (layers == 1), layers == 1 ? "a function reads the target"
                                                  : "reading the target of a layered pass is refused");
        if (p) mfrp_pass_end(p, NULL, why, sizeof why);
    }
    mfrp_pipeline_destroy(pl);
    mvk_bo_release(h);
}
static void pipelines(void) {
    struct mfrp_pipeline_desc d = {.vs_name = "v_full",
                                   .fs_name = "f_color",
                                   .rasterization_enabled = 1,
                                   .depth_format = 250,
                                   .stencil_format = 253};
    d.vs_bitcode = metal_bitcode(d.vs_name, &d.vs_size);
    d.fs_bitcode = metal_bitcode(d.fs_name, &d.fs_size);
    d.color[0].pixel_format = 80;
    char why[300] = "";
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, why, sizeof why);
    expect(!p, "a pipeline of 16-bit depth and a stencil texture is refused");
    mfrp_pipeline_destroy(p);
}
void checks_layers(void) {
    pipelines();
    layered();
    two_textures();
    reads_the_target();
}
