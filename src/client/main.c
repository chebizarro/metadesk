/*
 * metadesk-client — main entry point.
 * Receive → decode → display pipeline over TCP.
 *
 * Phase 1 flow:
 *   1. Connect TCP to host on port 7700
 *   2. Initialize H.264 decoder
 *   3. Create SDL2 window for display
 *   4. Main loop:
 *      a. Receive framed packets from host
 *      b. Decode H.264 video frames
 *      c. Display RGBA frames via SDL2
 *      d. Handle ping/pong keepalive
 *   5. Clean shutdown on SIGINT/SIGTERM or window close
 */
#include "fips_addr.h"
#include "perf.h"
#include "fips_control.h"
#include "fips_embed.h"
#include "session.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include "attempt.h"
#include "packet.h"
#include "stream.h"
#include "send_queue.h"
#include "viewer_screenshot.h"
#include "viewer_files.h"
#ifdef MD_HAVE_CLIENT_AUDIO
#include "audio_playback.h"
#endif
#ifdef MD_HAVE_VIEWER_TERMINAL
#include "terminal_view.h"
#endif
#include "clipboard_files.h"
#include "file_actions.h"
#include "decode.h"
#include <libavutil/frame.h>
#include "capture.h"
#include "render.h"
#include "video_geometry.h"
#include "log.h"
#include "rates.h"
#include "signer.h"
#include "nostr.h"
#include "a11y.h"
#include "ui.h"
#include "packet.h"
#include "input_event.h"
#include "viewer_input.h"
#include "md_socket.h"
#include "md_time.h"
#include "windows_ca.h"
#include "managed_launch.h"
#include "managed_store.h"
#include <jansson.h>
#include <nostr/nip19/nip19.h>
#if defined(__linux__) || defined(__APPLE__)
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/socket.h>
#endif

#include <SDL2/SDL.h>
#if defined(_WIN32) || defined(__APPLE__)
#include <SDL2/SDL_syswm.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <go.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define MD_LOG_TAG "client"

static atomic_int g_running = 1;
static GoChannel *g_shutdown_ch;
static pthread_t g_signal_thread;
#ifndef _WIN32
static sigset_t g_signal_set, g_previous_mask;
#else
static HANDLE g_signal_event;
static void signal_handler(int sig) {
    (void)sig;
    SetEvent(g_signal_event);
}
#endif

/* Channel operations take locks: never call them from a POSIX handler. Block
 * before starting workers; sigwait delivers shutdown on an ordinary thread. */
static void *signal_waiter(void *unused) {
    (void)unused;
#ifndef _WIN32
    int sig;
    if (sigwait(&g_signal_set, &sig) != 0) return NULL;
#else
    WaitForSingleObject(g_signal_event, INFINITE);
#endif
    g_running = 0;
    md_signer_cancel_connect(); /* may be waiting for the user's approval */
    go_channel_close(g_shutdown_ch);
    return NULL;
}

static void stop_signal_wake(void) {
    if (!g_shutdown_ch) return;
#ifndef _WIN32
    pthread_kill(g_signal_thread, SIGTERM);
#else
    SetEvent(g_signal_event);
#endif
    pthread_join(g_signal_thread, NULL);
    go_channel_unref(g_shutdown_ch);
    g_shutdown_ch = NULL;
#ifndef _WIN32
    pthread_sigmask(SIG_SETMASK, &g_previous_mask, NULL);
#else
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    CloseHandle(g_signal_event);
#endif
}

static int start_signal_wake(void) {
    g_shutdown_ch = go_channel_create(1);
    if (!g_shutdown_ch) return -1;
#ifndef _WIN32
    sigemptyset(&g_signal_set);
    sigaddset(&g_signal_set, SIGINT);
    sigaddset(&g_signal_set, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &g_signal_set, &g_previous_mask)) goto fail;
#else
    g_signal_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!g_signal_event) goto fail;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
#endif
    if (!pthread_create(&g_signal_thread, NULL, signal_waiter, NULL)) return 0;
#ifndef _WIN32
    pthread_sigmask(SIG_SETMASK, &g_previous_mask, NULL);
#else
    CloseHandle(g_signal_event);
#endif
fail:
    go_channel_unref(g_shutdown_ch);
    g_shutdown_ch = NULL;
    return -1;
}

#if defined(__linux__) || defined(__APPLE__)
static int launch_fd = -1;
static pthread_t launch_thread;
static pthread_mutex_t launch_mu = PTHREAD_MUTEX_INITIALIZER;
static bool launch_active, launch_cancelled, launch_cancel_reported, launch_thread_started;
static atomic_bool launch_finished;
static MdLaunchMessage launch_failure = MD_LAUNCH_FAILED;

static void launch_status(MdLaunchMessage msg) {
    if (launch_fd >= 0 && !launch_finished) md_managed_launch_message_write(launch_fd, msg);
}

/* The main thread sends this outcome during finalization, after checking
 * whether a Manager cancel already won. */
static void launch_account_failure(int rc) {
    switch (rc) {
    case MD_SIGNER_ERR_NIP46_RELAY_START: launch_failure = MD_LAUNCH_SIGNER_RELAY_START; break;
    case MD_SIGNER_ERR_NIP46_UNVERIFIED: launch_failure = MD_LAUNCH_SIGNER_UNVERIFIED; break;
    case MD_SIGNER_ERR_NIP46_UNANSWERED: launch_failure = MD_LAUNCH_SIGNER_UNANSWERED; break;
    case MD_SIGNER_ERR_NIP46_REFUSED: launch_failure = MD_LAUNCH_SIGNER_REFUSED; break;
    case MD_SIGNER_ERR_NIP46_NO_OK: launch_failure = MD_LAUNCH_SIGNER_NO_OK; break;
    case MD_SIGNER_ERR_NIP46_REJECTED: launch_failure = MD_LAUNCH_SIGNER_RELAY_REJECTED; break;
    case MD_SIGNER_ERR_KEY_CHANGED: launch_failure = MD_LAUNCH_SIGNER_KEY_CHANGED; break;
    default: break;
    }
}

static void *watch_launch(void *unused) {
    (void)unused;
    for (;;) {
        MdLaunchMessage msg;
        int rc = md_managed_launch_message_read(launch_fd, &msg, false);
        if (rc == 1 && msg != MD_LAUNCH_CANCEL && msg != MD_LAUNCH_DISCONNECT) continue;
        pthread_mutex_lock(&launch_mu);
        bool stop = !launch_finished && (!launch_active || (rc == 1 && msg == MD_LAUNCH_DISCONNECT));
        if (stop) {
            launch_cancelled = true;
            g_running = 0;
            go_channel_close(g_shutdown_ch);
            if (!launch_active)
                launch_cancel_reported = md_managed_launch_message_write(launch_fd, MD_LAUNCH_CANCELLED);
        }
        pthread_mutex_unlock(&launch_mu);
        if (rc <= 0 || stop) return NULL;
    }
}
static bool launch_handoff(void) {
    pthread_mutex_lock(&launch_mu);
    launch_active = !launch_cancelled && g_running &&
        md_managed_launch_message_write(launch_fd, MD_LAUNCH_CONNECTED);
    bool active = launch_active;
    if (!active) launch_cancelled = true;
    pthread_mutex_unlock(&launch_mu);
    return active;
}

static void launch_recovery_status(MdLaunchMessage msg) {
    pthread_mutex_lock(&launch_mu);
    if (launch_active && !launch_cancelled && g_running) launch_status(msg);
    pthread_mutex_unlock(&launch_mu);
}

/* The manager tracks the host it launched, not later overlay connections. */
static void launch_end_handoff(MdClientEndReason reason) {
    pthread_mutex_lock(&launch_mu);
    if (!launch_finished && launch_active) {
        launch_finished = true;
        MdLaunchMessage msg = MD_LAUNCH_ENDED;
        switch (reason) {
            case MD_CLIENT_END_REVOKED: msg = MD_LAUNCH_REVOKED; break;
            case MD_CLIENT_END_REFUSED: msg = MD_LAUNCH_REFUSED; break;
            case MD_CLIENT_END_FIPS_UNAVAILABLE: msg = MD_LAUNCH_FIPS_UNAVAILABLE; break;
            case MD_CLIENT_END_NONE: break;
        }
        md_managed_launch_message_write(launch_fd, msg);
    }
    pthread_mutex_unlock(&launch_mu);
}

static bool launch_open(const char *arg, MdManagedLaunch *launch) {
    char *end;
    errno = 0;
    long fd = strtol(arg, &end, 10);
    if (errno || end == arg || *end || fd < 3 || fd > INT_MAX) return false;
#ifdef __APPLE__
    if (!md_managed_launch_prepare_stream((int)fd)) return false;
#else
    int type;
    struct sockaddr_storage peer;
    struct ucred creds;
    socklen_t n = sizeof(type), pn = sizeof(peer), cn = sizeof(creds);
    if (fcntl((int)fd, F_SETFD, FD_CLOEXEC) < 0 ||
        getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &n) || type != SOCK_SEQPACKET ||
        getpeername((int)fd, (struct sockaddr *)&peer, &pn) || peer.ss_family != AF_UNIX ||
        getsockopt((int)fd, SOL_SOCKET, SO_PEERCRED, &creds, &cn) || creds.uid != geteuid()) return false;
#endif
    launch_fd = (int)fd;
    struct pollfd p = {.fd = launch_fd, .events = POLLIN};
    return poll(&p, 1, 5000) == 1 && (p.revents & POLLIN) && md_managed_launch_read(launch_fd, launch);
}
#else
#define launch_status(msg) ((void)0)
#define launch_account_failure(rc) ((void)0)
#define launch_recovery_status(msg) ((void)0)
#define launch_end_handoff(reason) ((void)0)
#endif

/* ── State ───────────────────────────────────────────────────── */

/* A decoded frame as input names it to the host (md-383x): its size and
 * the sequence of the video packet it was decoded from. */
typedef struct {
    uint32_t w, h, pkt_seq;
} FrameTag;

typedef struct {
    MdStream *stream; /* owns the write side until joined */
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t ready;
    MdSendPacket control_slots[64], feature_slots[MD_FEATURE_QUEUE_SLOTS];
    MdSendQueue control, feature;
    MdFeatureFileBucket files;
    uint32_t caps, features;
    bool stopping;
} ClientWriter;

typedef struct {
    MdRenderer   *renderer;
    MdOverlay    *overlay;
    MdClientRates rates;
    MdClipboard *clipboard;
    ClientClipboardFiles *clipboard_files;
    uint8_t clipboard_requested, clipboard_directions;
    bool monitor_control;
    char requested_output[32];
    MdCaptureOutputs outputs;
    char control_error[256]; /* main/UI thread; never aliases packet storage */
    MdQuality requested_quality, effective_quality;
    bool quality_supported;
    MdDecoder    *video_decoder; /* borrowed while rendering */
    AVFrame      *ready_video;
    uint64_t      ready_stamp, last_overlay_ns;
    bool          overlay_dirty;
    uint32_t      frames_decoded;
    uint32_t      frames_displayed;
    uint32_t      perf_presented;
    uint64_t      perf_stamp, perf_previous, perf_first, perf_reconnect;
    int64_t       total_decode_us;
    uint32_t      frame_w;              /* last decoded frame width  (remote px) */
    uint32_t      frame_h;              /* last decoded frame height (remote px) */
    FrameTag      uploaded;             /* last frame uploaded to the texture */
    FrameTag      shown;                /* last frame presented: input is mapped
                                         * onto and tagged with it            */
    MdStream     *stream;               /* active stream, for input forwarding    */
    ClientWriter  writer;
#ifdef MD_HAVE_CLIENT_AUDIO
    MdAudioPlayback *audio;
    MdFeatureOperation *audio_op;
    float audio_volume;
    const char *audio_status;
    uint64_t audio_deadline, incoming_stamp;
    uint32_t incoming_sequence, feature_sequence;
    struct { uint32_t sequence; uint64_t stamp; } video_clock[64];
    /* 60 ms of early video is four frames at 60 fps; leave burst headroom. */
    struct { AVFrame *frame; uint64_t stamp, since; } held_video[6];
    unsigned held_count;
#endif
    uint64_t next_feature_id;
#ifdef MD_HAVE_VIEWER_TERMINAL
    MdTerminalView terminal;
#endif
    MdViewerScreenshot screenshot;
    MdFeatureOperation *screenshot_op;
    uint64_t screenshot_id, screenshot_deadline;
    const char *screenshot_status;
    MdFilePick *screenshot_picker;
    MdFileStage *screenshot_stage;
    MdViewerFile file;
    const MdViewerFileCli *file_cli;   /* --send-file / --receive-file, or NULL */
    bool file_cli_started, file_cli_done;
    int file_cli_exit;
    MdFeatureOperations feature_ops;   /* receive/UI owner */
    uint32_t      unavailable_features; /* host service state, not grant authority */
    uint32_t      bound_features;      /* immutable for this writer lifetime */
    uint8_t       held_at_connect[SDL_NUM_SCANCODES];

    /* UI tree state (received from host agent) */
    char         *ui_tree_json;         /* latest full UI tree JSON (owned)   */
    size_t        ui_tree_len;          /* byte length of ui_tree_json        */
    uint32_t      tree_updates;         /* count of tree/delta packets recv'd */
    uint32_t      tree_patch_failures;  /* independently throttled warnings */

    /* Nostr session negotiation state */
    char          expected_host_pk[128]; /* pubkey hex of host we're connecting to */
    MdSessionRequest pending_req;     /* current request (g_negotiation_mu) */
    int           request_pending;    /* accepting an answer to pending_req */
    char          accepted_session_id[64]; /* from session_accept DM     */
    char          tls_cert_sha256[65]; /* authenticated DM pin, never an address-derived identity */
    char          host_fips_node[MD_SESSION_FIPS_NODE_MAX]; /* host's embedded node, from the same DM */
    char          stream_token[65];       /* ephemeral DM-only proof    */
    atomic_uint   granted_caps;       /* initial acceptance, then receive/UI owner */
    bool live_grants;
    uint32_t requested_features, granted_features;
    bool features_negotiated;
    bool input_edges;
    bool video_chunks;
    MdViewerInput viewer_input;
    uint64_t grant_revision;
    MdTreeFormat  accepted_tree_format; /* confirmed tree format          */
    uint64_t      request_started_ms; /* under g_negotiation_mu */
    int64_t       startup_until;
    atomic_int    session_accepted;   /* 1 accepted, -1 refused; under mutex */
    uint64_t       answer_deadline_ms, route_deadline_ms; /* g_negotiation_mu */
    bool           publish_rejected, pending_reconnect; /* g_negotiation_mu */
    bool           has_bound;           /* client/session owner */
    atomic_uint    inbox_recoveries;
    uint32_t       retry_upper_ms;
    unsigned       seen_recoveries;
    bool           recovery_wake_used;
    GoChannel      *session_ch;       /* signaled on session accepted    */
    MdAccountWatch *owner_watch;      /* also guards direct-IP sessions  */
    MdAccountBinding *owner;          /* borrowed from startup until drain */

    /* Cache input runs on a worker; UI only reads its joined result. */
    pthread_t quick_thread;
    bool quick_loading, quick_configured, connecting, switch_requested;
    atomic_bool quick_done;
    MdSignerCancel *quick_cancel, *switch_cancel;
    json_t *quick_hosts, *quick_result;
    char quick_target[65];

    /* Connection recovery UI state */
    atomic_int     phase;
    atomic_int     error;
    atomic_bool    cancel_connect;
    uint8_t managed_caps;
    MdStream      *binding_stream;    /* borrowed under g_connect_mu */
    GoChannel     *cancel_ch;          /* closed by UI, drained before unref */
    bool           paused;            /* explicit disconnect, not process quit */
    MdClientRecovery recovery;         /* state for UI / future launch reporting */
    atomic_uint    reconnect_delay_ms; /* next retry delay for overlay     */
    _Atomic(const char *) connection_status; /* transient user-facing detail     */
} ClientCtx;

/* ── Decode callback: display frame ──────────────────────────── */

static void upload_decoded(ClientCtx *ctx, const AVFrame *frame, uint64_t stamp) {
    if ((uint32_t)frame->width != ctx->frame_w || (uint32_t)frame->height != ctx->frame_h) {
        ctx->frame_w = frame->width;
        ctx->frame_h = frame->height;
        printf("client: decoded frame size %ux%u\n", frame->width, frame->height);
    }

    if (ctx->renderer) {
        /* Upload only; the composite (video + overlay + single present) is
         * driven from the main loop via render_client_overlay(). */
        uint64_t upload_start = MD_PERF_START();
        int rc = md_renderer_update_yuv(ctx->renderer, frame);
        if (rc < 0) {
            MdDecodedFrame rgba;
            if (md_decoder_rgba(ctx->video_decoder, frame, &rgba) < 0) return;
            upload_start = MD_PERF_START();
            rc = md_renderer_update_frame(ctx->renderer, rgba.data, rgba.width, rgba.height);
        }
        MD_PERF_END(upload, upload_start);
        if (rc == 0) {
            if (upload_start) ctx->perf_stamp = stamp;
            ctx->frames_displayed++;
            /* pts was submitted as the packet sequence. */
            ctx->uploaded = (FrameTag){ frame->width, frame->height,
                                        (uint32_t)frame->pts };
        }
    }

    /* Overlay stats/rendering are driven from the main loop. */
}

static void ready_video(ClientCtx *ctx, AVFrame *frame, uint64_t stamp) {
    if (!frame) return;
    av_frame_free(&ctx->ready_video);
    ctx->ready_video = frame;
    ctx->ready_stamp = stamp;
}

#ifdef MD_HAVE_CLIENT_AUDIO
static void clear_held_video(ClientCtx *ctx) {
    while (ctx->held_count) av_frame_free(&ctx->held_video[--ctx->held_count].frame);
}

/* Drops A/V-held frames only. ready_video is already due and is drawn by the
 * next present; the lost-video, reset and shutdown paths free it themselves. */
static void clear_video_clock(ClientCtx *ctx) {
    clear_held_video(ctx);
    ctx->incoming_stamp = 0;
    memset(ctx->video_clock, 0, sizeof(ctx->video_clock));
}

static void reset_audio_video_clock(ClientCtx *ctx) {
    /* With no valid audio timeline, the newest decoded frame is due.
     * Keep it even when the source goes idle after this frame. */
    if (ctx->held_count) {
        unsigned i = --ctx->held_count;
        ready_video(ctx, ctx->held_video[i].frame, ctx->held_video[i].stamp);
        ctx->held_video[i].frame = NULL;
    }
    clear_video_clock(ctx);
}

static void remove_held_video(ClientCtx *ctx) {
    av_frame_free(&ctx->held_video[0].frame);
    --ctx->held_count;
    memmove(ctx->held_video, ctx->held_video + 1,
            ctx->held_count * sizeof(ctx->held_video[0]));
}

static void present_held_video(ClientCtx *ctx, uint64_t now, uint64_t clock) {
    while (ctx->held_count) {
        MdAudioVideo action = md_audio_video_schedule(clock, ctx->held_video[0].stamp,
                                                      now - ctx->held_video[0].since);
        if (action == MD_AUDIO_VIDEO_HOLD) return;
        if (action == MD_AUDIO_VIDEO_SHOW) {
            ready_video(ctx, ctx->held_video[0].frame, ctx->held_video[0].stamp);
            ctx->held_video[0].frame = NULL;
        }
        remove_held_video(ctx);
    }
}

static void schedule_decoded_video(ClientCtx *ctx, const AVFrame *frame,
                                   uint64_t stamp, uint64_t now, uint64_t clock) {
    present_held_video(ctx, now, clock);
    MdAudioVideo action = md_audio_video_schedule(clock, stamp, 0);
    if (action == MD_AUDIO_VIDEO_DROP) return;
    if (action == MD_AUDIO_VIDEO_HOLD) {
        AVFrame *ref = av_frame_clone(frame);
        if (!ref) return;
        if (ctx->held_count == sizeof(ctx->held_video) / sizeof(ctx->held_video[0]))
            remove_held_video(ctx);
        unsigned i = ctx->held_count++;
        ctx->held_video[i].frame = ref;
        ctx->held_video[i].stamp = stamp;
        ctx->held_video[i].since = now;
        return;
    }
    clear_held_video(ctx);
    ready_video(ctx, av_frame_clone(frame), stamp);
}
#endif

static void on_decoded(const AVFrame *frame, void *userdata) {
    ClientCtx *ctx = userdata;
    if (!ctx->frames_decoded) MD_PERF_MARK(first_decode);
    ctx->frames_decoded++;
    if (!ctx->renderer) return;
#ifdef MD_HAVE_CLIENT_AUDIO
    uint32_t seq = (uint32_t)frame->pts;
    size_t slot = seq % 64;
    uint64_t stamp = ctx->video_clock[slot].sequence == seq ? ctx->video_clock[slot].stamp : 0;
    if (stamp) ctx->video_clock[slot].stamp = 0;
    uint64_t now = md_monotonic_ns();
    schedule_decoded_video(ctx, frame, stamp, now, md_audio_playback_clock(ctx->audio, now));
#else
    ready_video(ctx, av_frame_clone(frame), 0);
#endif
}

/* ── Nostr callbacks for --npub session negotiation ──────────── */

static bool client_owner_current(const ClientCtx *ctx) {
    return g_running && !ctx->cancel_connect && (!ctx->owner || md_account_binding_is_current(ctx->owner));
}

static void client_owner_revoked(void *data) {
    ClientCtx *ctx = data;
    g_running = 0;
    if (ctx->session_ch) go_channel_close(ctx->session_ch);
}

/* Guards pending_req/request_pending and the accepted_* fields between the
 * DM worker and the negotiating thread. */
static pthread_mutex_t g_negotiation_mu = PTHREAD_MUTEX_INITIALIZER;
enum { CLIENT_NEGOTIATION_BUSY = -2, CLIENT_NEGOTIATION_REFUSED = -3,
       CLIENT_NEGOTIATION_RELAY_FAILED = -4, CLIENT_NEGOTIATION_LEGACY_REFUSED = -5 };
static pthread_mutex_t g_connect_mu = PTHREAD_MUTEX_INITIALIZER;

/* Longest stretch of packet handling between two renders (md-ky28). */
#define CLIENT_DRAIN_NS UINT64_C(8000000)

#ifndef MD_CLIENT_CLOCK_MS
#define MD_CLIENT_CLOCK_MS() ((uint64_t)md_now_ms())
#endif

