#include "md_socket.h"
#include "log.h"
/* Private loopback tests of real host admission/capture/dispatch. No desktop. */
#define main md_host_main_not_run
#define md_agent_tree_start test_tree_start
#define md_agent_action_update test_action
#define md_input_mouse_move test_move
#define md_nostr_send_session_reply test_publish
#define md_agent_create test_create_agent
#define md_input_create test_input_create
#define md_capture_create test_capture_create
#define md_encoder_set_quality test_set_quality
#define md_cond_timedwait_until test_control_wait
#define md_stream_send_progress test_send_progress
#define md_a11y_create test_host_a11y_create
#define md_mcp_bridge_run_supervised test_host_mcp_run
#ifdef MD_HAVE_AUDIO_PIPEWIRE
#define host_audio_pipewire_start test_audio_pipewire_start
#endif
#include "../src/host/main.c"
#undef md_a11y_create
#undef md_mcp_bridge_run_supervised
#ifdef MD_HAVE_AUDIO_PIPEWIRE
#undef host_audio_pipewire_start
bool host_audio_pipewire_start(HostServices *);
#endif
#include "../src/host/capture_owner.c" /* share the fixture's md_capture_create */
#undef main
#ifdef MD_HAVE_SCREENSHOT
#include "../src/client/viewer_screenshot.h"
#include <png.h>
#endif
#undef md_nostr_send_session_reply
#undef md_agent_create
#undef md_input_create
#undef md_capture_create
#undef md_encoder_set_quality
#undef md_cond_timedwait_until
#undef md_stream_send_progress
#include "md_test.h"
#include <openssl/evp.h>
#include "md_mcp_fixture.h"
#include "decode.h"
/* nostr.h's prototype was renamed by the macro above; restore the real one. */
int md_nostr_send_session_reply(MdNostr *n, const char *peer, const char *json, int64_t expires_at);
#ifdef MD_TEST_INBOX_LOOPBACK
bool md_test_inbox_loopback;
#endif

int md_stream_send_progress(MdStream *, uint8_t, uint32_t, const uint8_t *, uint32_t);
static bool track_slow_write;
static int64_t longest_video_write_ms;
int test_send_progress(MdStream *stream, uint8_t type, uint32_t seq, const uint8_t *data, uint32_t len) {
    int64_t start = md_now_ms();
    int rc = md_stream_send_progress(stream, type, seq, data, len);
    if (track_slow_write && type == MD_PKT_VIDEO_FRAME) {
        int saved = errno;
        int64_t duration = md_now_ms() - start;
        fprintf(stderr, "slow-link writer: frame %u rc=%d errno=%d elapsed=%lld ms\n",
                seq, rc, rc ? saved : 0, (long long)duration);
        if (!rc && duration > longest_video_write_ms) longest_video_write_ms = duration;
        errno = saved;
    }
    return rc;
}

MdAgent *md_agent_create(const MdAgentConfig *cfg);
MdInput *md_input_create(const MdInputConfig *cfg);
#ifndef _WIN32
static unsigned input_creates; /* read by the POSIX-only no-accessibility MCP test */
#endif
MdInput *test_input_create(const MdInputConfig *cfg) {
#ifndef _WIN32
    input_creates++;
#endif
    return md_input_create(cfg);
}
static bool fail_quality, stop_control_wait;
int md_cond_timedwait_until(pthread_cond_t *,pthread_mutex_t *,uint64_t);
int test_control_wait(pthread_cond_t *cv,pthread_mutex_t *mu,uint64_t deadline) {
    if (stop_control_wait) { atomic_store(&g_running,false); return 0; }
    return md_cond_timedwait_until(cv,mu,deadline);
}
int md_encoder_set_quality(MdEncoder *e,uint32_t w,uint32_t h,uint32_t fps,uint32_t br);
int test_set_quality(MdEncoder *e,uint32_t w,uint32_t h,uint32_t fps,uint32_t br) {
    return fail_quality ? -1 : md_encoder_set_quality(e,w,h,fps,br);
}
static bool fake_output_capture, fail_output_capture;
static bool cohost_fixture;

#ifndef _WIN32
#include "capture_sck_audio.h"
#include <math.h>
/* --stream-fixture (md-ky28): the real host serving a busy stream, as a
 * mirrored desktop does: a 60 fps capture whose content always changes and,
 * when the policy enables audio, a 20 ms tone block delivered the way the
 * native source delivers it (ScreenCaptureKit's audio output on macOS, an
 * armed endpoint elsewhere). The device clock runs on absolute deadlines. */
static bool stream_fixture;
static unsigned stream_fixture_w = 640, stream_fixture_h = 360;
static bool stream_fixture_static;
#define STREAM_FIXTURE_FRAME_NS UINT64_C(16666667)
#define STREAM_FIXTURE_BLOCK 960u /* 20 ms at 48 kHz */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t thread;
    bool started, stop;
    const MdSckAudioSource *sck;
    HostAudio *audio;
    uint64_t generation;
} stream_audio;

static void *stream_fixture_audio_main(void *arg) {
    (void)arg;
    static float pcm[STREAM_FIXTURE_BLOCK * 2];
    uint64_t next = md_monotonic_ns(), sample = 0;
    pthread_mutex_lock(&stream_audio.mu);
    while (!stream_audio.stop) {
        next += UINT64_C(20000000);
        while (!stream_audio.stop && md_monotonic_ns() < next)
            md_cond_timedwait_until(&stream_audio.cv, &stream_audio.mu, next);
        if (stream_audio.stop) break;
        pthread_mutex_unlock(&stream_audio.mu);
        for (unsigned i = 0; i < STREAM_FIXTURE_BLOCK; i++, sample++)
            pcm[2 * i] = pcm[2 * i + 1] = 0.2f * sinf((float)(sample % 48000u) * 0.0575958653f); /* 440 Hz */
        uint64_t ns = md_capture_clock_ns();
        if (stream_audio.sck) {
            const float *const planes[2] = {pcm, NULL};
            if (stream_audio.sck->demand(stream_audio.sck->data))
                stream_audio.sck->pcm(stream_audio.sck->data, 48000, 2, false, planes,
                                      STREAM_FIXTURE_BLOCK, ns);
        } else if (host_audio_demand(stream_audio.audio, stream_audio.generation)) {
            HostAudioPcm block = {
                .format = {48000, 2, HOST_AUDIO_FL_FR, HOST_AUDIO_F32, false},
                .planes = {pcm, NULL}, .frames = STREAM_FIXTURE_BLOCK, .capture_ns = ns,
            };
            host_audio_push(stream_audio.audio, stream_audio.generation, &block);
        }
        pthread_mutex_lock(&stream_audio.mu);
    }
    pthread_mutex_unlock(&stream_audio.mu);
    return NULL;
}

static void stream_fixture_audio_start(const MdSckAudioSource *sck, HostAudio *audio, uint64_t generation) {
    if (stream_audio.started) return;
    stream_audio.sck = sck;
    stream_audio.audio = audio;
    stream_audio.generation = generation;
    stream_audio.stop = false;
    MD_CHECK(!pthread_mutex_init(&stream_audio.mu, NULL));
    MD_CHECK(!md_cond_init_monotonic(&stream_audio.cv));
    MD_CHECK(!pthread_create(&stream_audio.thread, NULL, stream_fixture_audio_main, NULL));
    stream_audio.started = true;
    puts("fixture: synthetic audio source armed");
}

/* Capture stops before the audio service is destroyed. */
static void stream_fixture_audio_stop(void) {
    if (!stream_audio.started) return;
    pthread_mutex_lock(&stream_audio.mu);
    stream_audio.stop = true;
    pthread_cond_signal(&stream_audio.cv);
    pthread_mutex_unlock(&stream_audio.mu);
    pthread_join(stream_audio.thread, NULL);
    pthread_cond_destroy(&stream_audio.cv);
    pthread_mutex_destroy(&stream_audio.mu);
    stream_audio.started = false;
}

static int stream_fixture_frame(MdCaptureCtx *c, MdFrame *f, uint32_t timeout) {
    static uint8_t pixels[2560u * 1440u * 4];
    const size_t size = (size_t)stream_fixture_w * stream_fixture_h * 4;
    static uint64_t next;
    static uint32_t seq, noise = 2463534242u;
    uint64_t now = md_monotonic_ns();
    if (!next) next = now;
    if (next > now) {
        uint64_t wait_ms = (next - now + 999999) / 1000000;
        if (wait_ms > timeout) {
            poll(NULL, 0, (int)timeout);
            return MD_CAPTURE_IDLE;
        }
        poll(NULL, 0, (int)wait_ms);
    }
    next += STREAM_FIXTURE_FRAME_NS;
    seq++;
    /* A moving block of noise on a flat background: every frame codes to a
     * real, changing packet, as a mirrored desktop does. */
    if (!stream_fixture_static || seq % 60u == 1u) {
        memset(pixels, 40, size);
        unsigned bx = (seq * 7u) % (stream_fixture_w - 160u), by = (seq * 3u) % (stream_fixture_h - 120u);
        for (unsigned y = by; y < by + 120u; y++)
            for (unsigned x = bx; x < bx + 160u; x++) {
                noise ^= noise << 13; noise ^= noise >> 17; noise ^= noise << 5;
                uint8_t *px = pixels + ((size_t)y * stream_fixture_w + x) * 4;
                px[0] = (uint8_t)noise; px[1] = (uint8_t)(noise >> 8); px[2] = (uint8_t)(noise >> 16); px[3] = 255;
            }
    }
    c->width = stream_fixture_w;
    c->height = stream_fixture_h;
    c->output_rect = (MdCaptureRect){0, 0, stream_fixture_w, stream_fixture_h};
    *f = (MdFrame){.width = stream_fixture_w, .height = stream_fixture_h, .stride = stream_fixture_w * 4,
        .data = pixels, .data_size = size, .buf_type = MD_BUF_CPU,
        .format = MD_PIX_CAPTURE_BGRA, .seq = seq, .timestamp_ns = md_capture_clock_ns()};
    return 0;
}

#ifdef MD_HAVE_AUDIO_PIPEWIRE
bool test_audio_pipewire_start(HostServices *s) {
    if (!stream_fixture) return host_audio_pipewire_start(s);
    uint64_t generation;
    HostAudio *audio = host_audio_arm(s, s->policy->audio_source, &generation);
    if (audio) stream_fixture_audio_start(NULL, audio, generation);
    return audio != NULL;
}
#endif
#endif
#ifndef _WIN32
static bool consent_fixture; /* --consent-host-fixture reads synthetic consent from stdin */
static int capture_failure_fd = -1;
static unsigned cohost_capture_creates, cohost_frames;
static pthread_t cohost_arming_thread;
#endif
static bool mcp_capture_failure_test, mcp_capture_attempted;
static MdCaptureCtx *injected_capture; /* transferred to the owner by the next create */
MdCaptureCtx *md_capture_create(const MdCaptureConfig *cfg);
static int output_start(MdCaptureCtx *c) {
#ifndef _WIN32
#ifdef __APPLE__
    /* ScreenCaptureKit's audio output; Linux arms through test_audio_pipewire_start. */
    if (stream_fixture && c->config.sck_audio) stream_fixture_audio_start(c->config.sck_audio, NULL, 0);
#endif
    if (cohost_fixture) {
        if (!c->config.no_interaction || !c->config.unattended) return MD_CAPTURE_INTERACTION_REQUIRED;
        cohost_arming_thread = pthread_self();
        puts("fixture: locally armed without prompting");
    }
    if (consent_fixture) {
        puts("fixture: awaiting synthetic consent");
        struct pollfd fd = {.fd = STDIN_FILENO, .events = POLLIN};
        int rc = poll(&fd, 1, (int)md_capture_consent_timeout_ms(&c->config));
        char byte = 0;
        if (rc == 0) return MD_CAPTURE_CONSENT_TIMEOUT;
        if (rc < 0 || read(STDIN_FILENO, &byte, 1) != 1 || byte != 'y')
            return MD_CAPTURE_CONSENT_REFUSED;
    }
#endif
    c->active = true;
    return 0;
}
static int output_frame(MdCaptureCtx *c,MdFrame *f,uint32_t timeout) {
    uint32_t seq = 0;
#ifndef _WIN32
    if (stream_fixture) return stream_fixture_frame(c, f, timeout);
    if (cohost_fixture && cohost_frames < 2) {
        seq = ++cohost_frames;
        if ((seq == 1) != pthread_equal(cohost_arming_thread, pthread_self())) abort();
    } else if (cohost_fixture) {
        struct pollfd fd = { .fd = capture_failure_fd, .events = POLLIN };
        int rc = poll(&fd, 1, (int)timeout);
        if (rc <= 0) return MD_CAPTURE_IDLE;
        /* A non-CPU native frame is unusable by the CPU capture owner. */
        *f = (MdFrame){ .buf_type = MD_BUF_DMABUF };
        return 0;
    }
#endif
    (void)timeout; static uint8_t pixels[64*64*4]; memset(pixels,seq == 2 ? 69 : 123,sizeof(pixels));
    c->width=c->height=64;
    c->output_rect=(MdCaptureRect){c->config.output && !strcmp(c->config.output,"id:2") ? 640 : 0,0,640,360};
    *f=(MdFrame){.width=64,.height=64,.stride=256,.data=pixels,.data_size=sizeof(pixels),
        .buf_type=MD_BUF_CPU,.format=MD_PIX_CAPTURE_BGRA,.seq=seq,
        .timestamp_ns=md_capture_clock_ns()}; return 0;
}
static void output_release(MdCaptureCtx *c,MdFrame *f) {
    (void)c;
    if (cohost_fixture && f->seq == 2) puts("fixture: stream worker published frame 2");
}
static void output_stop(MdCaptureCtx *c) {
#ifndef _WIN32
    stream_fixture_audio_stop();
#endif
    if (cohost_fixture && c->active) puts("fixture: capture stopped");
    c->active = false;
}
static void output_destroy(MdCaptureCtx *c) {
    (void)c;
    if (cohost_fixture) puts("fixture: capture destroyed");
}
MdCaptureCtx *test_capture_create(const MdCaptureConfig *cfg) {
    if (mcp_capture_failure_test) mcp_capture_attempted = true;
    if (injected_capture) {
        MdCaptureCtx *cap = injected_capture;
        injected_capture = NULL;
        cap->config = *cfg;
        return cap;
    }
    if (!fake_output_capture) return md_capture_create(cfg);
    if (fail_output_capture) return NULL;
#ifndef _WIN32
    if (cohost_fixture && ++cohost_capture_creates != 1) abort();
#endif
    static const MdCaptureBackend b={.start=output_start,.get_frame=output_frame,
        .release_frame=output_release,.stop=output_stop,.destroy=output_destroy};
    MdCaptureCtx *c=calloc(1,sizeof(*c)); MD_CHECK(c); c->vtable=&b; c->config=*cfg; return c;
}
static unsigned mcp_tree_reads;
MdA11yCtx *md_a11y_create(void);
int md_mcp_bridge_run_supervised(MdMcpBridge *bridge);

static int mcp_fixture_tree(MdA11yCtx *ctx, MdA11yNode **out) {
    (void)ctx;
    *out = calloc(1, sizeof(**out));
    MD_CHECK(*out);
    (*out)->id = strdup("fixture-root");
    (*out)->role = strdup("application");
    (*out)->label = strdup("Capture-independent desktop");
    mcp_tree_reads++;
    return 0;
}

/* Injected failing accessibility backend: a context whose desktop
 * connection failed (no AX grant, AT-SPI registry or UIA). */
static bool a11y_unavailable;
#ifndef _WIN32
static unsigned a11y_open_attempts; /* read by the POSIX-only no-accessibility MCP test */
#endif

MdA11yCtx *test_host_a11y_create(void) {
    if (a11y_unavailable) {
        static const MdA11yBackend failed = {0};
        MdA11yCtx *ctx = calloc(1, sizeof(*ctx));
        MD_CHECK(ctx);
        ctx->vtable = &failed;
        MD_CHECK(pthread_mutex_init(&ctx->snapshot_mu, NULL) == 0);
        MD_CHECK(pthread_mutex_init(&ctx->change_mu, NULL) == 0);
        MD_CHECK(pthread_cond_init(&ctx->change_cv, NULL) == 0);
#ifndef _WIN32
        a11y_open_attempts++;
#endif
        return ctx;
    }
    if (!mcp_capture_failure_test && !cohost_fixture
#ifndef _WIN32
        && !stream_fixture
#endif
        ) return md_a11y_create();
    static const MdA11yBackend backend = { .get_tree = mcp_fixture_tree };
    MdA11yCtx *ctx = calloc(1, sizeof(*ctx));
    MD_CHECK(ctx);
    ctx->vtable = &backend;
    ctx->backend_data = ctx;
    MD_CHECK(pthread_mutex_init(&ctx->snapshot_mu, NULL) == 0);
    MD_CHECK(pthread_mutex_init(&ctx->change_mu, NULL) == 0);
    MD_CHECK(pthread_cond_init(&ctx->change_cv, NULL) == 0);
    return ctx;
}

static int mcp_fixture_response(const char *json, size_t len, void *userdata) {
    cJSON *response = cJSON_ParseWithLength(json, len);
    cJSON *contents = cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "contents");
    const char *tree = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(contents, 0), "text"));
    *(bool *)userdata = tree && strstr(tree, "Capture-independent desktop");
    cJSON_Delete(response);
    return 0;
}

#ifndef _WIN32
/* test_mcp_without_a11y drives POSIX control sockets and locks. */
static bool mcp_no_a11y_test;
static unsigned mcp_no_a11y_runs;
static HostServices *mcp_no_a11y_services;
static int mcp_no_a11y_surface(MdMcpBridge *bridge);
#endif

int test_host_mcp_run(MdMcpBridge *bridge) {
#ifndef _WIN32
    if (mcp_no_a11y_test) return mcp_no_a11y_surface(bridge);
#endif
    if (!mcp_capture_failure_test) return md_mcp_bridge_run_supervised(bridge);
    MdMcpServer *server = md_mcp_bridge_get_server(bridge);
    bool read_ok = false;
    MD_CHECK(md_mcp_server_set_write_fn(server, mcp_fixture_response, &read_ok) == 0);
    md_test_mcp_handshake(server);
    MD_CHECK(md_mcp_server_set_write_fn(server, NULL, NULL) == 0);
    const char request[] = "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/read\","
                           "\"params\":{\"uri\":\"metadesk://ui-tree\"}}";
    MD_CHECK(md_mcp_server_handle_message_with_sink(server, request, sizeof(request) - 1,
                                                    mcp_fixture_response, &read_ok) == 0);
#ifdef MD_HAVE_SCREENSHOT
    MD_CHECK(mcp_capture_attempted);
#else
    MD_CHECK(!mcp_capture_attempted);
#endif
    MD_CHECK(read_ok && mcp_tree_reads == 1);
    return 0;
}

static void test_mcp_capture_failure_keeps_a11y(void) {
    mcp_capture_failure_test = fake_output_capture = fail_output_capture = true;
    /* Drive the real bridge through a direct dispatch sink, without opening
     * a transport or touching the desktop's accessibility settings. */
    HostServices services;
    const MdCapabilityPolicy policy = { .enabled = MD_FEATURE_SCREENSHOT };
    MD_CHECK(host_services_init(&services, &policy));
    char endpoint[128];
#ifdef _WIN32
    snprintf(endpoint,sizeof(endpoint),"\\\\.\\pipe\\md-capture-fixture-%lu",(unsigned long)GetCurrentProcessId());
#else
#ifdef __APPLE__
    char dir[] = "/private/tmp/md-capture-fixture-XXXXXX";
#else
    char dir[] = "/tmp/md-capture-fixture-XXXXXX";
#endif
    MD_CHECK(mkdtemp(dir));
    snprintf(endpoint,sizeof(endpoint),"%s/control.sock",dir);
#endif
    MD_CHECK(host_run_mcp(false, false, 0, false, 0, NULL, true, NULL,
                          MD_MCP_TREE_FORMAT_JSON, &(MdMcpBridgeConfig){0}, NULL, 0,
                          true, &services, &(MdCaptureConfig){.unattended=true}, endpoint) == 0);
#ifndef _WIN32
    char lock[140];
    snprintf(lock,sizeof(lock),"%s.lock",endpoint);
    MD_CHECK(unlink(lock) == 0 && rmdir(dir) == 0);
#endif
    mcp_capture_failure_test = fake_output_capture = fail_output_capture = false;
}

static void test_host_service_owners(void) {
    HostServices services;
    const MdCapabilityPolicy policy = { .enabled = MD_FEATURE_SCREENSHOT };
    MD_CHECK(host_services_init(&services, &policy));
    uint64_t generation = atomic_load(&services.generation);
    HostOperationOwner viewer = { .kind = HOST_OWNER_VIEWER, .generation = generation,
        .id.viewer = { .session = "binding", .peer = "caller" } };
    HostOperationOwner http = { .kind = HOST_OWNER_HTTP, .generation = generation,
        .id.http_peer = "caller" };
    HostOperationOwner stdio = { .kind = HOST_OWNER_STDIO, .generation = generation,
        .id.stdio_connection = 1 };
    HostOperationOwner replacement = viewer;
    strcpy(replacement.id.viewer.session, "successor");

    MD_CHECK(host_services_pin_source(&services, true));
    MD_CHECK(!host_services_pin_source(&services, false));
    MD_CHECK(host_services_same_owner(&services, &viewer, &viewer));
    MD_CHECK(host_services_same_owner(&services, &http, &http));
    MD_CHECK(host_services_same_owner(&services, &stdio, &stdio));
    MD_CHECK(!host_services_same_owner(&services, &viewer, &http));
    MD_CHECK(!host_services_same_owner(&services, &viewer, &replacement));
    replacement = stdio;
    replacement.id.stdio_connection++;
    MD_CHECK(!host_services_same_owner(&services, &stdio, &replacement));
    host_services_fence(&services);
    MD_CHECK(!host_services_same_owner(&services, &http, &http));
    host_services_invalidate(&services);
    MD_CHECK(atomic_load(&services.generation) != generation);
    host_services_destroy(&services);
}

static bool fail_agent_create;
MdAgent *test_create_agent(const MdAgentConfig *cfg) {
    return fail_agent_create ? NULL : md_agent_create(cfg);
}

static unsigned tree_calls, action_calls, input_calls, publish_calls;
static MdSessionAccept published;
static MdSessionReject rejected;
static atomic_uint reject_calls;
/* Records the acceptance; with a real bridge (relay fixture) also publishes. */
int test_publish(MdNostr *n, const char *peer, const char *json, int64_t expires_at) {
    MdSessionPending pending;
    if (md_session_pending_from_json(json, &pending) == 0)
        return n ? md_nostr_send_session_reply(n, peer, json, expires_at) : 0;
    if (md_session_reject_from_json(json, &rejected) == 0) {
        reject_calls++;
    } else {
        publish_calls++;
        MD_CHECK(md_session_accept_from_json(json, &published) == 0);
    }
    return n ? md_nostr_send_session_reply(n, peer, json, expires_at) : 0;
}
int md_host_account_cli(int argc, char **argv) { (void)argc; (void)argv; return -1; }
int md_host_access_cli(int argc, char **argv) { (void)argc; (void)argv; return -1; }
MdAgentTreeJob *test_tree_start(MdAgent *a) {
    (void)a; tree_calls++; return NULL;
}
int test_action(MdAgent *a, const uint8_t *p, uint32_t n, char **update, bool *is_delta) {
    (void)a; (void)p; (void)n; action_calls++; *update = NULL; *is_delta = false; return 0;
}
static int move_x, move_y;
int test_move(MdInput *i, int x, int y) {
    move_x = x; move_y = y; input_calls++;
    return i && i->vtable && i->vtable->mouse_move ? i->vtable->mouse_move(i, x, y) : 0;
}

typedef struct { MdStream *peer, *host; } Pair;
typedef struct {
    int events[128];
    unsigned len;
    bool fail_repeat;
} InputRecording;
enum { REC_MOVE = 1000, REC_DOWN, REC_UP, REC_KEY_DOWN = 2000, REC_KEY_UP = 3000,
       REC_REPEAT = 4000 };
static int record_input(MdInput *input, int value) {
    InputRecording *r = input->backend_data;
    if (r && r->len < sizeof(r->events) / sizeof(r->events[0]))
        r->events[r->len++] = value;
    return 0;
}
static int record_move(MdInput *input, int x, int y) {
    (void)x; (void)y;
    return record_input(input, REC_MOVE);
}
static int record_button(MdInput *input, int button, int down) {
    MD_CHECK(button == MD_MOUSE_LEFT);
    return record_input(input, down ? REC_DOWN : REC_UP);
}
static int record_key(MdInput *input, uint32_t sym, int down) {
    return record_input(input, (down ? REC_KEY_DOWN : REC_KEY_UP) + sym);
}
static int record_repeat(MdInput *input, uint32_t sym) {
    InputRecording *r = input->backend_data;
    return r->fail_repeat ? -1 : record_input(input, REC_REPEAT + sym);
}
static const MdInputBackend record_backend = {
    .mouse_move = record_move, .mouse_button = record_button, .key_event = record_key,
    .key_repeat = record_repeat,
};
static MdInput empty_input; /* layout-only tests intercept MOVE above */

static Pair pair(void) {
    MdStreamServer *srv = md_stream_server_create("::1", 0);
    MD_CHECK(srv);
    Pair p = { .peer = md_stream_connect("::1", md_stream_server_port(srv), 1000) };
    MD_CHECK(p.peer);
    p.host = md_stream_server_accept(srv, 1000);
    MD_CHECK(p.host);
    md_stream_server_destroy(srv);
    return p;
}
static void destroy_pair(Pair p) {
    md_stream_destroy(p.peer); md_stream_destroy(p.host);
}
static MdSessionAccept reserve_features(MdSession *s, uint32_t caps, uint32_t features) {
    md_session_init(s);
    MD_CHECK(md_session_request(s, "authenticated-client", caps, MD_TREE_FORMAT_COMPACT) == 0);
    MD_CHECK(md_session_accept(s, "negotiated-id", caps) == 0);
    s->features = features;
    MdSessionAccept acc;
    MD_CHECK(md_session_prepare_binding(s, &acc, (uint64_t)md_now_ms()) == 0);
    acc.live_grants = features != 0;
    char *dm = md_session_accept_to_json(&acc);
    MD_CHECK(dm && md_session_accept_from_json(dm, &acc) == 0);
    free(dm);
    return acc;
}
static MdSessionAccept reserve(MdSession *s, uint32_t caps) {
    return reserve_features(s, caps, 0);
}
static void send_proof(Pair p, const MdSessionAccept *acc) {
    char *json = md_session_bind_to_json(acc);
    MD_CHECK(json && strlen(json) <= MD_SESSION_JSON_MAX);
    MD_CHECK(md_stream_send(p.peer, MD_PKT_SESSION_INFO, 0,
                            (const uint8_t *)json, (uint32_t)strlen(json)) == 0);
    free(json);
}
static void ack_features(Pair p, uint32_t caps, uint32_t features) {
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    MD_CHECK(md_stream_recv(p.peer, &hdr, &payload, 1000) == 0);
    MD_CHECK(hdr.type == MD_PKT_SESSION_INFO && hdr.payload_len < MD_SESSION_JSON_MAX);
    char json[MD_SESSION_JSON_MAX + 1];
    memcpy(json, payload, hdr.payload_len); json[hdr.payload_len] = '\0';
    MdSessionAccept acc;
    MD_CHECK(md_session_accept_from_json(json, &acc) == 0);
    MD_CHECK(acc.granted == caps && acc.features == features && !acc.stream_token[0]);
    MD_CHECK((strstr(json, "\"features_v1\"") != NULL) == (features != 0));
    MD_CHECK(strcmp(acc.session_id, "negotiated-id") == 0);
    free(payload);
}
static void ack(Pair p, uint32_t caps) {
    ack_features(p, caps, 0);
}

static void closed(Pair p) {
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    MD_CHECK(md_stream_recv(p.peer, &hdr, &payload, 1000) < 0);
    MD_CHECK(!md_stream_is_connected(p.host));
    free(payload);
}
/* The frame the client tags its input with (md-383x): TEST_FRAME_W x
 * TEST_FRAME_H from packet 0 on; one packet has gone out. */
#define TEST_FRAME_W 640
#define TEST_FRAME_H 360
static const uint32_t test_pkt_seq = 1;
static HostCtx context(MdSession *s) {
    HostCtx ctx = { .pending_req = {.stream_tls = true}, .tls_cert_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", .session = s, .agent = (MdAgent *)(uintptr_t)1,
                    .input = &empty_input };
    host_capture_sync_init(&ctx.sync, NULL, NULL, NULL, &test_pkt_seq,
                           TEST_FRAME_W, TEST_FRAME_H, NULL);
    host_capture_sync_packet_sent(&ctx.sync,
                                  host_capture_sync_frame_tag(&ctx.sync), 0);
    return ctx;
}
/* Dispatch one MOVE to (x, y) on the frame_w x frame_h frame of video
 * packet seq; legacy omits the frame tag (a client built before md-383x).
 * True if it injected. */
static bool dispatch_move(HostCtx *ctx, int16_t x, int16_t y, uint16_t frame_w,
                          uint16_t frame_h, uint32_t seq, bool legacy) {
    uint8_t buf[MD_INPUT_EVENT_HDR_LEN + MD_INPUT_EVENT_TAG_LEN];
    MD_CHECK(md_input_event_pack(buf, sizeof(buf), MD_INPUT_EV_MOVE, 0, x, y,
                                 NULL, 0, frame_w, frame_h, seq) == sizeof(buf));
    MdPacketHeader hdr = { .type = MD_PKT_INPUT,
                           .payload_len = legacy ? MD_INPUT_EVENT_HDR_LEN
                                                 : sizeof(buf) };
    unsigned before = input_calls;
    handle_client_packet(ctx, &hdr, buf);
    return input_calls == before + 1;
}
/* The real dispatch interprets points against the frame the client showed:
 * packets 5.. went out at half the size on another output, 10.. at half the
 * size on this one, 50.. at the current size, and 100 is the next to be
 * sent. */
static void sync_geometry(HostCtx *ctx, uint32_t w, uint32_t h,
                          const MdCaptureRect *r, uint32_t first_seq) {
    const MdFrame f = { .width = w, .height = h };
    (void)host_capture_sync_frame(&ctx->sync, r, &f); /* no encoder */
    MD_CHECK(ctx->sync.width == w && ctx->sync.rect.x == r->x);
    host_capture_sync_packet_sent(&ctx->sync,
                                  host_capture_sync_frame_tag(&ctx->sync),
                                  first_seq);
}
static void check_frame_tags(HostCtx *ctx) {
    const MdCaptureRect r = { 0, 0, 1280, 720 }, other = { 1280, 0, 1280, 720 };
    const uint16_t W = TEST_FRAME_W, H = TEST_FRAME_H;
    ctx->pkt_seq = 0;
    host_capture_sync_init(&ctx->sync, NULL, NULL, NULL, &ctx->pkt_seq,
                           W / 2, H / 2, &other);
    host_capture_sync_packet_sent(&ctx->sync,
                                  host_capture_sync_frame_tag(&ctx->sync), 5);
    sync_geometry(ctx, W / 2, H / 2, &r, 10);
    sync_geometry(ctx, W, H, &r, 50);
    ctx->pkt_seq = 100;
    MD_CHECK(dispatch_move(ctx, 320, 180, W, H, 60, false));
    MD_CHECK(move_x == 320 && move_y == 180);
    MD_CHECK(!dispatch_move(ctx, 320, 180, W, H, 60, true));   /* untagged */
    MD_CHECK(!dispatch_move(ctx, 320, 180, 0, 0, 60, false));  /* no frame */
    MD_CHECK(!dispatch_move(ctx, 320, 180, 1280, 720, 60, false));
    MD_CHECK(!dispatch_move(ctx, (int16_t)W, 0, W, H, 60, false));
    MD_CHECK(!dispatch_move(ctx, 320, 180, W, H, 100, false)); /* not sent */
    MD_CHECK(!dispatch_move(ctx, 320, 180, W, H, 20, false));  /* wrong size */
    MD_CHECK(dispatch_move(ctx, 160, 90, W / 2, H / 2, 20, false));
    MD_CHECK(move_x == 320 && move_y == 180);                  /* rescaled */
    MD_CHECK(!dispatch_move(ctx, 160, 90, W / 2, H / 2, 4, false)); /* older */
    /* Another output at the same size: not translatable. */
    MD_CHECK(!dispatch_move(ctx, 160, 90, W / 2, H / 2, 7, false));
    MD_CHECK(ctx->sync.points_translated == 1);
    MdSession *session = ctx->session;
    const HostCtx fresh = context(session);
    ctx->sync = fresh.sync;
    ctx->pkt_seq = 0;
}
static void test_candidate_and_second_client(void) {
    MdSession s;
    MdSessionAccept acc = reserve(&s, MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT);
    Pair first = pair();
    HostCtx ctx = context(&s);
    MD_CHECK(pthread_mutex_init(&ctx.client_mu, NULL) == 0);
    uint8_t byte = 0;
    MdEncodedPacket pkt = { .data = &byte, .size = 1 };
    on_encoded(&pkt, &ctx); host_send_initial_tree(&ctx);
    MD_CHECK(tree_calls == 0);
    MdPollFd fd = { .fd = md_stream_get_fd(first.peer), .events = POLLIN };
    MD_CHECK(md_socket_poll(&fd, 1, 0) == 0);
    send_proof(first, &acc);
    MD_CHECK(host_bind_candidate(&ctx, first.host) == 0);
    MD_CHECK(ctx.client == NULL); /* ACK precedes publication. */
    ack(first, acc.granted);
    ctx.client = first.host;
    uint8_t move[MD_INPUT_EVENT_HDR_LEN + MD_INPUT_EVENT_TAG_LEN];
    MD_CHECK(md_input_event_pack(move, sizeof(move), MD_INPUT_EV_MOVE, 0, 1, 2,
                                 NULL, 0, TEST_FRAME_W, TEST_FRAME_H, 0));
    MdPacketHeader allowed = { .type = MD_PKT_INPUT, .payload_len = sizeof(move) };
    unsigned moves = input_calls, actions = action_calls;
    handle_client_packet(&ctx, &allowed, move);
    allowed.type = MD_PKT_ACTION;
    handle_client_packet(&ctx, &allowed, move);
    MD_CHECK(input_calls == moves + 1 && action_calls == actions + 1);
    check_frame_tags(&ctx);
    Pair second = pair();
    send_proof(second, &acc); /* Knowledge of a consumed token is useless. */
    MD_CHECK(host_bind_candidate(&ctx, second.host) < 0);
    closed(second);
    MD_CHECK(ctx.client == first.host && md_stream_has_capability(first.host, MD_CAP_VIDEO));
    MD_CHECK(host_start_writer(&ctx, first.host) == 0);
    MdPacketHeader ping = { .type = MD_PKT_PING };
    handle_client_packet(&ctx, &ping, NULL);
    MdPacketHeader pong; uint8_t *data = NULL;
    MD_CHECK(md_stream_recv(first.peer, &pong, &data, 1000) == 0 && pong.type == MD_PKT_PONG);
    free(data); destroy_pair(second);
    host_stop_writer(&ctx, first.host); destroy_pair(first);
    Pair replay = pair(); send_proof(replay, &acc);
    MD_CHECK(host_bind_candidate(&ctx, replay.host) < 0);
    closed(replay); destroy_pair(replay);
    pthread_mutex_destroy(&ctx.client_mu);
}
static void dispatch_input(HostCtx *ctx, uint8_t kind, uint8_t button,
                           int16_t x, const char *key, bool stale) {
    uint8_t buf[MD_INPUT_EVENT_MAX_LEN];
    MdPacketHeader hdr = {.type = MD_PKT_INPUT};
    hdr.payload_len = md_input_event_pack(buf, sizeof(buf), kind, button, x, 10,
        key, key ? (uint16_t)strlen(key) : 0, TEST_FRAME_W, TEST_FRAME_H, stale ? 3 : 0);
    MD_CHECK(hdr.payload_len > 0);
    handle_client_packet(ctx, &hdr, buf);
}
static void hold_input(HostCtx *ctx) {
    dispatch_input(ctx, MD_INPUT_EV_KEY_DOWN, 0, 0, "lshift", false);
    dispatch_input(ctx, MD_INPUT_EV_BUTTON_DOWN, 1, 10, NULL, false);
}
static void repeat_input(HostCtx *ctx) {
    dispatch_input(ctx, MD_INPUT_EV_KEY_REPEAT, 0, 0, "-", false);
}
static void hold_repeating_input(HostCtx *ctx) {
    hold_input(ctx);
    dispatch_input(ctx, MD_INPUT_EV_KEY_DOWN, 0, 0, "-", false);
    repeat_input(ctx);
}
static void check_released(InputRecording *r) {
    const int expected[] = {REC_KEY_DOWN+42, REC_MOVE, REC_DOWN, REC_KEY_DOWN+12,
                            REC_REPEAT+12, REC_UP, REC_KEY_UP+12, REC_KEY_UP+42};
    MD_CHECK(r->len == sizeof(expected) / sizeof(*expected) &&
             !memcmp(r->events, expected, sizeof(expected)));
}

