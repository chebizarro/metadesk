/* Host-local capture lifetime and generation-tagged CPU frames. */
#ifndef HOST_CAPTURE_OWNER_H
#define HOST_CAPTURE_OWNER_H

#include "capture.h"
#include <stdatomic.h>

#ifdef MD_HAVE_PORTAL_INPUT
#include "portal_session.h"
#endif

typedef struct HostCaptureOwner HostCaptureOwner;

typedef struct {
    MdFrame frame;
    MdCaptureRect rect; /* same-frame desktop geometry; zero when unknown */
    uint64_t generation;
} HostCaptureFrame;

enum { HOST_CAPTURE_SKIPPED = 2, HOST_CAPTURE_UNUSABLE_FRAME = -6, HOST_CAPTURE_REVOKED = -7 };

/* Create and arm on the platform's startup thread. After an explicit handoff
 * (e.g. pthread_create), only the worker may use the lifecycle/view functions
 * until it has joined. The owner never takes an encoder or a client lock. */
HostCaptureOwner *host_capture_owner_create(const MdCaptureConfig *config);
/* Screenshot-only owner: caches packed pixels for frames up to
 * HOST_CAPTURE_BOUNDED_CACHE_MAX_PIXELS (8K UHD fits); larger frames retain
 * geometry only. */
#define HOST_CAPTURE_BOUNDED_CACHE_MAX_PIXELS (UINT64_C(2) * MD_CAPTURE_CROP_MAX_PIXELS)
HostCaptureOwner *host_capture_owner_create_bounded(const MdCaptureConfig *config);
int host_capture_owner_arm(HostCaptureOwner *owner, uint32_t timeout_ms,
                           HostCaptureFrame *first);
/* Thread-safe terminal cache fence; performs no native capture calls. */
void host_capture_owner_fence(HostCaptureOwner *owner);
/* One locally armed sibling source. The invalidator runs under the owner lock
 * on generation change and must do memory-only work, never call the owner.
 * Stop/quiesce native callbacks and unbind before destroying either object. */
bool host_capture_owner_bind_audio(HostCaptureOwner *, void *audio,
                                   void (*invalidate_audio)(void *), uint64_t *generation);
void host_capture_owner_unbind_audio(HostCaptureOwner *, void *audio);
void host_capture_owner_stop(HostCaptureOwner *owner);
/* All users (including concurrent snapshot callers) must be quiesced. */
void host_capture_owner_destroy(HostCaptureOwner *owner);

/* Acquire, copy and release the native frame before returning. On success,
 * out borrows the owner's CPU cache or retained surface until the next lifecycle call.
 * IDLE does not invalidate a healthy cached frame. */
int host_capture_owner_acquire(HostCaptureOwner *owner, uint32_t timeout_ms,
                               HostCaptureFrame *out);
/* The worker may defer copying a same-geometry frame when no screenshot
 * consumer needs the latest pixels. Native frames are already copy-free. */
int host_capture_owner_acquire_paced(HostCaptureOwner *, uint32_t timeout_ms,
                                     bool (*skip)(void *), void *, HostCaptureFrame *);
bool host_capture_owner_cached(HostCaptureOwner *owner, HostCaptureFrame *out);

/* Thread-safe copy-out. Pass 0 for latest or a nonzero expected generation.
 * False leaves out untouched (no healthy cache, stale generation or OOM).
 * On success the caller owns out->frame.data and must free it. */
/* Nonblocking readiness projection (no native backend calls, no frame copy). */
bool host_capture_owner_available(HostCaptureOwner *owner);
bool host_capture_owner_snapshot(HostCaptureOwner *owner, uint64_t expected_generation,
                                 HostCaptureFrame *out);

/* Nonblocking projection: 0 means no healthy frame. */
uint64_t host_capture_owner_generation(const HostCaptureOwner *owner);
/* Wait for a cached frame captured after the input boundary (same clock as
 * md_capture_clock_ns). False permits a same-generation cached fallback. */
bool host_capture_owner_wait_after(HostCaptureOwner *owner, uint64_t geometry,
    uint64_t after_ns, uint64_t deadline_ns, const atomic_bool *interrupted);

typedef enum {
    HOST_CAPTURE_SNAPSHOT_OK, HOST_CAPTURE_SNAPSHOT_LOST,
    HOST_CAPTURE_SNAPSHOT_STALE, HOST_CAPTURE_SNAPSHOT_TOO_LARGE,
    HOST_CAPTURE_SNAPSHOT_UNAVAILABLE, HOST_CAPTURE_SNAPSHOT_INVALID,
} HostCaptureSnapshotStatus;
/* Like snapshot(), but reports the reason and bounds the copy even for a
 * stream owner. A bounded region of an oversized source is cropped from the
 * owned cache under the same generation fence, so it works while the source
 * is damage-idle. Only a bounded owner whose source exceeds its pixel cache
 * waits (at most 1 s) for the worker to crop the next native frame. For an
 * oversized source, out contains source metadata and *rgb owns the packed
 * crop; otherwise *rgb is NULL.
 * TOO_LARGE returns only same-frame metadata (no pixel data). */
HostCaptureSnapshotStatus host_capture_owner_screenshot(HostCaptureOwner *owner,
    uint64_t expected_generation, const MdCaptureRegion *region,
    HostCaptureFrame *out, uint8_t **rgb);

/* Stage on the owning thread. Arm the candidate before committing it.
 * Swap is memory-only: it advances the live generation, publishes the new
 * first frame and leaves the retired context in candidate for destruction.
 * The candidate must not be shared with readers. */
HostCaptureOwner *host_capture_owner_create_for_output(const HostCaptureOwner *owner,
                                                      const char *output);
void host_capture_owner_swap_source(HostCaptureOwner *owner, HostCaptureOwner *candidate);

/* Apply the stream watchdog's decision. False means capture is terminal. */
bool host_capture_owner_recover(HostCaptureOwner *owner, MdCaptureRecovery recovery,
                                uint32_t stall_ms, uint32_t restarts);

#ifdef MD_HAVE_PORTAL_INPUT
/* Borrowed for input setup; this does not transfer capture ownership. */
MdPortalSession *host_capture_owner_portal_session(const HostCaptureOwner *owner);
/* Retain the armed, pinned source's consent fence for nonblocking readers. */
MdPortalSession *host_capture_owner_retain_portal_session(HostCaptureOwner *owner);
#endif

#endif