static void on_session_dm(const char *sender_pubkey_hex, const char *content,
                          const MdNostrDmInfo *info, void *userdata) {
    ClientCtx *ctx = userdata;
    if (!ctx || !content || !sender_pubkey_hex || !info || !client_owner_current(ctx))
        return;

    uint64_t received = MD_CLIENT_CLOCK_MS();
    /* Verify the DM came from the expected host */
    if (ctx->expected_host_pk[0] != '\0' &&
        strcmp(sender_pubkey_hex, ctx->expected_host_pk) != 0) {
        /* The account's ordinary stored DMs also arrive here; only a new
         * message is worth a line. */
        if (info->live)
            fprintf(stderr, "client: ignoring DM not sent by the host (from %.8s...)\n",
                    sender_pubkey_hex);
        return;
    }

    MdSessionPending pending;
    if (md_session_pending_from_json(content, &pending) == 0) {
        pthread_mutex_lock(&g_negotiation_mu);
        bool matched = info->live && ctx->expected_host_pk[0] && ctx->request_pending &&
            !ctx->session_accepted && !ctx->startup_until && received < ctx->answer_deadline_ms &&
            md_session_pending_matches(&pending, &ctx->pending_req, info->rumor_created_at);
        if (matched) {
            ctx->startup_until = pending.startup_until;
            ctx->answer_deadline_ms = ctx->request_started_ms +
                (uint64_t)(pending.startup_until - ctx->pending_req.issued_at) * 1000;
            ctx->connection_status = "Waiting for approval on the host (or for capture to become ready)";
        }
        pthread_mutex_unlock(&g_negotiation_mu);
        if (matched) {
            fprintf(stderr, "client: waiting for approval on the host or capture startup\n");
            if (ctx->session_ch) go_channel_try_send(ctx->session_ch, (void *)(uintptr_t)1);
        }
        return;
    }

    MdSessionReject reject;
    if (md_session_reject_from_json(content, &reject) == 0) {
        pthread_mutex_lock(&g_negotiation_mu);
        bool matched = ctx->request_pending && !ctx->session_accepted &&
            received < ctx->answer_deadline_ms &&
            md_session_reply_in_window(&ctx->pending_req, ctx->startup_until, reject.startup_until, info->rumor_created_at) &&
            md_session_reject_matches_request(&reject, &ctx->pending_req,
                                               info->rumor_created_at);
        if (matched) {
            if (!strcmp(reject.reason, "busy")) ctx->session_accepted = CLIENT_NEGOTIATION_BUSY;
            else if (ctx->pending_reconnect && !strcmp(reject.reason, "request_refused"))
                /* An older host can use this for an old session still occupying its slot. */
                ctx->session_accepted = CLIENT_NEGOTIATION_LEGACY_REFUSED;
            else ctx->session_accepted = CLIENT_NEGOTIATION_REFUSED;
            ctx->request_pending = 0;
            ctx->connection_status = md_session_reject_message(&reject);
        }
        pthread_mutex_unlock(&g_negotiation_mu);
        if (matched && ctx->session_ch)
            go_channel_try_send(ctx->session_ch, (void *)(uintptr_t)1);
        return;
    }
    MdSessionAccept acc;
    if (md_session_accept_from_json(content, &acc) != 0) {
        OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
        return;
    }

    /* md-6ns: only the answer to this client's current request counts.
     * Relay history (NIP-59 timestamps defeat `since`) replays acceptances
     * for earlier requests and sessions; they are ignored, idempotently. */
    pthread_mutex_lock(&g_negotiation_mu);
    uint64_t route_deadline = md_client_route_deadline(ctx->answer_deadline_ms, received);
    bool matched = ctx->request_pending && !ctx->session_accepted && route_deadline &&
        md_session_reply_in_window(&ctx->pending_req, ctx->startup_until, acc.startup_until, info->rumor_created_at) &&
        md_session_accept_matches_request(&acc, &ctx->pending_req,
                                          info->rumor_created_at);
    if (matched && !acc.tls_cert_sha256[0]) {
        ctx->session_accepted = -1;
        ctx->request_pending = 0;
        ctx->connection_status = "host lacks pinned TLS 1.3; upgrade host (no plaintext fallback)";
        OPENSSL_cleanse(ctx->stream_token, sizeof(ctx->stream_token));
    } else if (matched && !acc.quality_present &&
        (ctx->pending_req.quality.max_width || ctx->pending_req.quality.max_height ||
         ctx->pending_req.quality.bitrate || ctx->pending_req.quality.fps)) {
        ctx->session_accepted = -1; ctx->request_pending = 0;
        ctx->connection_status = "host does not support requested quality; upgrade host";
    } else if (matched) {
        MD_PERF_MARK(viewer_accept_receive);
        ctx->clipboard_directions=acc.clipboard_directions;
        if (ctx->clipboard_requested && !(acc.granted&MD_CAP_CLIPBOARD))
            fprintf(stderr,"client: clipboard not granted; no clipboard reads or writes\n");
        ctx->outputs=acc.outputs;
        for (size_t i=0;i<acc.outputs.count;i++)
            fprintf(stderr,"client: output %s %s%s\n",acc.outputs.items[i].id,acc.outputs.items[i].name,
                    !strcmp(acc.outputs.selected,acc.outputs.items[i].id) ? " (selected)" : "");
        ctx->quality_supported = acc.quality_present;
        ctx->effective_quality = acc.quality;
        memcpy(ctx->tls_cert_sha256, acc.tls_cert_sha256, sizeof(ctx->tls_cert_sha256));
        memcpy(ctx->host_fips_node, acc.fips_node, sizeof(ctx->host_fips_node));
        memcpy(ctx->stream_token, acc.stream_token, sizeof(ctx->stream_token));
        snprintf(ctx->accepted_session_id, sizeof(ctx->accepted_session_id),
                 "%s", acc.session_id);
        ctx->live_grants = acc.live_grants;
        ctx->granted_features = acc.features;
        ctx->features_negotiated = acc.features != 0;
        ctx->input_edges = acc.input_edges;
        ctx->video_chunks = acc.video_chunks;
        ctx->granted_caps = acc.granted;
        ctx->accepted_tree_format = acc.tree_format;
        ctx->route_deadline_ms = route_deadline;
        ctx->connection_status = NULL;
        ctx->session_accepted = 1;
        ctx->request_pending = 0;
    }
    pthread_mutex_unlock(&g_negotiation_mu);
    if (matched) {
        if (ctx->session_ch)
            go_channel_try_send(ctx->session_ch, (void *)(uintptr_t)1);
    } else if (acc.stream_token[0]) {
        fprintf(stderr, "client: ignoring session_accept not answering the current "
                "request (request_id=%.8s%s, %s)\n",
                acc.request_id[0] ? acc.request_id : "none",
                acc.request_id[0] ? "..." : "", info->live ? "live" : "history");
    }
    OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
}

static void on_client_inbox_change(bool recovered, void *data) {
    ClientCtx *ctx = data;
    if (recovered) atomic_fetch_add(&ctx->inbox_recoveries, 1);
    go_channel_try_send(ctx->session_ch, (void *)(uintptr_t)1);
}

/* An ACK is evidence about publication only; it cannot change either deadline. */
static void on_client_request_result(const char *id, bool ok, void *data) {
    if (ok) return;
    ClientCtx *ctx = data;
    pthread_mutex_lock(&g_negotiation_mu);
    bool matched = ctx->request_pending && !ctx->session_accepted &&
        MD_CLIENT_CLOCK_MS() < ctx->answer_deadline_ms && !strcmp(id, ctx->pending_req.request_id);
    if (matched) ctx->publish_rejected = true;
    pthread_mutex_unlock(&g_negotiation_mu);
    if (matched) go_channel_try_send(ctx->session_ch, (void *)(uintptr_t)1);
}

static void on_dm_relay_unavailable(const char *url, const char *reason, void *data) {
    ClientCtx *ctx = data;
    /* The relay's reason is already logged by core. Keep the UI diagnostic
     * independent of relay-controlled text and of the host's decision. */
    (void)reason;
    fprintf(stderr, "ERROR: relay unavailable: DM inbox refused by %s\n", url);
    const char *expected = NULL;
    atomic_compare_exchange_strong(&ctx->connection_status, &expected,
                                   "Relay unavailable: DM inbox subscription refused");
}

#if defined(__linux__) || defined(__APPLE__)
static bool auth_required(const char *reason) {
    return reason && !strncmp(reason, "auth-required:", 14);
}
static void report_relay_closed(const char *reason, void *data) {
    (void)data;
    launch_status(auth_required(reason) ? MD_LAUNCH_RELAY_AUTH : MD_LAUNCH_RELAY_CLOSED);
}
static void report_relay_publish(const char *id, bool ok, const char *reason, void *data) {
    (void)id; (void)data;
    if (!ok) launch_status(auth_required(reason) ? MD_LAUNCH_RELAY_AUTH : MD_LAUNCH_RELAY_REJECTED);
}
#endif

/* ── Usage ───────────────────────────────────────────────────── */

static void usage(const char *argv0) {
    fprintf(stderr, "Usage: %s [--host ADDRESS] --npub IDENTITY [OPTIONS]\n\n", argv0);
    fprintf(stderr, "Connect to a metadesk host and display remote desktop.\n\n");
    fprintf(stderr, "Arguments:\n");
    fprintf(stderr, "  IDENTITY           npub, nprofile, 64-hex, or name@domain\n");
    fprintf(stderr, "  ADDRESS            Positional alias for --host when --npub is given\n\n");
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --host ADDRESS     Direct TCP endpoint (IP or hostname; port via --port)\n");
    fprintf(stderr, "  --npub IDENTITY    Host identity; FIPS route unless --host is set\n");
    fprintf(stderr, "  --pin KEY          Require this npub or 64-hex key to match the resolved identity\n");
#if defined(__linux__) || defined(__APPLE__)
    fprintf(stderr, "  --managed-session-fd N  Inherited private Manager channel (no other options)\n");
#endif
    fprintf(stderr, "  --managed          Require a bound client role and explicit --relay; no direct TCP\n");
    fprintf(stderr, "  --port PORT        Host port (default: %d)\n", MD_STREAM_PORT);
    fprintf(stderr, "  --no-display       Decode only, no SDL2 window\n");
    fprintf(stderr, "  --timeout MS       Connect/readiness timeout (default: 5000)\n");
    fprintf(stderr, "  --fips-control PATH  FIPS daemon control socket override\n");
    fprintf(stderr, "  --fips-mode MODE     daemon (default: external fipsd and its TUN),\n");
    fprintf(stderr, "                       embedded (in-process node, no daemon or privileges) or\n");
    fprintf(stderr, "                       auto (the daemon if one is running, else embedded)\n");
    fprintf(stderr, "  --fips-stun URL      With --fips-mode embedded: stun:HOST:PORT server the node\n");
    fprintf(stderr, "                       asks for its public address (repeatable). It then meets\n");
    fprintf(stderr, "                       the host's node through the --relay relays\n");
    fprintf(stderr, "  --fips-config FILE   fipsd YAML for the embedded node instead of --fips-stun\n");
    fprintf(stderr, "                       (transports, peers, node.rendezvous)\n");
    fprintf(stderr, "\nSigner options (choose one):\n");
    fprintf(stderr, "  --bunker URI       NIP-46 Nostr Connect bunker URI\n");
    fprintf(stderr, "  --dbus-signer      Use NIP-55L D-Bus signer daemon\n");
    fprintf(stderr, "  --socket-signer [PATH]  Use NIP-5F Unix socket signer\n");
    fprintf(stderr, "  --auto-signer      Auto-detect local signer\n");
    fprintf(stderr, "  --feature TOKEN   Explicitly request a feature (repeatable)\n");
    fprintf(stderr, "  --clipboard MODE  Opt in to granted text sync: send|receive|both (default off)\n");
    fprintf(stderr, "  --send-file LOCAL --to ROOT_ID[/NAME]\n");
    fprintf(stderr, "                    Upload one file (64 MiB max) into a host write root, verify\n");
    fprintf(stderr, "                    the receipt and exit; NAME defaults to the local file name\n");
    fprintf(stderr, "  --receive-file ROOT_ID/PATH --save-as LOCAL\n");
    fprintf(stderr, "                    Download one file from a host read root, verify it and exit.\n");
    fprintf(stderr, "                    Never overwrites: an existing LOCAL is refused before connecting\n");
    fprintf(stderr, "                    Both request the files grant, imply --no-display and exit\n");
    fprintf(stderr, "                    0 done, 1 usage or connection, 3 name exists, 4 refused or\n");
    fprintf(stderr, "                    not granted, 5 verification, 6 local file, 7 cancelled or\n");
    fprintf(stderr, "                    disconnected, 8 published but unconfirmed\n");
    fprintf(stderr, "  --monitor-control Request monitor switching capability (off by default)\n");
    fprintf(stderr, "  --output id:N     Select host output at connect (requires monitor grant)\n");
    fprintf(stderr, "  --save-quality    Save requested quality per host (self-encrypted NIP-78)\n");
    fprintf(stderr, "  --max-size WxH    Session resolution cap (0 = host default)\n");
    fprintf(stderr, "  --bitrate BPS     Session bitrate ceiling (0 = host default)\n");
    fprintf(stderr, "  --fps FPS         Session frame rate ceiling (0 = host default)\n");
    fprintf(stderr, "  --relay URL        Relay URL (default: " MD_DEFAULT_RELAY ")\n");
    fprintf(stderr, "  -h, --help         Show this help\n");
}

/* ── Timing helper ───────────────────────────────────────────── */

static int64_t now_us(void) {
    return (int64_t)(md_monotonic_ns() / 1000u);
}


/* This process's embedded FIPS node (--fips-mode embedded), or NULL. Started
 * once in client_run and stopped in main after every stream is gone. */
static MdFipsEmbed *g_fips_node;
static bool g_fips_builtin; /* the node runs the built-in configuration, not a --fips-config file */

static void print_fips_setup_guidance(const char *prefix, const char *npub,
                                      const MdFipsPeerReadiness *ready) {
    fprintf(stderr,
            "ERROR: %s: FIPS peer not configured or not discovered by local daemon (%.*s...)\n",
            prefix, 12, npub ? npub : "");
    if (ready && ready->detail[0])
        fprintf(stderr, "  FIPS detail: %s\n", ready->detail);
    fprintf(stderr,
            "  Configure this peer in the FIPS daemon (via_nostr/auto_connect/peer discovery)\n"
            "  and verify `fipsctl show peers` reports a connected peer before using metadesk --npub.\n");
}

static int check_fips_daemon(const char *socket_path, uint32_t timeout_ms) {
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

    cJSON *state = resp.data ? cJSON_GetObjectItemCaseSensitive(resp.data, "state") : NULL;
    cJSON *npub = resp.data ? cJSON_GetObjectItemCaseSensitive(resp.data, "npub") : NULL;
    printf("client: FIPS daemon ready");
    if (resp.socket_path) printf(" (%s)", resp.socket_path);
    if (cJSON_IsString(state) && state->valuestring) printf(" state=%s", state->valuestring);
    if (cJSON_IsString(npub) && npub->valuestring) printf(" npub=%.*s...", 12, npub->valuestring);
    printf("\n");
    md_fips_control_response_free(&resp);
    return 0;
}

static void cleanup_session_nostr(MdNostr **nostr, ClientCtx *ctx) {
    /* Drain callbacks/revocation before releasing their channel. */
    if (ctx) {
        md_account_binding_unwatch(ctx->owner_watch);
        ctx->owner_watch = NULL;
    }
    if (nostr && *nostr) {
        md_nostr_destroy(*nostr);
        *nostr = NULL;
    }
    if (ctx && ctx->session_ch) {
        go_channel_close(ctx->session_ch);
        go_channel_unref(ctx->session_ch);
        ctx->session_ch = NULL;
    }
}

/* Caller holds g_negotiation_mu. */
static void reset_session_accept_state(ClientCtx *ctx) {
    if (!ctx) return;
    ctx->request_pending = 0;
    memset(&ctx->pending_req, 0, sizeof(ctx->pending_req));
    ctx->tls_cert_sha256[0] = '\0';
    ctx->host_fips_node[0] = '\0';
    /* The session or negotiation is over: stop answering the host's node. If
     * the node cannot take that now, the next acceptance does it first. */
    int released = md_fips_embed_admit(g_fips_node, NULL);
    if (released) fprintf(stderr, "client: embedded FIPS node still answers the last host node: %s\n",
                          strerror(released));
    ctx->accepted_session_id[0] = '\0';
    OPENSSL_cleanse(ctx->stream_token, sizeof(ctx->stream_token));
    ctx->granted_caps = 0;
    ctx->live_grants = ctx->features_negotiated = false;
    ctx->granted_features = 0;
    ctx->input_edges = false;
    ctx->video_chunks = false;
    ctx->grant_revision = 0;
    ctx->accepted_tree_format = MD_TREE_FORMAT_COMPACT;
    ctx->session_accepted = 0;
    ctx->answer_deadline_ms = ctx->route_deadline_ms = ctx->request_started_ms = 0;
    ctx->startup_until = 0;
    ctx->publish_rejected = ctx->pending_reconnect = false;
}

static int negotiate_session(MdNostr *nostr, ClientCtx *ctx,
                                  const char *host_pubkey_hex,
                                  uint32_t timeout_ms,
                                  MdSessionRequest *out_req) {
    if (!nostr || !ctx || !host_pubkey_hex || !out_req || !client_owner_current(ctx))
        return -1;

    MdSessionRequest req = {
        .capabilities = ctx->managed_caps ? ctx->managed_caps :
            MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT | (ctx->monitor_control ? MD_CAP_MONITOR : 0) |
            (ctx->clipboard_requested ? MD_CAP_CLIPBOARD : 0),
        .tree_format = MD_TREE_FORMAT_COMPACT,
        .clipboard_directions=ctx->clipboard_requested,
        .live_grants = true,
#ifdef MD_HAVE_CLIENT_AUDIO
        .audio_credit_window = true,
#endif
        .file_credit_window = true,
        .features = ctx->requested_features,
        .input_edges = true,
        .video_chunks = true,
        .startup_wait = true,
        .quality = ctx->requested_quality, .quality_present = true,
    };
    strcpy(req.output,ctx->requested_output);
    const char *our_pk = md_nostr_get_npub(nostr);
    if (our_pk)
        strncpy(req.fips_addr, our_pk, sizeof(req.fips_addr) - 1);
    /* Our embedded node has its own key: name it under the account's seal
     * so the host admits exactly that node (md-yqcl.7). */
    if (g_fips_node && md_fips_embed_identity(g_fips_node, req.fips_node, NULL) != 0) {
        fprintf(stderr, "ERROR: embedded FIPS node has no identity\n");
        return -1;
    }

    /* A fresh id per negotiation (including reconnects); its authenticated
     * validity window is this client's own wait for the answer. */
    uint32_t wait_ms = md_client_answer_budget(timeout_ms);
    uint32_t lifetime_s = (wait_ms + 999) / 1000;
    MD_PERF_MARK(request_prepare);
    if (md_session_request_prepare(&req, (int64_t)time(NULL), (uint32_t)lifetime_s) != 0) {
        fprintf(stderr, "ERROR: failed to generate session request id\n");
        return -1;
    }

    char *req_json = md_session_request_to_json(&req);
    if (!req_json) {
        fprintf(stderr, "ERROR: failed to serialize session request\n");
        return -1;
    }

    /* Arm correlation before publishing: the answer may arrive first. */
    pthread_mutex_lock(&g_negotiation_mu);
    reset_session_accept_state(ctx);
    ctx->connection_status = NULL;
    ctx->pending_req = req;
    ctx->pending_reconnect = ctx->has_bound;
    ctx->request_pending = 1;
    ctx->request_started_ms = MD_CLIENT_CLOCK_MS();
    uint64_t deadline = ctx->answer_deadline_ms = ctx->request_started_ms + wait_ms;
    pthread_mutex_unlock(&g_negotiation_mu);

    printf("client: sending session request DM (request_id=%.8s...)...\n", req.request_id);
    if (md_nostr_start_client_request(nostr, host_pubkey_hex, req_json, req.request_id,
                                      deadline * 1000000ULL))
        on_client_request_result(req.request_id, false, ctx);
    free(req_json);

    /* Event-driven wait on the accept channel. A wakeup can be stale (an
     * earlier negotiation's signal), so re-check state until the deadline. */
    void *dummy = NULL;
    GoSelectCase cases[] = {
        { .op = GO_SELECT_RECEIVE, .chan = ctx->session_ch, .recv_buf = &dummy },
        { .op = GO_SELECT_RECEIVE, .chan = g_shutdown_ch, .recv_buf = &dummy },
        { .op = GO_SELECT_RECEIVE, .chan = ctx->cancel_ch, .recv_buf = &dummy },
    };
    int accepted;
    for (;;) {
        pthread_mutex_lock(&g_negotiation_mu);
        bool publish_rejected = ctx->publish_rejected;
        pthread_mutex_unlock(&g_negotiation_mu);
        bool routes_failed = md_nostr_client_routes_failed(nostr, publish_rejected);
        pthread_mutex_lock(&g_negotiation_mu);
        uint32_t left = md_client_budget_left(ctx->answer_deadline_ms, MD_CLIENT_CLOCK_MS(), UINT32_MAX);
        if (routes_failed && !ctx->session_accepted && !ctx->startup_until) {
            ctx->session_accepted = CLIENT_NEGOTIATION_RELAY_FAILED;
            ctx->connection_status = publish_rejected ? "Session request publication failed on all routes" :
                "All session inbox routes refused";
        }
        accepted = ctx->session_accepted;
        bool done = accepted || !left || !client_owner_current(ctx);
        if (done) {
            ctx->request_pending = 0;
            if (!accepted && !left)
                ctx->connection_status = ctx->startup_until ?
                    "Host startup expired while waiting for local approval or capture" :
                    "Host did not answer before the request expired (unreachable or not yet approved)";
        }
        pthread_mutex_unlock(&g_negotiation_mu);
        if (done) break;
        go_select_timeout(cases, 3, left);
    }
    if (!md_nostr_finish_client_request(nostr, req.request_id))
        ctx->pending_req.request_id[0] = '\0';

    if (!client_owner_current(ctx)) {
        fprintf(stderr, "client: session negotiation cancelled\n");
        return -1;
    }
    if (accepted < 0) {
        fprintf(stderr, "client: %s\n", ctx->connection_status);
        if (accepted == CLIENT_NEGOTIATION_REFUSED) ctx->recovery.end_reason = MD_CLIENT_END_REFUSED;
        return accepted;
    }
    if (!accepted) {
        fprintf(stderr, "ERROR: timed out waiting for session accept: %s\n", ctx->connection_status);
        if (ctx->monitor_control || ctx->clipboard_requested)
            fprintf(stderr,"  Requested monitor/clipboard capabilities require an updated host and explicit grants.\n");
        return -1;
    }

    const char *missing[MD_FEATURE_COUNT];
    int missing_count = md_features_to_strings(req.features & ~ctx->granted_features, missing, MD_FEATURE_COUNT);
    for (int i = 0; i < missing_count; ++i)
        fprintf(stderr, "client: requested feature not granted: %s\n", missing[i]);
    printf("client: session accepted (id=%s)\n", ctx->accepted_session_id);
    *out_req = req;
    return 0;
}

