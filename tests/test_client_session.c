/* Real client DM gate and negotiation wait; no renderer, signer or desktop. */
#define main md_client_main_not_run
#define md_stream_connect_fips test_fips_dial
#include <stdint.h>
static uint64_t test_clock_ms(void);
#define MD_CLIENT_CLOCK_MS test_clock_ms
#define md_nostr_start_client_request test_request_publish
#define md_nostr_client_routes_failed test_client_routes_failed
#define md_nostr_finish_client_request test_finish_client_request
#define md_nostr_get_npub test_client_pubkey
#define md_stream_send_progress test_client_send_progress
#include "../src/client/main.c"
#undef md_stream_send_progress
#undef main
#include "md_socket.h"
#include "md_test.h"
#include "input.h"

static const char *host_pk = "host-pinned-by-client";
static ClientCtx *publishing_ctx;
static const char *refusal_reason;
static GoChannel *request_sent;
static uint64_t fake_ms;

static uint64_t test_clock_ms(void) { return fake_ms ? fake_ms : md_now_ms(); }

bool test_client_routes_failed(MdNostr *nostr, bool rejected) { (void)nostr; return rejected; }
bool test_finish_client_request(MdNostr *nostr, const char *id) { (void)nostr; (void)id; return true; }

const char *test_client_pubkey(const MdNostr *nostr) {
    (void)nostr;
    return "fixture-client";
}
int test_request_publish(MdNostr *nostr, const char *peer, const char *json,
    const char *request_id, uint64_t deadline_ns) {
    (void)nostr;
    MD_CHECK(!strcmp(peer, host_pk));
    MdSessionRequest req;
    MD_CHECK(md_session_request_from_json(json, &req) == 0);
    MD_CHECK(!strcmp(request_id, req.request_id));
    if (fake_ms) {
        MD_CHECK(deadline_ns == (fake_ms + 20000) * 1000000ULL);
        MD_CHECK(req.expires_at - req.issued_at == 20);
    }
    if (request_sent) {
        go_channel_try_send(request_sent, (void *)(uintptr_t)1);
        return 0;
    }
    MdSessionReject reject = {0};
    memcpy(reject.request_id, req.request_id, sizeof(reject.request_id));
    snprintf(reject.reason, sizeof(reject.reason), "%s", refusal_reason);
    char *answer = md_session_reject_to_json(&reject);
    MD_CHECK(answer);
    MdNostrDmInfo info = {.rumor_created_at = req.issued_at, .live = true};
    on_session_dm("wrong-host", answer, &info, publishing_ctx);
    MD_CHECK(!publishing_ctx->session_accepted && publishing_ctx->request_pending);
    MdNostrDmInfo stale = {.rumor_created_at = req.issued_at - 3600, .live = true};
    on_session_dm(host_pk, answer, &stale, publishing_ctx);
    MD_CHECK(!publishing_ctx->session_accepted && !publishing_ctx->connection_status);
    char saved = reject.request_id[0];
    reject.request_id[0] = saved == 'a' ? 'b' : 'a';
    char *other = md_session_reject_to_json(&reject);
    on_session_dm(host_pk, other, &info, publishing_ctx);
    MD_CHECK(!publishing_ctx->session_accepted && !publishing_ctx->connection_status);
    free(other);
    on_session_dm(host_pk, answer, &info, publishing_ctx);
    MD_CHECK(publishing_ctx->session_accepted == (publishing_ctx->has_bound ?
        CLIENT_NEGOTIATION_LEGACY_REFUSED : CLIENT_NEGOTIATION_REFUSED) && !publishing_ctx->request_pending);
    const char *status = publishing_ctx->connection_status;
    on_session_dm(host_pk, answer, &info, publishing_ctx); /* duplicate is inert */
    MD_CHECK(publishing_ctx->connection_status == status);
    free(answer);
    return 0;
}

#ifndef _WIN32
static void *terminate_pending(void *unused) {
    (void)unused;
    void *value;
    go_channel_receive(request_sent, &value);
    kill(getpid(), SIGTERM);
    return NULL;
}
static void test_pending_shutdown(void) {
    MD_CHECK(start_signal_wake() == 0);
    request_sent = go_channel_create(1);
    ClientCtx ctx = { .session_ch = go_channel_create(1) };
    pthread_t terminator;
    MD_CHECK(pthread_create(&terminator, NULL, terminate_pending, NULL) == 0);
    MdSessionRequest out;
    int64_t start = now_us();
    MD_CHECK(negotiate_session((MdNostr *)(uintptr_t)1, &ctx, host_pk, 180000, &out) < 0);
    MD_CHECK(now_us() - start < 5000000); /* failure-only shutdown bound */
    MD_CHECK(!g_running && !ctx.request_pending && !ctx.session_accepted);
    pthread_join(terminator, NULL);
    stop_signal_wake();
    go_channel_unref(request_sent);
    request_sent = NULL;
    go_channel_unref(ctx.session_ch);
    g_running = 1;
}
#endif

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
static unsigned dial_calls;
static bool dial_succeeds;
MdStream *test_fips_dial(const char *npub, uint16_t port, uint32_t timeout) {
    MD_CHECK(!strcmp(npub, "npub1peer") && port == 1234);
    MD_CHECK(timeout > 0 && timeout <= 1000);
    dial_calls++;
    return dial_succeeds && dial_calls == 2 ? (MdStream *)(uintptr_t)1 : NULL;
}

