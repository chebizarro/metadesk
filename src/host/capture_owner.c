#include "capture_owner.h"
#include "perf.h"
#include "input.h"
#include "md_time.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#include <libyuv.h>
#endif

typedef struct {
    MdCaptureCtx *capture;
    char *output; /* lifetime of capture->config.output */
    MdFrame frame;
    MdFrame deferred; /* latest paced BGRA surface, retained but not mapped */
    MdCaptureRect rect;
    size_t capacity;
    bool valid;
} CaptureSource;

typedef struct {
    MdCaptureRegion region;
    uint64_t generation;
    HostCaptureFrame frame;
    uint8_t *rgb;
    HostCaptureSnapshotStatus status;
    bool prepared, done;
} NativeCrop;

struct HostCaptureOwner {
    pthread_mutex_t mu; /* snapshot readers vs. the lifecycle thread */
    pthread_cond_t crop_ready;
    NativeCrop *crop; /* one waiter, registered under mu */
    CaptureSource source;
    uint64_t generation;
    atomic_uint_fast64_t published_generation;
    bool bounded;
    bool fenced;
    void *audio;
    void (*invalidate_audio)(void *);
};

static void advance_generation(HostCaptureOwner *owner) {
    if (++owner->generation == 0) ++owner->generation;
    if (owner->audio) owner->invalidate_audio(owner->audio);
}

/* Only the worker borrows the cached native view. Snapshot callers use
 * the same generation fence as the packed cache and never get a handle. */
static void release_surface(MdFrame *frame) {
#ifdef __APPLE__
    if (frame->gpu_handle) CVPixelBufferRelease(frame->gpu_handle);
#endif
    frame->gpu_handle = NULL;
}

static void invalidate(HostCaptureOwner *owner) {
    /* Lifecycle thread: stop authorizing cached bytes as soon as loss is
     * detected, even if a snapshot is still copying under the mutex. */
    atomic_store(&owner->published_generation, 0);
    pthread_mutex_lock(&owner->mu);
    release_surface(&owner->source.deferred);
    release_surface(&owner->source.frame);
    if (owner->source.valid) {
        owner->source.valid = false;
        advance_generation(owner);
    }
    pthread_cond_broadcast(&owner->crop_ready);
    pthread_mutex_unlock(&owner->mu);
}

HostCaptureOwner *host_capture_owner_create(const MdCaptureConfig *config) {
    HostCaptureOwner *owner = calloc(1, sizeof(*owner));
    if (!owner) return NULL;
    if (pthread_mutex_init(&owner->mu, NULL) != 0) {
        free(owner);
        return NULL;
    }
    if (md_cond_init_monotonic(&owner->crop_ready) != 0) {
        pthread_mutex_destroy(&owner->mu);
        free(owner);
        return NULL;
    }
    MdCaptureConfig cfg = *config;
    if (cfg.output) {
        owner->source.output = strdup(cfg.output);
        if (!owner->source.output) goto fail;
        cfg.output = owner->source.output;
    }
    owner->source.capture = md_capture_create(&cfg);
    if (!owner->source.capture) goto fail;
    owner->generation = 1;
    atomic_init(&owner->published_generation, 0);
    return owner;
fail:
    host_capture_owner_destroy(owner);
    return NULL;
}

HostCaptureOwner *host_capture_owner_create_bounded(const MdCaptureConfig *config) {
    HostCaptureOwner *owner = host_capture_owner_create(config);
    if (owner) owner->bounded = true;
    return owner;
}

uint64_t host_capture_owner_generation(const HostCaptureOwner *owner) {
    return owner ? atomic_load(&owner->published_generation) : 0;
}

bool host_capture_owner_wait_after(HostCaptureOwner *owner, uint64_t geometry,
    uint64_t after_ns, uint64_t deadline_ns, const atomic_bool *interrupted) {
    bool fresh = false;
    pthread_mutex_lock(&owner->mu);
    while (atomic_load(&owner->published_generation) == geometry && !owner->fenced &&
           !(interrupted && atomic_load(interrupted))) {
        if (owner->source.frame.timestamp_ns > after_ns) { fresh = true; break; }
        if (md_cond_timedwait_until(&owner->crop_ready, &owner->mu, deadline_ns)) break;
    }
    pthread_mutex_unlock(&owner->mu);
    return fresh;
}