static void test_input_edges(void) {
    for (unsigned cause = 0; cause < 4; cause++) {
        MdSession s;
        MdSessionAccept acc = reserve(&s, MD_CAP_INPUT);
        Pair p = pair();
        HostCtx ctx = context(&s);
        InputRecording r = {0};
        MdInput input = {.vtable = &record_backend, .backend_data = &r};
        ctx.input = &input;
        pthread_mutex_init(&ctx.client_mu, NULL);
        pthread_mutex_init(&ctx.input_mu, NULL);
        ctx.sync.input_mu = &ctx.input_mu;
        send_proof(p, &acc);
        MD_CHECK(host_bind_candidate(&ctx, p.host) == 0);
        ack(p, MD_CAP_INPUT);
        ctx.client = p.host;
        /* The old viewer gets exactly one click and stray edges are ignored. */
        hold_repeating_input(&ctx);
        MD_CHECK(r.len == 0);
        dispatch_input(&ctx, MD_INPUT_EV_BUTTON, 1, 10, NULL, false);
        dispatch_input(&ctx, MD_INPUT_EV_KEY, 0, 0, "-", false);
        const int legacy[] = {REC_MOVE, REC_DOWN, REC_UP, REC_KEY_DOWN+12, REC_KEY_UP+12};
        MD_CHECK(r.len == 5 && !memcmp(r.events, legacy, sizeof(legacy)));

        ctx.input_edges = true;
        r.len = 0;
        hold_input(&ctx);
        hold_input(&ctx); /* duplicate down must not re-inject or move */
        dispatch_input(&ctx, MD_INPUT_EV_MOVE, 0, 20, NULL, false);
        dispatch_input(&ctx, MD_INPUT_EV_MOVE, 0, 30, NULL, false);
        dispatch_input(&ctx, MD_INPUT_EV_BUTTON_UP, 1, 40, NULL, true);
        dispatch_input(&ctx, MD_INPUT_EV_BUTTON_UP, 1, 40, NULL, false);
        dispatch_input(&ctx, MD_INPUT_EV_KEY_UP, 0, 0, "lshift", true);
        const int drag[] = {REC_KEY_DOWN+42, REC_MOVE, REC_DOWN, REC_MOVE,
                            REC_MOVE, REC_UP, REC_KEY_UP+42};
        MD_CHECK(r.len == 7 && !memcmp(r.events, drag, sizeof(drag)));

        r.len = 0;
        repeat_input(&ctx); /* orphan */
        dispatch_input(&ctx, MD_INPUT_EV_KEY_DOWN, 0, 0, "-", false);
        repeat_input(&ctx);
        dispatch_input(&ctx, MD_INPUT_EV_KEY_UP, 0, 0, "-", false);
        repeat_input(&ctx); /* late repeat cannot resurrect a released key */
        const int repeated[] = {REC_KEY_DOWN+12, REC_REPEAT+12, REC_KEY_UP+12};
        MD_CHECK(r.len == 3 && !memcmp(r.events, repeated, sizeof(repeated)));

        r.len = 0;
        hold_repeating_input(&ctx);
        dispatch_input(&ctx, MD_INPUT_EV_KEY_REPEAT, 0, 0, "shift", false);
        dispatch_input(&ctx, MD_INPUT_EV_KEY_REPEAT, 1, 0, "-", false);
        MdPacketHeader hdr; uint8_t *payload = NULL;
        if (cause == 0) {
            md_stream_close(p.peer);
            MD_CHECK(md_stream_recv(p.host, &hdr, &payload, 1000) < 0);
        } else if (cause == 1) {
            g_running = 0; /* shutdown exits the serve loop with the socket still live */
        } else if (cause == 2) {
            MD_CHECK(md_stream_start_liveness(p.host) == 0);
            MD_CHECK(md_stream_recv(p.host, &hdr, &payload, MD_SESSION_SILENCE_MS + 2000) < 0);
            MD_CHECK(md_stream_silence_expired(p.host));
        } else {
            r.fail_repeat = true;
            repeat_input(&ctx);
            MD_CHECK(!md_stream_is_connected(p.host));
            check_released(&r); /* release before the serve loop finishes */
        }
        free(payload);
        host_finish_client(&ctx, p.host);
        check_released(&r);
        MD_CHECK(!input.held_buttons[0] && !input.held_key_count);
        g_running = 1;
        md_stream_destroy(p.peer);
        pthread_mutex_destroy(&ctx.input_mu);
        pthread_mutex_destroy(&ctx.client_mu);
    }
}

static uint32_t input_fixture_grant(const void *mask, const char *peer) {
    (void)peer;
    return *(const uint32_t *)mask;
}

static void test_input_grant_teardown(void) {
    for (unsigned scenario = 0; scenario < 3; scenario++) {
        const bool end = scenario == 1, defer_watch = scenario == 2;
        uint32_t mask = MD_CAP_VIDEO | MD_CAP_INPUT;
        MdNostrAclView policy = {.version = 1, .loaded = true, .policy = &mask,
                                .grant = input_fixture_grant};
        MdHostAccess access;
        MD_CHECK(!md_host_access_init(&access));
        md_host_access_project(&policy, &access);
        MdSession s;
        md_session_init(&s);
        HostCtx ctx = context(&s);
        ctx.access = &access;
        ctx.input_edges = true;
        InputRecording r = {0};
        MdInput input = {.vtable = &record_backend, .backend_data = &r};
        ctx.input = &input;
        pthread_mutex_init(&ctx.client_mu, NULL);
        pthread_mutex_init(&ctx.input_mu, NULL);
        ctx.sync.input_mu = &ctx.input_mu;
        const char *peer = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
        MdSessionRequest *req = &ctx.pending_req;
        req->capabilities = mask;
        req->live_grants = true;
        MD_CHECK(!md_session_request_prepare(req, time(NULL), 30));
        MD_CHECK(md_host_access_auto(&access, peer, req, mask, time(NULL)) == MD_HOST_ADMISSION_RESERVED);
        MD_CHECK(!md_session_request(&s, peer, mask, MD_TREE_FORMAT_COMPACT));
        MD_CHECK(!md_session_accept(&s, "negotiated-id", mask));
        MdSessionAccept acc;
        MD_CHECK(md_host_access_prepare(&access, req->request_id, &s, &acc, true));
        char *proof = md_session_bind_to_json(&acc);
        MD_CHECK(proof && md_host_access_bound(&access, req->request_id, &s,
                    (uint8_t *)proof, strlen(proof), true, UINT64_MAX));
        free(proof);
        /* Fixture transport has already exchanged a bind/ACK for the same
         * ceiling; access above is a remembered, bound live-grants slot. */
        MdSession fixture_session;
        MdSessionAccept fixture_acc = reserve(&fixture_session, mask);
        Pair p = pair();
        send_proof(p, &fixture_acc);
        MD_CHECK(!md_stream_accept_binding(p.host, &fixture_session));
        ack(p, mask);
        ctx.policy_stream = p.host;
        MdPacketHeader hdr; uint8_t *payload = NULL;
        if (!defer_watch) {
            ctx.sync.packet_seq = &ctx.video_seq_end;
            MD_CHECK(!pthread_create(&ctx.policy_thread, NULL, host_watch_connection_policy, &ctx));
            MD_CHECK(!host_start_writer(&ctx, p.host));
            uint8_t video[] = {0, 0, 0, 1, 0x65};
            MdEncodedPacket frame = {.data = video, .size = sizeof(video), .is_key = true,
                  .tag = host_frame_tag(ctx.control_epoch, host_capture_sync_frame_tag(&ctx.sync))};
            on_encoded(&frame, &ctx);
            MD_CHECK(!md_stream_recv(p.peer, &hdr, &payload, 1000) && hdr.type == MD_PKT_VIDEO_FRAME);
            free(payload); payload = NULL;
        } else {
            ctx.client = p.host;
        }
        hold_repeating_input(&ctx);
        mask = end ? 0 : MD_CAP_VIDEO;
        policy.version++;
        md_host_access_project(&policy, &access);
        if (defer_watch) {
            /* Isolate the authorization gate: the repeatable key is still held. */
            MD_CHECK(input.held_key_count == 2 && r.len == 5);
            repeat_input(&ctx);
            MD_CHECK(input.held_key_count == 2 && r.len == 5);
            ctx.sync.packet_seq = &ctx.video_seq_end;
            MD_CHECK(!pthread_create(&ctx.policy_thread, NULL, host_watch_connection_policy, &ctx));
            MD_CHECK(!host_start_writer(&ctx, p.host));
        }
        MD_CHECK(!md_stream_recv(p.peer, &hdr, &payload, 1000) && hdr.type == MD_PKT_SESSION_STATE);
        cJSON *state = cJSON_ParseWithLength((const char *)payload, hdr.payload_len);
        MdSessionGrants grants = {.granted = MD_CAP_VIDEO | MD_CAP_INPUT};
        MD_CHECK(md_session_grants_receive(state, true, s.session_id, &grants) ==
                 (end ? MD_GRANTS_REVOKED : MD_GRANTS_REDUCED));
        cJSON_Delete(state);
        free(payload);
        pthread_mutex_lock(&ctx.input_mu);
        check_released(&r);
        MD_CHECK(!input.held_buttons[0] && !input.held_key_count);
        pthread_mutex_unlock(&ctx.input_mu);
        if (!end) {
            hold_repeating_input(&ctx); /* in-flight after narrowing, not injected */
            MD_CHECK(md_stream_is_connected(p.host));
        }
        host_finish_client(&ctx, p.host);
        check_released(&r);
        md_stream_destroy(p.peer);
        pthread_mutex_destroy(&ctx.input_mu);
        pthread_mutex_destroy(&ctx.client_mu);
        md_host_access_destroy(&access);
    }
}

static void test_unbound_dispatch(void) {
    for (unsigned action = 0; action < 2; action++) {
        MdSession s; reserve(&s, MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT);
        HostCtx ctx = context(&s);
        Pair p = pair(); ctx.client = p.host;
        uint8_t input[MD_INPUT_EVENT_HDR_LEN + MD_INPUT_EVENT_TAG_LEN];
        MD_CHECK(md_input_event_pack(input, sizeof(input), MD_INPUT_EV_MOVE, 0, 1, 2,
                                     NULL, 0, TEST_FRAME_W, TEST_FRAME_H, 0));
        MdPacketHeader hdr = { .type = action ? MD_PKT_ACTION : MD_PKT_INPUT,
                               .payload_len = sizeof(input) };
        unsigned moves = input_calls, actions = action_calls;
        handle_client_packet(&ctx, &hdr, input);
        MD_CHECK(moves == input_calls && actions == action_calls);
        closed(p); destroy_pair(p);
    }
}
static void test_bad_proofs(void) {
    MdSession s;
    MdSessionAccept acc = reserve(&s, MD_CAP_VIDEO);
    HostCtx ctx = context(&s);
    Pair wrong = pair();
    MdSessionAccept bad = acc; strcpy(bad.session_id, "wrong-id");
    send_proof(wrong, &bad);
    MD_CHECK(host_bind_candidate(&ctx, wrong.host) < 0 && s.state == MD_SESSION_NEGOTIATING);
    closed(wrong); destroy_pair(wrong);
    wrong = pair(); bad = acc; bad.stream_token[0] = bad.stream_token[0] == '0' ? '1' : '0';
    send_proof(wrong, &bad);
    MD_CHECK(host_bind_candidate(&ctx, wrong.host) < 0);
    closed(wrong); destroy_pair(wrong);
    wrong = pair(); /* Old parseable session_accept is not a proof. */
    char *legacy = md_session_accept_to_json(&acc);
    MD_CHECK(md_stream_send(wrong.peer, MD_PKT_SESSION_INFO, 0,
                            (uint8_t *)legacy, (uint32_t)strlen(legacy)) == 0);
    free(legacy);
    MD_CHECK(host_bind_candidate(&ctx, wrong.host) < 0);
    closed(wrong); destroy_pair(wrong);
    wrong = pair(); /* Oversize rejected before reading its body. */
    uint8_t header[MD_PACKET_HEADER_SIZE];
    MdPacketHeader hdr = { .version = MD_PROTOCOL_VERSION, .type = MD_PKT_SESSION_INFO,
                          .payload_len = MD_SESSION_JSON_MAX + 1 };
    MD_CHECK(md_packet_header_write(&hdr, header, sizeof(header)) > 0);
    MD_CHECK(md_socket_send(md_stream_get_fd(wrong.peer), header, sizeof(header), 0) == sizeof(header));
    MD_CHECK(host_bind_candidate(&ctx, wrong.host) < 0);
    closed(wrong); destroy_pair(wrong);
    wrong = pair(); send_proof(wrong, &acc); s.stream_deadline_ms = 0;
    MD_CHECK(host_bind_candidate(&ctx, wrong.host) < 0);
    MD_CHECK(s.state != MD_SESSION_ACTIVE && !s.stream_token[0]);
    closed(wrong); destroy_pair(wrong);
}
static void test_denied_capabilities(void) {
    for (unsigned action = 0; action < 3; action++) {
        MdSession s;
        MdSessionAccept acc = reserve(&s, MD_CAP_AGENT); /* No video/input. */
        HostCtx ctx = context(&s);
        MD_CHECK(pthread_mutex_init(&ctx.client_mu, NULL) == 0);
        Pair p = pair(); send_proof(p, &acc);
        MD_CHECK(host_bind_candidate(&ctx, p.host) == 0); ack(p, MD_CAP_AGENT);
        ctx.client = p.host;
        uint8_t byte = 0; MdEncodedPacket pkt = { .data = &byte, .size = 1 };
        on_encoded(&pkt, &ctx);
        MdPollFd fd = { .fd = md_stream_get_fd(p.peer), .events = POLLIN };
        MD_CHECK(md_socket_poll(&fd, 1, 0) == 0);
        unsigned trees = tree_calls; host_send_initial_tree(&ctx);
        MD_CHECK(tree_calls == trees + 1);
        uint8_t input[MD_INPUT_EVENT_HDR_LEN + MD_INPUT_EVENT_TAG_LEN];
        MD_CHECK(md_input_event_pack(input, sizeof(input),
                                     action == 2 ? MD_INPUT_EV_BUTTON_DOWN : MD_INPUT_EV_MOVE, 1, 12, 34,
                                     NULL, 0, TEST_FRAME_W, TEST_FRAME_H, 0));
        MdPacketHeader hdr = { .type = action == 1 ? MD_PKT_ACTION : MD_PKT_INPUT,
                               .payload_len = sizeof(input) };
        unsigned moves = input_calls, actions = action_calls;
        handle_client_packet(&ctx, &hdr, input);
        MD_CHECK(input_calls == moves && action_calls == actions);
        closed(p); destroy_pair(p);
        pthread_mutex_destroy(&ctx.client_mu);
    }
    MdSession s; MdSessionAccept acc = reserve(&s, MD_CAP_VIDEO);
    HostCtx ctx = context(&s);
    Pair p = pair(); send_proof(p, &acc);
    MD_CHECK(host_bind_candidate(&ctx, p.host) == 0); ack(p, MD_CAP_VIDEO);
    ctx.client = p.host;
    unsigned trees = tree_calls; host_send_initial_tree(&ctx); MD_CHECK(tree_calls == trees);
    MD_CHECK(pthread_mutex_init(&ctx.client_mu, NULL) == 0);
    MD_CHECK(host_start_writer(&ctx, p.host) == 0);
    uint8_t byte = 42; MdEncodedPacket frame = { .data = &byte, .size = 1, .is_key = true };
    on_encoded(&frame, &ctx);
    MdPacketHeader video; uint8_t *payload = NULL;
    MD_CHECK(md_stream_recv(p.peer, &video, &payload, 1000) == 0);
    MD_CHECK(video.type == MD_PKT_VIDEO_FRAME && video.payload_len == 1 && payload[0] == byte);
    free(payload);
    MdPacketHeader hdr = { .type = MD_PKT_SESSION_INFO }; /* Duplicate bind. */
    handle_client_packet(&ctx, &hdr, NULL); closed(p);
    host_stop_writer(&ctx, p.host); destroy_pair(p);
    pthread_mutex_destroy(&ctx.client_mu);
    acc = reserve(&s, MD_CAP_INPUT); p = pair(); send_proof(p, &acc);
    ctx = context(&s);
    MD_CHECK(host_bind_candidate(&ctx, p.host) == 0); ack(p, MD_CAP_INPUT);
    ctx.client = p.host;
    unsigned actions = action_calls;
    hdr.type = MD_PKT_ACTION;
    handle_client_packet(&ctx, &hdr, NULL);
    MD_CHECK(action_calls == actions); closed(p); destroy_pair(p);
}
typedef struct { MdStreamServer *server; MdStream *stream; } AttendedTlsAccept;
static void *attended_tls_accept(void *data) {
    AttendedTlsAccept *accept = data;
    accept->stream = md_stream_server_accept(accept->server, 5000);
    return NULL;
}

static Pair pinned_pair(void) {
    MdStreamTlsConfig tls = {.enabled = true};
    MdStreamServer *server = md_stream_server_create_tls("::1", 0, &tls);
    char pin[65];
    if (!server || md_stream_server_tls_fingerprint(server, pin)) abort();
    AttendedTlsAccept accept = {.server = server};
    pthread_t thread;
    if (pthread_create(&thread, NULL, attended_tls_accept, &accept)) abort();
    tls.cert_sha256 = pin;
    MdStream *peer = md_stream_connect_tls("::1", md_stream_server_port(server), 5000, &tls);
    pthread_join(thread, NULL);
    md_stream_server_destroy(server);
    if (!peer || !accept.stream || !md_stream_is_tls(peer)) abort();
    return (Pair){peer, accept.stream};
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool want_write;
} WriteBarrier;

static void write_barrier_log(MdLogLevel level, const char *tag, const char *msg, void *arg) {
    (void)level;
    WriteBarrier *b = arg;
    if (strcmp(tag, "stream") || strcmp(msg, "TLS write waiting (WANT_WRITE)")) return;
    pthread_mutex_lock(&b->mu);
    b->want_write = true;
    pthread_cond_signal(&b->cv);
    pthread_mutex_unlock(&b->mu);
}

static void *saturate_video(void *arg) {
    HostCtx *ctx = arg;
    uint8_t *video = calloc(1, MD_STREAM_MAX_PAYLOAD);
    if (!video) abort();
    MdEncodedPacket pkt = {.data = video, .size = MD_STREAM_MAX_PAYLOAD, .is_key = true};
    on_encoded(&pkt, ctx);
    free(video);
    return NULL;
}

static void test_saturated_send(void) {
    MdSession s;
    MdSessionAccept acc = reserve(&s, MD_CAP_VIDEO);
    Pair p = pinned_pair();
    HostCtx ctx = context(&s);
    if (pthread_mutex_init(&ctx.client_mu, NULL)) abort();
    send_proof(p, &acc);
    if (md_test_failures || host_bind_candidate(&ctx, p.host)) abort();
    ack(p, MD_CAP_VIDEO);
    if (md_test_failures) abort();
    if (host_start_writer(&ctx, p.host)) abort();
    int small = 32768;
    if (md_socket_setopt(md_stream_get_fd(p.host), SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) ||
        md_socket_setopt(md_stream_get_fd(p.peer), SOL_SOCKET, SO_RCVBUF, &small, sizeof(small))) abort();

    WriteBarrier b = {.mu = PTHREAD_MUTEX_INITIALIZER};
    if (md_cond_init_monotonic(&b.cv)) abort();
    md_log_set_level(MD_LOG_DEBUG);
    md_log_set_sink(write_barrier_log, &b);
    pthread_t producer;
    if (pthread_create(&producer, NULL, saturate_video, &ctx)) abort();
    pthread_join(producer, NULL); /* enqueue must return even without a reader */
    pthread_mutex_lock(&b.mu);
    uint64_t deadline = md_monotonic_ns() + 5000000000ULL;
    while (!b.want_write) {
        if (md_cond_timedwait_until(&b.cv, &b.mu, deadline)) {
            fprintf(stderr, "fixture did not observe WANT_WRITE\n");
            abort();
        }
    }
    pthread_mutex_unlock(&b.mu);
    /* No FIN/RST and no reader since the ACK. Inbound I/O must wake on
     * write failure alone, before either peer is torn down by the fixture. */
    int locked = pthread_mutex_trylock(&ctx.client_mu);
    if (!locked) pthread_mutex_unlock(&ctx.client_mu);
    fprintf(stderr, "WANT_WRITE proven; client_mu %s\n", locked == EBUSY ? "held" : "available");
    MD_CHECK(locked == 0);
    /* While one frame is in flight, fill the video FIFO with deltas, then
     * overflow it. Do not count any of these as sent; require a new IDR. */
    atomic_store(&ctx.sync.keyframe_req, false);
    uint8_t byte = 1;
    MdEncodedPacket delta = {.data = &byte, .size = 1};
    for (unsigned i = 0; i < HOST_VIDEO_PACKETS + 2; i++) on_encoded(&delta, &ctx);
    pthread_mutex_lock(&ctx.client_mu);
    MD_CHECK(!ctx.writer.video.count && ctx.writer.awaiting_idr);
    MD_CHECK(atomic_load(&ctx.sync.keyframe_req) && !ctx.frames_sent && ctx.pkt_seq == 1);
    pthread_mutex_unlock(&ctx.client_mu);
    MdPacketHeader hdr;
    uint8_t *body = NULL;
    MD_CHECK(md_stream_recv(p.host, &hdr, &body, 5000) < 0);
    MD_CHECK(!body && !md_stream_is_connected(p.host) && md_stream_is_connected(p.peer));
    host_finish_client(&ctx, p.host);
    MD_CHECK(!ctx.client && !ctx.frames_sent && s.state == MD_SESSION_IDLE && !s.stream_token[0]);
    md_stream_destroy(p.peer);
    md_log_set_sink(NULL, NULL);
    md_log_set_level(MD_LOG_INFO);
    pthread_cond_destroy(&b.cv);
    pthread_mutex_destroy(&b.mu);

    MdSessionAccept fresh = reserve(&s, MD_CAP_VIDEO);
    MD_CHECK(strcmp(fresh.stream_token, acc.stream_token));
    Pair stale = pinned_pair(); send_proof(stale, &acc);
    MD_CHECK(host_bind_candidate(&ctx, stale.host) < 0);
    closed(stale); destroy_pair(stale);
    p = pinned_pair(); send_proof(p, &fresh);
    MD_CHECK(host_bind_candidate(&ctx, p.host) == 0);
    ack(p, MD_CAP_VIDEO);
    MD_CHECK(host_start_writer(&ctx, p.host) == 0);
    uint8_t video[] = {0, 0, 0, 1, 0x65};
    MdEncodedPacket idr = {.data = video, .size = sizeof(video), .is_key = true,
        .tag = host_frame_tag(ctx.control_epoch, host_capture_sync_frame_tag(&ctx.sync))};
    on_encoded(&idr, &ctx);
    body = NULL;
    MD_CHECK(md_stream_recv(p.peer, &hdr, &body, 1000) == 0 && hdr.type == MD_PKT_VIDEO_FRAME &&
             hdr.sequence == 0 && hdr.payload_len == sizeof(video) && body && !memcmp(body, video, sizeof(video)));
    free(body);
    host_finish_client(&ctx, p.host);
    md_stream_destroy(p.peer);
    pthread_mutex_destroy(&ctx.client_mu);
}

/* Exercise the real human-grant branch with the listener's actual certificate,
 * then bind and tear down pinned TLS through both revocation paths. No desktop,
 * relay, fabricated fingerprint or token-before-pin shortcut in this case. */
static void test_attended_tls_revocation(void) {
    for (unsigned cancel = 0; cancel < 2; ++cancel) {
        MdHostAccess access;
        MD_CHECK(md_host_access_init(&access) == 0);
        MdSession session; md_session_init(&session);
        HostCtx ctx = context(&session);
        ctx.access = &access;
        InputRecording r = {0};
        MdInput input = {.vtable = &record_backend, .backend_data = &r};
        ctx.input = &input;
        pthread_mutex_init(&ctx.input_mu, NULL);
        ctx.sync.input_mu = &ctx.input_mu;
        pthread_mutex_init(&ctx.client_mu, NULL);
        ctx.session_req_ch = go_channel_create(1);
        const char *peer = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
        MdSessionRequest request = {.capabilities = MD_CAP_VIDEO | MD_CAP_INPUT,
                                    .tree_format = MD_TREE_FORMAT_COMPACT, .input_edges = true};
        MD_CHECK(md_session_request_prepare(&request, time(NULL), 60) == 0);
        MD_CHECK(md_host_access_enqueue(&access, peer, &request, time(NULL)) == 0);
        MdHostAccessSnapshot v;
        md_host_access_snapshot(&access, time(NULL), &v);
        MD_CHECK(md_host_access_decide(&access, v.generation, v.revision,
            request.request_id, true, false, MD_CAP_VIDEO | MD_CAP_INPUT, MD_HOST_ACCESS_CAPS,
            time(NULL), NULL) == 0);
        MD_CHECK(host_has_request(&ctx) && ctx.grant_source == MD_HOST_GRANT_ONCE);
        ctx.pending_req.stream_tls = false;
        MD_CHECK(host_accept_request(&ctx, NULL, "legacy-attended", true) < 0);
        MD_CHECK(session.state == MD_SESSION_IDLE && !session.stream_token[0]);
        ctx.pending_req.stream_tls = true;
        MdStreamTlsConfig tls = {.enabled = true};
        MdStreamServer *server = md_stream_server_create_tls("::1", 0, &tls);
        MD_CHECK(server);
        MD_CHECK(md_stream_server_tls_fingerprint(server, ctx.tls_cert_sha256) == 0);
        MD_CHECK(host_accept_request(&ctx, NULL, "negotiated-id", false) == 0);
        MD_CHECK(host_publish_session_accept(&ctx, NULL) == 0);
        MD_CHECK(!strcmp(published.tls_cert_sha256, ctx.tls_cert_sha256));
        MD_CHECK(!strcmp(published.request_id, request.request_id));
        MD_CHECK(published.input_edges && published.granted == (MD_CAP_VIDEO | MD_CAP_INPUT) && published.stream_token[0]);
        AttendedTlsAccept accept = {.server = server};
        pthread_t thread;
        MD_CHECK(pthread_create(&thread, NULL, attended_tls_accept, &accept) == 0);
        tls.cert_sha256 = published.tls_cert_sha256;
        Pair p = {.peer = md_stream_connect_tls("::1", md_stream_server_port(server), 5000, &tls)};
        pthread_join(thread, NULL); p.host = accept.stream;
        MD_CHECK(p.peer && p.host && md_stream_is_tls(p.peer) && md_stream_is_tls(p.host));
        send_proof(p, &published); /* only after the pinned handshake above */
        MD_CHECK(host_bind_candidate(&ctx, p.host) == 0);
        ack(p, MD_CAP_VIDEO | MD_CAP_INPUT);
        MD_CHECK(!session.stream_token[0]);
        ctx.client = p.host;
        hold_repeating_input(&ctx);
        if (cancel) {
            char json[128];
            snprintf(json, sizeof(json),
                "{\"type\":\"session_cancel\",\"v\":1,\"request_id\":\"%s\"}", request.request_id);
            MdNostrDmInfo info = {.live = true};
            host_handle_dm(peer, json, &info, &ctx);
        } else {
            md_host_access_snapshot(&access, time(NULL), &v);
            MD_CHECK(md_host_access_kick(&access, v.generation, v.revision, session.session_id) == 0);
        }
        MD_CHECK(!md_host_access_valid(&access, request.request_id));
        /* The policy watcher closes even before the serve loop next dispatches. */
        closed(p);
        MdPacketHeader hdr = {.type = MD_PKT_PING};
        handle_client_packet(&ctx, &hdr, NULL);
        closed(p);
        host_finish_client(&ctx, p.host);
        check_released(&r);
        MD_CHECK(!ctx.client && session.state == MD_SESSION_IDLE && !session.stream_token[0]);
        md_host_access_snapshot(&access, time(NULL), &v);
        MD_CHECK(!v.occupied && !ctx.session_requested);
        md_stream_destroy(p.peer);
        md_stream_server_destroy(server);
        go_channel_close(ctx.session_req_ch); go_channel_unref(ctx.session_req_ch);
        pthread_mutex_destroy(&ctx.client_mu);
        pthread_mutex_destroy(&ctx.input_mu);
        md_host_access_destroy(&access);
    }
}

static void test_legacy_tls_refusal(void) {
    MdSession session; md_session_init(&session);
    HostCtx ctx = context(&session);
    MD_CHECK(md_session_request_prepare(&ctx.pending_req, time(NULL), 30) == 0);
    ctx.pending_req.stream_tls = false;
    unsigned before = publish_calls;
    MD_CHECK(host_accept_request(&ctx, (MdNostr *)(uintptr_t)1, "legacy", true) < 0);
    MD_CHECK(!session.stream_token[0]);
    MD_CHECK(host_publish_session_accept(&ctx, NULL) < 0);
    MD_CHECK(publish_calls == before && !session.stream_token[0]);
}

static void test_late_publication(void) {
    MdSession s; md_session_init(&s);
    MD_CHECK(md_session_accept(&s, "negotiated-id", MD_CAP_VIDEO) == 0);
    HostCtx ctx = context(&s);
    Pair p = pair(); /* Listener ready before acceptance. */
    unsigned before = publish_calls;
    MD_CHECK(!s.stream_token[0]); /* Backend startup cannot spend token lifetime. */
    /* An uncorrelated request cannot be answered or mint a token (md-6ns). */
    MD_CHECK(host_publish_session_accept(&ctx, NULL) < 0);
    MD_CHECK(publish_calls == before && !s.stream_token[0]);
    MD_CHECK(md_session_request_prepare(&ctx.pending_req, (int64_t)time(NULL), 30) == 0);
    MD_CHECK(host_publish_session_accept(&ctx, NULL) == 0);
    MD_CHECK(publish_calls == before + 1 && s.stream_token[0]);
    MD_CHECK(strcmp(published.request_id, ctx.pending_req.request_id) == 0);
    send_proof(p, &published);
    MD_CHECK(host_bind_candidate(&ctx, p.host) == 0); ack(p, MD_CAP_VIDEO);
    destroy_pair(p);
}
static void test_expiry_and_strict_json(void) {
    MdSession s; MdSessionAccept acc = reserve(&s, MD_CAP_VIDEO);
    char *proof = md_session_bind_to_json(&acc);
    MD_CHECK(md_session_consume_binding(&s, (uint8_t *)proof, strlen(proof), s.stream_deadline_ms) < 0);
    MD_CHECK(s.state != MD_SESSION_ACTIVE && !s.stream_token[0]); free(proof);
    acc = reserve(&s, MD_CAP_VIDEO); proof = md_session_bind_to_json(&acc);
    size_t len = strlen(proof);
    char *trailing = malloc(len + 3); MD_CHECK(trailing);
    memcpy(trailing, proof, len); memcpy(trailing + len, "{}", 3);
    MD_CHECK(md_session_consume_binding(&s, (uint8_t *)trailing, len + 2, 1) < 0);
    proof[len / 2] = '\0';
    MD_CHECK(md_session_consume_binding(&s, (uint8_t *)proof, len, 1) < 0);
    free(trailing); free(proof);
}
/* Real private-relay policy -> negotiated token -> production stream gates.
 * Desktop boundaries above are instrumented; no GUI backend is started. */
static cJSON *deny_call(const char *, const char *, const char *, int, const char *);
#ifndef _WIN32
static void test_cli_feature_grants(const char *socket, MdNostr *n, MdHostAccess *access,
                                    const char *client);
static void test_cli_feature_locked(const char *socket, MdNostr *n, const char *client);
#endif

