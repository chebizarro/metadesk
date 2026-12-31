#include "host_computer.h"
#include "local_computer.h"
#include "mcp_context_fixture.h"
#include "mcp_tools.h"
#include "mcp_stdio.h"
#include "mcp_resources.h"
#include "md_mcp_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define COMPUTER "metadesk_computer"

typedef struct { char type; int a, b; uint64_t ns; } Edge;
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t n;
    Edge edges[80];
    bool fail_down, fail_scroll;
    atomic_bool fail_up;
    bool native_cursor;
    unsigned click_series;
    int series_button;
    double cursor_x, cursor_y;
} Recorder;
typedef struct {
    Recorder recorder;
    HostCaptureOwner *capture;
    HostScreenshotService *screenshots;
    HostComputer *computer;
    MdMcpServer *server;
    MdMcpToolCtx tools;
    MdInput input;
    atomic_uint live;
    atomic_int elapsed_ms;
    atomic_bool freeze_clock;
    int64_t pinned_ms;
} Fixture;

static int record(MdInput *input, char type, int a, int b)
{
    Recorder *r = input->backend_data;
    pthread_mutex_lock(&r->mu);
    if (r->n == sizeof(r->edges) / sizeof(r->edges[0])) abort();
    r->edges[r->n++] = (Edge){type, a, b, md_monotonic_ns()};
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return type == 'b' && (b ? r->fail_down : atomic_load(&r->fail_up)) ? -1 : 0;
}

static int move(MdInput *i, int x, int y) { return record(i, 'm', x, y); }
static int button(MdInput *i, int b, int down) { return record(i, 'b', b, down); }
static int key(MdInput *i, uint32_t k, int down) { return record(i, 'k', (int)k, down); }
static int wheel(MdInput *i, int x, int y)
{
    record(i, 's', x, y);
    return ((Recorder *)i->backend_data)->fail_scroll ? -1 : 0;
}
static void begin_click_series(MdInput *i, int button_id)
{
    Recorder *r = i->backend_data;
    r->click_series++;
    r->series_button = button_id;
}

static bool cursor_position(MdInput *i, double *x, double *y)
{
    Recorder *r = i->backend_data;
    if (!r->native_cursor) return false;
    *x = r->cursor_x;
    *y = r->cursor_y;
    return true;
}
static int64_t clock_ms(void *p)
{
    Fixture *f = p;
    return atomic_load(&f->freeze_clock) ? f->pinned_ms : md_now_ms() + atomic_load(&f->elapsed_ms);
}
static uint64_t geometry(void *p) { return host_screenshot_service_generation(((Fixture *)p)->screenshots); }
static uint32_t ready(void *p) { return geometry(p) ? MD_FEATURE_SCREENSHOT : 0; }
static uint32_t grants(const char *key_id, uint32_t caps, void *p)
{
    (void)key_id;
    return (caps & MD_CAP_AGENT) ? atomic_load(&((Fixture *)p)->live) : 0;
}
static void revoke_computer(void *p, MdMcpContext *context, const MdMcpCaller *owner,
    uint32_t features, MdMcpLiveFeatures lookup, void *data)
{
    (void)context;
    if (features & MD_FEATURE_SCREENSHOT) host_computer_revoke(((Fixture *)p)->computer, owner, lookup, data);
}
static MdMcpOutcome computer(void *p, const MdMcpCaller *caller, const MdComputerArgs *a,
    MdA11ySnapshot *snapshot)
{
    return host_computer_call(((Fixture *)p)->computer, caller, a, snapshot);
}

static const MdMcpHostProviders providers = {
    .ready = ready, .screenshot_geometry = geometry, .revoke = revoke_computer, .computer = computer,
};
static const MdMcpCaller stdio = {.provenance = MD_MCP_STDIO, .connection = 11,
    .caps = MD_CAP_AGENT | MD_CAP_INPUT};
static const MdMcpCaller live = {.provenance = MD_MCP_LIVE_NIP98,
    .caps = MD_CAP_AGENT | MD_CAP_INPUT,
    .pubkey = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};

static void init_with_source(Fixture *f, MdA11ySnapshot *snapshot, const char *output)
{
    memset(f, 0, sizeof(*f));
    atomic_init(&f->live, MD_FEATURE_SCREENSHOT);
    atomic_init(&f->elapsed_ms, 0);
    atomic_init(&f->freeze_clock, false);
    atomic_init(&f->recorder.fail_up, false);
    if (pthread_mutex_init(&f->recorder.mu, NULL) || md_cond_init_monotonic(&f->recorder.cv)) abort();
    static const MdInputBackend backend = {.mouse_move = move, .mouse_button = button,
        .key_event = key, .mouse_scroll = wheel, .cursor_position = cursor_position,
        .begin_click_series = begin_click_series};
    f->input = (MdInput){.vtable = &backend, .ready = true, .backend_data = &f->recorder};
    f->capture = host_capture_owner_create_bounded(&(MdCaptureConfig){.output = output});
    HostCaptureFrame first;
    if (!f->capture || host_capture_owner_arm(f->capture, 0, &first)) abort();
    f->screenshots = host_screenshot_service_create(f->capture);
    f->computer = host_computer_create(f->screenshots, f->capture, &f->input, NULL);
    MdMcpContextConfig c = {.enabled = MD_FEATURE_SCREENSHOT, .stdio = MD_FEATURE_SCREENSHOT,
        .providers = &providers, .provider_context = f, .live_features = grants, .live_data = f,
        .now_ms = clock_ms, .clock_data = f};
    f->server = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &c,
        .write_fn = context_fixture_discard});
    if (!f->computer || !f->server) abort();
    MD_CHECK(md_mcp_register_computer(f->server, &f->tools) == 0);
    MD_CHECK(md_mcp_server_tool_count(f->server) == 0); /* not opted in */
    f->tools = (MdMcpToolCtx){.host_providers = &providers, .host_provider_context = f,
        .snapshot = snapshot};
    if (md_mcp_register_computer(f->server, &f->tools)) abort();
    md_test_mcp_handshake(f->server);
}