static int send_session_info(MdStream *stream, ClientCtx *ctx) {
    if (!stream || !ctx || !client_owner_current(ctx))
        return -1;

    uint64_t now = md_now_ms();
    uint32_t budget = md_client_budget_left(ctx->route_deadline_ms, now, MD_SESSION_BIND_TIMEOUT_MS);
    if (!budget) return -1;
    uint64_t bind_deadline = now + budget;
    MdSessionAccept acc = { .tree_format = ctx->accepted_tree_format };
    strncpy(acc.session_id, ctx->accepted_session_id, sizeof(acc.session_id) - 1);
    acc.granted = ctx->granted_caps;
    acc.features = ctx->granted_features;

    memcpy(acc.stream_token, ctx->stream_token, sizeof(acc.stream_token));
    char *info_json = md_session_bind_to_json(&acc);
    OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
    if (!info_json)
        return -1;

    if (!client_owner_current(ctx)) {
        OPENSSL_cleanse(info_json, strlen(info_json)); free(info_json); return -1;
    }
    uint64_t write_deadline = (uint64_t)md_now_ms() + MD_STREAM_WRITE_STALL_MS;
    if (write_deadline > bind_deadline) write_deadline = bind_deadline;
    int ret = md_stream_send_until(stream, MD_PKT_SESSION_INFO, 0,
                                   (const uint8_t *)info_json,
                                   (uint32_t)strlen(info_json), write_deadline);
    OPENSSL_cleanse(info_json, strlen(info_json));
    free(info_json);
    OPENSSL_cleanse(ctx->stream_token, sizeof(ctx->stream_token));
    if (ret != 0) return -1;

    /* Do not declare this client active on a successful send alone. */
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    budget = md_client_budget_left(bind_deadline, md_now_ms(), MD_SESSION_BIND_TIMEOUT_MS);
    if (!budget || !client_owner_current(ctx)) return -1;
    ret = md_stream_recv(stream, &hdr, &payload, budget);
    if (ret != 0) return -1;
    bool valid = hdr.type == MD_PKT_SESSION_INFO && hdr.payload_len > 0 &&
        hdr.payload_len <= MD_SESSION_JSON_MAX &&
        !memchr(payload, '\0', hdr.payload_len);
    if (valid) {
        char json[MD_SESSION_JSON_MAX + 1];
        memcpy(json, payload, hdr.payload_len);
        json[hdr.payload_len] = '\0';
        MdSessionAccept ack;
        valid = md_session_accept_from_json(json, &ack) == 0 &&
            strcmp(ack.session_id, ctx->accepted_session_id) == 0 &&
            ack.granted == ctx->granted_caps && ack.features == ctx->granted_features &&
            ack.tree_format == ctx->accepted_tree_format &&
            ack.video_chunks == ctx->video_chunks &&
            ack.clipboard_directions==ctx->clipboard_directions &&
            ack.quality_present==ctx->quality_supported &&
            (!ack.quality_present || !memcmp(&ack.quality,&ctx->effective_quality,sizeof(ack.quality))) && !ack.stream_token[0];
    }
    free(payload);
    if (!valid || !client_owner_current(ctx) || (uint64_t)md_now_ms() >= bind_deadline) return -1;
    if (ctx->video_chunks) md_stream_enable_video_chunks(stream);
    return 0;
}

static void cancel_client_connect(ClientCtx *ctx) {
    md_signer_cancel(ctx->quick_cancel);
    md_signer_cancel(ctx->switch_cancel);
    if (!atomic_exchange(&ctx->cancel_connect, true) && ctx->cancel_ch)
        go_channel_close(ctx->cancel_ch);
    /* Borrow only while holding the same lock the worker uses to withdraw
     * the candidate. Close wakes bind I/O; the worker alone destroys it. */
    pthread_mutex_lock(&g_connect_mu);
    if (ctx->binding_stream)
        md_stream_close(ctx->binding_stream);
    pthread_mutex_unlock(&g_connect_mu);
}

static int bind_client_stream(MdStream *stream, ClientCtx *ctx, const MdStreamTlsConfig *tls) {
    pthread_mutex_lock(&g_connect_mu);
    if (!client_owner_current(ctx)) {
        pthread_mutex_unlock(&g_connect_mu);
        md_stream_close(stream);
        return -1;
    }
    ctx->binding_stream = stream;
    pthread_mutex_unlock(&g_connect_mu);
    int rc = 0;
    if (tls) {
        uint32_t budget = md_client_budget_left(ctx->route_deadline_ms, md_now_ms(), MD_CLIENT_ROUTE_MS);
        if (!budget || md_stream_start_tls(stream, budget, tls) != 0) {
            fprintf(stderr, "ERROR: pinned TLS 1.3 failed; no token sent, no plaintext fallback\n");
            rc = -1;
        } else MD_PERF_MARK(tls_ready);
    }
    if (!rc) {
        ctx->phase = MD_CLIENT_BINDING;
        launch_status(MD_LAUNCH_BIND);
        rc = send_session_info(stream, ctx);
        if (!rc) MD_PERF_MARK(session_bind);
    }
    pthread_mutex_lock(&g_connect_mu);
    /* Cancellation publishes its flag before it takes this mutex. A failed
     * worker may win the mutex, so it must close before withdrawing the
     * candidate rather than leaving a stream the canceller cannot find. */
    if (rc || !client_owner_current(ctx)) {
        md_stream_close(stream);
        rc = -1;
    }
    ctx->binding_stream = NULL;
    pthread_mutex_unlock(&g_connect_mu);
    return rc;
}

static uint32_t retry_uniform(uint32_t n) {
    uint32_t r;
    uint32_t floor = (uint32_t)(0u - n) % n;
    do {
        if (RAND_bytes((unsigned char *)&r, sizeof(r)) != 1) return n / 2;
    } while (r < floor);
    return r % n;
}

static uint32_t next_retry(ClientCtx *ctx) {
    if (!ctx->retry_upper_ms) ctx->retry_upper_ms = MD_CLIENT_RETRY_FIRST_MS;
    return md_client_retry_delay(&ctx->retry_upper_ms, retry_uniform);
}

static int wait_client_backoff(ClientCtx *ctx, uint32_t delay_ms) {
    void *value;
    GoSelectCase cases[] = {
        { .op = GO_SELECT_RECEIVE, .chan = ctx->session_ch, .recv_buf = &value },
        { .op = GO_SELECT_RECEIVE, .chan = g_shutdown_ch, .recv_buf = &value },
        { .op = GO_SELECT_RECEIVE, .chan = ctx->cancel_ch, .recv_buf = &value },
    };
    int64_t deadline = now_us() + (int64_t)delay_ms * 1000;
    while (client_owner_current(ctx)) {
        int64_t left = deadline - now_us();
        if (left <= 0) return 0;
        go_select_timeout(cases, ctx->cancel_ch ? 3 : (g_shutdown_ch ? 2 : 1), (left + 999) / 1000);
    }
    return -1;
}

static MdStream *dial_tcp_session(const char *host, uint16_t port, bool fips, ClientCtx *ctx);

/* No readiness-event command exists in the FIPS control protocol. Use actual
 * dial outcomes and fresh control snapshots, with cancellable exponential
 * retry backoff, never a sleep-based path gate or a new session request. */
static MdStream *dial_fips_session(const char *npub, const char *control,
                                   uint16_t port, ClientCtx *ctx) {
    uint64_t deadline = ctx->route_deadline_ms;
    uint32_t backoff = 100;
    MdFipsPeerReadiness ready = {0};
    MdFipsPeerReadinessState state = MD_FIPS_PEER_CONVERGING;
    while (client_owner_current(ctx)) {
        uint32_t budget = md_client_budget_left(deadline, md_now_ms(), MD_CLIENT_DIAL_MS);
        if (!budget) break;
        state = md_fips_control_check_peer_ready(control, npub, budget, &ready);
        if (!client_owner_current(ctx)) break;
        budget = md_client_budget_left(deadline, md_now_ms(), MD_CLIENT_DIAL_MS);
        if (!budget) break;
        if (state == MD_FIPS_PEER_READY) {
            MdStream *stream = dial_tcp_session(npub, port, true, ctx);
            if (stream) {
                if ((uint64_t)md_now_ms() < deadline && client_owner_current(ctx)) return stream;
                md_stream_destroy(stream);
                break;
            }
        } else if (state == MD_FIPS_PEER_ERROR &&
                   ready.control_result != MD_FIPS_CONTROL_DAEMON_UNAVAILABLE) {
            break; /* malformed/unsupported control state is not transient */
        }
        uint32_t delay = md_client_budget_left(deadline, md_now_ms(), backoff);
        if (!delay || wait_client_backoff(ctx, delay) != 0) break;
        if (backoff < 2000) backoff = backoff * 2 > 2000 ? 2000 : backoff * 2;
    }
    if (state == MD_FIPS_PEER_NOT_FOUND && client_owner_current(ctx))
        print_fips_setup_guidance("client", npub, &ready);
    return NULL;
}

/* Dial the host's embedded node, named in its acceptance. The node need not
 * know that peer beforehand: the dial itself makes the mesh look it up, so
 * dial first and let the node's own events, not a timer, say when a failed
 * route is worth retrying. A refusal on a usable route is a real dial
 * failure and backs off like the daemon path. Bounded by the route deadline. */
static MdStream *dial_embed_session(const char *node_npub, uint16_t port, ClientCtx *ctx) {
    uint64_t deadline = ctx->route_deadline_ms;
    uint32_t backoff = 100;
    while (client_owner_current(ctx)) {
        uint32_t budget = md_client_budget_left(deadline, md_now_ms(), MD_CLIENT_DIAL_MS);
        if (!budget) break;
        MdStream *stream = md_fips_embed_connect(g_fips_node, node_npub, port, budget);
        if (stream) {
            if ((uint64_t)md_now_ms() < deadline && client_owner_current(ctx)) return stream;
            md_stream_destroy(stream);
            break;
        }
        if (errno == EINVAL || errno == ENETDOWN || errno == ECANCELED ||
            !client_owner_current(ctx)) break;
        uint32_t delay = md_client_budget_left(deadline, md_now_ms(), backoff);
        if (!delay) break;
        MdFipsPeerReadiness ready;
        MdFipsPeerReadinessState state =
            md_fips_embed_wait_peer_ready(g_fips_node, node_npub, 0, &ready);
        if (state == MD_FIPS_PEER_READY) {
            if (wait_client_backoff(ctx, delay) != 0) break;
        } else if (state == MD_FIPS_PEER_ERROR ||
                   md_fips_embed_wait_peer_ready(g_fips_node, node_npub, delay, &ready) ==
                       MD_FIPS_PEER_ERROR) {
            break;
        }
        if (backoff < 1000) backoff = backoff * 2 > 1000 ? 1000 : backoff * 2;
    }
    return NULL;
}

/* getaddrinfo() is not cancellable portably. Keep at most one direct dial
 * worker in flight (direct or daemon-mode FIPS), with no borrowed client state. The caller can leave at
 * the deadline; a late result is destroyed rather than entering TLS. */
typedef struct {
    atomic_uint refs;
    GoChannel *done;
    char *host;
    uint16_t port;
    uint64_t deadline;
    bool fips;
    MdStream *stream; /* g_connect_mu */
} DirectDial;
static atomic_bool direct_dial_active;

static void direct_dial_unref(DirectDial *dial) {
    if (atomic_fetch_sub(&dial->refs, 1) != 1) return;
    md_stream_destroy(dial->stream);
    if (dial->done) go_channel_unref(dial->done);
    free(dial->host);
    free(dial);
}

static void *direct_dial_worker(void *data) {
    DirectDial *dial = data;
    uint32_t left = md_client_budget_left(dial->deadline, md_now_ms(), MD_CLIENT_DIAL_MS);
    MdStream *stream = NULL;
    MD_PERF_MARK(tcp_start);
    if (left) stream = dial->fips ? md_stream_connect_fips(dial->host, dial->port, left) :
        md_stream_connect(dial->host, dial->port, left);
    if (stream) MD_PERF_MARK(tcp_connected);
    pthread_mutex_lock(&g_connect_mu);
    dial->stream = stream;
    pthread_mutex_unlock(&g_connect_mu);
    atomic_store(&direct_dial_active, false);
    go_channel_close(dial->done);
    direct_dial_unref(dial);
    return NULL;
}

static MdStream *dial_tcp_session(const char *host, uint16_t port, bool fips, ClientCtx *ctx) {
    uint64_t now = md_now_ms();
    uint32_t budget = md_client_budget_left(ctx->route_deadline_ms, now, MD_CLIENT_DIAL_MS);
    if (!budget || atomic_exchange(&direct_dial_active, true)) return NULL;
    DirectDial *dial = calloc(1, sizeof(*dial));
    pthread_t thread;
    if (dial) {
        dial->refs = 2;
        dial->deadline = now + budget;
        dial->port = port;
        dial->fips = fips;
        dial->done = go_channel_create(1);
        dial->host = strdup(host);
    }
    if (!dial || !dial->done || !dial->host || pthread_create(&thread, NULL, direct_dial_worker, dial)) {
        if (dial) { dial->refs = 1; direct_dial_unref(dial); }
        atomic_store(&direct_dial_active, false);
        return NULL;
    }
    pthread_detach(thread);
    GoSelectCase wait[] = {{.op = GO_SELECT_RECEIVE, .chan = dial->done},
        {.op = GO_SELECT_RECEIVE, .chan = ctx->cancel_ch},
        {.op = GO_SELECT_RECEIVE, .chan = g_shutdown_ch}};
    budget = md_client_budget_left(dial->deadline, md_now_ms(), MD_CLIENT_DIAL_MS);
    MdStream *stream = NULL;
    if (budget && go_select_timeout(wait, 3, budget).selected_case == 0 &&
        client_owner_current(ctx) && (uint64_t)md_now_ms() < dial->deadline) {
        pthread_mutex_lock(&g_connect_mu);
        stream = dial->stream;
        dial->stream = NULL;
        pthread_mutex_unlock(&g_connect_mu);
    }
    direct_dial_unref(dial);
    return stream;
}

static bool embedded_rendezvous_failed(ClientCtx *ctx) {
    if (!g_fips_node || !g_fips_builtin) return false;
    MdFipsRendezvous meeting = {0};
    if (md_fips_embed_wait_rendezvous(g_fips_node, 0, &meeting) != MD_FIPS_RENDEZVOUS_FAILED)
        return false;
    char text[320];
    fprintf(stderr, "ERROR: embedded FIPS node cannot meet the host's node: %s\n",
            md_fips_rendezvous_describe(&meeting, text, sizeof(text)));
    ctx->recovery.end_reason = MD_CLIENT_END_FIPS_UNAVAILABLE;
    return true;
}

static MdStream *connect_client_stream(const char *host, const char *npub,
                                       const char *fips_control_socket,
                                       uint16_t port, uint32_t timeout_ms,
                                       MdNostr *nostr,
                                       const char *host_pubkey_hex,
                                       ClientCtx *ctx,
                                       MdSession *session) {
    MdStream *stream = NULL;
    if (!client_owner_current(ctx)) return NULL;

    if (!npub || !nostr || !host_pubkey_hex || !host_pubkey_hex[0]) {
        fprintf(stderr, "ERROR: authenticated session requires --npub host identity\n");
        return NULL;
    }

    ctx->error = MD_CLIENT_ERROR_NONE;
    /* Check only the local daemon. The authenticated answer names the route. */
    if (!host && !g_fips_node) {
        ctx->phase = MD_CLIENT_FIPS;
        launch_status(MD_LAUNCH_FIPS);
        printf("client: checking FIPS daemon health...\n");
        if (check_fips_daemon(fips_control_socket,
                              timeout_ms && timeout_ms < 1000 ? timeout_ms : 1000) != 0)
            return NULL;

    }

    /* Fail a permanently unsuitable built-in node, but do not wait for route
     * convergence before asking the host which node to dial. */
    if (embedded_rendezvous_failed(ctx) || !client_owner_current(ctx)) return NULL;

    /* Endpoint selection never bypasses identity-pinned Nostr admission. */
    ctx->phase = MD_CLIENT_NEGOTIATING;
    launch_status(MD_LAUNCH_APPROVAL);
    MdSessionRequest req;
    int negotiated = negotiate_session(nostr, ctx, host_pubkey_hex, timeout_ms, &req);
    if (negotiated || !client_owner_current(ctx)) {
        if (!ctx->recovery.end_reason && client_owner_current(ctx)) embedded_rendezvous_failed(ctx);
        return NULL;
    }

    if (!ctx->tls_cert_sha256[0]) {
        fprintf(stderr, "ERROR: pinned TLS 1.3 required; host acceptance has no certificate pin; upgrade host\n");
        OPENSSL_cleanse(ctx->stream_token, sizeof(ctx->stream_token));
        return NULL;
    }
    ctx->phase = MD_CLIENT_CONNECTING;
    launch_status(MD_LAUNCH_DIAL);
    if ((uint64_t)md_now_ms() >= ctx->route_deadline_ms) return NULL;
    if (host) {
        printf("client: connecting to %s:%u...\n", host, port);
        stream = dial_tcp_session(host, port, false, ctx);
    } else if (g_fips_node) {
        /* The host's node is the one its account just named. A host that
         * names none is behind a FIPS daemon, whose node carries the host
         * account's own key: the pinned identity this session was asked of. */
        const char *node = ctx->host_fips_node[0] ? ctx->host_fips_node : npub;
        /* Only the correlated, authenticated acceptance lets us add this
         * node. Doing so before any dial also releases a fresh host offer
         * that arrived over FIPS rendezvous ahead of the sealed acceptance. */
        int admitted = md_fips_embed_admit(g_fips_node, node);
        if (admitted) {
            fprintf(stderr, "ERROR: embedded FIPS node cannot admit the host's node: %s\n", strerror(admitted));
            OPENSSL_cleanse(ctx->stream_token, sizeof(ctx->stream_token));
            return NULL;
        }
        printf("client: connecting via embedded FIPS node to %.*s...%s\n", 12, node,
               ctx->host_fips_node[0] ? "" : " (the host's FIPS daemon)");
        /* Only a node explicitly named in the authenticated acceptance can
         * select a LAN hint. Do not treat a LAN advert as an account mapping. */
        if (ctx->host_fips_node[0] && client_owner_current(ctx) &&
            (uint64_t)md_now_ms() < ctx->route_deadline_ms)
            (void)md_fips_embed_lan_dial(g_fips_node, node, NULL);
        stream = dial_embed_session(node, port, ctx);
    } else {
        /* Through the daemon, to the host's embedded node when it named one. */
        const char *node = ctx->host_fips_node[0] ? ctx->host_fips_node : npub;
        printf("client: connecting via FIPS to %.*s...%s\n", 12, node,
               ctx->host_fips_node[0] ? " (the host's embedded node)" : "");
        stream = dial_fips_session(node, fips_control_socket, port, ctx);
        if (!stream && ctx->host_fips_node[0])
            fprintf(stderr, "  The host runs an embedded FIPS node (%s). The local FIPS daemon reaches it only\n"
                            "  if it can discover that node: Nostr rendezvous on a relay the host also uses, with a\n"
                            "  discovery policy that admits it, or the node listed as a peer.\n",
                    ctx->host_fips_node);
    }
    if (!stream) {
        if (embedded_rendezvous_failed(ctx)) return NULL;
        fprintf(stderr, "ERROR: %s connect failed\n", host ? "direct TCP" : "FIPS");
        if (!host && g_fips_node)
            fprintf(stderr, "  If NAT traversal is unavailable, use --fips-config with a static peer "
                            "address reachable from this machine.\n");
        MdFipsRendezvous meeting;
        char text[320];
        MdFipsRendezvousState met = md_fips_embed_wait_rendezvous(g_fips_node, 0, &meeting);
        if (met != MD_FIPS_RENDEZVOUS_UNKNOWN && met != MD_FIPS_RENDEZVOUS_NONE &&
            !md_fips_rendezvous_reachable(&meeting))
            fprintf(stderr, "  This side's embedded FIPS node: %s\n",
                    md_fips_rendezvous_describe(&meeting, text, sizeof(text)));
        return NULL;
    }
    MdStreamTlsConfig tls = { .enabled = true, .cert_sha256 = ctx->tls_cert_sha256 };
    if (bind_client_stream(stream, ctx, &tls) != 0 ||
        !client_owner_current(ctx) || md_stream_start_liveness(stream)) {
        fprintf(stderr, "ERROR: session binding/ACK failed\n");
        md_stream_destroy(stream);
        return NULL;
    }

    md_session_reset(session);
    md_session_request(session, npub, req.capabilities,
                       ctx->accepted_tree_format);
    md_session_accept(session, ctx->accepted_session_id, ctx->granted_caps);
    md_session_activate(session);

    if (!client_owner_current(ctx)) {
        md_stream_destroy(stream);
        return NULL;
    }
    ctx->phase = MD_CLIENT_STREAMING;
    ctx->error = MD_CLIENT_ERROR_NONE;
    ctx->has_bound = true;
    ctx->retry_upper_ms = MD_CLIENT_RETRY_FIRST_MS;
    ctx->recovery.retrying = false;
    return stream;
}

