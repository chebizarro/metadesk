/*
 * metadesk-host — main entry point.
 * Capture → encode → stream pipeline over TCP.
 *
 * Phase 1 flow:
 *   1. Start TCP server on port 7700
 *   2. Wait for client connection
 *   3. Initialize PipeWire capture and NVENC encoder
 *   4. For each captured frame:
 *      a. Encode to H.264 via FFmpeg
 *      b. Send encoded packet over TCP with MdPacketHeader framing
 *   5. Handle ping/pong keepalive
 *   6. Clean shutdown on SIGINT/SIGTERM
 */
#include "md_host_version.h"
#include "perf.h"
#include "host_services.h"
#include "host_files.h"
#include "file_mcp.h"
#include "mcp_tools.h"
#ifdef MD_HAVE_HOST_AUDIO
#include "host_audio.h"
#include "host_audio_offer.h"
#include "audio_clip.h"
#include "audio_resampler.h"
#include "mcp_audio.h"
#ifdef MD_HAVE_AUDIO_PIPEWIRE
#include "audio_pipewire.h"
#endif
#ifdef MD_HAVE_WASAPI
#include "audio_wasapi.h"
#endif
#endif
#include "instance_lock.h"
#ifdef MD_HAVE_PORTAL_INPUT
#include "portal_session.h"
#endif
#include "encode.h"
#include "a11y.h"
#include "desktop_access.h"
#include "input.h"
#include "input_event.h"
#include "session.h"
#include "capability_policy.h"
#include "packet.h"
#include "stream.h"
#include "send_queue.h"
#include "agent.h"
#include "fips_addr.h"
#include "fips_control.h"
#include "fips_embed.h"
#include "nostr.h"
#include "secrets.h"
#include "signer.h"
#include "mcp_bridge.h"
#include "mcp_capture.h"
#ifdef MD_HAVE_SCREENSHOT
#include "screenshot_service.h"
#include "host_computer.h"
#include "local_computer.h"
#endif
#include "mcp_http.h"
#include "bitrate_ctrl.h"
#include "session_log.h"
#include "log.h"
#include "host_mcp.h"
#ifdef HAVE_HOST_PTY
#include "host_pty.h"
#ifdef HAVE_PTY_POSIX
#include "pty_launcher_posix.h"
#endif
#endif
#include "capture_sync.h"
#include "md_time.h"
#include "windows_ca.h"
#include "host_access.h"
#include "management_ipc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <go.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>

#include "lifecycle.h"
#ifdef __APPLE__
#include "macos_permissions.h"
#include <CoreFoundation/CoreFoundation.h>
#include <sys/resource.h>
#endif
#define MD_LOG_TAG "host"
static atomic_bool g_running = true;
static bool host_running(void) {
    return atomic_load(&g_running) && !md_host_lifecycle_stopping();
}

/* ── State shared between capture callback and main loop ─────── */

typedef struct {
    char peer[65];
    MdSessionRequest request;
} HostBusyReply;

enum { HOST_CONTROL_PACKETS = 32, HOST_VIDEO_PACKETS = 3, HOST_VIDEO_FRAGMENT_PACKETS = 64 };

typedef MdSendPacket HostSendPacket;
typedef MdSendQueue HostSendQueue;

enum { HOST_VIDEO_POOL_CLASSES = 7, HOST_VIDEO_POOL_SLOTS = HOST_VIDEO_PACKETS + 2 };

typedef struct {
    _Atomic(uint8_t *) video_spare[HOST_VIDEO_POOL_CLASSES][HOST_VIDEO_POOL_SLOTS];
    HostSendPacket control_slots[HOST_CONTROL_PACKETS], video_slots[HOST_VIDEO_FRAGMENT_PACKETS];
    uint8_t close_type;      /* packet whose enqueue set close_pending */
    bool close_queue_full;
    HostSendPacket feature_slots[MD_FEATURE_QUEUE_SLOTS];
    HostSendQueue control, video, feature;
    MdFeatureFileBucket files; /* upload credit, client_mu */
    MdStream *stream; /* writer may own a terminal-only stream, not published to producers */
    pthread_cond_t ready;
    pthread_t thread;
    bool started, awaiting_idr, close_pending, waiting;
    bool video_fragment_active, video_fragment_key, video_extended;
    uint32_t video_bitrate, video_pending_bytes;
    size_t video_idr_allowance;
    uint64_t recovery_after_ns, video_pressure_until_ns;
} HostWriter;

typedef struct {
    atomic_uint refs, features, caps;
} HostFileBinding;

typedef struct {
    const char *peer;
    const char *control_socket;
    uint32_t timeout_ms;
    bool embedded_unavailable;
} HostRoute;

typedef struct {
    HostRoute     route;
    char          tls_cert_sha256[65]; /* listener cert, bound into each acceptance DM */
    /* Embedded FIPS node this host listens on, named in each acceptance DM;
     * "" when streams arrive some other way (TUN daemon, direct TCP). */
    char          fips_node[MD_SESSION_FIPS_NODE_MAX];
    MdFipsEmbed  *fips_embed;  /* that node, or NULL; outlives every use here */
    MdStream     *client;
    pthread_mutex_t client_mu;  /* publication, queues and capture/control state */
    MdDesktopAccess desktop_access;
    pthread_mutex_t desktop_access_mu; /* never acquired under client_mu or access->mu */
    pthread_mutex_t input_mu;   /* serialize native actions with input retargeting */
    HostWriter    writer;       /* owned/joined by the serve loop */
#ifdef MD_HAVE_SCREENSHOT
    HostScreenshotService *screenshot_service;
    struct {
        pthread_t thread;
        bool started;
        atomic_bool done, cancelled;
        MdFeatureOperation *op; /* client_mu */
        uint64_t work_deadline, stall_deadline;
        uint64_t generation, sent; /* client_mu: writer's DATA fence */
        HostScreenshot image;
        MdMcpCode code;
    } screenshot;
#endif
    MdFeatureOperations feature_ops; /* client_mu */
    HostFileBinding *file_binding;
    struct {
        uint64_t watch, upload, revision, used_indices, upload_bytes;
        size_t read_done, upload_count;
        bool seen, pinning, committing, watch_pending, upload_start, resample;
        MdClipboardFiles pending;
        char offer[33], upload_offer[33];
        const char *notice;
    } clipboard_files;
    struct {
        uint64_t id;
        char handle[33];
        size_t read_request, index, write_pending_len;
        uint8_t *write_pending;
        bool clipboard;
    } file_ops[MD_FEATURE_ACTIVE_MAX];
#ifdef MD_HAVE_HOST_AUDIO
    struct {
        MdFeatureOperation *op;
        HostOperationOwner owner;
        uint64_t id, generation, sent, deadline;
        uint32_t epoch;
    } audio_live;
#endif
    uint64_t next_feature_activity;
    HostServices *services;
    MdAgent      *agent;
    MdInput      *input;        /* raw human input injection (MD_PKT_INPUT) */
#ifdef MD_HAVE_PORTAL_INPUT
    MdPortalSession *portal_session; /* borrowed from input, which outlives the encoder */
#endif
    MdNostr      *nostr;
    HostMcpAcl   *mcp_acl; /* fixed before creating the stream Nostr bridge */
    MdSession    *session;
    bool input_edges;            /* negotiated per session, host thread only */
    bool audio_credit_window;    /* viewer advertised extended audio credit */
    bool file_credit_window;     /* viewer advertised full-window upload support */
    atomic_bool input_release_failed;
    MdHostAccess *access;
    bool attended;
    bool source_pinned;
    uint32_t supported_caps;
    uint32_t approved_caps, approved_features;
    MdHostGrantSource grant_source;
    /* Candidate/connection owner joins this watcher before stream destruction. */
    pthread_t policy_thread;
    MdStream *policy_stream;
    bool policy_wait_done;
    uint32_t      frame_seq;
    uint32_t      pkt_seq;
    uint32_t      video_seq_end; /* exclusive end of video committed to the wire */
    uint32_t      output_geometry_floor; /* reject delayed encoder output from old source */
    int64_t       total_encode_us;
    uint32_t      frames_encoded;
    uint32_t      frames_sent;
    /* Encoder + input bounds follow the capture; the capture thread owns
     * the encoder, other threads go through its request calls. */
    HostCaptureSync sync;
    MdClipboard *clipboard; /* stream thread only, destroyed on disconnect */
    uint8_t clipboard_policy; /* local directions; grant still required */
    MdCaptureOutputs outputs;         /* client_mu */
    char desired_output[32], startup_output[32];
    bool output_pending;
    uint32_t control_epoch;
    uint64_t output_revision;
    pthread_cond_t capture_control_cv;
    MdQuality quality_policy, quality; /* client_mu; policy immutable */
    uint32_t applied_quality_epoch; /* capture thread only */
    uint64_t quality_revision, applied_quality_revision;
    uint32_t native_width, native_height; /* client_mu, current capture size */
    MdQuality applied_quality;         /* capture thread only */
    bool quality_error;               /* client_mu; reject this admission, keep host alive */
    bool quality_pending;             /* client_mu; admission waits for codec */
    bool quality_state_pending;       /* client_mu */
    uint8_t *quality_pixels;           /* capture thread only */
    size_t quality_capacity;
    bool capture_screenshot_enabled;
#ifdef __APPLE__
    bool capture_native_nv12;
#endif
    uint64_t quality_frame_slot_ns;


    /* Session log for agent monitoring (M2.4) */
    MdSessionLog *session_log;

    /* Nostr session negotiation */
    char          expected_client_pk[128]; /* optional required client pubkey hex */
    char          pending_client_pk[128]; /* pubkey of requesting client */
    MdSessionRequest pending_req;         /* parsed session request      */
    int64_t       startup_until;          /* only set by a signed, acknowledged interim */
    uint32_t      startup_budget_ms;
    const char   *accept_refusal;
    int           session_requested;      /* host thread only */
    /* Admission reply mail slot, including in-flight work; guarded by
     * g_host_request_mu. Never wait for it from ingress. */
    HostBusyReply busy_reply;
    pthread_t busy_thread;
    bool busy_started, busy_stopping;
    uint64_t admission_drops, admission_report_ns;
    bool          capture_required;
    bool          capture_ready;
    atomic_bool   capture_failed; /* capture worker -> admission/stream loop */
    atomic_bool   capture_stopping;
    atomic_bool   initial_frame_requested;
    GoChannel      *session_req_ch;       /* signaled on session request */
} HostCtx;

/* ── Bound connection writer and its producers ───────────────── */

static void host_request_initial_frame(HostCtx *ctx);
static void host_release_input(HostCtx *ctx);
#ifdef MD_HAVE_SCREENSHOT
static void host_screenshot_drain(HostCtx *ctx);
#endif

static bool host_policy_permit(HostCtx *ctx, uint32_t required) {
    return host_running() && (!ctx->access ||
        md_host_access_permit(ctx->access, ctx->pending_req.request_id, required));
}

static bool host_send_permitted(HostCtx *ctx, uint32_t required_caps, uint32_t epoch) {
    return ctx->control_epoch == epoch && md_stream_has_capability(ctx->client, required_caps) &&
        host_policy_permit(ctx, required_caps);
}

/* A dropped reference cannot be repaired by ordinary intra refresh: the
 * receiver still needs an independently decodable recovery point. Retry
 * only when the previous fragment train has drained, at most once/second. */
static void host_request_video_recovery(HostCtx *ctx) {
    HostWriter *w = &ctx->writer;
    if (!w->started || !ctx->client || w->video_fragment_active || w->video.count) return;
    uint64_t now = md_monotonic_ns();
    if (now < w->recovery_after_ns) return;
    w->recovery_after_ns = now + UINT64_C(1000000000);
    host_request_initial_frame(ctx);
}

/* client_mu held. Leave room for audio and framing when the negotiated
 * ceiling is already a narrow link budget. Encoder and pacer use the same
 * video ceiling, so this is not a faster burst or a second rate limiter. */
static uint32_t host_video_ceiling(const HostCtx *ctx) {
    uint32_t rate = ctx->quality.bitrate ? ctx->quality.bitrate : MD_ENCODER_DEFAULT_BITRATE;
#ifdef MD_HAVE_HOST_AUDIO
    if (ctx->session->video_chunks && rate <= 2000000 && ctx->audio_live.op) {
        /* Audio, TLS records and per-frame clock packets have a fixed
         * cost independent of the video rate. At 500 kb/s, small video
         * fragments also carry proportionally more framing. */
        uint32_t reserve = rate <= 500000 ? 180000 : 160000;
        if (rate / 10u > reserve) reserve = rate / 10u;
        rate = rate > reserve ? rate - reserve : 0;
    }
#endif
    return rate < MD_ENCODER_MIN_BITRATE ? MD_ENCODER_MIN_BITRATE : rate;
}

static uint32_t host_video_rate(const HostCtx *ctx) {
    uint32_t rate = host_video_ceiling(ctx);
    uint32_t target = ctx->writer.video_bitrate;
    return target && target < rate ? target : rate;
}

static uint32_t host_update_video_rate(HostCtx *ctx, MdBitrateCtrl *ctrl,
                                       uint32_t rtt_ms, uint32_t now_ms) {
    pthread_mutex_lock(&ctx->client_mu);
    uint32_t rate = md_bitrate_ctrl_set_max(ctrl, host_video_ceiling(ctx));
    uint64_t bytes = ctx->writer.video.bytes + ctx->writer.video_pending_bytes;
    uint32_t target = md_bitrate_ctrl_update_route(ctrl, rtt_ms,
        rate ? (uint32_t)(bytes * 8000 / rate) : 0, now_ms);
    ctx->writer.video_bitrate = target;
    if (ctx->writer.awaiting_idr) host_request_video_recovery(ctx);
    pthread_mutex_unlock(&ctx->client_mu);
    return target;
}

/* 4 KiB through 256 KiB; larger or excess buffers are not retained. */
static unsigned host_video_size_class(size_t len) {
    unsigned cls = 0;
    while (cls < HOST_VIDEO_POOL_CLASSES && len > (4096u << cls)) ++cls;
    return cls;
}

static uint8_t *host_video_payload_get(HostWriter *w, size_t len) {
    if (!len) return NULL;
    if (md_perf_enabled) md_perf_record(MD_PERF_video_payload_acquire, 0);
    unsigned cls = host_video_size_class(len);
    if (cls < HOST_VIDEO_POOL_CLASSES) {
        for (unsigned i = 0; i < HOST_VIDEO_POOL_SLOTS; ++i) {
            if (!atomic_load_explicit(&w->video_spare[cls][i], memory_order_relaxed)) continue;
            uint8_t *data = atomic_exchange_explicit(&w->video_spare[cls][i], NULL, memory_order_acquire);
            if (data) return data;
        }
        len = 4096u << cls;
    }
    if (md_perf_enabled) md_perf_record(MD_PERF_video_payload_alloc, 0);
    return malloc(len);
}

/* client_mu serializes returns and the final drain. The producer can take
 * a spare and copy outside that mutex; ownership transfers by exchange. */
static void host_video_payload_put(HostWriter *w, uint8_t *data, size_t len) {
    if (!data) return;
    unsigned cls = host_video_size_class(len);
    if (w->started && cls < HOST_VIDEO_POOL_CLASSES) {
        for (unsigned i = 0; i < HOST_VIDEO_POOL_SLOTS; ++i) {
            if (atomic_load_explicit(&w->video_spare[cls][i], memory_order_relaxed)) continue;
            atomic_store_explicit(&w->video_spare[cls][i], data, memory_order_release);
            return;
        }
    }
    free(data);
}

static void host_clear_video_queue(HostWriter *w) {
    while (w->video.count) {
        HostSendPacket pkt = md_send_queue_pop(&w->video);
        host_video_payload_put(w, pkt.data, pkt.len);
    }
    w->video_idr_allowance = 0;
}

/* client_mu held. Only this short enqueue/permit path borrows the stream
 * from a producer. The writer and serve loop own the actual I/O. */
static void host_enqueue_packet(HostCtx *ctx, uint8_t type, uint32_t required_caps,
                         const void *data, size_t len, uint64_t tag, uint64_t capture_ns, bool key, uint8_t **video_data) {
    HostWriter *w = &ctx->writer;
    bool video = type == MD_PKT_VIDEO_FRAME;
    uint32_t epoch = video ? (uint32_t)(tag >> 32) : ctx->control_epoch;
    if (type == MD_PKT_FEATURE || !w->started || w->close_pending || !host_send_permitted(ctx, required_caps, epoch)) return;
    if (video && ctx->output_geometry_floor &&
        (int32_t)((uint32_t)tag - ctx->output_geometry_floor) < 0) return;
    if (len > MD_STREAM_MAX_PAYLOAD || (len && !data)) goto fail;
    HostSendQueue *q = video ? &w->video : &w->control;
    if (video && w->awaiting_idr && !key) {
        host_request_video_recovery(ctx);
        return;
    }
    unsigned slots = q->capacity;
    size_t budget = MD_STREAM_MAX_PAYLOAD;
    if (video) {
        if (!w->video_fragment_active && !q->count)
            w->video_idr_allowance = 0;
        if (!w->video_fragment_active && q->count < HOST_VIDEO_PACKETS && !w->video_idr_allowance)
            w->video_extended = false;
        if (w->video_extended) {
            /* Allow one IDR's drain time plus 250–400 ms of margin for
             * its dependent frames, with hard byte and slot limits. Keep
             * the allowance until the chain drains: shrinking it with
             * the IDR's remaining bytes would evict the accrued prefix. */
            uint32_t rate = host_video_rate(ctx);
            size_t burst = w->video_idr_allowance + rate / (rate <= 2000000 ? 32u : 20u);
            if (burst < budget) budget = burst;
        } else if (slots > HOST_VIDEO_PACKETS) slots = HOST_VIDEO_PACKETS;
    }
    if (q->count >= slots || ((!key || q->count) && (q->bytes > budget || len > budget - q->bytes))) {
        if (!video) goto fail;
        w->awaiting_idr = true;
        if (!key && (w->video_fragment_key || w->video_idr_allowance)) {
            /* The queued prefix still depends on this IDR and is usable.
             * Reject the suffix, not the already-admitted reference chain. */
            return;
        }
        host_clear_video_queue(w);
        if (!key) {
            host_request_video_recovery(ctx);
            return;
        }
    }
    bool wake = !video || (!q->count && !w->video_fragment_active);
    uint8_t *owned = video_data ? *video_data :
        video ? host_video_payload_get(w, len) : (len ? malloc(len) : NULL);
    if (len && !owned) goto fail;
    if (video_data) *video_data = NULL;
    else if (len) memcpy(owned, data, len);
    q->slots[(q->head + q->count) % q->capacity] = (HostSendPacket){
        .data = owned, .len = len, .type = type, .required_caps = required_caps,
        .epoch = epoch, .geometry = (uint32_t)tag, .capture_ns = capture_ns, .video_key = video && key,
        .perf_enqueued_ns = type == MD_PKT_VIDEO_FRAME ? MD_PERF_START() : 0,
    };
    q->count++;
    q->bytes += len;
    if (video) w->awaiting_idr = false;
    if (wake && w->waiting) pthread_cond_signal(&w->ready);
    return;
fail:
    /* The writer owns the stream until joined. Wake it to close outside client_mu. */
    w->close_pending = true;
    w->close_type = type;
    w->close_queue_full = len <= MD_STREAM_MAX_PAYLOAD && !(len && !data);
    pthread_cond_signal(&w->ready);
}

static void host_enqueue(HostCtx *ctx, uint8_t type, uint32_t required_caps,
                         const void *data, size_t len, uint64_t tag, uint64_t capture_ns, bool key) {
    host_enqueue_packet(ctx, type, required_caps, data, len, tag, capture_ns, key, NULL);
}

static void host_enqueue_control(HostCtx *ctx, uint8_t type, uint32_t caps,
                                 const void *data, size_t len) {
    host_enqueue(ctx, type, caps, data, len, 0, 0, false);
}

static MdHostGrantUpdate host_grant_update(HostCtx *ctx) {
    return ctx->access ? md_host_access_grant_update(ctx->access, ctx->pending_req.request_id) :
        (MdHostGrantUpdate){.grants = {.granted = ctx->session->capabilities,
            .features = ctx->session->features}};
}

#ifdef HAVE_HOST_PTY
static bool host_pty_send(void *, const MdFeatureFrame *, MdFeatureSendClass, bool);

/* NULL without host services, which the host_pty_stream_* calls accept. */
static HostPty *host_ctx_pty(const HostCtx *ctx) {
    return ctx->services ? ctx->services->pty.instance : NULL;
}

static void host_pty_changed(void *data) {
    HostCtx *ctx = data;
    pthread_mutex_lock(&ctx->client_mu);
    if (ctx->writer.started) pthread_cond_signal(&ctx->writer.ready);
    pthread_mutex_unlock(&ctx->client_mu);
}

/* client_mu held; retire stream IDs as well as terminating their processes. */
static void host_pty_revoke_binding(HostCtx *ctx) {
    host_pty_stream_revoke(host_ctx_pty(ctx), ctx->control_epoch);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ctx->feature_ops.active[i];
        if (op->id && op->feature == MD_WIRE_SHELL) {
            md_feature_queue_cancel(&ctx->writer.feature, op->id);
            md_feature_queue_release(&ctx->writer.feature, op->id);
            md_feature_retire(op);
        }
    }
}
#endif

static bool host_bulk_feature(MdWireFeature feature) {
    return feature == MD_WIRE_FILES_READ || feature == MD_WIRE_SCREENSHOT || feature == MD_WIRE_SHELL;
}

/* Idle credit for fragment-stream video pacing: about one frame at 60 fps. */
#define HOST_VIDEO_PACE_BURST_NS UINT64_C(20000000)
#define HOST_VIDEO_PRESSURE_HOLD_NS UINT64_C(1000000000)

/* client_mu held. The encoder target is a congestion fallback, not a
 * capacity measurement. Credit also sees queues beyond the local socket. */
static bool host_video_needs_pacing(HostCtx *ctx, MdStream *client, uint64_t now_ns) {
    uint32_t delay_ms;
    bool sampled = md_stream_rtt_queue_ms(client, &delay_ms);
    /* A narrow negotiated ceiling is our only path budget before a probe
     * returns, including the initial IDR sent before audio START arrives. */
    bool pressure = delay_ms >= 10 || (!sampled && host_video_rate(ctx) <= 2000000);
#ifdef MD_HAVE_HOST_AUDIO
    if (ctx->audio_live.op) {
        const MdFeatureFlow *flow = &ctx->audio_live.op->flow[MD_FEATURE_HOST];
        if (host_video_rate(ctx) <= 2000000) {
            /* An IDR train that costs more than the legacy audio window
             * can exhaust credit before its first ACK reports pressure. */
            const HostSendQueue *q = &ctx->writer.video;
            const HostSendPacket *head = q->count ? &q->slots[q->head] : NULL;
            size_t window_bytes = host_video_rate(ctx) / 50u;
            if (ctx->writer.video_idr_allowance > window_bytes ||
                (head && head->video_key && head->len > window_bytes)) pressure = true;
        }
        if (flow->cap > flow->consumed && ctx->audio_live.sent > flow->consumed) {
            uint64_t half = (flow->cap - flow->consumed + 1) / 2;
            /* A negotiated large credit window prevents drops during
             * outages, but is not a latency budget. React when a second
             * 20 ms block has gone out without an acknowledgement. */
            if (ctx->audio_live.sent - flow->consumed >= (half < 2 ? half : 2)) pressure = true;
        }
    }
#endif
    if (pressure) ctx->writer.video_pressure_until_ns = now_ns + HOST_VIDEO_PRESSURE_HOLD_NS;
    return now_ns < ctx->writer.video_pressure_until_ns;
}

/* Bound forced download turns even when video never leaves an idle turn.
 * Wide routes can use idle turns to fill the peer's credit window. */
#define HOST_DOWNLOAD_FLOOR_MAX (512u * 1024u)

static bool host_download_narrow(const HostCtx *ctx) {
#ifdef MD_HAVE_HOST_AUDIO
    /* The shared-socket restriction protects live audio from competing
     * with paced video and file data. A video setting alone is not A/V. */
    return ctx->session->video_chunks && ctx->audio_live.op &&
        (host_grant_update(ctx).grants.granted & MD_CAP_VIDEO) && host_video_rate(ctx) <= 2000000;
#else
    (void)ctx;
    return false;
#endif
}

static size_t host_download_chunk_limit(const HostCtx *ctx) {
    /* A file packet cannot be interrupted by audio once writing starts. */
    return host_download_narrow(ctx) ? 1024 : MD_FEATURE_DATA_MAX;
}

static uint32_t host_download_floor(const HostCtx *ctx) {
    /* Reserve most of the estimated path for media. Use a smaller share
     * at narrow rates, where audio is a larger fraction of the link. */
    uint32_t bytes_per_s = host_video_rate(ctx) / (host_download_narrow(ctx) ? 80u : 32u);
    if (bytes_per_s < 4u * 1024u) return 4u * 1024u;
    return bytes_per_s < HOST_DOWNLOAD_FLOOR_MAX ? bytes_per_s : HOST_DOWNLOAD_FLOOR_MAX;
}

/* The forced file floor is a second sender on the same narrow budget.
 * Engage pacing before the first file turn, not after it queues audio. */
static bool host_narrow_download_active(const HostCtx *ctx, uint32_t grants) {
    if (!(grants & MD_FEATURE_FILES_READ) || !host_download_narrow(ctx)) return false;
    const HostSendQueue *q = &ctx->writer.feature;
    for (unsigned i = 0; i < q->count; ++i) {
        const HostSendPacket *pkt = &q->slots[(q->head + i) % q->capacity];
        if (pkt->type == MD_PKT_FEATURE && md_feature_is_file_data(&pkt->feature)) return true;
    }
    return false;
}