static void init_with_snapshot(Fixture *f, MdA11ySnapshot *snapshot)
{
    init_with_source(f, snapshot, "near-cap-static");
}

static void init(Fixture *f) { init_with_snapshot(f, NULL); }

static void fini(Fixture *f)
{
    md_mcp_server_destroy(f->server);
    host_computer_destroy(f->computer);
    host_screenshot_service_destroy(f->screenshots);
    host_capture_owner_destroy(f->capture);
    pthread_cond_destroy(&f->recorder.cv);
    pthread_mutex_destroy(&f->recorder.mu);
}

static MdMcpReply queue(Fixture *f, MdMcpCaller caller, const char *args)
{
    char wire[512];
    snprintf(wire, sizeof(wire), "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"" COMPUTER "\",\"arguments\":%s}}", args);
    MdMcpReply reply = {0};
    if (md_mcp_server_handle_caller(f->server, wire, strlen(wire), NULL, NULL, caller, &reply) || !reply.prefix)
        abort();
    return reply;
}

static cJSON *finish(MdMcpReply *reply, bool delivered)
{
    bool guarded = false;
    char *wire = md_mcp_reply_render(reply, &guarded);
    cJSON *json = cJSON_Parse(wire);
    free(wire);
    if (guarded && delivered) md_mcp_reply_delivered(reply);
    md_mcp_reply_clear(reply);
    if (!json) abort();
    return json;
}

static cJSON *call(Fixture *f, MdMcpCaller caller, const char *args)
{
    MdMcpReply reply = queue(f, caller, args);
    return finish(&reply, true);
}

static void expect_code(cJSON *json, const char *code)
{
    cJSON *meta = context_fixture_meta(json);
    MD_CHECK(context_meta_is(meta, "code", code));
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "isError")));
    cJSON_Delete(meta);
    cJSON_Delete(json);
}

static void picture(cJSON *json, char id[64])
{
    cJSON *r = cJSON_GetObjectItem(json, "result");
    cJSON *meta = context_fixture_meta(json);
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "screenshot_id"));
    if (!text || strlen(text) >= 64) abort();
    strcpy(id, text);
    MD_CHECK(context_meta_is(meta, "state", "ready"));
    MD_CHECK(!cJSON_GetObjectItem(meta, "handle"));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "width")) == 317);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "height")) == 320);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(meta, "coordinate_reference")));
    const cJSON *scale = cJSON_GetObjectItem(meta, "scale");
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(scale, "x")) == 317.0 / 1310.0);
    const cJSON *image = cJSON_GetArrayItem(cJSON_GetObjectItem(r, "content"), 1);
    MD_CHECK(context_meta_is(image, "type", "image") && context_meta_is(image, "mimeType", "image/png"));
    MD_CHECK(cJSON_IsString(cJSON_GetObjectItem(image, "data")));
    cJSON_Delete(meta);
    cJSON_Delete(json);
}

static void expect_edge(Recorder *r, size_t index, char type, int a, int b)
{
    pthread_mutex_lock(&r->mu);
    MD_CHECK(index < r->n && r->edges[index].type == type && r->edges[index].a == a && r->edges[index].b == b);
    pthread_mutex_unlock(&r->mu);
}

static void await_edges(Recorder *r, size_t n)
{
    pthread_mutex_lock(&r->mu);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(3000000000);
    while (r->n < n) if (md_cond_timedwait_until(&r->cv, &r->mu, deadline)) abort();
    pthread_mutex_unlock(&r->mu);
}