static void *client_write_packets(void *arg) {
    ClientWriter *w = arg;
    uint32_t seq = 1; /* bind used zero */
    pthread_mutex_lock(&w->mu);
    while (!w->stopping && md_stream_is_connected(w->stream)) {
        MdSendPacket pkt;
        uint64_t ready_ns = 0;
        if (w->control.count) {
            pkt = md_send_queue_pop(&w->control);
            pthread_cond_broadcast(&w->ready); /* space for an ordered control producer */
        } else {
            /* The viewer sends no video; use idle-video round robin. Writer
             * and lane are recreated on every bind, fencing old generations. */
            md_feature_queue_prune(&w->feature, w->features, 0);
            if (!md_feature_queue_take(&w->feature, false, &w->files, md_monotonic_ns(), &pkt, &ready_ns)) {
                if (ready_ns) md_cond_timedwait_until(&w->ready, &w->mu, ready_ns);
                else pthread_cond_wait(&w->ready, &w->mu);
                continue;
            }
        }
        if ((w->caps & pkt.required_caps) != pkt.required_caps) {
            free(pkt.data);
            continue;
        }
        pthread_mutex_unlock(&w->mu);
        int rc = md_stream_send_progress(w->stream, pkt.type, seq++, pkt.data, (uint32_t)pkt.len);
        free(pkt.data);
        if (rc) md_stream_close(w->stream);
        pthread_mutex_lock(&w->mu);
        if (rc) break;
    }
    pthread_cond_broadcast(&w->ready); /* release a producer on write failure */
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

static bool client_start_writer(ClientCtx *ctx, MdStream *stream) {
    ClientWriter *w = &ctx->writer;
    if (md_stream_limit_send_backlog(stream) || pthread_mutex_init(&w->mu, NULL)) return false;
    if (md_cond_init_monotonic(&w->ready)) {
        pthread_mutex_destroy(&w->mu);
        return false;
    }
    w->stream = stream;
    w->control = (MdSendQueue){.slots = w->control_slots,
        .capacity = sizeof(w->control_slots) / sizeof(*w->control_slots)};
    w->feature = (MdSendQueue){.slots = w->feature_slots, .capacity = MD_FEATURE_QUEUE_SLOTS};
    w->caps = ctx->granted_caps;
    ctx->unavailable_features = 0;
    ctx->bound_features = w->features = ctx->granted_features;
    w->stopping = false;
    md_feature_file_bucket_init(&w->files, md_monotonic_ns());
    if (!pthread_create(&w->thread, NULL, client_write_packets, w)) return true;
    w->stream = NULL;
    pthread_cond_destroy(&w->ready);
    pthread_mutex_destroy(&w->mu);
    return false;
}

static void client_stop_writer(ClientCtx *ctx) {
    ClientWriter *w = &ctx->writer;
    if (!w->stream) return;
    md_stream_close(w->stream); /* abort in-flight write before joining */
    pthread_mutex_lock(&w->mu);
    w->stopping = true;
    pthread_cond_broadcast(&w->ready);
    pthread_mutex_unlock(&w->mu);
    pthread_join(w->thread, NULL);
    md_viewer_file_clear(&ctx->file, NULL, false);
    client_clipboard_files_destroy(ctx->clipboard_files);
    ctx->clipboard_files = NULL;
    md_send_queue_clear(&w->control);
    md_send_queue_clear(&w->feature);
#ifdef MD_HAVE_CLIENT_AUDIO
    md_audio_playback_destroy(ctx->audio);
    ctx->audio = NULL;
    ctx->audio_op = NULL;
    ctx->audio_status = NULL;
    clear_video_clock(ctx);
#endif
#ifdef MD_HAVE_VIEWER_TERMINAL
    md_terminal_clear(&ctx->terminal, "Terminal disconnected");
#endif
    ctx->next_feature_id = 0;
    md_feature_operations_clear(&ctx->feature_ops);
    md_viewer_screenshot_clear(&ctx->screenshot);
    md_file_stage_destroy(ctx->screenshot_stage);
    ctx->screenshot_stage = NULL;
    ctx->screenshot_id = 0;
    ctx->screenshot_op = NULL;
    ctx->screenshot_status = NULL;
    pthread_cond_destroy(&w->ready);
    pthread_mutex_destroy(&w->mu);
    w->stream = NULL;
}

static bool client_motion_packet(uint8_t type, const void *data, size_t len) {
    /* Control INPUT comes from md_input_event_pack. A pure MOVE has only
     * the fixed header and frame tag, with no button or text payload. */
    const uint8_t *bytes = data;
    return type == MD_PKT_INPUT && len == MD_INPUT_EVENT_HDR_LEN + MD_INPUT_EVENT_TAG_LEN &&
        bytes && bytes[0] == MD_INPUT_EV_MOVE && !bytes[1] && !bytes[6] && !bytes[7];
}

static bool client_send_control(ClientCtx *ctx, uint8_t type, uint32_t caps,
                                const void *data, size_t len) {
    ClientWriter *w = &ctx->writer;
    if (type == MD_PKT_FEATURE || len > MD_STREAM_MAX_PAYLOAD || (len && !data) ||
        !md_stream_is_connected(w->stream)) return false;
    MdSendQueue *q = &w->control;
    bool motion = client_motion_packet(type, data, len);
    bool queued = false;
    pthread_mutex_lock(&w->mu);
    while (!w->stopping && md_stream_is_connected(w->stream)) {
        if (motion && q->count) {
            MdSendPacket *last = &q->slots[(q->head + q->count - 1) % q->capacity];
            if (client_motion_packet(last->type, last->data, last->len)) {
                memcpy(last->data, data, len); /* includes the newer frame tag */
                queued = true;
                break;
            }
        }
        if (q->count < q->capacity && len <= MD_STREAM_MAX_PAYLOAD - q->bytes) {
            uint8_t *copy = len ? malloc(len) : NULL;
            if (len && !copy) { md_stream_close_because(w->stream, "viewer out of memory queueing a packet"); break; }
            if (len) memcpy(copy, data, len);
            queued = md_send_queue_push(q, (MdSendPacket){
                .type = type, .required_caps = caps, .data = copy, .len = len,
            }, MD_STREAM_MAX_PAYLOAD);
            pthread_cond_signal(&w->ready);
            break;
        }
        /* Preserve ordered control at saturation. Only the transport's
         * progress watchdog decides a write stall, even if a feature send
         * is the in-flight packet. Cond wait releases the writer mutex. */
        pthread_cond_wait(&w->ready, &w->mu);
    }
    pthread_mutex_unlock(&w->mu);
    return queued;
}

typedef void (*ClientFeatureHandler)(ClientCtx *, const MdFeatureFrame *,
                                    MdFeatureOperation *, const cJSON *);
static bool client_queue_feature(ClientCtx *ctx, const MdFeatureFrame *frame,
                                 MdFeatureSendClass send_class) {
    ClientWriter *w = &ctx->writer;
    if (!w->stream) return false;
    pthread_mutex_lock(&w->mu);
    bool start = frame->kind == MD_FEATURE_START;
    bool ok = !w->stopping && (w->features & md_feature_grant(frame->feature)) &&
        (!start || md_feature_queue_reserve(&w->feature, frame->operation_id));
    if (ok) {
        ok = md_feature_queue_push(&w->feature, frame, MD_FEATURE_VIEWER, 0,
                                   send_class, md_monotonic_ns());
        if (!ok && start) md_feature_queue_release(&w->feature, frame->operation_id);
    }
    if (ok) pthread_cond_signal(&w->ready);
    pthread_mutex_unlock(&w->mu);
    return ok;
}

static bool client_clipboard_send(void *data, const MdFeatureFrame *f, MdFeatureSendClass cls) {
    ClientCtx *ctx = data;
    ClientWriter *w = &ctx->writer;
    if (!w->stream) return false;
    pthread_mutex_lock(&w->mu);
    bool start = f->kind == MD_FEATURE_START;
    bool ok = !w->stopping && (w->features & md_feature_grant(f->feature)) &&
        (w->caps & MD_CAP_CLIPBOARD) && (!start || md_feature_queue_reserve(&w->feature, f->operation_id));
    if (ok) {
        ok = md_feature_queue_push(&w->feature, f, MD_FEATURE_VIEWER, 0, cls, md_monotonic_ns());
        if (ok) {
            md_feature_queue_require(&w->feature, f->operation_id, MD_CAP_CLIPBOARD);
            pthread_cond_signal(&w->ready);
        } else if (start) md_feature_queue_release(&w->feature, f->operation_id);
    }
    pthread_mutex_unlock(&w->mu);
    return ok;
}

static MdFeatureOperation *client_clipboard_start(void *data, MdWireFeature feature, const cJSON *args) {
    ClientCtx *ctx = data;
    if (ctx->next_feature_id == UINT64_MAX) return NULL;
    char *json = cJSON_PrintUnformatted(args);
    if (!json) return NULL;
    MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_START, .operation_id = ++ctx->next_feature_id,
        .body = (const uint8_t *)json, .body_len = strlen(json)};
    MdFeatureOperation *op;
    MdFeatureAdmission admission = md_feature_admit(&ctx->feature_ops, &f, MD_FEATURE_VIEWER,
        ctx->bound_features, ctx->granted_features, &op);
    bool ok = admission == MD_FEATURE_DISPATCH && client_clipboard_send(ctx, &f, MD_SEND_ORDERED);
    if (!ok && op) md_feature_retire(op);
    cJSON_free(json);
    return ok ? op : NULL;
}

static void client_clipboard_retire(void *data, uint64_t id, MdWireFeature feature, bool cancel) {
    ClientCtx *ctx = data;
    ClientWriter *w = &ctx->writer;
    if (cancel) {
        MdFeatureFrame f = {.kind = MD_FEATURE_CANCEL, .feature = feature, .operation_id = id};
        if (!client_clipboard_send(ctx, &f, MD_SEND_TERMINAL) && w->stream &&
            (ctx->granted_features & md_feature_grant(feature)) && (ctx->granted_caps & MD_CAP_CLIPBOARD))
            md_stream_close_because(w->stream, "viewer could not queue clipboard CANCEL (operation %llu)",
                                    (unsigned long long)id);
    }
    pthread_mutex_lock(&w->mu);
    if (!cancel) md_feature_queue_cancel(&w->feature, id);
    md_feature_queue_release(&w->feature, id);
    pthread_mutex_unlock(&w->mu);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->feature_ops.active[i].id == id) { md_feature_retire(&ctx->feature_ops.active[i]); break; }
}

static void client_screenshot_abort(ClientCtx *ctx, const char *status, bool cancel) {
    if (ctx->screenshot_op) {
        uint64_t id = ctx->screenshot_op->id;
        if (!cancel) {
            pthread_mutex_lock(&ctx->writer.mu);
            md_feature_queue_cancel(&ctx->writer.feature, id);
            pthread_mutex_unlock(&ctx->writer.mu);
        } else {
            /* Keep a queued START ahead of CANCEL so the host knows the ID. */
            MdFeatureFrame frame = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_CANCEL,
                .operation_id = id};
            client_queue_feature(ctx, &frame, MD_SEND_TERMINAL);
        }
        pthread_mutex_lock(&ctx->writer.mu);
        md_feature_queue_release(&ctx->writer.feature, id);
        pthread_mutex_unlock(&ctx->writer.mu);
        md_feature_retire(ctx->screenshot_op);
        ctx->screenshot_op = NULL;
    }
    md_viewer_screenshot_clear(&ctx->screenshot);
    ctx->screenshot_status = status;
}

static bool client_save_cancelled(void *stream) {
    return !g_running || !md_stream_is_connected(stream);
}

static void client_save_status(ClientCtx *ctx, MdFileResult result) {
    switch (result) {
    case MD_FILE_OK: ctx->screenshot_status = "Screenshot saved"; break;
    case MD_FILE_CANCELLED: ctx->screenshot_status = "Save cancelled"; break;
    case MD_FILE_UNAVAILABLE: ctx->screenshot_status = "Save dialog unavailable"; break;
    case MD_FILE_EXISTS: ctx->screenshot_status = "File already exists; choose a new name"; break;
    default: ctx->screenshot_status = "Could not save screenshot at that location"; break;
    }
}

static void *client_picker_parent(ClientCtx *ctx) {
    (void)ctx;
    void *parent = NULL;
#if defined(_WIN32) || defined(__APPLE__)
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(md_renderer_get_sdl_window(ctx->renderer), &info)) {
#ifdef _WIN32
        if (info.subsystem == SDL_SYSWM_WINDOWS) parent = info.info.win.window;
#else
        if (info.subsystem == SDL_SYSWM_COCOA) parent = info.info.cocoa.window;
#endif
    }
#endif
    return parent;
}

static void client_save_screenshot(ClientCtx *ctx, MdStream *stream) {
    if (ctx->screenshot_picker || !ctx->screenshot.complete || client_save_cancelled(stream))
        return;
    void *parent = client_picker_parent(ctx);
    MdFileStage *stage = NULL;
    MdFileResult result = md_file_stage_open_private(ctx->screenshot.length, &stage);
    if (result == MD_FILE_OK)
        result = md_file_stage_append(stage, 0, ctx->screenshot.png, ctx->screenshot.length);
    if (result == MD_FILE_OK) {
        ctx->screenshot_picker = md_file_pick_save_async(parent, "Save screenshot", "screenshot.png");
        if (ctx->screenshot_picker) {
            ctx->screenshot_stage = stage;
            return;
        }
        result = MD_FILE_UNAVAILABLE;
    }
    md_file_stage_destroy(stage);
    client_save_status(ctx, result);
}

static void client_poll_screenshot_save(ClientCtx *ctx, MdStream *stream) {
    if (!ctx->screenshot_picker) return;
    if (ctx->screenshot_stage && (!stream || client_save_cancelled(stream))) {
        md_file_stage_destroy(ctx->screenshot_stage);
        ctx->screenshot_stage = NULL;
        client_save_status(ctx, MD_FILE_CANCELLED);
    }
    /* Keep at most one native dialog alive, even across reconnects. A late
     * result from a disconnected session can only be freed, never published. */
    char *path;
    MdFileResult result;
    if (!md_file_pick_poll(ctx->screenshot_picker, &result, &path)) return;
    md_file_pick_destroy(ctx->screenshot_picker);
    ctx->screenshot_picker = NULL;
    if (ctx->screenshot_stage) {
        if (result == MD_FILE_OK)
            result = md_file_stage_commit_to(ctx->screenshot_stage, path,
                                             client_save_cancelled, stream);
        md_file_stage_destroy(ctx->screenshot_stage);
        ctx->screenshot_stage = NULL;
        client_save_status(ctx, result);
    }
    free(path);
}

static void client_request_screenshot(ClientCtx *ctx) {
    if (ctx->screenshot_op || !ctx->writer.stream || ctx->next_feature_id == UINT64_MAX ||
        !(ctx->granted_features & MD_FEATURE_SCREENSHOT)) return;
    ctx->screenshot_id = ++ctx->next_feature_id;
    MdFeatureFrame start = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_START,
        .operation_id = ctx->screenshot_id, .body = (const uint8_t *)"{}", .body_len = 2};
    if (md_feature_admit(&ctx->feature_ops, &start, MD_FEATURE_VIEWER, ctx->bound_features,
            ctx->granted_features, &ctx->screenshot_op) != MD_FEATURE_DISPATCH ||
        !client_queue_feature(ctx, &start, MD_SEND_ORDERED)) {
        client_screenshot_abort(ctx, "Could not request screenshot", false);
        return;
    }
    md_viewer_screenshot_clear(&ctx->screenshot);
    ctx->screenshot_status = "Receiving screenshot…";
    ctx->screenshot_deadline = md_feature_stall_deadline(MD_WIRE_SCREENSHOT, md_monotonic_ns());
}

static void client_screenshot_feature(ClientCtx *ctx, const MdFeatureFrame *frame,
                                      MdFeatureOperation *op, const cJSON *json) {
    if (frame->kind == MD_FEATURE_CANCEL) {
        client_screenshot_abort(ctx, "Screenshot cancelled", false);
        return;
    }
    MdFeatureFrame credit;
    switch (md_viewer_screenshot_receive(&ctx->screenshot, frame, json, &credit)) {
    case MD_SCREENSHOT_RECEIVING:
        op->opened = true;
        if (md_feature_credit(&op->flow[MD_FEATURE_HOST], false, credit.position, credit.value) != MD_FEATURE_INVALID &&
            client_queue_feature(ctx, &credit, MD_SEND_PROGRESS)) {
            ctx->screenshot_deadline = md_feature_stall_deadline(MD_WIRE_SCREENSHOT, md_monotonic_ns());
            break;
        }
        /* Fall through: cannot deliver the credit. */
    case MD_SCREENSHOT_REJECTED:
        client_screenshot_abort(ctx, "Screenshot transfer failed", true);
        break;
    case MD_SCREENSHOT_FAILED:
        client_screenshot_abort(ctx, "Host could not provide a screenshot", false);
        break;
    case MD_SCREENSHOT_COMPLETE:
        pthread_mutex_lock(&ctx->writer.mu);
        md_feature_queue_release(&ctx->writer.feature, op->id);
        pthread_mutex_unlock(&ctx->writer.mu);
        md_feature_retire(op);
        ctx->screenshot_op = NULL;
        ctx->screenshot_status = NULL;
        break;
    }
}

#ifdef MD_HAVE_CLIENT_AUDIO
static void client_audio_stop(ClientCtx *ctx, const char *status, bool cancel) {
    if (ctx->audio_op && ctx->audio_op->id) {
        MdFeatureFrame frame = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_CANCEL,
            .operation_id = ctx->audio_op->id};
        ClientWriter *w = &ctx->writer;
        if (cancel) {
            /* Preserve an unsent START ahead of CANCEL; the host rejects
             * cancellation of an ID it has never seen. */
            client_queue_feature(ctx, &frame, MD_SEND_TERMINAL);
        } else {
            pthread_mutex_lock(&w->mu);
            md_feature_queue_cancel(&w->feature, frame.operation_id);
            pthread_mutex_unlock(&w->mu);
        }
        pthread_mutex_lock(&w->mu);
        md_feature_queue_release(&w->feature, frame.operation_id);
        pthread_mutex_unlock(&w->mu);
        md_feature_retire(ctx->audio_op);
    }
    ctx->audio_op = NULL;
    md_audio_playback_destroy(ctx->audio);
    ctx->audio = NULL;
    ctx->audio_status = status;
    clear_video_clock(ctx);
}

static void client_audio_start(ClientCtx *ctx) {
    if (!(ctx->granted_features & MD_FEATURE_AUDIO_LIVE) || ctx->next_feature_id == UINT64_MAX)
        return;
    ctx->audio = md_audio_playback_create(true);
    if (!ctx->audio) {
        ctx->audio_status = "Could not open audio output";
        return;
    }
    md_audio_playback_volume(ctx->audio, ctx->audio_volume);
    MdFeatureFrame frame = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_START,
        .operation_id = ++ctx->next_feature_id, .body = (const uint8_t *)"{}", .body_len = 2};
    if (md_feature_admit(&ctx->feature_ops, &frame, MD_FEATURE_VIEWER, ctx->bound_features,
                         ctx->granted_features, &ctx->audio_op) != MD_FEATURE_DISPATCH ||
        !client_queue_feature(ctx, &frame, MD_SEND_ORDERED)) {
        client_audio_stop(ctx, "Could not request audio", false);
        return;
    }
    ctx->audio_status = "Starting audio…";
    ctx->audio_deadline = md_monotonic_ns() + UINT64_C(3000000000);
}

static bool client_audio_credit(ClientCtx *ctx, MdFeatureOperation *op, uint64_t pos) {
    /* Grant a fixed ceiling to cover RTT spikes from the first packet.
     * Credit permits sending current audio; it does not set playout depth. */
    MdFeatureFrame credit = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_CREDIT,
        .operation_id = op->id, .position = pos,
        .value = op->audio_credit_window ? MD_FEATURE_AUDIO_CREDIT_MAX : MD_AUDIO_CREDIT};
    return md_feature_audio_credit(&op->flow[MD_FEATURE_HOST], op->audio_credit_window,
                                   pos, credit.value) == MD_FEATURE_OK &&
           client_queue_feature(ctx, &credit, MD_SEND_PROGRESS);
}

static void client_audio_feature(ClientCtx *ctx, const MdFeatureFrame *frame,
                                 MdFeatureOperation *op, const cJSON *json) {
    if (!op || !ctx->audio) {
        client_audio_stop(ctx, "Audio stopped", false);
        return;
    }
    if (frame->kind == MD_FEATURE_STATE) {
        const cJSON *clock = cJSON_GetObjectItemCaseSensitive(json, "video_clock");
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(json, "status");
        if (op->opened && cJSON_IsObject(clock)) {
            const cJSON *seq = cJSON_GetObjectItemCaseSensitive(clock, "sequence");
            const cJSON *stamp = cJSON_GetObjectItemCaseSensitive(clock, "capture_ns");
            uint32_t expected = ctx->feature_sequence + 1u;
            if (!cJSON_IsNumber(seq) || seq->valuedouble != expected || !cJSON_IsString(stamp))
                return;
            const char *digits = stamp->valuestring;
            size_t n = strlen(digits);
            if (!n || n > 19 || strspn(digits, "0123456789") != n) return;
            uint64_t ns = strtoull(digits, NULL, 10);
            if (!ns || ns >= MD_FEATURE_AUDIO_RESET) return;
            ctx->incoming_stamp = ns;
            ctx->incoming_sequence = expected;
        } else if (!op->opened && cJSON_IsString(status) && !strcmp(status->valuestring, "ready")) {
            op->opened = true;
            op->audio_credit_window =
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "audio_credit_window"));
            if (!client_audio_credit(ctx, op, 0)) client_audio_stop(ctx, "Audio flow failed", true);
        } else client_audio_stop(ctx, "Host stopped audio or audio is unavailable", false);
    } else if (frame->kind == MD_FEATURE_DATA) {
        uint64_t stamp = md_feature_capture_ns(frame);
        uint64_t now = md_monotonic_ns();
        unsigned revision = md_audio_playback_revision(ctx->audio);
        if (!md_audio_playback_push(ctx->audio, frame->position, stamp & ~MD_FEATURE_AUDIO_RESET,
                !!(stamp & MD_FEATURE_AUDIO_RESET), frame->body + MD_FEATURE_AUDIO_HEADER,
                frame->body_len - MD_FEATURE_AUDIO_HEADER, now) ||
            !client_audio_credit(ctx, op, frame->position + 1)) {
            client_audio_stop(ctx, "Audio packet failed", true);
            return;
        }
        if (revision != md_audio_playback_revision(ctx->audio)) reset_audio_video_clock(ctx);
        ctx->audio_deadline = now + UINT64_C(3000000000);
        ctx->audio_status = NULL;
    }
}
#endif

#ifdef MD_HAVE_VIEWER_TERMINAL
static bool client_terminal_send(void *user, const MdFeatureFrame *f, MdFeatureSendClass cls) {
    return client_queue_feature(user, f, cls);
}

static void client_terminal_release(ClientCtx *ctx, uint64_t id, bool cancel) {
    ClientWriter *w = &ctx->writer;
    if (w->stream && id) {
        if (cancel) {
            /* Preserve any queued START ahead of the reserved CANCEL. */
            const MdFeatureFrame f = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_CANCEL,
                .operation_id = id};
            if (!client_queue_feature(ctx, &f, MD_SEND_TERMINAL))
                md_stream_close_because(w->stream, "viewer could not queue terminal CANCEL (operation %llu)",
                                        (unsigned long long)id);
        }
        pthread_mutex_lock(&w->mu);
        if (!cancel) md_feature_queue_cancel(&w->feature, id);
        md_feature_queue_release(&w->feature, id);
        pthread_mutex_unlock(&w->mu);
    }
}

static void client_terminal_end(ClientCtx *ctx, uint64_t id, const char *status, bool cancel) {
    client_terminal_release(ctx, id, cancel);
    md_terminal_clear(&ctx->terminal, status);
}
#endif

static MdFeatureOperation *client_file_start(void *data, MdWireFeature feature, const cJSON *args) {
    ClientCtx *ctx = data;
    if (ctx->next_feature_id == UINT64_MAX) return NULL;
    char *json = cJSON_PrintUnformatted(args);
    if (!json) return NULL;
    MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_START, .operation_id = ++ctx->next_feature_id,
        .body = (const uint8_t *)json, .body_len = strlen(json)};
    MdFeatureOperation *op = NULL;
    bool ok = md_feature_admit(&ctx->feature_ops, &f, MD_FEATURE_VIEWER, ctx->bound_features,
                               ctx->granted_features, &op) == MD_FEATURE_DISPATCH &&
        client_queue_feature(ctx, &f, MD_SEND_PROGRESS);
    if (!ok && op) md_feature_retire(op);
    cJSON_free(json);
    return ok ? op : NULL;
}

static bool client_file_send(void *data, const MdFeatureFrame *f, MdFeatureSendClass cls) {
    return client_queue_feature(data, f, cls);
}

