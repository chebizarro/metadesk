#include "local_computer.h"
#include "md_time.h"
#include "md_test.h"
#include "host_computer.h"
#include "mcp_context_fixture.h"
#include "mcp_stdio.h"
#include "mcp_tools.h"
#include "md_mcp_fixture.h"

#ifndef _WIN32
#include <unistd.h>
#endif

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const LocalComputerApps apps = {1, {"com.example.Fixture"}};
static const MdMcpCaller stdio_caller = {.provenance = MD_MCP_STDIO, .connection = 1};
static const MdComputerArgs mouse = {.action = MD_COMPUTER_MOUSE_MOVE};
static const MdComputerArgs type = {.action = MD_COMPUTER_TYPE, .text = "aé"};

typedef struct {
    bool consent, ready, inspect, pause_on_type;
    const char *app;
    int64_t pid;
    unsigned moves, downs, ups, typed, revoked, inspections, current_checks, sampled_checks;
    char summary[256];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint64_t ticket;
    LocalComputer *policy;
    MdInput input;
} Fixture;

static bool consent(void *data) { return ((Fixture *)data)->consent; }
static bool ready(void *data) { return ((Fixture *)data)->ready; }
static bool valid(void *data) { (void)data; return true; }
static bool inspect(void *data, bool pointer, double x, double y, LocalComputerApp *target)
{
    Fixture *f = data;
    f->inspections++;
    if (pointer && isnan(x) && isnan(y)) f->current_checks++;
    if (pointer && x == 14 && y == 26) f->sampled_checks++;
    if (!f->inspect) return false;
    target->pid = f->pid;
    snprintf(target->app, sizeof(target->app), "%s", f->app);
    return true;
}
static void display(void *data, LocalComputerState state, const char *app, const char *summary, uint64_t ticket)
{
    Fixture *f = data;
    pthread_mutex_lock(&f->mu);
    if (state == LOCAL_CONFIRMING) {
        MD_CHECK(app && !strcmp(app, apps.apps[0]));
        snprintf(f->summary, sizeof(f->summary), "%s", summary);
        f->ticket = ticket;
        pthread_cond_signal(&f->cv);
    }
    pthread_mutex_unlock(&f->mu);
}
static void input_lost(void *data) { ((Fixture *)data)->revoked++; }
static int move(MdInput *i, int x, int y)
{
    (void)x; (void)y;
    ++((Fixture *)i->backend_data)->moves;
    return 0;
}
static int button(MdInput *i, int b, int down)
{
    (void)b;
    Fixture *f = i->backend_data;
    if (down) f->downs++; else f->ups++;
    return 0;
}
static int key(MdInput *i, uint32_t sym, int down)
{
    Fixture *f = i->backend_data;
    MD_CHECK(sym == md_input_keysym_from_name("a"));
    pthread_mutex_lock(&f->mu);
    if (down) f->downs++; else f->ups++;
    pthread_cond_signal(&f->cv);
    pthread_mutex_unlock(&f->mu);
    return 0;
}
static int text(MdInput *i, const char *scalar)
{
    Fixture *f = i->backend_data;
    MD_CHECK(strcmp(scalar, "aé") != 0);
    f->typed++;
    if (f->pause_on_type) local_computer_activity(f->policy);
    return 0;
}
static bool cursor(MdInput *i, double *x, double *y)
{
    (void)i;
    *x = 14;
    *y = 26;
    return true;
}
static int button_down_at(MdInput *i, int b, double x, double y)
{
    MD_CHECK(x == 14 && y == 26);
    return button(i, b, true);
}
static const LocalComputerCallbacks ops = {consent, ready, inspect, display};
static const MdInputBackend backend = {.mouse_move = move, .mouse_button = button, .type_text = text,
    .key_event = key, .cursor_position = cursor, .button_down_at = button_down_at};

static void init(Fixture *f)
{
    *f = (Fixture){.consent = true, .ready = true, .inspect = true, .app = apps.apps[0], .pid = 52};
    MD_CHECK(!pthread_mutex_init(&f->mu, NULL));
    MD_CHECK(!md_cond_init_monotonic(&f->cv));
    f->input = (MdInput){.vtable = &backend, .ready = true, .backend_data = f,
        .config = {.screen_width = 100, .screen_height = 100}};
}

