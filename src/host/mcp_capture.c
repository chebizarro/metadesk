#include "mcp_capture.h"
#include "md_time.h"
#include "session.h"

#include <stdio.h>

#define MCP_CAPTURE_FPS 5u
#define MCP_CAPTURE_INTERVAL_MS (1000u / MCP_CAPTURE_FPS)
#define MCP_CAPTURE_FIRST_FRAME_MS 5000u

static void notify_source_lost(HostMcpCapture *capture) {
    pthread_mutex_lock(&capture->mu);
    if (!capture->stopping && capture->on_source_lost)
        capture->on_source_lost(capture->loss_data);
    pthread_mutex_unlock(&capture->mu);
}

static void *capture_pump(void *userdata) {
    HostMcpCapture *capture = userdata;
    bool failed = false;
    pthread_mutex_lock(&capture->mu);
    while (!capture->stopping) {
        pthread_mutex_unlock(&capture->mu);
        uint64_t next = md_monotonic_ns() + MCP_CAPTURE_INTERVAL_MS * 1000000ULL;
        HostCaptureFrame frame;
        /* This worker also completes pending crops before releasing native pixels. */
        int rc = host_capture_owner_acquire(capture->owner, MCP_CAPTURE_INTERVAL_MS, &frame);
        if (rc != 0 && rc != MD_CAPTURE_IDLE) {
            failed = true;
            fprintf(stderr, "host[mcp]: capture stopped (%d); restart locally to rearm\n", rc);
            /* acquire() has already fenced the cache. Retire MCP results
             * before backend stop, which can wait for platform teardown. */
            goto stop;
        }
        /* Damage-idle keeps the last healthy frame. Pace even backends that
         * return immediately, and let shutdown wake the pacing wait. */
        pthread_mutex_lock(&capture->mu);
        while (!capture->stopping) {
            rc = md_cond_timedwait_until(&capture->wake, &capture->mu, next);
            if (rc == ETIMEDOUT) break;
            if (rc != 0) {
                pthread_mutex_unlock(&capture->mu);
                host_capture_owner_fence(capture->owner);
                failed = true;
                goto stop;
            }
        }
    }
    pthread_mutex_unlock(&capture->mu);
stop:
    if (failed) {
        notify_source_lost(capture);
        if (capture->failed) capture->failed(capture->failed_data);
    }
    host_capture_owner_stop(capture->owner);
    return NULL;
}

int host_mcp_capture_arm(HostMcpCapture *capture, HostCaptureOwner **owned, bool capture_allowed,
                         uint32_t features, const MdCaptureConfig *config) {
    bool requested = features & MD_FEATURE_SCREENSHOT;
#ifdef __APPLE__
    requested |= config->sck_audio != NULL;
#endif
    if (!capture_allowed || !requested) return 0;

    MdCaptureConfig cfg = *config;
    cfg.target_fps = MCP_CAPTURE_FPS;
    /* The selected source is pinned while armed (owner decision 10).
     * Neither this pump nor MCP dispatch has a source-switch/rearm path. */
    HostCaptureOwner *owner = host_capture_owner_create_bounded(&cfg);
    HostCaptureFrame first;
    int rc = host_capture_owner_arm(owner, MCP_CAPTURE_FIRST_FRAME_MS, &first);
    if (rc != 0) goto fail_owner;

    rc = MD_CAPTURE_ERROR;
    if (pthread_mutex_init(&capture->mu, NULL) != 0) goto fail_owner;
    if (md_cond_init_monotonic(&capture->wake) != 0) goto fail_mutex;
    capture->owner = owner;
    if (pthread_create(&capture->thread, NULL, capture_pump, capture) == 0) {
        *owned = owner;
        return 0;
    }
    capture->owner = NULL;
    pthread_cond_destroy(&capture->wake);
fail_mutex:
    pthread_mutex_destroy(&capture->mu);
fail_owner:
    host_capture_owner_destroy(owner);
    return rc;
}

void host_mcp_capture_watch_loss(HostMcpCapture *capture, void (*callback)(void *), void *data) {
    if (!capture->owner) return;
    pthread_mutex_lock(&capture->mu);
    capture->on_source_lost = callback;
    capture->loss_data = data;
    pthread_mutex_unlock(&capture->mu);
}

void host_mcp_capture_request_stop(HostMcpCapture *capture) {
    pthread_mutex_lock(&capture->mu);
    capture->stopping = true;
    pthread_cond_signal(&capture->wake);
    pthread_mutex_unlock(&capture->mu);
}

void host_mcp_capture_stop(HostMcpCapture *capture) {
    if (!capture->owner) return;
    host_mcp_capture_request_stop(capture);
    pthread_join(capture->thread, NULL);
    pthread_cond_destroy(&capture->wake);
    pthread_mutex_destroy(&capture->mu);
    capture->owner = NULL;
}
