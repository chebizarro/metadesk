/* Real capture HAL wrappers over a deterministic CPU-only test backend.
 * A "-static" source suffix models a damage-idle screen: each start delivers
 * one frame, then get_frame reports MD_CAPTURE_IDLE like the real backends. */
#include "capture.h"
#include "screenshot_capture_fixture.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static atomic_uint delivered;

unsigned screenshot_fixture_frames(void) { return atomic_load(&delivered); }

static bool source_is(const MdCaptureCtx *ctx, const char *name) {
    const char *out = ctx->config.output;
    size_t n = strlen(name);
    return out && !strncmp(out, name, n) && (!out[n] || !strcmp(out + n, "-static"));
}

static int start(MdCaptureCtx *ctx) {
    ctx->backend_data = NULL; /* nonnull once a static source delivered */
    return 0;
}

static int frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    (void)timeout_ms;
    const char *output = ctx->config.output;
    size_t len = output ? strlen(output) : 0;
    if (len > 7 && !strcmp(output + len - 7, "-static")) {
        if (ctx->backend_data) return MD_CAPTURE_IDLE;
        ctx->backend_data = ctx;
    }
    bool near = source_is(ctx, "near-cap");
    bool over = source_is(ctx, "over-cap");
    bool oversized = source_is(ctx, "oversized");
    /* Corner-only content: over-pixels fits the bounded pixel cache,
     * over-cache is just past it. */
    bool over_pixels = source_is(ctx, "over-pixels");
    bool over_cache = source_is(ctx, "over-cache");
    bool corner = over_pixels || over_cache;
    uint32_t width = near ? 1310 : over ? 1360 : oversized ? 8193 : over_pixels ? 4097 :
        over_cache ? 8192 : 80;
    uint32_t height = near ? 1320 : over ? 1350 : over_pixels ? 4096 : over_cache ? 4097 : 80;
    ctx->output_rect = (MdCaptureRect){-660, 11, width / 2, height / 2};
    uint32_t stride = width * 4 + 12;
    size_t size = (size_t)stride * height;
    uint8_t *pixels = calloc(1, size);
    if (!pixels) return MD_CAPTURE_ERROR;
    uint32_t noise = 1234567;
    for (uint32_t y = corner ? height - 3 : 0; y < height; ++y) {
        for (uint32_t x = corner ? width - 2 : 0; x < width; ++x) {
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
    atomic_fetch_add(&delivered, 1);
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