static void test_computer(void)
{
    Fixture f;
    init(&f);
    const char *screenshot = "{\"action\":\"screenshot\",\"max_long_edge\":320}";
    MdMcpCaller other = stdio;
    other.connection++;
    MdMcpCaller untrusted = stdio;
    untrusted.provenance = MD_MCP_BEARER;
    expect_code(call(&f, untrusted, screenshot), "denied");
    untrusted = live;
    untrusted.caps = MD_CAP_AGENT;
    expect_code(call(&f, untrusted, screenshot), "denied");
    atomic_store(&f.live, 0);
    expect_code(call(&f, live, screenshot), "denied");

    char id[64], args[400], replaced[64];
    MdMcpReply not_sent = queue(&f, stdio, screenshot);
    picture(finish(&not_sent, false), id);
    snprintf(args, sizeof(args), "{\"action\":\"left_click\",\"screenshot_id\":\"%s\",\"coordinate\":[0,0]}", id);
    expect_code(call(&f, stdio, args), "stale_geometry");
    picture(call(&f, stdio, screenshot), id);
    snprintf(args, sizeof(args), "{\"action\":\"left_click\",\"screenshot_id\":\"%s\",\"coordinate\":[0,0]}", id);
    expect_code(call(&f, other, args), "stale_geometry");
    picture(call(&f, stdio, screenshot), replaced);
    MD_CHECK(strcmp(id, replaced));
    expect_code(call(&f, stdio, args), "stale_geometry");
    MD_CHECK(f.recorder.n == 0);

    snprintf(args, sizeof(args), "{\"action\":\"left_click_drag\",\"screenshot_id\":\"%s\","
        "\"path\":[[0,0],[317,319]],\"screenshot_after\":false}", replaced);
    expect_code(call(&f, stdio, args), "invalid_args");
    MD_CHECK(f.recorder.n == 0);
    snprintf(args, sizeof(args), "{\"action\":\"left_click_drag\",\"screenshot_id\":\"%s\","
        "\"path\":[[0,0],[999,999]],\"coordinate_space\":\"normalized_1000\",\"screenshot_after\":false}", replaced);
    cJSON *res = call(&f, stdio, args), *meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "injection", "submitted") && context_meta_is(meta, "effect", "unverified"));
    MD_CHECK(!cJSON_GetObjectItem(meta, "screenshot_id"));
    cJSON_Delete(meta);
    cJSON_Delete(res);
    expect_edge(&f.recorder, 0, 'm', 2, 2);
    expect_edge(&f.recorder, 1, 'b', MD_MOUSE_LEFT, 1);
    expect_edge(&f.recorder, 2, 'm', 1307, 1317);
    expect_edge(&f.recorder, 3, 'b', MD_MOUSE_LEFT, 0);
    MD_CHECK(host_screenshot_service_reserve(f.screenshots) == MD_MCP_OK);
    snprintf(args, sizeof(args), "{\"action\":\"scroll\",\"screenshot_id\":\"%s\","
        "\"coordinate\":[0,0],\"scroll_direction\":\"down\",\"scroll_amount\":3,\"max_long_edge\":320}", replaced);
    expect_code(call(&f, stdio, args), "busy");
    MD_CHECK(f.recorder.n == 4);
    host_screenshot_service_release(f.screenshots);
    res = call(&f, stdio, args);
    meta = context_fixture_meta(res);
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItem(meta, "fresh"))); /* damage-idle fallback */
    MD_CHECK(context_meta_is(meta, "injection", "submitted"));
    cJSON_Delete(meta);
    picture(res, id);
    expect_edge(&f.recorder, 4, 'm', 2, 2);
    expect_edge(&f.recorder, 5, 's', 0, -3);

    snprintf(args, sizeof(args), "{\"action\":\"left_click\",\"screenshot_id\":\"%s\",\"coordinate\":[0,0],\"screenshot_after\":false}", id);
    f.recorder.fail_down = true;
    res = call(&f, stdio, args);
    meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "injection", "possibly_partial"));
    cJSON_Delete(meta);
    expect_code(res, "io_error");
    expect_edge(&f.recorder, 8, 'b', MD_MOUSE_LEFT, 0);
    f.recorder.fail_down = false;

    snprintf(args, sizeof(args), "{\"action\":\"left_mouse_down\",\"screenshot_id\":\"%s\",\"coordinate\":[0,0],\"screenshot_after\":false}", id);
    cJSON_Delete(call(&f, stdio, args));
    expect_edge(&f.recorder, 10, 'b', MD_MOUSE_LEFT, 1);
    MdMcpCaller disconnect = stdio;
    disconnect.context = md_mcp_server_context(f.server);
    md_mcp_caller_disconnect(&disconnect);
    await_edges(&f.recorder, 12);
    expect_edge(&f.recorder, 11, 'b', MD_MOUSE_LEFT, 0);
    MD_CHECK(!f.input.held_buttons[MD_MOUSE_LEFT]);
    fini(&f);
}

static void check_cursor(Fixture *f, MdMcpCaller caller, const char *id, const char *source, int x, int y)
{
    cJSON *res = call(f, caller, "{\"action\":\"cursor_position\"}");
    cJSON *meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "source", source));
    MD_CHECK(context_meta_is(meta, "screenshot_id", id));
    MD_CHECK(context_meta_is(meta, "injection", "none"));
    MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "result"), "content")) == 1);
    cJSON *coord = cJSON_GetObjectItem(meta, "coordinate");
    if (x >= 0) {
        MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(meta, "in_bounds")));
        MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(coord, 0)) == x);
        MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(coord, 1)) == y);
    } else {
        MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItem(meta, "in_bounds")) && cJSON_IsNull(coord));
    }
    cJSON_Delete(meta);
    cJSON_Delete(res);
}

static void test_click_series_and_cursor(void)
{
    Fixture f;
    init(&f);
    const char *shot = "{\"action\":\"screenshot\",\"max_long_edge\":320}";
    const char *cursor = "{\"action\":\"cursor_position\"}";
    char id[64], args[256];
    expect_code(call(&f, stdio, cursor), "stale_geometry");
    picture(call(&f, stdio, shot), id);
    expect_code(call(&f, stdio, cursor), "unavailable");
    snprintf(args, sizeof(args), "{\"action\":\"cursor_position\",\"screenshot_id\":\"%s\"}", id);
    expect_code(call(&f, stdio, args), "invalid_args");
    expect_code(call(&f, stdio, "{\"action\":\"cursor_position\",\"coordinate\":[0,0]}"), "invalid_args");
    expect_code(call(&f, stdio, "{\"action\":\"cursor_position\",\"target_id\":\"1\"}"), "invalid_args");
    size_t offset = 0;
    for (unsigned count = 2; count <= 3; count++) {
        snprintf(args, sizeof(args), "{\"action\":\"%s_click\",\"screenshot_id\":\"%s\","
            "\"coordinate\":[0,0],\"key_modifiers\":[\"ctrl\"],\"screenshot_after\":false}",
            count == 2 ? "double" : "triple", id);
        cJSON *res = call(&f, stdio, args), *meta = context_fixture_meta(res);
        MD_CHECK(context_meta_is(meta, "injection", "submitted"));
        cJSON_Delete(meta);
        cJSON_Delete(res);
        int ctrl = (int)md_input_keysym_from_name("ctrl");
        expect_edge(&f.recorder, offset++, 'k', ctrl, 1);
        for (unsigned i = 0; i < count; i++, offset += 3) {
            expect_edge(&f.recorder, offset, 'm', 2, 2);
            expect_edge(&f.recorder, offset + 1, 'b', MD_MOUSE_LEFT, 1);
            expect_edge(&f.recorder, offset + 2, 'b', MD_MOUSE_LEFT, 0);
            if (i) {
                uint64_t elapsed = f.recorder.edges[offset + 1].ns - f.recorder.edges[offset - 2].ns;
                MD_CHECK(elapsed > 0 && elapsed < UINT64_C(250000000));
#ifndef _WIN32
                MD_CHECK(elapsed >= (2 * MD_INPUT_EVENT_SETTLE_MS - 1) * UINT64_C(1000000));
#endif
            }
        }
        expect_edge(&f.recorder, offset++, 'k', ctrl, 0);
        MD_CHECK(f.recorder.n == offset);
    }
    check_cursor(&f, stdio, id, "last_injected", 0, 0);
    f.recorder.native_cursor = true;
    f.recorder.cursor_x = -332.5;
    f.recorder.cursor_y = 341;
    check_cursor(&f, stdio, id, "native", 158, 160);
    f.recorder.cursor_x = -661;
    check_cursor(&f, stdio, id, "native", -1, -1);
    f.recorder.native_cursor = false;
    picture(call(&f, stdio, shot), id);
    check_cursor(&f, stdio, id, "last_injected", 0, 0);
    MdMcpCaller other = stdio;
    other.connection++;
    picture(call(&f, other, shot), id);
    expect_code(call(&f, other, cursor), "unavailable");
    MD_CHECK(f.recorder.n == offset);
    fini(&f);
}

