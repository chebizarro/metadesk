#include "screenshot_service.h"
#include "host_screenshot.h"

#include <inttypes.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(HOST_SCREENSHOT_PNG_MAX == MD_MCP_PNG_MAX, "PNG cap mismatch");

enum { SCREENSHOT_BUSY = 1u, SCREENSHOT_STOPPING = 2u };

struct HostScreenshotService {
    HostCaptureOwner *owner;
    HostServices *services; /* optional, borrowed for the host slot */
#ifdef MD_HAVE_PORTAL_INPUT
    MdPortalSession *portal; /* retained for the final delivery fence */
#endif
    atomic_uint state;
    pthread_mutex_t mu;
    pthread_cond_t idle;
};

typedef struct {
    HostScreenshotService *service;
    MdCaptureRegion region;
    uint64_t geometry;
} ScreenshotJob;

typedef struct {
    HostCaptureOwner *owner;
    uint64_t geometry;
    bool (*cancel)(void *);
    void *cancel_data;
} ScreenshotFence;

HostScreenshotService *host_screenshot_service_create(HostCaptureOwner *owner)
{
    HostScreenshotService *service = owner ? calloc(1, sizeof(*service)) : NULL;
    if (!service) return NULL;
    if (pthread_mutex_init(&service->mu, NULL)) {
        free(service);
        return NULL;
    }
    if (pthread_cond_init(&service->idle, NULL)) {
        pthread_mutex_destroy(&service->mu);
        free(service);
        return NULL;
    }
    service->owner = owner;
#ifdef MD_HAVE_PORTAL_INPUT
    service->portal = host_capture_owner_retain_portal_session(owner);
#endif
    atomic_init(&service->state, 0);
    return service;
}

void host_screenshot_service_destroy(HostScreenshotService *service)
{
    if (!service) return;
#ifdef MD_HAVE_PORTAL_INPUT
    md_portal_session_unref(service->portal);
#endif
    pthread_cond_destroy(&service->idle);
    pthread_mutex_destroy(&service->mu);
    free(service);
}

static void screenshot_slot_stop(void *data)
{
    HostScreenshotService *service = data;
    atomic_fetch_or(&service->state, SCREENSHOT_STOPPING);
    /* The bridge has already fenced admission and cancelled leases. Drain
     * the snapshot/encode job before the host stops the shared capture. */
    pthread_mutex_lock(&service->mu);
    while (atomic_load(&service->state) & SCREENSHOT_BUSY)
        pthread_cond_wait(&service->idle, &service->mu);
    pthread_mutex_unlock(&service->mu);
}

static void screenshot_slot_destroy(void *data)
{
    host_screenshot_service_destroy(data);
}

HostServiceSlot host_screenshot_service_slot(HostServices *services)
{
    if (!(services->policy->enabled & MD_FEATURE_SCREENSHOT)) return (HostServiceSlot){0};
    HostScreenshotService *service = host_screenshot_service_create(services->capture);
    if (service) service->services = services;
    return (HostServiceSlot){ .instance = service,
        .stop = screenshot_slot_stop, .destroy = screenshot_slot_destroy };
}

uint64_t host_screenshot_service_generation(HostScreenshotService *service)
{
    if (!service || (atomic_load(&service->state) & SCREENSHOT_STOPPING)) return 0;
    HostServices *services = service->services;
    if (services && (atomic_load(&services->fenced) ||
                     (atomic_load(&services->disarmed) & MD_FEATURE_SCREENSHOT))) return 0;
#ifdef MD_HAVE_PORTAL_INPUT
    if (service->portal && md_portal_session_revoked(service->portal)) return 0;
#endif
    return host_capture_owner_generation(service->owner);
}

static uint64_t screenshot_geometry(void *data)
{
    return host_screenshot_service_generation(data);
}

static uint32_t screenshot_ready(void *data)
{
    return screenshot_geometry(data) ? MD_FEATURE_SCREENSHOT : 0;
}

static bool cancelled(void *data)
{
    ScreenshotFence *fence = data;
    return (fence->cancel && fence->cancel(fence->cancel_data)) ||
        host_capture_owner_generation(fence->owner) != fence->geometry;
}