static void *host_write_packets(void *arg) {
    HostCtx *ctx = arg;
    HostWriter *w = &ctx->writer;
    pthread_mutex_lock(&ctx->client_mu);
    MdStream *client = w->stream;
    uint64_t sent_revision = 0;
    uint8_t sent_availability[MD_FEATURE_AVAILABILITY_V1_SIZE] = {1};
    HostSendPacket pending_video = {0};
    uint32_t video_offset = 0;
    uint64_t next_video_ns = 0, video_send_started = 0;
    uint64_t next_file_ns = md_monotonic_ns();
    const bool chunks = ctx->session->video_chunks;
    uint32_t pace_rate = 0, pace_ms = 0, pace_budget = 0;
    uint32_t socket_rate = 0, socket_rtt = 0, socket_chunk = 0;
    bool socket_bulk = false;
    while (w->started && !w->close_pending && host_running() && md_stream_is_connected(client)) {
        MdHostGrantUpdate update = host_grant_update(ctx);
#ifdef HAVE_HOST_PTY
        if (!(update.grants.features & MD_FEATURE_SHELL)) host_pty_revoke_binding(ctx);
#endif
        if (!update.grants.granted || update.grants.revision != sent_revision) {
            uint32_t seq = ctx->pkt_seq++;
            pthread_mutex_unlock(&ctx->client_mu);
            if (!(update.grants.granted & MD_CAP_INPUT)) host_release_input(ctx);
            char *json = update.send_end ? md_session_end_json(ctx->session->session_id) :
                md_session_grants_json(ctx->session->session_id, update.grants);
            int rc = json ? md_stream_send_until(client, MD_PKT_SESSION_STATE, seq,
                (const uint8_t *)json, (uint32_t)strlen(json),
                (uint64_t)md_now_ms() + MD_STREAM_WRITE_STALL_MS) : -1;
            free(json);
            if (rc || update.send_end) {
                if (update.send_end) md_stream_close_because(client, "host ended the session (access revoked)");
                else md_stream_close(client);
                goto done_unlocked;
            }
            sent_revision = update.grants.revision;
            pthread_mutex_lock(&ctx->client_mu);
            continue;
        }
        uint8_t availability[MD_FEATURE_AVAILABILITY_V1_SIZE];
        host_services_availability(ctx->services, update.grants.features, availability);
        if (memcmp(availability, sent_availability, sizeof(availability))) {
            uint32_t seq = ctx->pkt_seq++;
            pthread_mutex_unlock(&ctx->client_mu);
            if (md_stream_send_until(client, MD_PKT_FEATURE_AVAILABILITY, seq, availability,
                sizeof(availability), (uint64_t)md_now_ms() + MD_STREAM_WRITE_STALL_MS)) {
                md_stream_close(client);
                goto done_unlocked;
            }
            memcpy(sent_availability, availability, sizeof(availability));
            pthread_mutex_lock(&ctx->client_mu);
            continue;
        }
        if (video_offset && (!host_send_permitted(ctx, pending_video.required_caps, pending_video.epoch) ||
            (ctx->output_geometry_floor &&
             (int32_t)(pending_video.geometry - ctx->output_geometry_floor) < 0))) {
            uint32_t seq = ctx->pkt_seq++;
            host_video_payload_put(w, pending_video.data, pending_video.len);
            pending_video = (HostSendPacket){0};
            video_offset = 0;
            w->video_fragment_active = w->video_fragment_key = false;
            w->video_pending_bytes = 0;
            w->video_idr_allowance = 0;
            if (w->awaiting_idr) host_request_video_recovery(ctx);
            pthread_mutex_unlock(&ctx->client_mu);
            if (md_stream_send_video_chunk(client, seq, NULL, 0, 0, 0))
                goto done_unlocked;
            pthread_mutex_lock(&ctx->client_mu);
            continue;
        }
        uint64_t now_ns = md_monotonic_ns();
        bool video_queued = video_offset || w->video.count;
        bool narrow_download = chunks && host_narrow_download_active(ctx, update.grants.features);
        bool paced = chunks && (host_video_needs_pacing(ctx, client, now_ns) || narrow_download);
        if (!paced) next_video_ns = 0;
        bool video_ready = video_queued && now_ns >= next_video_ns;
        HostSendPacket pkt;
        uint64_t ready_ns = 0;
        if (w->control.count) pkt = md_send_queue_pop(&w->control);
        else {
            if (w->feature.count)
                md_feature_queue_prune(&w->feature, update.grants.features, ctx->control_epoch);
#ifdef HAVE_HOST_PTY
            if (update.grants.features & MD_FEATURE_SHELL)
                host_pty_stream_pump(host_ctx_pty(ctx), ctx->control_epoch, &ctx->feature_ops, host_pty_send, ctx);
#endif
            bool narrow_file = host_download_narrow(ctx);
            uint64_t file_due_ns = next_file_ns;
            /* A recovery keyframe already occupies the narrow path for
             * several audio credit periods. Defer, but bound the wait. */
            if (narrow_file && w->video_fragment_key) file_due_ns += UINT64_C(500000000);
            if (!w->feature.count || !md_feature_queue_take_scavenger(&w->feature, video_ready,
                    md_stream_file_room, client, file_due_ns, narrow_file, now_ns, &pkt, &ready_ns)) {
                if (video_ready) {
                    if (video_offset) pkt = pending_video;
                    else {
                        pkt = md_send_queue_pop(&w->video);
                        MD_PERF_END(video_queue, pkt.perf_enqueued_ns);
                    }
                } else {
                    if (video_queued && (!ready_ns || next_video_ns < ready_ns)) ready_ns = next_video_ns;
                    w->waiting = true;
                    if (ready_ns) md_cond_timedwait_until(&w->ready, &ctx->client_mu, ready_ns);
                    else pthread_cond_wait(&w->ready, &ctx->client_mu);
                    w->waiting = false;
                    continue;
                }
            }
        }
        uint32_t feature = pkt.type == MD_PKT_FEATURE ? md_feature_grant(pkt.feature.feature) : 0;
        if (!host_send_permitted(ctx, pkt.required_caps, pkt.epoch) ||
            (feature && (!(host_grant_update(ctx).grants.features & feature) ||
             (!pkt.terminal && ctx->services && (atomic_load(&ctx->services->disarmed) & feature))))) {
            if (pkt.type != MD_PKT_VIDEO_FRAME) free(pkt.data);
            else if (!video_offset) host_video_payload_put(w, pkt.data, pkt.len);
            continue;
        }
#ifdef MD_HAVE_SCREENSHOT
        if (pkt.type == MD_PKT_FEATURE && pkt.feature.feature == MD_WIRE_SCREENSHOT &&
            pkt.feature.kind == MD_FEATURE_DATA) {
            if (!ctx->screenshot.generation || ctx->screenshot.generation !=
                host_screenshot_service_generation(ctx->screenshot_service)) {
                free(pkt.data);
                continue;
            }
            ctx->screenshot.sent = pkt.feature.position + pkt.feature.body_len;
        }
#endif
#ifdef HAVE_HOST_PTY
        if (feature == MD_FEATURE_SHELL && pkt.terminal)
            host_pty_stream_terminal_dequeued(host_ctx_pty(ctx), pkt.epoch,
                                              &ctx->feature_ops, pkt.feature.operation_id);
#endif
        uint32_t fragment_offset = video_offset, fragment_bytes = 0;
        const uint32_t chunk_max = MD_VIDEO_CHUNK_MAX - MD_VIDEO_CHUNK_PREFIX;
        uint32_t video_rate = 0, video_rtt = 0, video_budget = 0, fragments = 0;
        bool more_video = false;
        if (pkt.type == MD_PKT_VIDEO_FRAME && chunks) {
            video_rate = host_video_rate(ctx);
            /* At most 24–30 ms of target bitrate per scheduling turn and
             * never more than two 8 KiB fragments. */
            video_rtt = md_stream_avg_rtt_ms(client);
            uint32_t ms = video_rtt / 2;
            if (ms < 24) ms = 24;
            if (ms > 30) ms = 30;
#ifdef MD_HAVE_HOST_AUDIO
            if (video_rate <= 2000000 && ctx->audio_live.op) {
                /* Finish a small delta in one turn instead of delaying its
                 * tail by a pacing interval. Keep long frames interruptible
                 * and leave the aggregate pacing rate unchanged. */
                ms = !pkt.video_key && pkt.len <= (uint64_t)video_rate * 25 / 8000 ? 25 : 14;
            }
#endif
            if (video_rate != pace_rate || ms != pace_ms) {
                pace_rate = video_rate;
                pace_ms = ms;
                pace_budget = (uint32_t)((uint64_t)video_rate * ms / 8000);
                if (pace_budget < 256) pace_budget = 256;
                if (pace_budget > 2 * chunk_max) pace_budget = 2 * chunk_max;
            }
            uint32_t budget = video_budget = pace_budget;
            uint32_t remaining = (uint32_t)pkt.len - video_offset;
            if (video_offset || remaining > budget || remaining > chunk_max) {
                fragment_bytes = remaining < budget ? remaining : budget;
                /* The clock stamp must immediately precede the final wire
                 * sequence for existing chunk-capable peers. */
                if (fragment_bytes == remaining && remaining > chunk_max)
                    fragment_bytes = chunk_max;
                fragments = (fragment_bytes + chunk_max - 1) / chunk_max;
                more_video = fragment_bytes < remaining;
                w->video_pending_bytes = remaining - fragment_bytes;
                if (!video_offset) {
                    video_send_started = MD_PERF_START();
                    w->video_fragment_active = w->video_extended = true;
                    w->video_fragment_key = pkt.video_key;
                    if (pkt.video_key) w->video_idr_allowance = remaining;
                }
                if (more_video) {
                    pending_video = pkt;
                    video_offset += fragment_bytes;
                } else {
                    pending_video = (HostSendPacket){0};
                    video_offset = 0;
                }
            }
        }
        uint8_t stamp[MD_FEATURE_HEADER_SIZE + 128];
        size_t stamp_len = 0;
        uint32_t stamp_seq = 0;
#ifdef MD_HAVE_HOST_AUDIO
        MdFeatureOperation *audio = ctx->audio_live.op;
        bool live = !more_video && audio && ctx->audio_live.epoch == ctx->control_epoch &&
            (host_grant_update(ctx).grants.features & MD_FEATURE_AUDIO_LIVE) &&
            host_audio_live_current(ctx->services->audio.instance,
                                    ctx->audio_live.generation, ctx->audio_live.id);
        if (pkt.type == MD_PKT_FEATURE && pkt.feature.feature == MD_WIRE_AUDIO_LIVE &&
            pkt.feature.kind == MD_FEATURE_DATA) {
            if (!live || pkt.feature.operation_id != audio->id) {
                free(pkt.data);
                continue;
            }
            ctx->audio_live.sent = pkt.feature.position + 1;
        }
        if (pkt.type == MD_PKT_VIDEO_FRAME && !more_video && live && pkt.capture_ns &&
            audio->flow[MD_FEATURE_HOST].cap) {
            char body[128];
            int n = snprintf(body, sizeof(body),
                "{\"video_clock\":{\"sequence\":%u,\"capture_ns\":\"%llu\"}}",
                ctx->pkt_seq + 1u, (unsigned long long)pkt.capture_ns);
            MdFeatureFrame state = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_STATE,
                .operation_id = audio->id, .body = (const uint8_t *)body, .body_len = (size_t)n};
            stamp_len = md_feature_encode(&state, stamp, sizeof(stamp));
            if (stamp_len) stamp_seq = ctx->pkt_seq++;
        }
#endif
        uint32_t seq = ctx->pkt_seq++;
        uint32_t final_seq = seq;
        if (fragments > 1) {
            final_seq += fragments - 1;
            ctx->pkt_seq += fragments - 1;
        }
        if (pkt.type == MD_PKT_VIDEO_FRAME) {
            w->feature.audio_sent = w->feature.reliable_sent = false;
            /* Commit geometry with the wire sequence, before a fast peer can
             * answer this frame. A later write failure ends the transport;
             * queued/dropped frames never reach this commit point. */
            if (!more_video) {
                host_capture_sync_packet_sent(&ctx->sync, pkt.geometry, final_seq);
                ctx->video_seq_end = final_seq + 1;
            }
        }
        bool file_data = pkt.type == MD_PKT_FEATURE && md_feature_is_file_data(&pkt.feature);
        bool bulk = chunks && pkt.type == MD_PKT_FEATURE && host_bulk_feature(pkt.feature.feature);
        if (file_data) {
            uint32_t floor = host_download_floor(ctx);
            next_file_ns = now_ns + (pkt.feature.body_len * UINT64_C(1000000000) + floor - 1) / floor;
            if (host_download_narrow(ctx)) bulk = false;
        }
        if (video_budget && (update.grants.features &
                             (MD_FEATURE_FILES_READ | MD_FEATURE_SCREENSHOT | MD_FEATURE_SHELL))) {
            for (unsigned i = 0; i < MD_FEATURE_ACTIVE_MAX && !bulk; ++i) {
                const MdFeatureOperation *op = &ctx->feature_ops.active[i];
                bulk = op->id && host_bulk_feature(op->feature) &&
                    (op->feature != MD_WIRE_FILES_READ || !host_download_narrow(ctx));
            }
        }
        /* At the smallest live A/V ceiling, account for actual shared wire
         * traffic instead of making video pay the encoder's fixed audio and
         * clock reserve even while a single large IDR is draining. Keep the
         * conservative encoder ceiling and any lower congestion-controller
         * target. Only video waits on this clock; audio/control still win. */
        bool wire_paced = false;
#ifdef MD_HAVE_HOST_AUDIO
        if (paced && ctx->audio_live.op && ctx->quality.bitrate && ctx->quality.bitrate <= 500000 &&
            host_video_rate(ctx) == host_video_ceiling(ctx)) wire_paced = true;
#endif
        /* The forced file deadline still guarantees turns; video absorbs
         * their cost on the shared path. */
        uint32_t pacing_rate = wire_paced ? ctx->quality.bitrate :
            file_data && narrow_download ? host_video_rate(ctx) : video_rate;
        pthread_mutex_unlock(&ctx->client_mu);
        uint32_t backlog_chunk = video_budget < chunk_max ? video_budget : chunk_max;
        if ((video_budget || bulk) && (bulk != socket_bulk ||
            (video_budget && (socket_rate != video_rate || socket_rtt != video_rtt ||
                              socket_chunk != backlog_chunk)))) {
            md_stream_budget_video_backlog(client, video_rate, video_rtt, backlog_chunk, bulk);
            if (video_budget) {
                socket_rate = video_rate;
                socket_rtt = video_rtt;
                socket_chunk = backlog_chunk;
            }
            socket_bulk = bulk;
        }
        uint64_t write_start = chunks ? md_monotonic_ns() : 0;
        int rc = 0;
        if (!fragments) {
            rc = stamp_len ? md_stream_send_stamped_video(client, stamp_seq, stamp,
                     (uint32_t)stamp_len, seq, pkt.data, (uint32_t)pkt.len) :
                 md_stream_send_progress(client, pkt.type, seq, pkt.data, (uint32_t)pkt.len);
        } else if (stamp_len) {
            rc = md_stream_send_progress(client, MD_PKT_FEATURE, stamp_seq, stamp, (uint32_t)stamp_len);
        }
        for (uint32_t sent = 0; !rc && sent < fragment_bytes;) {
            uint32_t n = fragment_bytes - sent;
            if (n > chunk_max) n = chunk_max;
            rc = md_stream_send_video_chunk(client, seq++, pkt.data, (uint32_t)pkt.len,
                                            fragment_offset + sent, n);
            sent += n;
        }
        if (!more_video && pkt.type != MD_PKT_VIDEO_FRAME) free(pkt.data);
        if (rc) {
            if (!more_video && pkt.type == MD_PKT_VIDEO_FRAME) {
                pthread_mutex_lock(&ctx->client_mu);
                host_video_payload_put(w, pkt.data, pkt.len);
                pthread_mutex_unlock(&ctx->client_mu);
            }
            md_stream_close(client);
            goto done_unlocked;
        }
        uint64_t sent_ns = chunks ? md_monotonic_ns() : 0;
        if (pacing_rate && paced) {
            /* Do not count the write's own blocking time twice. Bound idle
             * credit while pacing so video cannot pile up ahead of audio. */
            uint64_t bytes = fragment_bytes ? fragment_bytes + fragments * MD_VIDEO_CHUNK_PREFIX : pkt.len;
            if (wire_paced) {
                unsigned packets = fragments ? fragments : 1;
                bytes += (packets + (stamp_len != 0)) * MD_PACKET_HEADER_SIZE + stamp_len;
                /* TLS 1.3 record header, inner type and AEAD tag. A clock
                 * packet and its small unfragmented frame share a record. */
                if (md_stream_is_tls(client)) bytes += 22u * (packets + (stamp_len && fragments));
            }
            /* A keyframe on a measured low-RTT path can use one extra
             * 20 ms of accrued idle credit. Never raise the sustained rate
             * or the per-turn fragment budget. */
            uint64_t credit = HOST_VIDEO_PACE_BURST_NS;
            if (pkt.video_key && !fragment_offset && more_video && video_rtt && video_rtt <= 10)
                credit += HOST_VIDEO_PACE_BURST_NS;
            uint64_t floor_ns = sent_ns > credit ? sent_ns - credit : 0;
            next_video_ns = (next_video_ns > floor_ns ? next_video_ns : floor_ns) +
                bytes * UINT64_C(8000000000) / pacing_rate;
        }
        if (fragment_bytes && !more_video) MD_PERF_END(video_send, video_send_started);
        pthread_mutex_lock(&ctx->client_mu);
        if (chunks && ((file_data && narrow_download) || sent_ns - write_start >= UINT64_C(8000000)))
            w->video_pressure_until_ns = sent_ns + HOST_VIDEO_PRESSURE_HOLD_NS;
        if (pkt.type == MD_PKT_VIDEO_FRAME && !more_video) {
            host_video_payload_put(w, pkt.data, pkt.len);
            ctx->frames_sent++;
            w->video_fragment_active = w->video_fragment_key = false;
            if (w->awaiting_idr) {
                if (pkt.video_key && fragment_bytes) {
                    /* A large IDR must not immediately trigger another one.
                     * If references really were lost, keep the recovery gate
                     * and retry after the valid prefix drains and cooldown. */
                    uint64_t retry = md_monotonic_ns() + UINT64_C(150000000);
                    if (retry > w->recovery_after_ns) w->recovery_after_ns = retry;
                } else host_request_video_recovery(ctx);
            }
        }
    }
    bool close_pending = w->close_pending;
    uint8_t close_type = w->close_type;
    bool queue_full = w->close_queue_full;
    pthread_mutex_unlock(&ctx->client_mu);
    if (close_pending)
        md_stream_close_because(client, "host could not queue packet type 0x%02x (%s)", close_type,
                                queue_full ? "control queue full: the viewer is not reading" :
                                "invalid packet or out of memory");
done_unlocked:
    if (pending_video.data) {
        pthread_mutex_lock(&ctx->client_mu);
        host_video_payload_put(w, pending_video.data, pending_video.len);
        pthread_mutex_unlock(&ctx->client_mu);
    }
    return NULL;
}

static void host_shed_write_backlog(void *data) {
    HostCtx *ctx = data;
    pthread_mutex_lock(&ctx->client_mu);
    HostWriter *w = &ctx->writer;
    if (w->started && w->video.count && !w->video_fragment_key && !w->video_idr_allowance) {
        host_clear_video_queue(w);
        w->awaiting_idr = true;
        host_request_video_recovery(ctx);
    }
    pthread_mutex_unlock(&ctx->client_mu);
}

static int host_start_writer(HostCtx *ctx, MdStream *client) {
    if (md_stream_limit_send_backlog(client)) return -1;
    HostWriter *w = &ctx->writer;
    w->control = (HostSendQueue){.slots = w->control_slots, .capacity = HOST_CONTROL_PACKETS};
    w->video = (HostSendQueue){.slots = w->video_slots,
        .capacity = ctx->session->video_chunks ? HOST_VIDEO_FRAGMENT_PACKETS : HOST_VIDEO_PACKETS};
    w->feature = (HostSendQueue){.slots = w->feature_slots, .capacity = MD_FEATURE_QUEUE_SLOTS};
    md_feature_file_bucket_init(&w->files, md_monotonic_ns());
    if (md_cond_init_monotonic(&w->ready)) return -1;
    pthread_mutex_lock(&ctx->client_mu);
    MdHostGrantUpdate update = host_grant_update(ctx);
    if (!host_running() || (!update.grants.granted && !update.send_end) || !md_stream_is_connected(client)) {
        pthread_mutex_unlock(&ctx->client_mu);
        pthread_cond_destroy(&w->ready);
        return -1;
    }
    w->stream = client;
    w->close_pending = false;
    w->video_bitrate = w->video_pending_bytes = 0;
    w->recovery_after_ns = w->video_pressure_until_ns = 0;
    w->video_idr_allowance = 0;
    w->video_fragment_active = w->video_fragment_key = w->video_extended = false;
    ctx->client = update.grants.granted ? client : NULL;
    ctx->pkt_seq = ctx->video_seq_end = 0;
    host_capture_sync_reset_sequence(&ctx->sync);
    ctx->frames_sent = ctx->frames_encoded = 0;
    ctx->total_encode_us = 0;
    w->awaiting_idr = true;
    md_stream_set_write_pressure(client, host_shed_write_backlog, ctx);
    int rc = pthread_create(&w->thread, NULL, host_write_packets, ctx);
    if (rc) ctx->client = NULL;
    else {
        w->started = true;
        /* Session admission is not loss recovery. The first real loss
         * must be allowed to request a fresh keyframe immediately. */
        if (ctx->client) host_request_initial_frame(ctx);
    }
    pthread_mutex_unlock(&ctx->client_mu);
    if (rc) {
        md_stream_set_write_pressure(client, NULL, NULL);
        pthread_cond_destroy(&w->ready);
    }
    return rc;
}

#ifdef MD_HAVE_SCREENSHOT
/* client_mu held. A live worker owns its image until joined by the serve loop. */
static void host_screenshot_detach(HostCtx *ctx) {
    ctx->screenshot.op = NULL;
    ctx->screenshot.generation = 0;
    if (ctx->screenshot.started) atomic_store(&ctx->screenshot.cancelled, true);
    else {
        free(ctx->screenshot.image.png);
        ctx->screenshot.image = (HostScreenshot){0};
    }
}
#endif

static void host_file_binding_project(void *data, uint32_t features, uint32_t caps) {
    HostFileBinding *b = data;
    atomic_fetch_and(&b->features, features);
    atomic_fetch_and(&b->caps, caps);
}

static void host_file_binding_retain(void *data) {
    HostFileBinding *b = data;
    atomic_fetch_add(&b->refs,1);
}

static void host_file_binding_release(void *data) {
    HostFileBinding *b = data;
    if (atomic_fetch_sub(&b->refs,1) == 1) free(b);
}

static void host_file_binding_clear(HostCtx *ctx) {
    HostFileBinding *b = ctx->file_binding;
    if (!b) return;
    if (ctx->access) md_host_access_unwatch_binding_features(ctx->access,b);
    host_file_binding_project(b,0,0);
    host_file_binding_release(b);
    ctx->file_binding = NULL;
}

static bool host_file_feature_kind(MdWireFeature feature) {
    return feature == MD_WIRE_FILES_READ || feature == MD_WIRE_FILES_WRITE;
}

static HostOperationOwner host_file_owner(HostCtx *ctx) {
    HostOperationOwner owner = {.kind = HOST_OWNER_VIEWER,
        .generation = atomic_load(&ctx->services->generation)};
    snprintf(owner.id.viewer.session, sizeof(owner.id.viewer.session), "%s", ctx->session->session_id);
    snprintf(owner.id.viewer.peer, sizeof(owner.id.viewer.peer), "%s", ctx->pending_client_pk);
    return owner;
}

static void host_clipboard_detach(HostCtx *, uint64_t);

static void host_file_detach(HostCtx *ctx, uint64_t id, MdWireFeature feature) {
    host_clipboard_detach(ctx, id);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        if (!id || ctx->file_ops[i].id != id) continue;
        free(ctx->file_ops[i].write_pending);
        if (ctx->file_ops[i].clipboard) {
            memset(&ctx->file_ops[i], 0, sizeof(ctx->file_ops[i]));
            break;
        }
        HostOperationOwner owner = host_file_owner(ctx);
        HostFileResult r = host_files_cancel(host_services_files(ctx->services), &owner,
            feature == MD_WIRE_FILES_WRITE ? HOST_FILE_WRITE : HOST_FILE_READ,
            ctx->file_ops[i].handle);
        host_file_result_clear(&r);
        memset(&ctx->file_ops[i], 0, sizeof(ctx->file_ops[i]));
        break;
    }
}
#ifdef MD_HAVE_HOST_AUDIO
static void host_audio_live_detach(HostCtx *ctx) {
    host_audio_cancel(ctx->services->audio.instance, &ctx->audio_live.owner, ctx->audio_live.id);
    memset(&ctx->audio_live, 0, sizeof(ctx->audio_live));
}
#endif

/* client_mu held. Stop drops queued bytes before publishing terminal state. */
static void host_retire_feature(HostCtx *ctx, MdFeatureOperation *op) {
    if (host_file_feature_kind(op->feature)) host_file_detach(ctx, op->id, op->feature);
#ifdef MD_HAVE_SCREENSHOT
    if (ctx->screenshot.op == op) host_screenshot_detach(ctx);
#endif
#ifdef MD_HAVE_HOST_AUDIO
    if (ctx->audio_live.op == op) host_audio_live_detach(ctx);
#endif
    if (op->local_activity)
        host_services_op_finished(ctx->services,md_feature_grant(op->feature),op->local_activity,
                                  atomic_load(&ctx->services->generation));
    md_feature_queue_release(&ctx->writer.feature, op->id);
    md_feature_retire(op);
}

static void host_clear_features(HostCtx *ctx) {
    host_file_binding_clear(ctx);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->feature_ops.active[i].id) host_retire_feature(ctx,&ctx->feature_ops.active[i]);
    md_feature_operations_clear(&ctx->feature_ops);
    md_clipboard_files_clear(&ctx->clipboard_files.pending);
    memset(&ctx->clipboard_files, 0, sizeof(ctx->clipboard_files));
}

static void host_stop_writer(HostCtx *ctx, MdStream *client) {
    host_release_input(ctx);
    HostWriter *w = &ctx->writer;
    pthread_mutex_lock(&ctx->client_mu);
    if (ctx->client == client) {
#ifdef HAVE_HOST_PTY
        host_pty_revoke_binding(ctx);
#endif
        ctx->client = NULL;
        ctx->control_epoch++;
        if (ctx->output_pending) {
            ctx->output_pending = false;
            pthread_cond_broadcast(&ctx->capture_control_cv);
        }
    }
    bool join = w->started;
    if (join) {
        w->started = false;
        pthread_cond_signal(&w->ready);
    }
    host_clear_features(ctx);
    pthread_mutex_unlock(&ctx->client_mu);
    md_stream_close(client);
    if (join) {
        pthread_join(w->thread, NULL);
        md_stream_set_write_pressure(client, NULL, NULL);
        pthread_mutex_lock(&ctx->client_mu);
        md_send_queue_clear(&w->control);
        host_clear_video_queue(w);
        for (unsigned cls = 0; cls < HOST_VIDEO_POOL_CLASSES; ++cls)
            for (unsigned i = 0; i < HOST_VIDEO_POOL_SLOTS; ++i)
                free(atomic_exchange_explicit(&w->video_spare[cls][i], NULL, memory_order_acquire));
        md_send_queue_clear(&w->feature);
        pthread_mutex_unlock(&ctx->client_mu);
        pthread_cond_destroy(&w->ready);
    }
#ifdef MD_HAVE_SCREENSHOT
    host_screenshot_drain(ctx);
#endif
}

static uint64_t host_frame_tag(uint32_t epoch,uint64_t geometry) {
    return ((uint64_t)epoch<<32) | (uint32_t)geometry;
}

static void on_encoded(const MdEncodedPacket *pkt, void *userdata) {
    HostCtx *ctx = userdata;

    uint8_t *owned = pkt->size <= MD_STREAM_MAX_PAYLOAD ?
        host_video_payload_get(&ctx->writer, pkt->size) : NULL;
    if (owned) memcpy(owned, pkt->data, pkt->size);
    pthread_mutex_lock(&ctx->client_mu);
    MdStream *client = ctx->client;
    if (
#ifdef MD_HAVE_PORTAL_INPUT
        (ctx->portal_session && md_portal_session_revoked(ctx->portal_session)) ||
#endif
        !md_stream_has_capability(client, MD_CAP_VIDEO) ||
        (uint32_t)(pkt->tag>>32)!=ctx->control_epoch ||
        (ctx->access && !md_host_access_valid(ctx->access, ctx->pending_req.request_id))) {
        host_video_payload_put(&ctx->writer, owned, pkt->size);
        pthread_mutex_unlock(&ctx->client_mu);
        return;
    }

    if (pkt->is_key) MD_PERF_MARK(first_idr);
    host_enqueue_packet(ctx, MD_PKT_VIDEO_FRAME, MD_CAP_VIDEO, pkt->data, pkt->size, pkt->tag, pkt->capture_ns, pkt->is_key, &owned);
    host_video_payload_put(&ctx->writer, owned, pkt->size);
    pthread_mutex_unlock(&ctx->client_mu);
}

/* ── Nostr callbacks for session negotiation ──────────────── */

static void host_acl_project(const MdNostrAclView *view, void *data) {
    HostCtx *ctx = data;
    host_mcp_acl_project(view, ctx->mcp_acl);
    md_host_access_project(view, ctx->access);
}

static void host_acl_readiness(bool loaded, void *data) {
    HostCtx *ctx = data;
    host_mcp_acl_readiness(loaded, ctx->mcp_acl);
}

static void host_owner_revoked(void *data) {
    HostCtx *ctx = data;
    host_mcp_acl_project(NULL, ctx->mcp_acl);
    g_running = 0;
    md_host_access_stop(ctx->access);
    if (ctx->session_req_ch) go_channel_close(ctx->session_req_ch);
}


static pthread_mutex_t g_host_request_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_host_busy_cv = PTHREAD_COND_INITIALIZER;

static void host_queue_busy(HostCtx *ctx, const char *peer, const MdSessionRequest *request,
                            int64_t reply_deadline) {
    pthread_mutex_lock(&g_host_request_mu);
    if (ctx->busy_started && !ctx->busy_stopping && !ctx->busy_reply.peer[0]) {
        memcpy(ctx->busy_reply.peer, peer, sizeof(ctx->busy_reply.peer));
        ctx->busy_reply.request = *request;
        ctx->busy_reply.request.expires_at = reply_deadline;
        pthread_cond_signal(&g_host_busy_cv);
    }
    pthread_mutex_unlock(&g_host_request_mu);
}

static void host_expire_successor(HostCtx *ctx) {
    MdHostRequest expired;
    int64_t now = time(NULL);
    if (md_host_access_expire_successor(ctx->access, now, &expired))
        host_queue_busy(ctx, expired.peer, &expired.request, now + 2);
}

/* All approvals, reservations and successor promotions are consumed here. */
static void host_take_under_acl(const MdNostrAclView *policy, void *data) {
    HostCtx *ctx = data;
    MdHostRequest q;
    if (!host_running() || !md_host_access_take(ctx->access, time(NULL), policy, &q)) return;
    ctx->pending_req = q.request;
    strcpy(ctx->pending_client_pk, q.peer);
    ctx->approved_caps = q.granted;
    ctx->approved_features = q.features;
    ctx->grant_source = q.source;
    ctx->session_requested = 1;
}

static bool host_has_request(HostCtx *ctx) {
    if (!ctx->session_requested && ctx->access) {
        host_expire_successor(ctx);
        if (ctx->nostr) md_nostr_with_host_acl(ctx->nostr, host_take_under_acl, ctx);
        else host_take_under_acl(NULL, ctx);
    }
    return ctx->session_requested != 0;
}

static bool host_wait_request(HostCtx *ctx) {
    void *signal = NULL;
    GoSelectCase request_case = {
        .op = GO_SELECT_RECEIVE, .chan = ctx->session_req_ch, .recv_buf = &signal,
    };
    while (host_running() && !atomic_load(&ctx->capture_failed) && !host_has_request(ctx)) {
        /* Delivery wakes this wait. The bound only observes process shutdown;
         * it never expires admission or polls/reopens a relay subscription. */
        go_select_timeout(&request_case, 1, 1000);
    }
    return host_running() && !atomic_load(&ctx->capture_failed) && host_has_request(ctx);
}

static void host_rearm_request(HostCtx *ctx) {
    /* Keep the slot reserved until the old transport admission is withdrawn. */
    int released = md_fips_embed_admit(ctx->fips_embed, NULL);
    if (released) fprintf(stderr, "host: embedded FIPS node still answers the last client node: %s\n",
                          strerror(released));
    if (ctx->access) md_host_access_release(ctx->access, ctx->pending_req.request_id);
    ctx->input_edges = false;
    ctx->audio_credit_window = false;
    ctx->file_credit_window = false;
    ctx->approved_caps = ctx->approved_features = 0;
    ctx->grant_source = MD_HOST_GRANT_NONE;
    memset(&ctx->pending_req, 0, sizeof(ctx->pending_req));
    ctx->pending_client_pk[0] = '\0';
    md_session_reset(ctx->session);
    ctx->session_requested = 0;
    ctx->startup_until = 0;
    ctx->accept_refusal = NULL;
}

static void *host_busy_worker(void *data) {
    HostCtx *ctx = data;
    pthread_mutex_lock(&g_host_request_mu);
    while (!ctx->busy_stopping) {
        if (!ctx->busy_reply.peer[0]) {
            pthread_cond_wait(&g_host_busy_cv, &g_host_request_mu);
            continue;
        }
        HostBusyReply work = ctx->busy_reply;
        MdNostr *nostr = ctx->nostr;
        pthread_mutex_unlock(&g_host_request_mu);

        if (host_running() && time(NULL) < work.request.expires_at &&
            (md_nostr_granted_capabilities(nostr, work.peer, work.request.capabilities) &
             ctx->supported_caps) &&
            md_host_access_allow_busy_reply(ctx->access, work.peer, md_monotonic_ns())) {
            MdSessionReject reject = { .reason = "busy" };
            strcpy(reject.request_id, work.request.request_id);
            char *json = md_session_reject_to_json(&reject);
            if (json && md_nostr_send_session_reply(nostr, work.peer, json, work.request.expires_at))
                fprintf(stderr, "host: failed to publish busy reply\n");
            free(json);
        }

        pthread_mutex_lock(&g_host_request_mu);
        ctx->busy_reply.peer[0] = '\0';
    }
    pthread_mutex_unlock(&g_host_request_mu);
    return NULL;
}

/* Stop the bridge before joining so an in-flight publish is cancelled. */
static void host_join_busy_replies(HostCtx *ctx) {
    if (!ctx->busy_started) return;
    pthread_mutex_lock(&g_host_request_mu);
    ctx->busy_stopping = true;
    pthread_cond_signal(&g_host_busy_cv);
    pthread_mutex_unlock(&g_host_request_mu);
    pthread_join(ctx->busy_thread, NULL);
}

static void host_admission_drop(HostCtx *ctx) {
    uint64_t count = 0, now = md_monotonic_ns();
    pthread_mutex_lock(&g_host_request_mu);
    ++ctx->admission_drops;
    if (!ctx->admission_report_ns) ctx->admission_report_ns = now;
    if (now - ctx->admission_report_ns >= UINT64_C(60000000000)) {
        count = ctx->admission_drops;
        ctx->admission_drops = 0;
        ctx->admission_report_ns = now;
    }
    pthread_mutex_unlock(&g_host_request_mu);
    if (count) fprintf(stderr, "host: dropped %llu session requests since last report\n",
                       (unsigned long long)count);
}

typedef struct {
    HostCtx *ctx;
    const char *peer;
    const MdSessionRequest *request;
    uint32_t grant;
    MdHostAdmission admission;
} HostAuto;

static void host_auto_under_acl(const MdNostrAclView *policy, void *data) {
    HostAuto *work = data;
    if (!policy->loaded || !host_running()) return;
    work->grant = policy->grant(policy->policy, work->peer) &
        work->request->capabilities & work->ctx->supported_caps;
    if (work->grant)
        work->admission = md_host_access_auto_features(work->ctx->access, work->peer, work->request,
            work->grant, work->request->live_grants ?
                work->request->features & md_nostr_acl_features(policy, work->peer) &
                    md_host_access_features(work->ctx->access) : 0, (int64_t)time(NULL));
}

/* Private presence does not touch the session slot or admission replay ledger. */
static uint32_t host_presence_caps(const char *peer, void *data) {
    const HostCtx *ctx = data;
    return host_running() && (!ctx->expected_client_pk[0] || !strcmp(peer, ctx->expected_client_pk))
        ? ctx->supported_caps : 0;
}

static const char *host_presence_node(void *data) {
    const HostCtx *ctx = data;
    return ctx->fips_node[0] ? ctx->fips_node : NULL;
}

static void host_handle_dm(const char *sender, const char *content,
                           const MdNostrDmInfo *info, void *userdata) {
    HostCtx *ctx = userdata;
    if (!ctx || !ctx->access || !host_running() || !content || !info || !info->live || !sender ||
        strlen(sender) != 64 || strspn(sender, "0123456789abcdef") != 64 ||
        (ctx->expected_client_pk[0] && strcmp(sender, ctx->expected_client_pk))) return;

    char cancelled[MD_SESSION_REQUEST_ID_LEN + 1];
    if (md_session_cancel_from_json(content, cancelled) == 0) {
        md_host_access_cancel(ctx->access, sender, cancelled);
        go_channel_try_send(ctx->session_req_ch, (void *)(uintptr_t)1);
        return;
    }

    MdSessionRequest req;
    if (md_session_request_from_json(content, &req)) return;
    int64_t now = (int64_t)time(NULL);
    if (now >= req.expires_at || md_session_request_freshness(&req, now, info->rumor_created_at)
                                != MD_SESSION_REQUEST_FRESH) {
        host_admission_drop(ctx);
        return;
    }

    pthread_mutex_lock(&g_host_request_mu);
    MdNostr *nostr = ctx->nostr;
    pthread_mutex_unlock(&g_host_request_mu);
    if (!nostr) return;

    host_expire_successor(ctx);
    HostAuto work = { .ctx = ctx, .peer = sender, .request = &req, .admission = MD_HOST_ADMISSION_DROP };
    int acl = md_nostr_with_host_acl(nostr, host_auto_under_acl, &work);
    MdHostAdmission admission = work.admission;
    if (admission == MD_HOST_ADMISSION_BUSY)
        host_queue_busy(ctx, sender, &req, req.expires_at);
    if (admission == MD_HOST_ADMISSION_HELD)
        fprintf(stderr, "host: held successor request %.32s from %.8s...\n", req.request_id, sender);
    if (admission == MD_HOST_ADMISSION_DROP) {
        if (!acl && !work.grant && host_running() && ctx->attended &&
            !md_host_access_enqueue(ctx->access, sender, &req, (int64_t)time(NULL)))
            fprintf(stderr, "host: pending attended request %.32s from %.64s\n", req.request_id, sender);
        else host_admission_drop(ctx);
    }
    if (admission != MD_HOST_ADMISSION_RESERVED) return;
    go_channel_try_send(ctx->session_req_ch, (void *)(uintptr_t)1);
    fprintf(stderr, "host: received session request from %.8s...\n", sender);
    if (ctx->session_log)
        md_session_log_event(ctx->session_log, MD_SESSION_LOG_REQUEST, NULL, sender,
                             "session request via NIP-17 DM");
}

/* ── Map capture pixel format to encoder pixel format ──────────── */

/* Exhaustive: an RGB-ordered frame labelled BGRX would swap red and blue. */
static MdPixFmt capture_fmt_to_enc(MdCapturePixFmt cfmt) {
    switch (cfmt) {
    case MD_PIX_CAPTURE_BGRX: return MD_PIX_FMT_BGRX;
    case MD_PIX_CAPTURE_BGRA: return MD_PIX_FMT_BGRA;
    case MD_PIX_CAPTURE_RGBX: return MD_PIX_FMT_RGBX;
    case MD_PIX_CAPTURE_RGBA: return MD_PIX_FMT_RGBA;
    case MD_PIX_CAPTURE_NV12: return MD_PIX_FMT_NV12;
    }
    return MD_PIX_FMT_BGRX; /* unreachable: backends emit only the above */
}

/* Failure-only first-frame bound, matching the PipeWire startup deadline.
 * A negotiated size alone is not evidence that capture produces frames. */
#define HOST_CAPTURE_FIRST_FRAME_WAIT_MS 5000
/* Upper bound on one idle get_frame wait, so has_client and g_running are
 * re-sampled while a damage-driven stream is quiet. */
#define HOST_CAPTURE_FRAME_WAIT_MS 100
/* Pacing after MD_CAPTURE_ERROR (returned without waiting) while the
 * watchdog decides whether to restart. */
#define HOST_CAPTURE_ERROR_BACKOFF_US 10000
/* Restart only broken capture, not healthy damage-driven idle streams.
 * Authorization removal is separately opt-in and forbidden unattended. */
#define HOST_CAPTURE_STALL_MS      4000
#define HOST_CAPTURE_MAX_RESTARTS  2

static bool host_dimensions_are_valid(uint32_t width, uint32_t height) {
    return width >= MD_INPUT_MIN_SCREEN_DIMENSION &&
           height >= MD_INPUT_MIN_SCREEN_DIMENSION;
}

static void host_apply_fallback_dimensions(uint32_t *width, uint32_t *height,
                                           const char *reason) {
    *width = MD_INPUT_FALLBACK_SCREEN_WIDTH;
    *height = MD_INPUT_FALLBACK_SCREEN_HEIGHT;
    fprintf(stderr,
            "host: WARNING: using fallback display dimensions %ux%u (%s)\n",
            *width, *height,
            reason ? reason : "actual capture/display size unavailable");
}

static const char *host_capture_start_rejection(int status) {
    switch (status) {
    case MD_CAPTURE_CONSENT_TIMEOUT: return "consent_timeout";
    case MD_CAPTURE_CONSENT_REFUSED: return "consent_refused";
    case MD_CAPTURE_IDLE: return "capture_no_frame";
    case MD_CAPTURE_DESKTOP_LOCKED: return "desktop_locked";
    default: return "capture_unavailable";
    }
}

/* ── Capture thread: pull frames and encode ──────────────────── */

typedef struct {
    HostCtx          *host;
    HostCaptureOwner *owner;
    MdEncoder        *encoder;
} CaptureThread;