static void client_file_retire(void *data, uint64_t id, MdWireFeature feature, bool cancel) {
    ClientCtx *ctx = data;
    if (cancel) {
        /* Keep a queued START ahead of CANCEL, as for screenshots. */
        MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_CANCEL, .operation_id = id};
        client_queue_feature(ctx, &f, MD_SEND_TERMINAL);
    }
    pthread_mutex_lock(&ctx->writer.mu);
    if (!cancel) md_feature_queue_cancel(&ctx->writer.feature, id);
    md_feature_queue_release(&ctx->writer.feature, id);
    pthread_mutex_unlock(&ctx->writer.mu);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->feature_ops.active[i].id == id) { md_feature_retire(&ctx->feature_ops.active[i]); break; }
}

static MdFilePick *client_file_pick(void *data, const char *name) {
    return md_file_pick_save_async(client_picker_parent(data), "Save received file", name);
}
static MdFilePick *client_file_pick_open(void *data) {
    return md_file_pick_open_async(client_picker_parent(data), "Send file to host");
}
static bool client_file_open_source(void *data, const char *path, MdViewerFileSource *source,
                                    int64_t *size) {
    (void)data;
    return md_viewer_file_source_open(path, source, size);
}
static bool client_file_pick_poll(void *data, MdFilePick *pick, MdFileResult *result, char **path) {
    (void)data;
    return md_file_pick_poll(pick, result, path);
}
static void client_file_pick_destroy(void *data, MdFilePick *pick) {
    (void)data;
    md_file_pick_destroy(pick);
}
static bool client_file_cancelled(void *data) {
    ClientCtx *ctx = data;
    return !ctx->stream || client_save_cancelled(ctx->stream);
}
/* --send-file / --receive-file. Process lifetime, so it is freed exactly once. */
static MdViewerFileCli g_file_cli;

/* Report the scripted transfer once; the exit code follows the outcome. */
static void client_file_cli_end(ClientCtx *ctx, MdViewerFileOutcome outcome, const char *message) {
    if (ctx->file_cli_done) return;
    ctx->file_cli_done = true;
    ctx->file_cli_exit = md_viewer_file_exit_code(outcome);
    const MdViewerFileCli *cli = ctx->file_cli;
    bool upload = cli->direction == MD_WIRE_FILES_WRITE;
    if (outcome == MD_VIEWER_FILE_DONE)
        printf("client: %s: %s %s %s/%s\n", message, cli->local, upload ? "->" : "<-", cli->root, cli->path);
    else
        fprintf(stderr, "ERROR: file %s %s/%s: %s (exit %d)\n", upload ? "send to" : "receive from",
                cli->root, cli->path, message ? message : "did not finish", ctx->file_cli_exit);
}

/* Takes ownership of the SDL drop string, even on rejection. Drops and the
 * Send file… picker open the file the same way (md_viewer_file_source_open). */
static void client_file_drop(ClientCtx *ctx, char *path) {
    if (path && ctx->stream && !md_viewer_file_busy(&ctx->file) &&
        (ctx->granted_features & MD_FEATURE_FILES_WRITE)) {
        MdViewerFileSource source;
        int64_t size;
        md_viewer_file_source_open(path, &source, &size);
        md_viewer_file_drop(&ctx->file, source, size, path, ctx->granted_features);
    }
    SDL_free(path);
}

static void client_file_feature(ClientCtx *ctx, const MdFeatureFrame *frame,
                                MdFeatureOperation *op, const cJSON *json) {
    md_viewer_file_frame(&ctx->file, frame, op, json, md_monotonic_ns());
}

static const ClientFeatureHandler client_feature_handlers[MD_WIRE_FEATURE_END] = {
    [MD_WIRE_SCREENSHOT] = client_screenshot_feature,
    [MD_WIRE_FILES_READ] = client_file_feature,
    [MD_WIRE_FILES_WRITE] = client_file_feature,
#ifdef MD_HAVE_CLIENT_AUDIO
    [MD_WIRE_AUDIO_LIVE] = client_audio_feature,
#endif
};

static void client_handle_feature(ClientCtx *ctx, const MdPacketHeader *hdr, const uint8_t *payload) {
    MdFeatureFrame frame;
    MdFeatureOperation *op;
    cJSON *json;
    MdFeatureAdmission result = md_feature_receive(&ctx->feature_ops, payload, hdr->payload_len,
        MD_FEATURE_HOST, ctx->bound_features, ctx->granted_features, &frame, &op, &json);
    if (result == MD_FEATURE_CLOSE)
        md_stream_close_because(ctx->stream, "viewer rejected host %s %s frame (operation %llu): %s",
                                md_feature_wire_name(frame.feature), md_feature_kind_name(frame.kind),
                                (unsigned long long)frame.operation_id,
                                ctx->feature_ops.close_reason ? ctx->feature_ops.close_reason : "protocol violation");
    else if (result != MD_FEATURE_DROP && client_clipboard_files_receive(ctx->clipboard_files,
        ctx->clipboard, &frame, result, json, md_monotonic_ns())) { /* owned by clipboard adapter */ }
#ifdef MD_HAVE_VIEWER_TERMINAL
    else if (frame.feature == MD_WIRE_SHELL) {
        if (result == MD_FEATURE_CANCELLED || result == MD_FEATURE_FLOW_ERROR)
            client_terminal_end(ctx, frame.operation_id, "Terminal cancelled", result == MD_FEATURE_FLOW_ERROR);
        else if (result == MD_FEATURE_DISPATCH) {
            if (!md_terminal_receive(&ctx->terminal, &frame, json))
                client_terminal_end(ctx, frame.operation_id, "Invalid terminal response", true);
            else if (!ctx->terminal.op)
                client_terminal_release(ctx, frame.operation_id, false);
            else md_terminal_pump(&ctx->terminal);
        }
    }
#endif
    else if (result == MD_FEATURE_FLOW_ERROR &&
             (frame.feature == MD_WIRE_FILES_READ || frame.feature == MD_WIRE_FILES_WRITE))
        md_viewer_file_clear(&ctx->file, "File transfer flow-control failure", true);
    else if (result == MD_FEATURE_FLOW_ERROR && frame.feature == MD_WIRE_SCREENSHOT)
        client_screenshot_abort(ctx, "Screenshot transfer failed", true);
#ifdef MD_HAVE_CLIENT_AUDIO
    else if (result == MD_FEATURE_FLOW_ERROR && frame.feature == MD_WIRE_AUDIO_LIVE)
        client_audio_stop(ctx, "Audio flow failed", true);
#endif
    else if (result != MD_FEATURE_DROP) {
#ifdef MD_HAVE_CLIENT_AUDIO
        ctx->feature_sequence = hdr->sequence;
#endif
        ClientFeatureHandler handle = client_feature_handlers[frame.feature];
        if (result == MD_FEATURE_CANCELLED || result == MD_FEATURE_FLOW_ERROR ||
            (result == MD_FEATURE_DISPATCH && !handle)) {
            ClientWriter *w = &ctx->writer;
            pthread_mutex_lock(&w->mu);
            md_feature_queue_cancel(&w->feature, frame.operation_id);
            if (result == MD_FEATURE_FLOW_ERROR) {
                MdFeatureFrame cancel = {.feature = frame.feature, .kind = MD_FEATURE_CANCEL,
                    .operation_id = frame.operation_id};
                if (md_feature_queue_push(&w->feature, &cancel, MD_FEATURE_VIEWER, 0,
                                          MD_SEND_TERMINAL, md_monotonic_ns()))
                    pthread_cond_signal(&w->ready);
            }
            md_feature_queue_release(&w->feature, frame.operation_id);
            pthread_mutex_unlock(&w->mu);
            md_feature_retire(op);
        }
        if (handle && (result == MD_FEATURE_DISPATCH || result == MD_FEATURE_CANCELLED))
            handle(ctx, &frame, op, json);
    }
    cJSON_Delete(json);
}

/* Serialize and queue one input event to the host, tagged with the frame on
 * screen: the host interprets points against that frame, not one it
 * captured since (md-383x). Events are pumped before each video packet is
 * decoded, so queued input is mapped while its frame is still shown. */
static void send_input(ClientCtx *ctx, uint8_t kind, uint8_t button,
                       int16_t x, int16_t y, const char *text, uint16_t tlen) {
    if (!ctx->stream || !(ctx->granted_caps & MD_CAP_INPUT)) return;
    uint8_t buf[MD_INPUT_EVENT_MAX_LEN];
    const FrameTag *t = &ctx->shown;
    const bool fits = t->w <= UINT16_MAX && t->h <= UINT16_MAX;
    size_t n = md_input_event_pack(buf, sizeof(buf), kind, button, x, y,
                                   text, tlen, fits ? (uint16_t)t->w : 0,
                                   fits ? (uint16_t)t->h : 0, t->pkt_seq);
    if (n == 0) return;
    client_send_control(ctx, MD_PKT_INPUT, MD_CAP_INPUT, buf, n);
}

/* Map window-point coordinates to remote frame pixels. */
static bool map_to_remote(ClientCtx *ctx, int wx, int wy,
                          int16_t *rx, int16_t *ry) {
    const uint32_t fw = ctx->shown.w, fh = ctx->shown.h;
    if (!ctx->renderer || fw == 0 || fh == 0)
        return false;
    /* Use live point and drawable sizes, as presentation does. Input in
     * letterbox/pillarbox regions must not become a click at a remote edge. */
    SDL_Window *win = (SDL_Window *)md_renderer_get_sdl_window(ctx->renderer);
    int ww = 0, wh = 0;
    if (win)
        SDL_GetWindowSize(win, &ww, &wh);
    SDL_Renderer *renderer = (SDL_Renderer *)md_renderer_get_sdl_renderer(ctx->renderer);
    int ow = 0, oh = 0;
    if (!renderer || SDL_GetRendererOutputSize(renderer, &ow, &oh) != 0)
        return false;
    uint32_t mx = 0, my = 0;
    bool mapped = md_video_map(fw, fh, ww, wh, ow, oh, wx, wy, &mx, &my) &&
                  mx <= INT16_MAX && my <= INT16_MAX;
    if (md_log_level() == MD_LOG_DEBUG) {
        MdVideoRect fit = md_video_fit(fw, fh, ow, oh);
        MD_LOG_D("pointer viewer: event=(%d,%d) window=%dx%d drawable=%dx%d video=%dx%d at (%d,%d) "
                 "packet=%u frame=%ux%u mapped=%d point=(%u,%u)",
                 wx, wy, ww, wh, ow, oh, fit.w, fit.h, fit.x, fit.y,
                 ctx->shown.pkt_seq, fw, fh, mapped, mx, my);
    }
    if (!mapped) return false;
    *rx = (int16_t)mx;
    *ry = (int16_t)my;
    return true;
}

static void emit_viewer_input(void *user, uint8_t kind, uint8_t button,
                              int16_t x, int16_t y, const char *name) {
    send_input(user, kind, button, x, y, name, name ? (uint16_t)strlen(name) : 0);
}

static void release_viewer_input(ClientCtx *ctx, bool mouse, bool keys) {
    md_viewer_input_release(&ctx->viewer_input, mouse, keys, emit_viewer_input, ctx);
}

/* Overlay capture and local shortcuts must not swallow a remote up. */
static void overlay_event_forward(void *event, void *userdata) {
    ClientCtx *ctx = userdata;
    const SDL_Event *ev = event;
    ctx->overlay_dirty = true;
    if (ev->type == SDL_DROPFILE) { client_file_drop(ctx, ev->drop.file); return; }
    bool local = md_overlay_local_key(ctx->overlay, ev);
    unsigned mods = 0;
    if (ev->type == SDL_KEYUP || ev->type == SDL_KEYDOWN) {
        unsigned key = ev->key.keysym.scancode;
        if (key < SDL_NUM_SCANCODES) {
            if (ev->type == SDL_KEYUP || !ev->key.repeat) ctx->held_at_connect[key] = 0;
            else if (ctx->held_at_connect[key]) return;
        }
        if (local) {
#ifdef MD_HAVE_VIEWER_TERMINAL
            if (ev->type == SDL_KEYDOWN && !ev->key.repeat)
                ctx->terminal.focused = ctx->terminal.focus_pending = false;
#endif
            md_overlay_handle_sdl_event(ctx->overlay, event);
            if (ev->type == SDL_KEYDOWN && !ev->key.repeat)
                release_viewer_input(ctx, true, true);
            return;
        }
        unsigned m = ev->key.keysym.mod;
        if (ctx->held_at_connect[SDL_SCANCODE_LCTRL]) m &= ~KMOD_LCTRL;
        if (ctx->held_at_connect[SDL_SCANCODE_RCTRL]) m &= ~KMOD_RCTRL;
        if (ctx->held_at_connect[SDL_SCANCODE_LSHIFT]) m &= ~KMOD_LSHIFT;
        if (ctx->held_at_connect[SDL_SCANCODE_RSHIFT]) m &= ~KMOD_RSHIFT;
        if (ctx->held_at_connect[SDL_SCANCODE_LALT]) m &= ~KMOD_LALT;
        if (ctx->held_at_connect[SDL_SCANCODE_RALT]) m &= ~KMOD_RALT;
        if (ctx->held_at_connect[SDL_SCANCODE_LGUI]) m &= ~KMOD_LGUI;
        if (ctx->held_at_connect[SDL_SCANCODE_RGUI]) m &= ~KMOD_RGUI;
        mods = !!(m & KMOD_CTRL) | (!!(m & KMOD_SHIFT) << 1) |
               (!!(m & KMOD_ALT) << 2) | (!!(m & KMOD_GUI) << 3);
#ifdef MD_HAVE_VIEWER_TERMINAL
        if (ctx->terminal.focused && (m & KMOD_MODE)) mods &= ~(1 | 4);
#endif
    }
#ifdef MD_HAVE_VIEWER_TERMINAL
    if (ev->type == SDL_TEXTINPUT) {
        unsigned m = SDL_GetModState();
        mods = !!(m & KMOD_CTRL) | (!!(m & KMOD_ALT) << 2) | (!!(m & KMOD_GUI) << 3);
        if (m & KMOD_MODE) mods &= ~(1 | 4); /* AltGr is text composition */
    }
    if (ctx->stream && (ctx->granted_features & MD_FEATURE_SHELL)) {
        if (md_terminal_event(&ctx->terminal, ev, mods)) {
            if (ev->type == SDL_MOUSEBUTTONDOWN) {
                release_viewer_input(ctx, true, true);
                md_overlay_handle_sdl_event(ctx->overlay, event);
            } else if (ev->type == SDL_KEYUP) {
                /* ImGui may have seen the down before the pane took focus. */
                md_overlay_handle_sdl_event(ctx->overlay, event);
            }
            md_terminal_pump(&ctx->terminal);
            return;
        }
    }
#endif
    md_overlay_handle_sdl_event(ctx->overlay, event);
    if (!ctx->stream || !(ctx->granted_caps & MD_CAP_INPUT)) return;
    int16_t x = -1, y = -1;
    if (ev->type == SDL_MOUSEMOTION)
        map_to_remote(ctx, ev->motion.x, ev->motion.y, &x, &y);
    else if (ev->type == SDL_MOUSEBUTTONDOWN || ev->type == SDL_MOUSEBUTTONUP)
        map_to_remote(ctx, ev->button.x, ev->button.y, &x, &y);
    md_viewer_input_event(&ctx->viewer_input, ev, ctx->input_edges,
                          md_overlay_wants_mouse(ctx->overlay),
                          md_overlay_wants_keyboard(ctx->overlay), x, y,
                          mods, emit_viewer_input, ctx);
}

static json_t *read_quick_hosts(MdAccountBinding *owner, MdSignerCancel *cancel) {
    char *path = md_managed_store_default_directory();
    if (!path) return NULL;
    json_t *hosts = md_managed_store_quick_hosts_cancellable(owner, path, cancel);
    free(path);
    return hosts;
}

static void *load_quick_hosts(void *data) {
    ClientCtx *ctx = data;
    ctx->quick_result = read_quick_hosts(ctx->owner, ctx->quick_cancel);
    ctx->quick_done = true;
    return NULL;
}

/* Typed paths under Flatpak reach only the sandbox's files; the hint says so. */
static bool client_in_flatpak(void) {
#ifdef __linux__
    static int cached = -1;
    if (cached < 0) cached = getenv("FLATPAK_ID") || access("/.flatpak-info", F_OK) == 0;
    return cached;
#else
    return false;
#endif
}

/* Keep the device queue fed; cheap enough to run between packets. */
static void pump_client_audio(ClientCtx *ctx) {
#ifdef MD_HAVE_CLIENT_AUDIO
    if (ctx && ctx->audio) {
        uint64_t now = md_monotonic_ns();
        unsigned revision = md_audio_playback_revision(ctx->audio);
        if (!md_audio_playback_pump(ctx->audio, now) || now >= ctx->audio_deadline)
            client_audio_stop(ctx, "Audio output unavailable or timed out", true);
        else if (revision != md_audio_playback_revision(ctx->audio)) reset_audio_video_clock(ctx);
        present_held_video(ctx, now, md_audio_playback_clock(ctx->audio, now));
    }
#else
    (void)ctx;
#endif
}

static void render_client_overlay(ClientCtx *ctx, MdStream *stream) {
    pump_client_audio(ctx);
    if (!ctx || !ctx->overlay)
        return;

    bool new_video = false;
    if (ctx->ready_video) {
        uint32_t displayed = ctx->frames_displayed;
        upload_decoded(ctx, ctx->ready_video, ctx->ready_stamp);
        av_frame_free(&ctx->ready_video);
        new_video = displayed != ctx->frames_displayed;
    }
    /* UI actions/events and feature replies wake redraws immediately. Allow
     * slower refreshes for stats, timeouts, and asynchronous picker results. */
    uint64_t now_ns = md_monotonic_ns();
    if (stream && !new_video && !ctx->overlay_dirty &&
        now_ns - ctx->last_overlay_ns < UINT64_C(100000000)) return;
    ctx->last_overlay_ns = now_ns;
    ctx->overlay_dirty = false;

    MdStreamStats stream_stats = { 0 };
    if (stream)
        md_stream_get_stats(stream, &stream_stats);

    MdClientRateValues rates = { 0 };
    if (stream)
        rates = md_client_rates_update(&ctx->rates, md_stream_now_ms(),
                                       ctx->frames_decoded, stream_stats.bytes_recv);
    else
        ctx->rates = (MdClientRates){ 0 };
    double avg_decode_ms = ctx->frames_decoded > 0
        ? (double)ctx->total_decode_us / ctx->frames_decoded / 1000.0
        : 0.0;

    uint32_t available_features = ctx->granted_features & ~ctx->unavailable_features;
    MdOverlayStats overlay_stats = {
        .latency_ms   = (float)(avg_decode_ms + stream_stats.avg_rtt_ms),
        .encode_ms    = 0.0f,
        .decode_ms    = (float)avg_decode_ms,
        .rtt_ms       = (float)stream_stats.avg_rtt_ms,
        .quick_available = ctx->owner && !ctx->connecting && (ctx->paused || stream),
        .quick_loading = ctx->quick_loading,
        .quick_configured = ctx->quick_configured,
        .quick_hosts = ctx->quick_hosts,
        .current_pin = ctx->expected_host_pk,
        .phase = ctx->phase,
        .error = ctx->error,
        .granted_caps = ctx->granted_caps,
#ifdef MD_HAVE_CLIENT_AUDIO
        .audio_available = stream && (available_features & MD_FEATURE_AUDIO_LIVE),
        .audio_playing = ctx->audio != NULL,
        .audio_status = stream ? ctx->audio_status : NULL,
        .audio_volume = &ctx->audio_volume,
#endif
#ifdef MD_HAVE_VIEWER_TERMINAL
        .terminal = stream ? &ctx->terminal : NULL,
        .terminal_available = stream && (available_features & MD_FEATURE_SHELL),
#endif
        .file_read = stream && (available_features & MD_FEATURE_FILES_READ),
        .file_write = stream && (available_features & MD_FEATURE_FILES_WRITE),
        .file_busy = md_viewer_file_busy(&ctx->file) || client_clipboard_files_busy(ctx->clipboard_files),
        .file_source = ctx->file.source.read ? ctx->file.source_name : NULL,
        .file_chooser_unavailable = ctx->file.chooser_unavailable,
        .file_typed_hint = md_viewer_file_typed_hint(ctx->file.chooser_unavailable, client_in_flatpak()),
        .file_status = md_viewer_file_active(&ctx->file) ? ctx->file.status :
            client_clipboard_files_notice(ctx->clipboard_files) ? client_clipboard_files_notice(ctx->clipboard_files) : ctx->file.status, .file_done = ctx->file.progress, .file_size = ctx->file.size,
        .screenshot_available = stream && (available_features & MD_FEATURE_SCREENSHOT) && !ctx->screenshot_op,
        .screenshot_status = stream ? ctx->screenshot_status : NULL,
        .screenshot_png = stream && ctx->screenshot.complete ? ctx->screenshot.png : NULL,
        .screenshot_length = stream && ctx->screenshot.complete ? ctx->screenshot.length : 0,
        .paused = ctx->paused,
        .connected    = stream && md_stream_is_connected(stream),
        .reconnecting = ctx->recovery.retrying,
        .reconnect_delay_ms = ctx->reconnect_delay_ms,
        .status_message = stream && ctx->control_error[0] ? ctx->control_error : ctx->connection_status,
        .fps          = (int)rates.fps,
        .bitrate_mbps = (float)rates.mbps,
        .encoder_name = NULL,
        .outputs = stream ? &ctx->outputs : NULL,
        .quality_supported = stream && (ctx->granted_caps & MD_CAP_VIDEO) && ctx->quality_supported,
        .quality = stream ? ctx->effective_quality : (MdQuality){0},
    };

    /* One composite per displayed frame: draw the latest video texture,
     * then the overlay on top, then a single present. Drawing both into the
     * same back buffer is what stops the overlay leaving ghost trails. */
    md_renderer_begin_frame(ctx->renderer);
    md_overlay_new_frame(ctx->overlay);
    release_viewer_input(ctx, md_overlay_wants_mouse(ctx->overlay),
                              md_overlay_wants_keyboard(ctx->overlay));
#ifdef MD_HAVE_VIEWER_TERMINAL
    bool terminal_pending = ctx->terminal.focus_pending;
#endif
    md_overlay_render(ctx->overlay, &overlay_stats);
#ifdef MD_HAVE_VIEWER_TERMINAL
    if (terminal_pending && ctx->terminal.focused) SDL_StartTextInput();
#endif
    char output[32];
    if (stream && md_overlay_take_output(ctx->overlay,output) && (ctx->granted_caps & MD_CAP_MONITOR)) {
        cJSON *root=cJSON_CreateObject();
        cJSON_AddStringToObject(root,"type","monitor"); cJSON_AddStringToObject(root,"output",output);
        char *json=cJSON_PrintUnformatted(root); cJSON_Delete(root);
        if (json) {
            client_send_control(ctx, MD_PKT_SESSION_CONTROL, MD_CAP_MONITOR, json, strlen(json));
            free(json);
        }
    }
    MdQuality changed;
    if (stream && md_overlay_take_quality(ctx->overlay, &changed) && (ctx->granted_caps & MD_CAP_VIDEO)) {
        char *json = md_quality_control(&changed);
        if (json) {
            if (client_send_control(ctx, MD_PKT_SESSION_CONTROL, MD_CAP_VIDEO, json, strlen(json)))
                ctx->requested_quality = changed;
            free(json);
        }
    }
    uint64_t present_start = MD_PERF_START();
    md_renderer_end_frame(ctx->renderer);
    if (present_start && ctx->uploaded.w && ctx->perf_presented != ctx->frames_displayed) {
        uint64_t now = md_monotonic_ns();
        MD_PERF_SINCE(present, present_start, now);
        MD_PERF_SINCE(frame_interval, ctx->perf_previous, now);
        if (ctx->perf_first) MD_PERF_MARK(first_present);
        MD_PERF_SINCE(first_frame, ctx->perf_first, now);
        MD_PERF_SINCE(reconnect_first_frame, ctx->perf_reconnect, now);
        if (ctx->perf_stamp) {
            uint64_t capture_now = md_capture_clock_ns();
            MD_PERF_SINCE(capture_to_present, ctx->perf_stamp, capture_now);
        }
        ctx->perf_first = ctx->perf_reconnect = 0;
        ctx->perf_previous = now;
        ctx->perf_presented = ctx->frames_displayed;
    }
    ctx->shown = ctx->uploaded;
}