cJSON *host_screenshot_metadata(const HostScreenshot *frame, bool full)
{
    char geometry[21], capture_ns[21];
    snprintf(geometry, sizeof(geometry), "%" PRIu64, frame->generation);
    snprintf(capture_ns, sizeof(capture_ns), "%" PRIu64, frame->capture_ns);
    cJSON *meta = cJSON_CreateObject();
    if (!cJSON_AddNumberToObject(meta, "width", frame->source_width) ||
        !cJSON_AddNumberToObject(meta, "height", frame->source_height) ||
        !cJSON_AddStringToObject(meta, "geometry", geometry)) goto fail;
    if (full) {
        const MdCaptureRegion *r = &frame->region;
        int rect[] = { (int)r->x, (int)r->y, (int)r->width, (int)r->height };
        cJSON *region = cJSON_CreateIntArray(rect, 4);
        if (!cJSON_AddItemToObject(meta, "region", region)) {
            cJSON_Delete(region);
            goto fail;
        }
        if (!cJSON_AddStringToObject(meta, "source", "current") ||
            !cJSON_AddStringToObject(meta, "capture_ns", capture_ns) ||
            !cJSON_AddNumberToObject(meta, "frame_seq", frame->frame_seq)) goto fail;
    }
    return meta;
fail:
    cJSON_Delete(meta);
    return NULL;
}

static MdMcpCode capture(HostScreenshotService *service, const MdCaptureRegion *region,
    uint64_t geometry, const char *id, uint32_t edge, bool (*cancel)(void *),
    void *cancel_data, HostScreenshot *out)
{
    if (!out) return MD_MCP_INVALID_ARGS;
    *out = (HostScreenshot){0};
    if (!service || (edge && (edge < MD_COMPUTER_LONG_EDGE_MIN ||
        edge > MD_COMPUTER_LONG_EDGE_MAX || !id || !id[0] || strlen(id) > MD_COMPUTER_ID_MAX)))
        return MD_MCP_INVALID_ARGS;
    HostCaptureOwner *owner = service->owner;
    HostCaptureFrame snapshot;
    uint8_t *rgb;
    HostScreenshot image = {0};
    MdMcpCode code = MD_MCP_OK;
    if (cancel && cancel(cancel_data)) return MD_MCP_CANCELLED;
    switch (host_capture_owner_screenshot(owner, geometry, region, &snapshot, &rgb)) {
    case HOST_CAPTURE_SNAPSHOT_LOST: code = MD_MCP_SOURCE_LOST; break;
    case HOST_CAPTURE_SNAPSHOT_STALE: code = MD_MCP_STALE_GEOMETRY; break;
    case HOST_CAPTURE_SNAPSHOT_INVALID: code = MD_MCP_INVALID_ARGS; break;
    case HOST_CAPTURE_SNAPSHOT_UNAVAILABLE: code = MD_MCP_UNAVAILABLE; break;
    case HOST_CAPTURE_SNAPSHOT_TOO_LARGE:
        image = (HostScreenshot){ .source_width = snapshot.frame.width,
            .source_height = snapshot.frame.height, .generation = snapshot.generation };
        code = MD_MCP_TOO_LARGE;
        break;
    case HOST_CAPTURE_SNAPSHOT_OK: {
        ScreenshotFence fence = { owner, snapshot.generation, cancel, cancel_data };
        HostScreenshotStatus status = edge ?
            host_screenshot_encode_scaled(&snapshot, region, rgb, id, edge, cancelled, &fence, &image) :
            host_screenshot_encode(&snapshot, region, rgb, cancelled, &fence, &image);
        switch (status) {
        case HOST_SCREENSHOT_OK: break;
        case HOST_SCREENSHOT_INVALID: code = MD_MCP_INVALID_ARGS; break;
        case HOST_SCREENSHOT_TOO_LARGE: code = MD_MCP_TOO_LARGE; break;
        case HOST_SCREENSHOT_CANCELLED: code = MD_MCP_CANCELLED; break;
        default: code = MD_MCP_UNAVAILABLE; break;
        }
        break;
    }
    }
    if (image.generation) {
        uint64_t current = host_screenshot_service_generation(service);
        if (!current) code = MD_MCP_SOURCE_LOST;
        else if (current != image.generation) code = MD_MCP_STALE_GEOMETRY;
    }
    if (code) {
        free(image.png);
        image.png = NULL;
        image.png_size = 0;
        image.screenshot_id[0] = '\0';
        image.width = image.height = 0;
        image.scale_x = image.scale_y = 0;
    }
    *out = image;
    return code;
}