typedef struct { int fd; unsigned count; } RetryControl;
static void *retry_control(void *data) {
    RetryControl *srv = data;
    for (unsigned i = 0; i < srv->count; i++) {
        struct pollfd pfd = {.fd = srv->fd, .events = POLLIN};
        int ready = poll(&pfd, 1, 5000);
        MD_CHECK(ready > 0);
        if (ready <= 0) return NULL;
        int fd = accept(srv->fd, NULL, NULL);
        MD_CHECK(fd >= 0);
        if (fd < 0) return NULL;
        char request[1024] = {0};
        size_t n = 0;
        while (n + 1 < sizeof(request)) {
            ssize_t received = read(fd, request + n, 1);
            MD_CHECK(received == 1);
            if (received != 1) { close(fd); return NULL; }
            if (request[n++] == '\n') break;
        }
        MD_CHECK(strstr(request, "show_peers"));
        /* Link disappears between dial attempts, then returns. */
        const char *reply = i == 1
            ? "{\"status\":\"ok\",\"data\":{\"peers\":[{\"npub\":\"npub1peer\",\"connectivity\":\"disconnected\"}]}}\n"
            : "{\"status\":\"ok\",\"data\":{\"peers\":[{\"npub\":\"npub1peer\",\"connectivity\":\"connected\",\"link_id\":7}]}}\n";
        MD_CHECK(write(fd, reply, strlen(reply)) == (ssize_t)strlen(reply));
        close(fd);
    }
    return NULL;
}
static void test_fips_retry(void) {
    char path[108];
    snprintf(path, sizeof(path), "/tmp/md-w6-retry-%d.sock", getpid());
    RetryControl srv = {.fd = socket(AF_UNIX, SOCK_STREAM, 0), .count = 3};
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    MD_CHECK(bind(srv.fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    MD_CHECK(listen(srv.fd, 3) == 0);
    pthread_t thread;
    MD_CHECK(pthread_create(&thread, NULL, retry_control, &srv) == 0);
    ClientCtx ctx = {.session_ch = go_channel_create(1), .route_deadline_ms = md_now_ms() + MD_CLIENT_ROUTE_MS};
    dial_calls = 0; dial_succeeds = true;
    MD_CHECK(dial_fips_session("npub1peer", path, 1234, &ctx) == (MdStream *)(uintptr_t)1);
    MD_CHECK(dial_calls == 2); /* no renegotiation or dial without a link */
    pthread_join(thread, NULL);
    ctx.route_deadline_ms = md_now_ms();
    MD_CHECK(!dial_fips_session("npub1peer", path, 1234, &ctx));
    MD_CHECK(dial_calls == 2); /* expired route budget never dials */
    go_channel_unref(ctx.session_ch);
    close(srv.fd); unlink(path);
}
#else
MdStream *test_fips_dial(const char *npub, uint16_t port, uint32_t timeout) {
    (void)npub; (void)port; (void)timeout; return NULL;
}
#endif

typedef struct { MdStream *peer; ClientCtx *ctx; bool defer_close; } BindCancel;
static void *cancel_after_bind(void *data) {
    BindCancel *job = data;
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    MD_CHECK(md_stream_recv(job->peer, &hdr, &payload, 2000) == 0);
    MD_CHECK(hdr.type == MD_PKT_SESSION_INFO);
    free(payload);
    if (job->defer_close) {
        /* Exactly the race: cancellation has published its flag, but the
         * canceller has not acquired g_connect_mu to close the candidate. */
        atomic_store(&job->ctx->cancel_connect, true);
        MdSessionAccept ack = {.session_id = "w6-binding", .granted = MD_CAP_VIDEO};
        char *json = md_session_accept_to_json(&ack);
        MD_CHECK(json != NULL);
        if (json) {
            /* Wake a worker already reading the ACK. It may also have
             * noticed cancellation before the read and closed first. */
            md_stream_send(job->peer, MD_PKT_SESSION_INFO, 0,
                           (const uint8_t *)json, (uint32_t)strlen(json));
        }
        free(json);
    } else {
        cancel_client_connect(job->ctx);
    }
    return NULL;
}
static void test_bind_cancel(void) {
    for (int after_proof = 0; after_proof < 3; after_proof++) {
        MdStreamServer *server = md_stream_server_create("::1", 0);
        MD_CHECK(server);
        MdStream *client = md_stream_connect("::1", md_stream_server_port(server), 1000);
        MD_CHECK(client);
        MdStream *peer = md_stream_server_accept(server, 1000);
        MD_CHECK(peer);
        md_stream_server_destroy(server);
        ClientCtx ctx = {.cancel_ch = go_channel_create(1),
                         .route_deadline_ms = md_now_ms() + MD_CLIENT_ROUTE_MS, .granted_caps = MD_CAP_VIDEO};
        snprintf(ctx.accepted_session_id, sizeof(ctx.accepted_session_id), "w6-binding");
        memset(ctx.stream_token, 'a', 64);
        BindCancel job = {peer, &ctx, after_proof == 2};
        pthread_t thread;
        if (after_proof) MD_CHECK(pthread_create(&thread, NULL, cancel_after_bind, &job) == 0);
        else cancel_client_connect(&ctx);
        int64_t start = now_us();
        MD_CHECK(bind_client_stream(client, &ctx, NULL) < 0);
        MD_CHECK(now_us() - start < 2000000); /* cancellation, not five-second ACK timeout */
        if (after_proof) pthread_join(thread, NULL);
        else {
            MdPacketHeader hdr;
            uint8_t *payload = NULL;
            MD_CHECK(md_stream_recv(peer, &hdr, &payload, 1000) < 0); /* no proof after cancellation */
            free(payload);
        }
        MD_CHECK(!md_stream_is_connected(client));
        MD_CHECK(ctx.cancel_connect && !ctx.binding_stream);
        md_stream_destroy(client); md_stream_destroy(peer);
        go_channel_unref(ctx.cancel_ch);
    }
}

/* Send file… / Receive file… without drag and drop: the keyboard shortcuts
 * act only while the controls are shown, stay local (never reach the host)
 * and resolve against the live grants; a prepared upload names the path. */
static MdOverlayAction overlay_frame(MdOverlay *overlay, const MdOverlayStats *stats) {
    md_overlay_new_frame(overlay);
    md_overlay_render(overlay, stats);
    return md_overlay_take_action(overlay);
}

static void test_overlay_file_shortcuts(MdOverlay *overlay) {
#ifdef __APPLE__
    const unsigned primary = KMOD_LGUI;
#else
    const unsigned primary = KMOD_LCTRL;
#endif
    MdOverlayStats stats = {.phase = MD_CLIENT_STREAMING, .connected = true,
        .file_read = true, .file_write = true, .granted_caps = MD_CAP_VIDEO};
    SDL_Event key = {.type = SDL_KEYDOWN};
    key.key.keysym.sym = SDLK_o;
    key.key.keysym.scancode = SDL_SCANCODE_O;
    key.key.keysym.mod = primary | KMOD_LSHIFT;
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE); /* controls shown */
    MD_CHECK(md_overlay_local_key(overlay, &key) && md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_FILE_CHOOSE);
    key.type = SDL_KEYUP;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));      /* the release stays local too */
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    key.type = SDL_KEYDOWN;
    key.key.repeat = 1;                                          /* auto-repeat starts nothing */
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    key.key.repeat = 0;
    /* Without files-write, or while a transfer runs, the chord does nothing. */
    stats.file_write = false;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    stats.file_write = true;
    stats.file_busy = true;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    stats.file_busy = false;
    /* Plain Ctrl+O, Ctrl+Alt+Shift+O or the unshifted key belong to the host. */
    key.key.keysym.mod = primary;
    MD_CHECK(!md_overlay_local_key(overlay, &key));
    key.key.keysym.mod = primary | KMOD_LSHIFT | KMOD_LALT;
    MD_CHECK(!md_overlay_local_key(overlay, &key));
    key.key.keysym.mod = KMOD_LSHIFT;
    MD_CHECK(!md_overlay_local_key(overlay, &key));
    /* Receive needs a typed target first. */
    key.key.keysym.mod = primary | KMOD_LSHIFT;
    key.key.keysym.sym = SDLK_s;
    key.key.keysym.scancode = SDL_SCANCODE_S;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    md_overlay_file_prefill(overlay, "export", NULL);
    stats.file_source = "report.pdf"; /* a prepared upload fills the empty path */
    stats.file_size = 3;
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    char root[33], path[1025];
    md_overlay_file_target(overlay, root, path);
    MD_CHECK(!strcmp(root, "export") && !strcmp(path, "report.pdf"));
    md_overlay_file_prefill(overlay, "other", "other.bin");       /* typed fields are kept */
    md_overlay_file_target(overlay, root, path);
    MD_CHECK(!strcmp(root, "export") && !strcmp(path, "report.pdf"));
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_FILE_RECEIVE);
    /* Hidden controls: the chords go to the host, F1 and Escape stay local. */
    SDL_Event f1 = {.type = SDL_KEYDOWN};
    f1.key.keysym.sym = SDLK_F1;
    f1.key.keysym.scancode = SDL_SCANCODE_F1;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &f1));
    MD_CHECK(!md_overlay_local_key(overlay, &key) && !md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    MD_CHECK(md_overlay_local_key(overlay, &f1) && md_overlay_local_key(NULL, &f1));
    MD_CHECK(!md_overlay_local_key(NULL, &key));
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &f1));          /* show the controls again */
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);

    /* Typed local paths are always offered, and lead with the hint once a
     * chooser is unavailable; typed values are kept across frames. */
    stats.file_typed_hint = "Or type an absolute local path (a leading ~ is expanded).";
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    stats.file_chooser_unavailable = true;
    stats.file_typed_hint = "No file chooser is available. Type an absolute local path "
                            "(a leading ~ is expanded).";
    md_overlay_file_local_prefill(overlay, "~/upload.bin", "/tmp/saved.bin");
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
    md_overlay_file_local_prefill(overlay, "/other", "/other");
    char local[1025], save_to[1025];
    md_overlay_file_local(overlay, local, save_to);
    MD_CHECK(!strcmp(local, "~/upload.bin") && !strcmp(save_to, "/tmp/saved.bin"));
    stats.file_read = stats.file_write = false;                  /* no grants: no fields */
    MD_CHECK(overlay_frame(overlay, &stats) == MD_OVERLAY_NONE);
}

