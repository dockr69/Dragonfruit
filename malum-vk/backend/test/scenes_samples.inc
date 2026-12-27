/* Passes with four samples per pixel; part of scenes.c. What the samples hold is seen through their resolve, or through
 * a function that reads them: no copy reaches them. */

/* The attachment's samples get a texture of their own, and the attachment's is what they are resolved to. */
static void sampled_by_four(struct mfrp_attachment *a, bool colour) {
    struct mfcs_texture t = {.width = a->width, .height = a->height, .pixel_format = a->pixel_format};
    t.pitch = a->pixel_format == D32FS8 ? 2 * a->width * 5 : 2 * a->width * pixel_bytes(a->pixel_format);
    t.handle = memory(NULL, t.pitch * 2 * a->height);
    if (colour) {
        a->resolve_handle = a->handle;
        a->resolve_offset = a->offset;
        a->resolve_pitch = a->pitch;
        a->resolve = 1;
    }
    a->handle = t.handle;
    a->offset = 0;
    a->pitch = t.pitch;
}
static struct mfcs_texture samples_of(const struct mfrp_attachment *a) {
    return (struct mfcs_texture){.handle = a->handle, .offset = a->offset, .width = a->width, .height = a->height,
                                 .pitch = a->pitch, .pixel_format = a->pixel_format, .kind = MFCS_TEX_2D_MS};
}
/* After the targets and depth() have been set up */
static void with_samples(void) {
    s.pass.samples = 4;
    for (unsigned i = 0; i < MFRP_MAX_RTS; i++)
        if (s.pass.color[i].handle) sampled_by_four(&s.pass.color[i], true);
    struct mfrp_attachment *z = &s.pass.depth, *st = &s.pass.stencil;
    if (z->handle || st->handle) {
        const bool both = z->handle && z->handle == st->handle;
        s.textures--; /* depth()'s: it cannot be compared */
        sampled_by_four(z->handle ? z : st, false);
        if (both) st->handle = z->handle, st->offset = z->offset, st->pitch = z->pitch;
    }
    for (unsigned k = 0; k < PIPELINES; k++)
        s.pipeline[k].sample_count = 4;
}
/* Pixels at an edge whose middle is outside of the triangle: Lavapipe and Apple's GPUs continue a gradient there
 * differently. The scenes of one colour (f_facing) allow no such difference. */
enum { OUTSIDE = 2 * H };
static void four_samples(void) {
    static const uint32_t formats[] = {BGRA8, 81, RGBA16F, 90, 554, 10, 65};
    char n[64];
    simple("samples, cleared", "v_plain", "f_color", BGRA8, 2);
    with_samples();
    scene_check();
    for (unsigned i = 0; i < sizeof formats / sizeof *formats; i++) {
        snprintf(n, sizeof n, "samples, slanted edges, format %u", formats[i]);
        simple(n, "v_plain", "f_facing", formats[i], 2);
        with_samples();
        quad(2);
        scene_check();
    }
    simple("samples, blended", "v_plain", "f_color", RGBA16F, 2);
    s.pipeline[0].color[0].blend = 1;
    s.pipeline[0].color[0].src_rgb = 4, s.pipeline[0].color[0].dst_rgb = 5;
    with_samples();
    quad(0);
    quad(2);
    s.edge = OUTSIDE;
    s.slack = 0.01f;
    scene_check();
    /* the second pass draws over what the first one stored */
    simple("samples, stored and loaded", "v_plain", "f_facing", BGRA8, 2);
    with_samples();
    quad(1);
    quad(2)->cull_mode = 0;
    s.next = s.pass;
    s.next.color[0].load = 1;
    s.draw[1].next = true;
    scene_check();
    simple("samples, a barrier inside", "v_plain", "f_facing", BGRA8, 2);
    with_samples();
    quad(2);
    quad(1);
    s.draw[1].barrier = true;
    scene_check();
    simple("samples, two targets", "v_plain", "f_two", BGRA8, 2);
    target(1, RGBA16F, 2);
    with_samples();
    quad(2);
    s.edge = OUTSIDE;
    s.slack = 0.01f;
    scene_check();
    static const uint32_t depths[] = {D32F, 250, D32FS8};
    for (unsigned i = 0; i < 3; i++) {
        snprintf(n, sizeof n, "samples, depth %u", depths[i]);
        simple(n, "v_plain", "f_color", BGRA8, 2);
        depth(depths[i], 2);
        with_samples();
        for (unsigned k = 0; k < 3; k++) {
            struct mfrp_draw_state *st = quad(k);
            st->depth_compare = 1;
            st->depth_write = 1;
        }
        s.next = s.pass;
        s.next.color[0].load = s.next.depth.load = s.next.stencil.load = 1;
        s.draw[2].next = true;
        s.edge = 40;
        scene_check();
    }
    simple("samples, stencil", "v_plain", "f_color", BGRA8, 2);
    depth(D32FS8, 2);
    with_samples();
    for (unsigned k = 0; k < 2; k++) {
        struct mfrp_draw_state *st = quad(k ? 1 : 2);
        st->stencil_enabled = 1;
        st->stencil_front = st->stencil_back = (struct mfrp_stencil_face){
            .compare = k ? 2 : 7, .pass = k ? 0 : 2, .read_mask = 255, .write_mask = 255};
        st->stencil_ref_front = st->stencil_ref_back = 3;
    }
    s.edge = OUTSIDE;
    scene_check();
    simple("samples, one colour for each", "v_plain", "f_sample_id", RGBA16F, 2);
    with_samples();
    quad(0);
    s.slack = 0.01f;
    scene_check();
    simple("samples, a mask from the function", "v_plain", "f_sample_mask", BGRA8, 2);
    with_samples();
    quad(0);
    scene_check();
    simple("samples, alpha to coverage", "v_plain", "f_color", BGRA8, 2);
    s.pipeline[0].alpha_to_coverage = 1;
    with_samples();
    quad(0);
    s.edge = W * H; /* which samples an alpha covers is each GPU's own */
    scene_check();
    simple("samples, framebuffer fetch", "v_plain", "f_fetch", BGRA8, 2);
    with_samples();
    quad(2);
    quad(1);
    s.edge = OUTSIDE;
    scene_check();
    for (unsigned z = 0; z < 2; z++) {
        simple(z ? "samples, depth read by a function" : "samples, read by a function", "v_plain", "f_facing", RGBA16F, 2);
        if (z) depth(D32F, 2);
        with_samples();
        struct mfrp_draw_state *st = quad(2);
        if (z) st->depth_write = 1;
        const struct mfcs_texture from = samples_of(z ? &s.pass.depth : &s.pass.color[0]), to = texture(RGBA16F, W, H, 0);
        s.written[s.textures++] = to;
        s.next = (struct mfrp_pass_desc){.width = W, .height = H};
        s.next.color[0] = attachment(&to, 2);
        s.pipeline[1].depth_format = 0;
        s.pipeline[1].sample_count = 1;
        s.pipeline[1].vs_name = "v_full";
        s.pipeline[1].fs_name = z ? "f_read_depth_samples" : "f_read_samples";
        st = draw(3, 0, 3);
        s.draw[1].pipeline = 1;
        s.draw[1].next = true;
        st->fs.textures[0] = from;
        s.edge = OUTSIDE;
        s.slack = 0.01f;
        scene_check();
    }
}
