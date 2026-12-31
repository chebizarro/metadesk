#include "mcp_context_fixture.h"
#include "md_mcp_fixture.h"
#include "mcp_tools.h"
#include "mcp_capture.h"
#include "screenshot_service.h"
#include "screenshot_capture_fixture.h"

#include <openssl/evp.h>
#include <png.h>
#include <stdio.h>

#define START "metadesk_screenshot"
#define GET "metadesk_screenshot_get"
#define CANCEL "metadesk_capability_cancel"

typedef struct {
    HostCaptureOwner *owner;
    HostMcpCapture pump;
    HostScreenshotService *service;
    HostServices services;
    MdHostAccess access;
    MdMcpToolCtx tools;
    MdMcpServer *server;
    MdMcpContext *runtime;
    ContextGate gate;
    pthread_t dispatcher;
    unsigned block_at, checks;
    atomic_uint live;
    atomic_int_fast64_t now;
} Fixture;

static uint32_t grant(const char *key, uint32_t caps, void *data)
{
    (void)key;
    Fixture *f = data;
    if (f->block_at && !pthread_equal(pthread_self(), f->dispatcher) && ++f->checks == f->block_at) {
        pthread_mutex_lock(&f->gate.mu);
        ++f->gate.entered;
        pthread_cond_broadcast(&f->gate.cv);
        while (!f->gate.release) pthread_cond_wait(&f->gate.cv, &f->gate.mu);
        pthread_mutex_unlock(&f->gate.mu);
    }
    return caps == MD_CAP_AGENT ? atomic_load(&f->live) : 0;
}

static int64_t clock_ms(void *data) { return atomic_load(&((Fixture *)data)->now); }

typedef enum {
    OWNER_BOUNDED, /* bounded owner armed directly; the test drives it */
    OWNER_MCP,     /* standalone MCP: bounded owner fed by the real 5 fps pump */
    OWNER_COHOST,  /* co-host: unbounded stream owner; the test is its worker */
} OwnerMode;

static void fixture_setup(Fixture *f, const char *source, bool enabled, OwnerMode mode)
{
    memset(f, 0, sizeof(*f));
    atomic_init(&f->now, md_now_ms());
    atomic_init(&f->live, MD_FEATURE_SCREENSHOT);
    f->dispatcher = pthread_self();
    MdCaptureConfig cfg = { .output = source };
    if (mode == OWNER_MCP) {
        if (host_mcp_capture_arm(&f->pump, &f->owner, true, MD_FEATURE_SCREENSHOT, &cfg)) abort();
    } else {
        f->owner = mode == OWNER_COHOST ? host_capture_owner_create(&cfg) :
            host_capture_owner_create_bounded(&cfg);
        HostCaptureFrame frame;
        if (host_capture_owner_arm(f->owner, 0, &frame)) abort();
    }
    static const MdCapabilityPolicy policy = {.enabled = MD_FEATURE_SCREENSHOT};
    if (md_host_access_init(&f->access) || !host_services_init(&f->services, &policy)) abort();
    f->services.capture = f->owner;
    host_services_bind_status(&f->services, &f->access);
    f->services.screenshot = host_screenshot_service_slot(&f->services);
    f->service = f->services.screenshot.instance;
    host_services_status_arm(&f->services, MD_FEATURE_SCREENSHOT);
    if (!f->service) abort();
    f->tools = (MdMcpToolCtx){ .host_providers = &host_screenshot_providers,
        .host_provider_context = f->service };
    MdMcpContextConfig config = { .enabled = enabled ? MD_FEATURE_SCREENSHOT : 0,
        .stdio = MD_FEATURE_SCREENSHOT, .providers = &host_screenshot_providers,
        .provider_context = f->service, .live_features = grant, .live_data = f,
        .now_ms = clock_ms, .clock_data = f };
    f->server = md_mcp_server_create(&(MdMcpServerConfig){ .contextual = &config,
        .write_fn = context_fixture_discard });
    if (!f->server || md_mcp_register_screenshot_tools(f->server, &f->tools) ||
        md_mcp_register_media_cancel(f->server, MD_FEATURE_SCREENSHOT)) abort();
    md_test_mcp_handshake(f->server);
    f->runtime = md_mcp_server_context(f->server);
    host_services_set_mcp(&f->services, f->runtime);
}