void host_capture_owner_fence(HostCaptureOwner *owner) {
    if (!owner) return;
    pthread_mutex_lock(&owner->mu);
    owner->fenced = true;
    release_surface(&owner->source.deferred);
    atomic_store(&owner->published_generation, 0);
    advance_generation(owner);
    pthread_cond_broadcast(&owner->crop_ready);
    pthread_mutex_unlock(&owner->mu);
}

void host_capture_owner_stop(HostCaptureOwner *owner) {
    if (!owner) return;
    invalidate(owner);
    md_capture_stop(owner->source.capture);
}

void host_capture_owner_destroy(HostCaptureOwner *owner) {
    if (!owner) return;
    md_capture_destroy(owner->source.capture);
    release_surface(&owner->source.deferred);
    release_surface(&owner->source.frame);
    free(owner->source.frame.data);
    free(owner->source.output);
    pthread_cond_destroy(&owner->crop_ready);
    pthread_mutex_destroy(&owner->mu);
    free(owner);
}

#ifdef MD_HAVE_PORTAL_INPUT
MdPortalSession *host_capture_owner_portal_session(const HostCaptureOwner *owner) {
    return owner ? md_capture_portal_session(owner->source.capture) : NULL;
}

MdPortalSession *host_capture_owner_retain_portal_session(HostCaptureOwner *owner) {
    pthread_mutex_lock(&owner->mu);
    MdPortalSession *portal = owner->source.capture->config.portal_input ?
        md_portal_session_ref(host_capture_owner_portal_session(owner)) : NULL;
    pthread_mutex_unlock(&owner->mu);
    return portal;
}
#endif

static bool source_revoked(const CaptureSource *source) {
#ifdef MD_HAVE_PORTAL_INPUT
    if (!source->capture->config.portal_input) return false;
    MdPortalSession *portal = md_capture_portal_session(source->capture);
    return portal && md_portal_session_revoked(portal);
#else
    (void)source;
    return false;
#endif
}

bool host_capture_owner_bind_audio(HostCaptureOwner *owner, void *audio,
                                   void (*invalidate_audio)(void *), uint64_t *generation) {
    if (!owner || !audio || !invalidate_audio || !generation) return false;
    pthread_mutex_lock(&owner->mu);
    bool ok = !owner->audio && !owner->fenced && owner->source.valid &&
              !source_revoked(&owner->source);
    if (ok) {
        *generation = owner->generation;
        owner->audio = audio;
        owner->invalidate_audio = invalidate_audio;
    }
    pthread_mutex_unlock(&owner->mu);
    return ok;
}

void host_capture_owner_unbind_audio(HostCaptureOwner *owner, void *audio) {
    pthread_mutex_lock(&owner->mu);
    if (owner->audio == audio) {
        owner->audio = NULL;
        owner->invalidate_audio = NULL;
    }
    pthread_mutex_unlock(&owner->mu);
}

static bool rect_equal(const MdCaptureRect *a, const MdCaptureRect *b) {
    return a->x == b->x && a->y == b->y &&
           a->width == b->width && a->height == b->height;
}

static HostCaptureFrame frame_view(const HostCaptureOwner *owner) {
    return (HostCaptureFrame){ .frame = owner->source.frame,
                               .rect = owner->source.rect,
                               .generation = owner->generation };
}

static bool oversized(const MdFrame *frame) {
    return frame->width > MD_CAPTURE_CROP_MAX_DIMENSION ||
           frame->height > MD_CAPTURE_CROP_MAX_DIMENSION ||
           (uint64_t)frame->width * frame->height > MD_CAPTURE_CROP_MAX_PIXELS;
}

static bool packed(const MdFrame *frame) {
    if (frame->format != MD_PIX_CAPTURE_BGRA && frame->format != MD_PIX_CAPTURE_BGRX &&
        frame->format != MD_PIX_CAPTURE_RGBA && frame->format != MD_PIX_CAPTURE_RGBX)
        return false;
    if (frame->buf_type != MD_BUF_CPU || !frame->data || !frame->width || !frame->height ||
        frame->width > frame->stride / 4) return false;
    size_t row = (size_t)frame->width * 4;
    return frame->data_size >= row &&
        frame->height - 1 <= (frame->data_size - row) / frame->stride;
}