static void host_quality_failed(HostCtx *ctx,const MdQuality *q,uint64_t revision,uint32_t epoch) {
    pthread_mutex_lock(&ctx->client_mu);
    bool current=ctx->control_epoch==epoch && ctx->quality_revision==revision;
    bool terminal = false;
    if (current && ctx->applied_quality.fps &&
        ((ctx->applied_quality_epoch==epoch && memcmp(q,&ctx->applied_quality,sizeof(*q))) || ctx->quality_pending)) {
        bool admission=ctx->quality_pending;
        ctx->quality_error=admission;
        ctx->quality=ctx->applied_quality; ctx->quality_revision++;
        ctx->applied_quality_revision=ctx->quality_revision;
        ctx->applied_quality_epoch=epoch;
        ctx->quality_state_pending=false;
        if (ctx->client && !admission) {
            char *json=md_quality_state(&ctx->applied_quality,"quality unsupported by capture/encoder; previous settings retained");
            if (json) {
                host_enqueue_control(ctx, MD_PKT_SESSION_STATE, MD_CAP_VIDEO, json, strlen(json));
                free(json);
            }
        }
        atomic_store(&ctx->initial_frame_requested,true);
    } else if (current) {
        terminal = true;
        atomic_store(&ctx->capture_failed,true);
    }
    if (current && ctx->quality_pending) { ctx->quality_pending=false; pthread_cond_broadcast(&ctx->capture_control_cv); }
    pthread_mutex_unlock(&ctx->client_mu);
    if (terminal) fprintf(stderr, "host: capture/encoder cannot honor negotiated quality; refusing video session\n");
}
static void host_encode_frame(CaptureThread *ct, const HostCaptureFrame *captured,
                              bool has_client, bool force) {
    HostCtx *ctx = ct->host;
    const MdFrame *frame = &captured->frame;
    pthread_mutex_lock(&ctx->client_mu);
    ctx->native_width=frame->width; ctx->native_height=frame->height;
    uint32_t epoch=ctx->control_epoch;
    uint64_t revision=ctx->quality_revision;
    MdQuality q = md_quality_clamp(&ctx->quality, &ctx->quality_policy);
    pthread_mutex_unlock(&ctx->client_mu);
    uint64_t pace_ns = md_monotonic_ns();
    uint64_t slot = epoch == ctx->applied_quality_epoch ? ctx->quality_frame_slot_ns : 0;
    if (has_client && !md_quality_pace_frame(q.fps, pace_ns, &slot)) {
        /* A live control cannot bypass the host/session FPS ceiling. Keep
         * an initial/changed-frame request pending until the media cadence. */
        if (force) atomic_store(&ctx->initial_frame_requested,true);
        return;
    }
    MdFrame scaled;
    uint64_t scale_start = MD_PERF_START();
    int scale_rc;
#ifdef __APPLE__
    if (frame->gpu_handle)
        scale_rc = md_quality_scale_surface(&q, frame, &scaled,
            &ctx->quality_pixels, &ctx->quality_capacity, true);
    else
#endif
        scale_rc = md_quality_scale(&q, frame, &scaled, &ctx->quality_pixels, &ctx->quality_capacity);
    MD_PERF_END(scale, scale_start);
    if (scale_rc) {
        host_quality_failed(ctx,&q,revision,epoch); return;
    }
    if (epoch!=ctx->applied_quality_epoch || revision!=ctx->applied_quality_revision || memcmp(&q, &ctx->applied_quality, sizeof(q))) {
        if (md_encoder_set_quality(ct->encoder,scaled.width&~1u,scaled.height&~1u,q.fps,q.bitrate)) {
            host_quality_failed(ctx,&q,revision,epoch); return;
        }
        atomic_store(&ctx->sync.bitrate_req, 0);
        ctx->applied_quality = q;
        ctx->applied_quality_revision=revision;
        ctx->applied_quality_epoch=epoch;
        pthread_mutex_lock(&ctx->client_mu);
        if (ctx->control_epoch==epoch && ctx->quality_revision==revision && ctx->quality_pending) {
            ctx->quality_pending=false; pthread_cond_broadcast(&ctx->capture_control_cv);
        }
        pthread_mutex_unlock(&ctx->client_mu);
    }
    uint64_t start_ns = md_monotonic_ns();
    if (!host_capture_sync_frame(&ctx->sync, &captured->rect, &scaled)) {
        fprintf(stderr,"host: captured geometry cannot be encoded/mapped safely\n");
        atomic_store(&ctx->capture_failed,true); return;
    }
    ctx->quality_frame_slot_ns = slot;
    frame = &scaled;
    if (!has_client) return;
    pthread_mutex_lock(&ctx->client_mu);
    bool report_quality = ctx->client && ctx->quality_state_pending &&
        ctx->quality_revision==revision && ctx->control_epoch==epoch;
    if (report_quality) {
        char *json = md_quality_control(&q);
        if (json) {
            host_enqueue_control(ctx, MD_PKT_SESSION_STATE, MD_CAP_VIDEO, json, strlen(json));
            free(json);
        }
        ctx->quality_state_pending = false;
    }
    pthread_mutex_unlock(&ctx->client_mu);
    if (report_quality) {
        fprintf(stderr, "host: quality applied cap=%ux%u bitrate=%u fps=%u frame=%ux%u\n",
            q.max_width, q.max_height, q.bitrate, q.fps, frame->width, frame->height);
    }
    int ret;
#ifdef __APPLE__
    if (frame->gpu_handle &&
        md_encoder_accepts_cvpixelbuffer(ct->encoder, frame->width, frame->height)) {
        ret = md_encoder_submit_cvpixelbuffer(ct->encoder, frame->gpu_handle,
            host_frame_tag(epoch, host_capture_sync_frame_tag(&ctx->sync)),
            frame->timestamp_ns, on_encoded, ctx);
    } else
#endif
    {
#ifdef __APPLE__
        if (frame->gpu_handle && md_quality_scale_surface(&q, frame, &scaled,
            &ctx->quality_pixels, &ctx->quality_capacity, false)) return;
#endif
        ret = md_encoder_submit_stamped(ct->encoder, frame->data,
            /* Native sequence gaps are not codec time: FPS follows paced submits.
             * The opaque tag still identifies this captured frame's geometry. */
            frame->stride, capture_fmt_to_enc(frame->format), -1,
            host_frame_tag(epoch,host_capture_sync_frame_tag(&ctx->sync)),
            captured->frame.timestamp_ns, on_encoded, ctx);
    }
    if (ret == 0) {
        pthread_mutex_lock(&ctx->client_mu);
        ctx->total_encode_us += (int64_t)((md_monotonic_ns() - start_ns) / 1000u);
        ctx->frames_encoded++;
        pthread_mutex_unlock(&ctx->client_mu);
    }
    ctx->frame_seq++;
}

static void host_request_initial_frame(HostCtx *ctx) {
    host_capture_sync_request_keyframe(&ctx->sync);
    atomic_store(&ctx->initial_frame_requested, true);
}

/* Only the capture owner switches sources. Startup of the replacement is
 * transactional; late completion from a disconnected session cannot retarget it. */
static void host_switch_output(CaptureThread *ct) {
    HostCtx *ctx=ct->host; char id[32]; uint64_t epoch, revision;
    MdQuality quality;
    pthread_mutex_lock(&ctx->client_mu);
    if (ctx->source_pinned || !ctx->output_pending || (ctx->client && !host_policy_permit(ctx, MD_CAP_MONITOR))) {
        pthread_mutex_unlock(&ctx->client_mu);
        return;
    }
    strcpy(id,ctx->desired_output); epoch=ctx->control_epoch; revision=ctx->output_revision;
    quality = ctx->quality;
    pthread_mutex_unlock(&ctx->client_mu);
    HostCaptureOwner *next = host_capture_owner_create_for_output(ct->owner, id);
    HostCaptureFrame first;
    bool ok = !host_capture_owner_arm(next, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &first);
    MdFrame scaled = {0};
    if (ok) ok = !md_capture_fit_size(first.frame.width, first.frame.height,
        quality.max_width, quality.max_height, &scaled.width, &scaled.height);
    if (ok) {
        uint32_t bitrate = md_encoder_get_bitrate(ct->encoder);
        ok = !md_encoder_set_quality(ct->encoder, scaled.width&~1u, scaled.height&~1u,
                                     quality.fps, bitrate < quality.bitrate ? bitrate : quality.bitrate);
    }
    pthread_mutex_lock(&ctx->client_mu);
    bool current=ctx->control_epoch==epoch && ctx->output_revision==revision &&
        (!ctx->client || host_policy_permit(ctx, MD_CAP_MONITOR));
    /* If disconnect or a quality revision won during the backend call,
     * the next capture reapplies the current session's encoder policy. */
    if (ok && (!current || memcmp(&quality, &ctx->quality, sizeof(quality))))
        ctx->applied_quality_revision = UINT64_MAX;
    if (ok && current) {
        host_capture_owner_swap_source(ct->owner, next);
        strcpy(ctx->outputs.selected,id);
        /* New source identity matters even for identical rects and sizes. */
        host_capture_sync_reset_output(&ctx->sync);
        ctx->output_geometry_floor = (uint32_t)host_capture_sync_frame_tag(&ctx->sync);
        host_clear_video_queue(&ctx->writer);
        if (ctx->writer.started) ctx->writer.awaiting_idr = true;
        host_request_initial_frame(ctx);
    }
    if (current) {
        ctx->output_pending=false;
        if (ctx->client) {
            char *json=md_session_outputs_json(&ctx->outputs, ok ? NULL : "output unavailable; previous output retained");
            if (json) {
                host_enqueue_control(ctx, MD_PKT_SESSION_STATE, MD_CAP_MONITOR, json, strlen(json));
                free(json);
            }
        }
        pthread_cond_broadcast(&ctx->capture_control_cv);
    }
    pthread_mutex_unlock(&ctx->client_mu);
    host_capture_owner_destroy(next);
}
static bool host_skip_copy(void *arg) {
    HostCtx *ctx = arg;
    pthread_mutex_lock(&ctx->client_mu);
    MdQuality q = md_quality_clamp(&ctx->quality, &ctx->quality_policy);
    uint64_t slot = ctx->quality_frame_slot_ns;
    bool skip = ctx->client && !ctx->quality_pending &&
        !atomic_load(&ctx->initial_frame_requested) &&
        ctx->control_epoch == ctx->applied_quality_epoch &&
        !md_quality_pace_frame(q.fps, md_monotonic_ns(), &slot);
    pthread_mutex_unlock(&ctx->client_mu);
    return skip;
}

static void *capture_thread_func(void *arg) {
    CaptureThread *ct  = arg;
    HostCtx       *ctx = ct->host;
    HostCaptureOwner *owner = ct->owner;

    /* A restored or damage-driven stream can be paused but healthy. Keep
     * pulling frames; only MD_CAPTURE_ERROR arms the recovery watchdog. */
    MdCaptureWatchdog watchdog = {0};

    while (!atomic_load(&ctx->capture_stopping) &&
           !atomic_load(&ctx->capture_failed)) {
        host_switch_output(ct);
        pthread_mutex_lock(&ctx->client_mu);
        bool has_client = (ctx->client != NULL);
        bool negotiating_quality=ctx->quality_pending;
        pthread_mutex_unlock(&ctx->client_mu);
        HostCaptureFrame frame;
        int capture_result = host_capture_owner_acquire_paced(owner, HOST_CAPTURE_FRAME_WAIT_MS,
            ctx->capture_screenshot_enabled ? NULL : host_skip_copy, ctx, &frame);
        if (atomic_load(&ctx->capture_stopping) || !host_running()) break;
        if (capture_result == HOST_CAPTURE_SKIPPED) {
            md_capture_watchdog_step(&watchdog, 0, true, md_stream_now_ms(),
                HOST_CAPTURE_STALL_MS, HOST_CAPTURE_MAX_RESTARTS);
            continue;
        }
        if (capture_result == HOST_CAPTURE_REVOKED || capture_result == HOST_CAPTURE_UNUSABLE_FRAME) {
            fprintf(stderr, "%s\n", capture_result == HOST_CAPTURE_REVOKED
                ? "host: paired portal session revoked; ending capture and input"
                : "host: cannot retain a usable capture frame");
            atomic_store(&ctx->capture_failed, true);
            break;
        }
        MdCaptureRecovery recovery = md_capture_watchdog_step(&watchdog,
            capture_result, has_client || negotiating_quality || ctx->source_pinned, md_stream_now_ms(),
            HOST_CAPTURE_STALL_MS, HOST_CAPTURE_MAX_RESTARTS);
        if (capture_result != 0) {
            pthread_mutex_lock(&ctx->client_mu);
            bool quality_pending=ctx->quality_pending;
            pthread_mutex_unlock(&ctx->client_mu);
            if (capture_result == MD_CAPTURE_IDLE &&
                (quality_pending || (has_client && atomic_load(&ctx->initial_frame_requested))) &&
                host_capture_owner_cached(owner, &frame)) {
                if (quality_pending) host_encode_frame(ct, &frame, false, false);
                if (has_client && atomic_exchange(&ctx->initial_frame_requested, false))
                    host_encode_frame(ct, &frame, true, true);
            }
            /* A locally armed capability source may only be rearmed locally.
             * Keep the recovery watchdog, but never reopen a consent flow. */
            if ((ctx->source_pinned && recovery != MD_CAPTURE_RECOVERY_NONE) ||
                !host_capture_owner_recover(owner, recovery, HOST_CAPTURE_STALL_MS, watchdog.restarts)) {
                atomic_store(&ctx->capture_failed, true);
                break;
            }
            if (capture_result != MD_CAPTURE_IDLE)
                usleep(HOST_CAPTURE_ERROR_BACKOFF_US);
            continue;
        }

        bool force = has_client && atomic_exchange(&ctx->initial_frame_requested, false);
        host_encode_frame(ct, &frame, has_client, force);
    }
    if (atomic_load(&ctx->capture_failed)) {
        host_capture_owner_fence(owner);
        if (ctx->services && (ctx->services->policy->enabled & MD_FEATURE_SCREENSHOT))
            host_services_status_set(ctx->services,MD_FEATURE_SCREENSHOT,HOST_FEATURE_FAILED);
    }
    pthread_mutex_lock(&ctx->client_mu);
    ctx->output_pending=false; ctx->quality_pending=false;
    pthread_cond_broadcast(&ctx->capture_control_cv);
    pthread_mutex_unlock(&ctx->client_mu);
    if (ctx->session_req_ch) go_channel_try_send(ctx->session_req_ch, (void *)(uintptr_t)1);
    return NULL;
}

static int64_t host_answer_until(const HostCtx *ctx) {
    return ctx->startup_until ? ctx->startup_until : ctx->pending_req.expires_at;
}

static const char *host_reply_failure(int rc) {
    switch (rc) {
    case MD_SESSION_REPLY_EXPIRED: return "request expired during consent/startup";
    case MD_SESSION_REPLY_SIGNING: return "reply encryption/signing failed";
    case MD_SESSION_REPLY_RELAY: return "relay did not acknowledge the reply";
    default: return "host role or reply publisher unavailable";
    }
}

/* A refusal is a correlated NIP-17 session response, through the same
 * host-role and relay-OK-checked publisher as acceptance. Never mint a token. */
static int host_reject_request(HostCtx *ctx, const char *reason) {
    MdSessionReject reject = {.startup_until = ctx->startup_until};
    /* New reasons must not break a v1 peer's strict refusal parser. */
    if (!ctx->pending_req.startup_wait && !strncmp(reason, "consent_", 8))
        reason = "capture_unavailable";
    if (!ctx->pending_req.startup_wait && !strcmp(reason, "startup_expired"))
        reason = "request_refused";
    memcpy(reject.request_id, ctx->pending_req.request_id, sizeof(reject.request_id));
    snprintf(reject.reason, sizeof(reject.reason), "%s", reason);
    char *json = md_session_reject_to_json(&reject);
    if (!json) return -1;
    int rc = md_nostr_send_session_reply(ctx->nostr, ctx->pending_client_pk, json,
                                         host_answer_until(ctx));
    free(json);
    if (rc != 0) fprintf(stderr, "host: session refusal (%s) not published: %s\n",
                         reason, host_reply_failure(rc));
    md_session_reset(ctx->session);
    return rc;
}

typedef struct {
    HostCtx *ctx;
    MdSessionAccept *accept;
    const uint8_t *proof;
    size_t proof_len;
    uint64_t deadline_ms;
    bool ok;
} HostBindingCommit;

static void host_binding_under_acl(const MdNostrAclView *policy, void *data) {
    HostBindingCommit *work = data;
    HostCtx *ctx = work->ctx;
    const char *id = ctx->pending_req.request_id;
    bool loaded = policy && policy->loaded;
    if (!host_running()) return;
    work->ok = work->accept ?
        md_host_access_prepare(ctx->access, id, ctx->session, work->accept, loaded) :
        md_host_access_bound(ctx->access, id, ctx->session, work->proof, work->proof_len,
                             loaded, work->deadline_ms);
}

static bool host_binding_commit(HostBindingCommit *work) {
    HostCtx *ctx = work->ctx;
    if (ctx->nostr) {
        if (md_nostr_with_host_acl(ctx->nostr, host_binding_under_acl, work)) return false;
    } else if (ctx->grant_source == MD_HOST_GRANT_ONCE) {
        host_binding_under_acl(NULL, work);
    }
    return work->ok;
}

static int host_accept_failed(HostCtx *ctx, const char *reason, const char *detail) {
    ctx->accept_refusal = reason;
    fprintf(stderr, "host: session acceptance failed: %s\n", detail);
    return -1;
}

static bool host_begin_startup_wait(HostCtx *ctx) {
    const MdSessionRequest *req = &ctx->pending_req;
    if (!ctx->access || !req->startup_wait ||
        (!ctx->route.peer && (!ctx->capture_required || ctx->capture_ready))) return true;
    int64_t now = time(NULL);
    if (now >= req->expires_at || !md_host_access_valid(ctx->access, req->request_id))
        return false;
    /* Reserve capture/consent time plus first-frame, setup and relay time.
     * The original request window remains the only admission/replay window. */
    uint64_t budget_ms = (uint64_t)ctx->startup_budget_ms +
        (ctx->route.peer ? ctx->route.timeout_ms : 0) + 30000;
    int64_t until = now + (int64_t)((budget_ms + 999) / 1000);
    int64_t cap = req->issued_at + MD_SESSION_STARTUP_MAX_S;
    if (until > cap) until = cap;
    if (until <= req->expires_at) return true;
    MdSessionPending pending = {.startup_until = until};
    memcpy(pending.request_id, req->request_id, sizeof(pending.request_id));
    char *json = md_session_pending_to_json(&pending);
    if (!json) {
        ctx->accept_refusal = "startup_unavailable";
        return false;
    }
    /* Delivery can precede or survive the relay's OK. Commit before sending so
     * that even on publish failure the terminal refusal echoes this deadline. */
    if (!md_host_access_extend_startup(ctx->access, req->request_id, time(NULL), until)) {
        free(json);
        return false;
    }
    ctx->startup_until = until;
    MD_PERF_MARK(pending_start);
    int rc = md_nostr_send_session_reply(ctx->nostr, ctx->pending_client_pk, json, req->expires_at);
    if (!rc) MD_PERF_MARK(pending_ok);
    free(json);
    if (rc) {
        fprintf(stderr, "host: startup notice not acknowledged: %s\n", host_reply_failure(rc));
        ctx->accept_refusal = "startup_unavailable";
        return false;
    }
    fprintf(stderr, "host: waiting for local consent or capture startup (deadline in %lld s)\n",
        (long long)(until - now));
    return true;
}

/* Publish only after listener/backend startup, so no valid proof is stranded
 * in the listen backlog while the client's bounded ACK wait expires. */
static int host_publish_session_accept(HostCtx *ctx, MdAccountBinding *owner) {
    ctx->accept_refusal = NULL;
    if ((int64_t)time(NULL) >= host_answer_until(ctx))
        return host_accept_failed(ctx, "startup_expired", "request expired during consent/startup");
    if (!host_running() || (owner && !md_account_binding_is_current(owner)) ||
        (ctx->access && !md_host_access_valid(ctx->access, ctx->pending_req.request_id)))
        return host_accept_failed(ctx, "request_refused", "local grant or host role is no longer valid");
    if (ctx->capture_required && (!ctx->capture_ready || atomic_load(&ctx->capture_failed)))
        return host_accept_failed(ctx, "capture_unavailable", "capture backend not ready");
    if (!ctx->startup_until &&
        md_session_request_freshness(&ctx->pending_req, time(NULL), ctx->pending_req.issued_at) != MD_SESSION_REQUEST_FRESH)
        return host_accept_failed(ctx, "startup_expired", "request is not fresh");
    if (!ctx->pending_req.stream_tls || !ctx->tls_cert_sha256[0])
        return host_accept_failed(ctx, "tls_required", "pinned TLS listener or pin not ready");
    MdSessionAccept acc;
    /* Same clock as md_stream_accept_binding()'s deadline checks. */
    HostBindingCommit work = { .ctx = ctx, .accept = &acc };
    if (!ctx->pending_req.request_id[0] || (ctx->access ? !host_binding_commit(&work) :
        md_session_prepare_binding(ctx->session, &acc, (uint64_t)md_now_ms()) != 0))
        return host_accept_failed(ctx, "request_refused", "could not reserve a one-use stream binding");
    /* Correlate the answer with exactly the request it grants (md-6ns). */
    MdCaptureOutputs inventory;
    bool have_inventory=ctx->capture_required && !md_capture_outputs(&inventory);
    uint64_t deadline=md_monotonic_ns()+(uint64_t)HOST_CAPTURE_FIRST_FRAME_WAIT_MS*1000000u;
    pthread_mutex_lock(&ctx->client_mu);
    while ((ctx->output_pending || ctx->quality_pending) && !atomic_load(&ctx->capture_failed) && host_running()) {
        if (md_cond_timedwait_until(&ctx->capture_control_cv,&ctx->client_mu,deadline)) {
            /* Failure watchdog, never successful negotiation by elapsed time.
             * Fence late work; keep a healthy policy baseline for the next peer. */
            ctx->control_epoch++; ctx->output_revision++; ctx->quality_revision++;
            ctx->quality=md_quality_clamp(&(MdQuality){0},&ctx->quality_policy);
            ctx->quality_pending=ctx->output_pending=false; ctx->quality_error=true;
            break;
        }
    }
    if (have_inventory) {
        if (ctx->outputs.selected[0]) strcpy(inventory.selected,ctx->outputs.selected);
        ctx->outputs=inventory;
    }
    acc.outputs=ctx->outputs;
    acc.outputs.switch_supported &= !ctx->source_pinned;
    acc.outputs.switch_supported &= (ctx->session->capabilities & MD_CAP_MONITOR)!=0;
    acc.outputs_present=ctx->capture_required;
    bool selected_ok = !ctx->pending_req.output[0] || !strcmp(ctx->pending_req.output, ctx->outputs.selected);
    bool quality_error = ctx->quality_error;
    pthread_mutex_unlock(&ctx->client_mu);
    const char *reason = NULL, *detail = NULL;
    if ((int64_t)time(NULL) >= host_answer_until(ctx)) {
        reason = "startup_expired"; detail = "request expired during consent/startup";
    } else if (!host_running() || (owner && !md_account_binding_is_current(owner)) ||
               (ctx->access && !md_host_access_valid(ctx->access, ctx->pending_req.request_id))) {
        reason = "request_refused"; detail = "local grant or host role is no longer valid";
    } else if (atomic_load(&ctx->capture_failed)) {
        reason = "capture_unavailable"; detail = "capture failed during startup";
    } else if (!selected_ok) {
        reason = "output_unavailable"; detail = "requested capture output is not ready";
    } else if (quality_error) {
        reason = "quality_unsupported"; detail = "requested capture or encoder quality is not ready";
    }
    if (reason) {
        OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
        return host_accept_failed(ctx, reason, detail);
    }
    acc.startup_until = ctx->startup_until;
    acc.input_edges = ctx->input_edges = ctx->pending_req.input_edges &&
        (acc.granted & MD_CAP_INPUT);
    ctx->audio_credit_window = ctx->pending_req.audio_credit_window;
    ctx->file_credit_window = ctx->pending_req.file_credit_window;
    acc.video_chunks = ctx->session->video_chunks = ctx->pending_req.video_chunks &&
        (acc.granted & MD_CAP_VIDEO);
    acc.clipboard_directions=ctx->session->clipboard_directions;
    acc.quality = ctx->session->quality;
    acc.quality_present = ctx->session->quality_present;
    memcpy(acc.request_id, ctx->pending_req.request_id, sizeof(acc.request_id));
    memcpy(acc.tls_cert_sha256, ctx->tls_cert_sha256, sizeof(acc.tls_cert_sha256));
    memcpy(acc.fips_node, ctx->fips_node, sizeof(acc.fips_node));
    /* Before the client can read the acceptance, answer the node it named,
     * and only that one: this also releases a node an earlier release left
     * behind. A client behind an external daemon names none: its node is the
     * daemon's, which carries the requesting account's own key, the same key
     * host_fips_peer_expected() then asks of the caller (md-yqcl.4). */
    char client_node[MD_SESSION_FIPS_NODE_MAX] = "";
    if (ctx->fips_embed && !ctx->pending_req.fips_node[0] &&
        md_fips_pubkey_hex_to_npub(ctx->pending_client_pk, client_node, sizeof(client_node)) != 0) {
        fprintf(stderr, "host: the client account's key cannot be written as a FIPS node\n");
        OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
        return -1;
    }
    /* A host behind a daemon has no node to admit anyone on: the node an
     * embedded client names reaches it through that daemon's own peers. */
    int admitted = !ctx->fips_embed ? 0 : md_fips_embed_admit(ctx->fips_embed,
        ctx->pending_req.fips_node[0] ? ctx->pending_req.fips_node : client_node);
    if (admitted) {
        MdFipsRendezvous meeting;
        char meeting_text[320] = "";
        if (admitted == ENETDOWN &&
            md_fips_embed_wait_rendezvous(ctx->fips_embed, 0, &meeting) == MD_FIPS_RENDEZVOUS_FAILED)
            md_fips_rendezvous_describe(&meeting, meeting_text, sizeof(meeting_text));
        fprintf(stderr, "host: embedded FIPS node cannot admit the client's node: %s\n",
                meeting_text[0] ? meeting_text : strerror(admitted));
        OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
        return -1;
    }
    char *json = md_session_accept_to_json(&acc);
    OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
    if (!json) return host_accept_failed(ctx, "request_refused", "could not serialize acceptance");
    MD_PERF_MARK(accept_prepare);
    int ret = md_nostr_send_session_reply(ctx->nostr, ctx->pending_client_pk, json,
                                          host_answer_until(ctx));
    if (!ret) MD_PERF_MARK(accept_ok);
    OPENSSL_cleanse(json, strlen(json));
    free(json);
    if (ret) return host_accept_failed(ctx, ret == MD_SESSION_REPLY_EXPIRED ? "startup_expired" : "request_refused",
                                       host_reply_failure(ret));
    if (!host_running() ||
        (ctx->access && !md_host_access_valid(ctx->access, ctx->pending_req.request_id)) ||
        (owner && !md_account_binding_is_current(owner)))
        return host_accept_failed(ctx, "request_refused", "grant or host role changed during publication");
    if (ctx->session_log)
        md_session_log_event(ctx->session_log, MD_SESSION_LOG_ACCEPT,
                             ctx->session->session_id, ctx->pending_client_pk,
                             "session accepted");
    return 0;
}

/* Candidate ownership stays on the host thread. It is never published here;
 * capture sees it only after the bind has consumed the reservation and ACKed. */
/* On the embedded node's listener the mesh has authenticated which node is
 * calling. Admit only the node the granted request named: its fips_node, or
 * the requesting account's own key for a client behind an external daemon.
 * The token and the pinned certificate still have to prove the session. */
static bool host_fips_peer_expected(const HostCtx *ctx, const char *peer) {
    if (!ctx->fips_node[0]) return true;
    char peer_pk[65], want_pk[65];
    if (md_fips_npub_to_pubkey_hex(peer, peer_pk, sizeof(peer_pk)) != 0)
        return false;
    if (!ctx->pending_req.fips_node[0])
        return strcmp(peer_pk, ctx->pending_client_pk) == 0;
    return md_fips_npub_to_pubkey_hex(ctx->pending_req.fips_node, want_pk, sizeof(want_pk)) == 0 &&
           strcmp(peer_pk, want_pk) == 0;
}

/* The embedded listener's filter: the same question, asked on the accepting
 * (host) thread before the TLS handshake, so a node no request named cannot
 * hold the accept loop while the named client's token runs out. */
static bool host_fips_peer_filter(void *user, const char *peer) {
    const HostCtx *ctx = user;
    if (host_fips_peer_expected(ctx, peer)) return true;
    fprintf(stderr, "host: FIPS node %.12s... is not the node the session request named\n", peer);
    return false;
}

static int host_commit_proof(MdSession *session, const uint8_t *proof, size_t len,
                             uint64_t deadline_ms, void *data) {
    HostCtx *ctx = data;
    if (!ctx->access) {
        uint64_t now_ms = (uint64_t)md_now_ms();
        return now_ms < deadline_ms ? md_session_consume_binding(session, proof, len, now_ms) : -1;
    }
    HostBindingCommit work = {.ctx=ctx,.proof=proof,.proof_len=len,.deadline_ms=deadline_ms};
    return host_binding_commit(&work) ? 0 : -1;
}

/* Called with no client_mu: capture maps points with input_mu -> client_mu.
 * A native release failure fences further admissions; backend shutdown makes
 * the final release attempt. No grant is needed to undo our own injections. */
static void host_release_input(HostCtx *ctx) {
    if (ctx->sync.input_mu) pthread_mutex_lock(ctx->sync.input_mu);
    if (md_input_release_held(ctx->input) < 0) {
        fprintf(stderr, "host: native input release failed; stopping host\n");
        atomic_store(&ctx->input_release_failed, true);
        g_running = 0;
    }
    if (ctx->sync.input_mu) pthread_mutex_unlock(ctx->sync.input_mu);
}

/* Grant loss can arrive while the stream thread is in a native call.
 * Serialize the setting lease independently of tree, input and writer locks. */
static MdDesktopAccessStatus host_desktop_access(HostCtx *ctx, bool bound) {
    pthread_mutex_lock(&ctx->desktop_access_mu);
    bool agent = bound && host_policy_permit(ctx, MD_CAP_AGENT);
    if (agent != ctx->desktop_access.active) {
        md_desktop_access_update(&ctx->desktop_access, agent ? MD_CAP_AGENT : 0);
        if (agent && !host_policy_permit(ctx, MD_CAP_AGENT))
            md_desktop_access_update(&ctx->desktop_access, 0);
        if (ctx->access) md_host_access_desktop(ctx->access, ctx->desktop_access.status);
    }
    MdDesktopAccessStatus status = ctx->desktop_access.status;
    pthread_mutex_unlock(&ctx->desktop_access_mu);
    return status;
}

/* Projection broadcasts the access condition without touching the socket.
 * The watcher interrupts legacy/invalid candidates, including during proof
 * or ACK I/O. A bound opt-in removal instead lets the writer send after ACK. */
static void host_file_revoke_binding(HostCtx *, uint32_t);

static void *host_watch_connection_policy(void *data) {
    HostCtx *ctx = data;
    MdHostGrantUpdate update;
    uint64_t revision = 0, availability_revision = 0;
    while (md_host_access_wait_grants(ctx->access, ctx->pending_req.request_id, revision,
                                      &availability_revision, &ctx->policy_wait_done, &update)) {
        /* The serve loop drains an explicit shutdown after capture. An
         * independent role/grant revocation must still close immediately. */
        if (atomic_load(&ctx->capture_stopping)) break;
        if (!(update.grants.granted & MD_CAP_INPUT)) host_release_input(ctx);
        if (!update.grants.granted && !update.send_end)
            md_stream_close_because(ctx->policy_stream, "host access policy removed every grant");
        pthread_mutex_lock(&ctx->client_mu);
        host_file_revoke_binding(ctx, update.grants.features);
        if (!(update.grants.granted & MD_CAP_MONITOR) && ctx->output_pending) {
            ctx->output_pending = false;
            ctx->output_revision++;
            pthread_cond_broadcast(&ctx->capture_control_cv);
        }
#ifdef HAVE_HOST_PTY
        if (!(update.grants.features & MD_FEATURE_SHELL)) host_pty_revoke_binding(ctx);
#endif
        if (ctx->writer.started) pthread_cond_signal(&ctx->writer.ready);
        pthread_mutex_unlock(&ctx->client_mu);
        if (!(update.grants.granted & MD_CAP_AGENT)) host_desktop_access(ctx, false);
        if (!update.grants.granted) break;
        revision = update.grants.revision;
    }
    return NULL;
}

static void host_stop_policy_watch(HostCtx *ctx) {
    if (!ctx->policy_stream) return;
    md_host_access_cancel_wait(ctx->access, &ctx->policy_wait_done);
    pthread_join(ctx->policy_thread, NULL);
    ctx->policy_stream = NULL;
}

static int host_bind_candidate(HostCtx *ctx, MdStream *candidate) {
    if (ctx->client || (ctx->access &&
        !md_host_access_valid(ctx->access, ctx->pending_req.request_id))) {
        md_stream_close(candidate);
        return -1;
    }
    if (!host_fips_peer_expected(ctx, md_stream_peer(candidate))) {
        fprintf(stderr, "host: FIPS node %.12s... is not the node the session request named\n",
                md_stream_peer(candidate));
        md_stream_close(candidate);
        return -1;
    }
    if (ctx->access) {
        ctx->policy_stream = candidate;
        ctx->policy_wait_done = false;
        if (pthread_create(&ctx->policy_thread, NULL, host_watch_connection_policy, ctx)) {
            ctx->policy_stream = NULL;
            md_stream_close(candidate);
            return -1;
        }
    }
    int rc = md_stream_accept_binding_commit(candidate, ctx->session, host_commit_proof, ctx);
    if (!rc) MD_PERF_MARK(session_bind);
    MdHostGrantUpdate update = host_grant_update(ctx);
    if (rc || !host_running() || (!update.grants.granted && !update.send_end)) {
        host_stop_policy_watch(ctx);
        md_stream_close(candidate);
        return -1;
    }
    return 0;
}

static MdAgentTreeJob *host_send_initial_tree(HostCtx *ctx) {
    return ctx->agent && host_policy_permit(ctx, MD_CAP_AGENT) &&
        md_stream_has_capability(ctx->client, MD_CAP_AGENT)
        ? md_agent_tree_start(ctx->agent) : NULL;
}

/* ── Handle incoming packets from client ─────────────────────── */

typedef void (*HostFeatureHandler)(HostCtx *, const MdFeatureFrame *,
                                  MdFeatureOperation *, const cJSON *, MdFeatureAdmission);
/* Handlers run under client_mu and must not block. */
#ifdef MD_HAVE_SCREENSHOT
static void host_screenshot_feature(HostCtx *, const MdFeatureFrame *, MdFeatureOperation *,
                                    const cJSON *, MdFeatureAdmission);
#endif
#ifdef HAVE_HOST_PTY
static void host_handle_pty(HostCtx *, const MdFeatureFrame *, MdFeatureOperation *,
                            const cJSON *, MdFeatureAdmission);
#endif
static void host_file_receive(HostCtx *, const MdFeatureFrame *, MdFeatureOperation *,
                              const cJSON *, MdFeatureAdmission);
#ifdef MD_HAVE_HOST_AUDIO
static void host_audio_live_feature(HostCtx *, const MdFeatureFrame *, MdFeatureOperation *,
                                    const cJSON *, MdFeatureAdmission);
#endif
static const HostFeatureHandler host_feature_handlers[MD_WIRE_FEATURE_END] = {
    [MD_WIRE_FILES_READ] = host_file_receive,
    [MD_WIRE_FILES_WRITE] = host_file_receive,
#ifdef MD_HAVE_SCREENSHOT
    [MD_WIRE_SCREENSHOT] = host_screenshot_feature,
#endif
#ifdef HAVE_HOST_PTY
    [MD_WIRE_SHELL] = host_handle_pty,
#endif
#ifdef MD_HAVE_HOST_AUDIO
    [MD_WIRE_AUDIO_LIVE] = host_audio_live_feature,
#endif
    [0] = NULL
};