static void test_modified_scroll(void)
{
    Fixture f;
    init(&f);
    char id[64], args[320];
    picture(call(&f, stdio, "{\"action\":\"screenshot\",\"max_long_edge\":320}"), id);
    const char *invalid[] = {"\"ctrl\",\"lctrl\"", "\"shift\",\"a\"",
        "\"ctrl\",\"shift\",\"alt\",\"super\",\"rshift\""};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        snprintf(args, sizeof(args), "{\"action\":\"scroll\",\"screenshot_id\":\"%s\","
            "\"coordinate\":[0,0],\"dx\":1,\"dy\":-2,\"key_modifiers\":[%s]}", id, invalid[i]);
        expect_code(call(&f, stdio, args), "invalid_args");
    }
    MD_CHECK(f.recorder.n == 0);
    snprintf(args, sizeof(args), "{\"action\":\"scroll\",\"screenshot_id\":\"%s\","
        "\"coordinate\":[0,0],\"dx\":1,\"dy\":-2,\"screenshot_after\":false,"
        "\"key_modifiers\":[\"ctrl\",\"rshift\",\"lalt\",\"rsuper\"]}", id);
    cJSON *res = call(&f, stdio, args), *meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "injection", "submitted"));
    cJSON_Delete(meta);
    cJSON_Delete(res);
    const char *keys[] = {"ctrl", "rshift", "lalt", "rsuper"};
    expect_edge(&f.recorder, 0, 'm', 2, 2);
    expect_edge(&f.recorder, 5, 's', 1, -2);
    for (size_t i = 0; i < 4; i++) {
        int key_id = (int)md_input_keysym_from_name(keys[i]);
        expect_edge(&f.recorder, 1 + i, 'k', key_id, 1);
        expect_edge(&f.recorder, 9 - i, 'k', key_id, 0);
    }
    MD_CHECK(f.recorder.n == 10);

    f.recorder.fail_scroll = true;
    snprintf(args, sizeof(args), "{\"action\":\"scroll\",\"screenshot_id\":\"%s\","
        "\"coordinate\":[0,0],\"scroll_direction\":\"left\",\"scroll_amount\":3,"
        "\"screenshot_after\":false,\"key_modifiers\":[\"shift\"]}", id);
    expect_code(call(&f, stdio, args), "io_error");
    int shift = (int)md_input_keysym_from_name("shift");
    expect_edge(&f.recorder, 10, 'm', 2, 2);
    expect_edge(&f.recorder, 11, 'k', shift, 1);
    expect_edge(&f.recorder, 12, 's', -3, 0);
    expect_edge(&f.recorder, 13, 'k', shift, 0);
    MD_CHECK(f.recorder.n == 14);
    fini(&f);
}

static void test_key_interrupt(void)
{
    Fixture f;
    init(&f);
    MdMcpReply reply = queue(&f, stdio,
        "{\"action\":\"hold_key\",\"key\":\"ctrl\",\"duration_ms\":5000,\"screenshot_after\":false}");
    MD_CHECK(reply.outcome.deferred && !reply.outcome.handle[0]);
    await_edges(&f.recorder, 1);
    md_mcp_caller_disconnect(&reply.caller);
    await_edges(&f.recorder, 2);
    uint32_t ctrl = md_input_keysym_from_name("ctrl");
    expect_edge(&f.recorder, 0, 'k', (int)ctrl, 1);
    expect_edge(&f.recorder, 1, 'k', (int)ctrl, 0);
    expect_code(finish(&reply, true), "cancelled");
    MD_CHECK(!f.input.held_key_count);
    fini(&f);
}

static void test_delivery_and_failed_release(void)
{
    Fixture f;
    init(&f);
    MdMcpReply picture_reply = queue(&f, stdio, "{\"action\":\"screenshot\",\"max_long_edge\":320}");
    bool guarded = false;
    char *wire = md_mcp_reply_render(&picture_reply, &guarded);
    MD_CHECK(guarded);
    char id[64], args[256];
    picture(cJSON_Parse(wire), id);
    free(wire);
    snprintf(args, sizeof(args), "{\"action\":\"right_click\",\"screenshot_id\":\"%s\","
        "\"coordinate\":[0,0],\"screenshot_after\":false}", id);
    atomic_store(&f.recorder.fail_up, true);
    /* Naming a pending reference cannot inject. Its wait expires separately
     * from the budget available once the transport acknowledges delivery. */
    uint64_t began = md_monotonic_ns();
    expect_code(call(&f, stdio, args), "stale_geometry");
    MD_CHECK(md_monotonic_ns() - began < UINT64_C(1500000000)); /* not the old 2 s capture window */
    MD_CHECK(f.recorder.n == 0);
    /* The request naming the reference can reach dispatch before the
     * successful transport write is acknowledged back into the host. */
    MdMcpReply click = queue(&f, stdio, args);
    MD_CHECK(click.outcome.deferred);
    md_mcp_reply_delivered(&picture_reply);
    md_mcp_reply_clear(&picture_reply);
    expect_code(finish(&click, true), "io_error");
    MD_CHECK(f.recorder.n == 4); /* motion, press, two attempts at up */
    expect_edge(&f.recorder, 1, 'b', MD_MOUSE_RIGHT, 1);
    expect_code(call(&f, stdio, args), "input_release_failed");
    expect_edge(&f.recorder, 4, 'b', MD_MOUSE_RIGHT, 0);
    MD_CHECK(f.recorder.n == 5); /* exactly one recovery attempt, no replay */
    atomic_store(&f.recorder.fail_up, false);
    expect_code(call(&f, stdio, args), "input_recovered");
    expect_edge(&f.recorder, 5, 'b', MD_MOUSE_RIGHT, 0);
    MD_CHECK(f.recorder.n == 6 && !f.input.held_buttons[MD_MOUSE_RIGHT]);
    cJSON *res = call(&f, stdio, args), *meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "injection", "submitted"));
    expect_edge(&f.recorder, 7, 'b', MD_MOUSE_RIGHT, 1);
    expect_edge(&f.recorder, 8, 'b', MD_MOUSE_RIGHT, 0);
    cJSON_Delete(meta);
    cJSON_Delete(res);
    fini(&f);
}

