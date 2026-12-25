#include "viewer_screenshot.h"

#include <stdlib.h>
#include <string.h>

void md_viewer_screenshot_clear(MdViewerScreenshot *shot) {
    free(shot->png);
    *shot = (MdViewerScreenshot){0};
}

uint8_t *md_viewer_screenshot_take(MdViewerScreenshot *shot, size_t *length) {
    *length = 0;
    if (!shot->complete) return NULL;
    uint8_t *png = shot->png;
    *length = shot->length;
    *shot = (MdViewerScreenshot){0};
    return png;
}

MdViewerScreenshotResult md_viewer_screenshot_receive(MdViewerScreenshot *shot,
    const MdFeatureFrame *frame, const cJSON *json, MdFeatureFrame *credit) {
    static const uint8_t signature[] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    if (shot->complete) goto invalid;
    if (frame->kind == MD_FEATURE_STATE) {
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(json, "status");
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "error");
        const char *const error_keys[] = {"error"};
        const char *const size_keys[] = {"error", "width", "height", "geometry"};
        if (cJSON_IsString(error) && (md_feature_json_fields(json, error_keys, 1) ||
            (!strcmp(error->valuestring, "too_large") && md_feature_json_fields(json, size_keys, 4)))) {
            md_viewer_screenshot_clear(shot);
            return MD_SCREENSHOT_FAILED;
        }
        if (!cJSON_IsString(status)) goto invalid;
        if (!strcmp(status->valuestring, "closed")) {
            const char *const keys[] = {"status"};
            if (!md_feature_json_fields(json, keys, 1) || !shot->png ||
                shot->received != shot->length || memcmp(shot->png, signature, sizeof(signature)))
                goto invalid;
            shot->complete = true;
            return MD_SCREENSHOT_COMPLETE;
        }
        const char *const keys[] = {"status", "length", "source", "width", "height",
            "region", "geometry", "capture_ns", "frame_seq"};
        const cJSON *length = cJSON_GetObjectItemCaseSensitive(json, "length");
        if (strcmp(status->valuestring, "ready") || shot->png ||
            !md_feature_json_fields(json, keys, sizeof(keys) / sizeof(*keys)) ||
            !cJSON_IsNumber(length) || length->valuedouble < sizeof(signature) ||
            length->valuedouble > MD_VIEWER_SCREENSHOT_MAX ||
            length->valuedouble != length->valueint)
            goto invalid;
        shot->length = (size_t)length->valueint;
        shot->png = malloc(shot->length);
        if (!shot->png) goto invalid;
    } else if (frame->kind == MD_FEATURE_DATA) {
        if (!shot->png || frame->position != shot->received ||
            frame->body_len > shot->length - shot->received)
            goto invalid;
        memcpy(shot->png + shot->received, frame->body, frame->body_len);
        shot->received += frame->body_len;
    } else goto invalid;
    size_t remaining = shot->length - shot->received;
    *credit = (MdFeatureFrame){.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_CREDIT,
        .operation_id = frame->operation_id, .position = shot->received,
        .value = remaining > MD_FEATURE_BYTE_WINDOW ? MD_FEATURE_BYTE_WINDOW : (uint32_t)remaining};
    return MD_SCREENSHOT_RECEIVING;
invalid:
    md_viewer_screenshot_clear(shot);
    return MD_SCREENSHOT_REJECTED;
}