static void test_overlay_controls(void) {
    /* Real SDL + ImGui, isolated software window, no host input backend. */
    SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
    MD_CHECK(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) == 0);
    SDL_Window *window = SDL_CreateWindow("W6 overlay test", 0, 0, 640, 480, SDL_WINDOW_HIDDEN);
    MD_CHECK(window);
    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    MD_CHECK(renderer);
    MdOverlay *overlay = md_overlay_create(window, renderer);
    MD_CHECK(overlay);
    SDL_Event key = {.type = SDL_KEYDOWN};
    key.key.keysym.sym = SDLK_F1;
    key.key.keysym.scancode = SDL_SCANCODE_F1;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    key.key.repeat = 1;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    key.key.repeat = 0; key.key.keysym.sym = SDLK_ESCAPE;
    key.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    key.type = SDL_KEYUP;
    MD_CHECK(md_overlay_handle_sdl_event(overlay, &key));
    key.key.keysym.sym = SDLK_a;
    key.key.keysym.scancode = SDL_SCANCODE_A;
    MD_CHECK(!md_overlay_handle_sdl_event(overlay, &key));
    MD_CHECK(md_overlay_take_action(overlay) == MD_OVERLAY_NONE);
    for (unsigned phase = MD_CLIENT_IDLE; phase <= MD_CLIENT_BACKOFF; phase++) {
        MdOverlayStats stats = {.phase = phase, .error = MD_CLIENT_ERROR_TRANSPORT,
            .connected = phase == MD_CLIENT_STREAMING,
            .granted_caps = MD_CAP_VIDEO | MD_CAP_INPUT};
        md_overlay_new_frame(overlay);
        md_overlay_render(overlay, &stats);
        MD_CHECK(md_client_phase_label(phase)[0]);
    }
    MD_CHECK(strstr(md_client_error_label(MD_CLIENT_ERROR_ADMISSION), "authorization"));
    test_overlay_file_shortcuts(overlay);
    ClientCtx ctx = {.stream = (MdStream *)(uintptr_t)1,
        .shown = {640, 480, 99}, .uploaded = {640, 480, 99},
        .ui_tree_json = strdup("old tree"), .ui_tree_len = 8};
    reset_client_video(&ctx);
    MD_CHECK(!ctx.stream && !ctx.shown.w && !ctx.uploaded.w);
    MD_CHECK(!ctx.ui_tree_json && !ctx.ui_tree_len);
    /* Pending UI cancellation wakes the exact same select as shutdown. */
    ctx.cancel_ch = go_channel_create(1);
    ctx.cancel_connect = true;
    go_channel_close(ctx.cancel_ch);
    MD_CHECK(wait_client_backoff(&ctx, 30000) < 0);
    go_channel_unref(ctx.cancel_ch);
    md_overlay_destroy(overlay);
    SDL_DestroyRenderer(renderer); SDL_DestroyWindow(window); SDL_Quit();
}

/* Ordered TCP sentinel proves absence without a timeout or desktop input. */
static void test_input_grants(void) {
    const uint32_t grants[] = {0, MD_CAP_VIDEO, MD_CAP_VIDEO | MD_CAP_AGENT,
                              MD_CAP_VIDEO | MD_CAP_INPUT};
    MdStreamServer *server = md_stream_server_create("::1", 0);
    MD_CHECK(server != NULL);
    if (!server) return;
    MdStream *sender = md_stream_connect("::1", md_stream_server_port(server), 1000);
    MdStream *peer = md_stream_server_accept(server, 1000);
    MD_CHECK(sender && peer);
    if (!sender || !peer) goto done;
    ClientCtx ctx = {.stream = sender, .shown = {.w = 640, .h = 480, .pkt_seq = 7}};
    bool started = client_start_writer(&ctx, sender);
    MD_CHECK(started);
    if (!started) goto done;
    uint32_t sequence = 1;
    for (size_t i = 0; i < sizeof(grants) / sizeof(grants[0]); i++) {
        pthread_mutex_lock(&ctx.writer.mu);
        ctx.writer.caps = ctx.granted_caps = grants[i];
        pthread_mutex_unlock(&ctx.writer.mu);
        send_input(&ctx, MD_INPUT_EV_MOVE, 0, 20, 30, NULL, 0);
        send_input(&ctx, MD_INPUT_EV_BUTTON, 1, 20, 30, NULL, 0);
        send_input(&ctx, MD_INPUT_EV_WHEEL, 0, 0, 1, NULL, 0);
        send_input(&ctx, MD_INPUT_EV_KEY, 0, 0, 0, "a", 1);
        unsigned expected = (grants[i] & MD_CAP_INPUT) ? 4 : 0;
        MD_CHECK(client_send_control(&ctx, MD_PKT_PING, 0, NULL, 0));
        unsigned inputs = 0;
        for (;;) {
            MdPacketHeader hdr;
            uint8_t *payload = NULL;
            int rc = md_stream_recv(peer, &hdr, &payload, 1000);
            MD_CHECK(rc == 0);
            if (rc != 0) { free(payload); break; }
            MD_CHECK(hdr.sequence == sequence++);
            if (hdr.type == MD_PKT_PING) {
                MD_CHECK(hdr.payload_len == 0);
                free(payload);
                break;
            }
            MD_CHECK(hdr.type == MD_PKT_INPUT && hdr.payload_len > 0);
            inputs++;
            free(payload);
        }
        MD_CHECK(inputs == expected);
        MD_CHECK(md_stream_is_connected(sender) && md_stream_is_connected(peer));
    }
    client_stop_writer(&ctx);
done:
    md_stream_destroy(sender);
    md_stream_destroy(peer);
    md_stream_server_destroy(server);
}

/* Park the real writer after it has dequeued its first packet. Release the
 * gate before using the normal stream writer, including its real watchdog. */
static pthread_mutex_t write_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t write_gate_cv = PTHREAD_COND_INITIALIZER;
static bool hold_write, write_entered;