static void reset_client_video(ClientCtx *ctx) {
    av_frame_free(&ctx->ready_video);
    ctx->video_decoder = NULL;
    ctx->overlay_dirty = true;
    ctx->viewer_input = (MdViewerInput){0};
    ctx->control_error[0]=0;
    md_clipboard_destroy(ctx->clipboard); ctx->clipboard=NULL;
    ctx->stream = NULL;
    ctx->uploaded = ctx->shown = (FrameTag){0};
    ctx->frame_w = ctx->frame_h = 0;
    ctx->rates = (MdClientRates){0};
    free(ctx->ui_tree_json);
    ctx->ui_tree_json = NULL;
    ctx->ui_tree_len = 0;
    md_renderer_reset_frame(ctx->renderer);
}

static void close_quick_hosts(ClientCtx *ctx) {
    md_signer_cancel(ctx->quick_cancel);
    md_managed_store_discard_plaintext(ctx->quick_hosts);
    ctx->quick_hosts = NULL;
}

static bool client_select_host(ClientCtx *ctx, const char pin[65]) {
    if (!g_running || !ctx->quick_configured || ctx->connecting || ctx->quick_loading || !ctx->quick_hosts)
        return false;
    memcpy(ctx->quick_target, pin, sizeof(ctx->quick_target));
    ctx->switch_requested = true;
    ctx->paused = true; /* stop any old-host reconnect countdown */
    release_viewer_input(ctx, true, true);
    ctx->stream = NULL;
    return true;
}

static void pump_client_ui(ClientCtx *ctx, MdStream *stream) {
    if (ctx->quick_loading && ctx->quick_done) {
        pthread_join(ctx->quick_thread, NULL);
        ctx->quick_loading = false;
        if (!md_signer_cancelled(ctx->quick_cancel)) ctx->quick_hosts = ctx->quick_result;
        else md_managed_store_discard_plaintext(ctx->quick_result);
        ctx->quick_result = NULL;
        md_signer_cancel_free(ctx->quick_cancel);
        ctx->quick_cancel = NULL;
    }
    if (ctx->renderer && md_renderer_poll_events(ctx->renderer) < 0) g_running = 0;
    render_client_overlay(ctx, stream);
    MdOverlayAction action = md_overlay_take_action(ctx->overlay);
    if (ctx->screenshot_op && md_monotonic_ns() >= ctx->screenshot_deadline)
        client_screenshot_abort(ctx, "Screenshot timed out", true);
#ifdef MD_HAVE_CLIENT_AUDIO
    if (action == MD_OVERLAY_AUDIO && stream) {
        if (ctx->audio) client_audio_stop(ctx, NULL, true);
        else client_audio_start(ctx);
    }
    md_audio_playback_volume(ctx->audio, ctx->audio_volume);
#endif
#ifdef MD_HAVE_VIEWER_TERMINAL
    if (action == MD_OVERLAY_TERMINAL_OPEN && stream &&
        !(ctx->unavailable_features & MD_FEATURE_SHELL) && ctx->next_feature_id != UINT64_MAX)
        md_terminal_start(&ctx->terminal, &ctx->feature_ops, ++ctx->next_feature_id,
            ctx->bound_features, ctx->granted_features, client_terminal_send, ctx);
    if (ctx->terminal.op && (!ctx->terminal.visible || action == MD_OVERLAY_TERMINAL_STOP)) {
        uint64_t id = ctx->terminal.op->id;
        if (!md_terminal_stop(&ctx->terminal)) client_terminal_end(ctx, id, "Terminal stopped", true);
    }
    if (!ctx->terminal.visible && !ctx->terminal.op) md_terminal_clear(&ctx->terminal, NULL);
    md_terminal_pump(&ctx->terminal);
#endif
    if ((action == MD_OVERLAY_FILE_SEND || action == MD_OVERLAY_FILE_RECEIVE) && stream) {
        char root[33], path[1025];
        md_overlay_file_target(ctx->overlay, root, path);
        if (action == MD_OVERLAY_FILE_SEND)
            md_viewer_file_send(&ctx->file, root, path, ctx->granted_features, md_monotonic_ns());
        else md_viewer_file_receive(&ctx->file, root, path, ctx->granted_features);
    }
    if (action == MD_OVERLAY_FILE_CHOOSE && stream)
        md_viewer_file_choose(&ctx->file, ctx->granted_features);
    if ((action == MD_OVERLAY_FILE_SEND_LOCAL || action == MD_OVERLAY_FILE_RECEIVE_LOCAL) && stream) {
        char root[33], path[1025], local[1025], save_to[1025];
        md_overlay_file_target(ctx->overlay, root, path);
        md_overlay_file_local(ctx->overlay, local, save_to);
        if (action == MD_OVERLAY_FILE_SEND_LOCAL)
            md_viewer_file_send_local(&ctx->file, local, md_viewer_file_home(), root, path,
                                      ctx->granted_features, md_monotonic_ns());
        else
            md_viewer_file_receive_local(&ctx->file, root, path, save_to, md_viewer_file_home(),
                                         ctx->granted_features, md_monotonic_ns());
    }
    if (action == MD_OVERLAY_FILE_CANCEL) {
        if (md_viewer_file_active(&ctx->file))
            md_viewer_file_clear(&ctx->file, "File transfer cancelled", true);
        else client_clipboard_files_cancel(ctx->clipboard_files);
    }
    md_viewer_file_pump(&ctx->file, stream && !client_save_cancelled(stream), md_monotonic_ns());
    if (action == MD_OVERLAY_SCREENSHOT && stream) client_request_screenshot(ctx);
    if (action == MD_OVERLAY_SAVE_SCREENSHOT && stream) client_save_screenshot(ctx, stream);
    if (action == MD_OVERLAY_QUIT) g_running = 0;
    if (action == MD_OVERLAY_DISCONNECT || !g_running) {
#ifdef MD_HAVE_CLIENT_AUDIO
        client_audio_stop(ctx, NULL, true);
#endif
        ctx->paused = true;
        ctx->error = MD_CLIENT_ERROR_NONE;
        ctx->connection_status = "Disconnected by you";
        cancel_client_connect(ctx);
        close_quick_hosts(ctx);
        release_viewer_input(ctx, true, true);
        ctx->stream = NULL; /* no input after explicit disconnect */
    } else if (action == MD_OVERLAY_RETRY && !ctx->connecting) {
        ctx->recovery.end_reason = MD_CLIENT_END_NONE;
        ctx->paused = false;
    } else if (action == MD_OVERLAY_LOAD_HOSTS && !ctx->quick_loading) {
        close_quick_hosts(ctx);
        ctx->quick_cancel = md_signer_cancel_new();
        ctx->quick_done = false;
        ctx->quick_loading = ctx->quick_cancel && pthread_create(&ctx->quick_thread, NULL, load_quick_hosts, ctx) == 0;
        if (!ctx->quick_loading) {
            md_signer_cancel_free(ctx->quick_cancel);
            ctx->quick_cancel = NULL;
        }
    } else if (action == MD_OVERLAY_CLOSE_HOSTS) {
        close_quick_hosts(ctx);
    } else if (action == MD_OVERLAY_SWITCH_HOST) {
        char pin[65];
        md_overlay_take_host(ctx->overlay, pin);
        client_select_host(ctx, pin);
        close_quick_hosts(ctx);
    }
    client_poll_screenshot_save(ctx, ctx->stream == stream ? stream : NULL);
}

static bool switched_peer_cancelled(void *data) { return !client_owner_current(data); }

static MdResolveResult resolve_client_peer(const char *address, const char *pin,
                                            MdIdentity *identity, char **npub, ClientCtx *switching) {
    MdResolveResult result = md_identity_resolve_cancellable(address, pin, identity,
        switching ? switched_peer_cancelled : NULL, switching);
    if (result == MD_RESOLVE_OK && !(*npub = md_identity_npub(identity)))
        result = MD_RESOLVE_INVALID;
    return result;
}

static MdNostr *open_client_bridge(ClientCtx *ctx, const MdNostrConfig *cfg, bool handoff) {
    MdNostrCallbacks cbs = {
        .on_dm = on_session_dm,
        .on_dm_relay_unavailable = on_dm_relay_unavailable,
        .on_client_inbox_change = on_client_inbox_change,
        .on_client_request_result = on_client_request_result,
        .dm_userdata = ctx,
    };
#if defined(__linux__) || defined(__APPLE__)
    if (handoff) {
        cbs.on_dm_relay_closed = report_relay_closed;
        cbs.on_publish_result = report_relay_publish;
    }
#else
    (void)handoff;
#endif
    strcpy(ctx->expected_host_pk, cfg->session_peer->pubkey);
    return md_nostr_create(cfg, &cbs);
}

typedef struct {
    MdNostr **bridge;
    MdNostrConfig config;
    MdIdentity *identity;
    char **npub;
    uint16_t port;
} ClientPeerSwitch;

static MdNostr *prepare_switched_peer(ClientCtx *ctx, ClientPeerSwitch *peer) {
    ctx->phase = MD_CLIENT_RESOLVE;
    md_nostr_destroy(*peer->bridge);
    *peer->bridge = NULL;
    launch_end_handoff(MD_CLIENT_END_NONE);
    md_identity_clear(peer->identity);
    free(*peer->npub);
    *peer->npub = NULL;
    ctx->expected_host_pk[0] = 0;

    json_t *hosts = read_quick_hosts(ctx->owner, ctx->switch_cancel), *row = NULL, *candidate;
    size_t i;
    json_array_foreach(hosts, i, candidate) {
        if (!strcmp(ctx->quick_target, json_string_value(json_object_get(candidate, "pubkey")))) {
            row = candidate;
            break;
        }
    }
    if (!row || !client_owner_current(ctx)) {
        if (client_owner_current(ctx)) {
            ctx->error = MD_CLIENT_ERROR_RESOLVE;
            ctx->connection_status = hosts ? "Host no longer available in Quick connect" : "Saved hosts unavailable";
        }
        md_managed_store_discard_plaintext(hosts);
        return NULL;
    }

    const char *alias = json_string_value(json_object_get(row, "nip05"));
    char *profile = NULL;
    if (!alias || !*alias) {
        char *hints[MD_RELAY_TARGET_MAX];
        size_t count = 0;
        json_t *hint;
        json_array_foreach(json_object_get(row, "relay_hints"), i, hint) {
            const char *url = json_string_value(hint);
            if (url && strlen(url) <= 255 && count < MD_RELAY_TARGET_MAX) hints[count++] = (char *)url;
        }
        if (count) {
            NostrProfilePointer ptr = {.public_key = ctx->quick_target, .relays = hints, .relays_count = count};
            nostr_nip19_encode_nprofile(&ptr, &profile);
        }
    }
    /* Never fall back from a saved alias to its raw key on a lookup error
     * or pin mismatch. Only the manager can review and change a pin. */
    const char *address = alias && *alias ? alias : profile ? profile : ctx->quick_target;
    MdResolveResult result = resolve_client_peer(address, ctx->quick_target, peer->identity, peer->npub, ctx);
    if (profile) OPENSSL_cleanse(profile, strlen(profile));
    free(profile);
    /* Like a fresh managed video launch, video is required; input and
     * accessibility are opt-in for this saved host. */
    uint8_t caps = MD_CAP_VIDEO;
    json_t *cap;
    json_array_foreach(json_object_get(row, "requested_caps"), i, cap) {
        const char *name = json_string_value(cap);
        if (name && !strcmp(name, "input")) caps |= MD_CAP_INPUT;
        if (name && !strcmp(name, "agent")) caps |= MD_CAP_AGENT;
    }
    json_int_t port = json_integer_value(json_object_get(row, "port"));
    peer->port = port > 0 && port <= UINT16_MAX ? (uint16_t)port : MD_STREAM_PORT;
    md_managed_store_discard_plaintext(hosts);
    if (!client_owner_current(ctx)) return NULL;
    if (result != MD_RESOLVE_OK) {
        ctx->error = MD_CLIENT_ERROR_RESOLVE;
        ctx->connection_status = md_resolve_error(result);
        return NULL;
    }

    ctx->managed_caps = caps;
    ctx->phase = MD_CLIENT_RELAY;
    *peer->bridge = open_client_bridge(ctx, &peer->config, false);
    if (!*peer->bridge) {
        ctx->error = MD_CLIENT_ERROR_RELAY;
        ctx->connection_status = "Could not open signaling for the saved host";
    }
    return *peer->bridge;
}

typedef struct {
    const char *host, *npub, *control, *pubkey;
    uint16_t port;
    uint32_t timeout;
    MdNostr *nostr;
    ClientCtx *ctx;
    MdSession *session;
    MdStream *result;
    GoChannel *done;
    ClientPeerSwitch *replacement;
} ClientConnect;

static void *connect_worker(void *data) {
    ClientConnect *job = data;
    if (job->replacement) {
        ClientPeerSwitch *peer = job->replacement;
        job->nostr = prepare_switched_peer(job->ctx, peer);
        if (!job->nostr || !client_owner_current(job->ctx)) {
            go_channel_close(job->done);
            return NULL;
        }
        job->npub = *peer->npub;
        job->pubkey = peer->identity->pubkey;
        job->port = peer->port;
    }
    ClientCtx *ctx = job->ctx;
    bool initial = !ctx->recovery.retrying;
    bool retried_initial_busy = false;
    do {
        job->result = connect_client_stream(job->host, job->npub, job->control,
            job->port, job->timeout, job->nostr, job->pubkey, ctx, job->session);
        /* A failed attempt may be held by the host even without an EVENT OK.
         * Withdraw its exact ID and local admission before starting another. */
        char abandoned[MD_SESSION_REQUEST_ID_LEN + 1] = {0};
        pthread_mutex_lock(&g_negotiation_mu);
        int outcome = ctx->session_accepted;
        if (!job->result) {
            if (outcome != CLIENT_NEGOTIATION_BUSY && outcome != CLIENT_NEGOTIATION_REFUSED &&
                outcome != CLIENT_NEGOTIATION_LEGACY_REFUSED)
                strcpy(abandoned, ctx->pending_req.request_id);
            reset_session_accept_state(ctx);
        } else {
            memset(&ctx->pending_req, 0, sizeof(ctx->pending_req));
        }
        pthread_mutex_unlock(&g_negotiation_mu);
        if (abandoned[0] && (!ctx->owner || md_account_binding_is_current(ctx->owner)) &&
            md_nostr_send_client_cancel_until(job->nostr, job->pubkey, abandoned,
                ((uint64_t)md_now_ms() + MD_CLIENT_DIAL_MS) * 1000000ULL))
            fprintf(stderr, "client: could not confirm session cancellation\n");
        if (job->result || !initial || ctx->recovery.end_reason || !client_owner_current(ctx) ||
            retried_initial_busy || outcome != CLIENT_NEGOTIATION_BUSY) break;
        retried_initial_busy = true;
        ctx->recovery.retrying = true;
        ctx->phase = MD_CLIENT_BACKOFF;
        ctx->reconnect_delay_ms = next_retry(ctx);
        if (wait_client_backoff(ctx, ctx->reconnect_delay_ms)) break;
    } while (true);
    if (initial || ctx->recovery.end_reason || !client_owner_current(ctx)) ctx->recovery.retrying = false;
    if (!job->result && client_owner_current(job->ctx)) {
        switch (job->ctx->phase) {
        case MD_CLIENT_FIPS: job->ctx->error = MD_CLIENT_ERROR_FIPS; break;
        case MD_CLIENT_NEGOTIATING: job->ctx->error = MD_CLIENT_ERROR_ADMISSION; break;
        case MD_CLIENT_BINDING: job->ctx->error = MD_CLIENT_ERROR_BINDING; break;
        default: job->ctx->error = MD_CLIENT_ERROR_TRANSPORT; break;
        }
    }
    go_channel_close(job->done);
    return NULL;
}

static MdStream *connect_with_ui(const char *host, const char *npub,
                                 const char *control, uint16_t port, uint32_t timeout,
                                 MdNostr *nostr, const char *pubkey,
                                 ClientCtx *ctx, MdSession *session, ClientPeerSwitch *replacement) {
    ctx->cancel_connect = false;
    ctx->reconnect_delay_ms = 0;
    ctx->cancel_ch = go_channel_create(1);
    ctx->switch_cancel = replacement ? md_signer_cancel_new() : NULL;
    ClientConnect job = {host, npub, control, pubkey, port, timeout,
                         nostr, ctx, session, NULL, go_channel_create(1), replacement};
    pthread_t thread;
    if (!ctx->cancel_ch || !job.done || (replacement && !ctx->switch_cancel) ||
        pthread_create(&thread, NULL, connect_worker, &job) != 0) {
        if (job.done) go_channel_unref(job.done);
        if (ctx->cancel_ch) go_channel_unref(ctx->cancel_ch);
        ctx->cancel_ch = NULL;
        md_signer_cancel_free(ctx->switch_cancel);
        ctx->switch_cancel = NULL;
        return NULL;
    }
    ctx->connecting = true;
    void *value;
    GoSelectCase done = {.op = GO_SELECT_RECEIVE, .chan = job.done, .recv_buf = &value};
    /* 16ms is the overlay animation cadence, not a relay completion timer.
     * Cancellation closes a channel; all worker ownership drains via join. */
    while (go_select_timeout(&done, 1, 16).selected_case < 0) pump_client_ui(ctx, NULL);
    pthread_join(thread, NULL);
    md_signer_cancel_free(ctx->switch_cancel);
    ctx->switch_cancel = NULL;
    /* Drain queued input and ignore repeats/modifiers held across the
     * connection boundary until a fresh press in the new session. */
    if (ctx->renderer) {
        if (md_renderer_poll_events(ctx->renderer) < 0) g_running = 0;
        memcpy(ctx->held_at_connect, SDL_GetKeyboardState(NULL), sizeof(ctx->held_at_connect));
    }
    ctx->connecting = false;
    go_channel_unref(job.done);
    go_channel_unref(ctx->cancel_ch);
    ctx->cancel_ch = NULL;
    if (ctx->cancel_connect || !g_running) {
        md_stream_destroy(job.result);
        job.result = NULL;
    }
    return job.result;
}

static int sleep_with_reconnect_ui(ClientCtx *ctx, uint32_t delay_ms,
                                   bool *deliberate_exit) {
    int64_t deadline = now_us() + (int64_t)delay_ms * 1000;
    ctx->phase = MD_CLIENT_BACKOFF;
    while (g_running && !ctx->paused) {
        int64_t left = (deadline - now_us()) / 1000;
        if (left <= 0) return 0;
        if (!ctx->recovery_wake_used && atomic_load(&ctx->inbox_recoveries) != ctx->seen_recoveries) {
            ctx->recovery_wake_used = true;
            return 0;
        }
        ctx->reconnect_delay_ms = (uint32_t)left;
        pump_client_ui(ctx, NULL);
        if (!g_running || ctx->paused) break;
        wait_client_backoff(ctx, (uint32_t)(left < 16 ? left : 16));
    }
    *deliberate_exit = !g_running;
    return -1;
}

/* ── Main ────────────────────────────────────────────────────── */

static bool address_prefix(const char *s, const char *prefix) {
    for (; *prefix; ++prefix, ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != *prefix) return false;
    }
    return true;
}

static int client_run(int argc, char **argv, MdIdentity *identity, MdRelayPlan *bootstrap,
                      char **canonical_npub, const MdManagedLaunch *launch) {
    uint64_t perf_start = MD_PERF_START();
    /* Do this before argument errors can echo a positional value, including
     * a route supplied alongside a separate --npub identity. */
    for (int i = 1; i < argc; ++i) {
        const char *s = argv[i];
        if (address_prefix(s, "nostr:")) s += 6;
        if (address_prefix(s, "nsec1") || address_prefix(s, "ncryptsec1")) {
            fprintf(stderr, "ERROR: secret keys are not valid host addresses or identities\n");
            return 1;
        }
    }
    /* Progress lines must reach a pipe (container log, supervisor) when
     * printed, not when a block buffer fills or the process exits. */
#ifdef _WIN32
    /* UCRT treats _IOLBF as full buffering, including redirected output. */
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 0);
#endif
    if (start_signal_wake() != 0) return 1;
    atexit(stop_signal_wake);
#if defined(__linux__) || defined(__APPLE__)
    if (launch) {
        if (pthread_create(&launch_thread, NULL, watch_launch, NULL) != 0) return 1;
        launch_thread_started = true;
        launch_status(MD_LAUNCH_RESOLVE);
    }
#endif
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);  /* host going away mid-send is EPIPE, not fatal */
#else
    SDL_SetMainReady();