static void fixture_init(Fixture *f, const char *source, bool enabled)
{
    fixture_setup(f, source, enabled, OWNER_BOUNDED);
}

static void fixture_destroy(Fixture *f)
{
    md_mcp_server_destroy(f->server);
    host_mcp_capture_stop(&f->pump);
    host_services_destroy(&f->services);
    md_host_access_destroy(&f->access);
}

static const MdMcpCaller stdio_caller = { .provenance = MD_MCP_STDIO, .caps = MD_CAP_AGENT, .connection = 1 };
static const MdMcpCaller live_caller = { .provenance = MD_MCP_LIVE_NIP98, .caps = MD_CAP_AGENT,
    .pubkey = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" };

static int save_reply(const char *wire, size_t len, void *data)
{
    *(cJSON **)data = cJSON_ParseWithLength(wire, len);
    return 0;
}

static cJSON *rpc(Fixture *f, MdMcpCaller caller, const char *method, const char *params)
{
    char req[512];
    snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":%s}", method, params);
    MdMcpReply queued = {0};
    cJSON *response = NULL;
    if (md_mcp_server_handle_caller(f->server, req, strlen(req), save_reply, &response, caller, &queued)) abort();
    if (queued.prefix) {
        char *wire = md_mcp_reply_render(&queued, NULL);
        response = cJSON_Parse(wire);
        free(wire);
    }
    md_mcp_reply_clear(&queued);
    if (!response) abort();
    return response;
}

static cJSON *call(Fixture *f, MdMcpCaller caller, const char *tool, const char *args)
{
    char params[400];
    snprintf(params, sizeof(params), "{\"name\":\"%s\",\"arguments\":%s}", tool, args);
    return rpc(f, caller, "tools/call", params);
}

static int listed(Fixture *f, MdMcpCaller caller)
{
    cJSON *response = rpc(f, caller, "tools/list", "{}");
    int n = cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "tools"));
    cJSON_Delete(response);
    return n;
}

static void expect(cJSON *response, const char *key, const char *value)
{
    cJSON *meta = context_fixture_meta(response);
    MD_CHECK(context_meta_is(meta, key, value));
    if (!strcmp(key, "code"))
        MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "isError")));
    cJSON_Delete(meta);
    cJSON_Delete(response);
}

static void begin(Fixture *f, MdMcpCaller caller, const char *args, char handle[33])
{
    cJSON *response = call(f, caller, START, args);
    cJSON *meta = context_fixture_meta(response);
    MD_CHECK(context_meta_is(meta, "state", "pending"));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "retry_after_ms")) == 100);
    const char *h = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "handle"));
    if (!h || strlen(h) != 32) abort();
    memcpy(handle, h, 33);
    cJSON_Delete(meta);
    cJSON_Delete(response);
}

static cJSON *handle_call(Fixture *f, MdMcpCaller caller, const char *tool, const char *handle)
{
    char args[96];
    snprintf(args, sizeof(args), "{\"handle\":\"%s\"%s}", handle,
             strcmp(tool, CANCEL) ? "" : ",\"feature\":\"screenshot\"");
    return call(f, caller, tool, args);
}

static MdMcpReply queue_get(Fixture *f, MdMcpCaller caller, const char *handle)
{
    char req[256];
    snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"" GET "\",\"arguments\":{\"handle\":\"%s\"}}}", handle);
    MdMcpReply reply = {0};
    if (md_mcp_server_handle_caller(f->server, req, strlen(req), NULL, NULL, caller, &reply)) abort();
    return reply;
}

static void idle(Fixture *f)
{
    if (!md_mcp_context_wait_idle(f->runtime, md_now_ms() + 3000)) abort();
}

