/* Host-private screenshot worker; no capture backend calls. */
#ifndef HOST_SCREENSHOT_H
#define HOST_SCREENSHOT_H

#include "capture_owner.h"

#define HOST_SCREENSHOT_PNG_MAX (5u * 1024u * 1024u)

typedef enum {
    HOST_SCREENSHOT_OK,
    HOST_SCREENSHOT_INVALID,
    HOST_SCREENSHOT_UNSUPPORTED,
    HOST_SCREENSHOT_TOO_LARGE,
    HOST_SCREENSHOT_OOM,
    HOST_SCREENSHOT_CANCELLED,
    HOST_SCREENSHOT_ENCODE_ERROR,
} HostScreenshotStatus;

typedef struct {
    uint8_t *png; /* on success, owned by caller (free with free()) */
    size_t png_size;
    uint32_t source_width, source_height;
    MdCaptureRegion region;
    MdCaptureRect rect;
    uint64_t generation;
    uint64_t capture_ns;
    uint32_t frame_seq;
} HostScreenshot;

/* Consumes snapshot->frame.data (must be owned, e.g. from copy-out, not a
 * cache view) and clears snapshot, including on failure. NULL region means
 * full frame. Optional cancellation callback runs on the worker thread.
 * Result contains metadata but no PNG on failure. Admission and generation
 * fences are the caller's responsibility. */
/* rgb, if non-NULL, is an owned, checked crop of region from snapshot. */
HostScreenshotStatus host_screenshot_encode(HostCaptureFrame *snapshot,
    const MdCaptureRegion *region, uint8_t *rgb, bool (*cancelled)(void *), void *cancel_data,
    HostScreenshot *out);

#endif