#endif

    /* Default options */
    const char *host = NULL;
    const char *npub = NULL, *pin = NULL;
    bool explicit_host = false, managed = false;
    const char *bunker_uri = NULL;
    const char *socket_path = NULL;
    const char *fips_control_socket = NULL;
    const char *fips_mode = "daemon", *fips_config = NULL;
    const char *fips_stun[MD_FIPS_EMBED_STUN_MAX];
    size_t fips_stun_count = 0;
    bool use_dbus_signer = false;
    bool auto_signer = false;
    bool use_socket_signer = false;
    uint16_t port = MD_STREAM_PORT;
    bool quality_cli = false, save_quality = false;
    bool do_display = true;
    const char *send_file = NULL, *send_to = NULL, *receive_file = NULL, *save_as = NULL;
    uint8_t clipboard_requested=0;
    uint32_t requested_features=0;
    bool monitor_control=false;
    char requested_output[32]={0};
    MdQuality requested_quality = {0};
    uint32_t timeout_ms = 5000;
    const char *relay_urls[16];
    int relay_count = 0;

    /* Parse args */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-size") == 0 && i + 1 < argc) {
            quality_cli = true;
            char tail;
            if (sscanf(argv[++i], "%ux%u%c", &requested_quality.max_width,
                       &requested_quality.max_height, &tail) != 2 ||
                !md_quality_valid(&requested_quality)) {
                fprintf(stderr, "ERROR: --max-size requires WxH, each 0 or 2..16384\n"); return 1;
            }
        }
        else if ((strcmp(argv[i], "--bitrate") == 0 || strcmp(argv[i], "--fps") == 0) && i + 1 < argc) {
            quality_cli = true;
            bool is_fps = strcmp(argv[i], "--fps") == 0;
            const char *value = argv[++i]; char *end;
            unsigned long n = strtoul(value, &end, 10);
            if (!value[0] || *end || value[0] == '-' || n > UINT32_MAX) return 1;
            if (is_fps) requested_quality.fps = (uint32_t)n;
            else requested_quality.bitrate = (uint32_t)n;
            if (!md_quality_valid(&requested_quality)) {
                fprintf(stderr, "ERROR: bitrate must be 0 or 100000..100000000; fps 0..240\n"); return 1;
            }
        }
        else if (strcmp(argv[i],"--output")==0 && i+1<argc) {
            const char *id=argv[++i];
            if (strlen(id)>=sizeof(requested_output) || !md_capture_output_id_valid(id)) {
                fprintf(stderr,"ERROR: --output requires a stable id:N selector (Windows also all)\n"); return 1;
            }
            strcpy(requested_output,id); monitor_control=true;
        }
        else if (!strcmp(argv[i], "--feature")) {
            uint32_t bit;
            const char *token = ++i < argc ? argv[i] : NULL;
            if (md_features_from_strings(&token, 1, &bit) || (requested_features & bit)) {
                fprintf(stderr, "ERROR: --feature requires a unique canonical feature token\n");
                return 1;
            }
            requested_features |= bit;
        }
        else if (!strcmp(argv[i],"--clipboard") && i+1<argc) {
            int d=md_clipboard_directions_parse(argv[++i]);
            if (d<0) { fprintf(stderr,"ERROR: --clipboard requires off|send|receive|both\n"); return 1; }
            if (d && !md_clipboard_backend()) { fprintf(stderr,"ERROR: %s\n",md_clipboard_unavailable_reason()); return 1; }
            clipboard_requested=(uint8_t)d;
        }
        else if (!strcmp(argv[i],"--monitor-control")) monitor_control=true;
        else if (strcmp(argv[i], "--save-quality") == 0) save_quality = true;
        else if (strcmp(argv[i], "--no-display") == 0)
            do_display = false;
        else if (!strcmp(argv[i], "--send-file") && i + 1 < argc && !send_file) send_file = argv[++i];
        else if (!strcmp(argv[i], "--to") && i + 1 < argc && !send_to) send_to = argv[++i];
        else if (!strcmp(argv[i], "--receive-file") && i + 1 < argc && !receive_file)
            receive_file = argv[++i];
        else if (!strcmp(argv[i], "--save-as") && i + 1 < argc && !save_as) save_as = argv[++i];
        else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc)
            timeout_ms = (uint32_t)atoi(argv[++i]);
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
        else if (strcmp(argv[i], "--host") == 0) {
            if (host || i + 1 >= argc || argv[i + 1][0] == '-' || !argv[i + 1][0]) {
                fprintf(stderr, "ERROR: --host requires one address (port via --port)\n");
                return 1;
            }
            host = argv[++i];
            explicit_host = true;
        }
        else if (!strcmp(argv[i], "--pin") && i + 1 < argc)
            pin = argv[++i];
        else if (!strcmp(argv[i], "--managed"))
            managed = true;
        else if (strcmp(argv[i], "--npub") == 0 && i + 1 < argc)
            npub = argv[++i];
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
            if (relay_count >= MD_RELAY_TARGET_MAX) {
                fprintf(stderr, "ERROR: too many bootstrap relays\n");
                return 1;
            }
            relay_urls[relay_count++] = argv[++i];
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        else if (argv[i][0] != '-' && !host)
            host = argv[i];
        else {
            fprintf(stderr, "ERROR: unknown or incomplete option: %s\n", argv[i]);
            return 1;
        }
    }
    char file_error[1024];
    if (!md_viewer_file_cli_parse(&g_file_cli, send_file, send_to, receive_file, save_as,
                                  file_error, sizeof(file_error))) {
        fprintf(stderr, "ERROR: %s\n", file_error);
        return 1;
    }
    if (g_file_cli.direction) {
        /* Refuse before connecting: an unreadable upload, or a destination
         * that exists and would never be replaced. */
        MdViewerFileOutcome early = md_viewer_file_cli_check(&g_file_cli, file_error, sizeof(file_error));
        if (early != MD_VIEWER_FILE_NONE) {
            fprintf(stderr, "ERROR: %s\n", file_error);
            return md_viewer_file_exit_code(early);
        }
        requested_features |= md_feature_grant(g_file_cli.direction);
        do_display = false;
    }

    if (launch) {
        managed = true;
        npub = launch->address;
        pin = launch->pin;
        host = *launch->route ? launch->route : NULL;
        port = launch->port;
        for (size_t i = 0; i < launch->relay_count; ++i) relay_urls[relay_count++] = launch->relays[i];
        /* The manager's FIPS preferences stand in for the command line's. */
        if (*launch->fips_mode) fips_mode = launch->fips_mode;
        if (*launch->fips_config) fips_config = launch->fips_config;
        for (size_t i = 0; i < launch->fips_stun_count; ++i) fips_stun[fips_stun_count++] = launch->fips_stun[i];
    }
    if (!npub && host && !explicit_host &&
        (strchr(host, '@') || strlen(host) == 64 || !strncmp(host, "nostr:", 6) ||
         !strncmp(host, "npub1", 5) || !strncmp(host, "nprofile1", 9))) {
        npub = host;
        host = NULL;
    }
    if (!npub) {
        fprintf(stderr, "ERROR: --npub host identity required, including for direct TCP (--host ADDRESS)\n\n");
        usage(argv[0]);
        return 1;
    }

    if (managed && !relay_count) {
        fprintf(stderr, "ERROR: no relays configured; select bootstrap relays before connecting\n");
        return 1;
    }
    bool explicit_signer = bunker_uri || use_dbus_signer || use_socket_signer || auto_signer;
    if (managed && (explicit_signer || (host && !launch))) {
        fprintf(stderr, "ERROR: managed connections require the bound client role and FIPS routing\n");
        return 1;
    }
    bool configured_relays = relay_count > 0;
    if (!relay_count) relay_urls[relay_count++] = MD_DEFAULT_RELAY; /* CLI only */
    for (int i = 0; i < relay_count; ++i) {
        if (!md_relay_plan_add(bootstrap, relay_urls[i], MD_RELAY_CONFIGURED)) {
            fprintf(stderr, "ERROR: invalid bootstrap relay URL\n");
            return 1;
        }
    }
    for (size_t i = 0; i < bootstrap->count; ++i)
        if (!strncmp(bootstrap->target[i].url, "ws://", 5))
            fprintf(stderr, "WARNING: configured relay uses unencrypted WebSocket: %s\n", bootstrap->target[i].url);
    MdResolveResult resolution = resolve_client_peer(npub, pin, identity, canonical_npub, NULL);
    if (resolution != MD_RESOLVE_OK) {
        fprintf(stderr, "ERROR: resolve: %s\n", md_resolve_error(resolution));
        return 1;
    }
    npub = *canonical_npub;

    /* auto: an answering fipsd is the user's choice of transport and wins;
     * otherwise the embedded node, if it was given a way to be found. The
     * rest of start-up then runs exactly as for the mode chosen. */
    if (!strcmp(fips_mode, "auto")) {
        char why[512];
        bool embed = false;
        if (host) {
            snprintf(why, sizeof(why), "--host asks for direct TCP");
        } else if (!fips_config && !fips_stun_count) {
            snprintf(why, sizeof(why), "no --fips-stun or --fips-config for an embedded node");
        } else if (fips_config && fips_stun_count) {
            fips_mode = "both"; /* refused below with the usage line */
        } else {
            embed = md_fips_embed_auto(fips_control_socket, 2000, why, sizeof(why));
        }
        if (strcmp(fips_mode, "both")) {
            printf("client: FIPS mode auto: %s (%s)\n", embed ? "embedded node" : "daemon", why);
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
        (fips_embedded && (host || fips_control_socket || !fips_config == !fips_stun_count))) {
        fprintf(stderr, "ERROR: --fips-mode is daemon, embedded or auto; embedded needs --fips-stun URL or "
                        "--fips-config FILE (not both) and excludes --host and --fips-control\n");
        return 1;
    }
    if (fips_embedded && !md_fips_embed_supported()) {
        fprintf(stderr, "ERROR: this build has no embedded FIPS node; use --fips-mode daemon or --host\n");
        return 1;
    }

    printf("metadesk-client v0.1.0\n");
    if (!host) {
        printf("  fips:      %.*s...%s\n", 12, npub, fips_embedded ? " (embedded node)" : "");
    } else {
        printf("  host:      %s:%u\n", host, port);
    }
    printf("  display:   %s\n", do_display ? "SDL2" : "disabled");
    printf("  timeout:   %u ms\n", timeout_ms);
    printf("\n");

    /* GUI mode needs a display a person can see. Check before any signer or
     * session work so a missing display fails fast, never as decode-only. */
    if (do_display && md_renderer_open_display() < 0) {
        fprintf(stderr, "ERROR: no usable display for the GUI client; "
                        "grant a display or use --no-display for decode-only\n");
        return 1;
    }

    /* ── Signer initialization ─────────────────────────────── */
    if (!g_running) return 1;
    launch_status(MD_LAUNCH_SIGNER);
    MdSigner *signer = NULL;
    MdAccountStartup account = {0};
    if (!explicit_signer) {
        int rc = md_account_startup_open_pinned(MD_ACCOUNT_CLIENT, launch ? launch->signer : NULL, &account);
        if (rc) {
            const char *detail = account.detail.text;
            fprintf(stderr, "ERROR: client account restore: %s%s%s\n", md_accounts_error_string(rc),
                    *detail ? "; " : "", detail);
            launch_account_failure(rc);
            return 1;
        }
        if (managed && !account.binding) {
            fprintf(stderr, "ERROR: no bound client role\n");
            md_account_startup_clear(&account);
            return 1;
        }
        if (launch && !g_running) {
            md_account_startup_clear(&account);
            return 1;
        }
        signer = md_signer_ref(md_account_binding_signer(account.binding));
    } else if (bunker_uri) {
        printf("client: connecting to NIP-46 bunker...\n");
        signer = md_signer_create_nip46(bunker_uri, 30000);
    } else if (use_dbus_signer) {
        printf("client: connecting to NIP-55L D-Bus signer...\n");
        signer = md_signer_create_nip55l();
    } else if (use_socket_signer || auto_signer) {
        if (use_socket_signer) {
            printf("client: connecting to NIP-5F socket signer...\n");
            signer = md_signer_create_nip5f(socket_path);
        }
        if (!signer && auto_signer) {
            printf("client: auto-detecting signer...\n");
            signer = md_signer_auto_detect();
        }
    }
    if (signer) {
        printf("client: signer ready (%s)\n",
               md_signer_type_name(md_signer_get_type(signer)));
    } else if (explicit_signer) {
        fprintf(stderr, "ERROR: requested signer backend not available\n");
        return 1;
    }

    /* Initialize session state */
    MdSession session;
    md_session_init(&session);

    /* Client context (needed before connect for nostr callbacks) */
    ClientCtx ctx = { .perf_first = perf_start, .owner = account.binding, .requested_quality = requested_quality,
                      .quick_configured = configured_relays,
                      .managed_caps = launch ? launch->capabilities : 0 };
    ctx.clipboard_requested=clipboard_requested;
    ctx.requested_features=requested_features;
#ifdef MD_HAVE_CLIENT_AUDIO
    ctx.audio_volume = 1.f;
#endif
    ctx.monitor_control=monitor_control;
    strcpy(ctx.requested_output,requested_output);
    md_viewer_file_init(&ctx.file, (MdViewerFileWire){&ctx, client_file_start, client_file_send,
        client_file_retire, client_file_pick, client_file_pick_poll, client_file_pick_destroy,
        client_file_cancelled, client_file_pick_open, client_file_open_source});
    ctx.file_cli = g_file_cli.direction ? &g_file_cli : NULL;
    /* The owner's revocation watch and each successive bridge share this
     * process-lifetime wake channel. The request ID still gates every reply. */
    ctx.session_ch = go_channel_create(1);
    if (!ctx.session_ch) {
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        return 1;
    }
    if (fips_embedded) {
        char fips_err[256], node_npub[MD_FIPS_EMBED_NPUB_MAX] = "";
        MdFipsEmbedOpen open = { .role = "client", .config_path = fips_config,
                                 .relays = relay_urls, .relay_count = (size_t)relay_count,
                                 .stun_servers = fips_stun, .stun_count = fips_stun_count };
        g_fips_node = md_fips_embed_open(&open, fips_err, sizeof(fips_err));
        g_fips_builtin = !fips_config;
        if (!g_fips_node || md_fips_embed_identity(g_fips_node, node_npub, NULL) != 0) {
            fprintf(stderr, "ERROR: embedded FIPS node failed to start: %s\n",
                    g_fips_node ? "no identity" : fips_err);
            cleanup_session_nostr(NULL, &ctx);
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            return 1;
        }
        printf("client: embedded FIPS node %s\n", node_npub);
    }
    if (account.binding) {
        ctx.owner_watch = md_account_binding_watch(account.binding, client_owner_revoked, &ctx);
        if (!ctx.owner_watch) {
            fprintf(stderr, "ERROR: cannot watch client role generation\n");
            cleanup_session_nostr(NULL, &ctx);
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            return 1;
        }
    }

    /* Connect to host */
    MdStream *stream = NULL;
    MdNostr *nostr = NULL;
    MdNostrConfig nostr_cfg = {0};

    if (npub) {
        /* Nostr authorization is shared by direct TCP and FIPS. */

        /* Ensure we have a signer for NIP-17 DMs */
        if (!signer) {
            /* Generate ephemeral key if no signer configured */
            char *eph_sk = NULL, *eph_pk = NULL;
            if (md_nostr_generate_keypair(&eph_sk, &eph_pk) != 0) {
                fprintf(stderr, "ERROR: failed to generate ephemeral keypair\n");
                cleanup_session_nostr(NULL, &ctx);
                return 1;
            }
            signer = md_signer_create_direct(eph_sk);
            memset(eph_sk, 0, strlen(eph_sk));
            free(eph_sk);
            free(eph_pk);
            if (!signer) {
                fprintf(stderr, "ERROR: failed to create ephemeral signer\n");
                cleanup_session_nostr(NULL, &ctx);
                return 1;
            }
            printf("client: using ephemeral signer\n");
        }

        nostr_cfg = (MdNostrConfig) {
            .signer = signer,
            .owner = account.binding,
            .relay_urls = relay_urls,
            .relay_count = relay_count,
            .quality_preferences = launch == NULL,
            .bootstrap_plan = bootstrap,
            .session_peer = identity,
        };
        launch_status(MD_LAUNCH_RELAY);
        nostr = open_client_bridge(&ctx, &nostr_cfg, launch != NULL);
        if (!nostr) {
            fprintf(stderr, "ERROR: failed to create Nostr bridge\n");
            cleanup_session_nostr(&nostr, &ctx);
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            return 1;
        }


    }

    if (nostr && !launch) {
        if (!quality_cli && md_nostr_quality_load(nostr, ctx.expected_host_pk, &ctx.requested_quality) < 0)
            fprintf(stderr, "client: saved quality unavailable or invalid; using host defaults\n");
        if (save_quality && md_nostr_quality_save(nostr, ctx.expected_host_pk, &ctx.requested_quality)) {
            fprintf(stderr, "ERROR: could not save encrypted quality preferences (requires relay OK)\n");
            cleanup_session_nostr(&nostr,&ctx); md_signer_destroy(signer); md_account_startup_clear(&account); return 1;
        }
    }
    /* Create decoder */
    launch_status(MD_LAUNCH_MEDIA);
    MdDecoder *decoder = md_decoder_create();
    if (!decoder) {
        fprintf(stderr, "ERROR: failed to create H.264 decoder\n");
        md_stream_destroy(stream);
        cleanup_session_nostr(&nostr, &ctx);
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        return 1;
    }

    /* Create renderer (SDL2 window) and overlay */
    if (do_display) {
        MD_PERF_MARK(sdl_start);
        ctx.renderer = md_renderer_create(1920, 1080, "metadesk");
        if (!ctx.renderer) {
            fprintf(stderr, "ERROR: cannot open the GUI window; "
                            "use --no-display for decode-only\n");
            md_decoder_destroy(decoder);
            md_stream_destroy(stream);
            cleanup_session_nostr(&nostr, &ctx);
            md_signer_destroy(signer);
            md_account_startup_clear(&account);
            md_renderer_close_display();
            return 1;
        } else {
            /* Create Dear ImGui overlay on top of the renderer */
            ctx.overlay = md_overlay_create(
                md_renderer_get_sdl_window(ctx.renderer),
                md_renderer_get_sdl_renderer(ctx.renderer));
            if (!ctx.overlay) {
                fprintf(stderr, "WARNING: ImGui overlay unavailable\n");
            } else {
                /* Single event pump: renderer forwards every event here */
                md_renderer_set_event_callback(ctx.renderer,
                                               overlay_event_forward,
                                               &ctx);
            }
        }
    }

    if (ctx.renderer) MD_PERF_MARK(sdl_ready);
    stream = connect_with_ui(host, npub, fips_control_socket,
                                   port, timeout_ms, nostr,
                                   identity->pubkey, &ctx, &session, NULL);
    if (!stream && !ctx.renderer) {
        md_decoder_destroy(decoder);
        cleanup_session_nostr(&nostr, &ctx);
        md_signer_destroy(signer);
        md_account_startup_clear(&account);
        if (!g_running) {
            printf("client: done. decoded 0 frames, displayed 0, tree updates 0\n");
            if (g_file_cli.direction) {
                /* A scripted transfer that never started did not succeed. */
                fprintf(stderr, "ERROR: file transfer: stopped before the session started (exit %d)\n",
                        md_viewer_file_exit_code(MD_VIEWER_FILE_CANCELLED));
                return md_viewer_file_exit_code(MD_VIEWER_FILE_CANCELLED);
            }
            return 0;
        }
        return 1;
    }
#if defined(__linux__) || defined(__APPLE__)
    if (launch && (!stream || !launch_handoff())) g_running = 0;
#endif
    ctx.paused = !stream;
    if (stream && g_running) {
        printf("client: connected\n");
        printf("client: receiving stream... (Ctrl+C to stop)\n\n");
    }

    /* ── Main loop ───────────────────────────────────────────── */
    uint64_t drain_until = 0; /* nonzero: draining ready packets before a render */

    uint32_t last_stats_ms = md_stream_now_ms();
    uint32_t video_packets = 0;
    bool deliberate_exit = false;

    while (g_running) {
        if (ctx.switch_requested || (!ctx.paused && !nostr && ctx.quick_target[0])) {
            ctx.switch_requested = false;
            ctx.paused = false;
            ctx.recovery.retrying = false;
            ctx.recovery.end_reason = MD_CLIENT_END_NONE;
            ctx.has_bound = false;
            ctx.retry_upper_ms = MD_CLIENT_RETRY_FIRST_MS;
            ctx.stream = NULL;
            client_stop_writer(&ctx);
            md_stream_destroy(stream);
            stream = NULL;
            reset_client_video(&ctx);
            md_overlay_reset_session(ctx.overlay);
            md_decoder_destroy(decoder);
            decoder = md_decoder_create();
            if (!decoder) break;
            md_session_reset(&session);
            pthread_mutex_lock(&g_negotiation_mu);
            reset_session_accept_state(&ctx);
            pthread_mutex_unlock(&g_negotiation_mu);
            ctx.outputs = (MdCaptureOutputs){0};
            ctx.quality_supported = false;
            ctx.requested_quality = requested_quality;
            ctx.requested_output[0] = 0;
            ctx.clipboard_requested = ctx.clipboard_directions = 0;
            ctx.monitor_control = false;
            ctx.error = MD_CLIENT_ERROR_NONE;

            /* Drop the previous host's direct endpoint, routing bridge and
             * approval. The new target must go through pinned FIPS admission. */
            ClientPeerSwitch peer = { .bridge = &nostr, .config = nostr_cfg,
                                      .identity = identity, .npub = canonical_npub };
            peer.config.quality_preferences = false;
            stream = connect_with_ui(NULL, NULL, fips_control_socket, 0,
                timeout_ms, NULL, NULL, &ctx, &session, &peer);
            host = NULL;
            npub = *canonical_npub;
            port = peer.port;
            ctx.paused = !stream;
            if (stream) {
                ctx.connection_status = NULL;
                last_stats_ms = md_stream_now_ms();
                printf("client: switched host\n");
            } else {
                /* Retry reopens the cache and re-verifies the same pin. */
                md_nostr_destroy(nostr);
                nostr = NULL;
            }
            continue;
        }
        if (ctx.paused) {
            release_viewer_input(&ctx, true, true);
    launch_end_handoff(ctx.recovery.end_reason);
            if (stream) {
                client_stop_writer(&ctx);
                md_stream_destroy(stream);
                stream = NULL;
                pthread_mutex_lock(&g_negotiation_mu);
                reset_session_accept_state(&ctx);
                pthread_mutex_unlock(&g_negotiation_mu);
            }
            reset_client_video(&ctx);
            md_session_reset(&session);
            ctx.phase = MD_CLIENT_IDLE;
            ctx.recovery.retrying = false;
            ctx.reconnect_delay_ms = 0;
            pump_client_ui(&ctx, NULL);
            /* UI cadence only: input is drained while disconnected. */
            SDL_Delay(16);
            if (!ctx.paused) ctx.cancel_connect = false;
            continue;
        }
        if (!stream || !md_stream_is_connected(stream)) {
            if (ctx.file_cli) {
                /* A scripted transfer never resumes on a new session. */
                client_file_cli_end(&ctx, MD_VIEWER_FILE_CANCELLED,
                                    "connection lost before the file transfer finished");
                break;
            }
            if (stream) {
                if (md_perf_enabled) {
                    ctx.perf_reconnect = md_monotonic_ns();
                    ctx.perf_previous = 0;
                }
                if (md_stream_silence_expired(stream))
                    fprintf(stderr, "client: host silent for %u ms; treating connection as lost\n", MD_SESSION_SILENCE_MS);
                const char *why = md_stream_close_reason(stream);
                fprintf(stderr, "client: session closed: %s\n", why ? why : "closed locally");
                ctx.stream = NULL;
                client_stop_writer(&ctx);
                md_stream_destroy(stream);
                stream = NULL;
                pthread_mutex_lock(&g_negotiation_mu);
                reset_session_accept_state(&ctx);
                pthread_mutex_unlock(&g_negotiation_mu);
            }
            md_session_reset(&session);
            reset_client_video(&ctx);
            md_decoder_destroy(decoder);
            decoder = md_decoder_create();
            if (!decoder) break;

            if (!ctx.recovery.retrying) {
                ctx.recovery.retrying = true;
                launch_recovery_status(MD_LAUNCH_RETRYING);
                ctx.seen_recoveries = atomic_load(&ctx.inbox_recoveries);
                ctx.recovery_wake_used = false;
            }
            uint32_t reconnect_delay_ms = next_retry(&ctx);
            if (!ctx.connection_status)
                ctx.connection_status = "Disconnected — reconnecting...";
            ctx.reconnect_delay_ms = reconnect_delay_ms;
            render_client_overlay(&ctx, NULL);

            fprintf(stderr, "client: reconnecting in %.1fs\n",
                    (double)reconnect_delay_ms / 1000.0);
            if (sleep_with_reconnect_ui(&ctx, reconnect_delay_ms,
                                        &deliberate_exit) != 0 ||
                deliberate_exit || !g_running) {
                if (ctx.paused && g_running) continue;
                break;
            }

            stream = connect_with_ui(host, npub, fips_control_socket,
                                           port, timeout_ms, nostr,
                                           identity->pubkey, &ctx, &session, NULL);
            if (stream) {
                ctx.recovery.retrying = false;
                ctx.reconnect_delay_ms = 0;
                ctx.connection_status = NULL;
                last_stats_ms = md_stream_now_ms();
                launch_recovery_status(MD_LAUNCH_CONNECTED);
                printf("client: reconnected\n");
                continue;
            }

            if (ctx.recovery.end_reason) {
                ctx.recovery.retrying = false;
                if (!ctx.renderer) break;
                ctx.paused = true;
            }
            continue;
        }

        /* The bind worker handed off write ownership before this point. */
        if (!ctx.writer.stream && !client_start_writer(&ctx, stream)) {
            md_stream_close_because(stream, "viewer could not start its writer");
            continue;
        }
        ctx.stream = stream;
        /* A render waits for the display, so one packet per render held the
         * viewer near the refresh rate. A mirrored desktop alone sends about
         * that much video; live audio (and its video clock) or terminal
         * output then outran the viewer, the backlog filled the transport and
         * the host's write-stall watchdog dropped the session (md-ky28).
         * Drain the packets that are already here, within a budget that
         * keeps input and the overlay responsive, then render once. */
        bool draining = drain_until && md_monotonic_ns() < drain_until;
        if (!draining) {
            drain_until = 0;
            if (!ctx.clipboard && (ctx.granted_caps&MD_CAP_CLIPBOARD)) {
                ctx.clipboard=md_clipboard_create(ctx.granted_caps,ctx.clipboard_directions);
                if (!ctx.clipboard) {
                    fprintf(stderr,"client: %s\n",md_clipboard_unavailable_reason());
                    md_stream_close_because(stream, "viewer clipboard unavailable");
                }
            }
            if (ctx.clipboard && !ctx.clipboard_files) {
                ClientClipboardWire wire = {&ctx, client_clipboard_start, client_clipboard_send, client_clipboard_retire};
                ctx.clipboard_files = client_clipboard_files_create(wire);
            }
            client_clipboard_files_pump(ctx.clipboard_files, ctx.clipboard, ctx.granted_features,
                                        md_monotonic_ns());
            char *clipboard_text=NULL; size_t clipboard_size=0;
            int clipboard_result=md_clipboard_poll(ctx.clipboard,&clipboard_text,&clipboard_size);
            if (clipboard_result==1) {
                if (client_send_control(&ctx, MD_PKT_CLIPBOARD, MD_CAP_CLIPBOARD, clipboard_text, clipboard_size))
                    fprintf(stderr,"client: clipboard queued (%zu bytes)\n",clipboard_size);
                free(clipboard_text);
            } else if (clipboard_result<0) fprintf(stderr,"client: clipboard read rejected (size, UTF-8 or platform unavailable)\n");

            if (ctx.file_cli && !ctx.file_cli_started) {
                ctx.file_cli_started = true;
                md_viewer_file_cli_start(&ctx.file, ctx.file_cli, ctx.granted_features, md_monotonic_ns());
            }
            pump_client_ui(&ctx, stream);
            if (ctx.file_cli && ctx.file_cli_started && !md_viewer_file_busy(&ctx.file)) {
                client_file_cli_end(&ctx, ctx.file.outcome, ctx.file.status);
                deliberate_exit = true;
                g_running = 0;
            }
        }
        if (!g_running || ctx.paused || ctx.switch_requested) {
            drain_until = 0;
            continue;
        }

        /* Receive next packet */
        MdPacketHeader hdr;
        uint8_t *payload = NULL;
        int receive_ms = 16; /* ~1 frame at 60fps */
#ifdef MD_HAVE_CLIENT_AUDIO
        /* Service the software audio queue more often than a video refresh. */
        if (ctx.audio) receive_ms = 5;
#endif
        if (draining) receive_ms = 1; /* only what is already arriving */
        uint64_t recv_start = MD_PERF_START();
        AVBufferRef *video_ref = NULL;
        int ret = md_stream_recv_video_ref(stream, &hdr, &payload, &video_ref, receive_ms);
        bool pooled = video_ref != NULL;
        if (!ret && hdr.type == MD_PKT_VIDEO_FRAME) {
            if (!ctx.frames_decoded) MD_PERF_MARK(first_packet);
            MD_PERF_END(video_receive, recv_start);
        }

        if (ret == 1) {
            drain_until = 0; /* nothing ready: the next pass renders */
            continue;
        }
        if (ret < 0) {
            /* Unexpected connection loss — enter reconnect loop. */
            fprintf(stderr, "client: connection lost\n");
            md_stream_close(stream); /* common loss path owns withdrawal and rearm */
            drain_until = 0;
            continue;
        }

#ifdef MD_HAVE_CLIENT_AUDIO
        if (hdr.type == MD_PKT_VIDEO_FRAME) {
            size_t slot = hdr.sequence % 64;
            ctx.video_clock[slot].sequence = hdr.sequence;
            ctx.video_clock[slot].stamp = ctx.incoming_sequence == hdr.sequence ? ctx.incoming_stamp : 0;
        }
        ctx.incoming_stamp = 0;
#endif
        /* Handle packet by type */
        switch (hdr.type) {
        case MD_PKT_VIDEO_FRAME: {
            if (ctx.live_grants && !(ctx.granted_caps & MD_CAP_VIDEO)) {
                md_stream_close_because(stream, "viewer got video after the video grant was removed");
                break;
            }
            video_packets++;

            /* Forward input queued while the current frame is on screen
             * before this one is decoded, uploaded (which may resize the
             * window) and presented: it is mapped and tagged against the
             * frame the user saw (md-383x). */
            if (ctx.renderer && md_renderer_poll_events(ctx.renderer) < 0) {
                printf("client: window closed\n");
                deliberate_exit = true;
                g_running = 0;
                break;
            }

            int64_t dec_start = now_us();

            ret = pooled ? md_decoder_submit_ref(decoder, &video_ref, hdr.payload_len, hdr.sequence)
                         : md_decoder_submit(decoder, payload, hdr.payload_len, hdr.sequence);
            if (ret == 0) {
                ctx.video_decoder = decoder;
                md_decoder_poll_native(decoder, on_decoded, &ctx);
            }
#ifdef MD_HAVE_CLIENT_AUDIO
            else ctx.video_clock[hdr.sequence % 64].stamp = 0;
#endif

            int64_t dec_elapsed = now_us() - dec_start;
            ctx.total_decode_us += dec_elapsed;
            /* The drain's single render presents the newest frame. */
            break;
        }

        case MD_PKT_PING:
            /* Reply with pong */
            client_send_control(&ctx, MD_PKT_PONG, 0, NULL, 0);
            break;

        case MD_PKT_PONG:
            md_stream_handle_pong(stream, &hdr);
            break;

        case MD_PKT_UI_TREE:
            if (ctx.live_grants && !(ctx.granted_caps & MD_CAP_AGENT)) {
                md_stream_close_because(stream, "viewer got a UI tree after the agent grant was removed");
                break;
            }
            /* Full UI tree snapshot from host agent.
             * Store the JSON for agent interaction / overlay display. */
            if (payload && hdr.payload_len > 0) {
                free(ctx.ui_tree_json);
                ctx.ui_tree_json = malloc(hdr.payload_len + 1);
                if (ctx.ui_tree_json) {
                    memcpy(ctx.ui_tree_json, payload, hdr.payload_len);
                    ctx.ui_tree_json[hdr.payload_len] = '\0';
                    ctx.ui_tree_len = hdr.payload_len;
                }
                ctx.tree_updates++;
                if (ctx.tree_updates <= 3 || (ctx.tree_updates % 100) == 0) {
                    fprintf(stderr, "client: received UI tree (%u bytes, update #%u)\n",
                            hdr.payload_len, ctx.tree_updates);
                }
            }
            break;

        case MD_PKT_UI_TREE_DELTA:
            if (ctx.live_grants && !(ctx.granted_caps & MD_CAP_AGENT)) {
                md_stream_close_because(stream, "viewer got a UI tree after the agent grant was removed");
                break;
            }
            /* Incremental UI tree delta from host agent.
             * Parse delta JSON and patch ui_tree_json in-place. */
            if (payload && hdr.payload_len > 0 && ctx.ui_tree_json) {
                char *delta_str = malloc(hdr.payload_len + 1);
                if (delta_str) {
                    memcpy(delta_str, payload, hdr.payload_len);
                    delta_str[hdr.payload_len] = '\0';

                    char *patched = md_a11y_tree_patch(ctx.ui_tree_json, delta_str);
                    free(delta_str);

                    if (patched) {
                        free(ctx.ui_tree_json);
                        ctx.ui_tree_json = patched;
                        ctx.ui_tree_len = strlen(patched);
                        ctx.tree_updates++;
                        if (ctx.tree_updates <= 3 || (ctx.tree_updates % 100) == 0) {
                            fprintf(stderr, "client: applied UI tree delta (%u bytes, update #%u)\n",
                                    hdr.payload_len, ctx.tree_updates);
                        }
                    } else {
                        ctx.tree_patch_failures++;
                        if (ctx.tree_patch_failures <= 3 || (ctx.tree_patch_failures % 100) == 0) {
                            fprintf(stderr, "client: warning: UI tree delta patch failed\n");
                        }
                    }
                }
            }
            break;

        case MD_PKT_CLIPBOARD:
            if (!(ctx.granted_caps&MD_CAP_CLIPBOARD) || md_clipboard_receive(ctx.clipboard,payload,hdr.payload_len)) {
                fprintf(stderr,"client: clipboard update rejected (grant, direction, size, UTF-8 or platform error)\n");
                md_stream_close_because(stream, "viewer rejected host clipboard update");
            } else fprintf(stderr,"client: clipboard received (%u bytes)\n",hdr.payload_len);
            break;
        case MD_PKT_FEATURE:
            client_handle_feature(&ctx, &hdr, payload);
            break;
        case MD_PKT_FEATURE_AVAILABILITY:
            ctx.overlay_dirty = true;
            if (!ctx.bound_features || !md_feature_availability_read(payload, hdr.payload_len,
                    ctx.granted_features, &ctx.unavailable_features))
                md_stream_close_because(stream, "viewer rejected invalid host feature availability");
            break;
        case MD_PKT_SESSION_STATE: {
            ctx.overlay_dirty = true;
            if (hdr.payload_len > MD_SESSION_JSON_MAX || !hdr.payload_len ||
                memchr(payload, 0, hdr.payload_len)) {
                md_stream_close_because(stream, "viewer rejected malformed host session state");
                break;
            }
            char json[MD_SESSION_JSON_MAX + 1];
            memcpy(json, payload, hdr.payload_len); json[hdr.payload_len] = 0;
            cJSON *root = md_session_json_strings_safe(json) ? cJSON_ParseWithOpts(json, NULL, true) : NULL;
            cJSON *type=cJSON_GetObjectItemCaseSensitive(root,"type");
            if (cJSON_IsString(type) && (!strcmp(type->valuestring,"session_grants") ||
                                         !strcmp(type->valuestring,"session_end"))) {
                uint32_t previous = ctx.granted_caps;
                MdSessionGrants grants = {.revision = ctx.grant_revision, .granted = previous,
                    .features = ctx.granted_features, .features_negotiated = ctx.features_negotiated};
                MdSessionGrantResult result = md_session_grants_receive(root, ctx.live_grants,
                    session.session_id, &grants);
                cJSON_Delete(root);
                if (result == MD_GRANTS_INVALID) md_stream_close_because(stream, "viewer rejected invalid host grants");
                else if (result == MD_GRANTS_REVOKED) {
                    ctx.recovery.end_reason = MD_CLIENT_END_REVOKED;
                    ctx.recovery.retrying = false;
                    fprintf(stderr, "client: session ended: revoked by host\n");
                    ctx.granted_caps = 0;
                    g_running = 0;
                    md_stream_close_because(stream, "host revoked the session");
                } else {
                    ctx.grant_revision = grants.revision;
                    ctx.granted_caps = grants.granted;
                    ctx.granted_features = grants.features;
                    pthread_mutex_lock(&ctx.writer.mu);
                    ctx.writer.caps = grants.granted;
                    ctx.writer.features = grants.features;
                    pthread_cond_signal(&ctx.writer.ready);
                    pthread_mutex_unlock(&ctx.writer.mu);
                    md_viewer_file_grants(&ctx.file, grants.features);
#ifdef MD_HAVE_CLIENT_AUDIO
                    if (!(grants.features & MD_FEATURE_AUDIO_LIVE))
                        client_audio_stop(&ctx, NULL, false);
#endif
                    if (!(grants.features & MD_FEATURE_SCREENSHOT) &&
                        (ctx.screenshot_op || ctx.screenshot.complete))
                        client_screenshot_abort(&ctx, "Screenshot grant removed", false);
#ifdef MD_HAVE_VIEWER_TERMINAL
                    if (!(grants.features & MD_FEATURE_SHELL) && (ctx.terminal.op || ctx.terminal.vt))
                        client_terminal_end(&ctx, ctx.terminal.op ? ctx.terminal.op->id : 0, "Terminal grant removed", false);
#endif
                    uint32_t lost = previous & ~grants.granted;
                    if (lost) fprintf(stderr, "client: live grants reduced to 0x%x\n", grants.granted);
                    if (lost & MD_CAP_INPUT) ctx.viewer_input = (MdViewerInput){0};
                    client_clipboard_files_pump(ctx.clipboard_files,
                        (lost & MD_CAP_CLIPBOARD) ? NULL : ctx.clipboard, ctx.granted_features,
                        md_monotonic_ns());
                    if (lost & MD_CAP_CLIPBOARD) {
                        md_clipboard_destroy(ctx.clipboard);
                        ctx.clipboard = NULL;
                    }
                    if (lost & MD_CAP_AGENT) {
                        free(ctx.ui_tree_json);
                        ctx.ui_tree_json = NULL;
                        ctx.ui_tree_len = 0;
                    }
                    if (lost & MD_CAP_VIDEO) {
#ifdef MD_HAVE_CLIENT_AUDIO
                        clear_video_clock(&ctx);
#endif
                        av_frame_free(&ctx.ready_video);
                        ctx.video_decoder = NULL;
                        ctx.overlay_dirty = true;
                        md_decoder_destroy(decoder); /* do not flush old frames to the UI */
                        decoder = NULL;
                        ctx.uploaded = ctx.shown = (FrameTag){0};
                        md_renderer_reset_frame(ctx.renderer);
                    }
                    if (lost & MD_CAP_MONITOR) ctx.outputs.switch_supported = false;
                }
                break;
            }
            if (cJSON_IsString(type) && !strcmp(type->valuestring,"outputs")) {
                bool present;
                if (md_session_outputs_read(root,&ctx.outputs,&present) || !present)
                    md_stream_close_because(stream, "viewer rejected invalid host outputs");
                else {
                    cJSON *error=cJSON_GetObjectItemCaseSensitive(root,"error");
                    snprintf(ctx.control_error,sizeof(ctx.control_error),"%s",cJSON_IsString(error) ? error->valuestring : "");
                    fprintf(stderr,"client: output selected %s%s%s\n",ctx.outputs.selected,
                        cJSON_IsString(error) ? ": " : "",cJSON_IsString(error) ? error->valuestring : "");
                    if (!cJSON_IsString(error)) strcpy(ctx.requested_output,ctx.outputs.selected);
                }
                cJSON_Delete(root); break;
            }
            bool present; MdQuality applied;
            if (!cJSON_IsString(type) || strcmp(type->valuestring,"quality") ||
                md_quality_read(root, &applied, &present) || !present)
                md_stream_close_because(stream, "viewer rejected invalid host session state");
            else {
                cJSON *error=cJSON_GetObjectItemCaseSensitive(root,"error");
                snprintf(ctx.control_error,sizeof(ctx.control_error),"%s",cJSON_IsString(error) ? error->valuestring : "");
                if (cJSON_IsString(error)) { ctx.requested_quality=applied; fprintf(stderr,"client: quality change refused: %s\n",error->valuestring); }
                ctx.effective_quality = applied;
                fprintf(stderr, "client: quality applied cap=%ux%u bitrate=%u fps=%u\n",
                    applied.max_width, applied.max_height, applied.bitrate, applied.fps);
            }
            cJSON_Delete(root); break;
        }
        case MD_PKT_SESSION_INFO: {
            if (!(ctx.granted_caps & MD_CAP_AGENT) || hdr.payload_len > MD_SESSION_JSON_MAX) break;
            cJSON *info = cJSON_ParseWithLength((const char *)payload, hdr.payload_len);
            cJSON *status = cJSON_GetObjectItemCaseSensitive(info, "desktop_accessibility");
            const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(status, "state"));
            const char *reason = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(status, "reason"));
            if (state && reason)
                fprintf(stderr, "client: desktop accessibility: %s: %s%s\n", state, reason,
                    cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(status, "restart_may_be_needed")) ?
                        "; apps started earlier may need a restart" : "");
            cJSON_Delete(info);
            break;
        }

        default:
            fprintf(stderr, "client: unknown packet type 0x%02x\n", hdr.type);
            break;
        }

        if (pooled) av_buffer_unref(&video_ref);
        else free(payload);

        pump_client_audio(&ctx);
        if (!drain_until) drain_until = md_monotonic_ns() + CLIENT_DRAIN_NS;

        /* Print stats every 5 seconds */
        uint32_t now = md_stream_now_ms();
        if (now - last_stats_ms >= 5000) {
            MdStreamStats stats;
            md_stream_get_stats(stream, &stats);

            double avg_decode_ms = ctx.frames_decoded > 0
                ? (double)ctx.total_decode_us / ctx.frames_decoded / 1000.0
                : 0.0;

            printf("client: packets=%u decoded=%u displayed=%u "
                   "decode_avg=%.1fms rtt=%ums rx=%.1fMB\n",
                   video_packets, ctx.frames_decoded, ctx.frames_displayed,
                   avg_decode_ms,
                   stats.avg_rtt_ms,
                   (double)stats.bytes_recv / (1024.0 * 1024.0));

            last_stats_ms = now;
        }
    }

    /* ── Shutdown ────────────────────────────────────────────── */
    release_viewer_input(&ctx, true, true);
    launch_end_handoff(ctx.recovery.end_reason);
    printf("\nclient: shutting down...\n");

    md_clipboard_destroy(ctx.clipboard); ctx.clipboard=NULL;
    av_frame_free(&ctx.ready_video);
    md_decoder_destroy(decoder);
    client_stop_writer(&ctx);
    md_stream_destroy(stream);

    ctx.stream = NULL;
    close_quick_hosts(&ctx);
    /* A backend may not abort its current RPC. Keep the window responsive
     * while it drains; cancellation prevents any subsequent decrypt. */
    while (ctx.quick_loading) {
        pump_client_ui(&ctx, NULL);
        if (ctx.quick_loading) SDL_Delay(16); /* UI cadence only */
    }
    md_file_pick_destroy(ctx.screenshot_picker);
    cleanup_session_nostr(&nostr, &ctx);
    md_signer_destroy(signer);
    md_account_startup_clear(&account);
    free(ctx.ui_tree_json);
    if (ctx.overlay)
        md_overlay_destroy(ctx.overlay);
    if (ctx.renderer)
        md_renderer_destroy(ctx.renderer);
    md_renderer_close_display();

    printf("client: done. decoded %u frames, displayed %u, tree updates %u\n",
           ctx.frames_decoded, ctx.frames_displayed, ctx.tree_updates);
    if (ctx.file_cli && !ctx.file_cli_done)
        client_file_cli_end(&ctx, MD_VIEWER_FILE_CANCELLED, "stopped before the file transfer finished");
    md_viewer_file_cli_free(&g_file_cli);
    return ctx.file_cli_exit;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    if (!md_windows_ca_init()) return 1;
