/* SPDX-License-Identifier: BSD-2-Clause */
/* The C API from C: what a caller in another language sees, with nothing
 * of Zig's around it. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fluxion_image.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* A picture with something in it: gradients, a hard edge, an alpha. */
static unsigned char *picture(uint32_t w, uint32_t h) {
    unsigned char *p = malloc((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            unsigned char *q = p + ((size_t)y * w + x) * 4;
            q[0] = (unsigned char)(x * 255 / (w - 1));
            q[1] = (unsigned char)(y * 255 / (h - 1));
            q[2] = x > w / 2 ? 200 : 40;
            q[3] = (unsigned char)((x + y) & 0xFF);
        }
    return p;
}

static fx_image_source source_of(const unsigned char *pixels, uint32_t w, uint32_t h) {
    fx_image_source s;
    memset(&s, 0, sizeof s);
    s.width = w;
    s.height = h;
    s.pixels = pixels;
    s.pixels_size = (uint64_t)w * h * 4;
    s.row_pitch = (uint64_t)w * 4;
    s.format = FX_IMAGE_RGBA8;
    s.origin = FX_IMAGE_TOP_LEFT;
    return s;
}

/* Decode bytes whole, or NULL. The scratch is handed over one byte past
 * where malloc put it: the core may not count on its alignment. */
static unsigned char *decode(const void *bytes, size_t n, fx_image_plan *plan) {
    if (fx_image_plan_decode(bytes, n, NULL, plan) != FX_IMAGE_OK) return NULL;
    unsigned char *pixels = malloc((size_t)plan->pixels_size);
    unsigned char *scratch = malloc((size_t)plan->scratch_size + 1);
    fx_image_status s = fx_image_decode(bytes, n, plan, pixels, plan->scratch_size ? scratch + 1 : NULL);
    free(scratch);
    if (s != FX_IMAGE_OK) {
        free(pixels);
        return NULL;
    }
    return pixels;
}

static int refuse(void *context, const void *bytes, size_t length) {
    (void)context, (void)bytes, (void)length;
    return 1;
}

static void png_round_trip(void) {
    const uint32_t w = 97, h = 61;
    unsigned char *pixels = picture(w, h);
    fx_image_source src = source_of(pixels, w, h);
    fx_image_png_options options = {1, 0};

    uint64_t scratch_size = 0;
    CHECK(fx_image_png_encode_scratch(&src, &options, &scratch_size) == FX_IMAGE_OK);
    CHECK(scratch_size > 0);
    unsigned char *scratch_block = malloc((size_t)scratch_size + 1);
    void *scratch = scratch_block + 1; /* at an odd address, as a caller may hand it */
    uint64_t bound = fx_image_png_encode_bound(&src, &options);
    fx_image_buffer buffer = {malloc((size_t)bound), (size_t)bound, 0};
    fx_image_writer writer = {fx_image_buffer_write, &buffer};
    CHECK(fx_image_png_encode(&src, &options, scratch, &writer) == FX_IMAGE_OK);
    CHECK(buffer.length > 8 && buffer.length <= bound);
    CHECK(fx_image_kind_of(buffer.data, buffer.length) == FX_IMAGE_KIND_PNG);

    uint32_t sw = 0, sh = 0;
    CHECK(fx_image_size(buffer.data, buffer.length, &sw, &sh) == FX_IMAGE_OK && sw == w && sh == h);

    fx_image_plan plan;
    unsigned char *back = decode(buffer.data, buffer.length, &plan);
    CHECK(back != NULL);
    if (back) CHECK(memcmp(back, pixels, (size_t)w * h * 4) == 0);
    free(back);

    /* A buffer too small says so, as a writer that refused. */
    fx_image_buffer small = {malloc(64), 64, 0};
    fx_image_writer small_writer = {fx_image_buffer_write, &small};
    CHECK(fx_image_png_encode(&src, &options, scratch, &small_writer) == FX_IMAGE_WRITE_FAILED);
    fx_image_writer no = {refuse, NULL};
    CHECK(fx_image_png_encode(&src, &options, scratch, &no) == FX_IMAGE_WRITE_FAILED);

    free(small.data);
    free(buffer.data);
    free(scratch_block);
    free(pixels);
}

static void jpeg_round_trip(void) {
    const uint32_t w = 64, h = 48;
    unsigned char *pixels = picture(w, h);
    fx_image_source src = source_of(pixels, w, h);
    fx_image_jpeg_options options = {90, FX_IMAGE_CHROMA_HALF};
    uint64_t bound = fx_image_jpeg_encode_bound(&src, &options);
    fx_image_buffer buffer = {malloc((size_t)bound), (size_t)bound, 0};
    fx_image_writer writer = {fx_image_buffer_write, &buffer};
    CHECK(fx_image_jpeg_encode(&src, &options, &writer) == FX_IMAGE_OK);
    CHECK(fx_image_kind_of(buffer.data, buffer.length) == FX_IMAGE_KIND_JPEG);

    fx_image_plan plan;
    unsigned char *back = decode(buffer.data, buffer.length, &plan);
    CHECK(back != NULL);
    if (back) {
        CHECK(plan.width == w && plan.height == h);
        /* Close, and opaque. */
        long long sum = 0;
        int opaque = 1;
        for (size_t i = 0; i < (size_t)w * h; i++) {
            for (int c = 0; c < 3; c++) sum += abs((int)back[i * 4 + c] - (int)pixels[i * 4 + c]);
            opaque &= back[i * 4 + 3] == 255;
        }
        CHECK(sum / ((long long)w * h * 3) < 4);
        CHECK(opaque);
    }
    free(back);
    free(buffer.data);
    free(pixels);
}

static void refusals(void) {
    unsigned char pixels[16 * 4] = {0};
    fx_image_source src = source_of(pixels, 4, 4);
    fx_image_buffer buffer = {malloc(4096), 4096, 0};
    fx_image_writer writer = {fx_image_buffer_write, &buffer};
    uint64_t size;

    src.width = 0;
    CHECK(fx_image_png_encode_scratch(&src, NULL, &size) == FX_IMAGE_EMPTY_IMAGE);
    CHECK(fx_image_jpeg_encode(&src, NULL, &writer) == FX_IMAGE_EMPTY_IMAGE);
    src.width = 4;
    src.pixels_size = 63;
    CHECK(fx_image_png_encode_scratch(&src, NULL, &size) == FX_IMAGE_PIXELS_TOO_SHORT);
    CHECK(fx_image_jpeg_encode(&src, NULL, &writer) == FX_IMAGE_PIXELS_TOO_SHORT);
    src.width = 70000;
    CHECK(fx_image_jpeg_encode(&src, NULL, &writer) == FX_IMAGE_TOO_LARGE);
    CHECK(fx_image_png_encode_bound(&src, NULL) == 0);

    static const unsigned char not_a_picture[] = "not a picture";
    fx_image_plan plan;
    CHECK(fx_image_plan_decode(not_a_picture, sizeof not_a_picture, NULL, &plan) == FX_IMAGE_UNKNOWN_FORMAT);
    CHECK(fx_image_png_plan(not_a_picture, sizeof not_a_picture, NULL, &plan) == FX_IMAGE_NOT_A_PNG);
    CHECK(fx_image_kind_of(not_a_picture, sizeof not_a_picture) == FX_IMAGE_KIND_NONE);
    free(buffer.data);
}

int main(void) {
    CHECK(fx_image_abi_version() == FX_IMAGE_ABI_VERSION);
    png_round_trip();
    jpeg_round_trip();
    refusals();
    if (failures) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("fluxion-image C API: all passed\n");
    return 0;
}