static void test_relay_grant(const char *url, uint32_t expected, const char *manager_socket,
                             bool locked) {
    const char *urls[] = {url};
    MdNostrConfig cfg = {
        .sk_hex = "0000000000000000000000000000000000000000000000000000000000000001",
        .relay_urls = urls, .relay_count = 1,
    };
    const char *client = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
    MdHostAccess access;
    if (manager_socket) {
        MD_CHECK(!md_host_access_init(&access));
        md_host_access_set_features(&access, MD_FEATURE_SCREENSHOT);
    }
    MdNostrCallbacks callbacks = {.on_acl_winner = md_host_access_project, .acl_userdata = &access};
    MdNostr *n = md_nostr_create(&cfg, manager_socket ? &callbacks : NULL);
    MD_CHECK(n);
    MdAllowlistEntry *entries = NULL;
    size_t count = 0;
    MD_CHECK(md_nostr_allowlist_snapshot(n, &entries, &count) == 0);
    MdManagementIpc *ipc = NULL;
#ifndef _WIN32
    if (manager_socket && locked) {
        /* A newer writer's feature vocabulary: readable, never rewritable here. */
        MD_CHECK(count == 1 && !strcmp(entries[0].pubkey_hex, client) && entries[0].feature_locked);
        MD_CHECK(md_nostr_granted_capabilities(n, client, UINT32_MAX) == expected);
        free(entries);
        ipc = md_management_start(&access, n, NULL, manager_socket, MD_HOST_ACCESS_CAPS, NULL, NULL);
        MD_CHECK(ipc);
        test_cli_feature_locked(manager_socket, n, client);
        md_management_stop(ipc);
        md_nostr_destroy(n);
        md_host_access_destroy(&access);
        return;
    }
#else
    /* The locked-vocabulary fixture drives the POSIX management CLI; never
     * silently run the unlocked fixture in its place. */
    MD_CHECK(!locked);
#endif
    if (manager_socket) {
        /* Exactly the same legacy membership and base grant as the preceding
         * fixture, plus a separate private feature record. The base lookup
         * still uses c7e38e2's p/metadesk-caps-only entry_grant logic. */
        MD_CHECK(count == 1 && !strcmp(entries[0].pubkey_hex, client) &&
            entries[0].features == MD_FEATURE_SCREENSHOT);
        ipc = md_management_start(&access, n, NULL, manager_socket,
            MD_HOST_ACCESS_CAPS, NULL, NULL);
        MD_CHECK(ipc);
        cJSON *j = deny_call(manager_socket, "access.set", client, MD_CAP_VIDEO,
            "feature_vocabulary_required");
        cJSON_Delete(j);
        j = deny_call(manager_socket, "access.remove", client, -1, "feature_vocabulary_required");
        cJSON_Delete(j);
        free(entries);
        entries = NULL;
        MD_CHECK(!md_nostr_allowlist_snapshot(n, &entries, &count));
        MD_CHECK(count == 1 && entries[0].features == MD_FEATURE_SCREENSHOT);
    }
    free(entries);
    uint32_t granted = md_nostr_granted_capabilities(n, client, UINT32_MAX);
    MD_CHECK(granted == expected);
    MD_CHECK(md_nostr_granted_capabilities(n, client, MD_CAP_INPUT) ==
             (expected & MD_CAP_INPUT));
    MD_CHECK(md_nostr_granted_capabilities(n, client, 0) == 0);
    MdSession negotiation; md_session_init(&negotiation);
    HostCtx request = context(&negotiation);
    snprintf(request.pending_client_pk, sizeof(request.pending_client_pk), "%s", client);
    request.pending_req.capabilities = MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT;
    request.pending_req.tree_format = MD_TREE_FORMAT_COMPACT;
    MD_CHECK(host_accept_request(&request, n, "negotiated-id", false) == (expected ? 0 : -1));
    MD_CHECK(negotiation.state == (expected ? MD_SESSION_NEGOTIATING : MD_SESSION_IDLE));
    MD_CHECK(negotiation.capabilities == expected && !negotiation.stream_token[0]);
    for (unsigned action = 0; granted == MD_CAP_VIDEO && action < 2; action++) {
        MdSession s; md_session_init(&s);
        HostCtx ctx = request; ctx.session = &s;
        MD_CHECK(host_accept_request(&ctx, n, "negotiated-id", false) == 0);
        MdSessionAccept acc;
        MD_CHECK(md_session_prepare_binding(&s, &acc, (uint64_t)md_now_ms()) == 0);
        Pair p = pair(); send_proof(p, &acc);
        MD_CHECK(host_bind_candidate(&ctx, p.host) == 0);
        ack(p, MD_CAP_VIDEO); ctx.client = p.host;
        unsigned trees = tree_calls; host_send_initial_tree(&ctx);
        MD_CHECK(tree_calls == trees);
        uint8_t input[MD_INPUT_EVENT_HDR_LEN + MD_INPUT_EVENT_TAG_LEN];
        MD_CHECK(md_input_event_pack(input, sizeof(input), MD_INPUT_EV_MOVE, 0, 1, 2,
                                     NULL, 0, TEST_FRAME_W, TEST_FRAME_H, 0));
        MdPacketHeader hdr = { .type = action ? MD_PKT_ACTION : MD_PKT_INPUT,
                               .payload_len = sizeof(input) };
        unsigned moves = input_calls, actions = action_calls;
        handle_client_packet(&ctx, &hdr, input);
        MD_CHECK(input_calls == moves && action_calls == actions);
        closed(p); destroy_pair(p);
    }
    if (granted == MD_CAP_VIDEO && !manager_socket) {
        /* An acknowledged live edit on this same bridge must affect the next
         * production acceptance, without minting a reservation. */
        MD_CHECK(md_nostr_allowlist_add(n, client, "none") == 0);
        md_session_init(&negotiation);
        MD_CHECK(host_accept_request(&request, n, "next-session", false) < 0);
        MD_CHECK(negotiation.state == MD_SESSION_IDLE && !negotiation.stream_token[0]);
    } else if (!granted) {
        /* Editing another principal must not turn malformed/truncated scope
         * records into valid grants, either locally or after a fresh REQ. */
        MD_CHECK(md_nostr_allowlist_add(n,
            "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798", "video") == 0);
        MD_CHECK(md_nostr_granted_capabilities(n, client, UINT32_MAX) == 0);
        md_nostr_destroy(n);
        n = md_nostr_create(&cfg, NULL); MD_CHECK(n);
        MD_CHECK(md_nostr_allowlist_snapshot(n, &entries, &count) == 0);
        free(entries);
        md_session_init(&negotiation);
        MD_CHECK(host_accept_request(&request, n, "reloaded-session", false) < 0);
        MD_CHECK(negotiation.state == MD_SESSION_IDLE && !negotiation.stream_token[0]);
    }
    if (manager_socket) {
        const int64_t now = time(NULL);
        const uint32_t bit = MD_FEATURE_SCREENSHOT;
        MdSessionRequest req = {.capabilities = MD_CAP_VIDEO, .live_grants = true, .features = bit};
        MD_CHECK(!md_session_request_prepare(&req, now, 30));
        MD_CHECK(md_host_access_auto_features(&access, client, &req, MD_CAP_VIDEO, bit, now) ==
            MD_HOST_ADMISSION_RESERVED);
        md_session_init(&negotiation);
        MD_CHECK(!md_session_accept(&negotiation, "negotiated-id", MD_CAP_VIDEO));
        negotiation.features = bit;
        MdSessionAccept acc;
        MD_CHECK(md_host_access_prepare(&access, req.request_id, &negotiation, &acc, true));
        char *proof = md_session_bind_to_json(&acc);
        MD_CHECK(proof && md_host_access_bound(&access, req.request_id, &negotiation,
            (const uint8_t *)proof, strlen(proof), true, UINT64_MAX));
        free(proof);
        MD_CHECK(md_host_access_grant_update(&access, req.request_id).grants.features == bit);
        /* Stage a real same-version local deny, then reallow against the
         * same relay winner before any worker reads the slot. */
        MD_CHECK(md_nostr_local_revoke(n, client, NULL, NULL, NULL) == MD_LOCAL_DENY_OK);
        MD_CHECK(!md_nostr_granted_capabilities(n, client, UINT32_MAX));
        MD_CHECK(md_nostr_local_reallow(n, client) == MD_LOCAL_DENY_OK);
        MD_CHECK(md_nostr_granted_capabilities(n, client, UINT32_MAX) == MD_CAP_VIDEO);
        MdHostGrantUpdate ended = md_host_access_grant_update(&access, req.request_id);
        MD_CHECK(ended.send_end && !ended.grants.granted && !ended.grants.features);
#ifndef _WIN32
        test_cli_feature_grants(manager_socket, n, &access, client);
#endif
        md_management_stop(ipc);
    }
    md_nostr_destroy(n);
    if (manager_socket) md_host_access_destroy(&access);
}
/* ── md-6ns: request correlation over a history-retaining private relay ──
 * Real host_handle_dm/host_accept_request/host_publish_session_accept and real
 * NIP-17 bridges. The client probe applies the managed client's acceptance
 * rule (md_session_accept_matches_request). Waits are on DM callbacks; the
 * timed waits are deadlock bounds only. Throwaway keys 2 (host), 3 (client). */
#define HIST_HOST_SK "0000000000000000000000000000000000000000000000000000000000000002"
#define HIST_CLIENT_SK "0000000000000000000000000000000000000000000000000000000000000003"
static const char *hist_nip5f_socket;
static bool hist_early_accept;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    HostCtx *host;               /* host probe: forward to the real gate */
    MdSessionRequest req;        /* client probe: its current request */
    bool armed, matched_live;
    MdSessionAccept accepted;
    unsigned matched, rejections, ignored_history, ignored_live, host_history, host_live;
    char rejection_reason[sizeof(((MdSessionReject *)0)->reason)];
} HistProbe;

static void hist_init(HistProbe *p, HostCtx *host) {
    memset(p, 0, sizeof(*p));
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->host = host;
}
static void hist_free(HistProbe *p) {
    OPENSSL_cleanse(p->accepted.stream_token, sizeof(p->accepted.stream_token));
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
}
static void hist_host_dm(const char *pk, const char *content,
                         const MdNostrDmInfo *info, void *ud) {
    HistProbe *p = ud;
    host_handle_dm(pk, content, info, p->host);
    pthread_mutex_lock(&p->mu);
    if (info->live) p->host_live++; else p->host_history++;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
}
static void hist_client_dm(const char *pk, const char *content,
                           const MdNostrDmInfo *info, void *ud) {
    HistProbe *p = ud;
    MdSessionAccept acc;
    MdSessionReject reject;
    (void)pk;
    if (md_session_reject_from_json(content, &reject) == 0) {
        pthread_mutex_lock(&p->mu);
        if (p->armed && md_session_reject_matches_request(&reject, &p->req,
                                                         info->rumor_created_at)) {
            p->rejections++;
            strcpy(p->rejection_reason, reject.reason);
            p->armed = false;
        }
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
        return;
    }
    if (md_session_accept_from_json(content, &acc) != 0) return;
    pthread_mutex_lock(&p->mu);
    if (p->armed && md_session_accept_matches_request(&acc, &p->req, info->rumor_created_at)) {
        p->accepted = acc;
        p->matched_live = info->live;
        p->armed = false;
        p->matched++;
    } else if (info->live) {
        p->ignored_live++;
    } else {
        p->ignored_history++;
    }
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
}
static bool hist_wait(HistProbe *p, const unsigned *counter, unsigned target) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 20; /* deadlock bound, not a delivery timer */
    pthread_mutex_lock(&p->mu);
    int rc = 0;
    while (*counter < target && rc == 0)
        rc = pthread_cond_timedwait(&p->cv, &p->mu, &deadline);
    bool ok = *counter >= target;
    pthread_mutex_unlock(&p->mu);
    return ok;
}
static void hist_request_result(const char *id, bool ok, void *data) {
    (void)id; (void)ok; (void)data;
}

static MdNostr *hist_bridge_n(const char **urls, int count, const char *sk,
                              MdNostrDmCallback cb, HistProbe *p) {
    MdSigner *signer = NULL;
    if (hist_nip5f_socket && !strcmp(sk, HIST_HOST_SK)) {
        signer = md_signer_create_nip5f(hist_nip5f_socket);
        MD_CHECK(signer);
    }
    MdNostrConfig cfg = { .sk_hex = signer ? NULL : sk, .signer = signer,
                          .relay_urls = urls, .relay_count = count };
    MdNostrCallbacks cbs = { .on_dm = cb, .dm_userdata = p,
        .on_client_request_result = hist_early_accept && cb == hist_client_dm ? hist_request_result : NULL,
        .on_acl_winner = p && p->host && p->host->access ? md_host_access_project : NULL,
        .acl_userdata = p && p->host ? p->host->access : NULL };
    MdNostr *n = md_nostr_create(&cfg, &cbs);
    md_signer_destroy(signer);
    MD_CHECK(n);
    /* The host waits for the catch-up boundary before announcing; the early
     * accept viewer deliberately starts without its inbox EOSE. */
    if (!hist_early_accept || cb != hist_client_dm)
        MD_CHECK(n && md_nostr_wait_history(n, 10000) == 0);
    if (p && p->host) {
        /* The production gate now requires a loaded policy. Grant only the
         * disposable client instead of exercising a synthetic open ACL. */
        MdSigner *client = md_signer_create_direct(HIST_CLIENT_SK);
        char *peer = NULL;
        MD_CHECK(client && !md_signer_get_pubkey(client,&peer));
        MD_CHECK(peer && !md_nostr_allowlist_add(n,peer,"video,input"));
        free(peer);
        md_signer_destroy(client);
    }
    return n;
}
static MdNostr *hist_bridge(const char *url, const char *sk, MdNostrDmCallback cb,
                            HistProbe *p) {
    const char *urls[] = {url};
    return hist_bridge_n(urls, 1, sk, cb, p);
}
static void hist_decoy(MdNostr *host, const char *client_pk, bool correlated) {
    MdSessionAccept other = { .granted = MD_CAP_VIDEO, .tree_format = MD_TREE_FORMAT_COMPACT };
    snprintf(other.session_id, sizeof(other.session_id), "%s",
             correlated ? "other-request" : "uncorrelated");
    memset(other.stream_token, 'a', 64);
    if (correlated) {
        MdSessionRequest elsewhere = {0};
        MD_CHECK(md_session_request_prepare(&elsewhere, (int64_t)time(NULL), 30) == 0);
        memcpy(other.request_id, elsewhere.request_id, sizeof(other.request_id));
    }
    char *json = md_session_accept_to_json(&other);
    MD_CHECK(json && md_nostr_send_session_accept(host, client_pk, json) == 0);
    free(json);
}

static void projection_stage(const char *name) {
    printf("P21 %s\n", name); fflush(stdout);
    char line[4];
    if (!fgets(line, sizeof(line), stdin)) abort();
}

static void projection_wait(MdNostr *n, uint64_t baseline, uint64_t winners) {
    MdNostrAclState state = (MdNostrAclState)-1;
    uint64_t version = 0;
    do {
        if (md_nostr_allowlist_wait_change(n, &state, &version)) abort();
    } while (version < baseline + winners);
    MD_CHECK(version == baseline + winners);
}

static MdHostAccessSnapshot projection_slot(HostCtx *ctx) {
    MdHostAccessSnapshot view;
    md_host_access_snapshot(ctx->access, time(NULL), &view);
    return view;
}

static void projection_request(HostCtx *ctx, const char *peer, bool once) {
    MdSessionRequest req = {.capabilities = MD_CAP_VIDEO | MD_CAP_INPUT, .tree_format = MD_TREE_FORMAT_COMPACT};
    MD_CHECK(!md_session_request_prepare(&req, time(NULL), 90));
    if (once) {
        MD_CHECK(!md_host_access_enqueue(ctx->access,peer,&req,time(NULL)));
        MdHostAccessSnapshot v = projection_slot(ctx);
        MD_CHECK(!md_host_access_decide(ctx->access,v.generation,v.revision,req.request_id,
            true,false,req.capabilities,MD_HOST_ACCESS_CAPS,time(NULL),NULL));
    } else {
        char *json = md_session_request_to_json(&req);
        MdNostrDmInfo info = {.live=true,.rumor_created_at=req.issued_at};
        host_handle_dm(peer,json,&info,ctx);
        free(json);
    }
    MD_CHECK(host_has_request(ctx));
    MD_CHECK(ctx->grant_source == (once ? MD_HOST_GRANT_ONCE : MD_HOST_GRANT_REMEMBERED));
    MD_CHECK(!host_accept_request(ctx,ctx->nostr,"negotiated-id",false));
}

static Pair projection_bind(HostCtx *ctx) {
    unsigned count = publish_calls;
    MD_CHECK(!host_publish_session_accept(ctx,NULL));
    MD_CHECK(publish_calls == count + 1);
    Pair p = pair(); send_proof(p,&published);
    MD_CHECK(!host_bind_candidate(ctx,p.host));
    ack(p,MD_CAP_VIDEO|MD_CAP_INPUT);
    MD_CHECK(!host_start_writer(ctx,p.host));
    return p;
}

static int projection_at_proof(MdSession *s, const uint8_t *proof, size_t len,
                               uint64_t deadline_ms, void *data) {
    HostCtx *ctx = data;
    uint64_t version = projection_slot(ctx).applied_acl_version;
    projection_stage("before-proof-commit");
    projection_wait(ctx->nostr,version,1);
    return host_commit_proof(s,proof,len,deadline_ms,ctx);
}

static void projection_test_point(MdNostrTestPoint point, void *data) {
    atomic_bool *reflect = data;
    if (point == MD_NOSTR_TEST_ALLOWLIST_RECEIVED && atomic_exchange(reflect,false)) {
        puts("P21 reflected"); fflush(stdout);
    }
}

typedef struct { MdHostAccess *access; MdHostRequest claim; int result; } ProjectionRemember;
static void projection_remember(const MdNostrAclView *policy, void *data) {
    ProjectionRemember *remember = data;
    MdHostRequest *q = &remember->claim;
    remember->result = md_host_access_remembered(remember->access,q,
        policy->loaded && policy->grant(policy->policy,q->peer)==q->granted,time(NULL));
}

static void test_relay_projection(const char *url) {
    const char *urls[] = {url};
    const char *peer = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
    MdNostrConfig cfg = {
        .sk_hex="0000000000000000000000000000000000000000000000000000000000000001",
        .relay_urls=urls,.relay_count=1,
    };
    MdHostAccess access; MD_CHECK(!md_host_access_init(&access));
    MdSession s; md_session_init(&s);
    HostCtx ctx = context(&s);
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu,NULL));
    ctx.access = &access;
    ctx.supported_caps = MD_HOST_ACCESS_CAPS;
    ctx.session_req_ch = go_channel_create(1);
    MdNostrCallbacks callbacks = {.on_acl_winner=md_host_access_project,.acl_userdata=&access};
    MdNostr *n = md_nostr_create(&cfg,&callbacks); ctx.nostr=n;
    MdAllowlistEntry *entries=NULL; size_t count=0;
    MD_CHECK(!md_nostr_allowlist_snapshot(n,&entries,&count)); free(entries);

    /* Remembering an already-winning grant doesn't publish a new event, but
     * must complete the claim in the same ACL transaction. */
    MdSessionRequest req = {.capabilities=MD_CAP_VIDEO|MD_CAP_INPUT};
    MD_CHECK(!md_session_request_prepare(&req,time(NULL),30));
    MD_CHECK(!md_host_access_enqueue(&access,peer,&req,time(NULL)));
    MdHostAccessSnapshot pending=projection_slot(&ctx);
    ProjectionRemember remember={.access=&access,.result=-1};
    MD_CHECK(!md_host_access_decide(&access,pending.generation,pending.revision,req.request_id,
        true,true,req.capabilities,MD_HOST_ACCESS_CAPS,time(NULL),&remember.claim));
    MD_CHECK(!md_nostr_allowlist_add_committed(n,peer,"video,input",projection_remember,&remember));
    MD_CHECK(!remember.result && host_has_request(&ctx) && ctx.grant_source==MD_HOST_GRANT_REMEMBERED);
    host_rearm_request(&ctx);

    projection_request(&ctx,peer,false);
    uint64_t version = projection_slot(&ctx).applied_acl_version;
    projection_stage("remove-readd-before-token");
    projection_wait(n,version,2);
    MD_CHECK(projection_slot(&ctx).revoked);
    MD_CHECK(host_publish_session_accept(&ctx,NULL)<0 && !s.stream_token[0]);
    host_rearm_request(&ctx);

    projection_request(&ctx,peer,false);
    MD_CHECK(!host_publish_session_accept(&ctx,NULL));
    Pair p=pair(); send_proof(p,&published);
    MD_CHECK(md_stream_accept_binding_commit(p.host,&s,projection_at_proof,&ctx)<0);
    closed(p); destroy_pair(p); host_rearm_request(&ctx);

    projection_stage("restore");
    projection_wait(n,version+3,1);
    projection_request(&ctx,peer,false);
    p=projection_bind(&ctx);
    MdHostAccessSnapshot v=projection_slot(&ctx);
    projection_stage("stale-duplicate-increase");
    projection_wait(n,v.applied_acl_version,1);
    MD_CHECK(projection_slot(&ctx).revision==v.revision);
    MD_CHECK(projection_slot(&ctx).active.granted==(MD_CAP_VIDEO|MD_CAP_INPUT));
    projection_stage("reduce-bound");
    projection_wait(n,v.applied_acl_version+1,1);
    v=projection_slot(&ctx);
    MD_CHECK(v.active.granted==MD_CAP_VIDEO && v.legacy_reduced && v.ceiling==(MD_CAP_VIDEO|MD_CAP_INPUT));
    closed(p); /* No keepalive, dispatch or user action drives the close. */
    MD_CHECK(!dispatch_move(&ctx,1,2,TEST_FRAME_W,TEST_FRAME_H,0,false));
    host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);

    version=v.applied_acl_version;
    for (unsigned i=0;i<3;i++) {
        projection_stage("restore"); projection_wait(n,version++,1);
        projection_request(&ctx,peer,false); p=projection_bind(&ctx);
        projection_stage((const char *[]){"unreadable","review","zero"}[i]);
        projection_wait(n,version++,1);
        MD_CHECK(projection_slot(&ctx).revoked && projection_slot(&ctx).active.granted==0);
        closed(p); host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
    }

    projection_request(&ctx,peer,true); p=projection_bind(&ctx);
    projection_stage("restore"); projection_wait(n,version++,1);
    projection_stage("unreadable"); projection_wait(n,version++,1);
    MD_CHECK(md_stream_is_connected(p.host) && host_policy_permit(&ctx,MD_CAP_INPUT));
    host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);

    projection_stage("restore"); projection_wait(n,version++,1);
    projection_request(&ctx,peer,false); p=projection_bind(&ctx);
    projection_stage("auth-required");
    MdNostrAclState state = MD_NOSTR_ACL_LOADED;
    MD_CHECK(!md_nostr_allowlist_wait_change(n,&state,&version));
    MD_CHECK(state!=MD_NOSTR_ACL_LOADED && host_policy_permit(&ctx,MD_CAP_INPUT));
    projection_stage("auth-ok");
    while (state!=MD_NOSTR_ACL_LOADED) MD_CHECK(!md_nostr_allowlist_wait_change(n,&state,&version));
    MD_CHECK(md_stream_is_connected(p.host) && host_policy_permit(&ctx,MD_CAP_INPUT));
    projection_stage("closed");
    MD_CHECK(!md_nostr_allowlist_wait_change(n,&state,&version));
    MD_CHECK(state!=MD_NOSTR_ACL_LOADED && md_stream_is_connected(p.host));
    HostAuto denied = {.ctx=&ctx,.peer=peer,.request=&ctx.pending_req,.admission=MD_HOST_ADMISSION_DROP};
    MD_CHECK(!md_nostr_with_host_acl(n,host_auto_under_acl,&denied));
    MD_CHECK(denied.grant==0 && denied.admission==MD_HOST_ADMISSION_DROP);
    projection_stage("reconnect");
    while (state!=MD_NOSTR_ACL_LOADED) MD_CHECK(!md_nostr_allowlist_wait_change(n,&state,&version));
    MD_CHECK(md_stream_is_connected(p.host) && host_policy_permit(&ctx,MD_CAP_INPUT));

    atomic_bool reflecting = true;
    md_nostr_set_test_hook(n,projection_test_point,&reflecting);
    projection_stage("negative-edit");
    MD_CHECK(md_nostr_allowlist_remove(n,peer)!=0);
    MD_CHECK(projection_slot(&ctx).applied_acl_version==version && md_stream_is_connected(p.host));
    atomic_store(&reflecting,true);
    projection_stage("positive-edit");
    MD_CHECK(!md_nostr_allowlist_remove(n,peer));
    MD_CHECK(projection_slot(&ctx).applied_acl_version==version+2 && projection_slot(&ctx).revoked);
    md_nostr_set_test_hook(n,NULL,NULL);
    closed(p); host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);

    projection_request(&ctx,peer,true); p=projection_bind(&ctx);
    host_owner_revoked(&ctx);
    closed(p); host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
    md_nostr_destroy(n);
    go_channel_unref(ctx.session_req_ch);
    pthread_mutex_destroy(&ctx.client_mu);
    md_host_access_destroy(&access);
}

static cJSON *deny_call(const char *socket, const char *method, const char *peer,
                        int caps, const char *expected_error) {
    cJSON *cmd = cJSON_CreateObject();
    cJSON_AddNumberToObject(cmd,"v",1);
    cJSON_AddStringToObject(cmd,"method",method);
    if (peer) {
        cJSON *policy = deny_call(socket,"access.list",NULL,-1,NULL);
        cJSON_AddItemToObject(cmd,"generation",cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(policy,"generation"),true));
        cJSON_AddItemToObject(cmd,"revision",cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(policy,"revision"),true));
        if (strcmp(method,"access.revoke_local"))
            cJSON_AddItemToObject(cmd,"policy_version",cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(policy,"policy_version"),true));
        cJSON_AddStringToObject(cmd,"peer",peer);
        if (caps >= 0) cJSON_AddNumberToObject(cmd,"caps",caps);
        cJSON_Delete(policy);
    }
    cJSON *reply = md_management_call(socket,cmd);
    cJSON_Delete(cmd);
    if (!reply) abort();
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply,"ok")) == !expected_error);
    if (expected_error) {
        const char *err = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply,"error"));
        if (!err || strcmp(err,expected_error)) fprintf(stderr,"Expected %s, got %s\n",expected_error,err ? err : "<missing>");
        MD_CHECK(err && !strcmp(err,expected_error));
    }
    return reply;
}

#ifndef _WIN32
/* Run the headless `access *-features` path in-process; returns its stdout. */
static char *grants_cli(const char *socket, MdGrantsOp op, const char *peer, uint32_t features,
                        bool confirm, int *rc) {
    char name[] = "/tmp/md-grants-cli-XXXXXX";
    int fd = mkstemp(name);
    MD_CHECK(fd >= 0 && !unlink(name));
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    MD_CHECK(saved >= 0 && dup2(fd, STDOUT_FILENO) == STDOUT_FILENO);
    *rc = md_management_grants_cli(socket, op, peer, features, confirm);
    fflush(stdout);
    MD_CHECK(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    char *text = calloc(1, 4096);
    MD_CHECK(text && lseek(fd, 0, SEEK_SET) == 0);
    MD_CHECK(read(fd, text, 4095) >= 0);
    close(fd);
    return text;
}

static void expect_grants(const char *socket, MdGrantsOp op, const char *peer, uint32_t features,
                          bool confirm, int rc, const char *row) {
    int got = -1;
    char *text = grants_cli(socket, op, peer, features, confirm, &got);
    if (got != rc || strcmp(text, row ? row : ""))
        fprintf(stderr, "grants op %d: rc %d (want %d), stdout '%s' (want '%s')\n",
                (int)op, got, rc, text, row ? row : "");
    MD_CHECK(got == rc && !strcmp(text, row ? row : ""));
    free(text);
}

static uint32_t stored_features(MdNostr *n, const char *client, uint64_t *version) {
    MdAllowlistEntry *entries = NULL;
    size_t count = 0;
    MD_CHECK(!md_nostr_allowlist_snapshot_version(n, &entries, &count, version));
    uint32_t features = UINT32_MAX;
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(entries[i].pubkey_hex, client)) features = entries[i].features;
    free(entries);
    return features;
}

/* A raw Manager access.set with the full vocabulary and an explicit mask. */
static const char *raw_feature_set(const char *socket, const char *peer, uint32_t features) {
    cJSON *policy = deny_call(socket, "access.list", NULL, -1, NULL);
    cJSON *cmd = cJSON_CreateObject();
    cJSON_AddNumberToObject(cmd, "v", 1);
    cJSON_AddStringToObject(cmd, "method", "access.set");
    cJSON_AddItemToObject(cmd, "generation", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(policy, "generation"), true));
    cJSON_AddItemToObject(cmd, "revision", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(policy, "revision"), true));
    cJSON_AddItemToObject(cmd, "policy_version", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(policy, "policy_version"), true));
    cJSON_AddStringToObject(cmd, "peer", peer);
    cJSON_AddNumberToObject(cmd, "caps", MD_CAP_VIDEO);
    cJSON_AddNumberToObject(cmd, "features", features);
    MD_CHECK(!md_features_write(cmd, MD_FEATURE_ALL));
    cJSON_Delete(policy);
    cJSON *reply = md_management_call(socket, cmd);
    cJSON_Delete(cmd);
    MD_CHECK(reply);
    static char error[64];
    const char *e = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "error"));
    snprintf(error, sizeof(error), "%s", e ? e : "");
    cJSON_Delete(reply);
    return error;
}

/* md-lyku: Manager-less feature grants through access.list/access.set on a
 * real private relay. Screenshot is granted but no longer policy-enabled. */
static void test_cli_feature_grants(const char *socket, MdNostr *n, MdHostAccess *access,
                                    const char *client) {
    char row[256];
    uint64_t version = 0, before = 0;
    md_host_access_set_features(access, MD_FEATURE_FILES_READ | MD_FEATURE_SHELL);
    MD_CHECK(stored_features(n, client, &before) == MD_FEATURE_SCREENSHOT);
#define ROW(features) (snprintf(row, sizeof(row), "%s\tvideo\tfeatures_v1:%s\tenabled:files-read,shell\n", \
                                client, features), row)
    expect_grants(socket, MD_GRANTS_SHOW, client, 0, false, 0, ROW("screenshot"));
    /* Subset refusal: neither the CLI nor a raw Manager edit adds a disabled feature. */
    expect_grants(socket, MD_GRANTS_GRANT, client, MD_FEATURE_AUDIO_LIVE, false, 1, NULL);
    MD_CHECK(!strcmp(raw_feature_set(socket, client, MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_LIVE),
                     "feature_not_enabled"));
    /* Shell needs the explicit acknowledgement; refusal publishes nothing. */
    expect_grants(socket, MD_GRANTS_GRANT, client, MD_FEATURE_SHELL, false, 2, NULL);
    MD_CHECK(stored_features(n, client, &version) == MD_FEATURE_SCREENSHOT && version == before);
    /* Positive OK -> exact policy, retained screenshot preserved. */
    expect_grants(socket, MD_GRANTS_GRANT, client, MD_FEATURE_FILES_READ, false, 0,
                  ROW("screenshot,files-read"));
    MD_CHECK(stored_features(n, client, &version) == (MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ) &&
             version > before);
    MD_CHECK(md_nostr_granted_capabilities(n, client, UINT32_MAX) == MD_CAP_VIDEO);
    /* A no-op edit does not publish. */
    before = version;
    expect_grants(socket, MD_GRANTS_GRANT, client, MD_FEATURE_FILES_READ, false, 0,
                  ROW("screenshot,files-read"));
    MD_CHECK(stored_features(n, client, &version) && version == before);
    expect_grants(socket, MD_GRANTS_REVOKE, client, MD_FEATURE_SCREENSHOT, false, 0, ROW("files-read"));
    /* Once dropped, a feature outside the policy cannot come back. */
    expect_grants(socket, MD_GRANTS_GRANT, client, MD_FEATURE_SCREENSHOT, false, 1, NULL);
    MD_CHECK(!strcmp(raw_feature_set(socket, client, MD_FEATURE_FILES_READ | MD_FEATURE_SCREENSHOT),
                     "feature_not_enabled"));
    expect_grants(socket, MD_GRANTS_SET, client, MD_FEATURE_FILES_READ | MD_FEATURE_SHELL, true, 0,
                  ROW("files-read,shell"));
    /* Already granted: replacing the set without adding shell needs no flag. */
    expect_grants(socket, MD_GRANTS_SET, client, MD_FEATURE_SHELL, false, 0, ROW("shell"));
    expect_grants(socket, MD_GRANTS_SET, client, 0, false, 0, ROW("none"));
    MD_CHECK(stored_features(n, client, &version) == 0);
    MD_CHECK(md_nostr_granted_capabilities(n, client, UINT32_MAX) == MD_CAP_VIDEO);
    /* Only existing principals; malformed peers are usage errors. */
    expect_grants(socket, MD_GRANTS_GRANT,
        "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798",
        MD_FEATURE_FILES_READ, false, 1, NULL);
    expect_grants(socket, MD_GRANTS_SHOW, "C6047F", 0, false, 2, NULL);
#undef ROW
}

static void test_cli_feature_locked(const char *socket, MdNostr *n, const char *client) {
    uint64_t before = 0, after = 0;
    MD_CHECK(stored_features(n, client, &before) == 0);
    expect_grants(socket, MD_GRANTS_SHOW, client, 0, false, 1, NULL);
    expect_grants(socket, MD_GRANTS_GRANT, client, MD_FEATURE_SCREENSHOT, false, 1, NULL);
    expect_grants(socket, MD_GRANTS_SET, client, 0, false, 1, NULL);
    /* The host refuses the same edit even from a client that skips the check. */
    MD_CHECK(!strcmp(raw_feature_set(socket, client, MD_FEATURE_SCREENSHOT),
                     "feature_vocabulary_required"));
    stored_features(n, client, &after);
    MD_CHECK(after == before);
}
#endif

static void check_deny(const cJSON *reply, const char *peer, bool unreadable) {
    const cJSON *rows = cJSON_GetObjectItemCaseSensitive(reply,"locally_denied");
    MD_CHECK(cJSON_IsArray(rows) && cJSON_GetArraySize(rows)==(peer ? 1 : 0));
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply,"local_deny_unreadable"))==unreadable);
    if (peer) {
        const cJSON *row = cJSON_GetArrayItem(rows,0);
        const char *key = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row,"peer"));
        MD_CHECK(key && !strcmp(key,peer));
        MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(row,"removal_unconfirmed")));
    }
}

static void deny_check_auto(HostCtx *ctx, const char *peer) {
    MdSessionRequest req = {.capabilities=MD_CAP_VIDEO};
    MD_CHECK(!md_session_request_prepare(&req,time(NULL),30));
    HostAuto probe = {.ctx=ctx,.peer=peer,.request=&req,.admission=MD_HOST_ADMISSION_DROP};
    MD_CHECK(!md_nostr_with_host_acl(ctx->nostr,host_auto_under_acl,&probe));
    MD_CHECK(probe.grant==0 && probe.admission==MD_HOST_ADMISSION_DROP);
}

