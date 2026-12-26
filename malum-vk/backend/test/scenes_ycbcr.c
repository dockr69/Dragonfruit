/* The scenes of the two Y'CbCr kernels */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "scene.h"

static uint32_t noise(uint32_t i) {
    i = (i ^ 61) ^ (i >> 16);
    i *= 9;
    i ^= i >> 4;
    i *= 0x27d4eb2d;
    return i ^ (i >> 15);
}
static uint32_t memory(const void *data, uint32_t size) {
    const uint32_t h = ++s.memories;
    s.memory[h] = (struct memory){malloc(size), size};
    if (data)
        memcpy(s.memory[h].data, data, size);
    else
        memset(s.memory[h].data, 0x5a, size);
    return h;
}
/* a new scene: 8 x 8 threads in groups of 8 x 8 */
static void kernel(const char *name, const char *function) {
    for (unsigned i = 1; i <= s.memories; i++)
        free(s.memory[i].data);
    memset(&s, 0, sizeof s);
    snprintf(s.name, sizeof s.name, "%s", name);
    s.kernel = function;
    for (unsigned i = 0; i < 3; i++)
        s.grid[i] = s.local[i] = i < 2 ? 8 : 1;
}
/* A store's picture of exact halves: R and G a quarter of 0 .. 3, B 0.5, A 1. With 'partial', the
 * pixels of every fourth column hold the least half float in every channel - nothing was drawn
 * into them, as the plug-in clears a picture before the draws. */
static void ycc_picture(uint32_t out[8 * 8 * 2], bool partial) {
    static const uint16_t q[5] = {0x0000, 0x3400, 0x3800, 0x3A00, 0x3C00};
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            uint32_t *v = out + (y * 8 + x) * 2;
            if (partial && x % 4 == 3)
                v[0] = v[1] = 0xFBFFFBFF;
            else {
                v[0] = q[(x + y) & 3] | (uint32_t)q[(2 * x + y) & 3] << 16;
                v[1] = q[2] | (uint32_t)q[4] << 16;
            }
        }
}
/* A load's picture: the pixels of even columns hold the least half float (nothing drawn into
 * them), those of odd columns a drawn pixel (0.5, 0.5, 0.5, 1) whose bits a load keeps. */
static void ycc_picture_mixed(uint32_t out[8 * 8 * 2]) {
    for (unsigned i = 0; i < 8 * 8; i++) {
        uint32_t *v = out + i * 2;
        if (i & 1) {
            v[0] = 0x38003800;
            v[1] = 0x3C003C00;
        } else
            v[0] = v[1] = 0xFBFFFBFF;
    }
}
/* The Y'CbCr kernels (malum-air2v3d/runtime/mfcs_ycbcr.metal), bound as blit_kernels.inc binds
 * them: the picture of half floats between the plug-in and the two planes. The picture holds exact
 * halves and the coefficients are dyadic, so every product and sum is exact and Apple's GPU and
 * this back end must agree to the byte. */