static void test_coordinate_free_hold_and_viewer_takeover(void)
{
    Fixture f;
    init(&f);
    const char *down = "{\"action\":\"left_mouse_down\",\"screenshot_after\":false}";
    expect_code(call(&f, stdio, "{\"action\":\"left_mouse_down\",\"coordinate\":[0,0]}"), "invalid_args");
    cJSON *res = call(&f, stdio, down), *meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "injection", "submitted"));
    cJSON_Delete(meta);
    cJSON_Delete(res);
    expect_edge(&f.recorder, 0, 'b', MD_MOUSE_LEFT, 1);
    MD_CHECK(f.recorder.n == 1); /* no warp or required observation */

    host_computer_yield_input(f.computer); /* tests have no viewer thread */
    expect_edge(&f.recorder, 1, 'b', MD_MOUSE_LEFT, 0);
    expect_code(call(&f, stdio, down), "human_active");
    MdMcpCaller other = stdio;
    other.connection++;
    char id[64];
    picture(call(&f, other, "{\"action\":\"screenshot\",\"max_long_edge\":320}"), id);
    MD_CHECK(f.recorder.n == 2);
    fini(&f);

    init(&f);
    host_computer_yield_input(f.computer); /* activity with no agent edges must also pause */
    expect_code(call(&f, stdio, down), "human_active");
    MD_CHECK(f.recorder.n == 0);
    fini(&f);
}

static void test_hold_observation_failure_releases(void)
{
    Fixture f;
    init_with_source(&f, NULL, "over-cap-static");
    cJSON *res = call(&f, stdio, "{\"action\":\"left_mouse_down\",\"max_long_edge\":1568}");
    cJSON *meta = context_fixture_meta(res);
    MD_CHECK(context_meta_is(meta, "injection", "submitted"));
    MD_CHECK(context_meta_is(meta, "observation_code", "too_large"));
    cJSON_Delete(meta);
    expect_code(res, "too_large");
    await_edges(&f.recorder, 2);
    expect_edge(&f.recorder, 0, 'b', MD_MOUSE_LEFT, 1);
    expect_edge(&f.recorder, 1, 'b', MD_MOUSE_LEFT, 0);
    fini(&f);
}

#ifndef _WIN32
static void *run_stdio(void *p)
{
    MD_CHECK(md_mcp_stdio_run(p) == 0);
    return NULL;
}

static void test_stdio_eof_releases_key(void)
{
    Fixture f;
    init(&f);
    int in[2], out[2];
    if (pipe(in) || pipe(out)) abort();
    MdMcpStdio *transport = md_mcp_stdio_create(f.server, in[0], out[1]);
    pthread_t thread;
    if (!transport || pthread_create(&thread, NULL, run_stdio, transport)) abort();
    const char wire[] = "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"metadesk_computer\",\"arguments\":{\"action\":\"hold_key\","
        "\"key\":\"ctrl\",\"duration_ms\":5000,\"screenshot_after\":false}}}\n";
    if (write(in[1], wire, sizeof(wire) - 1) != sizeof(wire) - 1) abort();
    await_edges(&f.recorder, 1);
    close(in[1]);
    await_edges(&f.recorder, 2);
    expect_edge(&f.recorder, 1, 'k', (int)md_input_keysym_from_name("ctrl"), 0);
    pthread_join(thread, NULL);
    md_mcp_stdio_destroy(transport);
    close(in[0]); close(out[0]); close(out[1]);
    fini(&f);
}
#endif

typedef struct {
    MdA11yNode *root;
    bool covered;
    unsigned activations;
} Desktop;

static int get_tree(MdA11yCtx *ctx, MdA11yNode **out)
{
    *out = md_a11y_node_clone(((Desktop *)ctx->backend_data)->root, -1);
    return *out ? 0 : -1;
}

static char *hit_test(MdA11yCtx *ctx, int x, int y)
{
    Desktop *d = ctx->backend_data;
    return !d->covered && x == -650 && y == 21 ? strdup("target") : NULL;
}

static MdA11yActOutcome semantic(MdA11yCtx *ctx, const char *id, MdA11yVerb verb, MdA11yActResult *res)
{
    Desktop *d = ctx->backend_data;
    (void)res;
    if (strcmp(id, "target") || verb != MD_A11Y_VERB_CLICK) return MD_A11Y_ACT_REFUSED;
    d->activations++;
    return MD_A11Y_ACT_DONE;
}

static cJSON *observe(Fixture *f, const char *status, char id[64])
{
    cJSON *json = call(f, stdio, "{\"action\":\"observe\",\"max_long_edge\":320}");
    cJSON *meta = context_fixture_meta(json);
    MD_CHECK(context_meta_is(meta, "a11y_status", status));
    picture(json, id); /* also asserts second content block is an inline PNG */
    return meta;
}

