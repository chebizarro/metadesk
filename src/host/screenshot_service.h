#ifndef HOST_SCREENSHOT_SERVICE_H
#define HOST_SCREENSHOT_SERVICE_H

#include "host_services.h"
#include "host_screenshot.h"
#include "mcp_context.h"

typedef struct HostScreenshotService HostScreenshotService;

/* Borrows the capture owner. Drain all MCP contexts using the service before
 * destroying it. The MCP runtime owns the operation table and result TTLs. */
HostScreenshotService *host_screenshot_service_create(HostCaptureOwner *owner);
void host_screenshot_service_destroy(HostScreenshotService *service);
/* Host startup only. Empty slot if disabled or no capture was armed. */
HostServiceSlot host_screenshot_service_slot(HostServices *services);
/* Both transports share the reservation and capture/encode implementation.
 * A successful reservation must be released after capture (including errors). */
uint64_t host_screenshot_service_generation(HostScreenshotService *service);
MdMcpCode host_screenshot_service_reserve(HostScreenshotService *service);
void host_screenshot_service_release(HostScreenshotService *service);
MdMcpCode host_screenshot_service_capture(HostScreenshotService *service,
    const MdCaptureRegion *region, uint64_t geometry, bool (*cancel)(void *),
    void *cancel_data, HostScreenshot *out);
/* Synchronous worker only, with the same reservation/geometry rules as
 * capture. Zero geometry selects the current generation; zero max_long_edge
 * selects the default. A successful result owns its PNG. */
MdMcpCode host_screenshot_service_capture_scaled(HostScreenshotService *service,
    const MdCaptureRegion *region, uint64_t geometry, const char *screenshot_id,
    uint32_t max_long_edge, bool (*cancel)(void *), void *cancel_data, HostScreenshot *out);
/* Native screenshot metadata. Caller owns it. Full includes region and capture time. */
cJSON *host_screenshot_metadata(const HostScreenshot *frame, bool full);
extern const MdMcpHostProviders host_screenshot_providers;

#endif