/* client_mu held; unlike control, pressure on this queue is local. */
static bool host_enqueue_feature(HostCtx *ctx, const MdFeatureFrame *frame, uint32_t epoch,
                                 MdFeatureSendClass send_class) {
    HostWriter *w = &ctx->writer;
    uint32_t bit = md_feature_grant(frame->feature);
    if (send_class != MD_SEND_TERMINAL && send_class != MD_SEND_REFUSAL && ctx->services &&
        (atomic_load(&ctx->services->disarmed) & bit)) return false;
    if (!w->started || w->close_pending || !ctx->client || epoch != ctx->control_epoch || !host_running() ||
        !(ctx->session->features & host_grant_update(ctx).grants.features & bit) ||
        !md_feature_queue_push(&w->feature, frame, MD_FEATURE_HOST, epoch,
                               send_class, md_monotonic_ns()))
        return false;
    if (frame->operation_id == ctx->clipboard_files.watch ||
        frame->operation_id == ctx->clipboard_files.upload)
        md_feature_queue_require(&w->feature, frame->operation_id, MD_CAP_CLIPBOARD);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->file_ops[i].clipboard && ctx->file_ops[i].id == frame->operation_id)
            md_feature_queue_require(&w->feature, frame->operation_id, MD_CAP_CLIPBOARD);
    if (w->waiting) pthread_cond_signal(&w->ready);
    return true;
}

#ifdef HAVE_HOST_PTY
static bool host_pty_send(void *data, const MdFeatureFrame *frame, MdFeatureSendClass kind,
                          bool discard_queued) {
    HostCtx *ctx = data;
    if (discard_queued) md_feature_queue_cancel_for_replacement(&ctx->writer.feature, frame->operation_id);
    return host_enqueue_feature(ctx, frame, ctx->control_epoch, kind);
}

static void host_handle_pty(HostCtx *ctx, const MdFeatureFrame *f, MdFeatureOperation *op,
                            const cJSON *json, MdFeatureAdmission admission) {
    host_pty_stream_receive(host_ctx_pty(ctx), ctx->control_epoch, ctx->pending_client_pk,
        f, op, json, admission, host_pty_send, ctx);
}
#endif

/* The admission reservation makes this independent of queue pressure.
 * A disconnected or no-longer-authorized peer must not receive the reply. */
static void host_finish_feature(HostCtx *ctx, const MdFeatureFrame *state,
                                MdFeatureOperation *op) {
    host_enqueue_feature(ctx, state, ctx->control_epoch, MD_SEND_TERMINAL);
    host_retire_feature(ctx, op);
}

#ifdef MD_HAVE_HOST_AUDIO
static void host_audio_live_finish(HostCtx *ctx, MdFeatureOperation *op, const char *body) {
    md_feature_queue_cancel(&ctx->writer.feature, op->id);
    MdFeatureFrame state = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_STATE,
        .operation_id = op->id, .body = (const uint8_t *)body, .body_len = strlen(body)};
    host_finish_feature(ctx, &state, op);
}

static void host_audio_live_sink(void *data, const HostAudioPacket *packet) {
    HostCtx *ctx = data;
    pthread_mutex_lock(&ctx->client_mu);
    MdFeatureOperation *op = ctx->audio_live.op;
    if (op && packet->subscription == ctx->audio_live.id &&
        host_audio_live_current(ctx->services->audio.instance, packet->generation, packet->subscription)) {
        ctx->audio_live.generation = packet->generation;
        MdFeatureFlow *flow = &op->flow[MD_FEATURE_HOST];
        MdFeatureFlow next = *flow;
        uint8_t body[MD_FEATURE_AUDIO_HEADER + HOST_AUDIO_PACKET_LIMIT];
        uint64_t stamp = packet->capture_ns | (packet->discontinuity ? MD_FEATURE_AUDIO_RESET : 0);
        for (unsigned i = 0; i < MD_FEATURE_AUDIO_HEADER; ++i) body[i] = (uint8_t)(stamp >> (8*i));
        memcpy(body + MD_FEATURE_AUDIO_HEADER, packet->data, packet->size);
        MdFeatureFrame frame = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_DATA,
            .operation_id = op->id, .position = flow->next, .body = body,
            .body_len = MD_FEATURE_AUDIO_HEADER + packet->size};
        if (md_feature_data(&next, true, frame.position, frame.body_len) &&
            host_enqueue_feature(ctx, &frame, ctx->audio_live.epoch, MD_SEND_PROGRESS)) {
            *flow = next;
            ctx->audio_live.deadline = md_monotonic_ns() + UINT64_C(2000000000);
        }
    }
    pthread_mutex_unlock(&ctx->client_mu);
}

static void host_audio_live_feature(HostCtx *ctx, const MdFeatureFrame *frame,
                                   MdFeatureOperation *op, const cJSON *json,
                                   MdFeatureAdmission admission) {
    if (admission == MD_FEATURE_CANCELLED) {
        if (ctx->audio_live.op && !ctx->audio_live.op->id) host_audio_live_detach(ctx);
        return;
    }
    if (frame->kind != MD_FEATURE_START) {
        if (frame->kind != MD_FEATURE_CREDIT || frame->position > ctx->audio_live.sent)
            host_audio_live_finish(ctx, op, "{\"error\":\"flow_control\"}");
        return;
    }
    HostAudio *source = ctx->services ? ctx->services->audio.instance : NULL;
    const char *error = NULL;
    if (!md_feature_json_fields(json, NULL, 0)) error = "{\"error\":\"invalid_args\"}";
    else if (ctx->audio_live.op) error = "{\"error\":\"busy\"}";
    else if (!source) error = "{\"error\":\"unavailable\"}";
    else {
        HostOperationOwner owner = {.kind = HOST_OWNER_VIEWER,
            .generation = atomic_load(&ctx->services->generation)};
        snprintf(owner.id.viewer.session, sizeof(owner.id.viewer.session), "%s", ctx->session->session_id);
        snprintf(owner.id.viewer.peer, sizeof(owner.id.viewer.peer), "%.64s", ctx->session->peer_npub);
        uint64_t id = 0;
        /* On a half-Mbit A/V path, spend less of the link on live Opus so
         * its 20 ms packets can still interleave with a long IDR train. */
        uint32_t audio_bitrate = ctx->session->video_chunks && ctx->quality.bitrate &&
            ctx->quality.bitrate <= 500000 ? 64000 : 0;
        HostAudioResult result = host_audio_live_begin(source, &owner,
            host_grant_update(ctx).grants.features, audio_bitrate, host_audio_live_sink, ctx, &id);
        if (result != HOST_AUDIO_OK) error = "{\"error\":\"unavailable\"}";
        else {
            ctx->audio_live.op = op;
            ctx->audio_live.owner = owner;
            ctx->audio_live.id = id;
            ctx->audio_live.epoch = ctx->control_epoch;
            ctx->audio_live.deadline = md_monotonic_ns() + UINT64_C(2000000000);
            op->audio_credit_window = ctx->audio_credit_window;
            const char *ready = op->audio_credit_window
                ? "{\"status\":\"ready\",\"audio_credit_window\":true}"
                : "{\"status\":\"ready\"}";
            MdFeatureFrame state = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_STATE,
                .operation_id = op->id, .body = (const uint8_t *)ready, .body_len = strlen(ready)};
            if (host_enqueue_feature(ctx, &state, ctx->control_epoch, MD_SEND_ORDERED))
                op->opened = true;
            else error = "{\"error\":\"unavailable\"}";
        }
    }
    if (error) host_audio_live_finish(ctx, op, error);
}

static void host_audio_live_pump(HostCtx *ctx) {
    pthread_mutex_lock(&ctx->client_mu);
    MdFeatureOperation *op = ctx->audio_live.op;
    if (op && (!(host_grant_update(ctx).grants.features & MD_FEATURE_AUDIO_LIVE) ||
        ctx->audio_live.epoch != ctx->control_epoch ||
        !(host_audio_ready(ctx->services) & MD_FEATURE_AUDIO_LIVE) ||
        md_monotonic_ns() >= ctx->audio_live.deadline))
        host_audio_live_finish(ctx, op, "{\"error\":\"interrupted\"}");
    pthread_mutex_unlock(&ctx->client_mu);
}
#endif

#ifdef MD_HAVE_SCREENSHOT
static bool host_screenshot_cancelled(void *data) {
    HostCtx *ctx = data;
    return atomic_load(&ctx->screenshot.cancelled) || !host_running() ||
        md_monotonic_ns() >= ctx->screenshot.work_deadline ||
        !(host_grant_update(ctx).grants.features & MD_FEATURE_SCREENSHOT);
}

static void *host_screenshot_work(void *data) {
    HostCtx *ctx = data;
    MdMcpCode code = host_screenshot_cancelled(ctx) ? MD_MCP_CANCELLED :
        host_screenshot_service_reserve(ctx->screenshot_service);
    if (!code) {
        code = host_screenshot_service_capture(ctx->screenshot_service,
            NULL, 0, host_screenshot_cancelled, ctx, &ctx->screenshot.image);
        host_screenshot_service_release(ctx->screenshot_service);
    }
    ctx->screenshot.code = code;
    if (md_monotonic_ns() >= ctx->screenshot.work_deadline)
        ctx->screenshot.code = MD_MCP_TIMEOUT;
    atomic_store(&ctx->screenshot.done, true);
    return NULL;
}

/* Called after retiring the operations under client_mu. */
static void host_screenshot_drain(HostCtx *ctx) {
    if (!ctx->screenshot.started) return;
    pthread_join(ctx->screenshot.thread, NULL);
    pthread_mutex_lock(&ctx->client_mu);
    ctx->screenshot.started = false;
    host_screenshot_detach(ctx);
    pthread_mutex_unlock(&ctx->client_mu);
}

/* client_mu held; purge unsent bytes before an error or cancellation. */
static void host_screenshot_finish(HostCtx *ctx, const char *body, bool purge) {
    MdFeatureOperation *op = ctx->screenshot.op;
    if (purge) md_feature_queue_cancel(&ctx->writer.feature, op->id);
    if (body) {
        MdFeatureFrame state = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_STATE,
            .operation_id = op->id, .body = (const uint8_t *)body, .body_len = strlen(body)};
        host_finish_feature(ctx, &state, op);
    } else host_retire_feature(ctx, op);
}

static const char *host_screenshot_error(MdMcpCode code) {
    switch (code) {
    case MD_MCP_TIMEOUT: return "{\"error\":\"timeout\"}";
    case MD_MCP_BUSY: return "{\"error\":\"busy\"}";
    case MD_MCP_TOO_LARGE: return "{\"error\":\"too_large\"}";
    case MD_MCP_SOURCE_LOST:
    case MD_MCP_STALE_GEOMETRY: return "{\"error\":\"source_lost\"}";
    default: return "{\"error\":\"unavailable\"}";
    }
}

static char *host_screenshot_state(const HostScreenshot *image, bool ready) {
    cJSON *metadata = host_screenshot_metadata(image, ready);
    bool ok = ready ? cJSON_AddStringToObject(metadata, "status", "ready") &&
                      cJSON_AddNumberToObject(metadata, "length", (double)image->png_size)
                    : cJSON_AddStringToObject(metadata, "error", "too_large") != NULL;
    char *body = ok ? cJSON_PrintUnformatted(metadata) : NULL;
    cJSON_Delete(metadata);
    return body;
}

static void host_screenshot_feature(HostCtx *ctx, const MdFeatureFrame *frame,
                                    MdFeatureOperation *op, const cJSON *json,
                                    MdFeatureAdmission admission) {
    if (admission == MD_FEATURE_CANCELLED) {
        /* Admission already retired the slot; no one can reuse it under this lock. */
        if (ctx->screenshot.op && !ctx->screenshot.op->id) host_screenshot_detach(ctx);
    } else if (frame->kind == MD_FEATURE_START &&
               (admission == MD_FEATURE_DISPATCH || admission == MD_FEATURE_BUSY)) {
        const char *error = NULL;
        if (admission == MD_FEATURE_BUSY) error = host_screenshot_error(MD_MCP_BUSY);
        else if (!md_feature_json_fields(json, NULL, 0)) error = "{\"error\":\"invalid_args\"}";
        else if (ctx->screenshot.op || ctx->screenshot.started) error = host_screenshot_error(MD_MCP_BUSY);
        else if (!host_screenshot_service_generation(ctx->screenshot_service))
            error = host_screenshot_error(MD_MCP_UNAVAILABLE);
        else {
            atomic_store(&ctx->screenshot.done, false);
            ctx->screenshot.sent = 0;
            ctx->screenshot.op = op;
            ctx->screenshot.work_deadline = md_monotonic_ns() + UINT64_C(2000000000);
        }
        if (error) {
            MdFeatureFrame state = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_STATE,
                .operation_id = frame->operation_id, .body = (const uint8_t *)error, .body_len = strlen(error)};
            if (op) host_finish_feature(ctx, &state, op);
            else host_enqueue_feature(ctx, &state, ctx->control_epoch, MD_SEND_REFUSAL);
        }
    }
}

static void host_screenshot_pump(HostCtx *ctx) {
    /* Only the serve loop starts or joins workers. Local Stop may detach
     * the operation while either is outside the lock. */
    pthread_mutex_lock(&ctx->client_mu);
    if (ctx->screenshot.started && atomic_load(&ctx->screenshot.done)) {
        pthread_mutex_unlock(&ctx->client_mu);
        pthread_join(ctx->screenshot.thread, NULL);
        pthread_mutex_lock(&ctx->client_mu);
        ctx->screenshot.started = false;
        if (!ctx->screenshot.op) host_screenshot_detach(ctx);
    } else if (ctx->screenshot.op && !ctx->screenshot.started &&
               !atomic_load(&ctx->screenshot.done)) {
        atomic_store(&ctx->screenshot.cancelled, false);
        ctx->screenshot.started = true;
        pthread_mutex_unlock(&ctx->client_mu);
        if (pthread_create(&ctx->screenshot.thread, NULL, host_screenshot_work, ctx)) {
            pthread_mutex_lock(&ctx->client_mu);
            ctx->screenshot.started = false;
            if (ctx->screenshot.op)
                host_screenshot_finish(ctx, host_screenshot_error(MD_MCP_UNAVAILABLE), true);
            pthread_mutex_unlock(&ctx->client_mu);
        }
        return;
    }
    MdFeatureOperation *op = ctx->screenshot.op;
    HostScreenshot *image = &ctx->screenshot.image;
    uint64_t now = md_monotonic_ns();
    if (!op) goto done;
    if (!(host_grant_update(ctx).grants.features & MD_FEATURE_SCREENSHOT))
        host_screenshot_finish(ctx, NULL, true);
    else if (ctx->screenshot.started) {
        if (now >= ctx->screenshot.work_deadline)
            host_screenshot_finish(ctx, "{\"error\":\"timeout\"}", true);
    } else if (ctx->screenshot.code) {
        char *oversized = ctx->screenshot.code == MD_MCP_TOO_LARGE
            ? host_screenshot_state(image, false) : NULL;
        host_screenshot_finish(ctx, oversized ? oversized : host_screenshot_error(ctx->screenshot.code), true);
        cJSON_free(oversized);
    } else if (image->generation != host_screenshot_service_generation(ctx->screenshot_service)) {
        host_screenshot_finish(ctx, host_screenshot_error(MD_MCP_SOURCE_LOST), true);
    } else if (!op->opened) {
        char *body = host_screenshot_state(image, true);
        MdFeatureFrame state = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_STATE,
            .operation_id = op->id, .body = (const uint8_t *)body, .body_len = body ? strlen(body) : 0};
        bool queued = body && host_enqueue_feature(ctx, &state, ctx->control_epoch, MD_SEND_ORDERED);
        cJSON_free(body);
        if (queued) {
            op->opened = true;
            ctx->screenshot.generation = image->generation;
            ctx->screenshot.sent = 0;
            ctx->screenshot.stall_deadline = md_feature_stall_deadline(MD_WIRE_SCREENSHOT, now);
        } else if (now >= md_feature_stall_deadline(MD_WIRE_SCREENSHOT, ctx->screenshot.work_deadline))
            host_screenshot_finish(ctx, "{\"error\":\"timeout\"}", true);
    } else {
        MdFeatureFlow *flow = &op->flow[MD_FEATURE_HOST];
        if (now >= ctx->screenshot.stall_deadline)
            host_screenshot_finish(ctx, "{\"error\":\"timeout\"}", true);
        else if (flow->consumed == image->png_size)
            host_screenshot_finish(ctx, "{\"status\":\"closed\"}", false);
        else if (flow->next < image->png_size && flow->next < flow->cap) {
            size_t len = image->png_size - flow->next;
            if (len > MD_FEATURE_DATA_MAX) len = MD_FEATURE_DATA_MAX;
            if (len > flow->cap - flow->next) len = flow->cap - flow->next;
            MdFeatureFrame data = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_DATA,
                .operation_id = op->id, .position = flow->next,
                .body = image->png + flow->next, .body_len = len};
            if (host_enqueue_feature(ctx, &data, ctx->control_epoch, MD_SEND_PROGRESS)) {
                flow->next += len;
                ctx->screenshot.stall_deadline = md_feature_stall_deadline(MD_WIRE_SCREENSHOT, now);
            }
        }
    }
done:
    pthread_mutex_unlock(&ctx->client_mu);
}
#endif

/* The worker owns a reference to this grant projection, never HostCtx. */
static bool host_file_read_valid(void *data) {
    return atomic_load(&((HostFileBinding *)data)->features) & MD_FEATURE_FILES_READ;
}

static bool host_file_write_valid(void *data) {
    return atomic_load(&((HostFileBinding *)data)->features) & MD_FEATURE_FILES_WRITE;
}

static HostFileBinding *host_file_binding(HostCtx *ctx) {
    if (ctx->file_binding) return ctx->file_binding;
    HostFileBinding *b = malloc(sizeof(*b));
    if (!b) return NULL;
    atomic_init(&b->refs,1);
    atomic_init(&b->caps,host_grant_update(ctx).grants.granted);
    atomic_init(&b->features, ctx->session->features & ~atomic_load(&ctx->services->disarmed));
    if (ctx->access && !md_host_access_watch_binding_features(ctx->access,ctx->pending_req.request_id,
            host_file_binding_project,b)) {
        free(b);
        return NULL;
    }
    ctx->file_binding = b;
    return b;
}

static void host_file_terminal(HostCtx *ctx, MdFeatureOperation *op, MdMcpCode code,
                               const HostFileResult *r) {
    char body[160], hash[65] = "";
    if (r && r->has_receipt)
        for (size_t i = 0; i < 32; ++i) snprintf(hash + i*2, 3, "%02x", r->sha256[i]);
    if (code) {
        snprintf(body, sizeof(body), "{\"error\":\"%s\",\"published\":%s}",
                 md_mcp_code_name(code), r && r->published ? "true" : "false");
        md_feature_queue_cancel(&ctx->writer.feature, op->id);
    } else {
        snprintf(body, sizeof(body), "{\"status\":\"complete\",\"sha256\":\"%s\"}", hash);
    }
    MdFeatureFrame state = {.feature = op->feature, .kind = MD_FEATURE_STATE,
        .operation_id = op->id, .body = (const uint8_t *)body, .body_len = strlen(body)};
    host_finish_feature(ctx, &state, op);
}

/* The worker accepts one write at a time. Stage credited DATA that arrives
 * while it is busy; only advance the credit position after worker commit. */
static bool host_file_stage_data(HostCtx *ctx, size_t slot, const MdFeatureFrame *frame) {
    size_t len = ctx->file_ops[slot].write_pending_len;
    if (frame->body_len > MD_FEATURE_BYTE_WINDOW - len) return false;
    if (!ctx->file_ops[slot].write_pending) {
        ctx->file_ops[slot].write_pending = malloc(MD_FEATURE_BYTE_WINDOW);
        if (!ctx->file_ops[slot].write_pending) return false;
    }
    memcpy(ctx->file_ops[slot].write_pending + len, frame->body, frame->body_len);
    ctx->file_ops[slot].write_pending_len += frame->body_len;
    return true;
}

static void host_file_upload_credit(HostCtx *ctx, MdFeatureOperation *op, const HostFileResult *r) {
    MdFeatureFlow *flow = &op->flow[MD_FEATURE_VIEWER];
    uint32_t limit = ctx->file_credit_window ? MD_FEATURE_BYTE_WINDOW : MD_FEATURE_DATA_MAX;
    MdFeatureFrame credit = {.feature = op->feature, .kind = MD_FEATURE_CREDIT,
        .operation_id = op->id, .position = r->next_offset};
    if (!md_feature_file_credit(flow, r->next_offset, r->size, limit, &credit.value)) return;
    /* Charge only newly granted bytes; the old outstanding credit was paid for. */
    size_t added = (size_t)(credit.position + credit.value - flow->cap);
    MdFeatureFileBucket budget = ctx->writer.files;
    if (md_feature_file_take(&budget, added, md_monotonic_ns(), NULL) &&
        host_enqueue_feature(ctx, &credit, ctx->control_epoch, MD_SEND_PROGRESS)) {
        ctx->writer.files = budget;
        md_feature_credit(flow, false, credit.position, credit.value);
    }
}

#include "clipboard_files_stream.inc"

static void host_file_receive(HostCtx *ctx, const MdFeatureFrame *frame, MdFeatureOperation *op,
                              const cJSON *json, MdFeatureAdmission admission) {
    if (admission == MD_FEATURE_CANCELLED) {
        host_clipboard_cancel_entry(ctx, frame);
        host_file_detach(ctx, frame->operation_id, frame->feature);
        return;
    }
    if (!op) {
        static const uint8_t busy[] = "{\"error\":\"busy\"}";
        MdFeatureFrame state = {.feature = frame->feature, .kind = MD_FEATURE_STATE,
            .operation_id = frame->operation_id, .body = busy, .body_len = sizeof(busy)-1};
        host_enqueue_feature(ctx, &state, ctx->control_epoch, MD_SEND_REFUSAL);
        return;
    }
    if (host_clipboard_receive(ctx, frame, op, json, admission)) return;
    if (admission == MD_FEATURE_FLOW_ERROR || frame->kind == MD_FEATURE_COMMAND) {
        host_file_terminal(ctx, op, MD_MCP_OFFSET_CONFLICT, NULL);
        return;
    }
    if (op->service_error || frame->kind == MD_FEATURE_CREDIT) return;
    HostFiles *files = ctx->services ? host_services_files(ctx->services) : NULL;
    if (!files) { host_file_terminal(ctx, op, MD_MCP_UNAVAILABLE, NULL); return; }
    HostOperationOwner owner = host_file_owner(ctx);
    bool write = frame->feature == MD_WIRE_FILES_WRITE;
    size_t index = (size_t)(op - ctx->feature_ops.active);
    HostFileResult r;
    if (frame->kind == MD_FEATURE_START) {
        const char *const keys[] = {"root", "path", "size"};
        cJSON *root = cJSON_GetObjectItemCaseSensitive(json, "root");
        cJSON *path = cJSON_GetObjectItemCaseSensitive(json, "path");
        cJSON *n = cJSON_GetObjectItemCaseSensitive(json, "size");
        if (!md_mcp_args_exact(json, keys, write ? 3 : 2, write ? 3 : 2) ||
            !cJSON_IsString(root) || !cJSON_IsString(path) ||
            (write && (!cJSON_IsNumber(n) || !(n->valuedouble >= 0 &&
                n->valuedouble <= HOST_FILE_STREAM_MAX) || n->valuedouble != (uint64_t)n->valuedouble))) {
            host_file_terminal(ctx, op, MD_MCP_INVALID_ARGS, NULL);
            return;
        }
        HostFileSpec spec = {.direction = write ? HOST_FILE_WRITE : HOST_FILE_READ,
            .root = root->valuestring, .path = path->valuestring, .path_len = strlen(path->valuestring),
            .size = write ? (uint64_t)n->valuedouble : 0};
        HostFileBinding *binding = host_file_binding(ctx);
        if (!binding) { host_file_terminal(ctx, op, MD_MCP_UNAVAILABLE, NULL); return; }
        HostFileLease lease = {binding, write ? host_file_write_valid : host_file_read_valid,
            host_file_binding_retain, host_file_binding_release};
        r = host_files_begin(files, &owner, lease, &spec);
        /* No matching write root: report it the same way for unknown and
         * export-only IDs, without disclosing whether an export exists.
         * A missing download file is resolved later by the worker. */
        if (write && r.code == MD_MCP_NOT_FOUND) r.code = MD_MCP_ROOT_NOT_WRITABLE;
        if (!r.code) {
            ctx->file_ops[index].id = op->id;
            memcpy(ctx->file_ops[index].handle, r.handle, sizeof(r.handle));
        }
    } else if (write && frame->kind == MD_FEATURE_DATA && ctx->file_credit_window) {
        if (!host_file_stage_data(ctx, index, frame)) host_file_terminal(ctx, op, MD_MCP_IO_ERROR, NULL);
        return;
    } else if (write && frame->kind == MD_FEATURE_DATA &&
               op->flow[MD_FEATURE_VIEWER].next == op->flow[MD_FEATURE_VIEWER].cap) {
        r = host_files_write(files, &owner, ctx->file_ops[index].handle, frame->position,
                             frame->body, frame->body_len);
    } else {
        host_file_terminal(ctx, op, MD_MCP_OFFSET_CONFLICT, NULL);
        return;
    }
    if (r.code) host_file_terminal(ctx, op, r.code, &r);
    host_file_result_clear(&r);
}

static void host_file_revoke_binding(HostCtx *ctx, uint32_t current) {
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ctx->feature_ops.active[i];
        if (op->id && host_file_feature_kind(op->feature) && !(md_feature_grant(op->feature) & current)) {
            md_feature_queue_cancel(&ctx->writer.feature, op->id);
            host_retire_feature(ctx, op);
        }
    }
}

static void host_file_pump(HostCtx *ctx) {
    pthread_mutex_lock(&ctx->client_mu);
    uint32_t current = host_grant_update(ctx).grants.features;
    host_file_revoke_binding(ctx, current);
    host_clipboard_pump(ctx);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ctx->feature_ops.active[i];
        if (!ctx->file_ops[i].id || op->id != ctx->file_ops[i].id) continue;
        if (ctx->file_ops[i].clipboard) continue;
        bool write = op->feature == MD_WIRE_FILES_WRITE;
        HostFiles *files = host_services_files(ctx->services);
        HostOperationOwner owner = host_file_owner(ctx);
        const char *handle = ctx->file_ops[i].handle;
        HostFileResult r = host_files_take(files, &owner, write ? HOST_FILE_WRITE : HOST_FILE_READ, handle);
        if (r.code || r.state == HOST_FILE_COMPLETE || r.state == HOST_FILE_CLOSED) {
            host_file_terminal(ctx, op, r.code ? r.code :
                (r.state == HOST_FILE_CLOSED ? MD_MCP_CANCELLED : MD_MCP_OK), &r);
        } else if (r.state == HOST_FILE_OPEN && !op->opened) {
            char body[80];
            snprintf(body, sizeof(body), "{\"status\":\"open\",\"size\":%llu}", (unsigned long long)r.size);
            MdFeatureFrame state = {.feature = op->feature, .kind = MD_FEATURE_STATE,
                .operation_id = op->id, .body = (const uint8_t *)body, .body_len = strlen(body)};
            op->opened = host_enqueue_feature(ctx, &state, ctx->control_epoch, MD_SEND_ORDERED);
        } else if (r.state == HOST_FILE_OPEN && write) {
            if (r.next_offset == r.size) {
                HostFileResult end = host_files_finish(files, &owner, HOST_FILE_WRITE, handle);
                if (end.code) host_file_terminal(ctx, op, end.code, &end);
                host_file_result_clear(&end);
            } else {
                host_file_upload_credit(ctx, op, &r);
                if (ctx->file_ops[i].write_pending_len) {
                    HostFileResult part = host_files_write(files, &owner, handle, r.next_offset,
                        ctx->file_ops[i].write_pending, ctx->file_ops[i].write_pending_len);
                    ctx->file_ops[i].write_pending_len = 0;
                    if (part.code) host_file_terminal(ctx, op, part.code, &part);
                    host_file_result_clear(&part);
                }
            }
        } else if (!write && op->opened) {
            MdFeatureFlow *flow = &op->flow[MD_FEATURE_HOST];
            size_t *want = &ctx->file_ops[i].read_request;
            if (r.eof && flow->consumed == r.size && !*want) {
                host_file_terminal(ctx, op, MD_MCP_OK, &r);
            } else if (*want || (r.state == HOST_FILE_OPEN && !r.eof &&
                        (flow->next < flow->cap || r.size == 0))) {
                if (!*want) {
                    uint64_t window = flow->cap - flow->next;
                    size_t chunk_limit = host_download_chunk_limit(ctx);
                    *want = r.size == 0 ? 1 : window < chunk_limit ? (size_t)window : chunk_limit;
                }
                HostFileResult chunk = host_files_read(files, &owner, handle, flow->next, *want);
                if (chunk.code) host_file_terminal(ctx, op, chunk.code, &chunk);
                else if (chunk.chunk) {
                    size_t len;
                    const uint8_t *bytes = host_file_chunk_data(chunk.chunk, &len);
                    MdFeatureFrame data = {.feature = op->feature, .kind = MD_FEATURE_DATA,
                        .operation_id = op->id, .position = flow->next, .body = bytes, .body_len = len};
                    if (!len || host_enqueue_feature(ctx, &data, ctx->control_epoch, MD_SEND_PROGRESS)) {
                        flow->next += len;
                        *want = 0;
                    }
                }
                host_file_result_clear(&chunk);
            }
        }
        host_file_result_clear(&r);
    }
    pthread_mutex_unlock(&ctx->client_mu);
}

static bool host_stop_stream_feature(void *data, uint32_t feature, uint64_t id) {
    HostCtx *ctx = data;
    bool stopped = false;
    pthread_mutex_lock(&ctx->client_mu);
    uint64_t wire_id = 0;
    if (feature == MD_FEATURE_SHELL && !id && (ctx->services->policy->enabled & feature)) {
        atomic_fetch_or(&ctx->services->disarmed, feature);
        if (ctx->services->access) md_host_access_remove_features(ctx->services->access, feature);
        if (ctx->writer.started) pthread_cond_signal(&ctx->writer.ready);
    }
    if (feature == MD_FEATURE_SHELL && id) {
        HostServiceSlot *slot = &ctx->services->pty;
        stopped = slot->instance && slot->stop_operation && slot->stop_operation(slot->instance,id,&wire_id);
        if (!wire_id) goto done;
    }
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ctx->feature_ops.active[i];
        if (!op->id || md_feature_grant(op->feature) != feature ||
            (id && (feature == MD_FEATURE_SHELL ? op->id != wire_id : op->local_activity != id))) continue;
        if (feature == MD_FEATURE_SHELL) {
            /* Purge immediately, independent of terminal serialization or
             * feature lane capacity. The pump retries the cancellation. */
            md_feature_queue_cancel_for_replacement(&ctx->writer.feature, op->id);
            op->terminal_queued = false;
            op->service_error = MD_MCP_CANCELLED;
            if (ctx->writer.started) pthread_cond_signal(&ctx->writer.ready);
            stopped = true;
            continue;
        }
        if (host_file_feature_kind(op->feature) && ctx->file_ops[i].id == op->id && !ctx->file_ops[i].clipboard) {
            md_feature_queue_cancel(&ctx->writer.feature, op->id);
            op->service_error = MD_MCP_STOPPED_BY_OWNER;
            HostOperationOwner owner = host_file_owner(ctx);
            HostFileResult r = host_files_stop_viewer(host_services_files(ctx->services), &owner,
                op->feature == MD_WIRE_FILES_WRITE ? HOST_FILE_WRITE : HOST_FILE_READ,
                ctx->file_ops[i].handle);
            host_file_result_clear(&r);
            stopped = true;
            continue;
        }
        static const uint8_t body[] = "{\"error\":\"cancelled\"}";
        MdFeatureFrame state = {.feature = op->feature, .kind = MD_FEATURE_STATE,
            .operation_id = op->id, .body = body, .body_len = sizeof(body)-1};
        md_feature_queue_cancel(&ctx->writer.feature, op->id);
        host_finish_feature(ctx, &state, op);
        stopped = true;
    }
done:
    pthread_mutex_unlock(&ctx->client_mu);
    return stopped;
}

static void host_handle_feature(HostCtx *ctx, const MdPacketHeader *hdr, const uint8_t *payload) {
    MdFeatureFrame frame;
    MdFeatureOperation *op;
    cJSON *json;
    pthread_mutex_lock(&ctx->client_mu);
    uint32_t current = host_grant_update(ctx).grants.features;
    uint32_t epoch = ctx->control_epoch;
    MdFeatureOperation previous = {0};
    bool decoded = md_feature_decode(&frame,payload,hdr->payload_len);
    if (decoded && frame.kind == MD_FEATURE_CANCEL)
        for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
            if (ctx->feature_ops.active[i].id == frame.operation_id) {
                previous = ctx->feature_ops.active[i];
                break;
            }
    uint32_t disarmed = ctx->services ? atomic_load(&ctx->services->disarmed) : 0;
    /* A valid START still consumes its ID when the service is stopped. It
     * must get a correlated refusal without reaching the service adapter. */
    if (!decoded || frame.kind != MD_FEATURE_START) current &= ~disarmed;
    MdFeatureAdmission result = md_feature_receive(&ctx->feature_ops, payload, hdr->payload_len,
        MD_FEATURE_VIEWER, ctx->session->features, current, &frame, &op, &json);
    if (result == MD_FEATURE_DISPATCH && frame.kind == MD_FEATURE_START &&
        !md_feature_queue_reserve(&ctx->writer.feature, frame.operation_id)) {
        md_feature_retire(op);
        op = NULL;
        result = MD_FEATURE_BUSY;
    }
    if (result == MD_FEATURE_CANCELLED)
        md_feature_queue_release(&ctx->writer.feature, frame.operation_id);
#ifdef MD_HAVE_SCREENSHOT
    if (op && ctx->screenshot.op == op && (result == MD_FEATURE_FLOW_ERROR ||
        (result == MD_FEATURE_DISPATCH && (frame.kind == MD_FEATURE_COMMAND ||
           (frame.kind == MD_FEATURE_CREDIT && frame.position > ctx->screenshot.sent))))) {
        host_screenshot_finish(ctx, "{\"error\":\"flow_control\"}", true);
        result = MD_FEATURE_DROP;
    }
#endif
    if (result == MD_FEATURE_CANCELLED || (result == MD_FEATURE_FLOW_ERROR && !(op && op->terminal_queued)))
        md_feature_queue_cancel(&ctx->writer.feature, frame.operation_id);
    if (result == MD_FEATURE_CANCELLED && previous.local_activity)
        host_services_op_finished(ctx->services,md_feature_grant(previous.feature),previous.local_activity,
                                  atomic_load(&ctx->services->generation));
    if ((result == MD_FEATURE_DISPATCH || result == MD_FEATURE_BUSY) &&
        frame.kind == MD_FEATURE_START && (disarmed & md_feature_grant(frame.feature))) {
        const char *body = frame.feature == MD_WIRE_SHELL ?
            "{\"state\":\"failed\",\"code\":\"disarmed\"}" : "{\"error\":\"unavailable\"}";
        MdFeatureFrame state = {.feature = frame.feature, .kind = MD_FEATURE_STATE,
            .operation_id = frame.operation_id, .body = (const uint8_t *)body, .body_len = strlen(body)};
        if (op) host_finish_feature(ctx, &state, op);
        else host_enqueue_feature(ctx, &state, epoch, MD_SEND_REFUSAL);
    } else if (result != MD_FEATURE_CLOSE && result != MD_FEATURE_DROP) {
        HostFeatureHandler handle = host_feature_handlers[frame.feature];
        if (handle && (frame.feature == MD_WIRE_SHELL || host_file_feature_kind(frame.feature) ||
                       result == MD_FEATURE_DISPATCH || result == MD_FEATURE_CANCELLED)) {
            /* The PTY slot owns status across both transports and cleanup. */
            if (ctx->services && frame.feature != MD_WIRE_SHELL && result == MD_FEATURE_DISPATCH &&
                frame.kind == MD_FEATURE_START && op && !host_clipboard_start_json(frame.feature, json)) {
                uint32_t feature = md_feature_grant(frame.feature);
                op->local_activity = ++ctx->next_feature_activity | (UINT64_C(1) << 63);
                HostFeatureOwner owner = host_feature_owner_viewer(ctx->pending_client_pk);
                host_services_op_started(ctx->services,feature,op->local_activity,
                    atomic_load(&ctx->services->generation),&owner,HOST_FEATURE_STREAM,
                    feature == MD_FEATURE_FILES_WRITE ? HOST_FEATURE_IN : HOST_FEATURE_OUT);
            }
            handle(ctx, &frame, op, json, result);
        }
        else if (result != MD_FEATURE_CANCELLED) {
            const char *body = result == MD_FEATURE_BUSY ? "{\"error\":\"busy\"}" :
                result == MD_FEATURE_FLOW_ERROR ? "{\"error\":\"flow_control\"}" :
                "{\"error\":\"unsupported\"}";
            MdFeatureFrame state = {.feature = frame.feature, .kind = MD_FEATURE_STATE,
                .operation_id = frame.operation_id, .body = (const uint8_t *)body, .body_len = strlen(body)};
            if (op) host_finish_feature(ctx, &state, op);
            else {
                /* One pending refusal, serviced independently of admitted
                 * operations. Drop excess START replies, not the connection. */
                host_enqueue_feature(ctx, &state, epoch, MD_SEND_REFUSAL);
            }
        }
    }
    pthread_mutex_unlock(&ctx->client_mu);
    if (result == MD_FEATURE_CLOSE)
        md_stream_close_because(ctx->client, "host rejected viewer %s %s frame (operation %llu): %s",
                                md_feature_wire_name(frame.feature), md_feature_kind_name(frame.kind),
                                (unsigned long long)frame.operation_id,
                                ctx->feature_ops.close_reason ? ctx->feature_ops.close_reason : "protocol violation");
    cJSON_Delete(json);
}