static void copy_packed(MdFrame *dst, const MdFrame *src, uint8_t *data) {
    uint32_t stride = src->width * 4;
    for (uint32_t y = 0; y < src->height; ++y)
        memcpy(data + (size_t)y * stride, src->data + (size_t)y * src->stride, stride);
    dst->data = data;
    dst->stride = stride;
    dst->data_size = (size_t)stride * src->height;
}

/* Capture worker only, with mu held and the native mapping still borrowed. */
static bool prepare_crop(HostCaptureOwner *owner, const MdFrame *native) {
    NativeCrop *crop = owner->crop;
    if (!crop || crop->done) return false;
    if (crop->generation != owner->generation) {
        crop->status = HOST_CAPTURE_SNAPSHOT_STALE;
    } else {
        crop->frame = frame_view(owner);
        crop->frame.frame.data = NULL;
        MdCaptureCropResult rc = md_capture_crop_checked(native, &crop->region, &crop->rgb);
        crop->status = rc == MD_CAPTURE_CROP_OK ? HOST_CAPTURE_SNAPSHOT_OK :
            HOST_CAPTURE_SNAPSHOT_UNAVAILABLE;
    }
    crop->prepared = true;
    return true;
}

/* Called with mu held. */
static bool cache_frame(HostCaptureOwner *owner, const MdFrame *frame,
                        const MdCaptureRect *rect, HostCaptureFrame *out) {
    bool native = false;
#ifdef __APPLE__
    native = !owner->bounded && frame->buf_type == MD_BUF_GPU &&
        frame->format == MD_PIX_CAPTURE_NV12 && frame->gpu_handle;
#endif
    if (!native && (frame->buf_type != MD_BUF_CPU || !frame->data || !frame->data_size))
        return false;
    size_t size = native ? 0 : frame->data_size;
    if (owner->bounded) {
        if (!packed(frame)) return false;
        uint64_t pixels = (uint64_t)frame->width * frame->height;
        size = pixels > HOST_CAPTURE_BOUNDED_CACHE_MAX_PIXELS ? 0 : (size_t)pixels * 4;
    }
    if (owner->fenced) return false;
    CaptureSource *source = &owner->source;
    uint8_t *data = source->frame.data;
    if (!size) {
        free(data);
        data = NULL;
        source->capacity = 0;
    } else if (size > source->capacity) {
        data = realloc(data, size);
        if (!data) return false;
        source->capacity = size;
    }
    if (source->valid && (source->frame.width != frame->width ||
                         source->frame.height != frame->height ||
                         !rect_equal(&source->rect, rect)))
        advance_generation(owner);
    release_surface(&source->frame);
    source->frame = *frame;
#ifdef __APPLE__
    if (native) CVPixelBufferRetain(frame->gpu_handle);
#endif
    source->frame.data = data;
    source->frame.data_size = size;
    uint64_t copy_start = MD_PERF_START();
    if (data && owner->bounded) copy_packed(&source->frame, frame, data);
    else if (data) memcpy(data, frame->data, size);
    if (data) MD_PERF_END(owner_copy, copy_start);
    source->frame.dmabuf_fd = -1;
    if (!native) source->frame.gpu_handle = NULL;
    source->rect = *rect;
    source->valid = true;
    atomic_store(&owner->published_generation, owner->generation);
    *out = frame_view(owner);
    return true;
}