typedef struct {
    Recorder *recorder;
    uint64_t ticket;
    bool allowed;
} LocalDesktop;

static bool local_ready(void *data) { (void)data; return true; }

static bool local_inspect(void *data, bool pointer, double x, double y, LocalComputerApp *app)
{
    LocalDesktop *local = data;
    if (!pointer || x != -650 || y != 21) return false;
    *app = (LocalComputerApp){.pid = 42};
    snprintf(app->app, sizeof(app->app), "%s", local->allowed ? "org.test.Allowed" : "org.test.Denied");
    return true;
}

static void local_display(void *data, LocalComputerState state, const char *app,
                          const char *summary, uint64_t ticket)
{
    LocalDesktop *local = data;
    if (state != LOCAL_CONFIRMING) return;
    MD_CHECK(!strcmp(summary, "Left click") && !strcmp(app, "org.test.Allowed"));
    pthread_mutex_lock(&local->recorder->mu);
    local->ticket = ticket;
    pthread_cond_signal(&local->recorder->cv);
    pthread_mutex_unlock(&local->recorder->mu);
}

static uint64_t confirmation_ticket(LocalDesktop *local)
{
    pthread_mutex_lock(&local->recorder->mu);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(2000000000);
    while (!local->ticket && md_cond_timedwait_until(&local->recorder->cv, &local->recorder->mu, deadline) != ETIMEDOUT) {}
    uint64_t ticket = local->ticket;
    local->ticket = 0;
    pthread_mutex_unlock(&local->recorder->mu);
    if (!ticket) abort();
    return ticket;
}

static void test_local_target(MdA11ySnapshot *snapshot, Desktop *d)
{
    Fixture f;
    init_with_snapshot(&f, snapshot);
    LocalDesktop local = {.recorder = &f.recorder};
    const LocalComputerCallbacks callbacks = {local_ready, local_ready, local_inspect, local_display};
    LocalComputer *policy = local_computer_create(&(LocalComputerApps){1, {"org.test.Allowed"}}, &callbacks, &local);
    if (!policy) abort();
    host_computer_set_local(f.computer, policy);
    local_computer_resume(policy);
    unsigned before = d->activations;
    char id[64], args[256];
    cJSON_Delete(observe(&f, "ok", id));
    snprintf(args, sizeof(args), "{\"action\":\"left_click\",\"screenshot_id\":\"%s\","
        "\"target_id\":\"1\",\"screenshot_after\":false}", id);
    expect_code(call(&f, stdio, args), "denied");
    MD_CHECK(!local.ticket && d->activations == before);

    local.allowed = true;
    MdMcpReply pending = queue(&f, stdio, args);
    uint64_t ticket = confirmation_ticket(&local);
    MD_CHECK(d->activations == before);
    d->covered = true; /* target stops being the hit while the user decides */
    local_computer_approve(policy, ticket);
    expect_code(finish(&pending, true), "stale_target");
    MD_CHECK(d->activations == before);
    d->covered = false;

    pending = queue(&f, stdio, args);
    ticket = confirmation_ticket(&local);
    local.allowed = false; /* inspect again at the semantic submission fence */
    local_computer_approve(policy, ticket);
    expect_code(finish(&pending, true), "cancelled");
    MD_CHECK(d->activations == before);
    fini(&f);
    local_computer_destroy(policy);

    init_with_snapshot(&f, snapshot);
    local = (LocalDesktop){.recorder = &f.recorder, .allowed = true};
    policy = local_computer_create(&(LocalComputerApps){1, {"org.test.Allowed"}}, &callbacks, &local);
    if (!policy) abort();
    host_computer_set_local(f.computer, policy);
    local_computer_resume(policy);
    cJSON_Delete(observe(&f, "ok", id));
    snprintf(args, sizeof(args), "{\"action\":\"left_click\",\"screenshot_id\":\"%s\","
        "\"target_id\":\"1\",\"screenshot_after\":false}", id);
    pending = queue(&f, stdio, args);
    local_computer_approve(policy, confirmation_ticket(&local));
    cJSON *result = finish(&pending, true);
    cJSON *meta = context_fixture_meta(result);
    MD_CHECK(context_meta_is(meta, "injection", "submitted"));
    MD_CHECK(d->activations == before + 1 && !f.recorder.n);
    cJSON_Delete(meta);
    cJSON_Delete(result);
    fini(&f);
    local_computer_destroy(policy);
}