static void pixel_check(cJSON *response, int width, int height, int x, int y)
{
    cJSON *meta = context_fixture_meta(response);
    MD_CHECK(context_meta_is(meta, "state", "ready"));
    MD_CHECK(context_meta_is(meta, "source", "current"));
    MD_CHECK(context_meta_is(meta, "geometry", "1"));
    MD_CHECK(cJSON_IsString(cJSON_GetObjectItem(meta, "capture_ns")));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "frame_seq")) == 17);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "width")) == width);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "height")) == height);
    const cJSON *rect = cJSON_GetObjectItem(meta, "region");
    int expected[] = {x, y, 2, 3};
    for (int i = 0; i < 4; ++i)
        MD_CHECK(cJSON_GetNumberValue(cJSON_GetArrayItem(rect, i)) == expected[i]);
    const cJSON *items = cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "content");
    const cJSON *image = cJSON_GetArrayItem(items, 1);
    MD_CHECK(context_meta_is(image, "type", "image"));
    MD_CHECK(context_meta_is(image, "mimeType", "image/png"));
    const char *encoded = cJSON_GetStringValue(cJSON_GetObjectItem(image, "data"));
    if (!encoded || strlen(encoded) >= 1024) abort();
    uint8_t png[1024], pixels[18];
    size_t n = strlen(encoded);
    int len = EVP_DecodeBlock(png, (const unsigned char *)encoded, (int)n);
    if (len < 0 || n < 4) abort();
    len -= (encoded[n-1] == '=') + (encoded[n-2] == '=');
    png_image decoded = { .version = PNG_IMAGE_VERSION };
    if (!png_image_begin_read_from_memory(&decoded, png, len)) abort();
    if (decoded.width != 2 || decoded.height != 3) abort();
    decoded.format = PNG_FORMAT_RGB;
    if (!png_image_finish_read(&decoded, NULL, pixels, 0, NULL)) abort();
    png_image_free(&decoded);
    for (int i = 0; i < 6; ++i) {
        MD_CHECK(pixels[3*i] == 169);
        MD_CHECK(pixels[3*i+1] == (uint8_t)(y + i/2));
        MD_CHECK(pixels[3*i+2] == (uint8_t)(x + i%2));
    }
    cJSON_Delete(meta);
    cJSON_Delete(response);
}

