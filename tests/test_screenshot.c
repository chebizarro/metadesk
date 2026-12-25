#include "host_screenshot.h"
#include "md_test.h"

#include <png.h>
#include <stdlib.h>
#include <string.h>

/* Two unaligned rows, five padding bytes between them, none after the last. */
static uint8_t pixels[] = {
    0, 1,2,3,0, 4,5,6,255, 7,8,9,1, 99,99,99,99,99,
       10,11,12,0, 13,14,15,2, 16,17,18,0,
};
static int32_t origin = -80;
static bool arming;
static uint8_t first_pixels[80 * 80 * 4];

static int fixture_get_frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    (void)timeout_ms;
    ctx->output_rect = (MdCaptureRect){origin, 2, 300, 200};
    *out = (MdFrame){ .width = 3, .height = 2, .stride = 17,
        .data = pixels + 1, .data_size = sizeof(pixels) - 1,
        .format = MD_PIX_CAPTURE_BGRA, .timestamp_ns = 123, .seq = 45 };
    if (arming) {
        out->width = out->height = 80;
        out->stride = 80 * 4;
        out->data = first_pixels;
        out->data_size = sizeof(first_pixels);
    }
    return 0;
}

static int fixture_ready(MdCaptureCtx *ctx) {
    (void)ctx;
    return 0;
}

const MdCaptureBackend *md_capture_backend_create(void) {
    static const MdCaptureBackend backend = {
        .init = fixture_ready, .start = fixture_ready, .get_frame = fixture_get_frame,
    };
    return &backend;
}

static void test_crop(void) {
    MdFrame frame;
    MdCaptureCtx ctx = {0};
    fixture_get_frame(&ctx, &frame, 0);
    const MdCaptureRegion bad[] = {
        {-1,0,1,1}, {0,-1,1,1}, {0,0,-1,1}, {0,0,0,1}, {0,0,1,0},
        {2,0,2,1}, {0,1,1,2}, {3,0,1,1}, {INT64_MAX,0,1,1},
        {1,0,INT64_MAX,1}, {0,1,1,INT64_MAX},
    };
    uint8_t *rgb = NULL;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        MD_CHECK(md_capture_crop_checked(&frame, &bad[i], &rgb) == MD_CAPTURE_CROP_INVALID);
    MD_CHECK(!rgb);
    frame.data_size--;
    MD_CHECK(md_capture_crop_checked(&frame, NULL, &rgb) == MD_CAPTURE_CROP_INVALID);
    frame.data_size++;
    frame.stride = 11;
    MD_CHECK(md_capture_crop_checked(&frame, NULL, &rgb) == MD_CAPTURE_CROP_INVALID);
    frame.stride = UINT32_MAX;
    frame.height = UINT32_MAX;
    MD_CHECK(md_capture_crop_checked(&frame, NULL, &rgb) == MD_CAPTURE_CROP_INVALID);
    fixture_get_frame(&ctx, &frame, 0);
    frame.format = MD_PIX_CAPTURE_NV12;
    MD_CHECK(md_capture_crop_checked(&frame, NULL, &rgb) == MD_CAPTURE_CROP_UNSUPPORTED);
    frame.format = MD_PIX_CAPTURE_BGRA;
    frame.buf_type = MD_BUF_GPU;
    MD_CHECK(md_capture_crop_checked(&frame, NULL, &rgb) == MD_CAPTURE_CROP_UNSUPPORTED);
    fixture_get_frame(&ctx, &frame, 0);
    for (int fmt = MD_PIX_CAPTURE_BGRX; fmt <= MD_PIX_CAPTURE_RGBA; fmt++) {
        frame.format = (MdCapturePixFmt)fmt;
        MD_CHECK(md_capture_crop_checked(&frame, &(MdCaptureRegion){2,1,1,1}, &rgb)
            == MD_CAPTURE_CROP_OK);
        const uint8_t bgr[] = {18,17,16}, rgb_expected[] = {16,17,18};
        MD_CHECK(memcmp(rgb, fmt <= MD_PIX_CAPTURE_BGRA ? bgr : rgb_expected, 3) == 0);
        free(rgb);
    }
}

static bool cancel_during_write(void *data) {
    unsigned *checks = data;
    return ++*checks == 3; /* before crop, first row, second row */
}

