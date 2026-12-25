/* Standalone MCP capture: local startup and one frame-cache worker. */
#ifndef HOST_MCP_CAPTURE_H
#define HOST_MCP_CAPTURE_H

#include "capture_owner.h"
#include <pthread.h>

/* Zero-initialize before arming. The worker borrows the host-owned capture. */
typedef struct {
    HostCaptureOwner *owner;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t wake;
    bool stopping;
    void (*failed)(void *);
    void *failed_data;
    void (*on_source_lost)(void *data);
    void *loss_data;
} HostMcpCapture;

/* Startup thread only. On success transfer an armed owner to *owned; no
 * owner means disabled by flag or policy.
 * config->no_interaction must be set for managed startup. */
int host_mcp_capture_arm(HostMcpCapture *capture, HostCaptureOwner **owned, bool capture_allowed,
                         uint32_t features, const MdCaptureConfig *config);
/* Optional observer for permanent backend loss, called under capture->mu.
 * The observer must outlive stop() and must not re-enter the pump. */
void host_mcp_capture_watch_loss(HostMcpCapture *capture, void (*callback)(void *), void *data);

/* Fence MCP admission first. Stop invalidates the cache and joins the worker;
 * snapshots remain safe until the bridge is drained and the owner destroyed. */
void host_mcp_capture_request_stop(HostMcpCapture *capture);
void host_mcp_capture_stop(HostMcpCapture *capture);

#endif