int md_stream_send_progress(MdStream *, uint8_t, uint32_t, const uint8_t *, uint32_t);
int test_client_send_progress(MdStream *stream, uint8_t type, uint32_t seq,
                              const uint8_t *data, uint32_t len) {
    pthread_mutex_lock(&write_gate_mu);
    if (hold_write) {
        write_entered = true;
        pthread_cond_broadcast(&write_gate_cv);
        while (hold_write) pthread_cond_wait(&write_gate_cv, &write_gate_mu);
    }
    pthread_mutex_unlock(&write_gate_mu);
    return md_stream_send_progress(stream, type, seq, data, len);
}

static void gate_write(bool hold) {
    pthread_mutex_lock(&write_gate_mu);
    hold_write = hold;
    if (hold) write_entered = false;
    pthread_cond_broadcast(&write_gate_cv);
    pthread_mutex_unlock(&write_gate_mu);
}

static void wait_for_gated_writer(void) {
    pthread_mutex_lock(&write_gate_mu);
    while (!write_entered) pthread_cond_wait(&write_gate_cv, &write_gate_mu);
    pthread_mutex_unlock(&write_gate_mu);
}

static bool send_motion_burst(ClientCtx *ctx, unsigned first) {
    for (unsigned i = first; i < first + 10000; i++) {
        /* Fail before saturation rather than parking the only thread that
         * can release the writer gate if coalescing regresses. */
        pthread_mutex_lock(&ctx->writer.mu);
        bool near_full = ctx->writer.control.count >= ctx->writer.control.capacity - 1;
        pthread_mutex_unlock(&ctx->writer.mu);
        if (near_full) { MD_CHECK(!near_full); return false; }
        ctx->shown = (FrameTag){640, 480, i};
        send_input(ctx, MD_INPUT_EV_MOVE, 0, i, 20, NULL, 0);
    }
    return true;
}

static void test_control_backpressure(bool stall) {
    MdStreamServer *server = md_stream_server_create("::1", 0);
    MD_CHECK(server);
    if (!server) return;
    MdStream *sender = md_stream_connect("::1", md_stream_server_port(server), 1000);
    MdStream *peer = md_stream_server_accept(server, 1000);
    ClientCtx ctx = {.stream = sender, .granted_caps = MD_CAP_INPUT | MD_CAP_CLIPBOARD};
    MD_CHECK(sender && peer);
    if (!sender || !peer) goto done;
    if (stall) {
        int small = 4096;
        MD_CHECK(!md_socket_setopt(md_stream_get_fd(sender), SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)));
        MD_CHECK(!md_socket_setopt(md_stream_get_fd(peer), SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)));
    }
    bool started = client_start_writer(&ctx, sender);
    MD_CHECK(started);
    if (!started) goto done;
    gate_write(true);
    bool queued = client_send_control(&ctx, MD_PKT_PING, 0, NULL, 0);
    MD_CHECK(queued);
    if (!queued) goto stop;
    wait_for_gated_writer();
    if (stall) {
        static const uint8_t clipboard[MD_CLIPBOARD_MAX_UTF8] = {1};
        for (unsigned i = 0; i < ctx.writer.control.capacity; i++)
            MD_CHECK(client_send_control(&ctx, MD_PKT_CLIPBOARD, MD_CAP_CLIPBOARD, clipboard, sizeof(clipboard)));
        MD_CHECK(md_stream_is_connected(sender));
        int64_t released = md_now_ms();
        gate_write(false);
        /* Never read from the peer. A full queue waits on the actual TCP
         * writer, which closes only after no socket progress for 2 seconds. */
        unsigned sent = 0;
        while (sent < ctx.writer.control.capacity &&
               client_send_control(&ctx, MD_PKT_CLIPBOARD, MD_CAP_CLIPBOARD, clipboard, sizeof(clipboard))) sent++;
        MD_CHECK(!md_stream_is_connected(sender));
        MD_CHECK(md_now_ms() - released >= MD_STREAM_WRITE_STALL_MS);
    } else {
        if (!send_motion_burst(&ctx, 1)) goto stop;
        pthread_mutex_lock(&ctx.writer.mu);
        bool coalesced = ctx.writer.control.count == 1 && md_stream_is_connected(sender);
        pthread_mutex_unlock(&ctx.writer.mu);
        MD_CHECK(coalesced);
        if (!coalesced) goto stop;
        send_input(&ctx, MD_INPUT_EV_BUTTON_DOWN, 1, 50, 20, NULL, 0);
        if (!send_motion_burst(&ctx, 10001)) goto stop;
        send_input(&ctx, MD_INPUT_EV_BUTTON_UP, 1, 60, 20, NULL, 0);
        if (!send_motion_burst(&ctx, 20001)) goto stop;
        pthread_mutex_lock(&ctx.writer.mu);
        coalesced = ctx.writer.control.count == 5 && md_stream_is_connected(sender);
        pthread_mutex_unlock(&ctx.writer.mu);
        MD_CHECK(coalesced);
        if (!coalesced) goto stop;
        const uint8_t clip[] = "clipboard";
        const uint8_t control[] = "{}";
        MD_CHECK(client_send_control(&ctx, MD_PKT_CLIPBOARD, MD_CAP_CLIPBOARD, clip, sizeof(clip) - 1));
        MD_CHECK(client_send_control(&ctx, MD_PKT_SESSION_CONTROL, 0, control, sizeof(control) - 1));
        gate_write(false);
        static const uint8_t kinds[] = {MD_INPUT_EV_MOVE, MD_INPUT_EV_BUTTON_DOWN,
            MD_INPUT_EV_MOVE, MD_INPUT_EV_BUTTON_UP, MD_INPUT_EV_MOVE};
        static const uint32_t tags[] = {10000, 10000, 20000, 20000, 30000};
        static const int16_t xs[] = {10000, 50, 20000, 60, 30000};
        for (unsigned i = 0; i < 8; i++) {
            MdPacketHeader hdr;
            uint8_t *payload = NULL;
            int rc = md_stream_recv(peer, &hdr, &payload, 1000);
            MD_CHECK(!rc);
            if (rc) break;
            MD_CHECK(hdr.sequence == i + 1);
            if (!i) MD_CHECK(hdr.type == MD_PKT_PING);
            else if (i <= 5) {
                uint8_t kind = 0, button;
                int16_t x = 0, y;
                uint16_t len, width, height;
                uint32_t tag = 0;
                const char *text;
                MD_CHECK(hdr.type == MD_PKT_INPUT && payload &&
                    !md_input_event_unpack(payload, hdr.payload_len, &kind, &button, &x, &y,
                                           &text, &len, &width, &height, &tag));
                MD_CHECK(kind == kinds[i - 1] && x == xs[i - 1] && tag == tags[i - 1]);
            } else if (i == 6) {
                MD_CHECK(hdr.type == MD_PKT_CLIPBOARD && hdr.payload_len == sizeof(clip) - 1 &&
                    payload && !memcmp(payload, clip, sizeof(clip) - 1));
            } else {
                MD_CHECK(hdr.type == MD_PKT_SESSION_CONTROL && hdr.payload_len == sizeof(control) - 1 &&
                    payload && !memcmp(payload, control, sizeof(control) - 1));
            }
            free(payload);
        }
    }
stop:
    gate_write(false);
    client_stop_writer(&ctx);