static void test_snapshot(void) {
    HostCaptureOwner *owner = host_capture_owner_create(&(MdCaptureConfig){0});
    HostCaptureFrame view = {0}, snapshot = {0};
    MD_CHECK(owner != NULL);
    if (!owner) return;
    arming = true;
    MD_CHECK(host_capture_owner_arm(owner, 0, &view) == 0);
    arming = false;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &view) == 0);
    uint64_t generation = view.generation;
    MD_CHECK(host_capture_owner_snapshot(owner, generation, &snapshot));
    origin++;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &view) == 0);
    MD_CHECK(!host_capture_owner_snapshot(owner, generation, &snapshot));

    const MdCaptureRegion region = {1,0,2,2};
    HostScreenshot result;
    MD_CHECK(host_screenshot_encode(&snapshot, &region, NULL, NULL, NULL, &result)
        == HOST_SCREENSHOT_OK);
    MD_CHECK(!snapshot.frame.data && result.png && result.png_size <= HOST_SCREENSHOT_PNG_MAX);
    MD_CHECK(result.source_width == 3 && result.source_height == 2);
    MD_CHECK(result.region.x == 1 && result.region.y == 0 &&
             result.region.width == 2 && result.region.height == 2);
    MD_CHECK(result.generation == generation && result.rect.x == -80 &&
             result.rect.width == 300 && result.capture_ns == 123 && result.frame_seq == 45);
    png_image image = { .version = PNG_IMAGE_VERSION };
    MD_CHECK(png_image_begin_read_from_memory(&image, result.png, result.png_size));
    MD_CHECK(image.width == 2 && image.height == 2);
    image.format = PNG_FORMAT_RGBA;
    uint8_t decoded[16];
    const uint8_t expected[] = {6,5,4,255, 9,8,7,255, 15,14,13,255, 18,17,16,255};
    MD_CHECK(png_image_finish_read(&image, NULL, decoded, 0, NULL));
    MD_CHECK(memcmp(decoded, expected, sizeof(expected)) == 0);
    png_image_free(&image);
    free(result.png);

    MD_CHECK(host_capture_owner_snapshot(owner, view.generation, &snapshot));
    unsigned checks = 0;
    MD_CHECK(host_screenshot_encode(&snapshot, NULL, NULL, cancel_during_write, &checks, &result)
        == HOST_SCREENSHOT_CANCELLED);
    MD_CHECK(checks == 3 && !result.png && !result.png_size && !snapshot.frame.data);
    host_capture_owner_destroy(owner);
}

static void test_caps(void) {
    HostScreenshot result;
    /* Over-dimension frame can still supply an in-budget region. */
    HostCaptureFrame snapshot = { .generation = 1,
        .frame = { .width = 8193, .height = 1, .stride = 8193 * 4,
                   .data_size = 8193 * 4, .data = calloc(8193, 4) } };
    MD_CHECK(snapshot.frame.data);
    uint8_t *rgb = NULL;
    MD_CHECK(md_capture_crop_checked(&snapshot.frame, &(MdCaptureRegion){8192,0,1,1}, &rgb)
        == MD_CAPTURE_CROP_OK);
    free(rgb);
    MD_CHECK(host_screenshot_encode(&snapshot, NULL, NULL, NULL, NULL, &result)
        == HOST_SCREENSHOT_TOO_LARGE);
    MD_CHECK(result.source_width == 8193 && result.generation == 1 && !result.png);

    const size_t over_pixels = (size_t)4096 * 4097;
    MdFrame large = { .width = 4096, .height = 4097, .stride = 4096 * 4,
                      .data_size = over_pixels * 4, .data = calloc(over_pixels, 4) };
    MD_CHECK(large.data);
    MD_CHECK(md_capture_crop_checked(&large, NULL, &rgb) == MD_CAPTURE_CROP_TOO_LARGE);
    free(large.data);

    const size_t bytes = 2048 * 1024 * 4;
    uint8_t *noise = malloc(bytes);
    MD_CHECK(noise);
    uint32_t seed = 0xb48768ab;
    for (size_t i = 0; i < bytes; i++) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        noise[i] = (uint8_t)seed;
    }
    snapshot.frame = (MdFrame){ .width = 2048, .height = 1024, .stride = 2048 * 4,
                                .data = noise, .data_size = bytes };
    MD_CHECK(host_screenshot_encode(&snapshot, NULL, NULL, NULL, NULL, &result)
        == HOST_SCREENSHOT_TOO_LARGE);
    MD_CHECK(!result.png && !result.png_size && !snapshot.frame.data);
}

int main(void) {
    test_crop();
    test_snapshot();
    test_caps();
    return md_test_report();
}
