/* Host-private screenshot worker; no capture backend calls. */
#ifndef HOST_SCREENSHOT_H
#define HOST_SCREENSHOT_H

#include "capture_owner.h"
#include "mcp_computer_schema.h"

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
    /* Scaled captures only. The exact per-axis scale is width/region.width
     * and height/region.height; these doubles are for reporting, not mapping. */
    char screenshot_id[MD_COMPUTER_ID_MAX + 1];
    uint32_t width, height;
    double scale_x, scale_y;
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

/* Same ownership as encode. A zero max_long_edge uses the contract default.
 * screenshot_id is a nonempty caller-assigned ID, copied by value. */
HostScreenshotStatus host_screenshot_encode_scaled(HostCaptureFrame *snapshot,
    const MdCaptureRegion *region, uint8_t *rgb, const char *screenshot_id,
    uint32_t max_long_edge, bool (*cancelled)(void *), void *cancel_data,
    HostScreenshot *out);

/* Maps a full delivered image pixel to a frame pixel, not a global desktop
 * point. Requires metadata from a successful scaled capture. */
bool host_screenshot_to_frame(const HostScreenshot *image, uint32_t x, uint32_t y,
    uint32_t *frame_x, uint32_t *frame_y);

#endif