done:
    md_stream_destroy(peer);
    md_stream_destroy(sender);
    md_stream_server_destroy(server);
}

static void test_screenshot_early_terminal(void) {
    MdStreamServer *server = md_stream_server_create("::1", 0);
    MD_CHECK(server);
    if (!server) return;
    MdStream *stream = md_stream_connect("::1", md_stream_server_port(server), 1000);
    MdStream *peer = md_stream_server_accept(server, 1000);
    ClientCtx ctx = {.stream = stream, .granted_caps = MD_CAP_VIDEO,
        .granted_features = MD_FEATURE_SCREENSHOT};
    if (!stream || !peer || !client_start_writer(&ctx, stream)) {
        MD_CHECK(false);
        goto done;
    }

    client_request_screenshot(&ctx);
    MdPacketHeader header;
    uint8_t *body = NULL;
    MdFeatureFrame frame;
    bool started = !md_stream_recv(peer, &header, &body, 1000) && header.type == MD_PKT_FEATURE &&
        md_feature_decode(&frame, body, header.payload_len);
    free(body); body = NULL;
    MD_CHECK(started);
    if (!started) goto stop;
    MD_CHECK(frame.kind == MD_FEATURE_START && frame.feature == MD_WIRE_SCREENSHOT);

    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    const char *ready = "{\"status\":\"ready\",\"length\":70000}";
    MdFeatureFrame state = {.feature = frame.feature, .kind = MD_FEATURE_STATE,
        .operation_id = frame.operation_id, .body = (const uint8_t *)ready, .body_len = strlen(ready)};
    header = (MdPacketHeader){.type = MD_PKT_FEATURE,
        .payload_len = md_feature_encode(&state, wire, sizeof(wire))};
    client_handle_feature(&ctx, &header, wire);
    bool credited = !md_stream_recv(peer, &header, &body, 1000) &&
        md_feature_decode(&frame, body, header.payload_len);
    free(body); body = NULL;
    MD_CHECK(credited && frame.kind == MD_FEATURE_CREDIT && frame.value == MD_FEATURE_BYTE_WINDOW);

    const char *closed = "{\"status\":\"closed\"}";
    state.body = (const uint8_t *)closed;
    state.body_len = strlen(closed);
    header.payload_len = md_feature_encode(&state, wire, sizeof(wire));
    client_handle_feature(&ctx, &header, wire);
    MD_CHECK(!ctx.screenshot_op && !ctx.screenshot.png && md_stream_is_connected(stream));
    bool cancelled = !md_stream_recv(peer, &header, &body, 1000) &&
        md_feature_decode(&frame, body, header.payload_len);
    free(body);
    MD_CHECK(cancelled && frame.kind == MD_FEATURE_CANCEL && frame.operation_id == state.operation_id);
stop:
    client_stop_writer(&ctx);
done:
    md_stream_destroy(peer);
    md_stream_destroy(stream);
    md_stream_server_destroy(server);
}

static void test_feature_dispatch(bool negotiated) {
    MdStreamServer *server = md_stream_server_create("::1", 0);
    MD_CHECK(server);
    if (!server) return;
    MdStream *stream = md_stream_connect("::1", md_stream_server_port(server), 1000);
    MdStream *peer = md_stream_server_accept(server, 1000);
    ClientCtx ctx = {.stream = stream, .granted_caps = MD_CAP_VIDEO,
        .granted_features = negotiated ? MD_FEATURE_SCREENSHOT | MD_FEATURE_SHELL : 0};
    bool started = stream && peer && client_start_writer(&ctx, stream);
    MD_CHECK(started);
    if (started) {
        MdFeatureFrame frame = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_STATE,
            .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2};
        uint8_t wire[MD_FEATURE_HEADER_SIZE + 2];
        MdPacketHeader hdr = {.type = MD_PKT_FEATURE, .payload_len = md_feature_encode(&frame, wire, sizeof(wire))};
        if (negotiated) {
            pthread_mutex_lock(&ctx.writer.mu);
            ctx.writer.features = ctx.granted_features = MD_FEATURE_SHELL;
            pthread_mutex_unlock(&ctx.writer.mu);
            client_handle_feature(&ctx, &hdr, wire);
            MD_CHECK(md_stream_is_connected(stream));
            frame.feature = MD_WIRE_SHELL;
            MD_CHECK(md_feature_encode(&frame, wire, sizeof(wire)) == sizeof(wire));
            client_handle_feature(&ctx, &hdr, wire); /* never solicited this operation */
        } else {
            MD_CHECK(!md_stream_send(peer, hdr.type, 1, wire, hdr.payload_len));
            uint8_t *body = NULL;
            MD_CHECK(!md_stream_recv(stream, &hdr, &body, 1000) && hdr.type == MD_PKT_FEATURE);
            client_handle_feature(&ctx, &hdr, body); /* base-only/old host */
            free(body);
        }
        MD_CHECK(!md_stream_is_connected(stream));
        client_stop_writer(&ctx);
    }
    md_stream_destroy(peer);
    md_stream_destroy(stream);
    md_stream_server_destroy(server);
}

typedef struct {
    uint8_t kind[32], detail[32];
    int16_t x[32];
    char keys[32][16];
    size_t n;
} ViewerEvents;
static void record_viewer(void *data, uint8_t kind, uint8_t detail,
                          int16_t x, int16_t y, const char *name) {
    (void)y;
    ViewerEvents *r = data;
    if (r->n >= sizeof(r->kind)) return;
    size_t i = r->n++;
    r->kind[i] = kind; r->detail[i] = detail; r->x[i] = x;
    if (name) snprintf(r->keys[i], sizeof(r->keys[i]), "%s", name);
}

