/* Real capture HAL wrappers over a deterministic CPU-only test backend. */
#include "capture.h"

#include <stdlib.h>
#include <string.h>

static int start(MdCaptureCtx *ctx) {
    (void)ctx;
    return 0;
}

static int frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    (void)timeout_ms;
    bool near = ctx->config.output && !strcmp(ctx->config.output, "near-cap");
    bool over = ctx->config.output && !strcmp(ctx->config.output, "over-cap");
    bool oversized = ctx->config.output && !strcmp(ctx->config.output, "oversized");
    bool over_pixels = ctx->config.output && !strcmp(ctx->config.output, "over-pixels");
    uint32_t width = near ? 1310 : over ? 1360 : oversized ? 8193 : over_pixels ? 4097 : 80;
    uint32_t height = near ? 1320 : over ? 1350 : over_pixels ? 4096 : 80;
    uint32_t stride = width * 4 + 12;
    size_t size = (size_t)stride * height;
    uint8_t *pixels = calloc(1, size);
    if (!pixels) return MD_CAPTURE_ERROR;
    uint32_t noise = 1234567;
    for (uint32_t y = over_pixels ? height - 3 : 0; y < height; ++y) {
        for (uint32_t x = over_pixels ? width - 2 : 0; x < width; ++x) {
            uint8_t *p = pixels + (size_t)y * stride + x * 4;
            if (near || over) {
                /* Fixed incompressible test data, not cryptographic randomness. */
                noise ^= noise << 13;
                noise ^= noise >> 17;
                noise ^= noise << 5;
                p[0] = (uint8_t)noise;
                p[1] = (uint8_t)(noise >> 8);
                p[2] = (uint8_t)(noise >> 16);
            } else {
                p[0] = (uint8_t)x;
                p[1] = (uint8_t)y;
                p[2] = 169;
            }
            p[3] = 255;
        }
    }
    *out = (MdFrame){ .data = pixels, .data_size = size, .width = width, .height = height,
        .stride = stride, .format = MD_PIX_CAPTURE_BGRA, .buf_type = MD_BUF_CPU,
        .timestamp_ns = md_capture_clock_ns(), .seq = 17 };
    return 0;
}

static void release(MdCaptureCtx *ctx, MdFrame *frame) {
    (void)ctx;
    free(frame->data);
}

const MdCaptureBackend *md_capture_backend_create(void) {
    static const MdCaptureBackend backend = { .init = start, .start = start, .get_frame = frame,
        .release_frame = release };
    return &backend;
}