static void handle_client_packet(HostCtx *ctx, const MdPacketHeader *hdr,
                                 const uint8_t *payload) {
    /* Only the published, proven stream can dispatch. Rebinding is always a
     * protocol violation, even on the stream that consumed the token. */
    uint32_t needed = 0;
    if (hdr->type == MD_PKT_CLIPBOARD) needed=MD_CAP_CLIPBOARD;
    /* Each control operation checks its own independent capability below. */
    if (hdr->type == MD_PKT_INPUT) needed = MD_CAP_INPUT;
    if (hdr->type == MD_PKT_ACTION) needed = MD_CAP_AGENT | MD_CAP_INPUT;
    if (!host_policy_permit(ctx, 0)) return; /* watcher/writer owns policy close */
    if (hdr->type == MD_PKT_SESSION_INFO || hdr->type == MD_PKT_FEATURE_AVAILABILITY ||
        !md_stream_has_capability(ctx->client, needed)) {
        fprintf(stderr, "host: rejecting stream packet type=0x%02x: capability/proof violation\n",
                hdr->type);
        md_stream_close_because(ctx->client, "host rejected viewer packet type 0x%02x: not granted to this session",
                                hdr->type);
        return;
    }
    /* A packet authorized by the bind may already be in flight when a bit
     * is removed. Drop it, rather than killing an opted-in reduced session. */
    if (!host_policy_permit(ctx, needed)) return;
    switch (hdr->type) {
    case MD_PKT_FEATURE:
        host_handle_feature(ctx, hdr, payload);
        break;
    case MD_PKT_CLIPBOARD:
        if (md_clipboard_receive(ctx->clipboard,payload,hdr->payload_len)) {
            fprintf(stderr,"host: clipboard update rejected (direction, size, UTF-8 or platform error)\n");
            md_stream_close_because(ctx->client, "host rejected viewer clipboard update");
        } else fprintf(stderr,"host: clipboard received (%u bytes)\n",hdr->payload_len);
        break;
    case MD_PKT_SESSION_CONTROL: {
        if (!payload || !hdr->payload_len ||
            hdr->payload_len > MD_SESSION_JSON_MAX || memchr(payload, 0, hdr->payload_len)) {
            md_stream_close_because(ctx->client, "host rejected malformed viewer session control"); break;
        }
        char json[MD_SESSION_JSON_MAX + 1];
        memcpy(json, payload, hdr->payload_len); json[hdr->payload_len] = 0;
        cJSON *root = md_session_json_strings_safe(json) ? cJSON_ParseWithOpts(json, NULL, true) : NULL;
        cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
        if (cJSON_IsString(type) && !strcmp(type->valuestring,"monitor")) {
            cJSON *output=cJSON_GetObjectItemCaseSensitive(root,"output");
            pthread_mutex_lock(&ctx->client_mu);
            bool allowed=md_stream_has_capability(ctx->client,MD_CAP_MONITOR) &&
                cJSON_GetArraySize(root)==2 && cJSON_IsString(output) &&
                strlen(output->valuestring)<sizeof(ctx->desired_output) &&
                md_capture_output_id_valid(output->valuestring) && !strstr(json,"\\u0000");
            bool known=false;
            for (size_t i=0;allowed && i<ctx->outputs.count;i++)
                if (!strcmp(output->valuestring,ctx->outputs.items[i].id)) known=true;
            if (!allowed || !host_policy_permit(ctx, MD_CAP_MONITOR)) {
                pthread_mutex_unlock(&ctx->client_mu);
                if (!allowed) md_stream_close_because(ctx->client, "host rejected viewer monitor switch");
                cJSON_Delete(root);
                break;
            }
            if (!known || !ctx->outputs.switch_supported) {
                char *reply=md_session_outputs_json(&ctx->outputs,
                    "switch unavailable; Linux portal selection requires new local consent");
                if (reply) {
                    host_enqueue_control(ctx, MD_PKT_SESSION_STATE, MD_CAP_MONITOR, reply, strlen(reply));
                    free(reply);
                }
            } else {
                strcpy(ctx->desired_output,output->valuestring);
                ctx->output_revision++; ctx->output_pending=true;
            }
            pthread_mutex_unlock(&ctx->client_mu);
            cJSON_Delete(root); break;
        }
        MdQuality requested; bool present;
        if (!ctx->session->quality_present || !md_stream_has_capability(ctx->client,MD_CAP_VIDEO) ||
            !cJSON_IsObject(root) || cJSON_GetArraySize(root) != 2 ||
            !cJSON_IsString(type) || strcmp(type->valuestring, "quality") ||
            md_quality_read(root, &requested, &present) || !present) {
            cJSON_Delete(root);
            md_stream_close_because(ctx->client, "host rejected viewer session control");
            break;
        }
        pthread_mutex_lock(&ctx->client_mu);
        if (!host_policy_permit(ctx, MD_CAP_VIDEO)) {
            pthread_mutex_unlock(&ctx->client_mu);
            cJSON_Delete(root); break;
        }
        MdQuality next=md_quality_clamp(&requested,&ctx->quality_policy);
        uint32_t w,h;
        if (ctx->native_width && !md_capture_fit_size(ctx->native_width,ctx->native_height,
            next.max_width,next.max_height,&w,&h) && ((w&~1u)<2 || (h&~1u)<2)) {
            char *reply=md_quality_state(&ctx->quality,"resolution cap too small for current output aspect ratio");
            if (reply) {
                host_enqueue_control(ctx, MD_PKT_SESSION_STATE, MD_CAP_VIDEO, reply, strlen(reply));
                free(reply);
            }
            pthread_mutex_unlock(&ctx->client_mu);
            cJSON_Delete(root); break;
        }
        ctx->quality=next;
        ctx->quality_revision++;
        ctx->quality_state_pending = true;
        host_request_initial_frame(ctx);
        pthread_mutex_unlock(&ctx->client_mu);
        cJSON_Delete(root);
        break;
    }
    case MD_PKT_PING:
        /* Reply with pong */
        pthread_mutex_lock(&ctx->client_mu);
        host_enqueue_control(ctx, MD_PKT_PONG, 0, NULL, 0);
        pthread_mutex_unlock(&ctx->client_mu);
        break;

    case MD_PKT_PONG:
        md_stream_handle_pong(ctx->client, hdr);
        break;

    case MD_PKT_ACTION:
        if (ctx->agent) {
            char *update = NULL;
            bool is_delta;
            if (ctx->sync.input_mu) pthread_mutex_lock(ctx->sync.input_mu);
            if (host_policy_permit(ctx, MD_CAP_AGENT | MD_CAP_INPUT))
                md_agent_action_update(ctx->agent, payload, hdr->payload_len, &update, &is_delta);
            if (ctx->sync.input_mu) pthread_mutex_unlock(ctx->sync.input_mu);
            if (update) {
                pthread_mutex_lock(&ctx->client_mu);
                host_enqueue_control(ctx, is_delta ? MD_PKT_UI_TREE_DELTA : MD_PKT_UI_TREE,
                                     MD_CAP_AGENT | MD_CAP_INPUT, update, strlen(update));
                pthread_mutex_unlock(&ctx->client_mu);
                free(update);
            }
        } else {
            fprintf(stderr, "host: received action but no agent handler\n");
        }
        break;

    case MD_PKT_INPUT: {
        /* Raw human input from the video client. */
        if (!ctx->input || !payload || hdr->payload_len == 0)
            break;
        uint8_t kind = 0, button = 0;
        int16_t x = 0, y = 0;
        uint16_t tlen = 0, frame_w = 0, frame_h = 0;
        uint32_t frame_pkt_seq = 0;
        const char *text = NULL;
        if (md_input_event_unpack(payload, hdr->payload_len, &kind, &button,
                                  &x, &y, &text, &tlen,
                                  &frame_w, &frame_h, &frame_pkt_seq) != 0)
            break;
        bool edge = md_input_event_is_edge(kind);
        if (edge && !ctx->input_edges) break;
        if (edge && (kind == MD_INPUT_EV_BUTTON_DOWN || kind == MD_INPUT_EV_BUTTON_UP) &&
            (button < 1 || button > 3 || tlen)) break;
        /* Points are interpreted against the frame the client showed. A
         * release must still run if the tag is stale or no point was shown. */
        int px = 0, py = 0;
        bool point = false;
        int rc = 0;
        if (ctx->sync.input_mu) pthread_mutex_lock(ctx->sync.input_mu);
#ifdef MD_HAVE_SCREENSHOT
        if (ctx->services && host_policy_permit(ctx, MD_CAP_INPUT))
            host_computer_yield_input(ctx->services->computer.instance);
#endif
        if (kind == MD_INPUT_EV_MOVE || kind == MD_INPUT_EV_BUTTON ||
            kind == MD_INPUT_EV_BUTTON_DOWN || kind == MD_INPUT_EV_BUTTON_UP) {
            if (ctx->sync.geometry_mu) pthread_mutex_lock(ctx->sync.geometry_mu);
            point = host_capture_sync_map_point(&ctx->sync, frame_w, frame_h,
                        frame_pkt_seq, x, y, &px, &py) != HOST_POINT_DROPPED;
            if (ctx->sync.geometry_mu) pthread_mutex_unlock(ctx->sync.geometry_mu);
#ifdef MD_HAVE_PORTAL_INPUT
            if (ctx->portal_session)
                MD_LOG_D("pointer host: packet=%u frame=%ux%u wire=(%d,%d) mapped=%d point=(%d,%d)",
                         frame_pkt_seq, frame_w, frame_h, x, y, point, px, py);
#endif
            if (!point && kind != MD_INPUT_EV_BUTTON_UP) goto input_done;
        }
        if (!host_policy_permit(ctx, MD_CAP_INPUT)) goto input_done;
        switch (kind) {
        case MD_INPUT_EV_MOVE:
            md_input_mouse_move(ctx->input, px, py);
            break;
        case MD_INPUT_EV_BUTTON: {
            /* Wire buttons are 1=left, 2=middle, 3=right; md_input_click()
             * uses 0=left, 1=right, 2=middle. */
            int mb = (button == 2) ? 2 : (button == 3) ? 1 : 0;
            md_input_click(ctx->input, px, py, mb);
            break;
        }
        case MD_INPUT_EV_BUTTON_DOWN:
        case MD_INPUT_EV_BUTTON_UP: {
            const int mb = button == 2 ? MD_MOUSE_MIDDLE :
                           button == 3 ? MD_MOUSE_RIGHT : MD_MOUSE_LEFT;
            rc = kind == MD_INPUT_EV_BUTTON_DOWN ?
                md_input_button_down(ctx->input, px, py, mb) :
                md_input_button_up(ctx->input, mb, point, px, py);
            break;
        }
        case MD_INPUT_EV_KEY_DOWN:
        case MD_INPUT_EV_KEY_UP:
        case MD_INPUT_EV_KEY_REPEAT: {
            char key[32];
            if (button || !tlen || tlen >= sizeof(key) || memchr(text, 0, tlen)) break;
            memcpy(key, text, tlen);
            key[tlen] = 0;
            rc = kind == MD_INPUT_EV_KEY_REPEAT ? md_input_key_repeat(ctx->input, key) :
                 md_input_key_edge(ctx->input, key, kind == MD_INPUT_EV_KEY_DOWN);
            break;
        }
        case MD_INPUT_EV_WHEEL:
            md_input_scroll(ctx->input, x, y);
            break;
        case MD_INPUT_EV_KEY: {
            const char *keys[MD_INPUT_MAX_COMBO_KEYS];
            int kc = 0;
            if (button & 1) keys[kc++] = "ctrl";
            if (button & 2) keys[kc++] = "shift";
            if (button & 4) keys[kc++] = "alt";
            if (button & 8) keys[kc++] = "super";
            char namez[64];
            size_t nl = tlen < sizeof(namez) - 1 ? tlen : sizeof(namez) - 1;
            if (text) memcpy(namez, text, nl);
            namez[nl] = '\0';
            if (kc < MD_INPUT_MAX_COMBO_KEYS && nl > 0) {
                keys[kc++] = namez;
                md_input_key_combo(ctx->input, keys, kc);
            }
            break;
        }
        case MD_INPUT_EV_TEXT: {
            char txt[MD_INPUT_EVENT_MAX_TEXT + 1];
            size_t tl = tlen < sizeof(txt) - 1 ? tlen : sizeof(txt) - 1;
            if (text) memcpy(txt, text, tl);
            txt[tl] = '\0';
            md_input_type_text(ctx->input, txt);
            break;
        }
        default:
            break;
        }
input_done:
        if (ctx->sync.input_mu) pthread_mutex_unlock(ctx->sync.input_mu);
        if (rc < 0) {
            fprintf(stderr, "host: input edge injection failed; ending session\n");
            host_release_input(ctx);
            md_stream_close_because(ctx->client, "host input injection failed");
        }
        break;
    }

    default:
        fprintf(stderr, "host: unknown packet type 0x%02x\n", hdr->type);
        break;
    }
}

/* ── Usage ───────────────────────────────────────────────────── */

static void usage(const char *argv0) {
    fprintf(stderr, "Usage: %s [OPTIONS]\n\n", argv0);
    fprintf(stderr, "  %s capture-frame OUTPUT.raw [DISPLAY]  Capture one local frame (no remote session)\n", argv0);
    fprintf(stderr, "  %s access --help  Manage saved host-role session access\n", argv0);
    fprintf(stderr, "  %s mcp-proxy --help  stdio MCP client -> NIP-98-signed HTTP MCP\n", argv0);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --port PORT      Listen port (default: %d)\n", MD_STREAM_PORT);
    fprintf(stderr, "  --bind ADDR      Bind address (default: any)\n");
    fprintf(stderr, "  --fps FPS        Target framerate (default: 60)\n");
    fprintf(stderr, "  --bitrate BPS    Encoder bitrate (default: 8000000)\n");
    fprintf(stderr, "  --fetch-openh264 Download verified Cisco binary after displaying its license (standalone)\n");
    fprintf(stderr, "  --openh264-path FILE  Load an explicitly installed Cisco OpenH264 library\n");
    fprintf(stderr, "  --encoder NAME   Require this backend (e.g. openh264, h264_mf); no fallback\n");
    fprintf(stderr, "  --no-nvenc       Skip NVENC; try HW/OS, OpenH264, optional x264\n");
    fprintf(stderr, "  --no-capture     Skip screen capture (test mode)\n");
    fprintf(stderr, "  --capture-unattended  Portal consent budget <=10s; never auto-forget\n");
    fprintf(stderr, "  --capture-consent-timeout-ms MS  Total portal budget (1..180000)\n");
    fprintf(stderr, "  --capture-forget-on-stall  Opt in to token removal after broken capture\n");
    fprintf(stderr, "  --capture-output SEL  Display to capture (default: primary): index; Windows\n"
                    "                   device name (\\\\.\\DISPLAY2); macOS id:CGDirectDisplayID or name\n");
    fprintf(stderr, "  --capture-max-size WxH  macOS, Windows, Linux: scale frames down to fit WxH (aspect kept;\n"
                    "                   0 = unbounded, e.g. 1920x0), e.g. the display's point size\n");
    fprintf(stderr, "  --npub NPUB      Require FIPS client npub for auth\n");
    fprintf(stderr, "  --fips-control PATH  FIPS daemon control socket override\n");
    fprintf(stderr, "  --fips-mode MODE     daemon (default: external fipsd and its TUN),\n");
    fprintf(stderr, "                       embedded (in-process node, no daemon or privileges) or\n");
    fprintf(stderr, "                       auto (the daemon if one is running, else embedded)\n");
    fprintf(stderr, "  --fips-stun URL      With --fips-mode embedded: stun:HOST:PORT server the node\n");
    fprintf(stderr, "                       asks for its public address (repeatable). It then meets\n");
    fprintf(stderr, "                       each session's client node through the --relay relays\n");
    fprintf(stderr, "  --fips-config FILE   fipsd YAML for the embedded node instead of --fips-stun\n");
    fprintf(stderr, "                       (transports, peers, node.rendezvous)\n");
    fprintf(stderr, "  --fips-ready-timeout MS  Peer readiness timeout (default: 10000)\n");
    fprintf(stderr, "\nSigner options (choose one):\n");
    fprintf(stderr, "  --bunker URI     NIP-46 Nostr Connect bunker URI\n");
    fprintf(stderr, "  --dbus-signer    Use NIP-55L D-Bus signer daemon\n");
    fprintf(stderr, "  --socket-signer [PATH]  Use NIP-5F Unix socket signer\n");
    fprintf(stderr, "  --auto-signer    Auto-detect local signer (NIP-5F, NIP-55L)\n");
    fprintf(stderr, "  --relay URL      Relay URL (default: " MD_DEFAULT_RELAY ")\n");
    fprintf(stderr, "  --publish-session-log  Opt in to encrypted session log copies on configured relays\n");
    fprintf(stderr, "\nMCP agent interface:\n");
    fprintf(stderr, "  --mcp            Start MCP server on stdio (JSON-RPC 2.0)\n");
    fprintf(stderr, "  --mcp-computer         Opt in to pixel input and one-call MCP screenshots\n");
    fprintf(stderr, "  --local                Attended computer-use profile (--mcp --mcp-computer, stdio only)\n"
                    "  --local-allow-app ID   Allow input to this macOS bundle ID (repeatable; default deny)\n");
    fprintf(stderr, "  --mcp-token-file PATH  MCP HTTP bearer token file (mode 0600)\n");
    fprintf(stderr, "  --mcp-public-url URL   Accepted exact NIP-98 /mcp URL (repeatable)\n");
    fprintf(stderr, "  --mcp-allow-npub NPUB  MCP HTTP authorized signer (repeatable)\n");
    fprintf(stderr, "  --mcp-allow-file PATH  MCP HTTP npub allowlist (one per line)\n");
    fprintf(stderr, "  --attended           Enable bounded local approval of unlisted clients\n");
    fprintf(stderr, "  --with-stream        Serve the viewer alongside one MCP transport\n");
    fprintf(stderr, "  --managed            Session-supervised, no consent UI; provision account first\n");
    fprintf(stderr, "  --no-enable-accessibility  Detect only; never change desktop accessibility\n");
    fprintf(stderr, "  --accessibility-grace SECONDS  Keep accessibility on this long after the\n"
                    "                   last MCP HTTP request (0..3600, default 60)\n");
    fprintf(stderr, "  --management-socket PATH  Private same-user management endpoint\n");
    fprintf(stderr, "  --mcp-allow-host-list  Also authorize NIP-98 signers granted 'agent' by the saved\n"
                    "                   host role's live metadesk-allowlist (uses --relay);\n"
                    "                   action tools also need their 'input' grant\n");
    fprintf(stderr, "  --mcp-http [PORT] Start MCP HTTP+SSE server (default: 7710)\n");
    fprintf(stderr, "  --mcp-http-bind ADDR  HTTP listen address (default: ::1)\n");
    fprintf(stderr, "  --capability-policy ABSOLUTE_PATH  Load a private feature policy once at startup\n");
    fprintf(stderr, "  --clipboard MODE Restrict granted clipboard: off|send|receive|both (default both; grant required)\n");
    fprintf(stderr, "  --no-input       Disable input injection and omit MCP action tools\n");
    fprintf(stderr, "  --input-backend auto|portal|uinput|wayland  Input backend (default: auto)\n");
    fprintf(stderr, "  --input-wayland-display PATH  Absolute private Wayland socket; no ambient display\n");
    fprintf(stderr, "  --mcp-tree-format=json|compact  UI tree resource only (default: compact); action results always JSON\n");
    fprintf(stderr, "  --version        Show the build version\n");
    fprintf(stderr, "  -h, --help       Show this help\n");
}


static void host_print_fips_setup_guidance(const char *npub,
                                           const MdFipsPeerReadiness *ready) {
    fprintf(stderr,
            "ERROR: host: FIPS peer not configured or not discovered by local daemon (%.*s...)\n",
            12, npub ? npub : "");
    if (ready && ready->detail[0])
        fprintf(stderr, "  FIPS detail: %s\n", ready->detail);
    fprintf(stderr,
            "  Configure this client peer in the FIPS daemon (via_nostr/auto_connect/peer discovery)\n"
            "  and verify `fipsctl show peers` reports a connected peer before using metadesk-host --npub.\n");
}

static uint64_t host_fips_metric_u64(cJSON *family, const char *key) {
    cJSON *item = family ? cJSON_GetObjectItemCaseSensitive(family, key) : NULL;
    return cJSON_IsNumber(item) && item->valuedouble >= 0.0
         ? (uint64_t)item->valuedouble : 0u;
}

static void host_print_fips_metrics_summary(const char *socket_path, uint32_t timeout_ms) {
    MdFipsControlResponse metrics;
    md_fips_control_response_init(&metrics);
    MdFipsControlResult r = md_fips_control_request(socket_path, "show_metrics",
                                                    NULL, timeout_ms, &metrics);
    if (r != MD_FIPS_CONTROL_OK) {
        fprintf(stderr, "host: FIPS metrics unavailable: %s%s%s\n",
                md_fips_control_result_string(r),
                metrics.message ? ": " : "",
                metrics.message ? metrics.message : "");
        md_fips_control_response_free(&metrics);
        return;
    }

    cJSON *forwarding = metrics.data ? cJSON_GetObjectItemCaseSensitive(metrics.data, "forwarding") : NULL;
    cJSON *discovery = metrics.data ? cJSON_GetObjectItemCaseSensitive(metrics.data, "discovery") : NULL;
    cJSON *errors = metrics.data ? cJSON_GetObjectItemCaseSensitive(metrics.data, "errors") : NULL;

    printf("host: FIPS metrics forwarding sent=%llu recv=%llu discovery sent=%llu recv=%llu errors=%llu\n",
           (unsigned long long)host_fips_metric_u64(forwarding, "packets_sent"),
           (unsigned long long)host_fips_metric_u64(forwarding, "packets_recv"),
           (unsigned long long)host_fips_metric_u64(discovery, "sent"),
           (unsigned long long)host_fips_metric_u64(discovery, "recv"),
           (unsigned long long)host_fips_metric_u64(errors, "total"));
    md_fips_control_response_free(&metrics);
}

static int host_check_fips_daemon(const char *socket_path, uint32_t timeout_ms) {
    MdFipsControlResponse resp;
    md_fips_control_response_init(&resp);
    MdFipsControlResult r = md_fips_control_request(socket_path, "show_status",
                                                    NULL, timeout_ms, &resp);
    if (r != MD_FIPS_CONTROL_OK) {
        fprintf(stderr, "ERROR: FIPS daemon health check failed: %s%s%s\n",
                md_fips_control_result_string(r),
                resp.message ? ": " : "",
                resp.message ? resp.message : "");
        if (resp.socket_path)
            fprintf(stderr, "  control socket: %s\n", resp.socket_path);
        fprintf(stderr,
                "  Start and configure the FIPS daemon, or pass --fips-control PATH if it uses a custom socket.\n");
        md_fips_control_response_free(&resp);
        return -1;
    }

    /*
     * `state` is an opaque diagnostic string from FIPS' format!("{}", node.state()).
     * Do not branch on it. Future readiness checks should use stable documented
     * fields like tun_state, peer_count, or structured show_peers/show_sessions data.
     */
    cJSON *state = resp.data ? cJSON_GetObjectItemCaseSensitive(resp.data, "state") : NULL;
    cJSON *npub = resp.data ? cJSON_GetObjectItemCaseSensitive(resp.data, "npub") : NULL;
    printf("host: FIPS daemon ready");
    if (resp.socket_path) printf(" (%s)", resp.socket_path);
    if (cJSON_IsString(state) && state->valuestring) printf(" state=%s", state->valuestring);
    if (cJSON_IsString(npub) && npub->valuestring) printf(" npub=%.*s...", 12, npub->valuestring);
    printf("\n");
    md_fips_control_response_free(&resp);

    host_print_fips_metrics_summary(socket_path, timeout_ms);
    return 0;
}

/* ── MCP lifecycle ───────────────────────────────────────────── */

#ifdef MD_HAVE_SCREENSHOT
static void destroy_computer(void *data) { host_computer_destroy(data); }

static void host_mcp_computer_arm(HostServices *s, MdInput *input, pthread_mutex_t *native_mu, bool opt_in)
{
    if (!opt_in) return;
    s->computer.instance = host_computer_create(s->screenshot.instance, s->capture, input, native_mu);
    s->computer.destroy = destroy_computer;
    host_computer_set_local(s->computer.instance, local_computer_platform_policy(s->local_computer));
    if (!s->computer.instance) fprintf(stderr, "host[mcp]: pixel tool unavailable; requires armed screenshot and ready input\n");
}

static MdMcpOutcome host_mcp_computer_call(void *data, const MdMcpCaller *caller, const MdComputerArgs *args)
{
    HostServices *s = data;
    /* Semantic target execution is not a second local injection path. */
    if (s->local_computer && (caller->provenance != MD_MCP_STDIO || !caller->connection || args->target_id))
        return (MdMcpOutcome){.code = MD_MCP_DENIED};
    return host_computer_call(s->computer.instance, caller, args);
}

static void screenshot_source_lost(void *data)
{
    md_mcp_context_invalidate(data, MD_FEATURE_SCREENSHOT);
}

static uint64_t host_mcp_screenshot_geometry(void *data) {
    HostServices *s = data;
    return s->screenshot.instance ? host_screenshot_providers.screenshot_geometry(s->screenshot.instance) : 0;
}

static MdMcpOutcome host_mcp_screenshot_start(void *data, const MdMcpCaller *caller,
                                              const uint32_t region[4], uint64_t geometry) {
    HostServices *s = data;
    if (!s->screenshot.instance) return (MdMcpOutcome){ .code = MD_MCP_UNAVAILABLE };
    return host_screenshot_providers.screenshot_start(s->screenshot.instance, caller, region, geometry);
}
#endif

static uint32_t host_mcp_ready(void *data) {
    HostServices *s = data;
    if (atomic_load(&s->fenced)) return 0;
    uint32_t ready = host_files_eligible(host_services_files(s));
#ifdef MD_HAVE_SCREENSHOT
    if (s->screenshot.instance) ready |= host_screenshot_providers.ready(s->screenshot.instance);
#endif
#ifdef MD_HAVE_HOST_AUDIO
    ready |= host_audio_ready(s) & MD_FEATURE_AUDIO_RECORD;
#endif
#ifdef HAVE_HOST_PTY
    if (host_pty_ready(s->pty.instance)) ready |= MD_FEATURE_SHELL;
#endif
    return ready & ~atomic_load(&s->disarmed);
}

#ifdef MD_HAVE_HOST_AUDIO
static uint32_t host_mcp_commit_ready(void *data) {
    return (MD_FEATURE_ALL & ~MD_FEATURE_AUDIO_RECORD) | (host_audio_ready(data) & MD_FEATURE_AUDIO_RECORD);
}
#endif

static void host_mcp_revoke(void *data, MdMcpContext *ctx, const MdMcpCaller *owner,
                            uint32_t features, MdMcpLiveFeatures lookup, void *lookup_data) {
    HostServices *services = data;
    host_files_mcp_revoke(host_services_files(services), ctx, owner, features, lookup, lookup_data);
#ifdef MD_HAVE_SCREENSHOT
    if (features & MD_FEATURE_SCREENSHOT) host_computer_revoke(services->computer.instance, owner, lookup, lookup_data);
#endif
#ifdef HAVE_HOST_PTY
    host_pty_mcp_providers.revoke(services->pty.instance, ctx, owner, features, lookup, lookup_data);
#endif
}

static void host_mcp_configure_services(MdMcpBridgeConfig *config, HostServices *services,
                                        HostMcpAcl *acl) {
    services->mcp_providers = (MdMcpHostProviders){
        .ready = host_mcp_ready,
        .operation = host_services_mcp_operation,
#ifdef MD_HAVE_HOST_AUDIO
        .commit_ready = host_mcp_commit_ready,
#endif
        .revoke = host_mcp_revoke,
    };
    config->host_providers = &services->mcp_providers;
    config->host_provider_context = services;
#ifdef MD_HAVE_SCREENSHOT
    if (services->screenshot.instance) {
        services->mcp_providers.screenshot_geometry = host_mcp_screenshot_geometry;
        services->mcp_providers.screenshot_start = host_mcp_screenshot_start;
        if (services->computer.instance) services->mcp_providers.computer = host_mcp_computer_call;
    } else if (services->capture && (services->policy->enabled & MD_FEATURE_SCREENSHOT)) {
        fprintf(stderr, "host[mcp]: screenshot service unavailable\n");
    }
#endif
    config->enabled_features = services->policy->enabled;
    config->stdio_features = services->policy->stdio;
    if (acl) {
        config->http_nip98_grant = host_mcp_acl_grant;
        config->http_nip98_grant_userdata = acl;
        config->http_nip98_grant_watch = host_mcp_acl_watch;
        config->http_live_features = host_mcp_acl_features;
    }
}

static MdMcpBridge *host_mcp_create_bridge(MdMcpBridgeConfig *config, HostServices *services) {
    MdMcpBridge *bridge = md_mcp_bridge_create(config);
    if (!bridge) return NULL;
    MdMcpServer *server = md_mcp_bridge_get_server(bridge);
    uint32_t media = (services->screenshot.instance ? MD_FEATURE_SCREENSHOT : 0) |
                     (services->audio.instance ? MD_FEATURE_AUDIO_RECORD : 0);
    if (host_files_register_tools(server, services) ||
        md_mcp_register_media_cancel(server, media & services->policy->enabled)
#ifdef MD_HAVE_HOST_AUDIO
        || host_mcp_audio_register(server, services)
#endif
#ifdef HAVE_HOST_PTY
        || (services->pty.instance && host_pty_register_tools(server, services->pty.instance))
#endif
    ) {
        md_mcp_bridge_destroy(bridge);
        return NULL;
    }
    return bridge;
}

#if defined(__APPLE__)
/* The list is named Device Control and Data Access from macOS 27. */
#define HOST_A11Y_REQUIREMENT host_macos_a11y_requirement()
static const char *host_macos_a11y_requirement(void) {
    static char text[160];
    snprintf(text, sizeof(text), "macOS Accessibility permission not granted to this executable: %s",
             md_macos_accessibility_pane());
    return text;
}
#elif defined(_WIN32)
#define HOST_A11Y_REQUIREMENT "Windows UI Automation unavailable in this session"
#else
#define HOST_A11Y_REQUIREMENT "AT-SPI accessibility bus or registry unreachable: " \
    "enable desktop accessibility (org.a11y.Bus)"
#endif

/* A connected MCP accessibility context, or NULL. */
static MdA11yCtx *host_mcp_a11y_open(void) {
    MdA11yCtx *a11y = md_a11y_create();
    if (md_a11y_is_connected(a11y)) return a11y;
    if (a11y) md_a11y_destroy(a11y);
    return NULL;
}

/* MCP serves its feature tools without accessibility, omitting the
 * accessibility tools. Log once, naming the missing permission; with no
 * feature tool either (bridge NULL: no feature policy), refuse as before. */
static bool host_mcp_serve_without_a11y(const MdMcpBridge *bridge) {
    bool features = md_mcp_server_tool_count(md_mcp_bridge_get_server(bridge)) > 0;
    fprintf(stderr, "host[mcp]: accessibility backend unavailable (%s); %s\n", (const char *)HOST_A11Y_REQUIREMENT,
            features ? "accessibility tools omitted, serving feature tools"
                     : "no feature tools to serve");
    return features;
}

typedef struct {
    HostServices *services;
    HostMcpCapture capture;
    pthread_mutex_t mu, input_mu;
} HostMcpStandalone;

static void host_mcp_stop_services(MdMcpServer *server, void *userdata) {
    HostMcpStandalone *mcp = userdata;
    HostServices *s = mcp->services;
    pthread_mutex_lock(&mcp->mu);
    if (!atomic_load(&s->fenced)) {
#ifdef MD_HAVE_SCREENSHOT
        local_computer_stop(local_computer_platform_policy(s->local_computer));
#endif
        md_mcp_server_fence(server);
        host_services_fence(s);
        host_services_invalidate(s);
        md_mcp_context_stop(md_mcp_server_context(server));
        host_services_wake(s);
        host_services_stop(s);
        host_mcp_capture_stop(&mcp->capture);
    }
    pthread_mutex_unlock(&mcp->mu);
}

#if defined(MD_HAVE_SCREENSHOT) || (defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO))
#define MD_HAVE_MCP_CAPTURE
static void host_mcp_capture_request_disarm(void *data) {
    host_mcp_capture_request_stop(data);
}