#endif
    md_identity_scrub_environment();
    MdIdentity identity = {0};
    MdRelayPlan bootstrap = {0};
    char *npub = NULL;
    const MdManagedLaunch *launch = NULL;
#if defined(__linux__) || defined(__APPLE__)
    MdManagedLaunch config = {0};
    if (argc > 1 && !strcmp(argv[1], "--managed-session-fd")) {
        if (argc != 3 || !launch_open(argv[2], &config)) {
            bool mismatch = argc == 3 && errno == EPROTONOSUPPORT;
            launch_status(MD_LAUNCH_FAILED);
            fprintf(stderr, "ERROR: %s\n", mismatch ? md_managed_launch_status_text(MD_LAUNCH_VERSION_MISMATCH) :
                "invalid private Manager launch channel or configuration");
            return 1;
        }
        launch = &config;
        argc = 1;
    }
#endif
    md_perf_init();
    int status = client_run(argc, argv, &identity, &bootstrap, &npub, launch);
    md_fips_embed_stop(g_fips_node);
    g_fips_node = NULL;
#if defined(__linux__) || defined(__APPLE__)
    if (launch) {
        pthread_mutex_lock(&launch_mu);
        if (!launch_active) {
            if (!launch_cancel_reported) launch_status(launch_cancelled ? MD_LAUNCH_CANCELLED : launch_failure);
            status = 1;
        } else launch_status(MD_LAUNCH_ENDED);
        launch_finished = true;
        pthread_mutex_unlock(&launch_mu);
        shutdown(launch_fd, SHUT_RDWR);
        if (launch_thread_started) pthread_join(launch_thread, NULL);
        close(launch_fd);
    }
#endif
    free(npub);
    md_relay_plan_clear(&bootstrap);
    md_identity_clear(&identity);
    /* Drain the process-wide network runtime before ExitProcess kills its
     * threads. DLL atexit handlers run too late to join them on Windows. */
    md_nostr_shutdown();
    md_perf_finish();
    return status;
}