static void arm(Fixture *f, const LocalComputerApps *allow)
{
    f->policy = local_computer_create(allow, &ops, f);
    MD_CHECK(f->policy);
    local_computer_attach(f->policy, &f->input, input_lost, f);
}

static void fini(Fixture *f)
{
    local_computer_destroy(f->policy);
    MD_CHECK(f->input.vtable == &backend);
    pthread_cond_destroy(&f->cv);
    pthread_mutex_destroy(&f->mu);
}

static MdMcpCode begin(Fixture *f, const MdMcpCaller *caller, const MdComputerArgs *args)
{
    const int x = 10, y = 20;
    return local_computer_begin(f->policy, caller, args, &x, &y, args == &mouse ? 1 : 0, valid, NULL);
}

static void admission(void)
{
    MD_CHECK(local_computer_profile_valid(true, false, false, true, true, false, false));
    MD_CHECK(!local_computer_profile_valid(false, true, false, true, true, false, false));
    MD_CHECK(!local_computer_profile_valid(true, true, false, true, true, false, false));
    MD_CHECK(!local_computer_profile_valid(true, false, true, true, true, false, false));
    MD_CHECK(!local_computer_profile_valid(true, false, false, false, true, false, false));
    MD_CHECK(!local_computer_profile_valid(true, false, false, true, false, false, false));
    MD_CHECK(!local_computer_profile_valid(true, false, false, true, true, true, false));
    MD_CHECK(!local_computer_profile_valid(true, false, false, true, true, false, true));
    MD_CHECK(!local_computer_app_id_valid("com.example.*"));
    Fixture f;
    init(&f);
    f.consent = false;
    MD_CHECK(!local_computer_create(&apps, &ops, &f));
    f.consent = true;
    f.ready = false;
    MD_CHECK(!local_computer_create(&apps, &ops, &f));
    f.ready = true;
    LocalComputerCallbacks missing = ops;
    missing.display = NULL;
    MD_CHECK(!local_computer_create(&apps, &missing, &f));
    arm(&f, &apps);
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_DENIED);
    local_computer_resume(f.policy);
    MdMcpCaller wrong = stdio_caller;
    wrong.provenance = MD_MCP_LIVE_NIP98;
    MD_CHECK(begin(&f, &wrong, &mouse) == MD_MCP_DENIED);
    wrong = stdio_caller;
    wrong.connection = 0;
    MD_CHECK(begin(&f, &wrong, &mouse) == MD_MCP_DENIED);
    f.inspect = false;
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_DENIED);
    f.inspect = true;
    f.app = "com.example.Other";
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_DENIED);
    MD_CHECK(f.moves == 0);
    f.ready = false;
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_UNAVAILABLE);
    f.ready = true;
    local_computer_resume(f.policy);
    MD_CHECK(local_computer_state(f.policy) == LOCAL_STOPPED);
    fini(&f);

    init(&f);
    arm(&f, &(LocalComputerApps){0});
    local_computer_resume(f.policy);
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_DENIED);
    fini(&f);
}

typedef struct { Fixture *f; MdMcpCode result; bool send; const MdComputerArgs *args; } Sensitive;
static void *sensitive(void *data)
{
    Sensitive *s = data;
    const MdComputerArgs *a = s->args ? s->args : &type;
    s->result = begin(s->f, &stdio_caller, a);
    if (!s->result) {
        if (s->send && a->action == MD_COMPUTER_LEFT_MOUSE_DOWN) {
            MD_CHECK(!md_input_button_down_current(&s->f->input, MD_MOUSE_LEFT));
            MD_CHECK(!md_input_button_up(&s->f->input, MD_MOUSE_LEFT, false, 0, 0));
        } else if (s->send) {
            int rc = s->f->input.vtable->type_text(&s->f->input, a->text);
            MD_CHECK(s->f->pause_on_type ? rc < 0 : rc == 0);
        }
        local_computer_end(s->f->policy);
    }
    return NULL;
}