static void test_adapter(void)
{
    Fixture f;
    fixture_init(&f, NULL, false);
    MD_CHECK(!listed(&f, stdio_caller));
    expect(call(&f, stdio_caller, START, "{}"), "code", "denied");
    fixture_destroy(&f);

    fixture_init(&f, NULL, true);
    MD_CHECK(listed(&f, stdio_caller) == 3);
    MD_CHECK(listed(&f, live_caller) == 3);
    for (MdMcpProvenance p = MD_MCP_LOOPBACK; p <= MD_MCP_STATIC_NPUB; ++p) {
        MdMcpCaller legacy = { .provenance = p, .caps = MD_MCP_CALLER_ALL_CAPS };
        MD_CHECK(!listed(&f, legacy));
        expect(call(&f, legacy, START, "{}"), "code", "denied");
        expect(call(&f, legacy, GET, "{}"), "code", "denied");
        expect(call(&f, legacy, CANCEL, "{}"), "code", "denied");
    }
    const char *invalid[] = {"[]", "{\"Geometry\":\"1\"}", "{\"geometry\":\"1\",\"geometry\":\"2\"}",
        "{\"geometry\":\"18446744073709551616\"}", "{\"geometry\":1}", "{\"region\":[0,0,1,1]}",
        "{\"geometry\":\"1\",\"region\":[0,0,0,1]}", "{\"geometry\":\"1\",\"region\":[0,0,1.1,1]}"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        expect(call(&f, stdio_caller, START, invalid[i]), "code", "invalid_args");
    expect(call(&f, stdio_caller, GET, "{\"handle\":\"\"}"), "code", "invalid_args");
    expect(call(&f, stdio_caller, CANCEL, "{\"handle\":\"\",\"feature\":\"audio-record\"}"), "code", "invalid_args");
    char h[33], stale[33], bad[33];
    begin(&f, stdio_caller, "{\"geometry\":\"2\"}", stale);
    idle(&f);
    expect(handle_call(&f, stdio_caller, GET, stale), "code", "stale_geometry");
    begin(&f, stdio_caller, "{\"geometry\":\"1\",\"region\":[79,0,2,1]}", bad);
    idle(&f);
    expect(handle_call(&f, stdio_caller, GET, bad), "code", "invalid_args");
    begin(&f, stdio_caller, "{\"geometry\":\"1\",\"region\":[3,5,2,3]}", h);
    idle(&f);
    expect(handle_call(&f, live_caller, GET, h), "code", "not_found");
    expect(handle_call(&f, live_caller, CANCEL, h), "code", "not_found");
    pixel_check(handle_call(&f, stdio_caller, GET, h), 80, 80, 3, 5);
    atomic_fetch_add(&f.now, 29999);
    pixel_check(handle_call(&f, stdio_caller, GET, h), 80, 80, 3, 5);
    atomic_fetch_add(&f.now, 1);
    expect(handle_call(&f, stdio_caller, GET, h), "code", "not_found");
    begin(&f, stdio_caller, "{}", h);
    idle(&f);
    MdMcpReply queued = queue_get(&f, stdio_caller, h);
    MD_CHECK(queued.outcome.blob && md_mcp_reply_can_deliver(&queued));
    /* A new capture generation must fence an already-collected reply even
     * while the provider and the caller are otherwise still authorized. */
    host_capture_owner_stop(f.owner);
    HostCaptureFrame next;
    if (host_capture_owner_arm(f.owner, 0, &next)) abort();
    MD_CHECK(!md_mcp_reply_can_deliver(&queued));
    char *wire = md_mcp_reply_render(&queued, NULL);
    expect(cJSON_Parse(wire), "code", "stale_geometry");
    free(wire);
    md_mcp_reply_clear(&queued);
    expect(handle_call(&f, stdio_caller, GET, h), "code", "stale_geometry");
    host_capture_owner_stop(f.owner);
    md_mcp_context_invalidate(f.runtime, MD_FEATURE_SCREENSHOT);
    MD_CHECK(!listed(&f, stdio_caller));
    expect(call(&f, stdio_caller, START, "{}"), "code", "denied");
    fixture_destroy(&f);
}

static void test_inflight(void)
{
    Fixture f;
    fixture_init(&f, NULL, true);
    for (int scenario = 0; scenario < 3; ++scenario) {
        char h[33];
        context_gate_init(&f.gate);
        f.checks = 0;
        /* Park after the owned snapshot, before the crop. */
        f.block_at = 2;
        begin(&f, live_caller, "{}", h);
        context_gate_wait(&f.gate, 1);
        expect(handle_call(&f, live_caller, GET, h), "state", "pending");
        expect(call(&f, stdio_caller, START, "{}"), "code", "busy");
        if (scenario == 0) {
            expect(handle_call(&f, live_caller, CANCEL, h), "state", "closed");
        } else if (scenario == 1) {
            atomic_store(&f.live, 0);
            md_mcp_context_project(f.runtime, grant, &f);
            expect(handle_call(&f, live_caller, GET, h), "code", "denied");
            atomic_store(&f.live, MD_FEATURE_SCREENSHOT);
            md_mcp_context_project(f.runtime, grant, &f);
        } else {
            atomic_fetch_add(&f.now, 2000);
        }
        context_gate_release(&f.gate);
        idle(&f);
        f.block_at = 0;
        expect(handle_call(&f, live_caller, GET, h), "code", scenario == 2 ? "timeout" : "not_found");
        if (scenario == 2) {
            MdMcpReply timeout = queue_get(&f, live_caller, h);
            MD_CHECK(timeout.outcome.code == MD_MCP_TIMEOUT && md_mcp_reply_can_deliver(&timeout));
            atomic_store(&f.live, 0);
            md_mcp_context_project(f.runtime, grant, &f);
            char *wire = md_mcp_reply_render(&timeout, NULL);
            cJSON *response = cJSON_Parse(wire);
            cJSON *meta = context_fixture_meta(response);
            MD_CHECK(!cJSON_GetObjectItem(meta, "handle"));
            expect(response, "code", "denied");
            cJSON_Delete(meta);
            free(wire);
            md_mcp_reply_clear(&timeout);
            atomic_store(&f.live, MD_FEATURE_SCREENSHOT);
            md_mcp_context_project(f.runtime, grant, &f);
        }
        context_gate_destroy(&f.gate);
    }
    char h[33];
    begin(&f, live_caller, "{\"geometry\":\"1\",\"region\":[3,5,2,3]}", h);
    idle(&f);
    pixel_check(handle_call(&f, live_caller, GET, h), 80, 80, 3, 5);
    MdMcpReply queued = queue_get(&f, live_caller, h);
    MD_CHECK(queued.outcome.blob && md_mcp_reply_can_deliver(&queued));
    atomic_store(&f.live, 0);
    md_mcp_context_project(f.runtime, grant, &f);
    atomic_store(&f.live, MD_FEATURE_SCREENSHOT);
    md_mcp_context_project(f.runtime, grant, &f);
    MD_CHECK(!md_mcp_reply_can_deliver(&queued));
    char *wire = md_mcp_reply_render(&queued, NULL);
    expect(cJSON_Parse(wire), "code", "not_found");
    free(wire);
    md_mcp_reply_clear(&queued);
    begin(&f, live_caller, "{}", h);
    idle(&f);
    expect(handle_call(&f, live_caller, CANCEL, h), "state", "closed");
    expect(handle_call(&f, live_caller, GET, h), "code", "not_found");
    fixture_destroy(&f);
}

static void test_size_limits(const char *source, unsigned width)
{
    Fixture f;
    fixture_init(&f, source, true);
    char h[33];
    begin(&f, stdio_caller, "{}", h);
    idle(&f);
    cJSON *response = handle_call(&f, stdio_caller, GET, h);
    cJSON *meta = context_fixture_meta(response);
    MD_CHECK(context_meta_is(meta, "geometry", "1"));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "width")) == width);
    MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "content")) == 1);
    cJSON_Delete(meta);
    expect(response, "code", "too_large");
    if (width == 1360) {
        char cropped[3][33];
        for (int i = 0; i < 3; ++i) {
            atomic_fetch_add(&f.now, 1);
            begin(&f, stdio_caller, "{\"geometry\":\"1\",\"region\":[3,5,2,3]}", cropped[i]);
            idle(&f);
        }
        expect(handle_call(&f, stdio_caller, GET, cropped[0]), "code", "not_found");
        expect(handle_call(&f, stdio_caller, GET, cropped[1]), "state", "ready");
        expect(handle_call(&f, stdio_caller, GET, cropped[2]), "state", "ready");
    }
    fixture_destroy(&f);
}