void scenes_ycbcr(void) {
    struct planes {       /* struct Planes of mfcs_ycbcr.metal */
        uint32_t size[4]; /* width, height, words a picture row takes, chroma columns a sample covers */
        uint32_t rows[4]; /* luma and chroma words a row takes, picture rows a sample covers,
                             1: 10-bit samples | 2: load every pixel */
        float luma[4], cb[4], cr[4], red[4], green[4], blue[4];
    };
    /* 8 x 8: the picture 8 bytes a pixel, the luma 4 pixels (8 bits) or 2 (10) to a word, the
     * chroma as the kernel lays it out; the planes hold what was there before (0x5a) or noise */
    static uint32_t picture[8 * 8 * 2], luma[32], chroma[32];
    struct planes p = {.size = {8, 8, 16, 2},
                       .rows = {2, 2, 2, 0},
                       .luma = {64, 128, 64, 0},
                       .cb = {0, -32, -64, 160},
                       .cr = {-32, 0, -64, 160},
                       .red = {0.25, 0.5, 0.25, 0},
                       .green = {0.25, 0.5, 0.25, 0},
                       .blue = {0.25, 0.5, 0.25, 0}};
    char n[64];
    /* store: the picture to the planes, 4:2:0; once with a quarter of the pixels undrawn, so the
     * chroma of a partly covered sample keeps what was in the planes */
    for (unsigned partial = 0; partial < 2; partial++) {
        ycc_picture(picture, partial);
        snprintf(n, sizeof n, "ycbcr store 8 bit 4:2:0%s", partial ? " partial" : "");
        kernel(n, "malum_store_ycbcr");
        s.bind.buffers[0] = (struct mfcs_buffer){.handle = memory(picture, sizeof picture)};
        s.bind.buffers[1] = (struct mfcs_buffer){.handle = memory(NULL, 64)};
        s.bind.buffers[2] = (struct mfcs_buffer){.handle = memory(NULL, 32)};
        s.bind.buffers[3] = (struct mfcs_buffer){.bytes = &p, .bytes_len = sizeof p};
        scene_check();
    }
    /* 10-bit samples: two luma and one chroma sample to a word */
    memcpy(p.rows, (uint32_t[4]){4, 4, 2, 1}, 16);
    p.luma[0] = p.luma[2] = 256;
    p.luma[1] = 512;
    memcpy(p.cb, (float[4]){0, -128, -256, 640}, 16);
    memcpy(p.cr, (float[4]){-128, 0, -256, 640}, 16);
    ycc_picture(picture, false);
    kernel("ycbcr store 10 bit 4:2:0", "malum_store_ycbcr");
    s.bind.buffers[0] = (struct mfcs_buffer){.handle = memory(picture, sizeof picture)};
    s.bind.buffers[1] = (struct mfcs_buffer){.handle = memory(NULL, 128)};
    s.bind.buffers[2] = (struct mfcs_buffer){.handle = memory(NULL, 64)};
    s.bind.buffers[3] = (struct mfcs_buffer){.bytes = &p, .bytes_len = sizeof p};
    scene_check();
    /* 4:4:4: every pixel its own chroma sample, one picture row per chroma row */
    p.size[3] = 1;
    memcpy(p.rows, (uint32_t[4]){2, 4, 1, 0}, 16);
    memcpy(p.luma, (float[4]){64, 128, 64, 0}, 16);
    memcpy(p.cb, (float[4]){0, -32, -64, 160}, 16);
    memcpy(p.cr, (float[4]){-32, 0, -64, 160}, 16);
    ycc_picture(picture, false);
    kernel("ycbcr store 8 bit 4:4:4", "malum_store_ycbcr");
    s.bind.buffers[0] = (struct mfcs_buffer){.handle = memory(picture, sizeof picture)};
    s.bind.buffers[1] = (struct mfcs_buffer){.handle = memory(NULL, 64)};
    s.bind.buffers[2] = (struct mfcs_buffer){.handle = memory(NULL, 128)};
    s.bind.buffers[3] = (struct mfcs_buffer){.bytes = &p, .bytes_len = sizeof p};
    scene_check();
    /* load: the planes back to a picture, every pixel (rows.w 2) */
    memcpy(p.size, (uint32_t[4]){8, 8, 16, 2}, 16);
    memcpy(p.rows, (uint32_t[4]){2, 2, 2, 2}, 16);
    memcpy(p.cb, (float[4]){0, 0, 0, 0}, 16);
    memcpy(p.cr, (float[4]){0, 0, 0, 0}, 16);
    memcpy(p.red, (float[4]){1.0f / 512, 0, 0, 0}, 16);
    memcpy(p.green, (float[4]){0, 1.0f / 1024, 0, 0}, 16);
    memcpy(p.blue, (float[4]){0, 0, 1.0f / 2048, 0}, 16);
    for (unsigned k = 0; k < 32; k++) {
        luma[k] = noise(k);
        chroma[k] = noise(k + 7);
    }
    kernel("ycbcr load 8 bit every pixel", "malum_load_ycbcr");
    s.bind.buffers[0] = (struct mfcs_buffer){.handle = memory(NULL, sizeof picture)};
    s.bind.buffers[1] = (struct mfcs_buffer){.handle = memory(luma, 64)};
    s.bind.buffers[2] = (struct mfcs_buffer){.handle = memory(chroma, 32)};
    s.bind.buffers[3] = (struct mfcs_buffer){.bytes = &p, .bytes_len = sizeof p};
    scene_check();
    /* load: 10-bit samples, and only the pixels nothing was drawn into - the drawn ones keep
     * their bits (rows.w 0) */
    memcpy(p.rows, (uint32_t[4]){4, 4, 2, 0}, 16);
    memcpy(p.red, (float[4]){1.0f / 2048, 0, 0, 0}, 16);
    memcpy(p.green, (float[4]){0, 1.0f / 4096, 0, 0}, 16);
    memcpy(p.blue, (float[4]){0, 0, 1.0f / 4096, 0}, 16);
    for (unsigned k = 0; k < 32; k++) {
        luma[k] = (noise(k) & 0x3ffu) | (noise(k + 1) & 0x3ffu) << 22;
        chroma[k] = (noise(k) & 0x3ffu) | (noise(k + 13) & 0x3ffu) << 22;
    }
    ycc_picture_mixed(picture);
    kernel("ycbcr load 10 bit undrawn only", "malum_load_ycbcr");
    s.bind.buffers[0] = (struct mfcs_buffer){.handle = memory(picture, sizeof picture)};
    s.bind.buffers[1] = (struct mfcs_buffer){.handle = memory(luma, 128)};
    s.bind.buffers[2] = (struct mfcs_buffer){.handle = memory(chroma, 64)};
    s.bind.buffers[3] = (struct mfcs_buffer){.bytes = &p, .bytes_len = sizeof p};
    scene_check();
}