static void host_mcp_capture_failed(void *data) {
    host_services_status_set(data,MD_FEATURE_SCREENSHOT,HOST_FEATURE_FAILED);
}
#endif

#ifdef MD_HAVE_SCREENSHOT
static int host_run_local_stdio(void *bridge) { return md_mcp_bridge_run_supervised(bridge); }
#endif

static int host_run_mcp(bool stdio_mode, bool http_mode, uint16_t port,
                        bool auto_accessibility, uint32_t accessibility_grace_ms,
                        const char *bind_addr, bool no_input,
                        const MdInputConfig *input_options,
                        MdMcpTreeFormat tree_format,
                        const MdMcpBridgeConfig *http_auth,
                        const char *const *acl_relays, int acl_relay_count,
                        bool capture_allowed, HostServices *services,
                        const MdCaptureConfig *capture_config, const char *management_socket) {
    int rc = 1;
    bool computer = services->computer_opt_in;
    bool local = services->local_computer != NULL;
    HostMcpStandalone mcp = { .services = services };
#if defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO)
    MdSckAudioSource sck_audio;
#endif
    MdHostAccess access;
    MdManagementIpc *management = NULL;
    bool access_ready = false;
    if (pthread_mutex_init(&mcp.mu, NULL) != 0) {
        host_services_destroy(services);
        return 1;
    }
    if (pthread_mutex_init(&mcp.input_mu, NULL)) {
        pthread_mutex_destroy(&mcp.mu);
        host_services_destroy(services);
        return 1;
    }
    MdDesktopAccess desktop;
    md_desktop_access_init(&desktop, auto_accessibility);
    desktop.grace_ms = accessibility_grace_ms;
    if (stdio_mode) md_desktop_access_update(&desktop, MD_CAP_AGENT);
    MdA11yCtx *a11y = host_mcp_a11y_open();
    MdInput *input = NULL;
    MdMcpBridge *bridge = NULL;
    HostMcpAcl *acl = NULL;
#ifdef HAVE_HOST_PTY
    host_pty_attach(services, &(HostPtyConfig){.env = host_pty_locale_env()});
#ifdef HAVE_PTY_POSIX
    if (services->pty.instance && !host_pty_posix_register(services->pty.instance))
        host_services_status_set(services, MD_FEATURE_SHELL, HOST_FEATURE_FAILED);
#endif
#endif
#ifndef MD_HAVE_MCP_CAPTURE
    (void)capture_allowed;
    (void)capture_config;
#endif
    if (!a11y && !services->policy->enabled) {
        host_mcp_serve_without_a11y(NULL);
        goto cleanup;
    }

    MdInputConfig input_cfg = input_options ? *input_options : (MdInputConfig){0};
    /* Optional live NIP-98 source; outlives the bridge's HTTP handlers. It
     * starts before management, which edits the same loaded allowlist
     * (md-l3n0): feature grants then work as they do on a co-host. */
    if (acl_relays) {
        acl = host_mcp_acl_start(acl_relays, acl_relay_count);
        if (!acl) goto cleanup;
    }
    /* Local startup only, before any transport can admit a caller. Capture
     * is optional: failure never changes accessibility or input status. */
    if (!local && (services->policy->enabled || management_socket)) {
        if (md_host_access_init(&access)) goto cleanup;
        access_ready = true;
#ifdef MD_HAVE_MCP_CAPTURE
        services->capture_stop = host_mcp_capture_request_disarm;
        services->capture_stop_data = &mcp.capture;
#endif
        host_services_bind_status(services,&access);
        MdAccounts *accounts = NULL;
        const MdAccount *role = NULL;
        if (!management_socket && !md_accounts_open_snapshot(NULL,NULL,&accounts))
            role = md_accounts_role(accounts,MD_ACCOUNT_HOST);
        management = md_management_start(&access,host_mcp_acl_nostr(acl),
                                          role ? role->pubkey : MD_MANAGEMENT_MCP_KEY,
                                          management_socket,0,NULL,NULL);
        md_accounts_destroy(accounts);
        if (!management && management_socket) goto cleanup;
    }
#ifdef MD_HAVE_MCP_CAPTURE
    /* Stdio is a qualified local indicator; HTTP alone does not qualify
     * for attended capture. Explicit unattended capture still needs Stop. */
    capture_allowed = capture_allowed && (stdio_mode || (management && capture_config->unattended));
    mcp.capture.failed = host_mcp_capture_failed;
    mcp.capture.failed_data = services;
    MdCaptureConfig local_capture = *capture_config;
    uint32_t capture_features = 0;
#ifdef MD_HAVE_SCREENSHOT
    capture_features = services->policy->enabled & MD_FEATURE_SCREENSHOT;
#ifdef MD_HAVE_PORTAL_INPUT
    if (computer && !no_input && capture_allowed && capture_features) {
        const char *session_type = getenv("XDG_SESSION_TYPE");
        bool automatic = !input_cfg.backend || !strcmp(input_cfg.backend, "auto");
        local_capture.portal_input = automatic ?
            session_type && !strcmp(session_type, "wayland") && md_input_portal_available() :
            !strcmp(input_cfg.backend, "portal");
    }
#endif
#endif
#if defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO)
    if (capture_allowed && host_audio_prepare_sck(services, &sck_audio))
        local_capture.sck_audio = &sck_audio;
#endif
    int capture_status = host_mcp_capture_arm(&mcp.capture, &services->capture, capture_allowed,
                                               capture_features, &local_capture);
#if defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO)
    if (services->capture && local_capture.sck_audio) {
        uint64_t generation;
        host_audio_arm(services, "system", &generation);
    }
#endif
    if (capture_features) {
        if (services->capture) {
            host_services_status_arm(services,MD_FEATURE_SCREENSHOT);
            if (atomic_load(&services->disarmed) & MD_FEATURE_SCREENSHOT) {
                host_capture_owner_fence(services->capture);
                host_mcp_capture_request_stop(&mcp.capture);
            } else if (!host_capture_owner_available(services->capture))
                host_mcp_capture_failed(services);
            else if (stdio_mode)
                fprintf(stderr,"host[mcp]: screenshot armed; %s\n", management ?
                    "use access stop screenshot on this host's management endpoint or close stdio to stop" :
                    "close stdio to stop");
        } else if (capture_status)
            host_services_status_set(services,MD_FEATURE_SCREENSHOT,
                capture_status == MD_CAPTURE_INTERACTION_REQUIRED ? HOST_FEATURE_NEEDS_INTERACTION : HOST_FEATURE_FAILED);
    }
    if (capture_status == MD_CAPTURE_INTERACTION_REQUIRED)
        fprintf(stderr, "host[mcp]: capture needs_interaction; screenshot unavailable\n");
    else if (capture_status != 0)
        fprintf(stderr, "host[mcp]: optional capture unavailable (%d)\n", capture_status);
#else
    (void)capture_allowed;
    (void)capture_config;
#endif

    if (!no_input && (a11y || (computer && services->capture))) {
        host_apply_fallback_dimensions(&input_cfg.screen_width, &input_cfg.screen_height,
                                       "MCP input startup");
#if defined(MD_HAVE_PORTAL_INPUT) && defined(MD_HAVE_MCP_CAPTURE)
        if (computer && services->capture && local_capture.portal_input) {
            input_cfg.portal_session = host_capture_owner_portal_session(services->capture);
            if (!input_cfg.portal_session) goto cleanup; /* never use unrelated portal authority */
        }
#endif
        input = md_input_create(&input_cfg);
        if (!md_input_is_ready(input)) fprintf(stderr, "host[mcp]: input unavailable; action tools disabled\n");
    }
    MdMcpBridgeConfig cfg = {
        .a11y = a11y,
        .input_mu = &mcp.input_mu,
        .before_supervised_stop = host_mcp_stop_services,
        .supervised_stop_userdata = &mcp,
        /* Legacy a11y action tools must never receive the local input HAL. */
        .input = local ? NULL : input,
        .tree_format = tree_format,
        .desktop_access = desktop.status,
        .http_desktop = http_mode ? &desktop : NULL,
        .settle_ms = 100,
        .stdio_in_fd = stdio_mode ? STDIN_FILENO : -1,
        .stdio_out_fd = stdio_mode ? STDOUT_FILENO : -1,
        .http_bind_addr = bind_addr,
        .http_port = http_mode ? (port ? port : MD_MCP_HTTP_DEFAULT_PORT) : 0,
        .http_token_file = http_auth->http_token_file,
        .http_public_urls = http_auth->http_public_urls,
        .http_public_url_count = http_auth->http_public_url_count,
        .http_allow_npubs = http_auth->http_allow_npubs,
        .http_allow_npub_count = http_auth->http_allow_npub_count,
        .http_allow_file = http_auth->http_allow_file,
    };
#ifdef MD_HAVE_SCREENSHOT
    services->screenshot = host_screenshot_service_slot(services);
    host_mcp_computer_arm(services, input, &mcp.input_mu, computer);
    if (local && !services->computer.instance) goto cleanup;
#endif
#ifdef MD_HAVE_AUDIO_PIPEWIRE
    if (stdio_mode || management) host_audio_pipewire_start(services);
#endif
#ifdef MD_HAVE_WASAPI
    if (stdio_mode || management) host_audio_wasapi_start(services);
#endif
    host_mcp_configure_services(&cfg, services, acl);
#ifdef MD_HAVE_SCREENSHOT
    if (services->capture && !services->screenshot.instance &&
        !host_mcp_ready(services)) {
        host_capture_owner_fence(services->capture);
        host_mcp_capture_request_stop(&mcp.capture);
        host_mcp_capture_failed(services);
    }
#endif
    bridge = host_mcp_create_bridge(&cfg, services);
    if (!bridge) {
        fprintf(stderr, "host[mcp]: failed to create MCP bridge\n");
        goto cleanup;
    }
    if (!a11y && !host_mcp_serve_without_a11y(bridge)) goto cleanup;

    MdMcpContext *context = md_mcp_server_context(md_mcp_bridge_get_server(bridge));
    host_services_set_mcp(services,context);
    host_mcp_acl_set_context(acl,context);
    if (access_ready) md_host_access_lifecycle(&access,false,"ready");
#ifdef MD_HAVE_SCREENSHOT
    host_mcp_capture_watch_loss(&mcp.capture, screenshot_source_lost, context);
#endif
    fprintf(stderr, "host[mcp]: serving on %s\n", local ? "local stdio" : stdio_mode ? "stdio" : "HTTP");
#ifdef MD_HAVE_SCREENSHOT
    if (local) rc = local_computer_platform_run(services->local_computer, host_run_local_stdio, bridge) < 0;
    else
#endif
        rc = md_mcp_bridge_run_supervised(bridge) < 0;

cleanup:
#ifdef _WIN32
    md_management_quiesce(management);
#endif
    /* As on a co-host: stop the allowlist bridge before joining management,
     * whose pending feature edit may be waiting for a relay OK. */
    host_mcp_acl_halt(acl);
    md_management_stop(management);
    md_mcp_bridge_fence(bridge);
    host_mcp_stop_services(md_mcp_bridge_get_server(bridge), &mcp);
    pthread_mutex_destroy(&mcp.mu);
    md_mcp_bridge_shutdown(bridge);
    host_mcp_acl_set_context(acl, NULL);
    md_mcp_bridge_destroy(bridge);
    host_mcp_acl_stop(acl);
    host_services_destroy(services);
    pthread_mutex_destroy(&mcp.input_mu);
    if (access_ready) md_host_access_destroy(&access);
    md_desktop_access_update(&desktop, 0);
    if (input) md_input_destroy(input);
    if (a11y) md_a11y_destroy(a11y);
    return rc;
}

/* ── Main ────────────────────────────────────────────────────── */

/* Acceptance is the policy boundary, not the earlier membership prefilter.
 * Read the latest winning grant immediately before recording negotiation. */
static int host_accept_request(HostCtx *ctx, MdNostr *nostr,
                               const char *session_id, bool no_input) {
    if (!ctx->pending_req.stream_tls) {
        fprintf(stderr, "ERROR: pinned TLS 1.3 required; upgrade both host and client\n");
        return -1;
    }
    uint32_t granted = ctx->access ? ctx->approved_caps : md_nostr_granted_capabilities(nostr,
        ctx->pending_client_pk, ctx->pending_req.capabilities);
    if (ctx->access && (!md_host_access_valid(ctx->access, ctx->pending_req.request_id) ||
        (int64_t)time(NULL) >= host_answer_until(ctx))) return -1;
    granted &= ctx->source_pinned ? ~MD_CAP_MONITOR : UINT32_MAX;
    if (ctx->pending_req.output[0]) {
        if (!(granted & MD_CAP_MONITOR)) return -1;
        MdCaptureOutputs outputs;
        if (md_capture_outputs(&outputs) || !outputs.switch_supported) return -1;
        bool known=false;
        for (size_t i=0;i<outputs.count;i++) if (!strcmp(outputs.items[i].id,ctx->pending_req.output)) known=true;
        if (!known) return -1;
    }
    uint8_t clipboard_directions=ctx->pending_req.clipboard_directions & md_clipboard_reverse(ctx->clipboard_policy);
    if (!md_clipboard_backend() || !clipboard_directions) granted &= ~MD_CAP_CLIPBOARD;
    if (!(granted&MD_CAP_CLIPBOARD)) clipboard_directions=0;
    if (no_input) granted &= ~MD_CAP_INPUT;
    if (!granted) return -1;
    if (md_session_request(ctx->session, ctx->pending_client_pk,
            ctx->pending_req.capabilities, ctx->pending_req.tree_format)) return -1;
    int rc = md_session_accept(ctx->session, session_id, granted);
    if (!rc) {
        pthread_mutex_lock(&ctx->client_mu);
        ctx->session->features = ctx->access ? ctx->approved_features : 0;
        ctx->session->clipboard_directions=clipboard_directions;
        ctx->control_epoch++;
        if (ctx->capture_ready && ctx->pending_req.output[0] &&
            strcmp(ctx->pending_req.output,ctx->outputs.selected)) {
            strcpy(ctx->desired_output,ctx->pending_req.output);
            ctx->output_revision++; ctx->output_pending=true;
        }
        ctx->quality_error=false;
        ctx->quality_pending=ctx->capture_ready;
        ctx->quality_revision++;
        ctx->quality = md_quality_clamp(&ctx->pending_req.quality, &ctx->quality_policy);
        ctx->session->quality = ctx->quality;
        ctx->session->quality_present = ctx->pending_req.quality_present;
        ctx->quality_state_pending = ctx->pending_req.quality_present;
        pthread_mutex_unlock(&ctx->client_mu);
    }
    return rc;
}

static int host_accept_fresh_request(HostCtx *ctx, MdNostr *nostr, bool no_input) {
    unsigned char random[16];
    char session_id[64];
    if (RAND_bytes(random, sizeof(random)) != 1) return -1;
    snprintf(session_id, sizeof(session_id),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             random[0], random[1], random[2], random[3], random[4], random[5],
             random[6], random[7], random[8], random[9], random[10], random[11],
             random[12], random[13], random[14], random[15]);
    if ((!ctx->startup_until && md_session_request_freshness(&ctx->pending_req, (int64_t)time(NULL),
                                     ctx->pending_req.issued_at) != MD_SESSION_REQUEST_FRESH) ||
        host_accept_request(ctx, nostr, session_id, no_input) != 0) {
        fprintf(stderr, "ERROR: stale request or current client policy grants no requested capabilities\n");
        return -1;
    }
    MD_PERF_MARK(host_policy);
    return 0;
}

/* First and later attempts release a failed reservation the same way. */
static bool host_prepare_request(HostCtx *ctx, MdNostr *nostr, bool no_input) {
    if (!host_begin_startup_wait(ctx)) {
        const char *reason = ctx->accept_refusal ? ctx->accept_refusal :
            time(NULL) >= host_answer_until(ctx) ? "startup_expired" : "request_refused";
        fprintf(stderr, "host: could not begin authorised startup (%s)\n", reason);
        host_reject_request(ctx, reason);
        host_rearm_request(ctx);
        return false;
    }
    const HostRoute *route = &ctx->route;
    bool route_ready = !route->embedded_unavailable;
    if (route->peer) {
        printf("host: waiting for FIPS peer readiness for %.*s...\n", 12, route->peer);
        MdFipsPeerReadiness ready;
        MdFipsPeerReadinessState state = md_fips_control_wait_peer_ready(
            route->control_socket, route->peer, route->timeout_ms,
            0, &ready);
        route_ready = state == MD_FIPS_PEER_READY;
        if (route_ready)
            printf("host: FIPS peer ready: %s\n", ready.detail);
        else if (state == MD_FIPS_PEER_NOT_FOUND)
            host_print_fips_setup_guidance(route->peer, &ready);
        else
            fprintf(stderr, "WARNING: FIPS route not ready (%s): %s\n",
                    md_fips_peer_readiness_string(state), ready.detail);
    }
    if (route_ready && host_running() && host_accept_fresh_request(ctx, nostr, no_input) == 0)
        return true;
    if (host_running())
        host_reject_request(ctx, time(NULL) >= host_answer_until(ctx) ? "startup_expired" :
            !route_ready ? "request_refused" :
            ctx->pending_req.output[0] ? "output_unavailable" :
            ctx->pending_req.stream_tls ? "request_refused" : "tls_required");
    host_rearm_request(ctx);
    if (!route_ready && host_running())
        printf("host: FIPS route failed; waiting for a fresh session request\n");
    return false;
}

static bool host_wait_prepared_request(HostCtx *ctx, MdNostr *nostr,
                                       bool no_input, MdAccountBinding *owner) {
    while (host_wait_request(ctx) && (!owner || md_account_binding_is_current(owner))) {
        if (host_prepare_request(ctx, nostr, no_input)) return true;
    }
    return false;
}

static int host_replace_agent(HostCtx *ctx, MdAgent **agent, MdAgentConfig *cfg) {
    cfg->tree_format = ctx->session->tree_format;
    MdAgent *next = md_agent_create(cfg);
    if (!next) return -1;
    md_agent_destroy(*agent);
    *agent = next;
    ctx->agent = next;
    return 0;
}

/* A policy change or an expired request rejects just that negotiation. */
static int host_next_session(HostCtx *ctx, MdNostr *nostr, bool no_input,
                             MdAccountBinding *owner, MdAgent **agent,
                             MdAgentConfig *cfg) {
    while (host_wait_request(ctx)) {
        if (owner && !md_account_binding_is_current(owner)) return -1;
        if (!host_prepare_request(ctx, nostr, no_input)) continue;
        if (host_replace_agent(ctx, agent, cfg) != 0) {
            host_reject_request(ctx, "request_refused");
            return -1;
        }
        if (host_publish_session_accept(ctx, owner) != 0) {
            host_reject_request(ctx, ctx->accept_refusal ? ctx->accept_refusal : "request_refused");
            if (!ctx->access || !host_running() || atomic_load(&ctx->capture_failed) ||
                (owner && !md_account_binding_is_current(owner))) return -1;
            host_rearm_request(ctx);
            continue;
        }
        return 0;
    }
    return -1;
}

static bool host_binding_pending(HostCtx *ctx, uint64_t now_ms) {
    return (!ctx->access || md_host_access_valid(ctx->access, ctx->pending_req.request_id)) &&
        (!ctx->startup_until || time(NULL) < ctx->startup_until) &&
        ctx->session->state == MD_SESSION_NEGOTIATING &&
        ctx->session->stream_token[0] && now_ms < ctx->session->stream_deadline_ms;
}

/* Called only after recv reports disconnect (or process shutdown), with no
 * dispatch in flight. Capture must relinquish the pointer before destruction. */
static void host_finish_client(HostCtx *ctx, MdStream *client) {
    host_stop_writer(ctx, client);
    host_stop_policy_watch(ctx);
    host_desktop_access(ctx, false);
    md_clipboard_destroy(ctx->clipboard); ctx->clipboard=NULL;
    md_stream_destroy(client);
    host_rearm_request(ctx);
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win_dpi.h"
#endif

static void host_management_wake(void *data) {
    HostCtx *ctx = data;
    if (ctx->session_req_ch) go_channel_try_send(ctx->session_req_ch, (void *)(uintptr_t)1);
}

/* Keep the protocol pipe private even from libraries and child processes
 * that write to fd 1. Do this before desktop, signer or relay startup. */
static int host_reserve_stdio(void) {
#ifdef _WIN32
    int out = _dup(STDOUT_FILENO);
    if (out < 0) return -1;
    if (!SetHandleInformation((HANDLE)_get_osfhandle(out), HANDLE_FLAG_INHERIT, 0) ||
        _dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        _close(out);
        return -1;
    }
    if (!SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(STDOUT_FILENO))) {
        _close(out);
        return -1;
    }
#else
    int out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (out < 0) return -1;
    if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        close(out);
        return -1;
    }
#endif
    return out;
}

typedef struct {
    MdMcpBridge *bridge;
    HostCtx *host;
    int result; /* read after join */
    pthread_t thread;
    bool started;
} HostMcpWorker;

static void *host_cohost_mcp(void *data) {
    HostMcpWorker *worker = data;
    worker->result = md_mcp_bridge_run(worker->bridge);
    /* EOF or a terminal MCP transport failure ends the whole co-host. */
    md_mcp_bridge_fence(worker->bridge);
    g_running = 0;
    if (worker->host->session_req_ch)
        go_channel_try_send(worker->host->session_req_ch, (void *)(uintptr_t)1);
    return NULL;
}

static void host_stop_services(HostCtx *ctx, HostServices *services, MdMcpBridge *bridge,
                               pthread_t worker, bool worker_started) {
    if (atomic_load(&services->fenced)) return;
    g_running = 0;
    md_host_access_fence(ctx->access);
    md_mcp_bridge_fence(bridge);
    host_services_fence(services);
    host_services_invalidate(services);
    md_mcp_context_stop(md_mcp_server_context(md_mcp_bridge_get_server(bridge)));
    pthread_mutex_lock(&ctx->client_mu);
    ++ctx->control_epoch;
    host_clear_features(ctx);
    pthread_mutex_unlock(&ctx->client_mu);
#ifdef MD_HAVE_SCREENSHOT
    host_screenshot_drain(ctx);
#endif
    /* The policy watcher must distinguish orderly drain from grant loss.
     * Native capture stop remains after the service drain. */
    atomic_store(&ctx->capture_stopping, true);
    md_host_access_stop(ctx->access);
    host_services_wake(services);
    /* Cancel service work after the lease/generation fences, before joining
     * producers or quiescing the transports. */
    host_services_stop(services);
    if (worker_started) pthread_join(worker, NULL);
    host_capture_owner_stop(services->capture);
}

static void host_wait_rendezvous(HostCtx *ctx, MdFipsEmbed *node, const char *config) {
    if (!node) return;
    MdFipsRendezvous meeting = {0};
    char text[320];
    MdFipsRendezvousState met = MD_FIPS_RENDEZVOUS_UNKNOWN;
    /* The node's events end the wait. Bound each turn for stop requests. */
    for (int turn = 0; turn < 40 && host_running(); ++turn) {
        met = md_fips_embed_wait_rendezvous(node, 250, &meeting);
        if (met != MD_FIPS_RENDEZVOUS_CONNECTING &&
            (met != MD_FIPS_RENDEZVOUS_UP || meeting.advert_published)) break;
    }
    md_fips_rendezvous_describe(&meeting, text, sizeof(text));
    if (met == MD_FIPS_RENDEZVOUS_FAILED && !config) {
        fprintf(stderr, "WARNING: embedded FIPS rendezvous degraded; correct relay configuration and restart: %s\n", text);
        ctx->route.embedded_unavailable = true;
    } else if (md_fips_rendezvous_reachable(&meeting)) {
        printf("host: FIPS node rendezvous: %s\n", text);
    } else if (met == MD_FIPS_RENDEZVOUS_FAILED) {
        fprintf(stderr, "WARNING: embedded FIPS node has no relay rendezvous (only the peers --fips-config lists): %s\n", text);
    } else if (met == MD_FIPS_RENDEZVOUS_UP || met == MD_FIPS_RENDEZVOUS_CONNECTING) {
        fprintf(stderr, "WARNING: embedded FIPS node cannot be found by clients yet: %s\n", text);
    }
}