static int acquire_frame(HostCaptureOwner *owner, uint32_t timeout_ms,
                         bool first, HostCaptureFrame *out, bool (*skip)(void *), void *arg) {
    MdCaptureCtx *cap = owner->source.capture;
    MdFrame native;
    uint64_t acquire_start = MD_PERF_START();
    int rc = md_capture_get_frame(cap, &native, timeout_ms);
    if (!rc) MD_PERF_END(acquire, acquire_start);
    if (source_revoked(&owner->source)) {
        invalidate(owner);
        if (rc == 0) md_capture_release_frame(cap, &native);
        return HOST_CAPTURE_REVOKED;
    }
    if (rc != 0) {
        if (rc != MD_CAPTURE_IDLE) invalidate(owner);
        return rc;
    }

    bool crop_prepared = false;
    MdCaptureRect rect = {0};
    md_capture_get_output_rect(cap, &rect);
    if (skip && native.buf_type == MD_BUF_CPU && owner->source.valid &&
        native.width == owner->source.frame.width && native.height == owner->source.frame.height &&
        rect_equal(&owner->source.rect, &rect) && skip(arg)) {
#ifdef __APPLE__
        pthread_mutex_lock(&owner->mu);
        release_surface(&owner->source.deferred);
        if (!owner->fenced && !owner->bounded && native.gpu_handle &&
            (native.format == MD_PIX_CAPTURE_BGRA || native.format == MD_PIX_CAPTURE_RGBA)) {
            CVPixelBufferRetain(native.gpu_handle);
            owner->source.deferred = native;
            owner->source.deferred.data = NULL;
        }
        pthread_mutex_unlock(&owner->mu);
#endif
        md_capture_release_frame(cap, &native);
        return HOST_CAPTURE_SKIPPED;
    }
    pthread_mutex_lock(&owner->mu);
    release_surface(&owner->source.deferred);
    bool cached = !(first && !owner->bounded && (native.width < MD_INPUT_MIN_SCREEN_DIMENSION ||
                   native.height < MD_INPUT_MIN_SCREEN_DIMENSION)) &&
        cache_frame(owner, &native, &rect, out);
    if (cached) {
        crop_prepared = prepare_crop(owner, &native);
        pthread_cond_broadcast(&owner->crop_ready);
    }
    pthread_mutex_unlock(&owner->mu);
    if (!cached) {
        invalidate(owner);
        rc = HOST_CAPTURE_UNUSABLE_FRAME;
    }
    md_capture_release_frame(cap, &native);
    if (crop_prepared) {
        pthread_mutex_lock(&owner->mu);
        /* A timed-out waiter may have been replaced during release. */
        if (owner->crop && owner->crop->prepared) {
            owner->crop->done = true;
            pthread_cond_broadcast(&owner->crop_ready);
        }
        pthread_mutex_unlock(&owner->mu);
    }
    return rc;
}

int host_capture_owner_acquire(HostCaptureOwner *owner, uint32_t timeout_ms,
                               HostCaptureFrame *out) {
    return acquire_frame(owner, timeout_ms, false, out, NULL, NULL);
}

int host_capture_owner_acquire_paced(HostCaptureOwner *owner, uint32_t timeout_ms,
                                     bool (*skip)(void *), void *arg, HostCaptureFrame *out) {
    return acquire_frame(owner, timeout_ms, false, out, skip, arg);
}

int host_capture_owner_arm(HostCaptureOwner *owner, uint32_t timeout_ms,
                           HostCaptureFrame *first) {
    if (!owner) return MD_CAPTURE_ERROR;
    int rc = md_capture_start(owner->source.capture);
    if (rc == 0) rc = acquire_frame(owner, timeout_ms, true, first, NULL, NULL);
    if (rc != 0) host_capture_owner_stop(owner);
    return rc == HOST_CAPTURE_UNUSABLE_FRAME ? MD_CAPTURE_ERROR : rc;
}

bool host_capture_owner_cached(HostCaptureOwner *owner, HostCaptureFrame *out) {
    /* Owner thread only; snapshot readers never mutate the cache. */
    pthread_mutex_lock(&owner->mu);
    bool ok = !owner->fenced && owner->source.valid && !source_revoked(&owner->source);
#ifdef __APPLE__
    MdFrame deferred = owner->source.deferred;
    CVPixelBufferRef pb = deferred.gpu_handle;
    if (ok && pb) {
        /* Do not fall back to stale pixels if remapping or allocating fails. */
        ok = false;
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            deferred.data = CVPixelBufferGetBaseAddress(pb);
            ok = cache_frame(owner, &deferred, &owner->source.rect, out);
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            if (ok) release_surface(&owner->source.deferred);
        }
    }
#endif
    if (ok) *out = frame_view(owner);
    pthread_mutex_unlock(&owner->mu);
    return ok;
}

bool host_capture_owner_available(HostCaptureOwner *owner) {
    if (!owner) return false;
    pthread_mutex_lock(&owner->mu);
    bool available = !owner->fenced && owner->source.valid && !source_revoked(&owner->source);
    pthread_mutex_unlock(&owner->mu);
    return available;
}

#ifdef __APPLE__
/* Align the conversion origin to the chroma grid, then crop the extra
 * leading pixel/row. Do not materialize an oversized desktop for a crop. */