static void test_viewer_input(void) {
    static const struct { SDL_Scancode code; const char *name; } map[] = {
        {SDL_SCANCODE_MINUS,"-"}, {SDL_SCANCODE_EQUALS,"="},
        {SDL_SCANCODE_LEFTBRACKET,"["}, {SDL_SCANCODE_RIGHTBRACKET,"]"},
        {SDL_SCANCODE_BACKSLASH,"\\"}, {SDL_SCANCODE_SEMICOLON,";"},
        {SDL_SCANCODE_APOSTROPHE,"'"}, {SDL_SCANCODE_GRAVE,"`"},
        {SDL_SCANCODE_COMMA,","}, {SDL_SCANCODE_PERIOD,"."}, {SDL_SCANCODE_SLASH,"/"},
        {SDL_SCANCODE_SPACE,"space"}, {SDL_SCANCODE_KP_ENTER,"kpenter"},
        {SDL_SCANCODE_LCTRL,"lctrl"}, {SDL_SCANCODE_RCTRL,"rctrl"},
        {SDL_SCANCODE_LSHIFT,"lshift"}, {SDL_SCANCODE_RSHIFT,"rshift"},
        {SDL_SCANCODE_LALT,"lalt"}, {SDL_SCANCODE_RALT,"ralt"},
        {SDL_SCANCODE_LGUI,"lsuper"}, {SDL_SCANCODE_RGUI,"rsuper"},
    };
    for (size_t i = 0; i < sizeof(map)/sizeof(*map); i++) {
        const char *name = md_viewer_us_key(map[i].code);
        MD_CHECK(name && !strcmp(name, map[i].name) && md_input_keysym_from_name(name));
    }
    for (int i = SDL_SCANCODE_A; i <= SDL_SCANCODE_Z; i++) {
        const char *name = md_viewer_us_key((SDL_Scancode)i);
        MD_CHECK(name && name[0] == 'a' + i - SDL_SCANCODE_A && !name[1]);
    }
    for (int i = SDL_SCANCODE_1; i <= SDL_SCANCODE_0; i++) {
        const char *name = md_viewer_us_key((SDL_Scancode)i);
        MD_CHECK(name && name[0] == "1234567890"[i - SDL_SCANCODE_1] && !name[1]);
    }
    for (int i = 0; i < SDL_NUM_SCANCODES; i++) {
        const char *name = md_viewer_us_key((SDL_Scancode)i);
        MD_CHECK(!name || md_input_keysym_from_name(name));
    }
    MD_CHECK(!md_viewer_us_key(SDL_SCANCODE_UNKNOWN));
    MD_CHECK(!md_viewer_us_key(SDL_SCANCODE_F1) && !md_viewer_us_key(SDL_SCANCODE_ESCAPE));

    MdViewerInput s = {0};
    ViewerEvents r = {0};
    SDL_Event key = {.key = {.type = SDL_KEYDOWN, .keysym.scancode = SDL_SCANCODE_LSHIFT}};
    SDL_Event mouse = {.button = {.type = SDL_MOUSEBUTTONDOWN, .button = SDL_BUTTON_LEFT}};
    SDL_Event motion = {.type = SDL_MOUSEMOTION};
    SDL_Event leave = {.window = {.type = SDL_WINDOWEVENT, .event = SDL_WINDOWEVENT_LEAVE}};
    SDL_Event focus = {.window = {.type = SDL_WINDOWEVENT, .event = SDL_WINDOWEVENT_FOCUS_LOST}};
#define FEED(ev, edges, mb, kb, x, mods) \
    md_viewer_input_event(&s, &(ev), edges, mb, kb, x, x, mods, record_viewer, &r)
    FEED(key, true, false, false, -1, 0);
    key.key.repeat = 1;
    FEED(key, true, false, false, -1, 0); /* held modifiers do not repeat */
    FEED(mouse, true, false, false, 12, 0);
    FEED(motion, true, false, false, 22, 0);
    FEED(leave, true, false, false, -1, 0);
    FEED(focus, true, false, false, -1, 0);
    key.key.repeat = 1;
    FEED(key, true, false, false, -1, 0); /* repeat after focus loss */
    mouse.type = SDL_MOUSEBUTTONUP;
    FEED(mouse, true, false, false, 98, 0); /* orphan up */
    const uint8_t drag[] = {MD_INPUT_EV_KEY_DOWN, MD_INPUT_EV_BUTTON_DOWN,
        MD_INPUT_EV_MOVE, MD_INPUT_EV_BUTTON_UP, MD_INPUT_EV_KEY_UP};
    MD_CHECK(r.n == sizeof(drag) && !memcmp(r.kind, drag, sizeof(drag)));
    MD_CHECK(r.x[3] == -1 && !strcmp(r.keys[0], "lshift") && !strcmp(r.keys[4], "lshift"));
    mouse.type = SDL_MOUSEBUTTONDOWN;
    FEED(mouse, true, false, false, 30, 0);
    FEED(motion, true, true, false, 44, 0); /* overlay capture cancels pointer */
    MD_CHECK(r.n == 7 && r.kind[6] == MD_INPUT_EV_BUTTON_UP && r.x[6] == -1);
    key.key.repeat = 0;
    key.key.keysym.scancode = SDL_SCANCODE_MINUS;
    key.key.keysym.sym = SDLK_MINUS;
    FEED(key, true, false, false, -1, 0);
    key.key.repeat = 1;
    FEED(key, true, false, false, -1, 0);
    FEED(key, true, false, false, -1, 0);
    FEED(motion, true, false, true, -1, 0); /* overlay takes keyboard */
    FEED(key, true, false, false, -1, 0);
    const uint8_t repeats[] = {MD_INPUT_EV_KEY_DOWN, MD_INPUT_EV_KEY_REPEAT,
                               MD_INPUT_EV_KEY_REPEAT, MD_INPUT_EV_KEY_UP};
    MD_CHECK(r.n == 7 + sizeof(repeats) && !memcmp(r.kind + 7, repeats, sizeof(repeats)));
    for (unsigned i = 7; i < r.n; i++) MD_CHECK(!strcmp(r.keys[i], "-"));

    r.n = 0;
    key.key.repeat = 0;
    FEED(key, true, false, false, -1, 0);
    key.type = SDL_KEYUP;
    FEED(key, true, false, false, -1, 0);
    key.type = SDL_KEYDOWN;
    key.key.repeat = 1;
    FEED(key, true, false, false, -1, 0);
    MD_CHECK(r.n == 2 && r.kind[1] == MD_INPUT_EV_KEY_UP);

    r.n = 0;
    key.key.repeat = 0;
    FEED(key, true, false, false, -1, 0);
    FEED(focus, true, false, false, -1, 0);
    key.key.repeat = 1;
    FEED(key, true, false, false, -1, 0);
    MD_CHECK(r.n == 2 && r.kind[1] == MD_INPUT_EV_KEY_UP);

    r.n = 0;
    FEED(mouse, false, false, false, 34, 0);
    mouse.type = SDL_MOUSEBUTTONUP;
    FEED(mouse, false, false, false, 35, 0);
    FEED(key, false, false, false, -1, 2);
    MD_CHECK(r.n == 2 && r.kind[0] == MD_INPUT_EV_BUTTON && r.kind[1] == MD_INPUT_EV_KEY);
    MD_CHECK(r.detail[1] == 2 && !strcmp(r.keys[1], "-"));
#undef FEED
}

static void test_wire_edges(void) {
    for (uint8_t kind = MD_INPUT_EV_BUTTON_DOWN; kind <= MD_INPUT_EV_KEY_UP; kind++) {
        const bool button = kind <= MD_INPUT_EV_BUTTON_UP;
        uint8_t buf[MD_INPUT_EVENT_MAX_LEN];
        size_t n = md_input_event_pack(buf, sizeof(buf), kind, button ? 3 : 0, -1, 511,
                                       button ? NULL : "rctrl", button ? 0 : 5, 640, 480, 0x12345678);
        uint8_t k, b; int16_t x, y; const char *text;
        uint16_t len, w, h; uint32_t seq;
        MD_CHECK(n == (button ? 16 : 21) && buf[0] == kind && buf[1] == (button ? 3 : 0) &&
                 buf[2] == 255 && buf[3] == 255 && buf[n-4] == 0x78 && buf[n-1] == 0x12);
        MD_CHECK(md_input_event_unpack(buf,n-1,&k,&b,&x,&y,&text,&len,&w,&h,&seq) < 0);
        MD_CHECK(!md_input_event_unpack(buf,n,&k,&b,&x,&y,&text,&len,&w,&h,&seq));
        MD_CHECK(k == kind && b == (button ? 3 : 0) && x == -1 && y == 511 &&
                 w == 640 && h == 480 && seq == 0x12345678);
        MD_CHECK(button ? (text == NULL && len == 0) : (len == 5 && !memcmp(text,"rctrl",5)));
    }
}