static void test_local_deny(const char *url, const char *socket, const char *stage) {
    const char *peer = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
    const char *other = "f9308a019258c31049344f85f89d5229b531c845836f99b08601f113bce036f9";
    const char *urls[] = {url};
    MdNostrConfig cfg = {.sk_hex="0000000000000000000000000000000000000000000000000000000000000001",
                        .relay_urls=urls,.relay_count=1};
    MdHostAccess access; MD_CHECK(!md_host_access_init(&access));
    MdSession s; md_session_init(&s);
    HostCtx ctx = context(&s);
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu,NULL));
    ctx.access = &access; ctx.supported_caps = MD_HOST_ACCESS_CAPS;
    ctx.session_req_ch = go_channel_create(1);
    MdNostrCallbacks cb = {.on_acl_winner=md_host_access_project,.acl_userdata=&access};
    MdNostr *n = md_nostr_create(&cfg,&cb); ctx.nostr=n;
    MdAllowlistEntry *entries=NULL; size_t count=0;
    if (!n || md_nostr_allowlist_snapshot(n,&entries,&count)) abort();
    MD_CHECK(count==2); free(entries);
    MdManagementIpc *ipc=md_management_start(&access,n,NULL,socket,MD_HOST_ACCESS_CAPS,NULL,NULL);
    if (!ipc) abort();
    cJSON *j;
    Pair p;
    if (!strcmp(stage,"initial")) {
        j=deny_call(socket,"management.snapshot",NULL,-1,NULL); check_deny(j,NULL,false); cJSON_Delete(j);
        projection_request(&ctx,peer,false); p=projection_bind(&ctx);
        projection_stage("deny-write-fail");
        j=deny_call(socket,"access.remove",peer,-1,"removed_here_not_durable"); check_deny(j,peer,false); cJSON_Delete(j);
        closed(p); host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
        deny_check_auto(&ctx,peer);
        projection_request(&ctx,other,false); p=projection_bind(&ctx);
        projection_stage("deny-publish-fail");
        j=deny_call(socket,"access.set",peer,0,"removed_here_unconfirmed"); check_deny(j,peer,false); cJSON_Delete(j);
        MD_CHECK(md_stream_is_connected(p.host) && host_policy_permit(&ctx,MD_CAP_INPUT));
        host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
    } else if (!strcmp(stage,"restart")) {
        j=deny_call(socket,"management.snapshot",NULL,-1,NULL); check_deny(j,peer,false); cJSON_Delete(j);
        deny_check_auto(&ctx,peer);
        projection_request(&ctx,other,false); p=projection_bind(&ctx);
        uint64_t version=projection_slot(&ctx).applied_acl_version;
        projection_stage("deny-external-readd"); projection_wait(n,version,1);
        deny_check_auto(&ctx,peer);
        j=deny_call(socket,"access.set",peer,MD_CAP_VIDEO|MD_CAP_INPUT,NULL); check_deny(j,NULL,false); cJSON_Delete(j);
        MD_CHECK(md_stream_is_connected(p.host) && host_policy_permit(&ctx,MD_CAP_INPUT));
        host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
        projection_request(&ctx,peer,false); p=projection_bind(&ctx);
        j=deny_call(socket,"access.revoke_local",peer,-1,NULL); check_deny(j,peer,false);
        uint64_t rev=(uint64_t)cJSON_GetObjectItemCaseSensitive(j,"revision")->valuedouble;
        cJSON_Delete(j);
        closed(p);
        projection_stage("deny-confirm-removal");
        /* There is no new change to the already revoked slot; this wake is
         * the successful durable clearance, not just ACL receipt. */
        MD_CHECK(md_host_access_wait(&access,rev));
        j=deny_call(socket,"access.list",NULL,-1,NULL); check_deny(j,NULL,false);
        version=(uint64_t)cJSON_GetObjectItemCaseSensitive(j,"policy_version")->valuedouble;
        cJSON_Delete(j);
        host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
        projection_stage("deny-go-offline");
        MdNostrAclState state=MD_NOSTR_ACL_LOADED;
        MD_CHECK(!md_nostr_allowlist_wait_change(n,&state,&version));
        MD_CHECK(state!=MD_NOSTR_ACL_LOADED);
        j=deny_call(socket,"access.revoke_local",other,-1,NULL); check_deny(j,other,false); cJSON_Delete(j);
    } else if (!strcmp(stage,"full")) {
        j=deny_call(socket,"access.revoke_local",peer,-1,"local_deny_limit");
        MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(j,"locally_denied"))==256);
        cJSON_Delete(j);
        projection_request(&ctx,peer,false); p=projection_bind(&ctx);
        MD_CHECK(md_stream_is_connected(p.host));
        host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
    } else {
        j=deny_call(socket,"management.snapshot",NULL,-1,NULL); check_deny(j,NULL,true); cJSON_Delete(j);
        deny_check_auto(&ctx,peer); deny_check_auto(&ctx,other);
        projection_request(&ctx,peer,true); p=projection_bind(&ctx);
        MD_CHECK(md_stream_is_connected(p.host));
        host_finish_client(&ctx,p.host); md_stream_destroy(p.peer);
    }
    md_management_stop(ipc);
    md_nostr_destroy(n);
    go_channel_unref(ctx.session_req_ch);
    pthread_mutex_destroy(&ctx.client_mu);
    md_host_access_destroy(&access);
}

/* One negotiation by a new host and new client process pair on the same
 * relay. `host_history`/`client_history` are the stale DMs each must ignore. */
static void hist_session(const char *url, const char *session_id,
                         unsigned host_history, unsigned client_history, bool decoys) {
    MdSession s; md_session_init(&s);
    HostCtx ctx = context(&s);
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    ctx.access = &access;
    ctx.supported_caps = MD_CAP_VIDEO;
    ctx.session_req_ch = go_channel_create(1);
    HistProbe hp, cp;
    hist_init(&hp, &ctx);
    hist_init(&cp, NULL);
    MdNostr *host = hist_bridge(url, HIST_HOST_SK, hist_host_dm, &hp);
    ctx.nostr = host;
    /* Earlier sessions' requests replay as history and never latch. */
    MD_CHECK(hist_wait(&hp, &hp.host_history, host_history));
    md_nostr_drain_dm(host);
    MD_CHECK(!host_has_request(&ctx));
    pthread_mutex_lock(&hp.mu);
    MD_CHECK(hp.host_live == 0);
    pthread_mutex_unlock(&hp.mu);

    /* Arm before the client bridge exists, so replayed acceptances are
     * judged against this request rather than an idle client. */
    MdSessionRequest req = { .capabilities = MD_CAP_VIDEO,
                             .tree_format = MD_TREE_FORMAT_COMPACT };
    MD_CHECK(md_session_request_prepare(&req, (int64_t)time(NULL), 30) == 0);
    pthread_mutex_lock(&cp.mu);
    cp.req = req;
    cp.armed = true;
    pthread_mutex_unlock(&cp.mu);
    MdNostr *client = hist_bridge(url, HIST_CLIENT_SK, hist_client_dm, &cp);
    const char *host_pk = md_nostr_get_npub(host), *client_pk = md_nostr_get_npub(client);
    MD_CHECK(hist_wait(&cp, &cp.ignored_history, client_history));
    md_nostr_drain_dm(client);
    MD_CHECK(cp.matched == 0 && cp.ignored_history == client_history);

    if (decoys) {
        /* Live, authentic host acceptances answering some other request. */
        hist_decoy(host, client_pk, true);
        hist_decoy(host, client_pk, false);
        MD_CHECK(hist_wait(&cp, &cp.ignored_live, 2));
        MD_CHECK(cp.matched == 0);
    }

    char *json = md_session_request_to_json(&req);
    /* A ready bridge and granted sender are the positive control: the same
     * request can reserve a slot after the history and bad rumor attempts. */
    const MdNostrDmInfo history = { .rumor_created_at = req.issued_at };
    const MdNostrDmInfo wrong_time = { .rumor_created_at = req.issued_at - 3600, .live = true };
    host_handle_dm(client_pk, json, &history, &ctx);
    host_handle_dm(client_pk, json, &wrong_time, &ctx);
    MD_CHECK(!host_has_request(&ctx));
    MD_CHECK(json);
    if (hist_early_accept)
        MD_CHECK(md_nostr_start_client_request(client, host_pk, json, req.request_id,
                                               md_monotonic_ns() + 20000000000ULL) == 0);
    else MD_CHECK(md_nostr_send_session_request(client, host_pk, json) == 0);
    free(json);
    void *dummy = NULL;
    GoSelectCase cases[] = {
        { .op = GO_SELECT_RECEIVE, .chan = ctx.session_req_ch, .recv_buf = &dummy },
    };
    go_select_timeout(cases, 1, 20000); /* deadlock bound */
    MD_CHECK(host_has_request(&ctx));
    MD_CHECK(strcmp(ctx.pending_req.request_id, req.request_id) == 0);
    MD_CHECK(strcmp(ctx.pending_client_pk, client_pk) == 0);
    MD_CHECK(host_accept_request(&ctx, host, session_id, false) == 0);
    MD_CHECK(host_publish_session_accept(&ctx, NULL) == 0);
    MD_CHECK(hist_wait(&cp, &cp.matched, 1));
    MD_CHECK(cp.matched == 1 && strcmp(cp.accepted.session_id, session_id) == 0);
    if (hist_early_accept) MD_CHECK(!cp.matched_live);
    MD_CHECK(strcmp(cp.accepted.request_id, req.request_id) == 0);
    MD_CHECK(CRYPTO_memcmp(cp.accepted.stream_token, s.stream_token, 64) == 0);

    /* Same-process admission rearms, but cannot answer the consumed request
     * again even if a live delivery bypasses the transport's event dedup. */
    host_rearm_request(&ctx);
    json = md_session_request_to_json(&req);
    const MdNostrDmInfo live = { .rumor_created_at = req.issued_at, .live = true };
    host_handle_dm(client_pk, json, &live, &ctx);
    free(json);
    MD_CHECK(!host_has_request(&ctx));
    MD_CHECK(md_session_request_prepare(&req, (int64_t)time(NULL), 30) == 0);
    json = md_session_request_to_json(&req);
    const MdNostrDmInfo next = { .rumor_created_at = req.issued_at, .live = true };
    host_handle_dm(client_pk, json, &next, &ctx);
    free(json);
    MD_CHECK(host_has_request(&ctx));
    MD_CHECK(!strcmp(ctx.pending_req.request_id, req.request_id));

    md_nostr_destroy(client);
    md_nostr_destroy(host);
    go_channel_close(ctx.session_req_ch);
    go_channel_unref(ctx.session_req_ch);
    hist_free(&hp);
    hist_free(&cp);
    md_host_access_destroy(&access);
    md_session_reset(&s);
}

static void inbox_list(MdNostr *sender, const char *url) {
    const char *urls[] = {url, NULL};
    NostrEvent *event = nostr_nip17_build_dm_relay_list_unsigned(
        urls, md_nostr_get_npub(sender), (int64_t)time(NULL));
    char *signed_json = NULL;
    MD_CHECK(event && !md_nostr_sign_event_json(md_nostr_get_signer(sender), event, &signed_json));
    MD_CHECK(!md_nostr_publish_signed_json(sender, signed_json));
    free(signed_json);
    nostr_event_free(event);
}

static void test_inbox_reply(const char *ingress, const char *inbox, const char *canary) {
    MdSession s; md_session_init(&s);
    HostCtx ctx = context(&s);
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    ctx.access = &access;
    ctx.supported_caps = MD_CAP_VIDEO;
    ctx.session_req_ch = go_channel_create(1);
    HistProbe hp, cp;
    hist_init(&hp, &ctx);
    hist_init(&cp, NULL);
    MdNostrConfig cfg = {.sk_hex = HIST_HOST_SK, .relay_urls = &ingress, .relay_count = 1};
    MdNostrCallbacks cbs = {.on_dm = hist_host_dm, .dm_userdata = &hp,
        .on_acl_winner = md_host_access_project, .acl_userdata = &access};
    MdNostr *host = md_nostr_create(&cfg, &cbs);
    MD_CHECK(host && !md_nostr_wait_history(host, 10000));
    ctx.nostr = host;
    MdNostr *client = hist_bridge(inbox, HIST_CLIENT_SK, hist_client_dm, &cp);
    MdNostr *sender = hist_bridge(ingress, HIST_CLIENT_SK, NULL, NULL);
    MdNostr *stranger = hist_bridge(ingress,
        "0000000000000000000000000000000000000000000000000000000000000004", NULL, NULL);
    MD_CHECK(!md_nostr_allowlist_add(host, md_nostr_get_npub(client), "video"));
    inbox_list(stranger, canary);
    inbox_list(sender, inbox);

    for (unsigned i = 0; i < 3; ++i) {
        MdSessionRequest req = {.capabilities = MD_CAP_VIDEO, .tree_format = MD_TREE_FORMAT_COMPACT,
                                .stream_tls = true};
        MD_CHECK(!md_session_request_prepare(&req, (int64_t)time(NULL), 30));
        if (i) {
            pthread_mutex_lock(&cp.mu);
            cp.req = req;
            cp.armed = true;
            pthread_mutex_unlock(&cp.mu);
        }
        char *json = md_session_request_to_json(&req);
        MD_CHECK(json && !md_nostr_send_session_request(i ? sender : stranger,
                                                       md_nostr_get_npub(host), json));
        free(json);
        MD_CHECK(hist_wait(&hp, &hp.host_live, i + 1));
        if (!i) {
            MD_CHECK(!host_has_request(&ctx));
            puts("inbox fixture: authenticated stranger reached admission and was denied");
            fflush(stdout);
            continue;
        }
        MD_CHECK(host_has_request(&ctx));
        MD_CHECK(!host_accept_request(&ctx, host, "disjoint", false));
        MD_CHECK(!host_publish_session_accept(&ctx, NULL));
        MD_CHECK(hist_wait(&cp, &cp.matched, i));
        MD_CHECK(!strcmp(cp.accepted.request_id, req.request_id));
        host_rearm_request(&ctx);
    }
    md_nostr_destroy(stranger);
    md_nostr_destroy(sender);
    md_nostr_destroy(client);
    md_nostr_destroy(host);
    pthread_mutex_destroy(&ctx.client_mu);
    go_channel_close(ctx.session_req_ch);
    go_channel_unref(ctx.session_req_ch);
    hist_free(&hp);
    hist_free(&cp);
    md_host_access_destroy(&access);
    md_session_reset(&s);
}

static void test_relay_history(const char *url) {
    /* 1: empty relay. 2: request A and accept(A) replay; live decoys too.
     * 3: requests A, B and accepts A, B plus both decoys replay. */
    hist_session(url, "session-one", 0, 0, false);
    hist_session(url, "session-two", 1, 1, true);
    hist_session(url, "session-three", 2, 4, false);
}

/* A multi-relay race: the client's live request reaches relay 1 before the
 * host subscribes (history there), and the identical gift wrap reaches relay 2
 * only after the host's EOSE (live there). Dedup must not let the history copy
 * suppress the live one. The driver replicates the wrap on "inject". */
static void test_two_relay_upgrade(const char *url1, const char *url2) {
    MdSession s; md_session_init(&s);
    HostCtx ctx = context(&s);
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    ctx.access = &access;
    ctx.supported_caps = MD_CAP_VIDEO;
    ctx.session_req_ch = go_channel_create(1);
    HistProbe hp, cp;
    hist_init(&hp, &ctx);
    hist_init(&cp, NULL);
    MdSessionRequest req = { .capabilities = MD_CAP_VIDEO,
                             .tree_format = MD_TREE_FORMAT_COMPACT };
    MD_CHECK(md_session_request_prepare(&req, (int64_t)time(NULL), 30) == 0);
    cp.req = req;
    cp.armed = true;
    MdNostr *client = hist_bridge(url1, HIST_CLIENT_SK, hist_client_dm, &cp);
    char host_pk[65];
    char *derived = md_nostr_get_pubkey(HIST_HOST_SK);
    MD_CHECK(derived);
    snprintf(host_pk, sizeof(host_pk), "%s", derived ? derived : "");
    free(derived);
    char *json = md_session_request_to_json(&req);
    MD_CHECK(json && md_nostr_send_session_request(client, host_pk, json) == 0);
    free(json);

    const char *urls[] = {url1, url2};
    MdNostr *host = hist_bridge_n(urls, 2, HIST_HOST_SK, hist_host_dm, &hp);
    ctx.nostr = host;
    MD_CHECK(hist_wait(&hp, &hp.host_history, 1));
    md_nostr_drain_dm(host);
    MD_CHECK(!host_has_request(&ctx));
    pthread_mutex_lock(&hp.mu);
    MD_CHECK(hp.host_live == 0);
    pthread_mutex_unlock(&hp.mu);

    printf("md6ns: inject\n");
    fflush(stdout);
    void *dummy = NULL;
    GoSelectCase cases[] = {
        { .op = GO_SELECT_RECEIVE, .chan = ctx.session_req_ch, .recv_buf = &dummy },
    };
    go_select_timeout(cases, 1, 20000); /* deadlock bound */
    MD_CHECK(hist_wait(&hp, &hp.host_live, 1)); /* probe counts after the gate */
    MD_CHECK(host_has_request(&ctx) && hp.host_live == 1 && hp.host_history == 1);
    MD_CHECK(strcmp(ctx.pending_req.request_id, req.request_id) == 0);
    MD_CHECK(host_accept_request(&ctx, host, "two-relay", false) == 0);
    MD_CHECK(host_publish_session_accept(&ctx, NULL) == 0);
    MD_CHECK(hist_wait(&cp, &cp.matched, 1));
    MD_CHECK(strcmp(cp.accepted.session_id, "two-relay") == 0);

    md_nostr_destroy(client);
    md_nostr_destroy(host);
    /* Exactly one live delivery: no repeat after the upgrade. */
    MD_CHECK(hp.host_live == 1 && hp.host_history == 1);
    go_channel_close(ctx.session_req_ch);
    go_channel_unref(ctx.session_req_ch);
    hist_free(&hp);
    hist_free(&cp);
    md_host_access_destroy(&access);
    md_session_reset(&s);
}

/* Host gate without a relay: history and stale/uncorrelated requests never
 * latch. (A fresh live request reaches the allowlist; none here.) */
static void test_request_gate(void) {
    MdSession s; md_session_init(&s);
    HostCtx ctx = context(&s);
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    ctx.access = &access;
    const char *pk = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
    int64_t now = (int64_t)time(NULL);
    MdSessionRequest req = { .capabilities = MD_CAP_VIDEO };
    MD_CHECK(md_session_request_prepare(&req, now, 30) == 0);
    char *json = md_session_request_to_json(&req);
    MD_CHECK(json);
    MdNostrDmInfo history = { .rumor_created_at = now, .live = false };
    host_handle_dm(pk, json, &history, &ctx);
    MdNostrDmInfo skewed = { .rumor_created_at = now - 3600, .live = true };
    host_handle_dm(pk, json, &skewed, &ctx);
    free(json);
    MdSessionRequest stale = req;
    stale.issued_at = now - 120; stale.expires_at = now - 90;
    json = md_session_request_to_json(&stale);
    MdNostrDmInfo live_old = { .rumor_created_at = stale.issued_at, .live = true };
    host_handle_dm(pk, json, &live_old, &ctx);
    free(json);
    host_handle_dm(pk, "{\"type\":\"session_request\",\"v\":1,\"capabilities\":[\"video\"]}",
               &(MdNostrDmInfo){ .rumor_created_at = now, .live = true }, &ctx);
    MD_CHECK(!host_has_request(&ctx) && !ctx.pending_req.request_id[0]);
    md_host_access_destroy(&access);
}

/* Rearming discards a consumed grant, not the last request's replay fence. */
static void test_rearm_request(void) {
    MdSession s;
    MdSessionAccept acc = reserve(&s, MD_CAP_VIDEO);
    HostCtx ctx = context(&s);
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    ctx.access = &access;
    char peer[65]; snprintf(peer, sizeof(peer), "%064d", 1);
    int64_t now = time(NULL);
    MdSessionRequest request = {.capabilities = MD_CAP_VIDEO};
    MD_CHECK(!md_session_request_prepare(&request, now, 30));
    MD_CHECK(md_host_access_auto(&access, peer, &request, MD_CAP_VIDEO, now) == MD_HOST_ADMISSION_RESERVED);
    MD_CHECK(host_has_request(&ctx));
    host_rearm_request(&ctx);
    MD_CHECK(!host_has_request(&ctx));
    MD_CHECK(!ctx.pending_req.request_id[0] && !ctx.pending_client_pk[0]);
    MD_CHECK(md_host_access_auto(&access, peer, &request, MD_CAP_VIDEO, now) == MD_HOST_ADMISSION_DROP);
    md_host_access_destroy(&access);
    ctx.access = NULL;
    MD_CHECK(s.state == MD_SESSION_IDLE && !s.stream_token[0]);
    Pair replay = pair();
    send_proof(replay, &acc);
    MD_CHECK(host_bind_candidate(&ctx, replay.host) < 0);
    closed(replay);
    destroy_pair(replay);
    OPENSSL_cleanse(acc.stream_token, sizeof(acc.stream_token));
}