static int host_run(int argc, char **argv, HostInstanceLock *instance, int *protocol_fd) {
    if (argc > 1 && (!strcmp(argv[1], "session") || !strcmp(argv[1], "requests")))
        return md_host_management_cli(argv[1], argc - 2, argv + 2);
    /* Standalone explicit action, before capture, signer, relay or threads. */
    if (argc > 1 && strcmp(argv[1], "--fetch-openh264") == 0) {
        if (argc != 2) {
            fprintf(stderr, "--fetch-openh264 must be used alone\n");
            return 1;
        }
        extern int md_openh264_fetch(void);
        return md_openh264_fetch();
    }


#ifdef _WIN32
    /* md-m5x4: per-monitor DPI aware before any window, UIA, DXGI or input
     * call, so UIA rectangles, capture and SendInput share physical pixels. */
    md_win_dpi_process_init();
#endif
    if (argc > 1 && strcmp(argv[1], "capture-frame") == 0) {
        extern int md_host_capture_cli(int argc, char **argv);
        return md_host_capture_cli(argc - 2, argv + 2);
    }
    /* Isolated metadata CLI: no capture, session, or Nostr startup. */
    if (argc > 1 && strcmp(argv[1], "account") == 0) {
        extern int md_host_account_cli(int argc, char **argv);
        return md_host_account_cli(argc - 2, argv + 2);
    }
    if (argc > 1 && strcmp(argv[1], "access") == 0) {
        extern int md_host_access_cli(int argc, char **argv);
        return md_host_access_cli(argc - 2, argv + 2);
    }
    /* Agent-side shim: signer + HTTP only, no capture/a11y/input/relay. */
    if (argc > 1 && strcmp(argv[1], "mcp-proxy") == 0)
        return md_host_mcp_proxy_cli(argc - 2, argv + 2);
    /* Every subsequently created thread inherits this mask. MCP consumes
     * termination signals with sigwait, never an async-signal-unsafe handler. */
#ifndef _WIN32
    sigset_t term_signals;
    sigemptyset(&term_signals);
    sigaddset(&term_signals, SIGINT);
    sigaddset(&term_signals, SIGTERM);
    sigaddset(&term_signals, SIGHUP);
    if (pthread_sigmask(SIG_BLOCK, &term_signals, NULL) != 0) {
        fprintf(stderr, "ERROR: cannot block termination signals\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
#endif

    /* Default options */
    uint16_t port = MD_STREAM_PORT;
    const char *bind_addr = NULL;
    const char *fips_npub = NULL;  /* expected client npub (FIPS auth) */
    const char *bunker_uri = NULL;
    const char *socket_path = NULL;
    const char *fips_control_socket = NULL;
    const char *fips_mode = "daemon";
    const char *fips_config = NULL;
    const char *fips_stun[MD_FIPS_EMBED_STUN_MAX];
    size_t fips_stun_count = 0;
    bool use_dbus_signer = false;
    bool auto_signer = false;
    bool use_socket_signer = false;
    uint32_t fps = 60;
    uint32_t bitrate = MD_ENCODER_DEFAULT_BITRATE;
    bool use_nvenc = true;
    const char *openh264_path = NULL, *encoder_name = NULL;
    bool managed = false, auto_accessibility = true;
    uint32_t accessibility_grace_ms = MD_DESKTOP_ACCESS_GRACE_MS;
    bool publish_session_log = false;
    bool do_capture = true;
    /* Capture policy options: keep this block independent of input selection. */
    bool capture_unattended = false;
    bool capture_forget_on_stall = false;
    uint32_t capture_consent_timeout_ms = 0;
    const char *capture_output = NULL;
    uint32_t capture_max_w = 0, capture_max_h = 0;
    bool mcp_stdio = false;
    bool mcp_computer = false, mcp_local = false;
#ifdef MD_HAVE_SCREENSHOT
    LocalComputerApps local_apps = {0};
#endif
    bool mcp_http = false;
    const char *mcp_token_file = NULL, *mcp_allow_file = NULL;
    const char *mcp_public_urls[32], *mcp_allow_npubs[32];
    size_t mcp_public_url_count = 0, mcp_allow_npub_count = 0;
    bool mcp_allow_host_list = false, with_stream = false;
    uint8_t clipboard_policy=MD_CLIPBOARD_BOTH;
    bool no_input = false;
    bool attended = false;
    const char *management_socket = NULL;
    const char *capability_policy_path = NULL;
    MdInputConfig input_options = {0};
    bool signaling_option = false;
    const char *mcp_http_bind = NULL;
    MdMcpTreeFormat mcp_tree_format = MD_MCP_TREE_FORMAT_DEFAULT;
    uint16_t mcp_http_port = 0;  /* 0 = default (7710) */
    uint32_t fips_ready_timeout_ms = 10000;
    const char *relay_urls[16];
    int relay_count = 0;
    bool announcement_relays_configured = false;

    /* Parse args */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--npub") == 0 ||
            strcmp(argv[i], "--bunker") == 0 || strcmp(argv[i], "--dbus-signer") == 0 ||
            strcmp(argv[i], "--socket-signer") == 0 || strcmp(argv[i], "--auto-signer") == 0 ||
            strcmp(argv[i], "--fips-control") == 0 || strcmp(argv[i], "--fips-ready-timeout") == 0 ||
            strcmp(argv[i], "--fips-mode") == 0 || strcmp(argv[i], "--fips-config") == 0 ||
            strcmp(argv[i], "--fips-stun") == 0)
            signaling_option = true;
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc)
            bind_addr = argv[++i];
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc)
            fps = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc)
            bitrate = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-nvenc") == 0)
            use_nvenc = false;
        else if (strcmp(argv[i], "--openh264-path") == 0 || strcmp(argv[i], "--encoder") == 0) {
            bool path_option = strcmp(argv[i], "--openh264-path") == 0;
            if (++i >= argc || !argv[i][0]) {
                fprintf(stderr, "ERROR: encoder option requires a value\n");
                return 1;
            }
            if (path_option) openh264_path = argv[i];
            else encoder_name = argv[i];
        }
        else if (strcmp(argv[i], "--no-enable-accessibility") == 0)
            auto_accessibility = false;
        else if (strcmp(argv[i], "--accessibility-grace") == 0) {
            char *end = NULL;
            unsigned long seconds = ++i < argc && argv[i][0] >= '0' && argv[i][0] <= '9' ?
                strtoul(argv[i], &end, 10) : 0;
            if (!end || *end || seconds > 3600) {
                fprintf(stderr, "ERROR: --accessibility-grace requires 0..3600 seconds\n");
                return 1;
            }
            accessibility_grace_ms = (uint32_t)seconds * 1000u;
        }
        else if (strcmp(argv[i], "--managed") == 0)
            managed = true;
        else if (strcmp(argv[i], "--publish-session-log") == 0)
            publish_session_log = true;
        else if (strcmp(argv[i], "--attended") == 0)
            attended = true;
        else if (strcmp(argv[i], "--management-socket") == 0 && i + 1 < argc)
            management_socket = argv[++i];
        else if (strcmp(argv[i], "--no-capture") == 0)
            do_capture = false;
        /* Capture policy: portal-required on Linux, never direct fallback. */
        else if (strcmp(argv[i], "--capture-unattended") == 0)
            capture_unattended = true;
        else if (strcmp(argv[i], "--capture-forget-on-stall") == 0)
            capture_forget_on_stall = true;
        else if (strcmp(argv[i], "--capture-consent-timeout-ms") == 0) {
            if (++i >= argc || !argv[i][0]) {
                fprintf(stderr, "ERROR: capture consent timeout requires 1..180000 ms\n");
                return 1;
            }
            char *end = NULL;
            unsigned long ms = strtoul(argv[i], &end, 10);
            if (*end || ms < 1 || ms > 180000) {
                fprintf(stderr, "ERROR: capture consent timeout requires 1..180000 ms\n");
                return 1;
            }
            capture_consent_timeout_ms = (uint32_t)ms;
        }
        else if (strcmp(argv[i], "--capture-output") == 0) {
            if (++i >= argc || !argv[i][0]) {
                fprintf(stderr, "ERROR: --capture-output requires an output index or device name\n");
                return 1;
            }
#if defined(_WIN32) || defined(__APPLE__)
            capture_output = argv[i];
#else
            fprintf(stderr, "ERROR: --capture-output is not supported on Linux: "
                            "PipeWire capture picks the source in the ScreenCast portal dialog\n");
            return 1;
#endif
        }
        else if (strcmp(argv[i], "--capture-max-size") == 0) {
            /* Each side 0 (unbounded) or 64..16384, not both 0. */
            char *end = NULL;
            unsigned long mw = 0, mh = 0;
            bool ok = ++i < argc && argv[i][0] >= '0' && argv[i][0] <= '9';
            if (ok) {
                mw = strtoul(argv[i], &end, 10);
                ok = (*end == 'x' || *end == 'X') && end[1] >= '0' && end[1] <= '9';
            }
            if (ok) {
                mh = strtoul(end + 1, &end, 10);
                ok = !*end && (mw || mh) &&
                     (!mw || (mw >= MD_INPUT_MIN_SCREEN_DIMENSION && mw <= 16384)) &&
                     (!mh || (mh >= MD_INPUT_MIN_SCREEN_DIMENSION && mh <= 16384));
            }
            if (!ok) {
                fprintf(stderr, "ERROR: --capture-max-size requires WxH, each 0 (unbounded) "
                                "or %u..16384, not both 0\n", MD_INPUT_MIN_SCREEN_DIMENSION);
                return 1;
            }
            /* Every backend scales: SCK in hardware, DXGI on the GPU,
             * PipeWire on the CPU. */
            capture_max_w = (uint32_t)mw;
            capture_max_h = (uint32_t)mh;
        }
        else if (strcmp(argv[i], "--npub") == 0 && i + 1 < argc)
            fips_npub = argv[++i];
        else if (strcmp(argv[i], "--fips-control") == 0 && i + 1 < argc)
            fips_control_socket = argv[++i];
        else if (strcmp(argv[i], "--fips-mode") == 0 && i + 1 < argc)
            fips_mode = argv[++i];
        else if (strcmp(argv[i], "--fips-config") == 0 && i + 1 < argc)
            fips_config = argv[++i];
        else if (strcmp(argv[i], "--fips-stun") == 0 && i + 1 < argc) {
            if (fips_stun_count == MD_FIPS_EMBED_STUN_MAX) {
                fprintf(stderr, "ERROR: at most %d --fips-stun servers\n", MD_FIPS_EMBED_STUN_MAX);
                return 1;
            }
            fips_stun[fips_stun_count++] = argv[++i];
        }
        else if (strcmp(argv[i], "--fips-ready-timeout") == 0 && i + 1 < argc)
            fips_ready_timeout_ms = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bunker") == 0 && i + 1 < argc)
            bunker_uri = argv[++i];
        else if (strcmp(argv[i], "--dbus-signer") == 0)
            use_dbus_signer = true;
        else if (strcmp(argv[i], "--socket-signer") == 0) {
            use_socket_signer = true;
            socket_path = (i + 1 < argc && argv[i + 1][0] != '-')
                ? argv[++i] : NULL;
        }
        else if (strcmp(argv[i], "--auto-signer") == 0)
            auto_signer = true;
        else if (strcmp(argv[i], "--relay") == 0 && i + 1 < argc) {
            if (relay_count < 16)
                relay_urls[relay_count++] = argv[++i];
            announcement_relays_configured = relay_count > 0;
        }
        /* Wayland input options: kept together, independent of capture flags. */
        else if (strcmp(argv[i], "--input-backend") == 0 ||
                 strcmp(argv[i], "--input-wayland-display") == 0) {
            bool backend = strcmp(argv[i], "--input-backend") == 0;
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                fprintf(stderr, "Missing input option value\n");
                return 1;
            }
            if (backend) input_options.backend = argv[++i];
            else input_options.wayland_display = argv[++i];
        }
        else if (!strcmp(argv[i], "--capability-policy")) {
            if (capability_policy_path || i + 1 == argc) {
                fprintf(stderr, "ERROR: --capability-policy requires one absolute path\n");
                return 1;
            }
            capability_policy_path = argv[++i];
        }
        else if (!strcmp(argv[i],"--clipboard") && i+1<argc) {
            int d=md_clipboard_directions_parse(argv[++i]);
            if (d<0) { fprintf(stderr,"ERROR: --clipboard requires off|send|receive|both\n"); return 1; }
            clipboard_policy=(uint8_t)d;
        }
        else if (strcmp(argv[i], "--no-input") == 0)
            no_input = true;
        else if (strcmp(argv[i], "--mcp-http-bind") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                fprintf(stderr, "Missing --mcp-http-bind address\n");
                return 1;
            }
            mcp_http_bind = argv[++i];
        }
        else if (strcmp(argv[i], "--with-stream") == 0)
            with_stream = true;
        else if (strcmp(argv[i], "--mcp") == 0)
            mcp_stdio = true;
        else if (strcmp(argv[i], "--mcp-computer") == 0)
            mcp_computer = true;
        else if (strcmp(argv[i], "--local") == 0)
            mcp_local = true;
        else if (strcmp(argv[i], "--local-allow-app") == 0) {
#ifdef MD_HAVE_SCREENSHOT
            if (i + 1 == argc || local_apps.count == LOCAL_COMPUTER_APPS_MAX ||
                argv[i + 1][0] == '-' || !local_computer_app_id_valid(argv[i + 1])) {
                fprintf(stderr, "ERROR: --local-allow-app requires an exact bundle ID (max %d apps)\n",
                        LOCAL_COMPUTER_APPS_MAX);
                return 1;
            }
            local_apps.apps[local_apps.count++] = argv[++i];
#else
            fprintf(stderr, "ERROR: --local-allow-app requires a screenshot-enabled build\n");
            return 1;
#endif
        }
        else if (strncmp(argv[i], "--mcp-tree-format=", 18) == 0 ||
                 strcmp(argv[i], "--mcp-tree-format") == 0) {
            const char *format = argv[i][17] == '=' ? argv[i] + 18
                : (i + 1 < argc ? argv[++i] : "");
            if (strcmp(format, "json") == 0)
                mcp_tree_format = MD_MCP_TREE_FORMAT_JSON;
            else if (strcmp(format, "compact") == 0)
                mcp_tree_format = MD_MCP_TREE_FORMAT_COMPACT;
            else {
                fprintf(stderr, "Invalid --mcp-tree-format: expected json or compact\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--mcp-token-file") == 0 && i + 1 < argc)
            mcp_token_file = argv[++i];
        else if (strcmp(argv[i], "--mcp-allow-file") == 0 && i + 1 < argc)
            mcp_allow_file = argv[++i];
        else if (strcmp(argv[i], "--mcp-allow-host-list") == 0)
            mcp_allow_host_list = true;
        else if (strcmp(argv[i], "--mcp-public-url") == 0 && i + 1 < argc) {
            if (mcp_public_url_count == 32) {
                fprintf(stderr, "Too many --mcp-public-url values (max 32)\n");
                return 1;
            }
            mcp_public_urls[mcp_public_url_count++] = argv[++i];
        }
        else if (strcmp(argv[i], "--mcp-allow-npub") == 0 && i + 1 < argc) {
            if (mcp_allow_npub_count == 32) {
                fprintf(stderr, "Too many --mcp-allow-npub values (max 32)\n");
                return 1;
            }
            mcp_allow_npubs[mcp_allow_npub_count++] = argv[++i];
        }
        else if (strcmp(argv[i], "--mcp-http") == 0) {
            mcp_http = true;
            if (i + 1 < argc && argv[i + 1][0] != '-')
                mcp_http_port = (uint16_t)atoi(argv[++i]);
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
    }

    MdCapabilityPolicy capability_policy;
    if (!md_capability_policy_load(capability_policy_path, &capability_policy)) {
        fprintf(stderr, "ERROR: invalid or non-private capability policy\n");
        return 1;
    }

#ifndef MD_HAVE_PORTAL_INPUT
    if (input_options.backend && !strcmp(input_options.backend, "portal")) {
        fprintf(stderr, "ERROR: portal input backend is not available in this build\n");
        return 1;
    }
#endif
    if ((input_options.backend && strcmp(input_options.backend, "auto") &&
         strcmp(input_options.backend, "uinput") && strcmp(input_options.backend, "portal") &&
         strcmp(input_options.backend, "wayland")) ||
        (input_options.backend && !strcmp(input_options.backend, "wayland") &&
         (!input_options.wayland_display || input_options.wayland_display[0] != '/')) ||
        (input_options.wayland_display &&
         (!input_options.backend || strcmp(input_options.backend, "wayland")))) {
        fprintf(stderr, "Invalid input selection: wayland requires an absolute --input-wayland-display path\n");
        return 1;
    }

    bool mcp = mcp_stdio || mcp_http;
#ifdef MD_HAVE_SCREENSHOT
    if (local_apps.count && !mcp_local) {
        fprintf(stderr, "ERROR: --local-allow-app requires --local\n");
        return 1;
    }
    if (mcp_local && !local_computer_profile_valid(mcp_stdio, mcp_http, with_stream, mcp_computer,
            do_capture, no_input, managed || attended || capture_unattended || management_socket ||
            capability_policy_path || mcp_token_file || mcp_allow_file || mcp_allow_host_list ||
            mcp_public_url_count || mcp_allow_npub_count ||
            (input_options.backend && strcmp(input_options.backend, "auto")))) {
        fprintf(stderr, "ERROR: --local requires --mcp --mcp-computer with attended capture and default input; "
                        "no HTTP, streaming, management or additional grants\n");
        return 1;
    }
#else
    if (mcp_local) {
        fprintf(stderr, "ERROR: --local requires a screenshot-enabled build\n");
        return 1;
    }
#endif
    if (mcp_computer && (!mcp || no_input)) {
        fprintf(stderr, "ERROR: --mcp-computer requires MCP and cannot be combined with --no-input\n");
        return 1;
    }
#ifndef MD_HAVE_SCREENSHOT
    if (mcp_computer) {
        fprintf(stderr, "ERROR: --mcp-computer requires a screenshot-enabled build\n");
        return 1;
    }
#endif
    if ((with_stream && !mcp) || (mcp_stdio && mcp_http) || (mcp_http_bind && !mcp_http) ||
        (mcp && !with_stream && signaling_option)) {
        fprintf(stderr, "ERROR: --with-stream requires one MCP transport; --mcp-http-bind requires HTTP; "
                        "standalone MCP cannot use video-session Nostr/FIPS/signer options\n");
        return 1;
    }
    /* In MCP mode a relay serves only the host-allowlist NIP-98 source. */
    if ((mcp_allow_host_list && !mcp_http) ||
        (mcp && !with_stream && relay_count && !mcp_allow_host_list)) {
        fprintf(stderr, "ERROR: --mcp-allow-host-list requires --mcp-http; in MCP mode "
                        "--relay requires --mcp-allow-host-list\n");
        return 1;
    }

    /* MCP does not use video session negotiation, Nostr or its session log.
     * Enter before allocating them, and reserve stdout for JSON-RPC. */
    if (managed && mcp && !with_stream) {
        fprintf(stderr, "ERROR: --managed is a video host mode, not an MCP transport\n");
        return MD_HOST_EXIT_CONFIG;
    }
    input_options.no_interaction = managed;
    if (with_stream && mcp_stdio && (*protocol_fd = host_reserve_stdio()) < 0) {
        fprintf(stderr, "ERROR: cannot reserve stdout for JSON-RPC\n");
        return 1;
    }
    if (mcp_local) capability_policy.enabled = capability_policy.stdio = MD_FEATURE_SCREENSHOT;
    if (!host_instance_lock(instance, capability_policy.enabled != 0)) return 1;
    HostServices services;
#if defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO)
    MdSckAudioSource sck_audio;
#endif
    if (!host_services_init(&services, &capability_policy)) {
        fprintf(stderr, "ERROR: cannot initialize capability host generation\n");
        return 1;
    }
    MdMcpBridgeConfig http_auth = {
        .http_token_file = mcp_token_file,
        .http_public_urls = mcp_public_urls,
        .http_public_url_count = mcp_public_url_count,
        .http_allow_npubs = mcp_allow_npubs,
        .http_allow_npub_count = mcp_allow_npub_count,
        .http_allow_file = mcp_allow_file,
    };
    if (mcp && !with_stream) {
        host_services_start_files(&services, instance);
        if (mcp_allow_host_list && relay_count == 0)
            relay_urls[relay_count++] = MD_DEFAULT_RELAY;
        const MdCaptureConfig capture_config = {
            .no_interaction = managed,
            .show_cursor = true,
            .unattended = managed || capture_unattended,
            .consent_timeout_ms = capture_consent_timeout_ms,
            .output = capture_output,
            .max_width = capture_max_w,
            .max_height = capture_max_h,
        };
        services.computer_opt_in = mcp_computer;
#ifdef MD_HAVE_SCREENSHOT
        LocalComputerPlatform *local_platform = NULL;
        if (mcp_local) {
            local_platform = local_computer_platform_open(&local_apps, capture_output);
            if (!local_platform) { host_services_destroy(&services); return 1; }
            services.local_computer = local_platform;
        }
#endif
        int result = host_run_mcp(mcp_stdio, mcp_http, mcp_http_port, auto_accessibility && !mcp_local,
                            accessibility_grace_ms,
                            mcp_http_bind, no_input, &input_options, mcp_tree_format,
                            &http_auth, mcp_allow_host_list ? relay_urls : NULL,
                            relay_count, do_capture, &services,
                            &capture_config, management_socket);
#ifdef MD_HAVE_SCREENSHOT
        local_computer_platform_close(local_platform);
#endif
        return result;
    }

    /* Video mode only: progress and readiness lines must reach a pipe
     * (container log, supervisor) when printed. MCP returned above with
     * stdout untouched; its stdio transport owns fd 1 via write(2). */
#ifdef _WIN32
    /* UCRT treats _IOLBF as full buffering, including redirected output. */
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 0);
#endif

    if (md_host_lifecycle_init(managed) != 0) {
        fprintf(stderr, "ERROR: cannot install termination handlers\n");
        return 1;
    }
#ifndef _WIN32
    pthread_sigmask(SIG_UNBLOCK, &term_signals, NULL);
#endif

    md_host_lifecycle_event("starting", 0);
    if (bitrate<MD_ENCODER_MIN_BITRATE || bitrate>MD_ENCODER_MAX_BITRATE ||
        !fps || fps>MD_QUALITY_MAX_FPS || capture_max_w>MD_QUALITY_MAX_DIMENSION || capture_max_h>MD_QUALITY_MAX_DIMENSION) {
        fprintf(stderr,"ERROR: host quality policy exceeds capture/encoder limits (bitrate 100000..100000000, fps 1..240, size <=16384)\n");
        return MD_HOST_EXIT_CONFIG;
    }
    if (managed && (bunker_uri || auto_signer ||
        use_dbus_signer || use_socket_signer)) {
        fprintf(stderr, "ERROR: --managed requires a pre-bound host account, not interactive/auto signer options\n");
        return MD_HOST_EXIT_CONFIG;
    }
    printf("metadesk-host v0.1.0\n");
    printf("  port:      %u\n", port);
    printf("  fps:       %u\n", fps);
    printf("  bitrate:   %u bps\n", bitrate);
    printf("  encoder:   %s\n", encoder_name ? encoder_name
           : use_nvenc ? "NVENC preferred; HW/OS, OpenH264, optional x264 fallback"
                       : "non-NVENC HW/OS, OpenH264, optional x264 fallback");
    printf("  capture:   %s\n", do_capture ? "enabled" : "disabled");
    if (fips_npub)
        printf("  fips:      %.*s...\n", 12, fips_npub);
    printf("\n");

    /* ── Signer initialization ────────────────────────────────── */
    MdSigner *signer = NULL;
    MdAccountStartup account = {0};
    bool explicit_signer = bunker_uri || use_dbus_signer || use_socket_signer || auto_signer;
    if (!explicit_signer) {
        int rc = md_account_startup_open(MD_ACCOUNT_HOST, &account);
        if (rc) {
            const char *detail = account.detail.text;
            fprintf(stderr, "ERROR: host account restore: %s%s%s\n", md_accounts_error_string(rc),
                    *detail ? "; " : "", detail);
            if (rc == MD_SIGNER_ERR_NIP46_RELAY_START || rc == MD_SIGNER_ERR_NIP46_UNVERIFIED ||
                rc == MD_SIGNER_ERR_NIP46_UNANSWERED || rc == MD_SIGNER_ERR_NIP46_NO_OK ||
                rc == MD_SIGNER_ERR_NIP46_REJECTED ||
                rc == MD_SIGNER_ERR_CONNECT || rc == MD_SIGNER_ERR_TIMEOUT ||
                rc == MD_ACCOUNTS_BUSY || rc == MD_CREDENTIAL_UNAVAILABLE) return 1;
            return managed ? MD_HOST_EXIT_CONFIG : 1;
        }
        signer = md_signer_ref(md_account_binding_signer(account.binding));
    } else if (bunker_uri) {
        printf("host: connecting to NIP-46 bunker...\n");
        signer = md_signer_create_nip46(bunker_uri, 30000);
    } else if (use_dbus_signer) {
        printf("host: connecting to NIP-55L D-Bus signer...\n");
        signer = md_signer_create_nip55l();
    } else if (use_socket_signer || auto_signer) {
        if (use_socket_signer) {
            printf("host: connecting to NIP-5F socket signer...\n");
            signer = md_signer_create_nip5f(socket_path);
        }
        if (!signer && auto_signer) {
            printf("host: auto-detecting signer...\n");
            signer = md_signer_auto_detect();
        }
    }
    if (managed && !signer) {
        fprintf(stderr, "ERROR: managed host needs a provisioned, bound host account; run account add/bind-role interactively\n");
        md_account_startup_clear(&account);
        return MD_HOST_EXIT_CONFIG;
    }
    /* If no signer from CLI, log that Nostr features require a signer */
    if (with_stream && mcp_allow_host_list && !account.binding) {
        fprintf(stderr, "ERROR: --mcp-allow-host-list needs a saved host role\n");
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        return 1;
    }
    if (signer) {
        printf("host: signer ready (%s)\n",
               md_signer_type_name(md_signer_get_type(signer)));
    } else if (explicit_signer) {
        fprintf(stderr, "ERROR: requested signer backend not available\n");
        return 1;
    }
    /* auto: an answering fipsd is the user's choice of transport and wins;
     * otherwise the embedded node, if it was given a way to be found. The
     * rest of start-up then runs exactly as for the mode chosen. */
    if (!strcmp(fips_mode, "auto")) {
        char why[512];
        bool embed = false;
        if (bind_addr) {
            snprintf(why, sizeof(why), "--bind asks for direct TCP");
        } else if (!fips_config && !fips_stun_count) {
            snprintf(why, sizeof(why), "no --fips-stun or --fips-config for an embedded node");
        } else if (fips_config && fips_stun_count) {
            fips_mode = "both"; /* refused below with the usage line */
        } else {
            embed = md_fips_embed_auto(fips_control_socket, 2000, why, sizeof(why));
        }
        if (strcmp(fips_mode, "both")) {
            printf("host: FIPS mode auto: %s (%s)\n", embed ? "embedded node" : "daemon", why);
            fips_mode = embed ? "embedded" : "daemon";
            if (embed) {
                fips_control_socket = NULL;
            } else {
                fips_config = NULL;
                fips_stun_count = 0;
            }
        }
    }
    bool fips_embedded = !strcmp(fips_mode, "embedded");
    if ((!fips_embedded && (strcmp(fips_mode, "daemon") || fips_config || fips_stun_count)) ||
        (fips_embedded && (bind_addr || fips_control_socket || !fips_config == !fips_stun_count))) {
        fprintf(stderr, "ERROR: --fips-mode is daemon, embedded or auto; embedded needs --fips-stun URL or "
                        "--fips-config FILE (not both) and excludes --bind and --fips-control\n");
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        return 1;
    }
    if (fips_embedded && !md_fips_embed_supported()) {
        fprintf(stderr, "ERROR: this build has no embedded FIPS node; use --fips-mode daemon or --bind\n");
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        return 1;
    }
    if (fips_embedded && !signer) {
        fprintf(stderr, "ERROR: --fips-mode embedded requires a signer for Nostr session authorization\n");
        md_account_startup_clear(&account);
        return 1;
    }
    if (fips_npub && !signer) {
        fprintf(stderr, "ERROR: host --npub requires a signer for Nostr session authorization\n");
        fprintf(stderr, "  Bind a host account or use --auto-signer, --socket-signer, --dbus-signer, or --bunker.\n");
        return 1;
    }

    char expected_client_pk[65] = {0};
    if (fips_npub) {
        if (md_fips_npub_to_pubkey_hex(fips_npub, expected_client_pk,
                                       sizeof(expected_client_pk)) != 0) {
            fprintf(stderr, "ERROR: --npub must be a valid bech32 FIPS/Nostr npub identity\n");
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            return 1;
        }
    }
    /* The identity rule below is the external daemon's: its node key is the
     * host account key. An embedded node has its own key (md-yqcl.7), named
     * to each client in the sealed acceptance instead. */
    if (fips_npub && !fips_embedded) {
        if (!bind_addr)
            printf("host: FIPS mode — accepting connections via fips0 TUN\n");

        printf("host: checking FIPS daemon health...\n");
        if (host_check_fips_daemon(fips_control_socket, 5000) != 0) {
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            return 1;
        }
        /* Compare our checked host identity, not the expected peer, with the
         * actual daemon's show_status identity. Missing identity fails closed. */
        MdFipsControlResponse status;
        md_fips_control_response_init(&status);
        MdFipsControlResult result = md_fips_control_request(fips_control_socket,
            "show_status", NULL, 5000, &status);
        cJSON *node = status.data ? cJSON_GetObjectItemCaseSensitive(status.data, "npub") : NULL;
        char node_pk[65] = {0};
        int rc = MD_ACCOUNTS_INVALID;
        if (result == MD_FIPS_CONTROL_OK && cJSON_IsString(node) &&
            !md_fips_npub_to_pubkey_hex(node->valuestring, node_pk, sizeof(node_pk))) {
            if (account.binding) rc = md_accounts_check_fips_host(account.accounts, node_pk);
            else {
                char *host_pk = NULL;
                rc = md_signer_check_connection(signer);
                if (!rc) rc = md_signer_get_pubkey(signer, &host_pk);
                if (!rc && (!host_pk || strcmp(host_pk, node_pk))) rc = MD_ACCOUNTS_FIPS_KEY_MISMATCH;
                free(host_pk);
            }
        }
        md_fips_control_response_free(&status);
        if (rc) {
            fprintf(stderr, "ERROR: FIPS host identity check refused: %s (requires show_status npub matching host signer)\n",
                    md_accounts_error_string(rc));
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            return 1;
        }
    }

    int exit_status = 1;
    MdHostAccess access;
    if (md_host_access_init(&access)) {
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        return 1;
    }
    host_services_start_files(&services, instance);
    md_host_access_lifecycle(&access, managed, "starting");
    MdManagementIpc *management = NULL;
    /* Initialize session state */
    MdSession session;
    md_session_init(&session);

    /* Session log for agent monitoring (M2.4) */
    MdSessionLogConfig slog_cfg = {
        .signer  = signer,
        .publish = publish_session_log,
    };
    MdSessionLog *session_log = md_session_log_create(&slog_cfg);
    if (session_log)
        printf("host: session log ready\n");

    /* Host context (needed before TCP for nostr callbacks) */
    HostCtx ctx = {
        .session     = &session,
        .session_log = session_log,
        .capture_required = do_capture,
        .startup_budget_ms = md_capture_consent_timeout_ms(&(MdCaptureConfig){
            .consent_timeout_ms = capture_consent_timeout_ms, .unattended = capture_unattended}),
        .quality_policy = {capture_max_w, capture_max_h, bitrate, fps},
        .access = &access,
        .services = &services,
        .attended = attended,
        .source_pinned = host_services_pin_source(&services, do_capture),
        .route = { .peer = fips_embedded ? NULL : fips_npub,
                   .control_socket = fips_control_socket,
                   .timeout_ms = fips_ready_timeout_ms },
        .clipboard_policy=clipboard_policy,
        .supported_caps = MD_HOST_ACCESS_CAPS & (no_input ? ~MD_CAP_INPUT : MD_HOST_ACCESS_CAPS),
    };
    if (ctx.source_pinned) ctx.supported_caps &= ~MD_CAP_MONITOR;
    if (!md_clipboard_backend() || !clipboard_policy) ctx.supported_caps &= ~MD_CAP_CLIPBOARD;
    pthread_mutex_init(&ctx.client_mu, NULL);
    host_services_bind_status(&services,&access);
    ctx.next_feature_activity = atomic_load(&services.generation) & UINT64_C(0x3fffffffffffffff);
    services.stream_data = &ctx;
    services.stream_stop = host_stop_stream_feature;
    HostAudioMode audio_mode = {
        .source_built = HOST_AUDIO_SOURCE_BUILT, .capture = do_capture, .co_host = with_stream,
        .mcp_stdio = mcp_stdio, .managed = managed, .attended = attended,
        .capture_unattended = capture_unattended,
    };
    uint32_t offered_features = host_audio_stream_offer(
        capability_policy.enabled & ~(uint32_t)MD_FEATURE_SHELL, &audio_mode);
    if (!do_capture) offered_features &= ~(uint32_t)MD_FEATURE_SCREENSHOT;
#ifndef MD_HAVE_SCREENSHOT
    offered_features &= ~(uint32_t)MD_FEATURE_SCREENSHOT;
#endif
#ifdef HAVE_HOST_PTY
    host_pty_attach(&services, &(HostPtyConfig){.changed = host_pty_changed, .data = &ctx,
                                                .env = host_pty_locale_env()});
#ifdef HAVE_PTY_POSIX
    if (services.pty.instance && !host_pty_posix_register(services.pty.instance))
        host_services_status_set(&services, MD_FEATURE_SHELL, HOST_FEATURE_FAILED);
#endif
    if (host_pty_ready(services.pty.instance)) offered_features |= MD_FEATURE_SHELL;
#endif
    const uint32_t file_bits = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE;
    offered_features = (offered_features & ~file_bits) | host_files_viewer_ready(
        host_services_files(&services), md_clipboard_backend() && (clipboard_policy & MD_CLIPBOARD_SEND));
    for (uint32_t bit = MD_FEATURE_FILES_READ; bit <= MD_FEATURE_FILES_WRITE; bit <<= 1)
        if (offered_features & bit) host_services_status_arm(&services, bit);
    md_host_access_set_features(&access, offered_features);
    pthread_mutex_init(&ctx.input_mu, NULL);
    pthread_mutex_init(&ctx.desktop_access_mu, NULL);
    if (!with_stream) md_desktop_access_init(&ctx.desktop_access, auto_accessibility);
    md_host_access_desktop(&access, ctx.desktop_access.status);
    md_cond_init_monotonic(&ctx.capture_control_cv);
    if (expected_client_pk[0])
        strncpy(ctx.expected_client_pk, expected_client_pk, sizeof(ctx.expected_client_pk) - 1);

    MdNostr *nostr = NULL;
    MdFipsEmbed *fips_node = NULL;
    MdStreamServer *srv = NULL;
    MdEncoder *encoder = NULL;
    MdInput *input = NULL;
    MdA11yCtx *a11y = NULL, *mcp_a11y = NULL;
    MdAgent *agent = NULL;
    MdDesktopAccess mcp_desktop = {0};
    MdDesktopAccessGroup desktop_group;
    bool desktop_group_ready = false;
    HostMcpWorker mcp_worker = { .host = &ctx };
    HostMcpAcl *borrowed_acl = NULL;
    pthread_t cap_thread = 0;
    bool cap_thread_started = false;
    CaptureThread cap_thr_ctx = {0};
    uint32_t display_width = 0, display_height = 0, client_num = 0;
    MdCaptureRect output_rect = {0};
    bool early_capture = with_stream || ctx.source_pinned;
    bool prepare_direct_listener = false;
    bool pair_portal = false;
    MdInputConfig input_cfg = input_options;
#ifdef MD_HAVE_PORTAL_INPUT
    if (do_capture && !no_input) {
        const char *backend = input_cfg.backend;
        if (backend && !strcmp(backend, "portal")) {
            pair_portal = true;
        } else if (!backend || !strcmp(backend, "auto")) {
            const char *session_type = getenv("XDG_SESSION_TYPE");
            pair_portal = !managed && session_type && !strcmp(session_type, "wayland") &&
                md_input_portal_available();
            /* Resolve auto once before ScreenCast starts. Do not discover
             * RemoteDesktop later and establish an independent grant. */
            input_cfg.backend = pair_portal ? "portal" : "uinput";
        }
    }
#endif
    if (with_stream) {
        if (md_desktop_access_group_init(&desktop_group, auto_accessibility) != 0)
            goto shutdown;
        desktop_group_ready = true;
        md_desktop_access_group_attach(&desktop_group, &ctx.desktop_access);
        md_desktop_access_group_attach(&desktop_group, &mcp_desktop);
        mcp_desktop.grace_ms = accessibility_grace_ms;
        md_host_access_desktop(&access, ctx.desktop_access.status);
    }
    if (!early_capture || !do_capture) goto start_signaling;

arm_capture:
    ;
    strcpy(ctx.startup_output,ctx.pending_req.output);
    MdCaptureConfig cap_cfg = {
        .no_interaction = managed,
        .portal_input = pair_portal,
        .target_fps  = fps,
        .show_cursor = true,
        .unattended = capture_unattended || (early_capture && managed),
        .forget_authorization_on_stall = capture_forget_on_stall,
        .consent_timeout_ms = capture_consent_timeout_ms,
        .output = ctx.startup_output[0] ? ctx.startup_output : capture_output,
        .max_width = capture_max_w,
        .max_height = capture_max_h,
    };
#if defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO)
    if (host_audio_prepare_sck(&services, &sck_audio)) cap_cfg.sck_audio = &sck_audio;
#endif
#ifdef __APPLE__
    /* Capture provides the geometry used to open the encoder, so automatic
     * selection requests VT's input up front. If VT cannot open, the CPU
     * fallback reads the same NV12 surfaces without rearming consent. */
    /* Keep the native path opt-in until the FFmpeg/VT 1080p delay is resolved. */
    const char *native_nv12 = getenv("MD_SCK_NATIVE_NV12");
    cap_cfg.sck_native_nv12 = native_nv12 && !strcmp(native_nv12, "1") &&
        (!encoder_name || !strcmp(encoder_name, "h264_videotoolbox"));
#endif
    ctx.capture_screenshot_enabled = (services.policy->enabled & MD_FEATURE_SCREENSHOT) != 0;
    MD_PERF_MARK(capture_start);
    services.capture = host_capture_owner_create(&cap_cfg);
    HostCaptureFrame first;
    int capture_status = host_capture_owner_arm(services.capture, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &first);
    if (!capture_status) MD_PERF_MARK(capture_ready);
    if (capture_status && (services.policy->enabled & MD_FEATURE_SCREENSHOT))
        host_services_status_set(&services,MD_FEATURE_SCREENSHOT,
            capture_status == MD_CAPTURE_INTERACTION_REQUIRED ? HOST_FEATURE_NEEDS_INTERACTION : HOST_FEATURE_FAILED);
    if (capture_status != 0) {
        if (capture_status == MD_CAPTURE_DESKTOP_LOCKED) {
            fprintf(stderr, "ERROR: desktop locked: unlock locally and retry screen sharing\n");
            md_host_lifecycle_event("desktop_locked", exit_status);
        } else if (capture_status == MD_CAPTURE_IDLE) {
            fprintf(stderr, "ERROR: screen capture started but delivered no first frame; "
                    "check that the host display is awake and retry\n");
        } else if (capture_status == MD_CAPTURE_CONSENT_TIMEOUT) {
            fprintf(stderr, "ERROR: local screen sharing approval timed out\n");
        } else if (capture_status == MD_CAPTURE_CONSENT_REFUSED) {
            fprintf(stderr, "ERROR: local screen sharing was cancelled or refused\n");
        } else if (capture_status == MD_CAPTURE_INTERACTION_REQUIRED) {
            fprintf(stderr, "ERROR: capture requires local screen sharing authorization\n");
        } else {
            fprintf(stderr, "ERROR: screen capture backend could not start or deliver a usable first frame\n");
        }
        if (managed && capture_status == MD_CAPTURE_INTERACTION_REQUIRED) {
            exit_status = MD_HOST_EXIT_CONFIG;
            md_host_access_lifecycle(&access, managed, "needs_interaction");
            md_host_lifecycle_event("needs_interaction", exit_status);
        }
        if (ctx.session_requested)
            host_reject_request(&ctx, host_capture_start_rejection(capture_status));
#ifdef _WIN32
        /* Legacy DXGI startup can be retried by a new authorized viewer. A
         * locally armed profile must never rearm capture from a request. */
        if (!early_capture) {
            host_capture_owner_destroy(services.capture);
            services.capture = NULL;
            host_rearm_request(&ctx);
            printf("host: capture start failed; waiting for a fresh session request\n");
            if (host_wait_prepared_request(&ctx, nostr, no_input, account.binding))
                goto arm_capture;
        }
#endif
        goto shutdown;
    }
#ifdef MD_HAVE_SCREENSHOT
    services.screenshot = host_screenshot_service_slot(&services);
    ctx.screenshot_service = services.screenshot.instance;
    if (!ctx.screenshot_service)
        md_host_access_remove_features(&access, MD_FEATURE_SCREENSHOT);
#endif
    bool audio_source_armed = false;
#if defined(__APPLE__) && defined(MD_HAVE_HOST_AUDIO)
    if (cap_cfg.sck_audio) {
        uint64_t generation;
        audio_source_armed = host_audio_arm(&services, "system", &generation) != NULL;
    }
#endif
#ifdef __APPLE__
    ctx.capture_native_nv12 = first.frame.gpu_handle != NULL;
#endif
    display_width = first.frame.width;
    display_height = first.frame.height;
    output_rect = first.rect;
    md_capture_outputs(&ctx.outputs);
    if (ctx.pending_req.output[0]) strcpy(ctx.outputs.selected,ctx.pending_req.output);
    else if (capture_output && !strcmp(capture_output,"all")) strcpy(ctx.outputs.selected,"all");
    else if (output_rect.width) {
        for (size_t i=0;i<ctx.outputs.count;i++) if (!memcmp(&output_rect,&ctx.outputs.items[i].rect,sizeof(output_rect)))
            strcpy(ctx.outputs.selected,ctx.outputs.items[i].id);
    }
    printf("host: capture ready (%ux%u, first frame received)\n",
           display_width, display_height);
    if (nostr) goto start_listener;

start_signaling:
    if (fips_embedded) {
        char fips_err[256];
        /* The node meets its counterparts on the relays signaling uses. */
        if (relay_count == 0) relay_urls[relay_count++] = MD_DEFAULT_RELAY;
        MdFipsEmbedOpen open = { .role = "host", .config_path = fips_config,
                                 .relays = relay_urls, .relay_count = (size_t)relay_count,
                                 .stun_servers = fips_stun, .stun_count = fips_stun_count };
        fips_node = md_fips_embed_open(&open, fips_err, sizeof(fips_err));
        if (!fips_node || md_fips_embed_identity(fips_node, ctx.fips_node, NULL) != 0) {
            fprintf(stderr, "ERROR: embedded FIPS node failed to start: %s\n",
                    fips_node ? "no identity" : fips_err);
            goto shutdown;
        }
        ctx.fips_embed = fips_node;
        printf("host: embedded FIPS node %s (%s)\n", ctx.fips_node,
               fips_config ? "configured by --fips-config" : "meets each session's client node over the relays");
    }
    if (signer) {
        if (relay_count == 0) {
            relay_urls[0] = MD_DEFAULT_RELAY;
            relay_count = 1;
        }

        MdNostrCallbacks nostr_cbs = { 0 };
        nostr_cbs.on_dm = host_handle_dm;
        nostr_cbs.presence_host_caps = host_presence_caps;
        nostr_cbs.presence_host_node = host_presence_node;
        nostr_cbs.presence_userdata = &ctx;
        nostr_cbs.dm_userdata = &ctx;
        nostr_cbs.on_owner_revoked = host_owner_revoked;
        nostr_cbs.owner_userdata = &ctx;
        if (with_stream && mcp_allow_host_list) {
            borrowed_acl = host_mcp_acl_create_borrowed();
            if (!borrowed_acl) goto shutdown;
            ctx.mcp_acl = borrowed_acl;
        }
        nostr_cbs.on_acl_winner = host_acl_project;
        nostr_cbs.on_acl_readiness = host_acl_readiness;
        nostr_cbs.acl_userdata = &ctx;
        /* Callbacks may fire during create. */
        ctx.session_req_ch = go_channel_create(1);
        ctx.busy_started = pthread_create(&ctx.busy_thread, NULL, host_busy_worker, &ctx) == 0;
        if (!ctx.busy_started) fprintf(stderr, "host: admission busy replies unavailable\n");

        MdNostrConfig nostr_cfg = {
            .signer = signer,
            .owner = account.binding,
            .relay_urls = relay_urls,
            .relay_count = relay_count,
            .live_only_dms = true,
        };

        nostr = md_nostr_create(&nostr_cfg, &nostr_cbs);
        if (nostr) {
            pthread_mutex_lock(&g_host_request_mu);
            ctx.nostr = nostr;
            pthread_mutex_unlock(&g_host_request_mu);

            /* Wire nostr into session log for relay publishing */
            if (session_log)
                md_session_log_set_nostr(session_log, nostr);

            /* Relay connect and ACL replay progress while the node advertises.
             * Still decide reachability before management or admission replies. */
            host_wait_rendezvous(&ctx, fips_node, fips_config);

            char *host_key = NULL;
            if (md_signer_get_pubkey(signer, &host_key) == 0)
                management = md_management_start_host(&access, nostr, host_key, management_socket,
                    ctx.supported_caps, host_management_wake, &ctx, managed, account.binding,
                    announcement_relays_configured && !ctx.route.embedded_unavailable);
#ifndef _WIN32
            else
                fprintf(stderr, "host: management endpoint unavailable: cannot read host public key\n");
#endif
            free(host_key);
            if (!management) {
#ifdef _WIN32
                fprintf(stderr, "host: management endpoint unavailable/unsafe; use --management-socket with a local named-pipe path\n");

#endif
                if (managed || attended || management_socket) goto shutdown;
            }
            /* Subscribe to allowlist updates */
            md_nostr_refresh_allowlist(nostr);

            /* Only live (post-EOSE) requests are answered; announce readiness
             * at the catch-up -> live boundary, not before it. */
            bool history_ready = md_nostr_wait_history(nostr, 10000) == 0;
            if (!history_ready) {
                char *pending = md_nostr_pending_history_relays(nostr);
                fprintf(stderr, "host: WARNING: relay history catch-up (EOSE) not "
                        "confirmed; waiting for live delivery%s%s\n",
                        pending ? "; still pending: " : "", pending ? pending : "");
                free(pending);
            }

            const char *state = ctx.route.embedded_unavailable ? "degraded" : "waiting";
            md_host_access_lifecycle(&access, managed, state);
            md_host_lifecycle_event(state, 0);
            if (history_ready && !ctx.route.embedded_unavailable)
                printf("host: nostr bridge ready, waiting for session requests...\n");

            /* A locally armed, pinned source needs neither viewer-selected
             * capture nor a pre-accept FIPS peer check. Finish local setup
             * while the viewer negotiates; the accept loop still requires
             * a fresh authorized request before issuing a binding token. */
            prepare_direct_listener = !with_stream && ctx.source_pinned &&
                services.capture && !ctx.route.peer && !fips_node;
            if (!with_stream && !prepare_direct_listener &&
                !host_wait_prepared_request(&ctx, nostr, no_input, account.binding))
                goto shutdown;
        } else {
            if (fips_npub || account.binding) {
                fprintf(stderr, "ERROR: nostr bridge creation failed; authorized hosting cannot fall back to direct TCP\n");
                goto shutdown;
            }
            fprintf(stderr, "ERROR: nostr bridge creation failed\n");
        }
    }

    if (!host_running() || !nostr ||
        (!with_stream && !prepare_direct_listener && session.state != MD_SESSION_NEGOTIATING)) {
        fprintf(stderr, "ERROR: negotiated stream authorization required; direct TCP disabled\n");
        goto shutdown;
    }
    if (do_capture && !services.capture) goto arm_capture;