static bool surface_bgra(MdFrame *frame, const MdCaptureRegion *region) {
    CVPixelBufferRef pb = frame->gpu_handle;
    if (!pb) return false;
    unsigned x = region ? (unsigned)region->x & ~1u : 0;
    unsigned y = region ? (unsigned)region->y & ~1u : 0;
    unsigned w = region ? (unsigned)region->width + ((unsigned)region->x - x) : frame->width;
    unsigned h = region ? (unsigned)region->height + ((unsigned)region->y - y) : frame->height;
    size_t size = (size_t)w * h * 4;
    uint8_t *data = malloc(size);
    if (!data) return false;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        free(data);
        return false;
    }
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    int rc = NV12ToARGB(yp + y * ys + x, (int)ys, uv + (y / 2) * uvs + x,
                       (int)uvs, data, (int)(w * 4), (int)w, (int)h);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (rc) { free(data); return false; }
    frame->gpu_handle = NULL;
    frame->width = w; frame->height = h; frame->stride = w * 4;
    frame->data_size = size; frame->data = data;
    frame->buf_type = MD_BUF_CPU; frame->format = MD_PIX_CAPTURE_BGRA;
    return true;
}
#endif

bool host_capture_owner_snapshot(HostCaptureOwner *owner, uint64_t expected_generation,
                                 HostCaptureFrame *out) {
    bool ok = false;
    pthread_mutex_lock(&owner->mu);
    if (!owner->fenced && (!expected_generation || owner->generation == expected_generation) &&
        owner->source.valid && !source_revoked(&owner->source)) {
        HostCaptureFrame snapshot = frame_view(owner);
#ifdef __APPLE__
        if (snapshot.frame.gpu_handle && !oversized(&snapshot.frame)) {
            ok = surface_bgra(&snapshot.frame, NULL);
            if (ok) *out = snapshot;
        }
#endif
        uint8_t *data = snapshot.frame.data && !ok ? malloc(snapshot.frame.data_size) : NULL;
        if (data) {
            memcpy(data, snapshot.frame.data, snapshot.frame.data_size);
            snapshot.frame.data = data;
            *out = snapshot;
            ok = true;
        }
    }
    pthread_mutex_unlock(&owner->mu);
    return ok;
}

/* Only for a bounded owner holding no pixels for its oversized source: wait
 * for the worker's next native frame. Backends release the previous native
 * mapping before reporting damage-idle, so an idle source cannot be cropped
 * here. Bound the wait even when no frame arrives or the caller is draining
 * before the capture thread stops. */
static HostCaptureSnapshotStatus wait_for_crop(HostCaptureOwner *owner,
    uint64_t generation, const MdCaptureRegion *region, HostCaptureFrame *out,
    uint8_t **rgb) {
    if (owner->crop) return HOST_CAPTURE_SNAPSHOT_UNAVAILABLE;
    NativeCrop crop = { .region = *region, .generation = generation };
    uint64_t deadline = md_monotonic_ns() + UINT64_C(1000000000);
    owner->crop = &crop;
    while (!crop.done && atomic_load(&owner->published_generation) == generation) {
        if (md_cond_timedwait_until(&owner->crop_ready, &owner->mu, deadline)) break;
    }
    owner->crop = NULL;
    uint64_t current = atomic_load(&owner->published_generation);
    HostCaptureSnapshotStatus status = !current || source_revoked(&owner->source) ?
        HOST_CAPTURE_SNAPSHOT_LOST : current != generation ? HOST_CAPTURE_SNAPSHOT_STALE :
        crop.done ? crop.status : HOST_CAPTURE_SNAPSHOT_UNAVAILABLE;
    if (status == HOST_CAPTURE_SNAPSHOT_OK) {
        *out = crop.frame;
        *rgb = crop.rgb;
    } else {
        free(crop.rgb);
    }
    return status;
}