/* No desktop: real HAL calls with scripted startup/first-frame outcomes. */
typedef struct {
    int start_result, frame_result;
    uint32_t width, height, timeout;
    unsigned pulls, releases;
    bool idle_after_first;
} AdmissionCapture;
static int idle_frame(MdCaptureCtx *cap, MdFrame *frame, uint32_t timeout);
static int admission_start(MdCaptureCtx *cap) {
    AdmissionCapture *m = cap->backend_data;
    return m->start_result;
}
static int admission_frame(MdCaptureCtx *cap, MdFrame *frame, uint32_t timeout) {
    AdmissionCapture *m = cap->backend_data;
    if (m->idle_after_first && m->pulls) return idle_frame(cap, frame, timeout);
    static uint8_t pixel[640 * 360 * 4];
    m->pulls++; m->timeout = timeout;
    *frame = (MdFrame){ .width = m->width, .height = m->height,
                       .stride = m->width * 4, .format = MD_PIX_CAPTURE_RGBA,
                       .buf_type = MD_BUF_CPU, .data = pixel,
                       .data_size = (size_t)m->width * m->height * 4 };
    return m->frame_result;
}
static void admission_release(MdCaptureCtx *cap, MdFrame *frame) {
    (void)frame;
    ((AdmissionCapture *)cap->backend_data)->releases++;
}
static HostCaptureOwner *admission_owner(AdmissionCapture *source) {
    static const MdCaptureBackend backend = { .start = admission_start,
        .get_frame = admission_frame, .release_frame = admission_release };
    injected_capture = calloc(1, sizeof(*injected_capture));
    MD_CHECK(injected_capture);
    injected_capture->vtable = &backend;
    injected_capture->backend_data = source;
    HostCaptureOwner *owner = host_capture_owner_create(&(MdCaptureConfig){0});
    MD_CHECK(owner && !injected_capture);
    return owner;
}
static void test_capture_admission(void) {
    AdmissionCapture interaction = {.start_result = MD_CAPTURE_INTERACTION_REQUIRED};
    HostCaptureOwner *owner = admission_owner(&interaction);
    HostCaptureFrame first;
    MD_CHECK(host_capture_owner_arm(owner, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &first) == MD_CAPTURE_INTERACTION_REQUIRED);
    MD_CHECK(interaction.pulls == 0);
    host_capture_owner_destroy(owner);
    AdmissionCapture cases[] = {
        {.start_result = -1}, /* portal denial/timeout */
        {.frame_result = MD_CAPTURE_ERROR}, /* broken/never delivered */
        {.frame_result = MD_CAPTURE_IDLE}, /* size alone is not readiness */
        {.width = 1, .height = 1}, /* unusable first frame */
        {.width = 640, .height = 360},
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        owner = admission_owner(&cases[i]);
        const int expected[] = { MD_CAPTURE_ERROR, MD_CAPTURE_ERROR,
                                 MD_CAPTURE_IDLE, MD_CAPTURE_ERROR, 0 };
        int status = host_capture_owner_arm(owner, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &first);
        MD_CHECK(status == expected[i]);
        bool ready = status == 0;
        MD_CHECK(cases[i].pulls == (i == 0 ? 0 : 1));
        MD_CHECK(cases[i].releases == (i >= 3 ? 1 : 0));
        if (i) MD_CHECK(cases[i].timeout == HOST_CAPTURE_FIRST_FRAME_WAIT_MS);
        MdSession session; md_session_init(&session);
        HostCtx ctx = {.tls_cert_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", .session = &session, .capture_required = true,
                       .capture_ready = ready};
        MD_CHECK(md_session_request_prepare(&ctx.pending_req, (int64_t)time(NULL), 30) == 0);
        MD_CHECK(md_session_accept(&session, "capture-admission", MD_CAP_VIDEO) == 0);
        unsigned accepts = publish_calls, rejects = reject_calls;
        if (ready) {
            MD_CHECK(first.frame.width == 640 && first.frame.height == 360);
            MD_CHECK(host_publish_session_accept(&ctx, NULL) == 0);
            MD_CHECK(publish_calls == accepts + 1 && session.stream_token[0]);
        } else {
            MD_CHECK(host_publish_session_accept(&ctx, NULL) < 0);
            MD_CHECK(publish_calls == accepts && !session.stream_token[0]);
            MD_CHECK(host_reject_request(&ctx, host_capture_start_rejection(status)) == 0);
            MD_CHECK(!strcmp(rejected.reason, i == 2 ? "capture_no_frame" : "capture_unavailable"));
            MD_CHECK(reject_calls == rejects + 1 && session.state == MD_SESSION_IDLE);
            MD_CHECK(!strcmp(rejected.request_id, ctx.pending_req.request_id));
            MD_CHECK(md_session_reject_matches_request(&rejected, &ctx.pending_req,
                                                       ctx.pending_req.issued_at));
        }
        md_session_reset(&session);
        host_capture_owner_destroy(owner);
    }
    MD_CHECK(host_capture_owner_arm(NULL, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &first) < 0);
    MdSession session; md_session_init(&session);
    HostCtx ctx = {.tls_cert_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", .session = &session}; /* explicit --no-capture fixture */
    MD_CHECK(md_session_request_prepare(&ctx.pending_req, (int64_t)time(NULL), 30) == 0);
    MD_CHECK(md_session_accept(&session, "no-capture-fixture", MD_CAP_VIDEO) == 0);
    MD_CHECK(host_publish_session_accept(&ctx, NULL) == 0);
    MD_CHECK(host_binding_pending(&ctx, session.stream_deadline_ms - 1));
    MD_CHECK(!host_binding_pending(&ctx, session.stream_deadline_ms + 1));
    md_session_reset(&session);
    MD_CHECK(md_session_accept(&session, "worker-failed", MD_CAP_VIDEO) == 0);
    ctx.capture_required = true; /* failed pthread_create, no admission */
    MD_CHECK(host_publish_session_accept(&ctx, NULL) < 0);
    ctx.capture_ready = true;
    atomic_store(&ctx.capture_failed, true); /* exhausted watchdog */
    MD_CHECK(host_publish_session_accept(&ctx, NULL) < 0);
    MD_CHECK(!session.stream_token[0]);
}

/* After the sole startup frame, the backend has no desktop damage. A
 * condition wait models its blocking get_frame; the socket packet is the
 * completion event, never a guessed sleep or retry-until-encode loop. */
static pthread_mutex_t idle_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t idle_cv = PTHREAD_COND_INITIALIZER;
static int idle_frame(MdCaptureCtx *cap, MdFrame *frame, uint32_t timeout) {
    (void)cap; (void)frame;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += (long)timeout * 1000000L;
    deadline.tv_sec += deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&idle_mu);
    pthread_cond_timedwait(&idle_cv, &idle_mu, &deadline);
    pthread_mutex_unlock(&idle_mu);
    return MD_CAPTURE_IDLE;
}
static void idle_decoded(const MdDecodedFrame *frame, void *data) {
    unsigned *count = data;
    MD_CHECK(frame->width == 640 && frame->height == 360 && frame->data);
    (*count)++;
}
static void test_idle_capture_rebind(void) {
    MdSession session;
    md_session_init(&session);
    HostCtx ctx = {.tls_cert_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", .session = &session};
    pthread_mutex_init(&ctx.client_mu, NULL);
    pthread_cond_init(&ctx.capture_control_cv,NULL);
    AdmissionCapture source = {.width = 640, .height = 360, .idle_after_first = true};
    HostCaptureOwner *owner = admission_owner(&source);
    HostCaptureFrame first;
    MD_CHECK(host_capture_owner_arm(owner, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &first) == 0);
    MD_CHECK(source.releases == 1 && first.frame.data_size);
    uint32_t w = first.frame.width, h = first.frame.height;
    MdEncoderConfig cfg = {.width = w, .height = h, .fps = 30,
                            .bitrate = MD_ENCODER_DEFAULT_BITRATE};
    MdEncoder *encoder = md_encoder_create(&cfg);
    MD_CHECK(encoder);
    printf("idle capture rebind encoder: %s\n", md_encoder_get_name(encoder));
    host_capture_sync_init(&ctx.sync, encoder, NULL, &ctx.client_mu,
                            &ctx.pkt_seq, w, h, NULL);
    CaptureThread worker = {.host = &ctx, .owner = owner, .encoder = encoder};
    pthread_t thread;
    MD_CHECK(pthread_create(&thread, NULL, capture_thread_func, &worker) == 0);
    for (unsigned round = 0; round < 2; round++) {
        MdSessionAccept acceptance = reserve(&session, MD_CAP_VIDEO);
        Pair p = pair(); send_proof(p, &acceptance);
        MD_CHECK(host_bind_candidate(&ctx, p.host) == 0);
        ack(p, MD_CAP_VIDEO);
        MD_CHECK(host_start_writer(&ctx, p.host) == 0);
        pthread_mutex_lock(&idle_mu);
        pthread_cond_signal(&idle_cv);
        pthread_mutex_unlock(&idle_mu);
        MdPacketHeader hdr; uint8_t *payload = NULL;
        MD_CHECK(md_stream_recv(p.peer, &hdr, &payload, 10000) == 0);
        MD_CHECK(hdr.type == MD_PKT_VIDEO_FRAME && hdr.payload_len);
        MdDecoder *decoder = md_decoder_create();
        MD_CHECK(decoder && md_decoder_submit(decoder, payload, hdr.payload_len, 0) == 0);
        unsigned decoded = 0;
        MD_CHECK(md_decoder_poll(decoder, idle_decoded, &decoded) >= 0);
        MD_CHECK(md_decoder_flush(decoder, idle_decoded, &decoded) >= 0);
        MD_CHECK(decoded == 1); /* independently decodable IDR per stream */
        md_decoder_destroy(decoder); free(payload);
        md_stream_close(p.peer);
        payload = NULL;
        MD_CHECK(md_stream_recv(p.host, &hdr, &payload, 1000) < 0); free(payload);
        host_finish_client(&ctx, p.host);
        md_stream_destroy(p.peer);
        OPENSSL_cleanse(acceptance.stream_token, sizeof(acceptance.stream_token));
    }
    atomic_store(&ctx.capture_stopping, true); /* normal worker teardown */
    pthread_mutex_lock(&idle_mu);
    pthread_cond_signal(&idle_cv);
    pthread_mutex_unlock(&idle_mu);
    MD_CHECK(pthread_join(thread, NULL) == 0);
    MD_CHECK(source.pulls == 1 && source.releases == 1);
    host_capture_owner_destroy(owner);
    md_encoder_destroy(encoder);
    pthread_cond_destroy(&ctx.capture_control_cv);
    pthread_mutex_destroy(&ctx.client_mu);
}

typedef struct {
    HostCtx *ctx;
    MdNostr *nostr;
    MdAgent **agent;
    MdAgentConfig *cfg;
    int result;
} NextSession;
static void *next_session_thread(void *data) {
    NextSession *next = data;
    next->result = host_next_session(next->ctx, next->nostr, true, NULL,
                                     next->agent, next->cfg);
    return NULL;
}

/* Three real negotiations and bound streams, one host/DM subscription.
 * Replay the first request/token after two disconnects, not only the last. */
static void test_relay_rebind(const char *url) {
    MdSession session; md_session_init(&session);
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    HostCtx ctx = {.tls_cert_sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                   .session = &session, .access = &access, .supported_caps = MD_CAP_VIDEO};
    ctx.busy_started = !pthread_create(&ctx.busy_thread, NULL, host_busy_worker, &ctx);
    MD_CHECK(ctx.busy_started);
    pthread_mutex_init(&ctx.client_mu, NULL);
    ctx.session_req_ch = go_channel_create(1);
    HistProbe hp, cp; hist_init(&hp, &ctx); hist_init(&cp, NULL);
    MdNostr *host = hist_bridge(url, HIST_HOST_SK, hist_host_dm, &hp);
    ctx.nostr = host;
    MdNostr *client = hist_bridge(url, HIST_CLIENT_SK, hist_client_dm, &cp);
    const char *host_pk = md_nostr_get_npub(host);
    MdAgentConfig cfg = {.tree_format = MD_TREE_FORMAT_COMPACT};
    MdAgent *agent = NULL;
    MdSessionRequest first = {0}, successor = {0}; MdSessionAccept old_accept = {0};
    for (unsigned round = 0; round < 3; round++) {
        NextSession next = {.ctx = &ctx, .nostr = host, .agent = &agent, .cfg = &cfg};
        pthread_t thread;
        MD_CHECK(pthread_create(&thread, NULL, next_session_thread, &next) == 0);
        if (round == 2) {
            /* Membership permits delivery, but current --no-input policy
             * grants none of this request. Drop it, then keep listening. */
            MdSessionRequest denied = {.capabilities = MD_CAP_INPUT};
            MD_CHECK(md_session_request_prepare(&denied, (int64_t)time(NULL), 30) == 0);
            unsigned live_before, replies_before = atomic_load(&reject_calls);
            pthread_mutex_lock(&hp.mu);
            live_before = hp.host_live;
            pthread_mutex_unlock(&hp.mu);
            char *bad = md_session_request_to_json(&denied);
            MD_CHECK(bad && md_nostr_send_session_request(client, host_pk, bad) == 0);
            free(bad);
            MD_CHECK(hist_wait(&hp, &hp.host_live, live_before + 1));
            MdHostAccessSnapshot idle;
            md_host_access_snapshot(&access, time(NULL), &idle);
            MD_CHECK(!idle.occupied);
            MD_CHECK(atomic_load(&reject_calls) == replies_before);
        }
        MdSessionRequest req = {.capabilities = MD_CAP_VIDEO,
                                .tree_format = round == 1 ? MD_TREE_FORMAT_JSON : MD_TREE_FORMAT_COMPACT};
        char *json;
        if (round == 1) req = successor; /* the only request was sent before host loss */
        else {
            MD_CHECK(md_session_request_prepare(&req, (int64_t)time(NULL), 30) == 0);
            if (!round) first = req;
            pthread_mutex_lock(&cp.mu);
            cp.req = req; cp.armed = true;
            pthread_mutex_unlock(&cp.mu);
            json = md_session_request_to_json(&req);
            MD_CHECK(json && md_nostr_send_session_request(client, host_pk, json) == 0);
            free(json);
        }
        MD_CHECK(pthread_join(thread, NULL) == 0 && next.result == 0);
        MD_CHECK(hist_wait(&cp, &cp.matched, round + 1));
        MD_CHECK(session.tree_format == req.tree_format && cfg.tree_format == req.tree_format);
        if (!round) old_accept = cp.accepted;
        if (round) {
            MD_CHECK(strcmp(req.request_id, first.request_id));
            MD_CHECK(strcmp(cp.accepted.session_id, old_accept.session_id));
            MD_CHECK(strcmp(cp.accepted.stream_token, old_accept.stream_token));
            Pair old = pair(); send_proof(old, &old_accept);
            MD_CHECK(host_bind_candidate(&ctx, old.host) < 0);
            closed(old); destroy_pair(old);
            MD_CHECK(session.state == MD_SESSION_NEGOTIATING);
        }
        Pair p = pair(), downstream = {0};
        MdPacketHeader hdr; uint8_t *payload = NULL;
        if (!round) {
            /* Split the framed link at a controllable proxy. The victim's
             * bind and ACK really cross both legs before the cut below. */
            downstream = pair();
            send_proof(downstream, &cp.accepted);
            MD_CHECK(!md_stream_recv(downstream.host, &hdr, &payload, 1000));
            MD_CHECK(!md_stream_send(p.peer, hdr.type, hdr.sequence, payload, hdr.payload_len));
            free(payload);
            payload = NULL;
        } else send_proof(p, &cp.accepted);
        MD_CHECK(host_bind_candidate(&ctx, p.host) == 0);
        MD_CHECK(!md_stream_recv(p.peer, &hdr, &payload, 1000));
        if (!round) {
            MD_CHECK(!md_stream_send(downstream.host, hdr.type, hdr.sequence, payload, hdr.payload_len));
            free(payload);
            payload = NULL;
            MD_CHECK(!md_stream_recv(downstream.peer, &hdr, &payload, 1000));
        }
        MD_CHECK(hdr.type == MD_PKT_SESSION_INFO && hdr.payload_len < MD_SESSION_JSON_MAX);
        char ack_json[MD_SESSION_JSON_MAX + 1];
        memcpy(ack_json, payload, hdr.payload_len); ack_json[hdr.payload_len] = '\0';
        MdSessionAccept acked;
        MD_CHECK(!md_session_accept_from_json(ack_json, &acked) && !acked.stream_token[0]);
        MD_CHECK(!strcmp(acked.session_id, cp.accepted.session_id) && acked.granted == cp.accepted.granted);
        free(payload);
        MD_CHECK(host_start_writer(&ctx, p.host) == 0);
        /* Exercise the production capture-to-stream gate on each grant. */
        uint8_t bytes[] = {0, 0, 0, 1, 0x65};
        MdEncodedPacket packet = {.data = bytes, .size = sizeof(bytes), .is_key = true,
            .tag=host_frame_tag(ctx.control_epoch,host_capture_sync_frame_tag(&ctx.sync))};
        on_encoded(&packet, &ctx);
        payload = NULL;
        MD_CHECK(md_stream_recv(p.peer, &hdr, &payload, 1000) == 0);
        MD_CHECK(hdr.type == MD_PKT_VIDEO_FRAME && hdr.payload_len == sizeof(bytes));
        MD_CHECK(!memcmp(bytes, payload, sizeof(bytes))); free(payload);
        payload = NULL;
        if (!round) {
            /* Split-link fault: only the downstream leg sees EOF. The old
             * host leg remains open. Stage ingress at the delivery barrier
             * before arming its silence watchdog; no timing race between
             * network publication and expiry is needed to exercise HELD. */
            md_stream_close(downstream.host);
            MD_CHECK(md_stream_recv(downstream.peer, &hdr, &payload, 1000) < 0);
            destroy_pair(downstream);
            MD_CHECK(md_stream_is_connected(p.host));
            pthread_mutex_lock(&hp.mu);
            unsigned received = hp.host_live + 1;
            pthread_mutex_unlock(&hp.mu);
            successor = (MdSessionRequest){.capabilities = MD_CAP_VIDEO, .tree_format = MD_TREE_FORMAT_JSON};
            MD_CHECK(!md_session_request_prepare(&successor, time(NULL), 60));
            json = md_session_request_to_json(&successor);
            MD_CHECK(json && !md_nostr_send_session_request(client, host_pk, json));
            free(json);
            MD_CHECK(hist_wait(&hp, &hp.host_live, received));
            MD_CHECK(md_host_access_valid(&access, req.request_id));
            pthread_mutex_lock(&cp.mu);
            MD_CHECK(cp.matched == 1);
            pthread_mutex_unlock(&cp.mu);

            MdSessionRequest busy = {.capabilities = MD_CAP_VIDEO};
            MD_CHECK(!md_session_request_prepare(&busy, time(NULL), 30));
            pthread_mutex_lock(&cp.mu);
            cp.req = busy; cp.armed = true;
            pthread_mutex_unlock(&cp.mu);
            char *request = md_session_request_to_json(&busy);
            MD_CHECK(request && !md_nostr_send_session_request(client, host_pk, request));
            free(request);
            MD_CHECK(hist_wait(&cp, &cp.rejections, 1));
            pthread_mutex_lock(&cp.mu);
            MD_CHECK(!strcmp(cp.rejection_reason, "busy"));
            pthread_mutex_unlock(&cp.mu);
            MD_CHECK(md_host_access_valid(&access, req.request_id));
            /* Restore correlation to the held request before owner teardown. */
            pthread_mutex_lock(&cp.mu);
            cp.req = successor; cp.armed = true;
            pthread_mutex_unlock(&cp.mu);
            MD_CHECK(!md_stream_start_liveness(p.host));
            /* Only a partial frame arrives; it cannot renew the deadline. */
            uint8_t partial = MD_PROTOCOL_VERSION;
            MD_CHECK(md_socket_send(md_stream_get_fd(p.peer), &partial, 1, 0) == 1);
            MD_CHECK(md_stream_recv(p.host, &hdr, &payload, 15000) < 0);
            MD_CHECK(md_stream_silence_expired(p.host));
        } else {
            if (round == 2) {
                /* Abortive close on this plaintext fixture leg sends RST. */
                struct linger abortive = {.l_onoff = 1, .l_linger = 0};
                MD_CHECK(!md_socket_setopt(md_stream_get_fd(p.peer), SOL_SOCKET, SO_LINGER,
                                           &abortive, sizeof(abortive)));
                md_stream_destroy(p.peer);
                p.peer = NULL;
            } else md_stream_close(p.peer);
            MD_CHECK(md_stream_recv(p.host, &hdr, &payload, 1000) < 0);
        }
        free(payload);
        host_finish_client(&ctx, p.host);
        md_stream_destroy(p.peer);
        MD_CHECK(!ctx.client && !session.stream_token[0]);
        if (!round) continue; /* next iteration must bind the held successor */
        MD_CHECK(!host_has_request(&ctx));
        /* A new authenticated rumor can carry the same request ID. Vary
         * insignificant JSON whitespace so this exercises the admission
         * ledger, not the bridge's rumor-ID deduplication. */
        pthread_mutex_lock(&hp.mu);
        unsigned replay_target = hp.host_live + 1;
        pthread_mutex_unlock(&hp.mu);
        json = md_session_request_to_json(&first);
        char replay[2048];
        MD_CHECK(json && round + 1 + strlen(json) < sizeof(replay));
        snprintf(replay, sizeof(replay), "%*s%s", (int)round + 1, "", json);
        MD_CHECK(!md_nostr_send_session_request(client, host_pk, replay));
        free(json);
        MD_CHECK(hist_wait(&hp, &hp.host_live, replay_target));
        MD_CHECK(time(NULL) < first.expires_at && !host_has_request(&ctx));
    }
    md_agent_destroy(agent);
    md_nostr_destroy(client);
    md_nostr_stop(host);
    host_join_busy_replies(&ctx);
    md_nostr_destroy(host);
    md_host_access_destroy(&access);
    go_channel_close(ctx.session_req_ch); go_channel_unref(ctx.session_req_ch);
    hist_free(&hp); hist_free(&cp);
    pthread_mutex_destroy(&ctx.client_mu);
    OPENSSL_cleanse(old_accept.stream_token, sizeof(old_accept.stream_token));
}

static void test_agent_replacement_failure(void) {
    MdSession s; md_session_init(&s);
    s.tree_format = MD_TREE_FORMAT_JSON;
    HostCtx ctx = context(&s);
    MdAgentConfig cfg = { .tree_format = MD_TREE_FORMAT_COMPACT };
    MdAgent *agent = md_agent_create(&cfg), *original = agent;
    MD_CHECK(agent);
    ctx.agent = agent;
    fail_agent_create = true;
    MD_CHECK(host_replace_agent(&ctx, &agent, &cfg) < 0);
    MD_CHECK(agent == original && ctx.agent == original);
    fail_agent_create = false;
    MD_CHECK(host_replace_agent(&ctx, &agent, &cfg) == 0);
    MD_CHECK(agent != original && ctx.agent == agent);
    MD_CHECK(cfg.tree_format == MD_TREE_FORMAT_JSON);
    md_agent_destroy(agent);
}

static void test_quality_admission_deadline(void) {
    MdSession s; md_session_init(&s);
    MD_CHECK(!md_session_request(&s,"fixture-peer",MD_CAP_VIDEO,MD_TREE_FORMAT_COMPACT));
    MD_CHECK(!md_session_accept(&s,"negotiated-id",MD_CAP_VIDEO));
    HostCtx ctx=context(&s); ctx.capture_required=true; ctx.capture_ready=true;
    ctx.quality_pending=true; ctx.quality_policy=(MdQuality){0,0,1000000,30};
    MD_CHECK(!md_session_request_prepare(&ctx.pending_req,(int64_t)time(NULL),30));
    pthread_mutex_init(&ctx.client_mu,NULL); md_cond_init_monotonic(&ctx.capture_control_cv);
    unsigned before=publish_calls;
    MD_CHECK(host_publish_session_accept(&ctx,NULL)<0);
    MD_CHECK(ctx.quality_error && !ctx.quality_pending && !ctx.output_pending);
    MD_CHECK(publish_calls==before && s.state!=MD_SESSION_ACTIVE);
    /* Deterministic stop at the wait boundary, without a successful timeout or
     * a capture producer. Managed shutdown must never publish late authority. */
    md_session_init(&s);
    MD_CHECK(!md_session_request(&s,"fixture-peer",MD_CAP_VIDEO,MD_TREE_FORMAT_COMPACT));
    MD_CHECK(!md_session_accept(&s,"negotiated-id",MD_CAP_VIDEO));
    ctx.session=&s; ctx.quality_error=false; ctx.quality_pending=true;
    stop_control_wait=true;
    MD_CHECK(host_publish_session_accept(&ctx,NULL)<0);
    stop_control_wait=false; atomic_store(&g_running,true);
    MD_CHECK(publish_calls==before && s.state!=MD_SESSION_ACTIVE);
    pthread_cond_destroy(&ctx.capture_control_cv); pthread_mutex_destroy(&ctx.client_mu);
}
static void test_quality_rollback(void) {
    Pair p=pair(); MdSession s; MdSessionAccept a=reserve(&s,MD_CAP_VIDEO);
    send_proof(p,&a); MD_CHECK(!md_stream_accept_binding(p.host,&s)); ack(p,MD_CAP_VIDEO);
    HostCtx ctx={.client=p.host,.session=&s,.quality={32,32,1000000,15},.quality_policy={0,0,8000000,60},
        .applied_quality={64,64,1000000,30},.quality_revision=2,.applied_quality_revision=1,.quality_state_pending=true};
    pthread_mutex_init(&ctx.client_mu,NULL); pthread_cond_init(&ctx.capture_control_cv,NULL);
    MdEncoderConfig cfg={.width=64,.height=64,.fps=30,.bitrate=1000000};
    MdEncoder *e=md_encoder_create(&cfg); MD_CHECK(e);
    host_capture_sync_init(&ctx.sync,e,NULL,&ctx.client_mu,&ctx.pkt_seq,64,64,NULL);
    uint8_t pixels[64*64*4]={0};
    HostCaptureFrame f = {.frame = {.data=pixels,.width=64,.height=64,.stride=256,
        .data_size=sizeof(pixels),.format=MD_PIX_CAPTURE_BGRA,.buf_type=MD_BUF_CPU}, .rect={0,0,64,64}};
    CaptureThread ct = {.host=&ctx,.encoder=e};
    MD_CHECK(host_start_writer(&ctx, p.host) == 0);
    fail_quality=true; host_encode_frame(&ct,&f,true,true); fail_quality=false;
    MD_CHECK(!atomic_load(&ctx.capture_failed) && ctx.quality.max_width==64 && md_encoder_get_bitrate(e)==1000000);
    MdPacketHeader h; uint8_t *body=NULL;
    MD_CHECK(!md_stream_recv(p.peer,&h,&body,1000) && h.type==MD_PKT_SESSION_STATE); free(body);
    host_encode_frame(&ct,&f,true,true);
    MD_CHECK(!md_stream_recv(p.peer,&h,&body,1000) && h.type==MD_PKT_VIDEO_FRAME); free(body);
    host_stop_writer(&ctx, p.host); destroy_pair(p);
    ctx.quality=(MdQuality){32,32,1000000,15};
    ctx.quality_revision++; ctx.quality_pending=true;
    fail_quality=true; host_encode_frame(&ct,&f,false,false); fail_quality=false;
    MD_CHECK(ctx.quality_error && !ctx.quality_pending && !atomic_load(&ctx.capture_failed));
    ctx.quality_error=false; ctx.control_epoch++; ctx.quality_revision++; ctx.quality_pending=true;
    host_encode_frame(&ct,&f,false,false);
    MD_CHECK(!ctx.quality_pending && !atomic_load(&ctx.capture_failed));
    free(ctx.quality_pixels); md_encoder_destroy(e);
    pthread_cond_destroy(&ctx.capture_control_cv); pthread_mutex_destroy(&ctx.client_mu);
}
static void test_feature_state_flood(void) {
    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    send_proof(p, &a); MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    HostCtx ctx = {.session = &s};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    host_capture_sync_init(&ctx.sync, NULL, NULL, &ctx.client_mu, &ctx.video_seq_end, 64, 64, NULL);
    MD_CHECK(!host_start_writer(&ctx, p.host));

    /* Hold the real writer at the producer boundary, not by sleeping or
     * assuming the receiver's socket buffer fills at a particular size. */
    pthread_mutex_lock(&ctx.client_mu);
    for (unsigned i = 0; i < HOST_CONTROL_PACKETS; i++)
        host_enqueue_control(&ctx, MD_PKT_PONG, 0, NULL, 0);
    for (unsigned i = 0; i < HOST_VIDEO_PACKETS; i++) {
        uint8_t frame = i;
        host_enqueue(&ctx, MD_PKT_VIDEO_FRAME, MD_CAP_VIDEO, &frame, sizeof(frame),
            host_frame_tag(ctx.control_epoch, host_capture_sync_frame_tag(&ctx.sync)), 0, true);
    }
    uint8_t body[MD_FEATURE_JSON_MAX];
    memset(body, ' ', sizeof(body)); body[0] = '{'; body[1] = '}';
    MdFeatureFrame state = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_STATE,
        .body = body, .body_len = sizeof(body)};
    unsigned dropped = 0;
    for (unsigned i = 1; i <= 1000; i++) {
        state.operation_id = i;
        if (!host_enqueue_feature(&ctx, &state, ctx.control_epoch, MD_SEND_PROGRESS)) dropped++;
    }
    MD_CHECK(dropped && ctx.writer.control.count == HOST_CONTROL_PACKETS &&
        ctx.writer.video.count == HOST_VIDEO_PACKETS && md_stream_is_connected(p.host));
    /* Reserve all admitted operations, then flood the independent refusal slot. */
    const uint64_t first = 1001, refusal = first + MD_FEATURE_ACTIVE_MAX;
    for (uint64_t id = first; id < refusal; id++)
        MD_CHECK(md_feature_queue_reserve(&ctx.writer.feature, id));
    for (uint64_t id = refusal; id < refusal + 1000; id++) {
        state.operation_id = id;
        MD_CHECK(host_enqueue_feature(&ctx, &state, ctx.control_epoch, MD_SEND_REFUSAL) ==
                 (id == refusal));
    }
    for (uint64_t id = first; id < refusal; id++) {
        state.operation_id = id;
        MD_CHECK(host_enqueue_feature(&ctx, &state, ctx.control_epoch, MD_SEND_TERMINAL));
    }
    /* Retired operations still own their capacity until the writer drains them. */
    MD_CHECK(!md_feature_queue_reserve(&ctx.writer.feature, refusal + 1000));
    unsigned features = ctx.writer.feature.count;
    pthread_mutex_unlock(&ctx.client_mu);

    unsigned seen[MD_FEATURE_ACTIVE_MAX + 1] = {0};
    unsigned total = HOST_CONTROL_PACKETS + HOST_VIDEO_PACKETS + features;
    for (unsigned i = 0; i < total; i++) {
        MdPacketHeader h;
        uint8_t *data = NULL;
        int rc = md_stream_recv(p.peer, &h, &data, 1000);
        MD_CHECK(rc == 0);
        if (rc) break;
        MD_CHECK(h.sequence == i);
        if (i < HOST_CONTROL_PACKETS) MD_CHECK(h.type == MD_PKT_PONG);
        else {
            unsigned j = i - HOST_CONTROL_PACKETS;
            if (j < 2 * HOST_VIDEO_PACKETS && j % 2) {
                MD_CHECK(h.type == MD_PKT_VIDEO_FRAME && h.payload_len == 1 && data && *data == j / 2);
            } else {
                MdFeatureFrame reply;
                MD_CHECK(h.type == MD_PKT_FEATURE && h.payload_len == MD_FEATURE_HEADER_SIZE + sizeof(body));
                if (md_feature_decode(&reply, data, h.payload_len)) {
                    if (reply.operation_id >= first && reply.operation_id <= refusal)
                        seen[reply.operation_id - first]++;
                    if (!j) MD_CHECK(reply.operation_id == refusal);
                } else MD_CHECK(false);
            }
        }
        free(data);
    }
    for (unsigned i = 0; i <= MD_FEATURE_ACTIVE_MAX; i++) MD_CHECK(seen[i] == 1);
    pthread_mutex_lock(&ctx.client_mu);
    MD_CHECK(md_feature_queue_reserve(&ctx.writer.feature, refusal + 1000));
    pthread_mutex_unlock(&ctx.client_mu);
    MD_CHECK(md_stream_is_connected(p.host));
    host_stop_writer(&ctx, p.host);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
}

typedef struct { uint32_t caps, features; } FeaturePolicy;

static uint32_t fixture_base_scope(const void *policy, const char *peer) {
    (void)peer;
    return ((const FeaturePolicy *)policy)->caps;
}

static uint32_t fixture_feature_scope(const void *policy, const char *peer) {
    (void)peer;
    return ((const FeaturePolicy *)policy)->features;
}

static void test_feature_projection(void) {
    const char *peer = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    const int64_t now = time(NULL);
    const uint32_t bit = MD_FEATURE_SCREENSHOT;
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    md_host_access_set_features(&access, bit);
    FeaturePolicy scope = {MD_CAP_VIDEO, bit};
    MdNostrAclView policy = {.version = 1, .loaded = true, .policy = &scope,
        .grant = fixture_base_scope, .feature_grant = fixture_feature_scope};
    md_host_access_project(&policy, &access);
    for (unsigned stage = 0; stage < 3; stage++) {
        /* Old viewer, feature reduction/regrant, then fresh feature session. */
        MdSessionRequest req = {.capabilities = MD_CAP_VIDEO, .live_grants = true,
            .features = stage ? bit : 0};
        MD_CHECK(!md_session_request_prepare(&req, now, 30));
        MD_CHECK(md_host_access_auto_features(&access, peer, &req, scope.caps,
            scope.features & req.features, now) == MD_HOST_ADMISSION_RESERVED);
        MdSession s;
        md_session_init(&s);
        MD_CHECK(!md_session_accept(&s, "negotiated-id", scope.caps));
        s.features = req.features;
        MdSessionAccept acc;
        MD_CHECK(md_host_access_prepare(&access, req.request_id, &s, &acc, true));
        MD_CHECK(acc.live_grants);
        char *accept = md_session_accept_to_json(&acc);
        MD_CHECK(accept && (strstr(accept, "\"features_v1\"") != NULL) == (stage != 0));
        free(accept);
        char *proof = md_session_bind_to_json(&acc);
        MD_CHECK(proof && md_host_access_bound(&access, req.request_id, &s,
            (const uint8_t *)proof, strlen(proof), true, UINT64_MAX));
        free(proof);
        MdHostGrantUpdate update = md_host_access_grant_update(&access, req.request_id);
        MD_CHECK(update.grants.features == req.features);
        if (stage == 1) {
            /* Project successive winners before any worker observes the first. */
            scope.features = 0;
            policy.version++;
            md_host_access_project(&policy, &access);
            scope.features = bit;
            policy.version++;
            md_host_access_project(&policy, &access);
            MdHostGrantUpdate reduced = md_host_access_grant_update(&access, req.request_id);
            MD_CHECK(reduced.grants.revision > update.grants.revision &&
                reduced.grants.granted == MD_CAP_VIDEO && !reduced.grants.features);
        }
        md_host_access_release(&access, req.request_id);
    }
    md_host_access_destroy(&access);
}

static void test_legacy_feature_stream(void) {
    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve(&s, MD_CAP_VIDEO);
    send_proof(p, &a);
    MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack(p, MD_CAP_VIDEO);
    HostCtx ctx = {.session = &s};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!host_start_writer(&ctx, p.host));
    const MdFeatureFrame frame = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_STATE,
        .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2};
    pthread_mutex_lock(&ctx.client_mu);
    MD_CHECK(!host_enqueue_feature(&ctx, &frame, ctx.control_epoch, MD_SEND_TERMINAL));
    MD_CHECK(!ctx.writer.feature.count);
    pthread_mutex_unlock(&ctx.client_mu);

    uint8_t wire[MD_FEATURE_HEADER_SIZE + 2];
    MdFeatureFrame start = frame;
    start.kind = MD_FEATURE_START;
    MD_CHECK(md_feature_encode(&start, wire, sizeof(wire)) == sizeof(wire));
    const uint8_t types[] = {0x7f, MD_PKT_FEATURE};
    for (size_t i = 0; i < sizeof(types); i++) {
        MD_CHECK(!md_stream_send(p.peer, types[i], 0, wire, sizeof(wire)));
        MdPacketHeader h;
        uint8_t *body = NULL;
        MD_CHECK(!md_stream_recv(p.host, &h, &body, 1000) && h.type == types[i]);
        handle_client_packet(&ctx, &h, body);
        free(body);
        if (!i) MD_CHECK(md_stream_is_connected(p.host));
    }
    closed(p);
    host_stop_writer(&ctx, p.host);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
}

static void test_local_stream_stop(void) {
    MdHostAccess access;
    HostServices services;
    const MdCapabilityPolicy policy = {.enabled=MD_FEATURE_FILES_READ};
    MD_CHECK(!md_host_access_init(&access));
    MD_CHECK(host_services_init(&services,&policy));
    HostCtx ctx = {.services=&services};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu,NULL));
    host_services_bind_status(&services,&access);
    services.stream_data = &ctx;
    services.stream_stop = host_stop_stream_feature;
    MdFeatureFrame start = {.feature=MD_WIRE_FILES_READ,.kind=MD_FEATURE_START,
        .operation_id=33,.body=(const uint8_t *)"{}",.body_len=2};
    MdFeatureOperation *op = NULL;
    MD_CHECK(md_feature_admit(&ctx.feature_ops,&start,MD_FEATURE_VIEWER,MD_FEATURE_FILES_READ,
        MD_FEATURE_FILES_READ,&op) == MD_FEATURE_DISPATCH && op);
    uint64_t id = UINT64_C(1) << 63;
    op->local_activity = id;
    snprintf(ctx.pending_client_pk,sizeof(ctx.pending_client_pk),"%064x",0x5eed);
    HostFeatureOwner owner = host_feature_owner_viewer(ctx.pending_client_pk);
    host_services_op_started(&services,MD_FEATURE_FILES_READ,id,atomic_load(&services.generation),
        &owner,HOST_FEATURE_STREAM,HOST_FEATURE_OUT);
    cJSON *status = cJSON_CreateObject();
    access.feature_snapshot(access.feature_data,status);
    const cJSON *row, *entry = NULL;
    cJSON_ArrayForEach(row,cJSON_GetObjectItemCaseSensitive(status,"feature_status"))
        if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row,"feature")),"files-read"))
            entry = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(row,"operations"),0);
    MD_CHECK(entry && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry,"owner_class")),"viewer"));
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry,"owner_pubkey")),
                     ctx.pending_client_pk));
    cJSON_Delete(status);
    MD_CHECK(!access.feature_stop(access.feature_data,MD_FEATURE_FILES_READ,id));
    MD_CHECK(!op->id);
    MD_CHECK(md_feature_admit(&ctx.feature_ops,&start,MD_FEATURE_VIEWER,MD_FEATURE_FILES_READ,
        MD_FEATURE_FILES_READ,&op) == MD_FEATURE_CLOSE);
    MD_CHECK(!strcmp(access.feature_stop(access.feature_data,MD_FEATURE_FILES_READ,id),"not_found"));
    host_clear_features(&ctx);
    pthread_mutex_destroy(&ctx.client_mu);
    host_services_destroy(&services);
    md_host_access_destroy(&access);
}

static void test_feature_dispatch(void) {
    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    send_proof(p, &a); MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    HostCtx ctx = {.session = &s};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!host_start_writer(&ctx, p.host));
    uint8_t wire[MD_FEATURE_HEADER_SIZE + 2];
    MdFeatureFrame start = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_START, .operation_id = 1,
        .body = (const uint8_t *)"{}", .body_len = 2};
    MD_CHECK(md_feature_encode(&start, wire, sizeof(wire)) == sizeof(wire));
    MdPacketHeader h = {.type = MD_PKT_FEATURE, .payload_len = sizeof(wire)};
    handle_client_packet(&ctx, &h, wire);
    uint8_t *data = NULL;
    if (md_stream_recv(p.peer, &h, &data, 1000) == 0) {
        MdFeatureFrame reply;
        if (md_feature_decode(&reply, data, h.payload_len)) {
            MD_CHECK(h.type == MD_PKT_FEATURE && reply.feature == start.feature &&
                reply.kind == MD_FEATURE_STATE && reply.operation_id == start.operation_id);
            cJSON *json = md_feature_parse_json(&reply);
            const char *error = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "error"));
#ifdef MD_HAVE_SCREENSHOT
            MD_CHECK(error && !strcmp(error, "unavailable"));
#else
            MD_CHECK(error && !strcmp(error, "unsupported"));
#endif
            cJSON_Delete(json);
        } else MD_CHECK(false);
    } else MD_CHECK(false);
    free(data);
    MdFeatureFrame cancel = {.feature = start.feature, .kind = MD_FEATURE_CANCEL, .operation_id = 1};
    h.payload_len = md_feature_encode(&cancel, wire, sizeof(wire));
    handle_client_packet(&ctx, &h, wire);
    MD_CHECK(md_stream_is_connected(p.host));
    h.payload_len = md_feature_encode(&start, wire, sizeof(wire));
    handle_client_packet(&ctx, &h, wire); /* cannot reuse retired ID */
    closed(p);
    host_stop_writer(&ctx, p.host);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
}

static void expect_availability(Pair p, uint32_t grants, MdWireFeature feature,
                                MdFeatureAvailability state, uint32_t unavailable) {
    MdPacketHeader h;
    uint8_t *payload = NULL;
    uint32_t mask = UINT32_MAX;
    MD_CHECK(!md_stream_recv(p.peer, &h, &payload, 1000) &&
        h.type == MD_PKT_FEATURE_AVAILABILITY &&
        md_feature_availability_read(payload, h.payload_len, grants, &mask) &&
        payload[feature] == state && mask == unavailable);
    free(payload);
}

#include "file_loopback_fixture.inc"

HostFileResult host_files_test_wait(HostFiles *, const HostOperationOwner *, HostFileDirection, const char *);

#ifndef _WIN32
static bool availability_lease_valid(void *data) { (void)data; return true; }
static void availability_lease_ref(void *data) { (void)data; }

/* Reuse the files service's on-demand revalidation, as an MCP operation can
 * do even when the viewer's start controls are hidden. */
static void probe_file_root(HostServices *services, HostFileDirection direction,
                            const MdCapabilityRoot *root, bool lost) {
    HostFiles *files = host_services_files(services);
    HostOperationOwner owner = {.kind = HOST_OWNER_STDIO, .generation = atomic_load(&services->generation),
        .id.stdio_connection = 1};
    const char path[] = "missing/leaf";
    HostFileSpec spec = {.direction = direction, .root = root->id, .path = path, .path_len = sizeof(path) - 1};
    HostFileLease lease = {NULL, availability_lease_valid, availability_lease_ref, availability_lease_ref};
    HostFileResult start = host_files_begin(files, &owner, lease, &spec);
    if (start.code != MD_MCP_OK) abort();
    HostFileResult result = host_files_test_wait(files, &owner, direction, start.handle);
    MD_CHECK(result.code == (lost ? MD_MCP_UNAVAILABLE : MD_MCP_DENIED));
    host_file_result_clear(&result);
    host_file_result_clear(&start);
}
#endif

static void test_shell_availability_and_late_start(void) {
    const uint32_t features = MD_FEATURE_SHELL | MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE;
    MdCapabilityPolicy config = {.enabled = features, .read_count = 2, .write_count = 2,
        .read_roots = {{.id = "read-a"}, {.id = "read-b"}},
        .write_roots = {{.id = "write-a"}, {.id = "write-b"}}};
#ifndef _WIN32
    char dir[MD_POLICY_PATH_MAX];
    HostInstanceLock file_lock;
    fx_tempdir(dir, "file-availability");
    fx_lock(&file_lock, dir);
    for (size_t i = 0; i < 2; ++i) {
        fx_join(config.read_roots[i].path, dir, config.read_roots[i].id);
        fx_join(config.write_roots[i].path, dir, config.write_roots[i].id);
        fx_mkdir(config.read_roots[i].path);
        fx_mkdir(config.write_roots[i].path);
    }
#endif
    HostServices services;
    MdHostAccess access;
    MD_CHECK(host_services_init(&services, &config));
    MD_CHECK(!md_host_access_init(&access));
    host_services_bind_status(&services, &access);
#ifndef _WIN32
    host_services_start_files(&services, &file_lock);
    host_services_status_arm(&services, MD_FEATURE_FILES_WRITE);
#endif
    md_host_access_set_features(&access, features);

    FeaturePolicy scope = {MD_CAP_VIDEO, features};
    MdNostrAclView policy = {.version = 1, .loaded = true, .policy = &scope,
        .grant = fixture_base_scope, .feature_grant = fixture_feature_scope};
    md_host_access_project(&policy, &access);
    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, scope.caps, features);
    send_proof(p, &a);
    MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, scope.caps, features);

    MdSession binding;
    md_session_init(&binding);
    HostCtx ctx = context(&s);
    ctx.access = &access;
    ctx.services = &services;
    ctx.policy_stream = p.host;
    ctx.pending_req = (MdSessionRequest){.capabilities = scope.caps, .features = features, .live_grants = true};
    const char *peer = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    const int64_t now = time(NULL);
    MD_CHECK(!md_session_request_prepare(&ctx.pending_req, now, 30));
    MD_CHECK(md_host_access_auto_features(&access, peer, &ctx.pending_req, scope.caps,
        features, now) == MD_HOST_ADMISSION_RESERVED);
    MD_CHECK(!md_session_accept(&binding, "negotiated-id", scope.caps));
    binding.features = features;
    MD_CHECK(md_host_access_prepare(&access, ctx.pending_req.request_id, &binding, &a, true));
    char *proof = md_session_bind_to_json(&a);
    MD_CHECK(proof && md_host_access_bound(&access, ctx.pending_req.request_id, &binding,
        (const uint8_t *)proof, strlen(proof), true, UINT64_MAX));
    free(proof);
    services.stream_stop = host_stop_stream_feature;
    services.stream_data = &ctx;
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!pthread_mutex_init(&ctx.input_mu, NULL));
    ctx.sync.input_mu = &ctx.input_mu;
    MD_CHECK(!pthread_create(&ctx.policy_thread, NULL, host_watch_connection_policy, &ctx));
    MD_CHECK(!host_start_writer(&ctx, p.host));

    /* No media, operation or management traffic should be needed to wake the writer. */
    host_services_status_arm(&services, MD_FEATURE_FILES_READ);
#ifndef _WIN32
    for (unsigned d = 0; d < 2; ++d) {
        const MdCapabilityRoot *roots = d == HOST_FILE_READ ? config.read_roots : config.write_roots;
        MdWireFeature wire_feature = d == HOST_FILE_READ ? MD_WIRE_FILES_READ : MD_WIRE_FILES_WRITE;
        uint32_t bit = md_feature_grant(wire_feature);
        char moved[2][MD_POLICY_PATH_MAX];
        for (size_t n = 0; n < 2; ++n) {
            fx_join(moved[n], dir, n ? "moved-b" : "moved-a");
            if (rename(roots[n].path, moved[n])) abort();
            probe_file_root(&services, d, &roots[n], true);
            expect_availability(p, features, wire_feature,
                n ? MD_FEATURE_UNAVAILABLE : MD_FEATURE_DEGRADED, n ? bit : 0);
            MD_CHECK(host_grant_update(&ctx).grants.features == features);
        }
        for (size_t n = 0; n < 2; ++n) {
            if (rename(moved[n], roots[n].path)) abort();
            probe_file_root(&services, d, &roots[n], false);
            expect_availability(p, features, wire_feature,
                n ? MD_FEATURE_AVAILABLE : MD_FEATURE_DEGRADED, 0);
            MD_CHECK(host_grant_update(&ctx).grants.features == features);
        }
    }
#endif

    MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SHELL, 0));
    expect_availability(p, features, MD_WIRE_SHELL, MD_FEATURE_DISARMED, MD_FEATURE_SHELL);
    MD_CHECK(md_host_access_features(&access) == (MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE));
    MD_CHECK(host_grant_update(&ctx).grants.features == features);
    const uint8_t body[] = "{}";
    MdFeatureFrame start = {.kind = MD_FEATURE_START, .feature = MD_WIRE_SHELL,
        .operation_id = 1, .body = body, .body_len = sizeof(body) - 1};
    uint8_t wire[MD_FEATURE_HEADER_SIZE + sizeof(body)];
    size_t n = md_feature_encode(&start, wire, sizeof(wire));
    MD_CHECK(n);
    handle_client_packet(&ctx, &(MdPacketHeader){.type = MD_PKT_FEATURE, .payload_len = n}, wire);
    MdPacketHeader h;
    uint8_t *payload = NULL;
    MdFeatureFrame reply;
    if (!md_stream_recv(p.peer, &h, &payload, 1000) && h.type == MD_PKT_FEATURE &&
        md_feature_decode(&reply, payload, h.payload_len)) {
        MD_CHECK(reply.kind == MD_FEATURE_STATE && reply.feature == start.feature &&
            reply.operation_id == start.operation_id);
        cJSON *json = md_feature_parse_json(&reply);
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "code"));
        MD_CHECK(code && !strcmp(code, "disarmed"));
        cJSON_Delete(json);
    } else MD_CHECK(false);
    free(payload);
    MD_CHECK(md_stream_is_connected(p.host));

    host_stop_policy_watch(&ctx);
    host_stop_writer(&ctx, p.host);
    pthread_mutex_destroy(&ctx.input_mu);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
    host_services_destroy(&services);
#ifndef _WIN32
    for (size_t i = 0; i < 2; ++i) {
        MD_CHECK(!rmdir(config.read_roots[i].path));
        MD_CHECK(!rmdir(config.write_roots[i].path));
    }
    fx_unlock(&file_lock, dir);
    MD_CHECK(!rmdir(dir));
#endif
    md_host_access_destroy(&access);
}

