#ifndef HOST_SCREENSHOT_SERVICE_H
#define HOST_SCREENSHOT_SERVICE_H

#include "capture_owner.h"
#include "mcp_context.h"

typedef struct HostScreenshotService HostScreenshotService;

/* Borrows the capture owner. Drain all MCP contexts using the service before
 * destroying it. The MCP runtime owns the operation table and result TTLs. */
HostScreenshotService *host_screenshot_service_create(HostCaptureOwner *owner);
void host_screenshot_service_destroy(HostScreenshotService *service);
extern const MdMcpHostProviders host_screenshot_providers;

#endif