typedef struct {
    HostCaptureOwner *owner;
    unsigned checks;
} CropFence;

static bool fence_before_encode(void *data)
{
    CropFence *fence = data;
    if (++fence->checks == 2) host_capture_owner_fence(fence->owner);
    return false;
}

/* Fixture geometry: over-pixels is oversized but fits the bounded pixel
 * cache; over-cache exceeds it and needs a fresh native frame. */
_Static_assert((uint64_t)4097 * 4096 > MD_CAPTURE_CROP_MAX_PIXELS &&
               (uint64_t)4097 * 4096 <= HOST_CAPTURE_BOUNDED_CACHE_MAX_PIXELS &&
               (uint64_t)8192 * 4097 > HOST_CAPTURE_BOUNDED_CACHE_MAX_PIXELS,
               "fixture sizes straddle the bounded cache limit");

static void corner_args(char *buf, size_t size, const char *geometry, int w, int h,
                        int rw, int rh)
{
    snprintf(buf, size, "{\"geometry\":\"%s\",\"region\":[%d,%d,%d,%d]}",
             geometry, w - 2, h - 3, rw, rh);
}

static void test_native_oversized_crop(const char *source, int width, int height)
{
    Fixture f;
    fixture_setup(&f, source, true, OWNER_MCP);
    HostScreenshot image;
    /* The viewer's full-source path uses this same service entry point. */
    MD_CHECK(host_screenshot_service_capture(f.service, NULL, 0, NULL, NULL, &image)
        == MD_MCP_TOO_LARGE);
    MD_CHECK(image.source_width == (unsigned)width && image.source_height == (unsigned)height);
    MD_CHECK(image.generation == 1 && !image.png);

    char h[33], arg[96];
    corner_args(arg, sizeof(arg), "1", width, height, 2, 3);
    begin(&f, stdio_caller, arg, h);
    idle(&f);
    pixel_check(handle_call(&f, stdio_caller, GET, h), width, height, width - 2, height - 3);

    char args[3][96];
    corner_args(args[0], sizeof(args[0]), "2", width, height, 2, 3);
    corner_args(args[1], sizeof(args[1]), "1", width, height, 3, 3);
    snprintf(args[2], sizeof(args[2]), "{\"geometry\":\"1\",\"region\":[0,0,%d,%d]}",
             width, height);
    const char *codes[] = {"stale_geometry", "invalid_args", "too_large"};
    for (size_t i = 0; i < sizeof(args) / sizeof(*args); ++i) {
        begin(&f, stdio_caller, args[i], h);
        idle(&f);
        expect(handle_call(&f, stdio_caller, GET, h), "code", codes[i]);
    }
    CropFence fence = { .owner = f.owner };
    MdCaptureRegion region = {width - 2, height - 3, 2, 3};
    MD_CHECK(host_screenshot_service_capture(f.service, &region, 1,
        fence_before_encode, &fence, &image) == MD_MCP_SOURCE_LOST);
    MD_CHECK(fence.checks == 2 && !image.png && !image.png_size);
    fixture_destroy(&f);
}