MdMcpCode host_screenshot_service_capture(HostScreenshotService *service,
    const MdCaptureRegion *region, uint64_t geometry, bool (*cancel)(void *),
    void *cancel_data, HostScreenshot *out)
{
    return capture(service, region, geometry, NULL, 0, cancel, cancel_data, out);
}

MdMcpCode host_screenshot_service_capture_scaled(HostScreenshotService *service,
    const MdCaptureRegion *region, uint64_t geometry, const char *screenshot_id,
    uint32_t max_long_edge, bool (*cancel)(void *), void *cancel_data, HostScreenshot *out)
{
    return capture(service, region, geometry, screenshot_id,
        max_long_edge ? max_long_edge : MD_COMPUTER_LONG_EDGE_DEFAULT, cancel, cancel_data, out);
}

static bool mcp_cancelled(void *data)
{
    return !md_mcp_lease_valid(data);
}

static MdMcpBlob *screenshot_work(const MdMcpLease *lease, void *data)
{
    ScreenshotJob *job = data;
    HostScreenshot image;
    char *encoded = NULL;
    cJSON *meta = NULL;
    MdMcpCode code = host_screenshot_service_capture(job->service,
        job->region.width ? &job->region : NULL, job->geometry, mcp_cancelled, (void *)lease, &image);
    if (!code) {
        encoded = malloc(4 * ((image.png_size + 2) / 3) + 1);
        if (!encoded || EVP_EncodeBlock((unsigned char *)encoded, image.png, (int)image.png_size) < 0)
            code = MD_MCP_UNAVAILABLE;
    }
    if (!code || code == MD_MCP_TOO_LARGE) {
        meta = host_screenshot_metadata(&image, !code);
        if (!meta) code = MD_MCP_UNAVAILABLE;
    }
    MdMcpBlob *result = md_mcp_lease_result(lease, "ready", code, meta,
        code ? NULL : "image/png", encoded, image.png_size);
    if (!code || code == MD_MCP_TOO_LARGE)
        md_mcp_blob_screenshot_fence(result, image.generation);
    free(encoded);
    free(image.png);
    return result;
}

MdMcpCode host_screenshot_service_reserve(HostScreenshotService *service)
{
    if (!screenshot_ready(service)) return MD_MCP_UNAVAILABLE;
    unsigned state = 0;
    if (!atomic_compare_exchange_strong(&service->state, &state, SCREENSHOT_BUSY))
        return (state & SCREENSHOT_STOPPING) ? MD_MCP_UNAVAILABLE : MD_MCP_BUSY;
    return MD_MCP_OK;
}

void host_screenshot_service_release(HostScreenshotService *service)
{
    pthread_mutex_lock(&service->mu);
    if (atomic_fetch_and(&service->state, ~SCREENSHOT_BUSY) & SCREENSHOT_STOPPING)
        pthread_cond_signal(&service->idle);
    pthread_mutex_unlock(&service->mu);
}

static void release_job(void *data)
{
    ScreenshotJob *job = data;
    host_screenshot_service_release(job->service);
    free(job);
}

static MdMcpOutcome screenshot_start(void *data, const MdMcpCaller *caller,
                                     const uint32_t region[4], uint64_t geometry)
{
    HostScreenshotService *service = data;
    MdMcpCode code = host_screenshot_service_reserve(service);
    if (code) return (MdMcpOutcome){ .code = code };
    ScreenshotJob *job = calloc(1, sizeof(*job));
    if (!job) {
        host_screenshot_service_release(service);
        return (MdMcpOutcome){ .code = MD_MCP_UNAVAILABLE };
    }
    job->service = service;
    job->geometry = geometry;
    if (region) job->region = (MdCaptureRegion){ region[0], region[1], region[2], region[3] };
    MdMcpOutcome out = md_mcp_operation_begin(caller, 0, true, screenshot_work, job, release_job);
    if (out.code) release_job(job);
    return out;
}

static void screenshot_operation(void *data, uint32_t feature, uint64_t id,
                                 const MdMcpCaller *owner, bool started)
{
    HostScreenshotService *service = data;
    if (service->services)
        host_services_mcp_operation(service->services, feature, id, owner, started);
}

const MdMcpHostProviders host_screenshot_providers = {
    .operation = screenshot_operation,
    .ready = screenshot_ready,
    .screenshot_geometry = screenshot_geometry,
    .screenshot_start = screenshot_start,
};