HostCaptureSnapshotStatus host_capture_owner_screenshot(HostCaptureOwner *owner,
    uint64_t expected_generation, const MdCaptureRegion *region,
    HostCaptureFrame *out, uint8_t **rgb) {
    *rgb = NULL;
    pthread_mutex_lock(&owner->mu);
    HostCaptureSnapshotStatus status = HOST_CAPTURE_SNAPSHOT_LOST;
    if (!owner->fenced && atomic_load(&owner->published_generation) &&
        owner->source.valid && !source_revoked(&owner->source)) {
        HostCaptureFrame snapshot = frame_view(owner);
        if (expected_generation && snapshot.generation != expected_generation) {
            status = HOST_CAPTURE_SNAPSHOT_STALE;
        } else if (oversized(&snapshot.frame)) {
            snapshot.frame.data = NULL;
            snapshot.frame.gpu_handle = NULL;
            *out = snapshot;
            MdCaptureCropResult bounds = region ?
                md_capture_crop_bounds(&snapshot.frame, region) : MD_CAPTURE_CROP_TOO_LARGE;
#ifdef __APPLE__
            if (bounds == MD_CAPTURE_CROP_OK && owner->source.frame.gpu_handle) {
                MdFrame bgra = owner->source.frame;
                status = HOST_CAPTURE_SNAPSHOT_UNAVAILABLE;
                if (surface_bgra(&bgra, region)) {
                    MdCaptureRegion local = {region->x & 1, region->y & 1,
                                             region->width, region->height};
                    if (md_capture_crop_checked(&bgra, &local, rgb) == MD_CAPTURE_CROP_OK)
                        status = HOST_CAPTURE_SNAPSHOT_OK;
                    free(bgra.data);
                }
            } else
#endif
            if (bounds == MD_CAPTURE_CROP_OK && owner->source.frame.data)
                /* The owned cache outlives damage-idle; crop it in place. */
                status = md_capture_crop_checked(&owner->source.frame, region, rgb) ==
                    MD_CAPTURE_CROP_OK ? HOST_CAPTURE_SNAPSHOT_OK : HOST_CAPTURE_SNAPSHOT_UNAVAILABLE;
            else if (bounds == MD_CAPTURE_CROP_OK)
                status = wait_for_crop(owner, snapshot.generation, region, out, rgb);
            else
                status = bounds == MD_CAPTURE_CROP_TOO_LARGE ?
                    HOST_CAPTURE_SNAPSHOT_TOO_LARGE : HOST_CAPTURE_SNAPSHOT_INVALID;
        } else {
            status = HOST_CAPTURE_SNAPSHOT_UNAVAILABLE;
#ifdef __APPLE__
            if (snapshot.frame.gpu_handle && surface_bgra(&snapshot.frame, NULL)) {
                *out = snapshot;
                status = HOST_CAPTURE_SNAPSHOT_OK;
            } else
#endif
            if (packed(&snapshot.frame)) {
                uint8_t *pixels = malloc((size_t)snapshot.frame.width * snapshot.frame.height * 4);
                if (pixels) {
                    copy_packed(&snapshot.frame, &owner->source.frame, pixels);
                    *out = snapshot;
                    status = HOST_CAPTURE_SNAPSHOT_OK;
                }
            }
        }
    }
    pthread_mutex_unlock(&owner->mu);
    return status;
}

HostCaptureOwner *host_capture_owner_create_for_output(const HostCaptureOwner *owner,
                                                      const char *output) {
    MdCaptureConfig cfg = owner->source.capture->config;
    cfg.output = output;
    return owner->bounded ? host_capture_owner_create_bounded(&cfg) : host_capture_owner_create(&cfg);
}

void host_capture_owner_swap_source(HostCaptureOwner *owner, HostCaptureOwner *candidate) {
    pthread_mutex_lock(&owner->mu);
    CaptureSource retired = owner->source;
    owner->source = candidate->source;
    candidate->source = retired;
    advance_generation(owner);
    atomic_store(&owner->published_generation,
        !owner->fenced && owner->source.valid ? owner->generation : 0);
    pthread_cond_broadcast(&owner->crop_ready);
    pthread_mutex_unlock(&owner->mu);
}

bool host_capture_owner_recover(HostCaptureOwner *owner, MdCaptureRecovery recovery,
                                uint32_t stall_ms, uint32_t restarts) {
    if (recovery == MD_CAPTURE_RECOVERY_NONE) return true;
    MdCaptureCtx *cap = owner->source.capture;
    host_capture_owner_stop(owner);
    if (recovery == MD_CAPTURE_RECOVERY_EXHAUSTED) {
        bool forget = !cap->config.portal_input && md_capture_stall_may_forget(&cap->config);
        if (forget) md_capture_forget_authorization(cap);
        fprintf(stderr, "host: capture unrecoverable after %u restarts; "
                        "capture authorization %s; operator action required\n",
                restarts, forget ? "cleared" : "retained");
        return false;
    }
    fprintf(stderr, "host: capture broken for %ums with a client "
                    "connected — restarting capture (attempt %u)\n", stall_ms, restarts);
    if (md_capture_start(cap) != 0) fprintf(stderr, "host: capture restart failed\n");
    return true;
}
