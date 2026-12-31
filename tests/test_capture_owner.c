#include "capture_owner.h"
#include "md_test.h"
#include "mcp_capture.h"
#include "session.h"

#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
static bool fixture_bgra_surface;
#endif

static int next_result;
static bool pump_test, prior_consent, finish_frame, stopped;
static unsigned creates, starts, frames;
static pthread_mutex_t fixture_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fixture_cv = PTHREAD_COND_INITIALIZER;
static int32_t origin = -80;
static uint32_t width = 80;
static uint8_t pixel = 0x31;
static uint8_t native_pixels[96 * 80 * 4];

static int fixture_init(MdCaptureCtx *ctx) {
    (void)ctx;
    creates++;
    return 0;
}

static int fixture_start(MdCaptureCtx *ctx) {
    starts++;
    if (pump_test && ctx->config.no_interaction && !prior_consent)
        return MD_CAPTURE_INTERACTION_REQUIRED;
    /* The selector must still be valid after create returned. */
    return strcmp(ctx->config.output, "id:1") && strcmp(ctx->config.output, "id:2")
        ? MD_CAPTURE_ERROR : 0;
}

static int fixture_get_frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    (void)timeout_ms;
    unsigned seq = 0;
    if (pump_test) {
        pthread_mutex_lock(&fixture_mu);
        seq = ++frames;
        pthread_cond_broadcast(&fixture_cv);
        while (seq == 4 && !finish_frame) pthread_cond_wait(&fixture_cv, &fixture_mu);
        pthread_mutex_unlock(&fixture_mu);
        if (seq == 3) return MD_CAPTURE_IDLE;
        if (seq == 4) return MD_CAPTURE_ERROR;
    }
    if (next_result) return next_result;
    ctx->output_rect = (MdCaptureRect){ .x = origin, .width = 80, .height = 80 };
#ifdef __APPLE__
    if (fixture_bgra_surface) {
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferCreate(NULL, width, 80, kCVPixelFormatType_32BGRA, NULL, &pb))
            return MD_CAPTURE_ERROR;
        if (CVPixelBufferLockBaseAddress(pb, 0)) {
            CVPixelBufferRelease(pb);
            return MD_CAPTURE_ERROR;
        }
        size_t stride = CVPixelBufferGetBytesPerRow(pb);
        uint8_t *data = CVPixelBufferGetBaseAddress(pb);
        memset(data, pixel, stride * 80);
        *out = (MdFrame){.width = width, .height = 80, .stride = stride,
                         .format = MD_PIX_CAPTURE_BGRA, .buf_type = MD_BUF_CPU,
                         .data = data, .data_size = stride * 80, .gpu_handle = pb,
                         .timestamp_ns = pixel};
        return 0;
    }
    if (ctx->config.sck_native_nv12) {
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferCreate(NULL, width, 80, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                NULL, &pb)) return MD_CAPTURE_ERROR;
        if (CVPixelBufferLockBaseAddress(pb, 0)) {
            CVPixelBufferRelease(pb);
            return MD_CAPTURE_ERROR;
        }
        for (unsigned plane = 0; plane < 2; plane++)
            memset(CVPixelBufferGetBaseAddressOfPlane(pb, plane), plane ? 128 : 235,
                CVPixelBufferGetBytesPerRowOfPlane(pb, plane) *
                CVPixelBufferGetHeightOfPlane(pb, plane));
        CVPixelBufferUnlockBaseAddress(pb, 0);
        *out = (MdFrame){.width = width, .height = 80, .format = MD_PIX_CAPTURE_NV12,
                         .buf_type = MD_BUF_GPU, .gpu_handle = pb, .timestamp_ns = 42};
        return 0;
    }
#endif
    memset(native_pixels, pixel, sizeof(native_pixels));
    *out = (MdFrame){ .width = width, .height = 80, .stride = 96 * 4,
                      .format = MD_PIX_CAPTURE_BGRA, .buf_type = MD_BUF_CPU,
                      .data = native_pixels, .data_size = sizeof(native_pixels), .seq = seq };
    return 0;
}