static void test_tls_acceptance_gate(void) {
    fake_ms = 100000;
    for (unsigned supported = 0; supported < 3; supported++) {
        ClientCtx ctx = {0};
        snprintf(ctx.expected_host_pk, sizeof(ctx.expected_host_pk), "%s", host_pk);
        MD_CHECK(md_session_request_prepare(&ctx.pending_req, time(NULL), 30) == 0);
        ctx.pending_req.capabilities = MD_CAP_VIDEO;
        ctx.request_pending = 1;
        ctx.answer_deadline_ms = fake_ms + (supported == 2 ? 0 : 1);
        MdSessionAccept acc = {.session_id = "tls-session", .granted = MD_CAP_VIDEO};
        memcpy(acc.request_id, ctx.pending_req.request_id, sizeof(acc.request_id));
        memset(acc.stream_token, 'a', 64);
        if (supported) memset(acc.tls_cert_sha256, 'b', 64);
        char *json = md_session_accept_to_json(&acc);
        MdNostrDmInfo info = {.live = true, .rumor_created_at = ctx.pending_req.issued_at};
        if (supported == 2) {
            on_client_request_result(ctx.pending_req.request_id, true, &ctx); /* late OK */
            on_session_dm(host_pk, json, &info, &ctx);
            MD_CHECK(ctx.answer_deadline_ms == fake_ms && !ctx.session_accepted);
            MD_CHECK(!ctx.route_deadline_ms && !ctx.stream_token[0]);
            free(json);
            continue;
        }
        on_session_dm(host_pk, json, &info, &ctx); /* no publish callback */
        MD_CHECK(ctx.session_accepted == (supported ? 1 : -1));
        if (supported) MD_CHECK(ctx.route_deadline_ms == fake_ms + 10000);
        MD_CHECK(!ctx.request_pending);
        if (supported) MD_CHECK(!strcmp(ctx.tls_cert_sha256, acc.tls_cert_sha256));
        else MD_CHECK(!ctx.stream_token[0] && strstr(ctx.connection_status, "TLS 1.3"));
        free(json);
        reset_session_accept_state(&ctx);
        MD_CHECK(!ctx.tls_cert_sha256[0] && !ctx.stream_token[0]);
    }
    fake_ms = 0;
}

static void test_startup_continuation(void) {
    ClientCtx ctx = {0};
    strcpy(ctx.expected_host_pk, host_pk);
    fake_ms = ctx.request_started_ms = 100000;
    ctx.answer_deadline_ms = fake_ms + 10000;
    ctx.request_pending = true;
    ctx.pending_req.startup_wait = true;
    ctx.pending_req.capabilities = MD_CAP_VIDEO;
    MD_CHECK(!md_session_request_prepare(&ctx.pending_req, 1000, 10));
    MdSessionPending pending = {.startup_until = 1150};
    strcpy(pending.request_id, ctx.pending_req.request_id);
    char *interim = md_session_pending_to_json(&pending);
    MdNostrDmInfo info = {.live = false, .rumor_created_at = 1002};
    on_session_dm(host_pk, interim, &info, &ctx);
    MD_CHECK(!ctx.startup_until); /* history cannot arm a wait */
    info.live = true;
    on_session_dm("wrong-host", interim, &info, &ctx);
    MD_CHECK(!ctx.startup_until);
    on_session_dm(host_pk, interim, &info, &ctx);
    MD_CHECK(ctx.startup_until == 1150 && ctx.answer_deadline_ms == 250000);
    fake_ms += 30000;
    on_session_dm(host_pk, interim, &info, &ctx);
    MD_CHECK(ctx.answer_deadline_ms == 250000); /* duplicate cannot extend */
    MdSessionAccept acc = {.session_id = "session", .granted = MD_CAP_VIDEO};
    strcpy(acc.request_id, pending.request_id);
    memset(acc.stream_token, 'a', 64);
    memset(acc.tls_cert_sha256, 'b', 64);
    char *json = md_session_accept_to_json(&acc);
    info.rumor_created_at = 1030;
    on_session_dm(host_pk, json, &info, &ctx);
    MD_CHECK(!ctx.session_accepted); /* late legacy reply lacks exact continuation */
    free(json);
    acc.startup_until = pending.startup_until;
    json = md_session_accept_to_json(&acc);
    on_session_dm(host_pk, json, &info, &ctx);
    MD_CHECK(ctx.session_accepted == 1);
    free(json);
    free(interim);
    reset_session_accept_state(&ctx);
    fake_ms = 0;
}

static uint32_t lowest(uint32_t range) { MD_CHECK(range > 1); return 0; }
static uint32_t highest(uint32_t range) { MD_CHECK(range > 1); return range - 1; }

static void test_attempt_policy(void) {
    MD_CHECK(md_client_answer_budget(5000) == 10000);
    MD_CHECK(md_client_answer_budget(90001) == 180000);
    MD_CHECK(md_client_answer_budget(UINT32_MAX) == 180000);
    uint64_t deadline = md_client_route_deadline(20000, 19999);
    MD_CHECK(deadline == 29999);
    MD_CHECK(md_client_route_deadline(20000, 20000) == 0);
    MD_CHECK(md_client_budget_left(deadline, 19999, MD_CLIENT_DIAL_MS) == 1000);
    MD_CHECK(md_client_budget_left(deadline, 22000, MD_CLIENT_ROUTE_MS) == 7999);
    MD_CHECK(md_client_budget_left(deadline, 22000, MD_SESSION_BIND_TIMEOUT_MS) == 5000);
    MD_CHECK(md_client_budget_left(deadline, 28000, MD_SESSION_BIND_TIMEOUT_MS) == 1999);
    MD_CHECK(md_client_budget_left(deadline, 29999, MD_SESSION_BIND_TIMEOUT_MS) == 0);
    uint32_t lo = MD_CLIENT_RETRY_FIRST_MS, hi = MD_CLIENT_RETRY_FIRST_MS;
    const uint32_t bounds[] = {500, 1000, 2000, 4000, 8000, 10000, 10000};
    for (size_t i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
        MD_CHECK(md_client_retry_delay(&lo, lowest) == bounds[i] / 2);
        MD_CHECK(md_client_retry_delay(&hi, highest) == bounds[i]);
    }
}

static void test_quick_connect_cancel(void) {
    ClientCtx ctx = {.quick_cancel = md_signer_cancel_new(), .switch_cancel = md_signer_cancel_new(),
                     .quick_hosts = json_array()};
    MD_CHECK(ctx.quick_cancel && ctx.switch_cancel && ctx.quick_hosts);
    cancel_client_connect(&ctx);
    MD_CHECK(md_signer_cancelled(ctx.quick_cancel) && md_signer_cancelled(ctx.switch_cancel));
    MdIdentity identity;
    char *npub = NULL;
    MD_CHECK(resolve_client_peer("desk@example.org", NULL, &identity, &npub, &ctx) == MD_RESOLVE_CANCELLED);
    MD_CHECK(!npub && !identity.pubkey[0]);
    close_quick_hosts(&ctx);
    MD_CHECK(!ctx.quick_hosts);
    md_signer_cancel_free(ctx.quick_cancel);
    md_signer_cancel_free(ctx.switch_cancel);
    PASS("quick-connect cancellation drains cache work and stops alias resolution");
}