static char *capture_ns(cJSON *response)
{
    cJSON *meta = context_fixture_meta(response);
    const char *ns = cJSON_GetStringValue(cJSON_GetObjectItem(meta, "capture_ns"));
    char *copy = ns ? strdup(ns) : NULL;
    cJSON_Delete(meta);
    if (!copy) abort();
    return copy;
}

/* A static screen: the source delivers one frame per start, then the backend
 * reports only damage-idle (as ScreenCaptureKit, PipeWire and DXGI do). A
 * region of an oversized source must come from the owner's cached frame,
 * carry that frame's original capture time, and never outlive its capture
 * generation. */
static void test_static_oversized_crop(OwnerMode mode)
{
    Fixture f;
    fixture_setup(&f, "over-pixels-static", true, mode);
    const char *crop = "{\"geometry\":\"1\",\"region\":[4095,4093,2,3]}";
    unsigned frames = screenshot_fixture_frames();
    HostCaptureFrame view;
    /* The co-host stream worker sees damage-idle; that keeps the cache. */
    if (mode == OWNER_COHOST)
        MD_CHECK(host_capture_owner_acquire(f.owner, 0, &view) == MD_CAPTURE_IDLE);

    char h[33];
    begin(&f, stdio_caller, crop, h);
    idle(&f);
    cJSON *response = handle_call(&f, stdio_caller, GET, h);
    char *first_ns = capture_ns(response);
    pixel_check(response, 4097, 4096, 4095, 4093);
    begin(&f, stdio_caller, crop, h);
    idle(&f);
    response = handle_call(&f, stdio_caller, GET, h);
    char *second_ns = capture_ns(response);
    pixel_check(response, 4097, 4096, 4095, 4093);
    MD_CHECK(!strcmp(first_ns, second_ns));
    MD_CHECK(screenshot_fixture_frames() == frames);
    free(first_ns);
    free(second_ns);

    if (mode == OWNER_COHOST) {
        /* A restarted source is a new generation: its first frame is
         * cropped, and the old geometry is never served from it. */
        host_capture_owner_stop(f.owner);
        if (host_capture_owner_arm(f.owner, 0, &view)) abort();
        MD_CHECK(screenshot_fixture_frames() == frames + 1);
        MD_CHECK(host_capture_owner_acquire(f.owner, 0, &view) == MD_CAPTURE_IDLE);
        begin(&f, stdio_caller, crop, h);
        idle(&f);
        expect(handle_call(&f, stdio_caller, GET, h), "code", "stale_geometry");
        begin(&f, stdio_caller, "{\"geometry\":\"2\",\"region\":[4095,4093,2,3]}", h);
        idle(&f);
        expect(handle_call(&f, stdio_caller, GET, h), "geometry", "2");
    }
    /* A fenced cache is never served, however recent its frame: MCP start
     * is refused outright, and the service entry reports the loss. */
    uint64_t generation = host_capture_owner_generation(f.owner);
    host_capture_owner_fence(f.owner);
    expect(call(&f, stdio_caller, START, crop), "code", "denied");
    MdCaptureRegion region = {4095, 4093, 2, 3};
    HostScreenshot image;
    MD_CHECK(host_screenshot_service_capture(f.service, &region, generation, NULL, NULL, &image)
        == MD_MCP_SOURCE_LOST);
    MD_CHECK(!image.png);
    fixture_destroy(&f);
}

/* Past the bounded pixel cache the standalone MCP owner still needs a new
 * native frame; a static source reports unavailable after the 1 s wait. */
