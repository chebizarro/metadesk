/* Which system-audio rights a stream host offers to the viewer, and when it
 * opens the native endpoint reader (plan §2.6, §2.9). Pure; main.c supplies
 * the launch mode. */
#ifndef HOST_AUDIO_OFFER_H
#define HOST_AUDIO_OFFER_H

#include "session.h"

#include <stdbool.h>
#include <stdint.h>

/* The audio core plus a native system-audio source for this platform. */
#if defined(MD_HAVE_HOST_AUDIO) && \
    (defined(__APPLE__) || defined(MD_HAVE_AUDIO_PIPEWIRE) || defined(MD_HAVE_WASAPI))
#define HOST_AUDIO_SOURCE_BUILT true
#else
#define HOST_AUDIO_SOURCE_BUILT false
#endif

typedef struct {
    bool source_built; /* HOST_AUDIO_SOURCE_BUILT */
    bool capture;      /* false under --no-capture */
    bool co_host;      /* --with-stream: MCP and the viewer stream in one process */
    bool mcp_stdio;    /* co-host over stdio, a qualified indicator (owner decision 6) */
    bool managed, attended, capture_unattended;
    bool management;   /* the management endpoint (local Stop) is running */
} HostAudioMode;

/* Live audio is attended sensitive capture: it needs stdio, or a running
 * management Stop that a Manager, a local approver or an explicit unattended
 * opt-in watches. A bare management endpoint or HTTP alone does not qualify. */
static inline bool host_audio_live_indicator(const HostAudioMode *m) {
    return m->mcp_stdio || (m->management && (m->managed || m->attended || m->capture_unattended));
}

/* Initial viewer offer, set before any transport opens. Recording is MCP-only.
 * Live audio is withheld when nothing could serve it or no indicator can exist;
 * host_audio_stream_served narrows it once management and the source are known. */
static inline uint32_t host_audio_stream_offer(uint32_t enabled, const HostAudioMode *m) {
    uint32_t offered = enabled & ~(uint32_t)MD_FEATURE_AUDIO_RECORD;
    bool indicator_possible = m->mcp_stdio || m->managed || m->attended || m->capture_unattended;
    if (!m->source_built || !m->capture || !indicator_possible)
        offered &= ~(uint32_t)MD_FEATURE_AUDIO_LIVE;
    return offered;
}

/* Whether to open the Linux/Windows endpoint reader after management starts.
 * Co-host MCP recording keeps the MCP-mode rule (stdio or a management Stop). */
static inline bool host_audio_native_start(uint32_t enabled, const HostAudioMode *m) {
    if (!m->source_built || !m->capture) return false;
    bool live = (enabled & MD_FEATURE_AUDIO_LIVE) && host_audio_live_indicator(m);
    bool record = m->co_host && (enabled & MD_FEATURE_AUDIO_RECORD) && (m->mcp_stdio || m->management);
    return live || record;
}

/* Final viewer offer: live audio only with an indicator and an armed source. */
static inline uint32_t host_audio_stream_served(uint32_t offered, const HostAudioMode *m, bool source_armed) {
    if (!source_armed || !host_audio_live_indicator(m)) offered &= ~(uint32_t)MD_FEATURE_AUDIO_LIVE;
    return offered;
}

#endif
