#include "capture_owner.h"
#include "input.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    MdCaptureCtx *capture;
    char *output; /* lifetime of capture->config.output */
    MdFrame frame;
    MdCaptureRect rect;
    size_t capacity;
    bool valid;
} CaptureSource;

struct HostCaptureOwner {
    pthread_mutex_t mu; /* snapshot readers vs. the lifecycle thread */
    CaptureSource source;
    uint64_t generation;
    bool fenced;
    void *audio;
    void (*invalidate_audio)(void *);
};

static void advance_generation(HostCaptureOwner *owner) {
    if (++owner->generation == 0) ++owner->generation;
    if (owner->audio) owner->invalidate_audio(owner->audio);
}

static void invalidate(HostCaptureOwner *owner) {
    pthread_mutex_lock(&owner->mu);
    if (owner->source.valid) {
        owner->source.valid = false;
        advance_generation(owner);
    }
    pthread_mutex_unlock(&owner->mu);
}

HostCaptureOwner *host_capture_owner_create(const MdCaptureConfig *config) {
    HostCaptureOwner *owner = calloc(1, sizeof(*owner));
    if (!owner) return NULL;
    if (pthread_mutex_init(&owner->mu, NULL) != 0) {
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
    return owner;
fail:
    host_capture_owner_destroy(owner);
    return NULL;
}

void host_capture_owner_fence(HostCaptureOwner *owner) {
    if (!owner) return;
    pthread_mutex_lock(&owner->mu);
    owner->fenced = true;
    advance_generation(owner);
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
    free(owner->source.frame.data);
    free(owner->source.output);
    pthread_mutex_destroy(&owner->mu);
    free(owner);
}

#ifdef MD_HAVE_PORTAL_INPUT
MdPortalSession *host_capture_owner_portal_session(const HostCaptureOwner *owner) {
    return owner ? md_capture_portal_session(owner->source.capture) : NULL;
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

static bool cache_frame(HostCaptureOwner *owner, const MdFrame *frame,
                        const MdCaptureRect *rect, HostCaptureFrame *out) {
    if (frame->buf_type != MD_BUF_CPU || !frame->data || !frame->data_size)
        return false;
    pthread_mutex_lock(&owner->mu);
    if (owner->fenced) {
        pthread_mutex_unlock(&owner->mu);
        return false;
    }
    CaptureSource *source = &owner->source;
    uint8_t *data = source->frame.data;
    if (frame->data_size > source->capacity) {
        data = realloc(data, frame->data_size);
        if (!data) {
            pthread_mutex_unlock(&owner->mu);
            return false;
        }
        source->capacity = frame->data_size;
    }
    if (source->valid && (source->frame.width != frame->width ||
                         source->frame.height != frame->height ||
                         !rect_equal(&source->rect, rect)))
        advance_generation(owner);
    memcpy(data, frame->data, frame->data_size);
    source->frame = *frame;
    source->frame.data = data;
    source->frame.dmabuf_fd = -1;
    source->frame.gpu_handle = NULL;
    source->rect = *rect;
    source->valid = true;
    *out = frame_view(owner);
    pthread_mutex_unlock(&owner->mu);
    return true;
}

static int acquire_frame(HostCaptureOwner *owner, uint32_t timeout_ms,
                         bool first, HostCaptureFrame *out) {
    MdCaptureCtx *cap = owner->source.capture;
    MdFrame native;
    int rc = md_capture_get_frame(cap, &native, timeout_ms);
    if (source_revoked(&owner->source)) {
        invalidate(owner);
        if (rc == 0) md_capture_release_frame(cap, &native);
        return HOST_CAPTURE_REVOKED;
    }
    if (rc != 0) {
        if (rc != MD_CAPTURE_IDLE) invalidate(owner);
        return rc;
    }

    MdCaptureRect rect = {0};
    md_capture_get_output_rect(cap, &rect);
    if ((first && (native.width < MD_INPUT_MIN_SCREEN_DIMENSION ||
                   native.height < MD_INPUT_MIN_SCREEN_DIMENSION)) ||
        !cache_frame(owner, &native, &rect, out)) {
        invalidate(owner);
        rc = HOST_CAPTURE_UNUSABLE_FRAME;
    }
    md_capture_release_frame(cap, &native);
    return rc;
}

int host_capture_owner_acquire(HostCaptureOwner *owner, uint32_t timeout_ms,
                               HostCaptureFrame *out) {
    return acquire_frame(owner, timeout_ms, false, out);
}

int host_capture_owner_arm(HostCaptureOwner *owner, uint32_t timeout_ms,
                           HostCaptureFrame *first) {
    if (!owner) return MD_CAPTURE_ERROR;
    int rc = md_capture_start(owner->source.capture);
    if (rc == 0) rc = acquire_frame(owner, timeout_ms, true, first);
    if (rc != 0) host_capture_owner_stop(owner);
    return rc == HOST_CAPTURE_UNUSABLE_FRAME ? MD_CAPTURE_ERROR : rc;
}

bool host_capture_owner_cached(HostCaptureOwner *owner, HostCaptureFrame *out) {
    /* Owner thread only; snapshot readers never mutate the cache. */
    pthread_mutex_lock(&owner->mu);
    bool ok = !owner->fenced && owner->source.valid && !source_revoked(&owner->source);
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

bool host_capture_owner_snapshot(HostCaptureOwner *owner, uint64_t expected_generation,
                                 HostCaptureFrame *out) {
    bool ok = false;
    pthread_mutex_lock(&owner->mu);
    if (!owner->fenced && (!expected_generation || owner->generation == expected_generation) &&
        owner->source.valid && !source_revoked(&owner->source)) {
        HostCaptureFrame snapshot = frame_view(owner);
        uint8_t *data = malloc(snapshot.frame.data_size);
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

HostCaptureOwner *host_capture_owner_create_for_output(const HostCaptureOwner *owner,
                                                      const char *output) {
    MdCaptureConfig cfg = owner->source.capture->config;
    cfg.output = output;
    return host_capture_owner_create(&cfg);
}

void host_capture_owner_swap_source(HostCaptureOwner *owner, HostCaptureOwner *candidate) {
    pthread_mutex_lock(&owner->mu);
    CaptureSource retired = owner->source;
    owner->source = candidate->source;
    candidate->source = retired;
    advance_generation(owner);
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
