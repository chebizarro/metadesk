#ifndef MD_VIEWER_SCREENSHOT_H
#define MD_VIEWER_SCREENSHOT_H

#include "feature_wire.h"

#define MD_VIEWER_SCREENSHOT_MAX (5u * 1024u * 1024u)

typedef struct {
    uint8_t *png;
    size_t length, received;
    bool complete;
} MdViewerScreenshot;

typedef enum {
    MD_SCREENSHOT_REJECTED, MD_SCREENSHOT_FAILED, MD_SCREENSHOT_RECEIVING, MD_SCREENSHOT_COMPLETE
} MdViewerScreenshotResult;

/* Call after feature-wire admission. CREDIT is returned only for storage
 * already reserved or bytes copied. The PNG is available only on COMPLETE. */
MdViewerScreenshotResult md_viewer_screenshot_receive(MdViewerScreenshot *shot,
    const MdFeatureFrame *frame, const cJSON *json, MdFeatureFrame *credit);
uint8_t *md_viewer_screenshot_take(MdViewerScreenshot *shot, size_t *length);
void md_viewer_screenshot_clear(MdViewerScreenshot *shot);
#endif