static void test_shell_stop_reclaims_queued_terminal(void) {
    const MdCapabilityPolicy policy = {.enabled = MD_FEATURE_SHELL};
    HostServices services;
    MdHostAccess access;
    MD_CHECK(host_services_init(&services, &policy));
    MD_CHECK(!md_host_access_init(&access));
    host_services_bind_status(&services, &access);
    md_host_access_set_features(&access, MD_FEATURE_SHELL | MD_FEATURE_SCREENSHOT);
    HostCtx ctx = {.services = &services};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    ctx.writer.feature = (MdSendQueue){.slots = ctx.writer.feature_slots,
        .capacity = MD_FEATURE_QUEUE_SLOTS};
    services.stream_data = &ctx;
    services.stream_stop = host_stop_stream_feature;

    MdSendQueue *q = &ctx.writer.feature;
    MdFeatureOperation *op = &ctx.feature_ops.active[0];
    *op = (MdFeatureOperation){.id = 1, .feature = MD_WIRE_SHELL, .terminal_queued = true};
    for (uint64_t id = 1; id <= MD_FEATURE_ACTIVE_MAX; ++id)
        MD_CHECK(md_feature_queue_reserve(q, id));
    uint8_t *reserved = q->terminals[0].data;
    const uint8_t data[] = {42}, eof[] = "{\"state\":\"closed\",\"eof\":true}";
    MdFeatureFrame tail = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_DATA, .operation_id = 1,
        .body = data, .body_len = sizeof(data)};
    MdFeatureFrame state = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_STATE, .operation_id = 1,
        .body = eof, .body_len = sizeof(eof)-1};
    MD_CHECK(md_feature_queue_push(q, &tail, MD_FEATURE_HOST, 0, MD_SEND_ORDERED, 0));
    MD_CHECK(md_feature_queue_push(q, &state, MD_FEATURE_HOST, 0, MD_SEND_TERMINAL, 0));
    MD_CHECK(!md_feature_queue_reserve(q, MD_FEATURE_ACTIVE_MAX + 1));

    MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SHELL, 0));
    MD_CHECK(atomic_load(&services.disarmed) & MD_FEATURE_SHELL);
    MD_CHECK(md_host_access_features(&access) == MD_FEATURE_SCREENSHOT);
    MD_CHECK(q->count == 0 && op->id == 1 && !op->terminal_queued && op->service_error == MD_MCP_CANCELLED);
    const uint8_t cancelled[] = "{\"state\":\"failed\",\"code\":\"cancelled\"}";
    state.body = cancelled;
    state.body_len = sizeof(cancelled)-1;
    MD_CHECK(md_feature_queue_push(q, &state, MD_FEATURE_HOST, 0, MD_SEND_TERMINAL, 0));
    MD_CHECK(q->count == 1 && q->slots[q->head].data == reserved);
    host_clear_features(&ctx);
    md_send_queue_clear(q);
    pthread_mutex_destroy(&ctx.client_mu);
    host_services_destroy(&services);
    md_host_access_destroy(&access);
}

#ifdef MD_HAVE_SCREENSHOT
static void screenshot_send(HostCtx *ctx, MdFeatureFrame frame) {
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    MdPacketHeader header = {.type = MD_PKT_FEATURE,
        .payload_len = md_feature_encode(&frame, wire, sizeof(wire))};
    MD_CHECK(header.payload_len);
    handle_client_packet(ctx, &header, wire);
}

static bool screenshot_receive(Pair p, MdFeatureFrame *frame, uint8_t **body) {
    MdPacketHeader header;
    return !md_stream_recv(p.peer, &header, body, 1000) && header.type == MD_PKT_FEATURE &&
        md_feature_decode(frame, *body, header.payload_len);
}

static bool screenshot_join_worker(HostCtx *ctx) {
    host_screenshot_pump(ctx);
    if (!ctx->screenshot.started) return false;
    pthread_join(ctx->screenshot.thread, NULL);
    pthread_mutex_lock(&ctx->client_mu);
    ctx->screenshot.started = false;
    pthread_mutex_unlock(&ctx->client_mu);
    host_screenshot_pump(ctx);
    return true;
}

static void test_screenshot_local_stop(void) {
    const MdCapabilityPolicy policy = {.enabled = MD_FEATURE_SCREENSHOT};
    HostServices services;
    MdHostAccess access;
    MD_CHECK(host_services_init(&services, &policy));
    MD_CHECK(!md_host_access_init(&access));
    host_services_bind_status(&services, &access);

    fake_output_capture = true;
    services.capture = host_capture_owner_create(&(MdCaptureConfig){0});
    HostCaptureFrame first;
    MD_CHECK(!host_capture_owner_arm(services.capture, 0, &first));
    fake_output_capture = false;
    services.screenshot = host_screenshot_service_slot(&services);
    host_services_status_arm(&services, MD_FEATURE_SCREENSHOT);

    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    send_proof(p, &a); MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    HostCtx ctx = {.session = &s, .services = &services, .client = p.host,
        .screenshot_service = services.screenshot.instance};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!pthread_cond_init(&ctx.writer.ready, NULL));
    ctx.writer.feature = (MdSendQueue){.slots = ctx.writer.feature_slots,
        .capacity = MD_FEATURE_QUEUE_SLOTS};
    ctx.writer.started = true; /* Hold writer at the queue boundary. */
    services.stream_data = &ctx;
    services.stream_stop = host_stop_stream_feature;

    /* Hold snapshot acquisition until local Stop returns: Stop must neither
     * wait for the worker nor allow queued bytes to survive cancellation. */
    pthread_mutex_lock(&services.capture->mu);
    screenshot_send(&ctx, (MdFeatureFrame){.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_START,
        .operation_id = 33, .body = (const uint8_t *)"{}", .body_len = 2});
    host_screenshot_pump(&ctx);

    pthread_mutex_lock(&ctx.client_mu);
    uint64_t id = ctx.screenshot.op ? ctx.screenshot.op->local_activity : 0;
    MD_CHECK(id > INT64_MAX && ctx.screenshot.started);
    const uint8_t byte = 42;
    MdFeatureFrame queued = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_DATA,
        .operation_id = 33, .body = &byte, .body_len = 1};
    MD_CHECK(host_enqueue_feature(&ctx, &queued, ctx.control_epoch, MD_SEND_PROGRESS));
    pthread_mutex_unlock(&ctx.client_mu);

    pthread_mutex_lock(&services.status_mu);
    MD_CHECK(services.operations[0].id == id &&
        services.operations[0].transport == HOST_FEATURE_STREAM &&
        services.operations[0].direction == HOST_FEATURE_OUT);
    pthread_mutex_unlock(&services.status_mu);
    MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SCREENSHOT, id));
    pthread_mutex_lock(&ctx.client_mu);
    MD_CHECK(!ctx.screenshot.op && atomic_load(&ctx.screenshot.cancelled));
    MD_CHECK(ctx.writer.feature.count == 1);
    MdSendPacket packet = md_send_queue_pop(&ctx.writer.feature);
    MD_CHECK(packet.feature.kind == MD_FEATURE_STATE && packet.feature.operation_id == 33);
    free(packet.data);
    pthread_mutex_unlock(&ctx.client_mu);

    pthread_mutex_lock(&services.status_mu);
    MD_CHECK(!services.operations[0].id);
    pthread_mutex_unlock(&services.status_mu);
    pthread_mutex_unlock(&services.capture->mu);
    host_screenshot_drain(&ctx);

    pthread_mutex_lock(&ctx.client_mu);
    host_clear_features(&ctx);
    md_send_queue_clear(&ctx.writer.feature);
    pthread_mutex_unlock(&ctx.client_mu);
    pthread_cond_destroy(&ctx.writer.ready);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
    host_services_destroy(&services);
    md_host_access_destroy(&access);
}

static void test_screenshot_transfer(void) {
    fake_output_capture = true;
    HostCaptureOwner *owner = host_capture_owner_create(&(MdCaptureConfig){0});
    HostCaptureFrame first;
    MD_CHECK(!host_capture_owner_arm(owner, 0, &first));
    fake_output_capture = false;
    HostScreenshotService *service = host_screenshot_service_create(owner);
    MD_CHECK(service);

    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    send_proof(p, &a); MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, MD_FEATURE_SCREENSHOT);
    HostCtx ctx = {.session = &s, .screenshot_service = service};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!host_start_writer(&ctx, p.host));

    MdFeatureFrame start = {.feature = MD_WIRE_SCREENSHOT, .kind = MD_FEATURE_START,
        .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2};
    MdFeatureFrame frame, credit;
    uint8_t *body = NULL;
    cJSON *state = NULL;
    MdViewerScreenshot shot = {0};

    /* MCP and the viewer contend for the same service reservation. */
    MD_CHECK(host_screenshot_service_reserve(service) == MD_MCP_OK);
    screenshot_send(&ctx, start);
    MD_CHECK(screenshot_join_worker(&ctx));
    if (!screenshot_receive(p, &frame, &body)) { MD_CHECK(false); goto done; }
    state = md_feature_parse_json(&frame);
    const char *error = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(state, "error"));
    MD_CHECK(error && !strcmp(error, "busy"));
    cJSON_Delete(state); state = NULL;
    free(body); body = NULL;
    host_screenshot_service_release(service);

    ++start.operation_id;
    screenshot_send(&ctx, start);
    if (!screenshot_join_worker(&ctx)) { MD_CHECK(false); goto done; }
    if (!screenshot_receive(p, &frame, &body)) { MD_CHECK(false); goto done; }
    state = md_feature_parse_json(&frame);
    MD_CHECK(frame.operation_id == start.operation_id && frame.kind == MD_FEATURE_STATE);
    const cJSON *width = cJSON_GetObjectItemCaseSensitive(state, "width");
    MD_CHECK(cJSON_IsNumber(width) && width->valueint == (int)first.frame.width);
    MD_CHECK(md_viewer_screenshot_receive(&shot, &frame, state, &credit) == MD_SCREENSHOT_RECEIVING);
    cJSON_Delete(state); state = NULL;
    free(body); body = NULL;
    host_screenshot_pump(&ctx);
    MD_CHECK(ctx.screenshot.op && !ctx.screenshot.op->flow[MD_FEATURE_HOST].next);

    /* Feed only seven bytes of initial credit, then replenish after staging. */
    MdFeatureFrame small = credit;
    small.value = 7;
    screenshot_send(&ctx, small);
    do {
        host_screenshot_pump(&ctx);
        if (!screenshot_receive(p, &frame, &body)) { MD_CHECK(false); goto done; }
        MD_CHECK(frame.kind == MD_FEATURE_DATA && frame.operation_id == start.operation_id);
        if (!shot.received) MD_CHECK(frame.body_len == 7);
        MD_CHECK(md_viewer_screenshot_receive(&shot, &frame, NULL, &credit) == MD_SCREENSHOT_RECEIVING);
        size_t length;
        MD_CHECK(!md_viewer_screenshot_take(&shot, &length) && !length);
        free(body); body = NULL;
        screenshot_send(&ctx, credit);
    } while (shot.received < shot.length);

    host_screenshot_pump(&ctx);
    if (!screenshot_receive(p, &frame, &body)) { MD_CHECK(false); goto done; }
    state = md_feature_parse_json(&frame);
    MD_CHECK(md_viewer_screenshot_receive(&shot, &frame, state, &credit) == MD_SCREENSHOT_COMPLETE);
    size_t length;
    uint8_t *png = md_viewer_screenshot_take(&shot, &length);
    png_image image = {.version = PNG_IMAGE_VERSION};
    MD_CHECK(png && png_image_begin_read_from_memory(&image, png, length));
    MD_CHECK(image.width == first.frame.width && image.height == first.frame.height);
    image.format = PNG_FORMAT_RGB;
    uint8_t *pixels = malloc(PNG_IMAGE_SIZE(image));
    if (pixels && image.width && image.height) {
        MD_CHECK(png_image_finish_read(&image, NULL, pixels, 0, NULL));
        MD_CHECK(pixels[0] == 123 && pixels[PNG_IMAGE_SIZE(image) - 1] == 123);
    }
    free(pixels);
    png_image_free(&image);
    free(png);
done:
    cJSON_Delete(state);
    free(body);
    md_viewer_screenshot_clear(&shot);
    host_stop_writer(&ctx, p.host);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
    host_screenshot_service_destroy(service);
    host_capture_owner_destroy(owner);
}
#endif

static void send_file_frame(Pair p, HostCtx *ctx, MdFeatureFrame f) {
    uint8_t encoded[MD_FEATURE_PAYLOAD_MAX];
    size_t n = md_feature_encode(&f, encoded, sizeof(encoded));
    MD_CHECK(n && !md_stream_send(p.peer, MD_PKT_FEATURE, 0, encoded, (uint32_t)n));
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    MD_CHECK(!md_stream_recv(p.host, &hdr, &payload, 1000));
    handle_client_packet(ctx, &hdr, payload);
    free(payload);
}

#include "mcp_stdio.h"
#include <ctype.h>

/* Windows spellings that name somewhere else: drive-absolute and
 * drive-relative paths, UNC, the Win32 device and extended-length
 * namespaces, alternate data streams, DOS device names, and the trailing
 * dots and spaces Win32 strips. JSON-escaped; refused on every platform
 * before any filesystem access. */
static const char *const windows_escapes[] = {
    "C:\\\\Windows\\\\escape", "C:/Windows/escape", "C:escape", "\\\\escape",
    "\\\\\\\\server\\\\share\\\\escape", "//server/share/escape",
    "\\\\\\\\?\\\\C:\\\\escape", "//?/C:/escape", "\\\\\\\\.\\\\pipe\\\\escape",
    "fixture::$DATA", "ok:stream", "NUL", "com1", "aux.txt", "CONOUT$", "lpt9.log",
    "ok.", "ok ",
};

/* The MCP stdio transport's descriptors: CRT pipes, binary on Windows. */
static void files_stdio_pipe(int pair[2]) {
#ifdef _WIN32
    MD_CHECK(!_pipe(pair, 65536, _O_BINARY | _O_NOINHERIT));
#else
    MD_CHECK(!pipe(pair));
#endif
}

/* No entry at all at path, not even a dangling link. */
static bool path_absent(const char *path) {
#ifdef _WIN32
    return GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    struct stat st;
    return lstat(path, &st) && errno == ENOENT;
#endif
}

/* An entry's identity and size without following links: the inode, or on
 * Windows the NTFS file index (st_ino is always 0 there). */
static void entry_identity(const char *path, unsigned long long *id, long long *size) {
    *id = 0;
    *size = -1;
#ifdef _WIN32
    HANDLE h = CreateFileA(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    BY_HANDLE_FILE_INFORMATION info;
    bool ok = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &info);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    MD_CHECK(ok);
    if (!ok) return;
    *id = ((unsigned long long)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    *size = (long long)(((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow);
#else
    struct stat st;
    MD_CHECK(!lstat(path, &st));
    *id = (unsigned long long)st.st_ino;
    *size = (long long)st.st_size;
#endif
}

static MdFeatureFrame get_file_frame(Pair p, uint8_t **payload, unsigned *lanes) {
    for (;;) {
        MdPacketHeader h;
        if (md_stream_recv(p.peer, &h, payload, 1500)) {
            MD_CHECK(!"no feature frame");
            return (MdFeatureFrame){0};
        }
        if (h.type == MD_PKT_FEATURE) {
            MdFeatureFrame f;
            MD_CHECK(md_feature_decode(&f, *payload, h.payload_len));
            return f;
        }
        if (h.type == MD_PKT_VIDEO_FRAME) *lanes |= 1;
        if (h.type == MD_PKT_CLIPBOARD) *lanes |= 2;
        free(*payload);
        *payload = NULL;
    }
}

static void file_wait(HostCtx *ctx, HostFileDirection d) {
    HostOperationOwner owner = host_file_owner(ctx);
    HostFileResult r = host_files_test_wait(host_services_files(ctx->services), &owner, d,
                                            ctx->file_ops[0].handle);
    MD_CHECK(r.code == MD_MCP_OK);
    host_file_result_clear(&r);
}

static void *files_stdio_thread(void *stdio_ctx) {
    MD_CHECK(md_mcp_stdio_run(stdio_ctx) == 0);
    return NULL;
}

static cJSON *files_stdio_call(FILE *in, FILE *out, const char *tool, const char *args) {
    MD_CHECK(fprintf(in, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":"
                     "{\"name\":\"metadesk_files_%s\",\"arguments\":%s}}\n", tool, args) > 0);
    MD_CHECK(fflush(in) == 0);
    char line[4096];
    MD_CHECK(fgets(line, sizeof(line), out));
    cJSON *response = cJSON_Parse(line);
    cJSON *result = cJSON_GetObjectItem(response, "result");
    cJSON *text = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(result,"content"),0),"text");
    if (!cJSON_IsString(text)) {
        fprintf(stderr, "files stdio unexpected reply: %s", line);
        abort();
    }
    cJSON *meta = cJSON_Parse(text->valuestring);
    MD_CHECK(meta);
    cJSON_Delete(response);
    return meta;
}


/* Sorted name/size listing of one root: a refused transfer must leave it
 * unchanged, including no leftover staging entry. */
static char *root_listing(const char *path) {
    DIR *dir = opendir(path);
    MD_CHECK(dir);
    if (!dir) return strdup("");
    char *names[64];
    size_t n = 0;
    struct dirent *e;
    while ((e = readdir(dir)) && n < 64) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[MD_POLICY_PATH_MAX + 300];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        unsigned long long id;
        long long size;
        entry_identity(full, &id, &size);
        char line[400];
        snprintf(line, sizeof(line), "%s:%llu:%lld\n", e->d_name, id, size);
        names[n++] = strdup(line);
    }
    closedir(dir);
    for (size_t i = 1; i < n; ++i)
        for (size_t j = i; j && strcmp(names[j-1], names[j]) > 0; --j) {
            char *t = names[j]; names[j] = names[j-1]; names[j-1] = t;
        }
    size_t len = 1;
    for (size_t i = 0; i < n; ++i) len += strlen(names[i]);
    char *out = calloc(1, len);
    for (size_t i = 0; i < n; ++i) { strcat(out, names[i]); free(names[i]); }
    return out;
}

static bool roots_unchanged(const MdCapabilityPolicy *policy, const char *read_before,
                            const char *write_before, const char *label) {
    char *r = root_listing(policy->read_roots[0].path), *w = root_listing(policy->write_roots[0].path);
    bool same = !strcmp(r, read_before) && !strcmp(w, write_before);
    if (!same) fprintf(stderr, "  roots changed after %s:\n%s--\n%s", label, r, w);
    free(r);
    free(w);
    return same;
}

static void expect_mcp_code(FILE *in, FILE *out, const char *tool, const char *args, const char *code) {
    cJSON *meta = files_stdio_call(in, out, tool, args);
    cJSON *got = cJSON_GetObjectItem(meta, "code");
    bool ok = cJSON_IsString(got) && !strcmp(got->valuestring, code);
    if (!ok) fprintf(stderr, "  %s %.120s: expected %s, got %s\n", tool, args, code,
                     cJSON_IsString(got) ? got->valuestring : "(none)");
    MD_CHECK(ok);
    cJSON_Delete(meta);
}

/* Malformed MCP arguments never reach the filesystem, and malformed chunk
 * sequences never publish. */
static void files_stdio_malformed(FILE *in, FILE *out, HostServices *s) {
    const MdCapabilityPolicy *policy = s->policy;
    char *read_before = root_listing(policy->read_roots[0].path);
    char *write_before = root_listing(policy->write_roots[0].path);
    static const char *const bad_open[] = {
        "{\"root\":\"drop\",\"path\":\"../escape\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":\"/tmp/escape\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":\"a\\\\..\\\\b\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":\"C:x\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":\"ok\\u0000.txt\",\"size\":1}",   /* would truncate to "ok" */
        "{\"root\":\"drop\\u0000x\",\"path\":\"ok\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":\"\",\"size\":1}",
        "{\"root\":\"\",\"path\":\"ok\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":-1}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":1.5}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":16777217}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":1e300}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":\"1\"}",
        "{\"root\":\"drop\",\"path\":\"ok\"}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":1,\"mode\":\"replace\"}",
        "{\"root\":1,\"path\":\"ok\",\"size\":1}",
        "{\"root\":\"drop\",\"path\":[\"ok\"],\"size\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_open) / sizeof(*bad_open); ++i)
        expect_mcp_code(in, out, "open_write", bad_open[i], "invalid_args");
    expect_mcp_code(in, out, "open_read", "{\"root\":\"export\",\"path\":\"sub/../fixture\"}", "invalid_args");
    expect_mcp_code(in, out, "open_read", "{\"root\":\"export\",\"path\":\"fixture\\u0000x\"}", "invalid_args");
    expect_mcp_code(in, out, "stat", "{\"root\":\"export\",\"path\":\"..\"}", "invalid_args");
    expect_mcp_code(in, out, "open_read", "{\"root\":\"drop\",\"path\":\"fixture\"}", "not_found");
    for (size_t i = 0; i < sizeof(windows_escapes) / sizeof(*windows_escapes); ++i) {
        char escape[160];
        snprintf(escape, sizeof(escape), "{\"root\":\"drop\",\"path\":\"%s\",\"size\":1}", windows_escapes[i]);
        expect_mcp_code(in, out, "open_write", escape, "invalid_args");
        snprintf(escape, sizeof(escape), "{\"root\":\"export\",\"path\":\"%s\"}", windows_escapes[i]);
        expect_mcp_code(in, out, "open_read", escape, "invalid_args");
        expect_mcp_code(in, out, "stat", escape, "invalid_args");
    }
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "malformed open"));

    /* A live upload handle, so chunk failures are about the chunk. */
    cJSON *meta = files_stdio_call(in, out, "open_write", "{\"root\":\"drop\",\"path\":\"mcp-bad\",\"size\":3}");
    char upload[33];
    snprintf(upload, sizeof(upload), "%s", cJSON_GetObjectItem(meta, "handle")->valuestring);
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_WRITE, upload);
    static const struct { const char *offset, *data, *code; } chunks[] = {
        {"0", "\"QQ\"", "invalid_args"},             /* missing padding */
        {"0", "\"QR==\"", "invalid_args"},           /* nonzero pad bits */
        {"0", "\"QUJD\\n\"", "invalid_args"},        /* embedded newline */
        {"0", "\"QU=D\"", "invalid_args"},           /* interior padding */
        {"0", "\"====\"", "invalid_args"},
        {"0", "\"-_8=\"", "invalid_args"},           /* URL-safe alphabet */
        {"0", "\"QUJD\\u0000\"", "invalid_args"},    /* escaped NUL */
        {"0", "\"\"", "invalid_args"},               /* zero-length chunk */
        {"0", "3", "invalid_args"},
        {"1.5", "\"QUJD\"", "invalid_args"},
        {"-1", "\"QUJD\"", "invalid_args"},
        {"\"0\"", "\"QUJD\"", "invalid_args"},
        {"16777217", "\"QUJD\"", "invalid_args"},
        {"1", "\"QUJD\"", "offset_conflict"},        /* gap */
        {"0", "\"QUJDRA==\"", "offset_conflict"},    /* 4 bytes into a 3-byte upload */
        {"16777216", "\"QQ==\"", "offset_conflict"},
    };
    char args[512];
    for (size_t i = 0; i < sizeof(chunks) / sizeof(*chunks); ++i) {
        snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":%s,\"data\":%s}",
                 upload, chunks[i].offset, chunks[i].data);
        expect_mcp_code(in, out, "write", args, chunks[i].code);
    }
    /* An over-limit chunk is refused before decoding. */
    size_t big_len = 4 * ((MD_MCP_FILE_CHUNK_MAX + 3 + 2) / 3);
    char *big = malloc(big_len + 128);
    MD_CHECK(big);
    int prefix = snprintf(big, 128, "{\"handle\":\"%s\",\"offset\":0,\"data\":\"", upload);
    memset(big + prefix, 'A', big_len);
    strcpy(big + prefix + big_len, "\"}");
    expect_mcp_code(in, out, "write", big, "too_large");
    free(big);
    /* Malformed handles never alias a live one. */
    char upper[33];
    for (size_t i = 0; i < 33; ++i) upper[i] = (char)toupper((unsigned char)upload[i]);
    snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":0,\"data\":\"QUJD\"}", upper);
    if (strcmp(upper, upload)) expect_mcp_code(in, out, "write", args, "invalid_args");
    snprintf(args, sizeof(args), "{\"handle\":\"%.31s\",\"offset\":0,\"data\":\"QUJD\"}", upload);
    expect_mcp_code(in, out, "write", args, "invalid_args");
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", upload);
    expect_mcp_code(in, out, "read_status", args, "not_found");
    snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":0,\"max_bytes\":0}", upload);
    expect_mcp_code(in, out, "read", args, "invalid_args");
    snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":0,\"max_bytes\":262145}", upload);
    expect_mcp_code(in, out, "read", args, "invalid_args");
    /* Size mismatch at commit: two of three bytes staged. */
    snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":0,\"data\":\"QUI=\"}", upload);
    meta = files_stdio_call(in, out, "write", args);
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_WRITE, upload);
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", upload);
    expect_mcp_code(in, out, "commit_write", args, "offset_conflict");
    meta = files_stdio_call(in, out, "cancel_write", args);
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_WRITE, upload);
    meta = files_stdio_call(in, out, "write_status", args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta, "state")->valuestring, "closed") &&
             !cJSON_GetObjectItem(meta, "published"));
    cJSON_Delete(meta);
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "malformed chunks"));

    /* Publication onto an existing name over MCP: refused at open. */
    meta = files_stdio_call(in, out, "open_write", "{\"root\":\"drop\",\"path\":\"occupied\",\"size\":1}");
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", cJSON_GetObjectItem(meta, "handle")->valuestring);
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_WRITE,
                         cJSON_GetObjectItem(meta, "handle")->valuestring);
    cJSON_Delete(meta);
    expect_mcp_code(in, out, "write_status", args, "name_exists");
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "existing name"));
    free(read_before);
    free(write_before);
}

/* Operations listed for one feature in the trusted local status snapshot. */
static cJSON *status_ops(MdHostAccess *access, const char *feature) {
    cJSON *snapshot = cJSON_CreateObject(), *row, *ops = NULL;
    access->feature_snapshot(access->feature_data, snapshot);
    cJSON_ArrayForEach(row, cJSON_GetObjectItem(snapshot, "feature_status"))
        if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(row, "feature")), feature))
            ops = cJSON_DetachItemFromObject(row, "operations");
    cJSON_Delete(snapshot);
    MD_CHECK(cJSON_IsArray(ops));
    return ops ? ops : cJSON_CreateArray();
}

static int status_op_count(MdHostAccess *access, const char *feature) {
    cJSON *ops = status_ops(access, feature);
    int n = cJSON_GetArraySize(ops);
    cJSON_Delete(ops);
    return n;
}

/* The single listed operation: stdio caller identity, never the handle. */
static uint64_t status_single_op(MdHostAccess *access, const char *feature, const char *direction,
                                 const char *handle) {
    cJSON *ops = status_ops(access, feature);
    const cJSON *op = cJSON_GetArrayItem(ops, 0);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(op, "operation_id"));
    const char *connection = cJSON_GetStringValue(cJSON_GetObjectItem(op, "owner_connection"));
    MD_CHECK(cJSON_GetArraySize(ops) == 1 && id && connection && strcmp(connection, "0") &&
             !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(op, "owner_class")), "local") &&
             !cJSON_GetObjectItem(op, "owner_pubkey") &&
             !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(op, "transport")), "stdio") &&
             !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(op, "direction")), direction));
    char *json = cJSON_PrintUnformatted(ops);
    MD_CHECK(json && !strstr(json, handle));
    free(json);
    uint64_t value = id ? strtoull(id, NULL, 10) : 0;
    cJSON_Delete(ops);
    MD_CHECK(value && value <= INT64_MAX);
    return value;
}

static void files_stdio_open(FILE *in, FILE *out, HostServices *s, const char *tool, const char *args,
                             HostFileDirection d, char handle[33]) {
    cJSON *meta = files_stdio_call(in, out, tool, args);
    cJSON *h = cJSON_GetObjectItem(meta, "handle");
    MD_CHECK(cJSON_IsString(h));
    snprintf(handle, 33, "%s", cJSON_IsString(h) ? h->valuestring : "");
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s), NULL, d, handle);
}

/* `access stop FEATURE ID` revokes exactly that MCP handle; the whole-feature
 * Stop revokes every one. Each leaves the registry once retired. */
static void files_stdio_stop(FILE *in, FILE *out, HostServices *s, MdHostAccess *access) {
    char a[33], b[33], c[33], args[64];
    files_stdio_open(in, out, s, "open_read", "{\"root\":\"export\",\"path\":\"fixture\"}", HOST_FILE_READ, a);
    uint64_t read_id = status_single_op(access, "files-read", "outbound", a);
    files_stdio_open(in, out, s, "open_write", "{\"root\":\"drop\",\"path\":\"status-b\",\"size\":1}",
                     HOST_FILE_WRITE, b);
    uint64_t write_id = status_single_op(access, "files-write", "inbound", b);
    files_stdio_open(in, out, s, "open_write", "{\"root\":\"drop\",\"path\":\"status-c\",\"size\":1}",
                     HOST_FILE_WRITE, c);
    MD_CHECK(status_op_count(access, "files-write") == 2 && read_id != write_id);
    MD_CHECK(!strcmp(access->feature_stop(access->feature_data, MD_FEATURE_FILES_READ, write_id), "not_found"));
    MD_CHECK(!strcmp(access->feature_stop(access->feature_data, MD_FEATURE_FILES_WRITE, read_id), "not_found"));
    MD_CHECK(!access->feature_stop(access->feature_data, MD_FEATURE_FILES_READ, read_id));
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_READ, a);
    MD_CHECK(status_op_count(access, "files-read") == 0 && status_op_count(access, "files-write") == 2);
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", a);
    expect_mcp_code(in, out, "read_status", args, "not_found");
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", b);
    cJSON *meta = files_stdio_call(in, out, "write_status", args);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(meta, "state")), "open"));
    cJSON_Delete(meta);
    MD_CHECK(!strcmp(access->feature_stop(access->feature_data, MD_FEATURE_FILES_READ, read_id), "not_found"));
    MD_CHECK(!access->feature_stop(access->feature_data, MD_FEATURE_FILES_WRITE, 0));
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_WRITE, b);
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_WRITE, c);
    MD_CHECK(status_op_count(access, "files-write") == 0);
    expect_mcp_code(in, out, "write_status", args, "not_found");
    char path[MD_POLICY_PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s/status-b", s->policy->write_roots[0].path);
    MD_CHECK(path_absent(path));
    snprintf(path, sizeof(path), "%s/status-c", s->policy->write_roots[0].path);
    MD_CHECK(path_absent(path));
}

/* Repeat a files call while it is pending, behind the service barrier for its
 * handle, exactly as an agent polls. Returns the settled reply. */
static cJSON *files_settled(FILE *in, FILE *out, HostServices *s, const char *tool, const char *args,
                            HostFileDirection d, const char *handle) {
    for (int i = 0; i < 8; ++i) {
        cJSON *meta = files_stdio_call(in, out, tool, args);
        cJSON *state = cJSON_GetObjectItem(meta, "state");
        if (!cJSON_IsString(state) || strcmp(state->valuestring, "pending")) return meta;
        cJSON_Delete(meta);
        host_files_test_wait(host_services_files(s), NULL, d, handle);
    }
    MD_CHECK(!"files call never settled");
    return cJSON_CreateObject();
}

static void sha256_hex(const uint8_t *data, size_t length, char out[65]) {
    uint8_t digest[32];
    unsigned n = 0;
    MD_CHECK(EVP_Digest(data, length, digest, &n, EVP_sha256(), NULL) == 1 && n == 32);
    for (size_t i = 0; i < 32; ++i) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

static const char *meta_string(const cJSON *meta, const char *key) {
    const cJSON *v = cJSON_GetObjectItem(meta, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

/* The agent workflow documented in docs/AGENT_API.md: list roots in both
 * directions, stat, open_read, chunked read to eof with the receipt checked
 * against the bytes, finish_read; then open_write, chunked write, commit
 * with its receipt, and the published file. */
static void files_agent_workflow(FILE *in, FILE *out, HostServices *s) {
    static const uint8_t fixture[] = {0, 1, 255};
    char fixture_sha[65], args[160], handle[33];
    sha256_hex(fixture, sizeof(fixture), fixture_sha);
    cJSON *meta = files_stdio_call(in, out, "list_roots", "{\"direction\":\"write\"}");
    MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(meta, "roots")) == 1 &&
             !strcmp(cJSON_GetArrayItem(cJSON_GetObjectItem(meta, "roots"), 0)->valuestring, "drop"));
    cJSON_Delete(meta);

    meta = files_stdio_call(in, out, "stat", "{\"root\":\"export\",\"path\":\"fixture\"}");
    snprintf(handle, sizeof(handle), "%s", meta_string(meta, "handle"));
    cJSON_Delete(meta);
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle);
    meta = files_settled(in, out, s, "read_status", args, HOST_FILE_READ, handle);
    MD_CHECK(!strcmp(meta_string(meta, "state"), "complete") &&
             cJSON_GetObjectItem(meta, "size")->valuedouble == sizeof(fixture));
    cJSON_Delete(meta);

    meta = files_stdio_call(in, out, "open_read", "{\"root\":\"export\",\"path\":\"fixture\"}");
    snprintf(handle, sizeof(handle), "%s", meta_string(meta, "handle"));
    MD_CHECK(strlen(handle) == 32 && !strcmp(meta_string(meta, "state"), "pending"));
    cJSON_Delete(meta);
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle);
    meta = files_settled(in, out, s, "read_status", args, HOST_FILE_READ, handle);
    MD_CHECK(!strcmp(meta_string(meta, "state"), "open") &&
             cJSON_GetObjectItem(meta, "size")->valuedouble == sizeof(fixture));
    cJSON_Delete(meta);
    uint8_t got[8];
    size_t have = 0;
    uint64_t offset = 0;
    bool eof = false;
    char receipt[65] = "";
    for (int chunk = 0; !eof && chunk < 4; ++chunk) { /* two bytes at a time */
        snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":%llu,\"max_bytes\":2}",
                 handle, (unsigned long long)offset);
        meta = files_settled(in, out, s, "read", args, HOST_FILE_READ, handle);
        uint8_t decoded[8];
        const char *data = meta_string(meta, "data");
        int n = EVP_DecodeBlock(decoded, (const uint8_t *)data, (int)strlen(data));
        n -= (int)(strlen(data) >= 2 && data[strlen(data) - 1] == '=') +
             (int)(strlen(data) >= 2 && data[strlen(data) - 2] == '=');
        MD_CHECK(n > 0 && have + (size_t)n <= sizeof(got) && !strcmp(meta_string(meta, "state"), "open") &&
                 cJSON_GetObjectItem(meta, "offset")->valuedouble == (double)offset);
        if (n > 0 && have + (size_t)n <= sizeof(got)) memcpy(got + have, decoded, (size_t)n);
        have += n > 0 ? (size_t)n : 0;
        offset = (uint64_t)cJSON_GetObjectItem(meta, "next_offset")->valuedouble;
        eof = cJSON_IsTrue(cJSON_GetObjectItem(meta, "eof"));
        if (eof) snprintf(receipt, sizeof(receipt), "%s", meta_string(meta, "sha256"));
        cJSON_Delete(meta);
    }
    MD_CHECK(eof && have == sizeof(fixture) && !memcmp(got, fixture, sizeof(fixture)) &&
             offset == sizeof(fixture) && !strcmp(receipt, fixture_sha));
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle);
    meta = files_settled(in, out, s, "finish_read", args, HOST_FILE_READ, handle);
    MD_CHECK(strcmp(meta_string(meta, "state"), "failed"));
    cJSON_Delete(meta);

    meta = files_stdio_call(in, out, "open_write",
                            "{\"root\":\"drop\",\"path\":\"agent-upload.bin\",\"size\":3}");
    snprintf(handle, sizeof(handle), "%s", meta_string(meta, "handle"));
    MD_CHECK(strlen(handle) == 32);
    cJSON_Delete(meta);
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle);
    meta = files_settled(in, out, s, "write_status", args, HOST_FILE_WRITE, handle);
    MD_CHECK(!strcmp(meta_string(meta, "state"), "open"));
    cJSON_Delete(meta);
    static const char *const chunks[] = {"AAE=", "/w=="}; /* {0,1} then {255} */
    for (size_t i = 0; i < 2; ++i) {
        snprintf(args, sizeof(args), "{\"handle\":\"%s\",\"offset\":%zu,\"data\":\"%s\"}",
                 handle, i * 2, chunks[i]);
        meta = files_settled(in, out, s, "write", args, HOST_FILE_WRITE, handle);
        MD_CHECK(cJSON_GetObjectItem(meta, "next_offset")->valuedouble == (i ? 3 : 2));
        cJSON_Delete(meta);
    }
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle);
    meta = files_settled(in, out, s, "commit_write", args, HOST_FILE_WRITE, handle);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(meta, "published")) &&
             !strcmp(meta_string(meta, "sha256"), fixture_sha));
    cJSON_Delete(meta);
    char published[MD_POLICY_PATH_MAX + 32];
    snprintf(published, sizeof(published), "%s/agent-upload.bin", s->policy->write_roots[0].path);
    MD_CHECK(fx_same(published, fixture, sizeof(fixture)) && !unlink(published));
}