start_listener:
    ;
    /* Create TCP server */
    MdStreamTlsConfig stream_tls = { .enabled = true };
    srv = fips_node
        ? md_fips_embed_listen(fips_node, port, &stream_tls)
        : md_stream_server_create_tls(bind_addr, port, &stream_tls);
    if (!srv) {
        fprintf(stderr, "ERROR: failed to %s on port %u\n",
                fips_node ? "listen on the embedded FIPS node" : "bind TCP server", port);
        goto shutdown;
    }
    if (fips_node) md_stream_server_set_peer_filter(srv, host_fips_peer_filter, &ctx);
    if (md_stream_server_tls_fingerprint(srv, ctx.tls_cert_sha256) != 0) {
        goto shutdown;
    }
    md_host_access_lifecycle(&access, managed, "serving");
    printf("host: listening on %sport %u (pinned TLS 1.3 required)\n",
           fips_node ? "embedded FIPS node, " : "", port);

    if (!host_dimensions_are_valid(display_width, display_height)) {
        host_apply_fallback_dimensions(&display_width, &display_height,
                                       do_capture ? "capture unavailable"
                                                  : "capture disabled");
    }

    /* Initialize encoder (persistent across reconnections).
     * NV12/H.264 need even dimensions; a display with an odd edge (e.g. a
     * 1512x909 VM screen) is cropped by one row/column at encode time, while
     * input injection keeps the true display size. */
    MdQuality baseline=(do_capture || with_stream) ? md_quality_clamp(&(MdQuality){0},&ctx.quality_policy) : ctx.quality;
    uint32_t quality_w, quality_h;
    md_capture_fit_size(display_width, display_height, baseline.max_width,
        baseline.max_height, &quality_w, &quality_h);
    uint32_t enc_width  = quality_w & ~1u;
    uint32_t enc_height = quality_h & ~1u;
    MdEncoderConfig enc_cfg = {
        .width        = enc_width,
        .height       = enc_height,
        .bitrate      = baseline.bitrate,
        .fps          = baseline.fps,
        .prefer_nvenc = use_nvenc,
        .openh264_path = openh264_path,
        .encoder_name = encoder_name,
#ifdef __APPLE__
        .vt_native_input = ctx.capture_native_nv12,
#endif
    };

    MD_PERF_MARK(encoder_start);
    encoder = md_encoder_create(&enc_cfg);
    if (encoder) MD_PERF_MARK(encoder_ready);
    if (!encoder) {
        fprintf(stderr, "ERROR: failed to create encoder\n");
        if (ctx.session_requested) host_reject_request(&ctx, "capture_unavailable");
        goto shutdown;
    }
    printf("host: encoder ready (%s, %ux%u)\n",
           md_encoder_get_name(encoder),
           enc_width, enc_height);

    /* Initialize input injection (persistent) */
#ifdef MD_HAVE_PORTAL_INPUT
    if (pair_portal) input_cfg.portal_session = host_capture_owner_portal_session(services.capture);
#endif
    input_cfg.screen_width = display_width;
    input_cfg.screen_height = display_height;
    if (output_rect.width) {
        input_cfg.output_x = output_rect.x;
        input_cfg.output_y = output_rect.y;
        input_cfg.output_width = output_rect.width;
        input_cfg.output_height = output_rect.height;
    }
    input = no_input ? NULL : md_input_create(&input_cfg);
    if (!input || !md_input_is_ready(input)) {
        if ((managed && !no_input) || pair_portal) {
            fprintf(stderr, "ERROR: required input unavailable; use --no-input for a read-only host or authorize an interactive host\n");
            exit_status = MD_HOST_EXIT_CONFIG;
            if (managed) {
                md_host_access_lifecycle(&access, managed, "needs_interaction");
                md_host_lifecycle_event("needs_interaction", exit_status);
            }
            if (ctx.session_requested) host_reject_request(&ctx, "input_unavailable");
            goto shutdown;
        }
        fprintf(stderr, "WARNING: input injection unavailable\n");
    } else {
        printf("host: input injection ready (%ux%u)\n",
               display_width, display_height);
    }

    /* Open the accessibility backend only after a bound session has the
     * agent grant. The agent can handle input separately in the meantime. */
    /* Initialize agent action handler (persistent) */
    MdAgentConfig agent_cfg = {
        .a11y        = a11y,
        .input       = input,
        .tree_format = session.tree_format,
        .settle_ms   = MD_AGENT_DEFAULT_SETTLE_MS,
    };
    agent = md_agent_create(&agent_cfg);

    /* Set persistent host context fields */
    ctx.agent   = agent;
    ctx.input   = input;  /* raw human input injection for MD_PKT_INPUT */
#ifdef MD_HAVE_PORTAL_INPUT
    ctx.portal_session = input_cfg.portal_session;
#endif
    host_capture_sync_init(&ctx.sync, encoder, input, &ctx.input_mu,
                           &ctx.video_seq_end,
                           display_width, display_height, &output_rect);
    ctx.sync.geometry_mu = &ctx.client_mu;

    ctx.applied_quality=baseline;
    ctx.applied_quality_epoch=ctx.control_epoch;
    ctx.quality_pending=ctx.session_requested && do_capture && memcmp(&baseline,&ctx.quality,sizeof(baseline));
    if (!ctx.quality_pending) ctx.applied_quality_revision=ctx.quality_revision;
    /* Startup arms capture on this thread. A successful pthread_create
     * hands exclusive capture and encoder use to the worker until join. */
    if (services.capture) {
        cap_thr_ctx = (CaptureThread){ .host = &ctx, .owner = services.capture, .encoder = encoder };
        if (pthread_create(&cap_thread, NULL, capture_thread_func,
                           &cap_thr_ctx) == 0) {
            cap_thread_started = true;
            encoder = NULL;
        } else {
            fprintf(stderr, "ERROR: failed to start capture thread\n");
            goto shutdown;
        }
    }

    if (with_stream) {
        if (!host_running() || atomic_load(&ctx.capture_failed)) goto shutdown;
        if (!management && (services.policy->enabled || management_socket)) {
            management = md_management_start(&access,NULL,MD_MANAGEMENT_MCP_KEY,management_socket,
                ctx.supported_caps,host_management_wake,&ctx);
            if (!management && management_socket) goto shutdown;
        }
        if (services.policy->enabled & MD_FEATURE_SCREENSHOT) {
            if (!mcp_stdio && !(management && (managed || attended || capture_unattended))) {
                /* Background HTTP cannot borrow an attended capture source
                 * unless there is a qualified local interface. Legacy video
                 * capture remains independent of feature arming. */
                atomic_fetch_or(&services.disarmed,MD_FEATURE_SCREENSHOT);
                host_services_status_set(&services,MD_FEATURE_SCREENSHOT,HOST_FEATURE_DISABLED);
            }
        }
    }
    /* Stream-only and co-host share one live-audio rule (§2.9). */
    audio_mode.management = management != NULL;
    if ((services.policy->enabled & MD_FEATURE_AUDIO_LIVE) && !host_audio_live_indicator(&audio_mode)) {
        atomic_fetch_or(&services.disarmed, MD_FEATURE_AUDIO_LIVE);
        host_services_status_set(&services, MD_FEATURE_AUDIO_LIVE, HOST_FEATURE_DISABLED);
    }
#if defined(MD_HAVE_AUDIO_PIPEWIRE) || defined(MD_HAVE_WASAPI)
    if (host_audio_native_start(services.policy->enabled, &audio_mode)) {
#ifdef MD_HAVE_AUDIO_PIPEWIRE
        audio_source_armed = host_audio_pipewire_start(&services);
#else
        audio_source_armed = host_audio_wasapi_start(&services);
#endif
    }
#endif
    if (!(host_audio_stream_served(offered_features, &audio_mode, audio_source_armed) &
          MD_FEATURE_AUDIO_LIVE))
        md_host_access_remove_features(&access, MD_FEATURE_AUDIO_LIVE);
#ifdef MD_HAVE_SCREENSHOT
    if (services.screenshot.instance && host_screenshot_service_generation(ctx.screenshot_service)) {
        host_services_status_arm(&services,MD_FEATURE_SCREENSHOT);
        if (!host_capture_owner_available(services.capture)) host_mcp_capture_failed(&services);
    } else if (services.capture && (services.policy->enabled & MD_FEATURE_SCREENSHOT) &&
               !(atomic_load(&services.disarmed) & MD_FEATURE_SCREENSHOT)) {
        host_mcp_capture_failed(&services);
    }
#endif
    if (with_stream) {
        if (mcp_stdio) md_desktop_access_update(&mcp_desktop, MD_CAP_AGENT);
        /* The viewer can replace its a11y context on reconnect. MCP owns a
         * separate snapshot/change subscription, but shares native input. */
        mcp_a11y = host_mcp_a11y_open();
        if (!mcp_a11y && !services.policy->enabled) {
            host_mcp_serve_without_a11y(NULL);
            goto shutdown;
        }
        http_auth.a11y = mcp_a11y;
        http_auth.input = input;
        http_auth.input_mu = &ctx.input_mu;
        http_auth.tree_format = mcp_tree_format;
        http_auth.desktop_access = mcp_desktop.status;
        http_auth.http_desktop = mcp_http ? &mcp_desktop : NULL;
        http_auth.stdio_in_fd = mcp_stdio ? STDIN_FILENO : -1;
        http_auth.stdio_out_fd = *protocol_fd;
        http_auth.http_bind_addr = mcp_http_bind;
        http_auth.http_port = mcp_http ? (mcp_http_port ? mcp_http_port : MD_MCP_HTTP_DEFAULT_PORT) : 0;
        if (borrowed_acl && !host_mcp_acl_watch_borrowed(borrowed_acl, nostr)) {
            fprintf(stderr, "host[mcp]: cannot watch the stream host allowlist\n");
            goto shutdown;
        }
#ifdef MD_HAVE_SCREENSHOT
        host_mcp_computer_arm(&services, input, &ctx.input_mu, mcp_computer);
#endif
        host_mcp_configure_services(&http_auth, &services, borrowed_acl);
        mcp_worker.bridge = host_mcp_create_bridge(&http_auth, &services);
        if (mcp_worker.bridge && !mcp_a11y && !host_mcp_serve_without_a11y(mcp_worker.bridge))
            goto shutdown;
        MdMcpContext *context = md_mcp_server_context(md_mcp_bridge_get_server(mcp_worker.bridge));
        host_services_set_mcp(&services,context);
        host_mcp_acl_set_context(borrowed_acl,context);
        if (!mcp_worker.bridge || pthread_create(&mcp_worker.thread, NULL, host_cohost_mcp, &mcp_worker)) {
            fprintf(stderr, "host[mcp]: failed to start co-host transport\n");
            goto shutdown;
        }
        mcp_worker.started = true;
        fprintf(stderr, "host[mcp]: co-host serving on %s\n", mcp_stdio ? "stdio" : "HTTP");
    }

    /* No remote client can start its bind/ACK wait before this point. */
    exit_status = 0;
    ctx.capture_ready = cap_thread_started;
    if (ctx.session_requested && host_publish_session_accept(&ctx, account.binding) != 0) {
        host_reject_request(&ctx, ctx.accept_refusal ? ctx.accept_refusal : "request_refused");
        if (host_running() && !atomic_load(&ctx.capture_failed) &&
            (!ctx.capture_required || ctx.capture_ready) &&
            (!account.binding || md_account_binding_is_current(account.binding))) {
            host_rearm_request(&ctx);
        } else {
            exit_status = 1;
            g_running = 0; /* Use the normal backend cleanup below. */
        }
    }

    /* ══════════════════════════════════════════════════════════════
     * Client accept + stream loop
     *
     * The host accepts a client, streams until disconnect, then
     * loops back to accept the next connection.  Persistent resources
     * (encoder, capture, a11y, agent) stay alive across reconnections.
     * ══════════════════════════════════════════════════════════════ */
    while (host_running() && !atomic_load(&ctx.capture_failed)) {
        /* A consumed/expired grant must never be reused. Refused negotiations
         * return to the same long-lived DM subscription, not process exit. */
        if (!ctx.session_requested) {
            printf("host: ready for next authorized session request\n");
            if (host_next_session(&ctx, nostr, no_input, account.binding,
                                   &agent, &agent_cfg) != 0) {
                if (host_running()) exit_status = 1;
                break;
            }
        }
        /* Wait for client connection */
        printf("host: waiting for client...\n");
        MdStream *client = NULL;
        while (host_running() && !atomic_load(&ctx.capture_failed) && !client &&
               host_binding_pending(&ctx, (uint64_t)md_now_ms())) {
            client = md_stream_server_accept(srv, 1000);
            if (client) MD_PERF_MARK(host_tcp_tls_ready);
        }
        if (!host_running() || atomic_load(&ctx.capture_failed)) {
            md_stream_destroy(client);
            break;
        }
        if (!client) {
            host_rearm_request(&ctx); /* abandoned binding reservation */
            continue;
        }

        client_num++;
        printf("host: client #%u connected\n", client_num);

        /* Log connection */
        if (session_log)
            md_session_log_event(session_log, MD_SESSION_LOG_CONNECT,
                                 session.session_id,
                                 session.peer_npub[0] ? session.peer_npub : NULL,
                                 "TCP client connected");

        /* A candidate never reaches capture/tree/dispatch. Failed and reused
         * proofs close only that candidate, without replacing the active one. */
        if (host_bind_candidate(&ctx, client) != 0) {
            fprintf(stderr, "host: rejected unproven client #%u\n", client_num);
            md_stream_destroy(client);
            continue;
        }

        if (md_stream_start_liveness(client)) {
            host_finish_client(&ctx, client);
            continue;
        }

        /* Bind ACK is already on the wire; from now on only the writer sends. */
        uint32_t current_caps = host_grant_update(&ctx).grants.granted;
        if (host_policy_permit(&ctx, MD_CAP_CLIPBOARD))
            ctx.clipboard=md_clipboard_create(current_caps,md_clipboard_reverse(session.clipboard_directions));
        if (!ctx.clipboard && host_policy_permit(&ctx, MD_CAP_CLIPBOARD)) {
            fprintf(stderr,"host: %s\n",md_clipboard_unavailable_reason());
            host_finish_client(&ctx, client);
            continue;
        }
        MdDesktopAccessStatus desktop = {0};
        if (current_caps & MD_CAP_AGENT) {
            desktop = host_desktop_access(&ctx, true);
            if (!md_a11y_is_connected(a11y) && host_policy_permit(&ctx, MD_CAP_AGENT)) {
                /* First granted session, or retry a disconnected backend. */
                md_agent_destroy(agent);
                md_a11y_destroy(a11y);
                a11y = md_a11y_create();
                agent_cfg.a11y = a11y;
                agent_cfg.tree_format = session.tree_format;
                agent = ctx.agent = md_agent_create(&agent_cfg);
                if (!md_a11y_is_connected(a11y))
                    fprintf(stderr, "host: accessibility tree backend still unavailable\n");
            }
        }
        if (host_start_writer(&ctx, client)) {
            fprintf(stderr, "host: could not start connection writer\n");
            host_finish_client(&ctx, client);
            continue;
        }

        if (desktop.state && host_policy_permit(&ctx, MD_CAP_AGENT)) {
            /* Legacy clients already ignore the optional SESSION_INFO packet.
             * Their grant and compact/JSON tree payloads remain unchanged. */
            cJSON *info = cJSON_CreateObject();
            cJSON_AddItemToObject(info, "desktop_accessibility", md_desktop_access_json(desktop));
            char *json = cJSON_PrintUnformatted(info);
            cJSON_Delete(info);
            if (json) {
                pthread_mutex_lock(&ctx.client_mu);
                host_enqueue_control(&ctx, MD_PKT_SESSION_INFO, MD_CAP_AGENT, json, strlen(json));
                pthread_mutex_unlock(&ctx.client_mu);
                free(json);
            }
        }

        /* No stream/client lock is held during the potentially slow OS walk.
         * This connection owns the job and joins it before backend replacement. */
        MdAgentTreeJob *initial_tree = host_send_initial_tree(&ctx);

        /* ── Streaming loop ─────────────────────────────────────── */
        printf("host: streaming to client #%u (Ctrl+C to stop)\n", client_num);

        uint32_t last_stats_ms = md_stream_now_ms();
        uint32_t last_ping_ms = last_stats_ms;

        /* Adaptive bitrate controller for this connection */
        MdBitrateCtrlConfig br_cfg = {
            .max_bitrate = bitrate,
            .min_bitrate = bitrate / 16,  /* 1/16 of max as floor */
            .initial_bitrate = bitrate,
        };
        MdBitrateCtrl *br_ctrl = md_bitrate_ctrl_create(&br_cfg);
        uint32_t last_br = bitrate, last_rate_ms = last_stats_ms, fresh_rtt = 0;

        while (host_running() && !atomic_load(&ctx.capture_failed) && md_stream_is_connected(client)) {
#ifdef MD_HAVE_SCREENSHOT
            host_screenshot_pump(&ctx);
#endif
            host_file_pump(&ctx);
#ifdef MD_HAVE_HOST_AUDIO
            host_audio_live_pump(&ctx);
#endif
            host_expire_successor(&ctx);
            if (ctx.clipboard && !host_policy_permit(&ctx, MD_CAP_CLIPBOARD)) {
                md_clipboard_destroy(ctx.clipboard);
                ctx.clipboard = NULL;
            }
            if (initial_tree && !host_policy_permit(&ctx, MD_CAP_AGENT)) {
                free(md_agent_tree_finish(initial_tree));
                initial_tree = NULL;
            }
            char *clipboard_text=NULL; size_t clipboard_size=0;
            int clipboard_result = host_policy_permit(&ctx, MD_CAP_CLIPBOARD) ?
                md_clipboard_poll(ctx.clipboard,&clipboard_text,&clipboard_size) : 0;
            if (clipboard_result==1) {
                pthread_mutex_lock(&ctx.client_mu);
                /* Mixed native offers may also advertise plain text. Do not
                 * replace the viewer's clipboard mid-file-offer with that flavor. */
                if (!ctx.clipboard_files.watch || (!ctx.clipboard_files.pending.count &&
                    !ctx.clipboard_files.pinning && !ctx.clipboard_files.offer[0]))
                    host_enqueue_control(&ctx, MD_PKT_CLIPBOARD, MD_CAP_CLIPBOARD, clipboard_text, clipboard_size);
                pthread_mutex_unlock(&ctx.client_mu); free(clipboard_text);
            } else if (clipboard_result<0) fprintf(stderr,"host: clipboard read rejected (size, UTF-8 or platform unavailable)\n");
            char *tree = NULL;
            if (initial_tree && md_agent_tree_take(initial_tree, &tree) == 1) {
                free(md_agent_tree_finish(initial_tree));
                initial_tree = NULL;
                if (tree) {
                    pthread_mutex_lock(&ctx.client_mu);
                    host_enqueue_control(&ctx, MD_PKT_UI_TREE, MD_CAP_AGENT, tree, strlen(tree));
                    pthread_mutex_unlock(&ctx.client_mu);
                    free(tree);
                }
            }
            /* No successor token is published while this epoch is serving. */
            md_stream_server_reject_one(srv, 1);
            /* Check for incoming packets from client (non-blocking) */
            MdPacketHeader hdr;
            uint8_t *payload = NULL;
            int ret = md_stream_recv(client, &hdr, &payload, 10 /* 10ms poll */);

            if (ret == 0) {
                /* Do not publish a pre-action snapshot after an action update.
                 * Join outside client_mu so video continues during the wait. */
                if (hdr.type == MD_PKT_ACTION && initial_tree) {
                    free(md_agent_tree_finish(initial_tree));
                    initial_tree = NULL;
                }
                handle_client_packet(&ctx, &hdr, payload);
                if (hdr.type == MD_PKT_PONG) {
                    MdStreamStats stats;
                    md_stream_get_stats(client, &stats);
                    fresh_rtt = stats.last_rtt_ms;
                }
                free(payload);
            } else if (ret < 0) {
                /* Connection lost */
                break;
            }
            /* ret == 1: timeout, no data — continue */

            uint32_t now = md_stream_now_ms();

            /* Send periodic ping for RTT measurement */
            if (now - last_ping_ms >= MD_SESSION_KEEPALIVE_DEFAULT_MS) {
                pthread_mutex_lock(&ctx.client_mu);
                host_enqueue_control(&ctx, MD_PKT_PING, 0, NULL, 0);
                pthread_mutex_unlock(&ctx.client_mu);
                last_ping_ms = now;

            }

            if (br_ctrl && now - last_rate_ms >= 200) {
                uint32_t target = host_update_video_rate(&ctx, br_ctrl, fresh_rtt, now);
                fresh_rtt = 0;
                last_rate_ms = now;
                if (target != last_br) {
                    host_capture_sync_request_bitrate(&ctx.sync, target);
                    last_br = target;
                    printf("host: bitrate adjusted to %u bps\n", target);
                }
            }

            /* Print stats every 5 seconds */
            if (now - last_stats_ms >= 5000) {
                MdStreamStats stats;
                md_stream_get_stats(client, &stats);

                pthread_mutex_lock(&ctx.client_mu);
                uint32_t encoded=ctx.frames_encoded, sent=ctx.frames_sent;
                double avg_encode_ms = ctx.frames_encoded > 0
                    ? (double)ctx.total_encode_us / ctx.frames_encoded / 1000.0
                    : 0.0;
                pthread_mutex_unlock(&ctx.client_mu);

                printf("host: [#%u] frames=%u sent=%u encode_avg=%.1fms "
                       "rtt=%ums rtt_avg=%ums tx=%.1fMB rx=%.1fKB\n",
                       client_num,
                       encoded, sent,
                       avg_encode_ms,
                       stats.last_rtt_ms, stats.avg_rtt_ms,
                       (double)stats.bytes_sent / (1024.0 * 1024.0),
                       (double)stats.bytes_recv / 1024.0);

                last_stats_ms = now;
            }
        }

        if (!host_running() || atomic_load(&ctx.capture_failed))
            host_stop_services(&ctx, &services, mcp_worker.bridge, cap_thread, cap_thread_started);

        if (md_stream_silence_expired(client))
            fprintf(stderr, "host: client silent for %u ms; dropping connection\n", MD_SESSION_SILENCE_MS);
        /* Snapshot before teardown adds its own "closed locally". */
        const char *close_reason = md_stream_close_reason(client);
        char disconnect_reason[200];
        snprintf(disconnect_reason, sizeof(disconnect_reason), "%s",
                 close_reason ? close_reason : !host_running() ? "host shutting down" :
                 atomic_load(&ctx.capture_failed) ? "capture failed" : "closed locally");
        host_desktop_access(&ctx, false);
        host_stop_writer(&ctx, client);
        char *discarded_tree = NULL;
        if (initial_tree && md_agent_tree_take(initial_tree, &discarded_tree) == 0)
            fprintf(stderr, "host: previous session teardown pending (accessibility tree)\n");
        free(discarded_tree);
        free(md_agent_tree_finish(initial_tree));

        /* Client disconnected — clean up per-connection resources */
        md_bitrate_ctrl_destroy(br_ctrl);
        br_ctrl = NULL;

        /* The next session's quality revision retunes the persistent encoder.
         * Never restore a host ceiling over a still-applied client ceiling. */

        /* Log disconnection */
        if (host_running() && session_log) {
            char disc_detail[256];
            snprintf(disc_detail, sizeof(disc_detail),
                     "disconnected after %u frames: %s", ctx.frames_sent, disconnect_reason);
            md_session_log_event(session_log, MD_SESSION_LOG_DISCONNECT,
                                 session.session_id,
                                 session.peer_npub[0] ? session.peer_npub : NULL,
                                 disc_detail);
        }

        printf("host: client #%u disconnected (sent %u frames): %s\n",
               client_num, ctx.frames_sent, disconnect_reason);
        fflush(stdout);

        /* Do NOT flush the encoder here: md_encoder_flush() sends an EOF to the
         * persistent encoder, which then refuses further frames and leaves the
         * next client with frames=0. Any buffered packets would only go to the
         * client that just left. The next client gets a forced keyframe above. */

        host_finish_client(&ctx, client);

    }

shutdown:
    if (atomic_load(&ctx.capture_failed)) {
        fprintf(stderr, "ERROR: capture failed permanently; ending host session\n");
        exit_status = 1;
        g_running = 0;
    }

    if (atomic_load(&ctx.input_release_failed)) exit_status = 1;
    md_host_access_lifecycle(&access, managed, "stopping");
    md_host_lifecycle_event("stopping", 0);
    printf("\nhost: shutting down...\n");
    host_stop_services(&ctx, &services, mcp_worker.bridge, cap_thread, cap_thread_started);
    if (cap_thread_started) encoder = cap_thr_ctx.encoder;

    md_mcp_bridge_shutdown(mcp_worker.bridge);
    if (mcp_worker.started) {
        pthread_join(mcp_worker.thread, NULL);
        if (mcp_worker.result < 0) exit_status = 1;
    }
    host_mcp_acl_set_context(borrowed_acl, NULL);
    host_services_set_mcp(&services,NULL);
    md_mcp_bridge_destroy(mcp_worker.bridge);
    md_fips_embed_stop_with_listener(fips_node, srv);
#ifdef _WIN32
    md_management_quiesce(management);
#endif
    md_nostr_stop(nostr);
    host_mcp_acl_join(borrowed_acl);
    md_session_log_set_nostr(session_log, NULL);
    md_management_stop(management);
    host_join_busy_replies(&ctx);
    md_nostr_destroy(nostr);
    host_mcp_acl_stop(borrowed_acl);

    if (mcp_a11y) md_a11y_destroy(mcp_a11y);
    md_desktop_access_update(&mcp_desktop, 0);
    md_desktop_access_update(&ctx.desktop_access, 0);
    if (desktop_group_ready) md_desktop_access_group_destroy(&desktop_group);
    host_services_destroy(&services);
    free(ctx.quality_pixels);
    md_encoder_destroy(encoder);

    if (agent) {
        printf("host: handled %u agent actions\n", md_agent_get_action_count(agent));
        md_agent_destroy(agent);
    }
    if (a11y) {
        MD_LOG_D("shutdown: accessibility backend");
        md_a11y_destroy(a11y);
    }
    if (input) {
        MD_LOG_D("shutdown: input backend");
        md_input_destroy(input);
    }

    if (ctx.session_req_ch) {
        go_channel_close(ctx.session_req_ch);
        go_channel_unref(ctx.session_req_ch);
    }
    md_session_log_destroy(session_log);
    md_signer_destroy(signer);
    md_account_startup_clear(&account);

    md_host_access_destroy(&access);
    pthread_cond_destroy(&ctx.capture_control_cv);
    pthread_mutex_destroy(&ctx.desktop_access_mu);
    pthread_mutex_destroy(&ctx.input_mu);
    pthread_mutex_destroy(&ctx.client_mu);

    printf("host: done. served %u client(s)\n", client_num);
    return exit_status;
}

/* Installed-package qualification: no desktop, devices, network or credentials. */
static int check_audio(void) {
#ifdef MD_HAVE_HOST_AUDIO
    const float pcm[2 * HOST_AUDIO_BLOCK] = {0};
    AudioClipWriter clip;
    bool ok = audio_clip_init(&clip, HOST_AUDIO_OGG_OPUS, 20) &&
              audio_clip_block(&clip, pcm) && clip.clip.size > 4 &&
              memcmp(clip.clip.bytes, "OggS", 4) == 0;
    audio_clip_clear(&clip);
    if (!ok) return 1;

    const AudioResampleBackend backends[] = {
#ifdef MD_AUDIO_HAVE_SWR
        AUDIO_RESAMPLE_SWR,
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
        AUDIO_RESAMPLE_SPEEX,
#endif
    };
    for (size_t i = 0; i < sizeof(backends) / sizeof(backends[0]); ++i) {
        AudioResampler resampler;
        float out[4 * HOST_AUDIO_BLOCK];
        const float *result;
        if (!audio_resampler_init(&resampler, backends[i], 44100)) return 1;
        int frames = audio_resampler_run(&resampler, pcm, HOST_AUDIO_BLOCK, out,
                                         HOST_AUDIO_BLOCK * 2, &result);
        audio_resampler_clear(&resampler);
        if (frames <= 0) return 1;
    }
    puts("audio: ogg-opus"
#ifdef MD_AUDIO_HAVE_SWR
         " swresample"
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
         " speexdsp"
#endif
    );
    return 0;
#else
    fputs("Host audio is not built in\n", stderr);
    return 1;
#endif
}

#ifdef __APPLE__
/* macOS: run the host on a worker thread and give the main thread a run
 * loop. NSWorkspace keeps runningApplications current, and posts its app
 * launch/termination KVO, only while the main run loop runs; without it the
 * accessibility backend never sees apps launched after startup (md-2keg).
 * Nothing in the host dispatches to the main queue. */
typedef struct {
    int argc;
    char **argv;
    HostInstanceLock *instance;
    int *protocol_fd;
    int status;
    atomic_bool done;
} HostRunThread;

static void host_main_loop_keepalive(void *info) { (void)info; }

static void *host_run_thread(void *data) {
    HostRunThread *run = data;
    run->status = host_run(run->argc, run->argv, run->instance, run->protocol_fd);
    atomic_store(&run->done, true);
    CFRunLoopRef main_loop = CFRunLoopGetMain();
    /* A stop enqueued as a block is kept until the loop runs, so it is not
     * lost if the main thread has not entered CFRunLoopRun yet. */
    CFRunLoopPerformBlock(main_loop, kCFRunLoopDefaultMode, ^{ CFRunLoopStop(CFRunLoopGetCurrent()); });
    CFRunLoopWakeUp(main_loop);
    return NULL;
}

static int host_run_with_main_run_loop(int argc, char **argv, HostInstanceLock *instance,
                                       int *protocol_fd) {
    HostRunThread run = { argc, argv, instance, protocol_fd, 1, false };
    /* host_run used the main thread's stack; keep at least as much. */
    size_t stack = 8u << 20;
    struct rlimit limit;
    if (getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY &&
        limit.rlim_cur > stack)
        stack = (size_t)limit.rlim_cur;
    pthread_attr_t attr;
    pthread_t thread;
    bool started = pthread_attr_init(&attr) == 0;
    if (started) {
        started = pthread_attr_setstacksize(&attr, stack) == 0 &&
                  pthread_create(&thread, &attr, host_run_thread, &run) == 0;
        pthread_attr_destroy(&attr);
    }
    if (!started) return host_run(argc, argv, instance, protocol_fd);

    /* Process-directed signals keep going to the host's threads, which
     * consume them with sigwait or handlers exactly as before. */
    sigset_t async;
    sigfillset(&async);
    const int synchronous[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT, SIGSYS };
    for (size_t i = 0; i < sizeof(synchronous) / sizeof(synchronous[0]); i++)
        sigdelset(&async, synchronous[i]);
    pthread_sigmask(SIG_BLOCK, &async, NULL);

    CFRunLoopSourceContext context = { .perform = host_main_loop_keepalive };
    CFRunLoopSourceRef keepalive = CFRunLoopSourceCreate(NULL, 0, &context);
    if (keepalive) CFRunLoopAddSource(CFRunLoopGetMain(), keepalive, kCFRunLoopCommonModes);
    while (!atomic_load(&run.done)) CFRunLoopRun();
    if (keepalive) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), keepalive, kCFRunLoopCommonModes);
        CFRelease(keepalive);
    }
    pthread_join(thread, NULL);
    return run.status;
}
#endif

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--check-audio")) return check_audio();
#ifdef HAVE_PTY_POSIX
    if (argc > 1 && !strcmp(argv[1], "--internal-pty-supervisor"))
        return host_pty_posix_helper(argc - 2, argv + 2);
#endif
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("metadesk-host " MD_HOST_VERSION);
        return 0;
    }
#ifdef _WIN32
    if (argc == 2 && !strcmp(argv[1], "--managed-stop")) return md_host_lifecycle_stop();
    if (!md_windows_ca_init()) return 1;
#endif
    md_perf_init();
    HostInstanceLock instance;
    host_instance_lock(&instance, false);
    int protocol_fd = -1;
#ifdef __APPLE__
    int status = host_run_with_main_run_loop(argc, argv, &instance, &protocol_fd);
#else
    int status = host_run(argc, argv, &instance, &protocol_fd);
#endif
    /* Drain the process-wide network runtime before ExitProcess kills its
     * threads. DLL atexit handlers run too late to join them on Windows. */
    md_nostr_shutdown();
    if (protocol_fd >= 0) close(protocol_fd);
    host_instance_unlock(&instance);
    md_perf_finish();
    return md_host_lifecycle_finish(status);
}
