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
HostServiceSlot host_screenshot_service_slot(const HostServices *services);
/* Both transports share the reservation and capture/encode implementation.
 * A successful reservation must be released after capture (including errors). */
uint64_t host_screenshot_service_generation(HostScreenshotService *service);
MdMcpCode host_screenshot_service_reserve(HostScreenshotService *service);
void host_screenshot_service_release(HostScreenshotService *service);
MdMcpCode host_screenshot_service_capture(HostScreenshotService *service,
    const MdCaptureRegion *region, uint64_t geometry, bool (*cancel)(void *),
    void *cancel_data, HostScreenshot *out);
/* Caller owns the metadata object. Full includes region and capture time. */
cJSON *host_screenshot_metadata(const HostScreenshot *frame, bool full);
extern const MdMcpHostProviders host_screenshot_providers;

#endif