static void test_files_stdio(HostServices *s) {
    uint32_t bits = s->policy->enabled;
    const MdMcpHostProviders providers = {.ready = host_mcp_ready, .revoke = host_mcp_revoke,
                                          .operation = host_services_mcp_operation};
    MdMcpContextConfig config = {.enabled = bits, .stdio = bits, .providers = &providers,
                                  .provider_context = s};
    MdMcpServer *mcp = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &config});
    MD_CHECK(mcp && !host_files_register_tools(mcp, s));
    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    host_services_bind_status(s, &access);
    host_services_set_mcp(s, md_mcp_server_context(mcp));
    int requests[2], replies[2];
    files_stdio_pipe(requests);
    files_stdio_pipe(replies);
    MdMcpStdio *transport = md_mcp_stdio_create(mcp, requests[0], replies[1]);
    MD_CHECK(transport);
    pthread_t thread;
    MD_CHECK(!pthread_create(&thread, NULL, files_stdio_thread, transport));
    FILE *in = fdopen(requests[1], "wb"), *out = fdopen(replies[0], "rb");
    MD_CHECK(in && out);
    fputs("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
          "\"params\":{\"protocolVersion\":\"" MD_TEST_MCP_PROTOCOL "\","
          "\"clientInfo\":{\"name\":\"files-test\",\"version\":\"1\"}}}\n"
          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n", in);
    MD_CHECK(!fflush(in));
    char init_reply[4096];
    MD_CHECK(fgets(init_reply, sizeof(init_reply), out) && strstr(init_reply,"protocolVersion"));
    cJSON *meta = files_stdio_call(in, out, "list_roots", "{\"direction\":\"read\"}");
    MD_CHECK(!strcmp(cJSON_GetArrayItem(cJSON_GetObjectItem(meta, "roots"),0)->valuestring,"export"));
    cJSON_Delete(meta);
    meta = files_stdio_call(in, out, "write", "{\"handle\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                            "\"offset\":0,\"data\":\"AB==\"}");
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"code")->valuestring,"invalid_args"));
    cJSON_Delete(meta);
    meta = files_stdio_call(in, out, "stat", "{\"root\":\"export\",\"path\":\"fixture\"}");
    cJSON *handle = cJSON_GetObjectItem(meta, "handle");
    MD_CHECK(cJSON_IsString(handle));
    /* The stdio transport assigns its own connection ID. Use a service
     * barrier keyed by handle; it does not need to collect the result. */
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_READ, handle->valuestring);
    char args[128];
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle->valuestring);
    cJSON_Delete(meta);
    meta = files_stdio_call(in, out, "read_status", args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"state")->valuestring,"complete"));
    MD_CHECK(cJSON_GetObjectItem(meta,"size")->valuedouble == 3);
    cJSON_Delete(meta);
    meta = files_stdio_call(in, out, "write_status", args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"code")->valuestring,"not_found"));
    cJSON_Delete(meta);
    meta = files_stdio_call(in, out, "open_read","{\"root\":\"export\",\"path\":\"fixture\"}");
    char download[33];
    snprintf(download,sizeof(download),"%s",cJSON_GetObjectItem(meta,"handle")->valuestring);
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s),NULL,HOST_FILE_READ,download);
    status_single_op(&access, "files-read", "outbound", download);
    char chunk_args[160];
    snprintf(chunk_args,sizeof(chunk_args),"{\"handle\":\"%s\",\"offset\":0,\"max_bytes\":3}",download);
    meta = files_stdio_call(in,out,"read",chunk_args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"state")->valuestring,"pending"));
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s),NULL,HOST_FILE_READ,download);
    for (int replay = 0; replay < 2; ++replay) {
        meta = files_stdio_call(in,out,"read",chunk_args);
        MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(meta,"eof")) &&
                 !strcmp(cJSON_GetObjectItem(meta,"data")->valuestring,"AAH/") &&
                 cJSON_IsString(cJSON_GetObjectItem(meta,"sha256")));
        cJSON_Delete(meta);
    }
    /* Finishing the export retires its status entry. */
    snprintf(chunk_args,sizeof(chunk_args),"{\"handle\":\"%s\"}",download);
    cJSON_Delete(files_stdio_call(in,out,"finish_read",chunk_args));
    host_files_test_wait(host_services_files(s),NULL,HOST_FILE_READ,download);
    MD_CHECK(status_op_count(&access, "files-read") == 0);
    char upload[33];
    meta = files_stdio_call(in,out,"open_write","{\"root\":\"drop\",\"path\":\"mcp-upload\",\"size\":3}");
    snprintf(upload,sizeof(upload),"%s",cJSON_GetObjectItem(meta,"handle")->valuestring);
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s),NULL,HOST_FILE_WRITE,upload);
    status_single_op(&access, "files-write", "inbound", upload);
    snprintf(chunk_args,sizeof(chunk_args),"{\"handle\":\"%s\",\"offset\":0,\"data\":\"AAH/\"}",upload);
    meta = files_stdio_call(in,out,"write",chunk_args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"state")->valuestring,"pending"));
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s),NULL,HOST_FILE_WRITE,upload);
    meta = files_stdio_call(in,out,"write",chunk_args);
    MD_CHECK(cJSON_GetObjectItem(meta,"next_offset")->valuedouble == 3);
    cJSON_Delete(meta);
    snprintf(chunk_args,sizeof(chunk_args),"{\"handle\":\"%s\"}",upload);
    meta = files_stdio_call(in,out,"commit_write",chunk_args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"state")->valuestring,"pending"));
    cJSON_Delete(meta);
    host_files_test_wait(host_services_files(s),NULL,HOST_FILE_WRITE,upload);
    meta = files_stdio_call(in,out,"commit_write",chunk_args);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(meta,"published")) &&
             cJSON_IsString(cJSON_GetObjectItem(meta,"sha256")));
    cJSON_Delete(meta);
    MD_CHECK(status_op_count(&access, "files-write") == 0);
    char published[MD_POLICY_PATH_MAX + 32];
    snprintf(published,sizeof(published),"%s/mcp-upload",s->policy->write_roots[0].path);
    const uint8_t expected[] = {0,1,255};
    MD_CHECK(fx_same(published, expected, sizeof(expected)) && !unlink(published));
    files_agent_workflow(in, out, s);
    MD_CHECK(status_op_count(&access, "files-read") == 0 && status_op_count(&access, "files-write") == 0);
    files_stdio_malformed(in, out, s);
    /* Cancelled and failed handles above are all retired. */
    MD_CHECK(status_op_count(&access, "files-read") == 0 && status_op_count(&access, "files-write") == 0);
    files_stdio_stop(in, out, s, &access);
    md_mcp_context_invalidate(md_mcp_server_context(mcp), MD_FEATURE_FILES_READ);
    meta = files_stdio_call(in, out, "read_status", args);
    MD_CHECK(!strcmp(cJSON_GetObjectItem(meta,"code")->valuestring,"not_found"));
    cJSON_Delete(meta);
    /* Closing the stdio connection revokes its open handles. */
    char open_at_close[33];
    files_stdio_open(in, out, s, "open_read", "{\"root\":\"export\",\"path\":\"fixture\"}", HOST_FILE_READ,
                     open_at_close);
    status_single_op(&access, "files-read", "outbound", open_at_close);
    fclose(in);
    pthread_join(thread, NULL);
    host_files_test_wait(host_services_files(s), NULL, HOST_FILE_READ, open_at_close);
    MD_CHECK(status_op_count(&access, "files-read") == 0);
    md_mcp_stdio_destroy(transport);
    fclose(out);
    close(requests[0]); close(replies[1]);
    host_services_set_mcp(s, NULL);
    md_mcp_server_destroy(mcp);
    s->access = NULL;
    md_host_access_destroy(&access);
}


static void expect_file_error(Pair p, uint64_t id, const char *error) {
    unsigned lanes = 0;
    uint8_t *payload = NULL;
    MdFeatureFrame f = get_file_frame(p, &payload, &lanes);
    cJSON *state = md_feature_parse_json(&f);
    cJSON *got = cJSON_GetObjectItem(state, "error");
    bool ok = f.kind == MD_FEATURE_STATE && f.operation_id == id && cJSON_IsString(got) &&
        !strcmp(got->valuestring, error) && !cJSON_IsTrue(cJSON_GetObjectItem(state, "published"));
    if (!ok) fprintf(stderr, "  stream op %llu: expected %s, got kind %d op %llu %.*s\n",
                     (unsigned long long)id, error, (int)f.kind, (unsigned long long)f.operation_id,
                     (int)f.body_len, (const char *)f.body);
    MD_CHECK(ok);
    cJSON_Delete(state);
    free(payload);
}

static void stream_retired(HostCtx *ctx, const char *handle) {
    HostOperationOwner owner = host_file_owner(ctx);
    HostFileResult r = host_files_test_wait(host_services_files(ctx->services), &owner,
                                            HOST_FILE_WRITE, handle);
    MD_CHECK(r.state != HOST_FILE_OPEN && r.state != HOST_FILE_PENDING && !r.published);
    host_file_result_clear(&r);
}

/* Start a 3-byte upload; optionally run it to the credited state. */
static void stream_open_write(Pair p, HostCtx *ctx, uint64_t id, bool credited, char handle[33]) {
    static const char args[] = "{\"root\":\"drop\",\"path\":\"stream-bad\",\"size\":3}";
    MdFeatureFrame start = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_START, .operation_id = id,
        .body = (const uint8_t *)args, .body_len = sizeof(args) - 1};
    send_file_frame(p, ctx, start);
    handle[0] = 0;
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->file_ops[i].id == id) memcpy(handle, ctx->file_ops[i].handle, 33);
    MD_CHECK(handle[0]);
    HostOperationOwner owner = host_file_owner(ctx);
    HostFileResult r = host_files_test_wait(host_services_files(ctx->services), &owner, HOST_FILE_WRITE, handle);
    MD_CHECK(r.state == HOST_FILE_OPEN);
    if (!credited) return;
    host_file_pump(ctx); host_file_pump(ctx);
    unsigned lanes = 0;
    uint8_t *payload = NULL;
    MdFeatureFrame f = get_file_frame(p, &payload, &lanes);
    MD_CHECK(f.kind == MD_FEATURE_STATE && f.operation_id == id);
    free(payload);
    f = get_file_frame(p, &payload, &lanes);
    MD_CHECK(f.kind == MD_FEATURE_CREDIT && f.operation_id == id && f.value == 3 && f.position == 0);
    free(payload);
}

/* Malformed viewer uploads over the bound stream: argument errors refuse
 * before any filesystem access; flow violations (data before credit, gaps,
 * overruns, short, empty and duplicate chunks) terminate the operation and
 * discard its staging. The destination never appears. */
static void test_file_stream_malformed(Pair p, HostCtx *ctx, const MdCapabilityPolicy *policy) {
    char *read_before = root_listing(policy->read_roots[0].path);
    char *write_before = root_listing(policy->write_roots[0].path);
    uint64_t id = 100;
    static const char *const bad_start[] = {
        "{\"root\":\"drop\",\"path\":\"../escape\",\"size\":3}",
        "{\"root\":\"drop\",\"path\":\"/tmp/escape\",\"size\":3}",
        "{\"root\":\"drop\",\"path\":\"a\\\\b\",\"size\":3}",
        "{\"root\":\"drop\",\"path\":\"CON\",\"size\":3}",
        "{\"root\":\"drop\",\"path\":\".metadesk-stage-00112233445566778899aabbccddeeff\",\"size\":3}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":-1}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":1.5}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":67108865}",
        "{\"root\":\"drop\",\"path\":\"ok\"}",
        "{\"root\":\"drop\",\"path\":\"ok\",\"size\":3,\"replace\":true}",
        "{\"root\":7,\"path\":\"ok\",\"size\":3}",
    };
    for (size_t i = 0; i < sizeof(bad_start) / sizeof(*bad_start); ++i) {
        MdFeatureFrame start = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_START,
            .operation_id = ++id, .body = (const uint8_t *)bad_start[i], .body_len = strlen(bad_start[i])};
        send_file_frame(p, ctx, start);
        expect_file_error(p, id, "invalid_args");
    }
    static const char *const bad_read[] = {
        "{\"root\":\"export\",\"path\":\"../export/fixture\"}",
        "{\"root\":\"export\",\"path\":\"/etc/passwd\"}",
        "{\"root\":\"export\",\"path\":\"fixture\",\"size\":3}",   /* reads take no size */
        "{\"root\":\"export\"}",
    };
    for (size_t i = 0; i < sizeof(bad_read) / sizeof(*bad_read); ++i) {
        MdFeatureFrame start = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_START,
            .operation_id = ++id, .body = (const uint8_t *)bad_read[i], .body_len = strlen(bad_read[i])};
        send_file_frame(p, ctx, start);
        expect_file_error(p, id, "invalid_args");
    }
    for (size_t i = 0; i < sizeof(windows_escapes) / sizeof(*windows_escapes); ++i) {
        char escape[160];
        snprintf(escape, sizeof(escape), "{\"root\":\"drop\",\"path\":\"%s\",\"size\":3}", windows_escapes[i]);
        MdFeatureFrame start = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_START,
            .operation_id = ++id, .body = (const uint8_t *)escape, .body_len = strlen(escape)};
        send_file_frame(p, ctx, start);
        expect_file_error(p, id, "invalid_args");
        snprintf(escape, sizeof(escape), "{\"root\":\"export\",\"path\":\"%s\"}", windows_escapes[i]);
        start.feature = MD_WIRE_FILES_READ;
        start.operation_id = ++id;
        start.body_len = strlen(escape);
        send_file_frame(p, ctx, start);
        expect_file_error(p, id, "invalid_args");
    }
    /* Roots never cross direction: the drop root is not readable. */
    static const char cross[] = "{\"root\":\"drop\",\"path\":\"occupied\"}";
    MdFeatureFrame read_drop = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_START, .operation_id = ++id,
        .body = (const uint8_t *)cross, .body_len = sizeof(cross) - 1};
    send_file_frame(p, ctx, read_drop);
    expect_file_error(p, id, "not_found");
    static const char occupied[] = "{\"root\":\"drop\",\"path\":\"occupied\",\"size\":1}";
    MdFeatureFrame start = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_START, .operation_id = ++id,
        .body = (const uint8_t *)occupied, .body_len = sizeof(occupied) - 1};
    send_file_frame(p, ctx, start);
    char handle[33] = "";
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->file_ops[i].id == id) memcpy(handle, ctx->file_ops[i].handle, 33);
    stream_retired(ctx, handle);
    host_file_pump(ctx);
    expect_file_error(p, id, "name_exists");
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "stream arguments"));

    static const uint8_t bytes[] = {'x', 'y', 'z', '!'};
    /* data before the open/credit handshake */
    stream_open_write(p, ctx, ++id, false, handle);
    MdFeatureFrame data = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_DATA, .operation_id = id,
        .position = 0, .body = bytes, .body_len = 3};
    send_file_frame(p, ctx, data);
    expect_file_error(p, id, "offset_conflict");
    stream_retired(ctx, handle);
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "data before credit"));

    static const struct { uint64_t position; size_t len; } violations[] = {
        {1, 2},  /* gap */
        {0, 4},  /* beyond the credited window and the declared size */
        {0, 2},  /* short of the credited window */
    };
    /* A zero-length DATA chunk is not representable: the envelope check
     * refuses it on encode and decode (decode failure closes the stream). */
    uint8_t wire[MD_FEATURE_HEADER_SIZE + 1];
    MdFeatureFrame empty = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_DATA, .operation_id = 1,
        .body = bytes, .body_len = 1};
    MD_CHECK(md_feature_encode(&empty, wire, sizeof(wire)) == sizeof(wire));
    MdFeatureFrame decoded;
    MD_CHECK(!md_feature_decode(&decoded, wire, MD_FEATURE_HEADER_SIZE));
    empty.body_len = 0;
    MD_CHECK(!md_feature_encode(&empty, wire, sizeof(wire)));
    for (size_t i = 0; i < sizeof(violations) / sizeof(*violations); ++i) {
        stream_open_write(p, ctx, ++id, true, handle);
        data.operation_id = id;
        data.position = violations[i].position;
        data.body_len = violations[i].len;
        send_file_frame(p, ctx, data);
        expect_file_error(p, id, "offset_conflict");
        stream_retired(ctx, handle);
        char label[48];
        snprintf(label, sizeof(label), "stream violation %zu", i);
        MD_CHECK(roots_unchanged(policy, read_before, write_before, label));
    }
    /* a duplicate of the complete chunk before the host commits */
    stream_open_write(p, ctx, ++id, true, handle);
    data.operation_id = id;
    data.position = 0;
    data.body_len = 3;
    send_file_frame(p, ctx, data);
    send_file_frame(p, ctx, data);
    expect_file_error(p, id, "offset_conflict");
    stream_retired(ctx, handle);
    host_file_pump(ctx);
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "duplicate chunk"));
    /* viewer cancel after all bytes but before commit */
    stream_open_write(p, ctx, ++id, true, handle);
    data.operation_id = id;
    send_file_frame(p, ctx, data);
    MdFeatureFrame cancel = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_CANCEL, .operation_id = id};
    send_file_frame(p, ctx, cancel);
    stream_retired(ctx, handle);
    host_file_pump(ctx);
    MD_CHECK(roots_unchanged(policy, read_before, write_before, "viewer cancel"));
    free(read_before);
    free(write_before);
}

#ifndef _WIN32
static int no_a11y_save(const char *wire, size_t len, void *data) {
    *(cJSON **)data = cJSON_ParseWithLength(wire, len);
    return 0;
}

static int no_a11y_discard(const char *wire, size_t len, void *data) {
    (void)wire; (void)len; (void)data;
    return 0;
}

/* One local stdio caller's request through the host-built server. */
static cJSON *no_a11y_rpc(MdMcpServer *server, const char *method, const char *params) {
    char req[512];
    snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"%s\",\"params\":%s}",
             method, params);
    const MdMcpCaller caller = { .provenance = MD_MCP_STDIO, .caps = MD_CAP_AGENT, .connection = 1 };
    MdMcpReply queued = {0};
    cJSON *response = NULL;
    MD_CHECK(!md_mcp_server_handle_caller(server, req, strlen(req), no_a11y_save, &response,
                                          caller, &queued));
    if (queued.prefix) {
        char *wire = md_mcp_reply_render(&queued, NULL);
        response = cJSON_Parse(wire);
        free(wire);
    }
    md_mcp_reply_clear(&queued);
    MD_CHECK(response);
    return response;
}

/* Tool call result metadata (first text block), or NULL on a protocol error. */
static cJSON *no_a11y_call(MdMcpServer *server, const char *tool, const char *args, cJSON **response) {
    char params[400];
    snprintf(params, sizeof(params), "{\"name\":\"%s\",\"arguments\":%s}", tool, args);
    *response = no_a11y_rpc(server, "tools/call", params);
    cJSON *content = cJSON_GetObjectItem(cJSON_GetObjectItem(*response, "result"), "content");
    return cJSON_Parse(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(content, 0), "text")));
}

static const char *const no_a11y_tools[] = {
#ifdef MD_HAVE_SCREENSHOT
    "metadesk_screenshot", "metadesk_screenshot_get",
#endif
    "metadesk_files_list_roots", "metadesk_files_stat", "metadesk_files_open_read",
    "metadesk_files_read_status", "metadesk_files_read", "metadesk_files_finish_read",
    "metadesk_files_cancel_read",
#ifdef MD_HAVE_SCREENSHOT
    "metadesk_capability_cancel",
#endif
};

static int mcp_no_a11y_surface(MdMcpBridge *bridge) {
    mcp_no_a11y_runs++;
    MdMcpServer *server = md_mcp_bridge_get_server(bridge);
    MD_CHECK(md_mcp_server_set_write_fn(server, no_a11y_discard, NULL) == 0);
    md_test_mcp_handshake(server);
    MD_CHECK(md_mcp_server_is_initialized(server));
    MD_CHECK(md_mcp_server_set_write_fn(server, NULL, NULL) == 0);

    /* Exactly the enabled feature tools; no accessibility read/action tool. */
    cJSON *response = no_a11y_rpc(server, "tools/list", "{}");
    cJSON *tools = cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "tools");
    size_t expected = sizeof(no_a11y_tools) / sizeof(*no_a11y_tools);
    MD_CHECK(cJSON_GetArraySize(tools) == (int)expected);
    for (size_t i = 0; i < expected && i < (size_t)cJSON_GetArraySize(tools); ++i)
        MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(tools, (int)i),
                                                                  "name")), no_a11y_tools[i]));
    cJSON_Delete(response);
    const char *absent[] = { "metadesk_windows", "metadesk_find", "metadesk_click" };
    for (size_t i = 0; i < sizeof(absent) / sizeof(*absent); ++i) {
        cJSON *meta = no_a11y_call(server, absent[i], "{}", &response);
        MD_CHECK(!meta && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(
            cJSON_GetObjectItem(response, "error"), "message")), "Unknown tool"));
        cJSON_Delete(response);
    }
    response = no_a11y_rpc(server, "resources/list", "{}");
    cJSON *resources = cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "resources");
    MD_CHECK(cJSON_GetArraySize(resources) == 1 &&
             !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(resources, 0), "uri")),
                     MD_MCP_URI_SESSION_INFO));
    cJSON_Delete(response);

    /* Files: exact-path stat through the files service. */
    cJSON *meta = no_a11y_call(server, "metadesk_files_list_roots", "{\"direction\":\"read\"}", &response);
    MD_CHECK(meta && !strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(cJSON_GetObjectItem(meta, "roots"), 0)),
                             "export"));
    cJSON_Delete(meta);
    cJSON_Delete(response);
    meta = no_a11y_call(server, "metadesk_files_stat", "{\"root\":\"export\",\"path\":\"fixture\"}", &response);
    const char *handle = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "handle"));
    MD_CHECK(handle);
    char args[96];
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle ? handle : "");
    if (handle)
        host_files_test_wait(host_services_files(mcp_no_a11y_services), NULL, HOST_FILE_READ, handle);
    cJSON_Delete(meta);
    cJSON_Delete(response);
    meta = no_a11y_call(server, "metadesk_files_read_status", args, &response);
    MD_CHECK(meta && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(meta, "state")), "complete") &&
             cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "size")) == 3);
    cJSON_Delete(meta);
    cJSON_Delete(response);

#ifdef MD_HAVE_SCREENSHOT
    /* Screenshot: one PNG from the fixture capture source. */
    meta = no_a11y_call(server, "metadesk_screenshot", "{}", &response);
    MD_CHECK(meta && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(meta, "state")), "pending"));
    handle = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "handle"));
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"}", handle ? handle : "");
    cJSON_Delete(meta);
    cJSON_Delete(response);
    MD_CHECK(md_mcp_context_wait_idle(md_mcp_server_context(server), md_now_ms() + 5000));
    meta = no_a11y_call(server, "metadesk_screenshot_get", args, &response);
    MD_CHECK(meta && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(meta, "state")), "ready"));
    cJSON *region = cJSON_GetObjectItem(meta, "region");
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(region, 2)) == 64 &&
             cJSON_GetNumberValue(cJSON_GetArrayItem(region, 3)) == 64);
    cJSON *image = cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"),
                                                          "content"), 1);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(image, "mimeType")), "image/png"));
    /* base64 of the PNG signature's first six bytes */
    MD_CHECK(!strncmp(cJSON_GetStringValue(cJSON_GetObjectItem(image, "data")), "iVBORw0K", 8));
    cJSON_Delete(meta);
    cJSON_Delete(response);
#endif
    return 0;
}

/* Run host_run_mcp with the failing backend; returns its exit status. */
static int run_mcp_without_a11y(HostServices *services, bool capture) {
    char endpoint[160];
#ifdef _WIN32
    snprintf(endpoint,sizeof(endpoint),"\\\\.\\pipe\\md-noax-fixture-%lu",(unsigned long)GetCurrentProcessId());
#else
#ifdef __APPLE__
    char dir[] = "/private/tmp/md-noax-fixture-XXXXXX";
#else
    char dir[] = "/tmp/md-noax-fixture-XXXXXX";
#endif
    MD_CHECK(mkdtemp(dir));
    snprintf(endpoint,sizeof(endpoint),"%s/control.sock",dir);
#endif
    unsigned attempts = a11y_open_attempts, inputs = input_creates;
    mcp_no_a11y_services = services;
    /* Input allowed: it serves only the omitted action tools, so it is not opened. */
    int rc = host_run_mcp(false, false, 0, false, 0, NULL, false, &(MdInputConfig){0},
                          MD_MCP_TREE_FORMAT_JSON, &(MdMcpBridgeConfig){0}, NULL, 0, capture,
                          services, &(MdCaptureConfig){.unattended = true}, endpoint);
    MD_CHECK(a11y_open_attempts == attempts + 1 && input_creates == inputs);
#ifndef _WIN32
    char lock[180];
    snprintf(lock,sizeof(lock),"%s.lock",endpoint);
    unlink(lock);
    MD_CHECK(rmdir(dir) == 0);
#endif
    return rc;
}

/* md-72z1.40: MCP starts and serves its feature tools when the accessibility
 * backend is unavailable; with no feature tool it still refuses to start. */
static void test_mcp_without_a11y(void) {
    a11y_unavailable = mcp_no_a11y_test = fake_output_capture = true;
    HostServices services;
    unsigned runs = mcp_no_a11y_runs;
    /* No feature policy: nothing to serve, so the former exit stands. */
    const MdCapabilityPolicy none = {0};
    MD_CHECK(host_services_init(&services, &none));
    MD_CHECK(run_mcp_without_a11y(&services, true) == 1);
    MD_CHECK(mcp_no_a11y_runs == runs);
#ifdef MD_HAVE_SCREENSHOT
    /* A feature policy whose only tool failed to start also has nothing. */
    fail_output_capture = true;
    const MdCapabilityPolicy shot = {.enabled = MD_FEATURE_SCREENSHOT, .stdio = MD_FEATURE_SCREENSHOT};
    MD_CHECK(host_services_init(&services, &shot));
    MD_CHECK(run_mcp_without_a11y(&services, true) == 1);
    MD_CHECK(mcp_no_a11y_runs == runs);
    fail_output_capture = false;
#endif
#ifndef _WIN32
    char cwd[MD_POLICY_PATH_MAX], dir[MD_POLICY_PATH_MAX], path[MD_POLICY_PATH_MAX];
    MD_CHECK(getcwd(cwd, sizeof(cwd)));
    MD_CHECK(snprintf(dir, sizeof(dir), "%s/noax-files-XXXXXX", cwd) < (int)sizeof(dir));
    MD_CHECK(mkdtemp(dir));
    MdCapabilityPolicy policy = {.enabled = MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ,
        .stdio = MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ, .read_count = 1,
        .read_roots = {{.id = "export"}}};
    fx_join(policy.read_roots[0].path, dir, "export");
    MD_CHECK(!mkdir(policy.read_roots[0].path, 0700));
    fx_join(path, policy.read_roots[0].path, "fixture");
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    MD_CHECK(fd >= 0 && write(fd, "abc", 3) == 3 && !close(fd));
    HostInstanceLock lock = {.dir_fd = open(dir, O_RDONLY | O_DIRECTORY)};
    char lock_path[MD_POLICY_PATH_MAX + 8];
    snprintf(lock_path, sizeof(lock_path), "%s/lock", dir);
    lock.fd = open(lock_path, O_CREAT | O_EXCL | O_RDWR, 0600);
    MD_CHECK(lock.dir_fd >= 0 && lock.fd >= 0 && !flock(lock.fd, LOCK_EX | LOCK_NB));
    MD_CHECK(host_services_init(&services, &policy));
    host_services_start_files(&services, &lock);
    MD_CHECK(run_mcp_without_a11y(&services, true) == 0);
    MD_CHECK(mcp_no_a11y_runs == runs + 1);
    close(lock.fd);
    close(lock.dir_fd);
    MD_CHECK(!unlink(path) && !unlink(lock_path) && !rmdir(policy.read_roots[0].path) && !rmdir(dir));
#endif
    a11y_unavailable = mcp_no_a11y_test = fake_output_capture = false;
}
#endif

/* MCP stdio file tools and the bound-stream file adapters over real roots.
 * Windows takes the real per-session instance lock (fx_lock), so its suite
 * runs this as a separate serial test (--file-adapters). */
/* Isolate the scheduler from disk IO. Keep one DATA packet outstanding,
 * as with legacy single-chunk credit, and verify framed delivery. */
static void test_file_writer_throughput(void) {
    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, MD_FEATURE_FILES_READ);
    send_proof(p, &a);
    MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, MD_FEATURE_FILES_READ);
    HostCtx ctx = {.session = &s};
    if (pthread_mutex_init(&ctx.client_mu, NULL) || host_start_writer(&ctx, p.host)) abort();
    static const uint8_t body[MD_FEATURE_DATA_MAX] = {0x5a};
    unsigned lanes = 0;
    uint64_t start = md_monotonic_ns();
    for (unsigned i = 0; i < 128; ++i) {
        MdFeatureFrame f = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_DATA,
            .operation_id = 1, .position = (uint64_t)i * sizeof(body),
            .body = body, .body_len = sizeof(body)};
        pthread_mutex_lock(&ctx.client_mu);
        bool queued = host_enqueue_feature(&ctx, &f, ctx.control_epoch, MD_SEND_PROGRESS);
        pthread_mutex_unlock(&ctx.client_mu);
        if (!queued) abort();
        uint8_t *payload = NULL;
        MdFeatureFrame received = get_file_frame(p, &payload, &lanes);
        MD_CHECK(received.kind == f.kind && received.position == f.position &&
                 received.body_len == sizeof(body) && !memcmp(received.body, body, sizeof(body)));
        free(payload);
    }
    printf("file writer: %zu bytes in %.3f ms\n", 128 * sizeof(body),
           (md_monotonic_ns() - start) / 1e6);
    host_stop_writer(&ctx, p.host);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
}

static void test_file_adapters(void) {
    char dir[MD_POLICY_PATH_MAX], path[MD_POLICY_PATH_MAX];
    fx_tempdir(dir, "file-adapter");
    MdCapabilityPolicy policy = {.enabled = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE,
        .stdio = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE, .read_count = 1, .write_count = 1,
        .read_roots = {{.id = "export"}}, .write_roots = {{.id = "drop"}}};
    fx_join(policy.read_roots[0].path, dir, "export");
    fx_join(policy.write_roots[0].path, dir, "drop");
    fx_mkdir(policy.read_roots[0].path);
    fx_mkdir(policy.write_roots[0].path);
    const uint8_t original[] = {0, 1, 255};
    fx_join(path, policy.read_roots[0].path, "fixture");
    fx_write(path, original, sizeof(original));
    fx_join(path, policy.write_roots[0].path, "occupied");
    fx_write(path, "keep", 4);
    HostInstanceLock lock;
    fx_lock(&lock, dir);
    HostServices services;
    MD_CHECK(host_services_init(&services,&policy));
    host_services_start_files(&services,&lock);
    MD_CHECK(host_files_ready(host_services_files(&services)) == policy.enabled);
    test_files_stdio(&services);
    static const uint8_t download[12 * 1024] = {0x5a, 0x31};
    fx_join(path, policy.read_roots[0].path, "fixture");
    if (unlink(path)) abort();
    fx_write(path, download, sizeof(download));

    Pair p = pair();
    MdSession s;
    const uint32_t caps = MD_CAP_VIDEO | MD_CAP_CLIPBOARD;
    MdSessionAccept a = reserve_features(&s,caps,policy.enabled);
    s.video_chunks = true;
    md_stream_enable_video_chunks(p.peer);
    send_proof(p,&a); MD_CHECK(!md_stream_accept_binding(p.host,&s));
    ack_features(p,caps,policy.enabled);
    HostCtx ctx = {.session = &s,.services = &services,.pending_client_pk = "authenticated-client"};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu,NULL));
    host_capture_sync_init(&ctx.sync, NULL, NULL, &ctx.client_mu, &ctx.video_seq_end, 64, 64, NULL);
    ctx.quality.bitrate = 2000000;
    MD_CHECK(!host_start_writer(&ctx,p.host));
#ifdef __APPLE__
    int sendbuf_before = 0;
    socklen_t sendbuf_len = sizeof(sendbuf_before);
    MD_CHECK(!md_socket_getopt(md_stream_get_fd(p.host), SOL_SOCKET, SO_SNDBUF,
                              &sendbuf_before, &sendbuf_len));
    /* Prime the video-only cap, then start the download without waiting
     * for another video frame to restore the shared socket. */
    pthread_mutex_lock(&ctx.client_mu);
    host_enqueue(&ctx, MD_PKT_VIDEO_FRAME, MD_CAP_VIDEO, original, sizeof(original),
        host_frame_tag(ctx.control_epoch, host_capture_sync_frame_tag(&ctx.sync)), 0, true);
    pthread_mutex_unlock(&ctx.client_mu);
    MdPacketHeader primed;
    uint8_t *primed_bytes = NULL;
    MD_CHECK(!md_stream_recv(p.peer, &primed, &primed_bytes, 1500) && primed.type == MD_PKT_VIDEO_FRAME);
    free(primed_bytes);
#endif

    const char *read_args = "{\"root\":\"export\",\"path\":\"fixture\"}";
    MdFeatureFrame start = {.feature = MD_WIRE_FILES_READ,.kind = MD_FEATURE_START,.operation_id = 1,
        .body = (const uint8_t *)read_args,.body_len = strlen(read_args)};
    send_file_frame(p,&ctx,start);
    file_wait(&ctx,HOST_FILE_READ);
    host_file_pump(&ctx);
    unsigned lanes = 0;
    uint8_t *payload = NULL;
    MdFeatureFrame f = get_file_frame(p,&payload,&lanes);
    MD_CHECK(f.kind == MD_FEATURE_STATE && f.operation_id == 1);
    free(payload);
#ifdef __APPLE__
    int sendbuf_idle = 0;
    sendbuf_len = sizeof(sendbuf_idle);
    MD_CHECK(!md_socket_getopt(md_stream_get_fd(p.host), SOL_SOCKET, SO_SNDBUF,
                              &sendbuf_idle, &sendbuf_len));
    MD_CHECK(sendbuf_idle == sendbuf_before);