static uint64_t ticket(Fixture *f)
{
    pthread_mutex_lock(&f->mu);
    uint64_t end = md_monotonic_ns() + UINT64_C(2000000000);
    while (!f->ticket && md_cond_timedwait_until(&f->cv, &f->mu, end) != ETIMEDOUT) {}
    uint64_t value = f->ticket;
    f->ticket = 0;
    pthread_mutex_unlock(&f->mu);
    MD_CHECK(value);
    return value;
}

static void takeover_and_confirmation(void)
{
    Fixture f;
    init(&f);
    arm(&f, &apps);
    local_computer_resume(f.policy);
    MdInput *i = &f.input;
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_OK);
    MD_CHECK(!i->vtable->mouse_move(i, 10, 20) && f.moves == 1);
    MD_CHECK(i->vtable->mouse_button(i, MD_MOUSE_LEFT, true) < 0 && f.downs == 0);
    f.pid++;
    MD_CHECK(i->vtable->mouse_move(i, 10, 20) < 0 && f.moves == 1);
    MD_CHECK(local_computer_state(f.policy) == LOCAL_PAUSED && f.revoked == 1);
    local_computer_resume(f.policy);
    MD_CHECK(i->vtable->mouse_move(i, 10, 20) < 0); /* past permit cannot resurrect */
    local_computer_end(f.policy);

    pthread_t worker;
    Sensitive action = {.f = &f, .send = true};
    f.pause_on_type = true;
    MD_CHECK(!pthread_create(&worker, NULL, sensitive, &action));
    uint64_t request = ticket(&f);
    MD_CHECK(strcmp(f.summary, "Type 3 bytes: \"a\\xC3\\xA9\"") == 0);
    local_computer_approve(f.policy, request - 1);
    MD_CHECK(local_computer_state(f.policy) == LOCAL_CONFIRMING);
    local_computer_approve(f.policy, request);
    MD_CHECK(!pthread_join(worker, NULL));
    MD_CHECK(action.result == MD_MCP_OK && f.typed == 1);
    MD_CHECK(local_computer_state(f.policy) == LOCAL_PAUSED && f.revoked == 2);

    local_computer_resume(f.policy);
    action = (Sensitive){.f = &f};
    MD_CHECK(!pthread_create(&worker, NULL, sensitive, &action));
    request = ticket(&f);
    local_computer_activity(f.policy);
    local_computer_resume(f.policy);
    local_computer_approve(f.policy, request);
    MD_CHECK(!pthread_join(worker, NULL));
    MD_CHECK(action.result == MD_MCP_DENIED);

    MD_CHECK(!pthread_create(&worker, NULL, sensitive, &action));
    request = ticket(&f);
    local_computer_stop(f.policy); /* same fence used by stdio EOF and the kill switch */
    local_computer_approve(f.policy, request);
    local_computer_resume(f.policy);
    MD_CHECK(!pthread_join(worker, NULL));
    MD_CHECK(action.result == MD_MCP_DENIED && local_computer_state(f.policy) == LOCAL_STOPPED);
    MD_CHECK(begin(&f, &stdio_caller, &mouse) == MD_MCP_DENIED);
    MD_CHECK(!i->vtable->mouse_button(i, MD_MOUSE_LEFT, false) && !f.ups); /* no synthetic up for an unowned button */
    fini(&f);
}

