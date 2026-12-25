#include "capture_owner.h"
#include "md_test.h"

#include <stdlib.h>
#include <string.h>

static int next_result;
static int32_t origin = -80;
static uint32_t width = 80;
static uint8_t pixel = 0x31;
static uint8_t native_pixels[96 * 80 * 4];

static int fixture_init(MdCaptureCtx *ctx) {
    (void)ctx;
    return 0;
}

static int fixture_start(MdCaptureCtx *ctx) {
    /* The selector must still be valid after create returned. */
    return strcmp(ctx->config.output, "id:1") && strcmp(ctx->config.output, "id:2")
        ? MD_CAPTURE_ERROR : 0;
}

static int fixture_get_frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (next_result) return next_result;
    ctx->output_rect = (MdCaptureRect){ .x = origin, .width = 80, .height = 80 };
    memset(native_pixels, pixel, sizeof(native_pixels));
    *out = (MdFrame){ .width = width, .height = 80, .stride = 96 * 4,
                      .format = MD_PIX_CAPTURE_BGRA, .buf_type = MD_BUF_CPU,
                      .data = native_pixels, .data_size = sizeof(native_pixels) };
    return 0;
}

static void fixture_release_frame(MdCaptureCtx *ctx, MdFrame *frame) {
    (void)ctx;
    memset(frame->data, 0xff, frame->data_size);
}

const MdCaptureBackend *md_capture_backend_create(void) {
    static const MdCaptureBackend backend = {
        .init = fixture_init, .start = fixture_start, .get_frame = fixture_get_frame,
        .release_frame = fixture_release_frame,
    };
    return &backend;
}

int main(void) {
    char selector[] = "id:1";
    HostCaptureOwner *owner = host_capture_owner_create(&(MdCaptureConfig){ .output = selector });
    MD_CHECK(owner);
    memset(selector, 'x', sizeof(selector) - 1);
    HostCaptureFrame frame;
    MD_CHECK(!host_capture_owner_snapshot(owner, 0, &frame));
    MD_CHECK(host_capture_owner_arm(owner, 0, &frame) == 0);
    uint64_t first = frame.generation;
    MD_CHECK(first && frame.rect.x == -80);
    MD_CHECK(native_pixels[0] == 0xff && frame.frame.data[0] == pixel);

    /* Neither damage-idle nor further frames with unchanged geometry move
     * the generation. A copy-out survives subsequent cache overwrites. */
    next_result = MD_CAPTURE_IDLE;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == MD_CAPTURE_IDLE);
    MD_CHECK(host_capture_owner_cached(owner, &frame) && frame.generation == first);
    HostCaptureFrame snapshot;
    MD_CHECK(host_capture_owner_snapshot(owner, first, &snapshot));
    MD_CHECK(snapshot.frame.data != frame.frame.data && snapshot.rect.x == -80);
    MD_CHECK(snapshot.frame.data_size == sizeof(native_pixels));
    MD_CHECK(snapshot.frame.data[sizeof(native_pixels) - 1] == pixel);
    next_result = 0;
    pixel++;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == 0 && frame.generation == first);
    MD_CHECK(frame.frame.data[0] == pixel && snapshot.frame.data[0] == pixel - 1);
    free(snapshot.frame.data);

    origin = 32; /* rect-only change, even with identical frame dimensions */
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == 0 && frame.generation != first);
    MD_CHECK(!host_capture_owner_snapshot(owner, first, &snapshot));
    uint64_t moved = frame.generation;
    width = 84; /* frame resize, independent of desktop rect */
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == 0 && frame.generation != moved);
    MD_CHECK(!host_capture_owner_snapshot(owner, moved, &snapshot));
    uint64_t resized = frame.generation;

    HostCaptureOwner *candidate = host_capture_owner_create_for_output(owner, "id:2");
    pixel++;
    MD_CHECK(host_capture_owner_arm(candidate, 0, &frame) == 0);
    MD_CHECK(host_capture_owner_snapshot(owner, resized, &snapshot));
    MD_CHECK(snapshot.frame.data[0] == pixel - 1);
    free(snapshot.frame.data);
    host_capture_owner_swap_source(owner, candidate);
    host_capture_owner_destroy(candidate);
    MD_CHECK(!host_capture_owner_snapshot(owner, resized, &snapshot));
    MD_CHECK(host_capture_owner_snapshot(owner, 0, &snapshot));
    MD_CHECK(snapshot.frame.data[0] == pixel && snapshot.rect.x == origin);
    uint64_t switched = snapshot.generation;
    free(snapshot.frame.data);

    next_result = MD_CAPTURE_ERROR;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == MD_CAPTURE_ERROR);
    next_result = MD_CAPTURE_IDLE;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == MD_CAPTURE_IDLE);
    MD_CHECK(!host_capture_owner_cached(owner, &frame));
    MD_CHECK(!host_capture_owner_snapshot(owner, 0, &snapshot));
    next_result = 0;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == 0);
    MD_CHECK(!host_capture_owner_snapshot(owner, switched, &snapshot));
    host_capture_owner_stop(owner);
    MD_CHECK(!host_capture_owner_snapshot(owner, 0, &snapshot));
    host_capture_owner_destroy(owner);
    return 0;
}