static void test_static_beyond_cache(void)
{
    Fixture f;
    fixture_setup(&f, "over-cache-static", true, OWNER_MCP);
    char h[33];
    begin(&f, stdio_caller, "{\"geometry\":\"1\",\"region\":[8190,4094,2,3]}", h);
    idle(&f);
    expect(handle_call(&f, stdio_caller, GET, h), "code", "unavailable");
    fixture_destroy(&f);
}

static void test_local_stop(void)
{
    Fixture f;
    fixture_init(&f, NULL, true);
    char handle[33];
    context_gate_init(&f.gate);
    /* Park the real screenshot job after snapshot copy-out, before encoding. */
    f.block_at = 2;
    begin(&f, live_caller, "{}", handle);
    context_gate_wait(&f.gate, 1);

    cJSON *snapshot = cJSON_CreateObject();
    f.access.feature_snapshot(f.access.feature_data, snapshot);
    cJSON *rows = cJSON_GetObjectItemCaseSensitive(snapshot, "feature_status");
    cJSON *shot = cJSON_GetArrayItem(rows, 0);
    cJSON *ops = cJSON_GetObjectItemCaseSensitive(shot, "operations");
    cJSON *op = cJSON_GetArrayItem(ops, 0);
    MD_CHECK(context_meta_is(shot, "feature", "screenshot"));
    MD_CHECK(context_meta_is(shot, "state", "active"));
    MD_CHECK(cJSON_GetArraySize(ops) == 1 && context_meta_is(op, "transport", "http"));
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(op, "operation_id"));
    if (!id) abort();
    MD_CHECK(!f.access.feature_stop(f.access.feature_data, MD_FEATURE_SCREENSHOT, strtoull(id, NULL, 10)));
    cJSON_Delete(snapshot);

    context_gate_release(&f.gate);
    idle(&f);
    f.block_at = 0;
    expect(handle_call(&f, live_caller, GET, handle), "code", "denied");
    MD_CHECK(listed(&f, stdio_caller) == 0);
    /* Co-host Stop must not fence the source used by legacy video. */
    MD_CHECK(host_capture_owner_generation(f.owner) != 0);
    snapshot = cJSON_CreateObject();
    f.access.feature_snapshot(f.access.feature_data, snapshot);
    shot = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(snapshot, "feature_status"), 0);
    MD_CHECK(context_meta_is(shot, "state", "disabled"));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(shot, "armed")));
    MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(shot, "operations")) == 0);
    cJSON_Delete(snapshot);
    context_gate_destroy(&f.gate);
    fixture_destroy(&f);
}

static void test_scaled_service_reservation(void)
{
    Fixture f;
    fixture_init(&f, "near-cap-static", true);
    uint64_t generation = host_screenshot_service_generation(f.service);
    MD_CHECK(generation != 0 && host_screenshot_service_reserve(f.service) == MD_MCP_OK);
    expect(call(&f, stdio_caller, START, "{}"), "code", "busy");
    HostScreenshot image;
    MD_CHECK(host_screenshot_service_capture_scaled(f.service, NULL, generation + 1,
        "observation", 320, NULL, NULL, &image) == MD_MCP_STALE_GEOMETRY);
    MD_CHECK(!image.png && !image.screenshot_id[0]);
    MD_CHECK(host_screenshot_service_capture_scaled(f.service, NULL, generation,
        "observation", 320, NULL, NULL, &image) == MD_MCP_OK);
    MD_CHECK(image.width == 317 && image.height == 320 && image.generation == generation);
    MD_CHECK(!strcmp(image.screenshot_id, "observation") && image.png && image.png_size <= MD_MCP_PNG_MAX);
    free(image.png);
    host_screenshot_service_release(f.service);
    fixture_destroy(&f);
}

int main(void)
{
    test_scaled_service_reservation();
    test_adapter();
    test_inflight();
    test_local_stop();
    test_size_limits("over-cap", 1360);
    test_size_limits("oversized", 8193);
    test_native_oversized_crop("over-pixels", 4097, 4096);
    test_native_oversized_crop("over-cache", 8192, 4097);
    test_static_oversized_crop(OWNER_MCP);
    test_static_oversized_crop(OWNER_COHOST);
    test_static_beyond_cache();
    return md_test_report();
}