static void test_observe(void)
{
    MdA11yNode items[54], *children[54];
    char item_ids[54][8];
    for (size_t i = 0; i < 54; i++) {
        snprintf(item_ids[i], sizeof(item_ids[i]), "n%u", (unsigned)i);
        items[i] = (MdA11yNode){.id = item_ids[i], .role = "button", .label = "On screen",
            .x = -10, .y = 660, .w = 20, .h = 20};
        children[i] = &items[i];
    }
    items[0].x = 100; /* off-screen, does not consume a mark */
    items[1].role = "label";
    items[2] = (MdA11yNode){.id = "target", .role = "button", .label = "Clipped",
        .x = -670, .y = 1, .w = 30, .h = 30};
    MdA11yNode root = {.id = "root", .role = "desktop", .children = children, .child_count = 54};
    Desktop d = {.root = &root};
    static const MdA11yBackend v = {.get_tree = get_tree, .hit_test = hit_test, .act = semantic};
    MdA11yCtx a11y = {.vtable = &v, .backend_data = &d};
    MdA11ySnapshot *snapshot = md_a11y_snapshot_create(&a11y);
    if (!snapshot) abort();
    Fixture f;
    init_with_snapshot(&f, snapshot);
    char id[64], move_args[256], click_args[256];
    cJSON *meta = observe(&f, "ok", id);
    cJSON *marks = cJSON_GetObjectItem(meta, "marks");
    MD_CHECK(cJSON_GetArraySize(marks) == 50);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(meta, "marks_truncated")));
    cJSON *first = cJSON_GetArrayItem(marks, 0);
    MD_CHECK(context_meta_is(first, "id", "1") && context_meta_is(first, "role", "button") &&
             context_meta_is(first, "name", "Clipped"));
    MD_CHECK(context_meta_is(cJSON_GetArrayItem(marks, 49), "id", "50"));
    cJSON *bbox = cJSON_GetObjectItem(first, "bbox");
    MD_CHECK(cJSON_GetArraySize(bbox) == 4);
    for (int i = 0; i < 4; i++) MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(bbox, i)) == (i < 2 ? 0 : 10));
    bbox = cJSON_GetObjectItem(cJSON_GetArrayItem(marks, 1), "bbox");
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(bbox, 2)) == 317);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(bbox, 3)) == 320);
    cJSON_Delete(meta);

    snprintf(move_args, sizeof(move_args), "{\"action\":\"mouse_move\",\"screenshot_id\":\"%s\","
        "\"target_id\":\"1\",\"screenshot_after\":false}", id);
    snprintf(click_args, sizeof(click_args), "{\"action\":\"left_click\",\"screenshot_id\":\"%s\","
        "\"target_id\":\"1\",\"screenshot_after\":false}", id);
    MdMcpCaller other = stdio;
    other.connection++;
    expect_code(call(&f, other, move_args), "stale_geometry");
    items[2].x++; /* raw bounds changed, even though the delivered bbox did not */
    expect_code(call(&f, stdio, click_args), "stale_target");
    items[2].x--;
    items[2].id = "new-id";
    expect_code(call(&f, stdio, move_args), "stale_target");
    items[2].id = "target";
    d.covered = true;
    expect_code(call(&f, stdio, move_args), "stale_target");
    MD_CHECK(f.recorder.n == 0 && d.activations == 0);
    d.covered = false;
    cJSON_Delete(call(&f, stdio, move_args));
    expect_edge(&f.recorder, 0, 'm', 20, 20);
    cJSON_Delete(call(&f, stdio, click_args));
    MD_CHECK(f.recorder.n == 1 && d.activations == 1); /* no HAL click replay */

    size_t offset = 1;
    for (unsigned count = 2; count <= 3; count++) {
        snprintf(click_args, sizeof(click_args), "{\"action\":\"%s_click\",\"screenshot_id\":\"%s\","
            "\"target_id\":\"1\",\"screenshot_after\":false}", count == 2 ? "double" : "triple", id);
        d.covered = true;
        expect_code(call(&f, stdio, click_args), "stale_target");
        MD_CHECK(f.recorder.n == offset && f.recorder.click_series == count - 2);
        d.covered = false;
        cJSON *res = call(&f, stdio, click_args);
        meta = context_fixture_meta(res);
        MD_CHECK(context_meta_is(meta, "injection", "submitted"));
        cJSON_Delete(meta);
        cJSON_Delete(res);
        MD_CHECK(f.recorder.click_series == count - 1 && f.recorder.series_button == MD_MOUSE_LEFT);
        for (unsigned i = 0; i < count; i++, offset += 3) {
            expect_edge(&f.recorder, offset, 'm', 20, 20);
            expect_edge(&f.recorder, offset + 1, 'b', MD_MOUSE_LEFT, 1);
            expect_edge(&f.recorder, offset + 2, 'b', MD_MOUSE_LEFT, 0);
        }
        MD_CHECK(f.recorder.n == offset && d.activations == 1);
    }
    check_cursor(&f, stdio, id, "last_injected", 4, 4);

    test_local_target(snapshot, &d);
    d.root = NULL; /* backend goes away; do not serve the old snapshot */
    meta = observe(&f, "unavailable", id);
    MD_CHECK(cJSON_IsArray(cJSON_GetObjectItem(meta, "marks")) && cJSON_GetArraySize(cJSON_GetObjectItem(meta, "marks")) == 0);
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItem(meta, "marks_truncated")));
    cJSON_Delete(meta);
    expect_code(call(&f, stdio, move_args), "stale_geometry");
    snprintf(move_args, sizeof(move_args), "{\"action\":\"mouse_move\",\"screenshot_id\":\"%s\","
        "\"target_id\":\"1\",\"screenshot_after\":false}", id);
    expect_code(call(&f, stdio, move_args), "stale_target");
    MD_CHECK(f.recorder.n == offset);
    check_cursor(&f, stdio, id, "last_injected", 4, 4);
    fini(&f);
    md_a11y_snapshot_destroy(snapshot);

    init(&f); /* no a11y context was ever available */
    meta = observe(&f, "unavailable", id);
    MD_CHECK(cJSON_IsArray(cJSON_GetObjectItem(meta, "marks")) && cJSON_GetArraySize(cJSON_GetObjectItem(meta, "marks")) == 0);
    cJSON_Delete(meta);
    fini(&f);
}

static MdMcpReply queue_resource(Fixture *f, MdMcpCaller caller, const char *uri)
{
    char wire[256];
    snprintf(wire, sizeof(wire), "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/read\","
        "\"params\":{\"uri\":\"%s\"}}", uri);
    MdMcpReply reply = {0};
    MD_CHECK(md_mcp_server_handle_caller(f->server, wire, strlen(wire), NULL, NULL, caller, &reply) == 0);
    MD_CHECK(reply.prefix);
    return reply;
}

static void expect_resource_denied(Fixture *f, MdMcpCaller caller, const char *uri)
{
    MdMcpReply read = queue_resource(f, caller, uri);
    cJSON *json = finish(&read, true);
    MD_CHECK(!cJSON_GetObjectItem(json, "result"));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(json, "error"), "code")) == -32002);
    cJSON_Delete(json);
}