static void approval_details_and_chunked_typing(void)
{
    Fixture f;
    init(&f);
    arm(&f, &apps);
    local_computer_resume(f.policy);
    const char *chords[][3] = {{"ctrl", "super", "q"}, {"super", "alt", "esc"},
        {"super", "tab"}, {"super", "space"}, {"super", "shift", "5"},
        {"super", "q"}, {"ctrl", "left"}, {"f11"}};
    for (size_t i = 0; i < sizeof(chords) / sizeof(chords[0]); i++) {
        MdComputerArgs a = {.action = MD_COMPUTER_KEY, .repeat = 2};
        for (size_t j = 0; j < 3 && chords[i][j]; j++) a.keys[a.key_count++] = chords[i][j];
        MD_CHECK(begin(&f, &stdio_caller, &a) == MD_MCP_DENIED);
    }
    const MdComputerArgs modified = {.action = MD_COMPUTER_LEFT_CLICK, .modifier_count = 1, .modifiers = {"lsuper"}};
    MD_CHECK(begin(&f, &stdio_caller, &modified) == MD_MCP_DENIED && f.ticket == 0);
    const MdComputerArgs zoom_scroll = {.action = MD_COMPUTER_SCROLL, .dy = 1,
        .modifier_count = 1, .modifiers = {"lctrl"}};
    MD_CHECK(begin(&f, &stdio_caller, &zoom_scroll) == MD_MCP_DENIED && f.ticket == 0);

    pthread_t worker;
    const MdComputerArgs safe = {.action = MD_COMPUTER_KEY, .keys = {"a"}, .key_count = 1, .repeat = 4};
    Sensitive s = {.f = &f, .args = &safe};
    MD_CHECK(!pthread_create(&worker, NULL, sensitive, &s));
    uint64_t request = ticket(&f);
    MD_CHECK(strcmp(f.summary, "Key: a (repeat 4)") == 0);
    local_computer_approve(f.policy, request);
    MD_CHECK(!pthread_join(worker, NULL) && s.result == MD_MCP_OK);

    const MdComputerArgs down = {.action = MD_COMPUTER_LEFT_MOUSE_DOWN};
    s = (Sensitive){.f = &f, .args = &down, .send = true};
    MD_CHECK(!pthread_create(&worker, NULL, sensitive, &s));
    request = ticket(&f);
    MD_CHECK(strstr(f.summary, "allows dragging within this app"));
    local_computer_approve(f.policy, request);
    MD_CHECK(!pthread_join(worker, NULL) && s.result == MD_MCP_OK);
    MD_CHECK(f.current_checks == 1 && f.sampled_checks == 1);
    MD_CHECK(f.downs == 1 && f.ups == 1 && f.moves == 0);

    char long_text[1024];
    memset(long_text, 'a', sizeof(long_text) - 1);
    long_text[0] = '\n';
    long_text[1] = '"';
    long_text[2] = '\\';
    long_text[sizeof(long_text) - 1] = 0;
    const MdComputerArgs typing = {.action = MD_COMPUTER_TYPE, .text = long_text};
    s = (Sensitive){.f = &f, .args = &typing, .send = true};
    f.inspections = 0;
    MD_CHECK(!pthread_create(&worker, NULL, sensitive, &s));
    request = ticket(&f);
    MD_CHECK(strstr(f.summary, "Type 1023 bytes: \"\\x0A\\x22\\x5C") == f.summary);
    MD_CHECK(strlen(f.summary) < 80 && strstr(f.summary, "\"..."));
    local_computer_approve(f.policy, request);
    MD_CHECK(!pthread_join(worker, NULL) && s.result == MD_MCP_OK);
    MD_CHECK(f.typed == 1023 && f.inspections == 33); /* approval + one per 32 scalars */
    fini(&f);
}

#ifndef _WIN32
typedef struct { HostScreenshotService *screenshots; HostComputer *computer; } HostFixture;
static uint64_t geometry(void *data)
{
    return host_screenshot_service_generation(((HostFixture *)data)->screenshots);
}
static uint32_t features(void *data) { return geometry(data) ? MD_FEATURE_SCREENSHOT : 0; }
static MdMcpOutcome computer(void *data, const MdMcpCaller *caller, const MdComputerArgs *args,
                             MdA11ySnapshot *snapshot)
{
    return host_computer_call(((HostFixture *)data)->computer, caller, args, snapshot);
}

static void *transport_loop(void *data)
{
    MD_CHECK(md_mcp_stdio_run(data) == 0);
    return NULL;
}

static void await_keys(Fixture *f, unsigned downs, unsigned ups)
{
    pthread_mutex_lock(&f->mu);
    uint64_t end = md_monotonic_ns() + UINT64_C(2000000000);
    while (f->downs < downs || f->ups < ups) {
        if (md_cond_timedwait_until(&f->cv, &f->mu, end) == ETIMEDOUT) abort();
    }
    MD_CHECK(f->downs == downs && f->ups == ups);
    pthread_mutex_unlock(&f->mu);
}