static void fixture_release_frame(MdCaptureCtx *ctx, MdFrame *frame) {
    (void)ctx;
#ifdef __APPLE__
    if (frame->gpu_handle) {
        if (frame->buf_type == MD_BUF_CPU)
            CVPixelBufferUnlockBaseAddress(frame->gpu_handle, 0);
        CVPixelBufferRelease(frame->gpu_handle);
        return;
    }
#endif
    memset(frame->data, 0xff, frame->data_size);
}

static void fixture_stop(MdCaptureCtx *ctx) {
    (void)ctx;
    if (!pump_test) return;
    pthread_mutex_lock(&fixture_mu);
    stopped = true;
    pthread_cond_broadcast(&fixture_cv);
    pthread_mutex_unlock(&fixture_mu);
}

const MdCaptureBackend *md_capture_backend_create(void) {
    static const MdCaptureBackend backend = {
        .init = fixture_init, .start = fixture_start, .get_frame = fixture_get_frame,
        .release_frame = fixture_release_frame, .stop = fixture_stop,
    };
    return &backend;
}

static void test_mcp_capture(void) {
    HostMcpCapture capture = {0};
    HostCaptureOwner *owned = NULL;
    MdCaptureConfig cfg = { .output = "id:1", .no_interaction = true };
    pump_test = true;
    creates = starts = 0;
    MD_CHECK(host_mcp_capture_arm(&capture, &owned, false, MD_FEATURE_SCREENSHOT, &cfg) == 0);
    MD_CHECK(host_mcp_capture_arm(&capture, &owned, true, MD_FEATURE_AUDIO_LIVE, &cfg) == 0);
    MD_CHECK(!capture.owner && creates == 0);
    MD_CHECK(host_mcp_capture_arm(&capture, &owned, true, MD_FEATURE_SCREENSHOT, &cfg) ==
             MD_CAPTURE_INTERACTION_REQUIRED);
    MD_CHECK(!capture.owner && starts == 1 && frames == 0);

    prior_consent = true;
    stopped = false;
    MD_CHECK(host_mcp_capture_arm(&capture, &owned, true, MD_FEATURE_SCREENSHOT, &cfg) == 0);
    MD_CHECK(capture.owner && starts == 2);
    if (!capture.owner) return;
    pthread_mutex_lock(&fixture_mu);
    /* The fourth acquisition proves the worker has published frame 2 and
     * processed damage-idle, without assuming when either was scheduled. */
    while (frames < 4) pthread_cond_wait(&fixture_cv, &fixture_mu);
    HostCaptureFrame snapshot = {0};
    MD_CHECK(host_capture_owner_snapshot(capture.owner, 0, &snapshot));
    MD_CHECK(snapshot.frame.seq == 2 && snapshot.frame.data && snapshot.frame.data[0] == pixel);
    free(snapshot.frame.data);
    finish_frame = true;
    pthread_cond_signal(&fixture_cv);
    while (!stopped) pthread_cond_wait(&fixture_cv, &fixture_mu);
    pthread_mutex_unlock(&fixture_mu);
    MD_CHECK(!host_capture_owner_snapshot(owned, 0, &snapshot));
    host_mcp_capture_stop(&capture);
    MD_CHECK(starts == 2 && frames == 4);
    host_capture_owner_destroy(owned);

    /* Operator shutdown of a healthy source invalidates the cache too. */
    pump_test = false;
    capture = (HostMcpCapture){0};
    cfg.no_interaction = false;
    MD_CHECK(host_mcp_capture_arm(&capture, &owned, true, MD_FEATURE_SCREENSHOT, &cfg) == 0);
    if (!capture.owner) return;
    host_mcp_capture_stop(&capture);
    MD_CHECK(!host_capture_owner_snapshot(owned, 0, &snapshot));
    host_capture_owner_destroy(owned);
}

static bool reject_same_geometry(void *arg) {
    unsigned *calls = arg;
    (*calls)++;
    return true;
}

