/* Passes into the slices of arrays, cubes and 3D textures, and with depth and stencil in two textures. Part of
 * scenes.c. */

/* a texture of 'slices' slices: the written texture of it is what Metal's side attaches */
static struct mfcs_texture sliced(uint32_t format, uint32_t slices, uint8_t kind, uint8_t load) {
    struct mfcs_texture t = texture(format, W, H, slices);
    t.kind = kind;
    if (load == 1) paint(&t);
    s.written[s.textures++] = t;
    return t;
}
/* 'layers' slices from 'first' on are the pass's */
static struct mfrp_attachment slices_of(const struct mfcs_texture *t, uint32_t first, uint8_t load) {
    struct mfrp_attachment a = attachment(t, load);
    a.layer_stride = t->pitch * t->height;
    a.offset += first * a.layer_stride;
    return a;
}
static void layer_target(unsigned i, uint32_t format, uint32_t slices, uint8_t kind, uint32_t first, uint32_t layers,
                         uint8_t load) {
    const struct mfcs_texture t = sliced(format, slices, kind, load);
    s.pass.color[i] = slices_of(&t, first, load);
    s.pass.width = W;
    s.pass.height = H;
    s.pass.layers = layers;
    for (unsigned k = 0; k < PIPELINES; k++) {
        s.pipeline[k].color[i].pixel_format = format;
        s.pipeline[k].color[i].write_mask = 15;
        s.pipeline[k].color[i].src_rgb = s.pipeline[k].color[i].src_a = 1;
    }
}
/* one quad per slice, the colour and the depth differ */
static struct mfrp_draw_state *instances(unsigned which, uint32_t n) {
    struct mfrp_draw_state *st = quad(which);
    s.draw[s.draws - 1].d.instance_count = n;
    return st;
}
/* a quad into the slice of this number */
static struct mfrp_draw_state *into(unsigned which, uint32_t layer) {
    static uint32_t kept[DRAWS];
    kept[s.draws] = layer;
    struct mfrp_draw_state *st = quad(which);
    st->vs.buffers[5] = (struct mfcs_buffer){.bytes = &kept[s.draws - 1], .bytes_len = 4};
    return st;
}
static void start(const char *name, const char *vs, const char *fs) {
    begin(name, vs, fs);
    vertices(0);
    /* Metal asks a function that writes the layer for the kind of primitive */
    if (strncmp(vs, "v_layer", 7) == 0) s.pipeline[0].topology_class = 3;
}

/* an array of depth, of stencil or of both: every slice differs */
static struct mfrp_attachment depth_slices(uint32_t format, uint32_t slices, uint8_t load) {
    struct mfcs_texture t = texture(format, W, H, slices);
    t.kind = MFCS_TEX_2D_ARRAY;
    const unsigned row = format == D32FS8 ? t.pitch / 5 * 4 : t.pitch;
    for (unsigned k = 0; k < slices; k++) {
        uint8_t *p = s.memory[t.handle].data + t.offset + k * t.pitch * H;
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++) {
                const float z = (float)((x + 7 * k) % W) / W;
                const uint16_t z16 = (uint16_t)(z * 65535);
                if (format == S8) p[y * row + x] = (uint8_t)(x + y + k);
                if (format == 250) memcpy(p + y * row + x * 2, &z16, 2);
                if (format == D32F || format == D32FS8) memcpy(p + y * row + x * 4, &z, 4);
                if (format == D32FS8) p[H * row + y * W + x] = (uint8_t)(x + y + k);
            }
    }
    s.written[s.textures++] = t;
    struct mfrp_attachment a = slices_of(&t, 0, load);
    a.clear[0] = 0.47; /* no quad's depth at a pixel's middle: the rasterisers would not agree */
    a.clear[1] = 7;
    return a;
}
static void layered_depth(uint32_t format, uint32_t slices, uint8_t load) {
    const struct mfrp_attachment a = depth_slices(format, slices, load);
    const bool z = format != S8, st = format == S8 || format == D32FS8;
    if (z) s.pass.depth = a;
    if (st) s.pass.stencil = a;
    for (unsigned k = 0; k < PIPELINES; k++) {
        if (z) s.pipeline[k].depth_format = format;
        if (st) s.pipeline[k].stencil_format = format;
    }
}
static void two_layered(uint8_t load) {
    s.pass.depth = depth_slices(D32F, 3, load);
    s.pass.stencil = depth_slices(S8, 3, load);
    for (unsigned k = 0; k < PIPELINES; k++)
        s.pipeline[k].depth_format = D32F, s.pipeline[k].stencil_format = S8;
}
static void keep_stencil(struct mfrp_draw_state *st, bool on) {
    st->stencil_enabled = on;
    st->stencil_front = st->stencil_back =
        (struct mfrp_stencil_face){.compare = 7, .pass = 3, .read_mask = 255, .write_mask = 255};
}