static void expect_resource_png(Fixture *f, MdMcpCaller caller, const char *uri)
{
    MdMcpReply read = queue_resource(f, caller, uri);
    cJSON *json = finish(&read, true);
    const cJSON *contents = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "contents");
    const cJSON *blob = cJSON_GetArrayItem(contents, 0);
    const char *data = cJSON_GetStringValue(cJSON_GetObjectItem(blob, "blob"));
    MD_CHECK(cJSON_GetArraySize(contents) == 1);
    MD_CHECK(context_meta_is(blob, "uri", uri) && context_meta_is(blob, "mimeType", "image/png"));
    MD_CHECK(data && !strncmp(data, "iVBORw0KGgo", 11));
    cJSON_Delete(json);
}

static void link_fields(cJSON *json, char uri[100], char *id)
{
    const cJSON *content = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "content");
    const cJSON *link = cJSON_GetArrayItem(content, 1);
    MD_CHECK(cJSON_GetArraySize(content) == 2 && context_meta_is(link, "type", "resource_link"));
    MD_CHECK(context_meta_is(link, "mimeType", "image/png") && !cJSON_GetObjectItem(link, "data"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(link, "uri"));
    MD_CHECK(text && strlen(text) == sizeof(MD_MCP_URI_COMPUTER_IMAGE) - 1 + 32);
    if (!text || strlen(text) >= 100) {
        char *debug = cJSON_PrintUnformatted(json);
        fprintf(stderr, "Missing resource link: %.512s\n", debug ? debug : "(allocation failed)");
        cJSON_free(debug);
        abort();
    }
    strcpy(uri, text);
    cJSON *meta = context_fixture_meta(json);
    MD_CHECK(context_meta_is(meta, "state", "ready"));
    if (id) strcpy(id, cJSON_GetStringValue(cJSON_GetObjectItem(meta, "screenshot_id")));
    cJSON_Delete(meta);
    cJSON_Delete(json);
}

static void test_resource_links(void)
{
    Fixture f;
    init(&f);
    MdMcpContext *context = md_mcp_server_context(f.server);
    const char *capture = "{\"action\":\"screenshot\",\"max_long_edge\":320,\"image_delivery\":\"resource_link\"}";
    char first[100], second[100], third[100], fourth[100], id[64], args[512];
    f.pinned_ms = md_now_ms();
    atomic_store(&f.freeze_clock, true);
    MdMcpReply unsent = queue(&f, stdio, capture);
    link_fields(finish(&unsent, false), first, NULL);
    expect_resource_denied(&f, stdio, first); /* failed publication */
    link_fields(call(&f, stdio, capture), first, id);
    expect_resource_png(&f, stdio, first);
    MdMcpCaller other = stdio;
    other.connection++;
    expect_resource_denied(&f, other, first);
    expect_resource_denied(&f, live, first);
    snprintf(args, sizeof(args), "{\"action\":\"zoom\",\"screenshot_id\":\"%s\","
        "\"region\":[0,0,20,20],\"image_delivery\":\"resource_link\"}", id);
    link_fields(call(&f, stdio, args), second, NULL);
    expect_resource_png(&f, stdio, second);
    link_fields(call(&f, stdio, capture), third, NULL);
    expect_resource_denied(&f, stdio, first); /* bounded eviction */
    expect_resource_png(&f, stdio, second);
    link_fields(call(&f, stdio, capture), fourth, NULL);
    expect_resource_denied(&f, stdio, second); /* same clock tick still evicts oldest */
    expect_resource_png(&f, stdio, third);
    expect_resource_png(&f, stdio, fourth);
    atomic_store(&f.freeze_clock, false);
    atomic_store(&f.elapsed_ms, 30001);
    expect_resource_denied(&f, stdio, third); /* expiry is not renewed by reads */

    MdMcpCaller owner = stdio;
    owner.context = context;
    link_fields(call(&f, owner, capture), first, NULL);
    MdMcpReply staged = queue_resource(&f, owner, first);
    bool guarded = false;
    char *body = md_mcp_reply_render(&staged, &guarded);
    MD_CHECK(guarded && body && strstr(body, "iVBORw0KGgo"));
    free(body);
    md_mcp_caller_disconnect(&owner);
    MD_CHECK(!md_mcp_reply_can_deliver(&staged));
    cJSON *error = finish(&staged, false);
    MD_CHECK(cJSON_GetObjectItem(error, "error"));
    cJSON_Delete(error);
    expect_resource_denied(&f, owner, first);

    link_fields(call(&f, live, capture), first, NULL);
    expect_resource_png(&f, live, first);
    other = live;
    other.pubkey[0] = 'b';
    expect_resource_denied(&f, other, first);
    other = live;
    other.provenance = MD_MCP_STATIC_NPUB;
    expect_resource_denied(&f, other, first);
    atomic_store(&f.live, 0);
    md_mcp_context_project(context, grants, &f);
    expect_resource_denied(&f, live, first);
    atomic_store(&f.live, MD_FEATURE_SCREENSHOT);
    md_mcp_context_project(context, grants, &f);
    expect_resource_denied(&f, live, first); /* regrant cannot resurrect */
    owner = live;
    owner.context = context;
    link_fields(call(&f, live, capture), second, NULL);
    expect_resource_png(&f, live, second);
    md_mcp_caller_revoke_resources(&owner); /* logical HTTP disconnect */
    expect_resource_denied(&f, live, second);
    link_fields(call(&f, live, capture), third, NULL);
    md_mcp_context_invalidate(context, MD_FEATURE_SCREENSHOT);
    expect_resource_denied(&f, live, third);
    MD_CHECK(f.recorder.n == 0);
    fini(&f);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--resources")) {
        test_resource_links();
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--observe")) {
        test_observe();
        return md_test_report();
    }
#ifndef _WIN32
    test_stdio_eof_releases_key();
#endif
    test_click_series_and_cursor();
    test_delivery_and_failed_release();
    test_coordinate_free_hold_and_viewer_takeover();
    test_hold_observation_failure_releases();
    test_computer();
    test_key_interrupt();
    test_modified_scroll();
    return md_test_report();
}