#ifdef __APPLE__
static void test_paced_surface_on_idle(void) {
    fixture_bgra_surface = true;
    HostCaptureOwner *owner = host_capture_owner_create(&(MdCaptureConfig){.output = "id:1"});
    HostCaptureFrame first, frame;
    unsigned skips = 0;
    uint8_t old_pixel = pixel;
    MD_CHECK(host_capture_owner_arm(owner, 0, &first) == 0);
    MD_CHECK(first.frame.data[0] == old_pixel);
    ++pixel;
    MD_CHECK(host_capture_owner_acquire_paced(owner, 0, reject_same_geometry, &skips, &frame)
             == HOST_CAPTURE_SKIPPED);
    MD_CHECK(skips == 1 && first.frame.data[0] == old_pixel);
    next_result = MD_CAPTURE_IDLE;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == MD_CAPTURE_IDLE);
    /* A keyframe request arriving after the skip uses this idle cache view. */
    MD_CHECK(host_capture_owner_cached(owner, &frame));
    MD_CHECK(frame.frame.data[0] == pixel && frame.frame.timestamp_ns == pixel);
    MD_CHECK(!frame.frame.gpu_handle && frame.generation == first.generation);
    host_capture_owner_destroy(owner);
    next_result = 0;
    pixel = old_pixel;
    fixture_bgra_surface = false;
}

static void test_surface_snapshot(void) {
    HostCaptureOwner *owner = host_capture_owner_create(
        &(MdCaptureConfig){.output = "id:1", .sck_native_nv12 = true});
    HostCaptureFrame frame = {0}, shot = {0};
    MD_CHECK(host_capture_owner_arm(owner, 0, &frame) == 0);
    MD_CHECK(frame.frame.gpu_handle && !frame.frame.data && frame.frame.timestamp_ns == 42);
    next_result = MD_CAPTURE_IDLE;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == MD_CAPTURE_IDLE);
    uint8_t *rgb = NULL;
    MD_CHECK(host_capture_owner_screenshot(owner, frame.generation, NULL, &shot, &rgb)
        == HOST_CAPTURE_SNAPSHOT_OK);
    MD_CHECK(!rgb && !shot.frame.gpu_handle && shot.frame.format == MD_PIX_CAPTURE_BGRA);
    MD_CHECK(shot.frame.width == width && shot.rect.x == origin);
    MD_CHECK(shot.frame.data && shot.frame.data[0] >= 253 && shot.frame.data[3] == 255);
    free(shot.frame.data);
    host_capture_owner_fence(owner);
    MD_CHECK(host_capture_owner_screenshot(owner, frame.generation, NULL, &shot, &rgb)
        == HOST_CAPTURE_SNAPSHOT_LOST);
    host_capture_owner_destroy(owner);
    next_result = 0;
}
#endif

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
    MD_CHECK(host_capture_owner_generation(owner) == first);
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
    unsigned skips = 0;
    MD_CHECK(host_capture_owner_acquire_paced(owner, 0, reject_same_geometry, &skips, &frame)
        == HOST_CAPTURE_SKIPPED);
    MD_CHECK(skips == 1 && host_capture_owner_cached(owner, &frame) &&
             frame.frame.data[0] == pixel - 1 && native_pixels[0] == 0xff);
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
    MD_CHECK(!host_capture_owner_generation(owner));
    next_result = MD_CAPTURE_IDLE;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == MD_CAPTURE_IDLE);
    MD_CHECK(!host_capture_owner_cached(owner, &frame));
    MD_CHECK(!host_capture_owner_snapshot(owner, 0, &snapshot));
    next_result = 0;
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == 0);
    MD_CHECK(!host_capture_owner_snapshot(owner, switched, &snapshot));
    MD_CHECK(host_capture_owner_generation(owner) == frame.generation);
    host_capture_owner_fence(owner);
    MD_CHECK(!host_capture_owner_generation(owner));
    uint8_t *rgb;
    MD_CHECK(host_capture_owner_screenshot(owner, 0, NULL, &snapshot, &rgb) == HOST_CAPTURE_SNAPSHOT_LOST);
    MD_CHECK(host_capture_owner_acquire(owner, 0, &frame) == HOST_CAPTURE_UNUSABLE_FRAME);
    MD_CHECK(!host_capture_owner_generation(owner));
    host_capture_owner_stop(owner);
    MD_CHECK(!host_capture_owner_snapshot(owner, 0, &snapshot));
    host_capture_owner_destroy(owner);
    test_mcp_capture();
#ifdef __APPLE__
    test_surface_snapshot();
    test_paced_surface_on_idle();
#endif
    return md_test_report();
}