static void layers(void) {
    static const uint32_t formats[] = {BGRA8, 81, RGBA16F, 90, 10};
    char n[64];
    start("layers, cleared", "v_layer_instance", "f_color");
    layer_target(0, BGRA8, 4, MFCS_TEX_2D_ARRAY, 0, 4, 2);
    scene_check();
    for (unsigned i = 0; i < sizeof formats / sizeof *formats; i++) {
        snprintf(n, sizeof n, "layers, one for each instance, format %u", formats[i]);
        start(n, "v_layer_instance", "f_color");
        layer_target(0, formats[i], 6, MFCS_TEX_2D_ARRAY, 0, 6, 2);
        instances(0, 6);
        scene_check();
    }
    start("layers, loaded", "v_layer_instance", "f_color");
    layer_target(0, BGRA8, 4, MFCS_TEX_2D_ARRAY, 0, 4, 1);
    instances(1, 3);
    scene_check();
    start("layers, loaded and scissored", "v_layer_instance", "f_color");
    layer_target(0, RGBA16F, 4, MFCS_TEX_2D_ARRAY, 0, 4, 1);
    struct mfrp_draw_state *st = instances(1, 4);
    st->has_scissor = 1;
    st->scissor[0] = 3, st->scissor[1] = 5, st->scissor[2] = 11, st->scissor[3] = 14;
    scene_check();
    for (unsigned load = 1; load <= 2; load++) {
        snprintf(n, sizeof n, "layers, from slice 2 on, load %u", load);
        start(n, "v_layer_instance", "f_color");
        layer_target(0, BGRA8, 7, MFCS_TEX_2D_ARRAY, 2, 3, load);
        instances(0, 3);
        scene_check();
    }
    start("layers, index past the end", "v_layer", "f_color");
    layer_target(0, BGRA8, 5, MFCS_TEX_2D_ARRAY, 0, 3, 1);
    into(0, 1);
    into(1, 3);
    into(2, 4);
    scene_check();
    static const uint32_t past[] = {5, 100, 0x80000000u, 0xffffffffu};
    for (unsigned i = 0; i < 4; i++) {
        snprintf(n, sizeof n, "layers, index %u of 3", past[i]);
        start(n, "v_layer", "f_color");
        layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 1);
        into(0, past[i]);
        scene_check();
    }
    start("layers, an index of 16 bits", "v_layer_short", "f_color");
    layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 1);
    into(0, 2);
    into(1, 40000);
    scene_check();
    start("layers, an index in a pass without them", "v_layer", "f_color");
    layer_target(0, BGRA8, 4, MFCS_TEX_2D_ARRAY, 1, 0, 1);
    into(0, 2);
    scene_check();
    start("layers, the function reads its own", "v_layer", "f_layer");
    layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 2);
    into(0, 1);
    into(1, 2);
    scene_check();
    start("layers, cube faces", "v_layer_instance", "f_color");
    layer_target(0, BGRA8, 6, MFCS_TEX_CUBE, 0, 6, 2);
    instances(0, 6);
    scene_check();
    start("layers, planes of a 3D texture", "v_layer_instance", "f_color");
    layer_target(0, RGBA16F, 6, MFCS_TEX_3D, 1, 4, 1);
    instances(1, 4);
    scene_check();
    start("layers, two targets", "v_layer_instance", "f_two");
    layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 2);
    layer_target(1, RGBA16F, 5, MFCS_TEX_2D_ARRAY, 2, 3, 1);
    instances(0, 3);
    scene_check();
    start("layers, blended", "v_layer_instance", "f_color");
    layer_target(0, RGBA16F, 3, MFCS_TEX_2D_ARRAY, 0, 3, 1);
    s.pipeline[0].color[0].blend = 1;
    s.pipeline[0].color[0].src_rgb = 4, s.pipeline[0].color[0].dst_rgb = 5;
    instances(0, 3);
    instances(2, 3);
    s.slack = 0.01f;
    scene_check();
    start("layers, a barrier inside", "v_layer_instance", "f_color");
    layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 1);
    instances(2, 3);
    instances(1, 3);
    s.draw[1].barrier = true;
    scene_check();
    static const uint32_t depths[] = {D32F, 250, D32FS8, S8};
    for (unsigned i = 0; i < 4; i++)
        for (unsigned load = 1; load <= 2; load++) {
            const uint32_t f = depths[i];
            snprintf(n, sizeof n, "layers, depth %u, load %u", f, load);
            start(n, "v_layer_instance", "f_color");
            layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 2);
            layered_depth(f, 3, load);
            st = instances(0, 3);
            st->depth_compare = f == S8 ? 7 : 1, st->depth_write = 1;
            keep_stencil(st, f == D32FS8 || f == S8);
            st = instances(1, 3);
            st->depth_compare = f == S8 ? 7 : 1, st->depth_write = 1;
            keep_stencil(st, f == D32FS8 || f == S8);
            scene_check();
        }
}