#endif
    MdFeatureFrame credit = {.feature = start.feature,.kind = MD_FEATURE_CREDIT,
        .operation_id = 1,.value = sizeof(download)};
    send_file_frame(p,&ctx,credit);
    host_file_pump(&ctx);
    file_wait(&ctx,HOST_FILE_READ);
    pthread_mutex_lock(&ctx.client_mu);
    host_enqueue_control(&ctx,MD_PKT_CLIPBOARD,MD_CAP_CLIPBOARD,"clipboard",9);
    static const uint8_t video[48 * 1024] = {0x69};
    host_enqueue(&ctx,MD_PKT_VIDEO_FRAME,MD_CAP_VIDEO,video,sizeof(video),
        host_frame_tag(ctx.control_epoch,host_capture_sync_frame_tag(&ctx.sync)),0,true);
    pthread_mutex_unlock(&ctx.client_mu);
    host_file_pump(&ctx);
    f = get_file_frame(p,&payload,&lanes);
    MD_CHECK(f.kind == MD_FEATURE_DATA && f.body_len == sizeof(download) &&
             !memcmp(f.body,download,sizeof(download)));
    free(payload);
    credit.position = sizeof(download); credit.value = 0;
    /* Consume the video train before checking the shared socket. Its
     * byte budget must not lower the send buffer used by this download. */
    while (!(lanes & 1)) {
        MdPacketHeader hdr;
        uint8_t *bytes = NULL;
        int rc = md_stream_recv(p.peer, &hdr, &bytes, 1500);
        MD_CHECK(!rc);
        if (!rc && hdr.type == MD_PKT_VIDEO_FRAME) {
            MD_CHECK(hdr.payload_len == sizeof(video) && !memcmp(bytes, video, sizeof(video)));
            lanes |= 1;
        }
        free(bytes);
        if (rc) break;
    }
#ifdef __APPLE__
    int sendbuf_after = 0;
    sendbuf_len = sizeof(sendbuf_after);
    MD_CHECK(!md_socket_getopt(md_stream_get_fd(p.host), SOL_SOCKET, SO_SNDBUF,
                              &sendbuf_after, &sendbuf_len));
    MD_CHECK(sendbuf_after == sendbuf_before);
#endif
    send_file_frame(p,&ctx,credit);
    host_file_pump(&ctx);
    f = get_file_frame(p,&payload,&lanes);
    MD_CHECK(f.kind == MD_FEATURE_STATE && lanes == 3);
    cJSON *state = md_feature_parse_json(&f);
    MD_CHECK(cJSON_IsString(cJSON_GetObjectItem(state,"sha256")));
    cJSON_Delete(state);
    free(payload);

    const char *write_args = "{\"root\":\"drop\",\"path\":\"upload\",\"size\":3}";
    start.feature = MD_WIRE_FILES_WRITE; start.operation_id = 2;
    start.body = (const uint8_t *)write_args; start.body_len = strlen(write_args);
    send_file_frame(p,&ctx,start);
    file_wait(&ctx,HOST_FILE_WRITE);
    host_file_pump(&ctx); host_file_pump(&ctx);
    f = get_file_frame(p,&payload,&lanes);
    MD_CHECK(f.kind == MD_FEATURE_STATE && f.operation_id == 2);
    free(payload);
    f = get_file_frame(p,&payload,&lanes);
    MD_CHECK(f.kind == MD_FEATURE_CREDIT && f.value == sizeof(original));
    free(payload);
    MdFeatureFrame data = {.feature = start.feature,.kind = MD_FEATURE_DATA,
        .operation_id = 2,.body = original,.body_len = sizeof(original)};
    send_file_frame(p,&ctx,data);
    file_wait(&ctx,HOST_FILE_WRITE);
    host_file_pump(&ctx);
    file_wait(&ctx,HOST_FILE_WRITE);
    host_file_pump(&ctx);
    f = get_file_frame(p,&payload,&lanes);
    state = md_feature_parse_json(&f);
    MD_CHECK(f.kind == MD_FEATURE_STATE && cJSON_IsString(cJSON_GetObjectItem(state,"sha256")));
    cJSON_Delete(state);
    free(payload);
    fx_join(path, policy.write_roots[0].path, "upload");
    MD_CHECK(fx_same(path, original, sizeof(original)));
    MD_CHECK(!unlink(path));
    start.operation_id = 3;
    send_file_frame(p,&ctx,start);
    file_wait(&ctx,HOST_FILE_WRITE);
    uint64_t activity = ctx.feature_ops.active[0].local_activity;
    MD_CHECK(activity && host_stop_stream_feature(&ctx, MD_FEATURE_FILES_WRITE,activity));
    HostOperationOwner stopped_owner = host_file_owner(&ctx);
    HostFileResult stopped = host_files_test_wait(host_services_files(ctx.services), &stopped_owner,
        HOST_FILE_WRITE, ctx.file_ops[0].handle);
    MD_CHECK(stopped.code == MD_MCP_STOPPED_BY_OWNER && !stopped.published);
    host_file_result_clear(&stopped);
    host_file_pump(&ctx);
    f = get_file_frame(p,&payload,&lanes);
    state = md_feature_parse_json(&f);
    MD_CHECK(f.operation_id == 3 && f.kind == MD_FEATURE_STATE &&
             !strcmp(cJSON_GetObjectItem(state,"error")->valuestring,"stopped_by_owner"));
    cJSON_Delete(state);
    free(payload);
    MD_CHECK(path_absent(path));
    test_file_stream_malformed(p, &ctx, &policy);
    host_stop_writer(&ctx,p.host);
    pthread_mutex_destroy(&ctx.client_mu);
    destroy_pair(p);
    host_services_destroy(&services);
    fx_unlock(&lock, dir);
    fx_join(path, policy.read_roots[0].path, "fixture"); MD_CHECK(!unlink(path));
    fx_join(path, policy.write_roots[0].path, "occupied"); MD_CHECK(!unlink(path));
    MD_CHECK(!rmdir(policy.read_roots[0].path) && !rmdir(policy.write_roots[0].path) && !rmdir(dir));
}

#ifdef MD_HAVE_HOST_AUDIO
static void audio_dispatch(HostCtx *ctx, MdFeatureFrame frame) {
    uint8_t wire[MD_FEATURE_HEADER_SIZE + 2];
    size_t len = md_feature_encode(&frame, wire, sizeof(wire));
    MD_CHECK(len > 0);
    host_handle_feature(ctx, &(MdPacketHeader){.payload_len = (uint32_t)len}, wire);
}

static bool audio_receive(Pair p, MdPacketHeader *h, MdFeatureFrame *f, uint8_t **body) {
    *body = NULL;
    return !md_stream_recv(p.peer, h, body, 1000) && h->type == MD_PKT_FEATURE &&
           md_feature_decode(f, *body, h->payload_len) && f->feature == MD_WIRE_AUDIO_LIVE;
}

static void test_audio_live_stream(void) {
    const MdCapabilityPolicy policy = {.enabled = MD_FEATURE_AUDIO_LIVE, .audio_source = "fixture:audio"};
    HostServices services;
    if (!host_services_init(&services, &policy)) abort();
    fake_output_capture = true;
    services.capture = host_capture_owner_create(&(MdCaptureConfig){0});
    HostCaptureFrame first;
    MD_CHECK(!host_capture_owner_arm(services.capture, 0, &first));
    fake_output_capture = false;
    uint64_t gen;
    HostAudio *audio = host_audio_arm(&services, policy.audio_source, &gen);
    if (!audio) abort();

    Pair p = pair();
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, MD_FEATURE_AUDIO_LIVE);
    send_proof(p, &a); MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, MD_FEATURE_AUDIO_LIVE);
    HostCtx ctx = {.session = &s, .services = &services};
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!host_start_writer(&ctx, p.host));

    audio_dispatch(&ctx, (MdFeatureFrame){.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_START,
        .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2});
    MD_CHECK(host_audio_demand(audio, gen) == MD_FEATURE_AUDIO_LIVE);
    MdPacketHeader h;
    MdFeatureFrame f;
    uint8_t *body;
    MD_CHECK(audio_receive(p, &h, &f, &body) && f.kind == MD_FEATURE_STATE);
    free(body);
    audio_dispatch(&ctx, (MdFeatureFrame){.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_CREDIT,
        .operation_id = 1, .value = 4});
    float pcm[2 * HOST_AUDIO_BLOCK] = {0};
    uint64_t stamp = md_capture_clock_ns();
    HostAudioPcm raw = {.format = {.rate = HOST_AUDIO_RATE, .channels = 2,
        .layout = HOST_AUDIO_FL_FR, .sample = HOST_AUDIO_F32}, .planes = {pcm},
        .frames = HOST_AUDIO_BLOCK, .capture_ns = stamp};
    MD_CHECK(host_audio_push(audio, gen, &raw));
    MD_CHECK(audio_receive(p, &h, &f, &body) && f.kind == MD_FEATURE_DATA &&
             f.position == 0 && (md_feature_capture_ns(&f) & ~MD_FEATURE_AUDIO_RESET) == stamp);
    free(body);

    pthread_mutex_lock(&ctx.client_mu);
    uint8_t image = 0;
    host_enqueue(&ctx, MD_PKT_VIDEO_FRAME, MD_CAP_VIDEO, &image, 1,
        host_frame_tag(ctx.control_epoch, 0), stamp, true);
    pthread_mutex_unlock(&ctx.client_mu);
    bool clock = audio_receive(p, &h, &f, &body) && f.kind == MD_FEATURE_STATE;
    MD_CHECK(clock);
    cJSON *json = clock ? md_feature_parse_json(&f) : NULL;
    const cJSON *meta = cJSON_GetObjectItemCaseSensitive(json, "video_clock");
    const cJSON *sequence = cJSON_GetObjectItemCaseSensitive(meta, "sequence");
    uint32_t expected = h.sequence + 1u;
    MD_CHECK(cJSON_IsNumber(sequence) && sequence->valuedouble == expected);
    cJSON_Delete(json);
    free(body);
    MD_CHECK(!md_stream_recv(p.peer, &h, &body, 1000) && h.type == MD_PKT_VIDEO_FRAME &&
             h.sequence == expected);
    free(body);

    MdHostAccess access;
    MD_CHECK(!md_host_access_init(&access));
    host_services_bind_status(&services, &access);
    services.stream_data = &ctx;
    services.stream_stop = host_stop_stream_feature;
    MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_AUDIO_LIVE, 0));
    MD_CHECK(!host_audio_demand(audio, gen));
    expect_availability(p, MD_FEATURE_AUDIO_LIVE, MD_WIRE_AUDIO_LIVE, MD_FEATURE_DISARMED, MD_FEATURE_AUDIO_LIVE);
    MD_CHECK(audio_receive(p, &h, &f, &body) && f.kind == MD_FEATURE_STATE);
    free(body);
    host_stop_writer(&ctx, p.host);
    destroy_pair(p);
    host_services_destroy(&services);
    md_host_access_destroy(&access);
    pthread_mutex_destroy(&ctx.client_mu);
}

#if defined(MD_HAVE_CLIENT_AUDIO) && !defined(_WIN32)
#include "audio_av_route.c"
#endif
#endif

static void test_encoder_epoch(void) {
    Pair p=pair(); MdSession s; MdSessionAccept a=reserve(&s,MD_CAP_VIDEO);
    send_proof(p,&a); MD_CHECK(!md_stream_accept_binding(p.host,&s)); ack(p,MD_CAP_VIDEO);
    HostCtx ctx={.session=&s,.client=p.host,.control_epoch=2};
    pthread_mutex_init(&ctx.client_mu,NULL);
    host_capture_sync_init(&ctx.sync,NULL,NULL,&ctx.client_mu,&ctx.pkt_seq,64,64,NULL);
    uint8_t bytes[]={0}; uint64_t gen=host_capture_sync_frame_tag(&ctx.sync);
    MD_CHECK(host_start_writer(&ctx, p.host) == 0);
    MdEncodedPacket pkt={.data=bytes,.size=sizeof(bytes),.tag=(1ULL<<32)|gen,.is_key=true};
    on_encoded(&pkt,&ctx); MD_CHECK(!ctx.frames_sent && !ctx.pkt_seq && md_stream_is_connected(p.host));
    pkt.tag=(2ULL<<32)|gen; on_encoded(&pkt,&ctx);
    MdPacketHeader h; uint8_t *body=NULL;
    MD_CHECK(!md_stream_recv(p.peer,&h,&body,1000) && h.type==MD_PKT_VIDEO_FRAME && h.sequence==0); free(body);
    host_stop_writer(&ctx, p.host);
    MD_CHECK(ctx.frames_sent==1 && ctx.pkt_seq==1);
    pthread_mutex_destroy(&ctx.client_mu); destroy_pair(p);
}
static void test_quality_rebind(void) {
    HostCtx ctx={.quality={0,0,1000000,30},.quality_policy={0,0,8000000,60},.quality_revision=1};
    pthread_mutex_init(&ctx.client_mu,NULL);
    MdEncoderConfig cfg={.width=64,.height=64,.fps=30,.bitrate=8000000};
    MdEncoder *e=md_encoder_create(&cfg); MD_CHECK(e);
    host_capture_sync_init(&ctx.sync,e,NULL,&ctx.client_mu,&ctx.pkt_seq,64,64,NULL);
    uint8_t pixels[64*64*4]={0};
    HostCaptureFrame f = {.frame = {.data=pixels,.width=64,.height=64,.stride=256,
        .data_size=sizeof(pixels),.format=MD_PIX_CAPTURE_BGRA,.buf_type=MD_BUF_CPU}, .rect={0,0,64,64}};
    CaptureThread ct = {.host=&ctx,.encoder=e};
    host_encode_frame(&ct,&f,false,true); MD_CHECK(md_encoder_get_bitrate(e)==1000000);
    MD_CHECK(!md_encoder_set_bitrate(e,8000000)); /* retained encoder from another session */
    ctx.quality_revision++;
    host_encode_frame(&ct,&f,false,true); MD_CHECK(md_encoder_get_bitrate(e)==1000000);
    md_encoder_destroy(e); free(ctx.quality_pixels); pthread_mutex_destroy(&ctx.client_mu);
}
static void test_clipboard_dispatch(void) {
    Pair p=pair(); MdSession s; MdSessionAccept a=reserve(&s,MD_CAP_VIDEO);
    send_proof(p,&a); MD_CHECK(!md_stream_accept_binding(p.host,&s)); ack(p,MD_CAP_VIDEO);
    HostCtx ctx=context(&s); ctx.client=p.host;
    MdPacketHeader h={.type=MD_PKT_CLIPBOARD,.payload_len=4};
    handle_client_packet(&ctx,&h,(const uint8_t*)"text"); closed(p); destroy_pair(p);
    /* The framed receiver rejects an oversized clipboard before payload allocation. */
    p=pair(); uint8_t header[MD_PACKET_HEADER_SIZE];
    h=(MdPacketHeader){.version=MD_PROTOCOL_VERSION,.type=MD_PKT_CLIPBOARD,.payload_len=MD_CLIPBOARD_MAX_UTF8+1};
    MD_CHECK(md_packet_header_write(&h,header,sizeof(header))==MD_PACKET_HEADER_SIZE);
    MD_CHECK(md_socket_send(md_stream_get_fd(p.peer),header,sizeof(header),0)==sizeof(header));
    uint8_t *payload=NULL; MD_CHECK(md_stream_recv(p.host,&h,&payload,1000)<0 && !payload); destroy_pair(p);
}
static void test_monitor_switch(void) {
    fake_output_capture=true;
    Pair p=pair(); MdSession s; MdSessionAccept a=reserve(&s,MD_CAP_VIDEO|MD_CAP_MONITOR);
    send_proof(p,&a); MD_CHECK(!md_stream_accept_binding(p.host,&s)); ack(p,s.capabilities);
    HostCtx ctx={.session=&s,.client=p.host,.outputs={.count=2,.switch_supported=true,.selected="id:1"},
        .quality_policy={0,0,1000000,30},.quality={0,0,1000000,30},.output_pending=true,.desired_output="id:2"};
    pthread_mutex_init(&ctx.client_mu,NULL); pthread_cond_init(&ctx.capture_control_cv,NULL);
    MdEncoderConfig cfg={.width=64,.height=64,.fps=30,.bitrate=1000000};
    MdEncoder *e=md_encoder_create(&cfg); MD_CHECK(e);
    MdCaptureRect old={0,0,640,360};
    host_capture_sync_init(&ctx.sync,e,NULL,&ctx.client_mu,&ctx.video_seq_end,64,64,&old);
    MD_CHECK(host_start_writer(&ctx, p.host) == 0);
    pthread_mutex_lock(&ctx.client_mu);
    host_capture_sync_packet_sent(&ctx.sync,host_capture_sync_frame_tag(&ctx.sync),ctx.pkt_seq++);
    ctx.video_seq_end = ctx.pkt_seq;
    pthread_mutex_unlock(&ctx.client_mu);
    MdCaptureConfig capcfg={.output="id:1"};
    CaptureThread ct={.host=&ctx,.owner=host_capture_owner_create(&capcfg),.encoder=e};
    HostCaptureFrame frame;
    MD_CHECK(host_capture_owner_arm(ct.owner, HOST_CAPTURE_FIRST_FRAME_WAIT_MS, &frame) == 0);
    uint64_t old_generation = frame.generation;
    uint8_t stale_byte = 0;
    MdEncodedPacket stale_idr = {.data = &stale_byte, .size = 1, .is_key = true,
        .tag = host_frame_tag(ctx.control_epoch, host_capture_sync_frame_tag(&ctx.sync))};
    host_switch_output(&ct);
    MD_CHECK(host_capture_owner_cached(ct.owner, &frame) && frame.generation != old_generation);
    MD_CHECK(!ctx.output_pending && !strcmp(ctx.outputs.selected,"id:2"));
    MdPacketHeader hdr; uint8_t *payload=NULL;
    MD_CHECK(!md_stream_recv(p.peer,&hdr,&payload,1000) && hdr.type==MD_PKT_SESSION_STATE); free(payload);
    on_encoded(&stale_idr, &ctx);
    pthread_mutex_lock(&ctx.client_mu);
    MD_CHECK(!ctx.writer.video.count && ctx.writer.awaiting_idr && !ctx.frames_sent);
    uint8_t *returned = atomic_load(&ctx.writer.video_spare[0][0]);
    uint8_t *reused = host_video_payload_get(&ctx.writer, 1);
    MD_CHECK(returned && reused == returned);
    host_video_payload_put(&ctx.writer, reused, 1);
    pthread_mutex_unlock(&ctx.client_mu);
    host_encode_frame(&ct, &frame, true, true);
    MD_CHECK(ctx.sync.rect.x==640);
    int x,y;
    pthread_mutex_lock(&ctx.client_mu);
    MD_CHECK(host_capture_sync_map_point(&ctx.sync,64,64,0,1,1,&x,&y)==HOST_POINT_DROPPED);
    pthread_mutex_unlock(&ctx.client_mu);
    MD_CHECK(!md_stream_recv(p.peer,&hdr,&payload,1000) && hdr.type==MD_PKT_VIDEO_FRAME); free(payload);
    fail_output_capture=true; ctx.output_pending=true; strcpy(ctx.desired_output,"id:1"); ctx.output_revision++;
    old_generation = frame.generation;
    host_switch_output(&ct);
    MD_CHECK(host_capture_owner_cached(ct.owner, &frame) && frame.generation == old_generation);
    MD_CHECK(!strcmp(ctx.outputs.selected,"id:2") && !ctx.output_pending);
    MD_CHECK(!md_stream_recv(p.peer,&hdr,&payload,1000) && hdr.type==MD_PKT_SESSION_STATE); free(payload);
    host_capture_owner_destroy(ct.owner); free(ctx.quality_pixels);
    host_stop_writer(&ctx, p.host);
    for (unsigned cls = 0; cls < HOST_VIDEO_POOL_CLASSES; ++cls)
        for (unsigned i = 0; i < HOST_VIDEO_POOL_SLOTS; ++i)
            MD_CHECK(!atomic_load(&ctx.writer.video_spare[cls][i]));
    md_encoder_destroy(e); destroy_pair(p); pthread_cond_destroy(&ctx.capture_control_cv); pthread_mutex_destroy(&ctx.client_mu);
    fail_output_capture=fake_output_capture=false;
}
static void test_quality_control(void) {
    Pair p=pair(); MdSession s; MdSessionAccept a=reserve(&s,MD_CAP_VIDEO);
    s.quality_present=true;
    send_proof(p,&a); MD_CHECK(!md_stream_accept_binding(p.host,&s)); ack(p,MD_CAP_VIDEO);
    HostCtx ctx=context(&s);
    pthread_mutex_init(&ctx.client_mu,NULL);
    MD_CHECK(host_start_writer(&ctx, p.host) == 0);
    ctx.quality_policy=(MdQuality){1280,720,2000000,30};
    char *json=md_quality_control(&(MdQuality){1920,1080,8000000,60});
    MdPacketHeader h={.type=MD_PKT_SESSION_CONTROL,.payload_len=(uint32_t)strlen(json)};
    handle_client_packet(&ctx,&h,(uint8_t*)json);
    MD_CHECK(ctx.quality.max_width==1280 && ctx.quality.bitrate==2000000 && ctx.quality.fps==30);
    MD_CHECK(ctx.quality_state_pending && md_stream_is_connected(p.host));
    free(json);
    ctx.native_width=2000; ctx.native_height=64;
    json=md_quality_control(&(MdQuality){2,0,1000000,30}); h.payload_len=(uint32_t)strlen(json);
    handle_client_packet(&ctx,&h,(uint8_t*)json);
    MD_CHECK(ctx.quality.max_width==1280);
    MdPacketHeader reply; uint8_t *body=NULL;
    MD_CHECK(!md_stream_recv(p.peer,&reply,&body,1000) && reply.type==MD_PKT_SESSION_STATE); free(body);
    free(json); host_stop_writer(&ctx, p.host); destroy_pair(p);
    pthread_mutex_destroy(&ctx.client_mu);
    p=pair(); a=reserve(&s,MD_CAP_AGENT); send_proof(p,&a);
    MD_CHECK(!md_stream_accept_binding(p.host,&s)); ack(p,MD_CAP_AGENT);
    ctx=context(&s); ctx.client=p.host;
    handle_client_packet(&ctx,&h,(const uint8_t*)"{}"); closed(p); destroy_pair(p);
}
/* Framed application fixture behind an encrypted-byte proxy. The payload
 * stands in for two large IDRs; no codec or desktop is needed in this gate. */
#define SLOW_FRAME_BYTES (960u * 1024u)

static MdSocket slow_accept(void *arg, uint32_t timeout_ms, char *peer, size_t peer_len) {
    (void)timeout_ms; (void)peer; (void)peer_len;
    MdSocket *fd = arg;
    MdSocket accepted = *fd;
    *fd = -1;
    return accepted;
}

static void slow_queue_frame(HostCtx *ctx, int tag) {
    uint8_t *frame = malloc(SLOW_FRAME_BYTES);
    if (!frame) abort();
    memset(frame, tag, SLOW_FRAME_BYTES);
    MdEncodedPacket pkt = {.data = frame, .size = SLOW_FRAME_BYTES, .is_key = true};
    on_encoded(&pkt, ctx);
    free(frame);
}

static void test_slow_host(MdSocket fd) {
    MdSession s;
    MdSessionAccept a = reserve(&s, MD_CAP_VIDEO);
    MdStreamTlsConfig tls = {.enabled = true};
    MdStreamAcceptor acceptor = {.ctx = &fd, .accept = slow_accept};
    MdStreamServer *server = md_stream_server_create_acceptor(&acceptor, 0, &tls);
    char pin[65];
    if (!server || md_stream_server_tls_fingerprint(server, pin)) abort();
    printf("%s %s\n", pin, a.stream_token);
    fflush(stdout);
    MdStream *stream = md_stream_server_accept(server, 5000);
    md_stream_server_destroy(server);
    HostCtx ctx = context(&s);
    track_slow_write = true;
    if (!stream || pthread_mutex_init(&ctx.client_mu, NULL) ||
        host_bind_candidate(&ctx, stream) || md_stream_start_liveness(stream) ||
        host_start_writer(&ctx, stream)) abort();
    bool outage = getenv("MD_ROUTE_WRITE_OUTAGE") != NULL;
    bool queued = !outage;
    if (queued) {
        slow_queue_frame(&ctx, 1);
        slow_queue_frame(&ctx, 2);
    }
    uint64_t last_ping = md_now_ms(), end = last_ping + 22000;
    unsigned pongs = 0, requests = 0;
    bool eof = false;
    while (md_now_ms() < (int64_t)end && md_stream_is_connected(stream)) {
        MdPacketHeader hdr;
        uint8_t *body = NULL;
        int rc = md_stream_recv(stream, &hdr, &body, 25);
        free(body);
        uint64_t now = md_now_ms();
        if (rc < 0) { eof = true; break; }
        if (!rc) {
            if (hdr.type == MD_PKT_PING) requests++;
            else MD_CHECK(hdr.type == MD_PKT_PONG && !hdr.payload_len);
            if (hdr.type == MD_PKT_PONG) pongs++;
            if (outage && hdr.type == MD_PKT_PING && requests == 1) {
                slow_queue_frame(&ctx, 2);
                continue;
            }
            handle_client_packet(&ctx, &hdr, NULL);
            if (!queued && md_stream_avg_rtt_ms(stream) >= 125) {
                printf("RTT before outage: %u ms\n", md_stream_avg_rtt_ms(stream));
                queued = true;
                slow_queue_frame(&ctx, 1);
            }
        }
        if (now - last_ping >= 1000) {
            pthread_mutex_lock(&ctx.client_mu);
            host_enqueue_control(&ctx, MD_PKT_PING, 0, NULL, 0);
            pthread_mutex_unlock(&ctx.client_mu);
            last_ping = now;
        }
    }
    bool silent = md_stream_silence_expired(stream);
    if (silent) fprintf(stderr, "slow-link host: receive-silence deadline expired\n");
    MD_CHECK(!silent);
    host_finish_client(&ctx, stream);
    MD_CHECK(eof && requests == (outage ? 2u : 1u) && pongs > 0 && ctx.frames_sent == 2);
    MD_CHECK(longest_video_write_ms > MD_STREAM_WRITE_STALL_MS);
    printf("longest successful video write: %lld ms\n", (long long)longest_video_write_ms);
    pthread_mutex_destroy(&ctx.client_mu);
}

static void test_slow_peer(uint16_t port, const char *pin, const char *token) {
    MdStreamTlsConfig tls = {.enabled = true, .cert_sha256 = pin};
    Pair p = {.peer = md_stream_connect_tls("127.0.0.1", port, 5000, &tls)};
    if (!p.peer) abort();
    MdSessionAccept a = {.session_id = "negotiated-id", .granted = MD_CAP_VIDEO,
                         .tree_format = MD_TREE_FORMAT_COMPACT};
    snprintf(a.stream_token, sizeof(a.stream_token), "%s", token);
    send_proof(p, &a);
    ack(p, MD_CAP_VIDEO);
    MD_CHECK(!md_stream_start_liveness(p.peer));
    unsigned frames = 0, pings = 0;
    uint32_t next_seq = 0, tx_seq = 1;
    bool pong = false;
    int64_t last_keepalive = md_now_ms();
    while (!pong && next_seq < 32) {
        MdPacketHeader hdr;
        uint8_t *body = NULL;
        int rc = md_stream_recv(p.peer, &hdr, &body, 250);
        if (rc == 1) {
            int64_t now = md_now_ms();
            if (now - last_keepalive >= 1000) {
                MD_CHECK(!md_stream_send_progress(p.peer, MD_PKT_PONG, tx_seq++, NULL, 0));
                last_keepalive = now;
            }
            continue;
        }
        if (rc) fprintf(stderr, "slow-link peer: recv rc=%d after %u complete frames (receive silence=%s)\n",
                        rc, frames, md_stream_silence_expired(p.peer) ? "expired" : "not expired");
        MD_CHECK(rc == 0);
        if (rc) break;
        MD_CHECK(hdr.sequence == next_seq++);
        if (hdr.type == MD_PKT_VIDEO_FRAME) {
            if (frames == 1) MD_CHECK(pings > 0); /* control was delivered before the second frame */
            frames++;
            MD_CHECK(frames <= 2 && hdr.payload_len == SLOW_FRAME_BYTES);
            size_t i = 0;
            while (i < hdr.payload_len && body[i] == frames) i++;
            MD_CHECK(i == SLOW_FRAME_BYTES);
            if (frames == 2 || getenv("MD_ROUTE_WRITE_OUTAGE"))
                MD_CHECK(!md_stream_send_progress(p.peer, MD_PKT_PING, tx_seq++, NULL, 0));
        } else if (hdr.type == MD_PKT_PING) {
            pings++;
            MD_CHECK(!hdr.payload_len && !md_stream_send_progress(p.peer, MD_PKT_PONG, tx_seq++, NULL, 0));
        } else {
            MD_CHECK(hdr.type == MD_PKT_PONG && !hdr.payload_len && frames == 2);
            pong = true;
        }
        free(body);
    }
    MD_CHECK(!md_stream_silence_expired(p.peer));
    MD_CHECK(frames == 2 && pings > 0 && pong && md_stream_is_connected(p.peer));
    md_stream_destroy(p.peer);
}

#include "clipboard_files_loopback.inc"
#include "viewer_files_loopback.inc"

int main(int argc, char **argv) {
#ifndef _WIN32
    if (argc > 3 && (!strcmp(argv[1], "--cohost-fixture") || !strcmp(argv[1], "--no-a11y-fixture"))) {
        cohost_fixture = fake_output_capture = true;
        a11y_unavailable = !strcmp(argv[1], "--no-a11y-fixture");
        capture_failure_fd = atoi(argv[2]);
        return md_host_main_not_run(argc - 2, argv + 2);
    }
#ifdef HAVE_PTY_POSIX
    /* The PTY launcher re-executes this binary as its supervisor. */
    if (argc > 1 && !strcmp(argv[1], "--internal-pty-supervisor"))
        return md_host_main_not_run(argc, argv);
#endif
    if (argc > 2 && !strcmp(argv[1], "--stream-fixture")) {
        stream_fixture = fake_output_capture = true;
        const char *size = getenv("MD_STREAM_FIXTURE_SIZE");
        if (size) {
            char tail;
            MD_CHECK(sscanf(size, "%ux%u%c", &stream_fixture_w, &stream_fixture_h, &tail) == 2 &&
                     stream_fixture_w >= 320 && stream_fixture_w <= 2560 &&
                     stream_fixture_h >= 240 && stream_fixture_h <= 1440);
        }
        stream_fixture_static = getenv("MD_STREAM_FIXTURE_STATIC") != NULL;
        return md_host_main_not_run(argc - 1, argv + 1);
    }
    if (argc > 2 && !strcmp(argv[1], "--consent-host-fixture")) {
        fake_output_capture = consent_fixture = true;
        return md_host_main_not_run(argc - 1, argv + 1);
    }
#endif
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
#if defined(MD_HAVE_HOST_AUDIO) && defined(MD_HAVE_CLIENT_AUDIO) && !defined(_WIN32)
    if (argc == 2 && !strcmp(argv[1], "--audio-av-route")) return test_audio_av_route();
#endif
    if (argc == 3 && !strcmp(argv[1], "--slow-host")) {
        test_slow_host((MdSocket)atoi(argv[2]));
        return md_test_report();
    }
    if (argc == 5 && !strcmp(argv[1], "--slow-peer")) {
        test_slow_peer((uint16_t)atoi(argv[2]), argv[3], argv[4]);
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--file-writer-throughput")) {
        test_file_writer_throughput();
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--file-adapters")) {
        test_file_adapters();
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--saturated-send")) {
        test_saturated_send();
        return md_test_report();
    }
    if (argc == 3 && !strcmp(argv[1], "--rebind-fixture")) {
        test_relay_rebind(argv[2]);
        return md_test_report();
    }
    if (argc == 3 && !strcmp(argv[1], "--early-accept-fixture")) {
        hist_early_accept = true;
        hist_session(argv[2], "pre-eose", 0, 0, false);
        return md_test_report();
    }
    if (argc == 4 && !strcmp(argv[1], "--nip5f-fixture")) {
        hist_nip5f_socket = argv[3];
        hist_session(argv[2], "nip5f-quoted-seal", 0, 0, false);
        return md_test_report();
    }
    if (argc == 5 && !strcmp(argv[1], "--local-deny-fixture")) {
        test_local_deny(argv[2],argv[3],argv[4]);
        return md_test_report();
    }
    if (argc == 3 && !strcmp(argv[1], "--projection-fixture")) {
        test_relay_projection(argv[2]);
        return md_test_report();
    }
    if ((argc == 4 || argc == 5 || (argc == 6 && !strcmp(argv[5], "locked"))) &&
        !strcmp(argv[1], "--grant-fixture")) {
        test_relay_grant(argv[2], (uint32_t)strtoul(argv[3], NULL, 10), argc >= 5 ? argv[4] : NULL,
                         argc == 6);
        return md_test_report();
    }
    if (argc == 5 && !strcmp(argv[1], "--inbox-reply-fixture")) {
#ifdef MD_TEST_INBOX_LOOPBACK
        md_test_inbox_loopback = true;
#endif
        test_inbox_reply(argv[2], argv[3], argv[4]);
        return md_test_report();
    }
    if (argc == 4 && !strcmp(argv[1], "--two-relay-fixture")) {
        test_two_relay_upgrade(argv[2], argv[3]);
        return md_test_report();
    }
    if (argc == 3 && !strcmp(argv[1], "--history-fixture")) {
        test_relay_history(argv[2]);
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--clipboard-files")) {
        test_clipboard_files_loopback();
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--viewer-files")) {
        test_viewer_files_loopback();
        return md_test_report();
    }
    test_host_service_owners();
    test_mcp_capture_failure_keeps_a11y();
#ifndef _WIN32
    test_mcp_without_a11y();
#endif
    test_quality_admission_deadline();
    test_quality_rollback();
#ifndef _WIN32
    test_file_adapters();
#endif
    test_encoder_epoch();
    test_feature_state_flood();
    test_feature_projection();
    test_legacy_feature_stream();
    test_feature_dispatch();
    test_shell_availability_and_late_start();
    test_shell_stop_reclaims_queued_terminal();
#ifdef MD_HAVE_SCREENSHOT
    test_screenshot_transfer();
    test_screenshot_local_stop();
#endif
    test_local_stream_stop();
#ifdef MD_HAVE_HOST_AUDIO
    test_audio_live_stream();
#endif
    test_quality_rebind();
    test_clipboard_dispatch();
    test_monitor_switch();
    test_quality_control();
    test_capture_admission();
    test_idle_capture_rebind();
    test_request_gate();
    test_rearm_request();
    test_agent_replacement_failure();
    test_candidate_and_second_client(); test_unbound_dispatch(); test_bad_proofs();
    test_attended_tls_revocation();
    test_input_edges();
    test_input_grant_teardown();
    test_legacy_tls_refusal();
    test_denied_capabilities(); test_late_publication(); test_expiry_and_strict_json();
    return md_test_report();
}