#ifdef __linux__
/* Headless half of the launch fixture. Drive the production selection and
 * switch worker boundary with the real private-channel watcher. */
static void test_managed_switch_handoff(void) {
    int fd[2];
    MD_CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fd));
    launch_fd = fd[1];
    g_shutdown_ch = go_channel_create(1);
    MD_CHECK(g_shutdown_ch);
    pthread_t watcher;
    MD_CHECK(!pthread_create(&watcher, NULL, watch_launch, NULL));
    MD_CHECK(launch_handoff());
    MdLaunchMessage message;
    MD_CHECK(md_managed_launch_message_read(fd[0], &message, false) == 1 && message == MD_LAUNCH_CONNECTED);

    const char key[65] = "f9308a019258c31049344f85f89d5229b531c845836f99b08601f113bce036f9";
    ClientCtx ctx = {.connecting = true, .quick_configured = true, .quick_hosts = json_array()};
    MD_CHECK(ctx.quick_hosts);
    MD_CHECK(!client_select_host(&ctx, key));
    MD_CHECK(!ctx.switch_requested && !ctx.paused && !ctx.quick_target[0]);
    ctx.connecting = false;
    MD_CHECK(client_select_host(&ctx, key));
    MD_CHECK(ctx.switch_requested && ctx.paused && !strcmp(ctx.quick_target, key));
    close_quick_hosts(&ctx);
    MdIdentity identity = {0};
    char *npub = NULL;
    MdNostr *bridge = NULL;
    ClientPeerSwitch peer = {.bridge = &bridge, .identity = &identity, .npub = &npub};
    /* No bound cache in this seam: retry reaches the same switch boundary
     * but neither attempt can continue past lookup into signaling. */
    MD_CHECK(!prepare_switched_peer(&ctx, &peer));
    MD_CHECK(md_managed_launch_message_read(fd[0], &message, false) == 1 && message == MD_LAUNCH_ENDED);
    MD_CHECK(!prepare_switched_peer(&ctx, &peer));
    launch_status(MD_LAUNCH_FIPS);
    launch_status(MD_LAUNCH_FAILED);
    MD_CHECK(md_managed_launch_message_read(fd[0], &message, true) == -1 && errno == EAGAIN);
    MD_CHECK(md_managed_launch_message_write(fd[0], MD_LAUNCH_DISCONNECT));
    MD_CHECK(!shutdown(fd[0], SHUT_WR));
    MD_CHECK(!pthread_join(watcher, NULL));
    MD_CHECK(g_running && !launch_cancelled);
    close(fd[0]);
    close(fd[1]);
    go_channel_unref(g_shutdown_ch);
    g_shutdown_ch = NULL;
    PASS("managed switch ends the original handoff exactly once and fences stale manager commands");
}
#endif

#ifdef MD_HAVE_CLIENT_AUDIO
static void test_audio_revision_keeps_latest_video(void) {
    ClientCtx ctx = {0};
    AVFrame *due = av_frame_alloc();
    AVFrame *old = av_frame_alloc();
    AVFrame *latest = av_frame_alloc();
    MD_CHECK(due && old && latest);
    ready_video(&ctx, due, 10);
    ctx.held_video[0].frame = old;
    ctx.held_video[0].stamp = 20;
    ctx.held_video[1].frame = latest;
    ctx.held_video[1].stamp = 30;
    ctx.held_count = 2;
    ctx.incoming_stamp = 40;
    ctx.video_clock[0].stamp = 40;

    reset_audio_video_clock(&ctx);
    MD_CHECK(ctx.ready_video == latest && ctx.ready_stamp == 30);
    MD_CHECK(!ctx.held_count && !ctx.held_video[0].frame && !ctx.held_video[1].frame);
    MD_CHECK(!ctx.incoming_stamp && !ctx.video_clock[0].stamp);
    reset_audio_video_clock(&ctx);
    MD_CHECK(ctx.ready_video == latest && ctx.ready_stamp == 30);
    av_frame_free(&ctx.ready_video);
}
#endif

int main(int argc, char **argv) {
#ifdef MD_HAVE_CLIENT_AUDIO
    test_audio_revision_keeps_latest_video();
#endif
#ifdef __linux__
    if (argc == 2 && !strcmp(argv[1], "--managed-switch")) {
        test_managed_switch_handoff();
        return md_test_report();
    }
#else
    (void)argc; (void)argv;
#endif
    test_quick_connect_cancel();
    test_startup_continuation();
    test_tls_acceptance_gate();
    test_attempt_policy();
    test_input_grants();
    test_control_backpressure(false);
    test_control_backpressure(true);
    test_screenshot_early_terminal();
    test_feature_dispatch(true);
    test_feature_dispatch(false);
    test_viewer_input();
    test_wire_edges();
    const char *reasons[] = {"capture_unavailable", "capture_no_frame", "desktop_locked",
                             "request_refused", "tls_required"};
    for (unsigned i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        ClientCtx ctx = {0};
        snprintf(ctx.expected_host_pk, sizeof(ctx.expected_host_pk), "%s", host_pk);
        ctx.session_ch = go_channel_create(1);
        publishing_ctx = &ctx;
        refusal_reason = reasons[i];
        MdSessionRequest out = {0};
        fake_ms = 100000;
        MD_CHECK(negotiate_session((MdNostr *)(uintptr_t)1, &ctx, host_pk, 10000, &out) < 0);
        fake_ms = 0;
        MD_CHECK(ctx.session_accepted == CLIENT_NEGOTIATION_REFUSED && !ctx.stream_token[0] && !ctx.granted_caps);
        MD_CHECK(ctx.connection_status && strstr(ctx.connection_status, "host"));
        if (!strcmp(refusal_reason, "capture_unavailable"))
            MD_CHECK(strstr(ctx.connection_status, "authorize screen sharing"));
        if (!strcmp(refusal_reason, "capture_no_frame"))
            MD_CHECK(strstr(ctx.connection_status, "delivered no first frame") &&
                     !strstr(ctx.connection_status, "authorize"));
        if (!strcmp(refusal_reason, "desktop_locked"))
            MD_CHECK(strstr(ctx.connection_status, "desktop is locked"));
        pthread_mutex_lock(&g_negotiation_mu);
        reset_session_accept_state(&ctx);
        pthread_mutex_unlock(&g_negotiation_mu);
        MD_CHECK(!ctx.session_accepted && ctx.recovery.end_reason == MD_CLIENT_END_REFUSED);
        if (!strcmp(refusal_reason, "request_refused")) {
            ctx.has_bound = true;
            ctx.recovery.end_reason = MD_CLIENT_END_NONE;
            MD_CHECK(negotiate_session((MdNostr *)(uintptr_t)1, &ctx, host_pk, 10000, &out) ==
                     CLIENT_NEGOTIATION_LEGACY_REFUSED);
            MD_CHECK(ctx.recovery.end_reason == MD_CLIENT_END_NONE);
        }
        go_channel_close(ctx.session_ch);
        go_channel_unref(ctx.session_ch);
    }
#ifndef _WIN32
    test_pending_shutdown();
    test_fips_retry();
#endif
    test_bind_cancel();
    test_overlay_controls();
    return md_test_report();
}