/* --- depth and stencil in two textures ----------------------------------- */
/* depth of 'depth_format' from one texture, stencil of 'stencil_format' from another; either may be a combined one,
 * of which only that plane is the pass's */
static void two_planes(uint32_t depth_format, uint32_t stencil_format, uint8_t depth_load, uint8_t stencil_load) {
    depth(depth_format, depth_load);
    s.pass.stencil = (struct mfrp_attachment){0};
    for (unsigned k = 0; k < PIPELINES; k++)
        s.pipeline[k].stencil_format = 0;
    const struct mfrp_attachment z = s.pass.depth;
    depth(stencil_format, stencil_load);
    s.pass.depth = z;
    for (unsigned k = 0; k < PIPELINES; k++)
        s.pipeline[k].depth_format = depth_format;
}
/* draws that test and change both planes */
static void both_tests(void) {
    for (unsigned k = 0; k < 3; k++) {
        struct mfrp_draw_state *st = quad(k);
        st->depth_compare = 1, st->depth_write = 1;
        st->stencil_enabled = 1;
        st->stencil_front = st->stencil_back = (struct mfrp_stencil_face){
            .compare = k == 2 ? 3 : 7, .pass = k == 2 ? 3 : 2, .read_mask = 15, .write_mask = 255};
        st->stencil_ref_front = st->stencil_ref_back = 5 + 2 * k;
    }
}
static void two_textures(void) {
    /* what Metal's pipelines allow: of two different formats neither is a combined one */
    static const uint32_t pairs[][2] = {{D32F, S8}, {D32FS8, D32FS8}};
    char n[64];
    for (unsigned i = 0; i < 2; i++)
        for (unsigned loads = 0; loads < 4; loads++) {
            const uint8_t z = loads & 1 ? 1 : 2, st = loads & 2 ? 1 : 2;
            snprintf(n, sizeof n, "two textures, %u and %u, load %u and %u", pairs[i][0], pairs[i][1], z, st);
            start(n, "v_plain", "f_color");
            target(0, BGRA8, 2);
            two_planes(pairs[i][0], pairs[i][1], z, st);
            both_tests();
            scene_check();
        }
    /* a combined texture in one of the two attachments only: its other plane stays */
    for (unsigned i = 0; i < 4; i++) {
        const bool stencil = i & 1;
        const uint8_t load = i & 2 ? 1 : 2;
        snprintf(n, sizeof n, "two textures, only %s of a combined one, load %u", stencil ? "stencil" : "depth", load);
        start(n, "v_plain", "f_color");
        target(0, BGRA8, 2);
        depth(D32FS8, load);
        if (stencil) s.pass.depth = (struct mfrp_attachment){0};
        else s.pass.stencil = (struct mfrp_attachment){0};
        for (unsigned k = 0; k < PIPELINES; k++)
            *(stencil ? &s.pipeline[k].depth_format : &s.pipeline[k].stencil_format) = 0;
        both_tests();
        /* only the plane the pass has is tested */
        for (unsigned k = 0; k < s.draws; k++) {
            if (stencil) s.draw[k].st.depth_compare = 7, s.draw[k].st.depth_write = 0;
            else s.draw[k].st.stencil_enabled = 0;
        }
        scene_check();
    }
    for (unsigned stores = 0; stores < 3; stores++) {
        snprintf(n, sizeof n, "two textures, stored %u and %u", stores & 1, stores >> 1);
        start(n, "v_plain", "f_color");
        target(0, BGRA8, 2);
        two_planes(D32F, S8, 1, 1);
        s.pass.depth.store = stores & 1;
        s.pass.stencil.store = stores >> 1;
        both_tests();
        scene_check();
    }
    start("two textures, don't care", "v_plain", "f_color");
    target(0, BGRA8, 2);
    two_planes(D32F, S8, 0, 1);
    s.pass.depth.store = 0;
    struct mfrp_draw_state *st = quad(0);
    st->stencil_enabled = 1;
    st->stencil_front = st->stencil_back =
        (struct mfrp_stencil_face){.compare = 6, .pass = 3, .read_mask = 255, .write_mask = 255};
    st->stencil_ref_front = st->stencil_ref_back = 20;
    scene_check();
    start("two textures, scissored", "v_plain", "f_color");
    target(0, BGRA8, 1);
    two_planes(D32F, S8, 1, 1);
    both_tests();
    for (unsigned k = 0; k < 3; k++) {
        struct mfrp_draw_state *d = &s.draw[k].st;
        d->has_scissor = 1;
        d->scissor[0] = 3 + k, d->scissor[1] = 5, d->scissor[2] = 24, d->scissor[3] = 22;
    }
    scene_check();
    start("two textures, a smaller pass", "v_plain", "f_color");
    target(0, BGRA8, 1);
    /* loaded: what a clear does outside the pass is each GPU's own */
    two_planes(D32F, S8, 1, 1);
    s.pass.width = 20, s.pass.height = 12;
    both_tests();
    scene_check();
    start("two textures, a barrier inside", "v_plain", "f_color");
    target(0, BGRA8, 2);
    two_planes(D32F, S8, 1, 2);
    both_tests();
    s.draw[1].barrier = true;
    scene_check();
    start("two textures, two passes", "v_plain", "f_color");
    target(0, BGRA8, 2);
    two_planes(D32F, S8, 2, 2);
    both_tests();
    s.next = s.pass;
    s.next.color[0].load = s.next.depth.load = s.next.stencil.load = 1;
    s.draw[1].next = true;
    scene_check();
    for (unsigned load = 1; load <= 2; load++) {
        snprintf(n, sizeof n, "two textures, layers, load %u", load);
        start(n, "v_layer_instance", "f_color");
        layer_target(0, BGRA8, 3, MFCS_TEX_2D_ARRAY, 0, 3, 2);
        two_layered(load);
        for (unsigned k = 0; k < 2; k++) {
            struct mfrp_draw_state *d = instances(k, 3);
            d->depth_compare = 1, d->depth_write = 1;
            keep_stencil(d, true);
        }
        scene_check();
    }
}