typedef enum { TEST_TAKEOVER, TEST_STOP, TEST_EOF, TEST_COMPLETE } HoldEnd;

static void host_hold_releases(HoldEnd end)
{
    Fixture f;
    init(&f);
    f.policy = local_computer_create(&apps, &ops, &f);
    HostCaptureOwner *capture = host_capture_owner_create_bounded(&(MdCaptureConfig){.output = "near-cap-static"});
    HostCaptureFrame first;
    if (!f.policy || !capture || host_capture_owner_arm(capture, 0, &first)) abort();
    HostScreenshotService *screenshots = host_screenshot_service_create(capture);
    HostComputer *service = host_computer_create(screenshots, capture, &f.input, NULL);
    if (!service) abort();
    host_computer_set_local(service, f.policy);
    local_computer_resume(f.policy);
    HostFixture host = {screenshots, service};
    const MdMcpHostProviders providers = {.ready = features, .screenshot_geometry = geometry, .computer = computer};
    MdMcpContextConfig contextual = {.enabled = MD_FEATURE_SCREENSHOT, .stdio = MD_FEATURE_SCREENSHOT,
        .providers = &providers, .provider_context = &host};
    MdMcpServer *server = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &contextual,
        .write_fn = context_fixture_discard});
    MdMcpToolCtx tools = {.host_providers = &providers, .host_provider_context = &host};
    if (!server || md_mcp_register_computer(server, &tools)) abort();
    md_test_mcp_handshake(server);
    int in[2], out[2];
    if (pipe(in) || pipe(out)) abort();
    MdMcpStdio *transport = md_mcp_stdio_create(server, in[0], out[1]);
    pthread_t worker;
    if (!transport || pthread_create(&worker, NULL, transport_loop, transport)) abort();
    const char wire[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"metadesk_computer\",\"arguments\":{\"action\":\"hold_key\","
        "\"key\":\"a\",\"duration_ms\":5000,\"screenshot_after\":false}}}\n";
    if (write(in[1], wire, sizeof(wire) - 1) != sizeof(wire) - 1) abort();
    uint64_t request = ticket(&f);
    await_keys(&f, 0, 0);
    local_computer_approve(f.policy, request);
    await_keys(&f, 1, 0);
    if (end == TEST_EOF) close(in[1]);
    else if (end == TEST_STOP) local_computer_stop(f.policy);
    else if (end == TEST_TAKEOVER) local_computer_activity(f.policy);
    if (end == TEST_COMPLETE) {
        char response[2048];
        FILE *reader = fdopen(dup(out[0]), "r");
        if (!reader || !fgets(response, sizeof(response), reader)) abort();
        fclose(reader);
        cJSON *json = cJSON_Parse(response), *meta = context_fixture_meta(json);
        MD_CHECK(context_meta_is(meta, "injection", "submitted"));
        cJSON_Delete(meta);
        cJSON_Delete(json);
        close(in[1]);
    }
    await_keys(&f, 1, 1);
    if (end == TEST_STOP || end == TEST_TAKEOVER) {
        MD_CHECK(local_computer_state(f.policy) == (end == TEST_STOP ? LOCAL_STOPPED : LOCAL_PAUSED));
        close(in[1]);
    }
    pthread_join(worker, NULL);
    md_mcp_stdio_destroy(transport);
    close(in[0]); close(out[0]); close(out[1]);
    md_mcp_server_destroy(server);
    host_computer_destroy(service);
    host_screenshot_service_destroy(screenshots);
    host_capture_owner_destroy(capture);
    fini(&f);
}
#endif

int main(void)
{
    RUN_TEST(admission);
    RUN_TEST(takeover_and_confirmation);
    RUN_TEST(approval_details_and_chunked_typing);
#ifndef _WIN32
    host_hold_releases(TEST_TAKEOVER);
    host_hold_releases(TEST_STOP);
    host_hold_releases(TEST_EOF);
    host_hold_releases(TEST_COMPLETE);
#endif
    return md_test_report();
}
