#include "host_pty.h"
#ifdef HAVE_PTY_POSIX
#include "pty_launcher_posix.h"
#include <signal.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#endif
#include "md_mcp_fixture.h"
#include "md_test.h"
#include "md_time.h"
#ifdef MD_HAVE_VIEWER_TERMINAL
#include "terminal_view.h"
#include "viewer_input.h"
#include "input_event.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SEC UINT64_C(1000000000)

typedef struct {
    HostServices services;
    MdCapabilityPolicy policy; /* borrowed by services */
    HostPty *pty;
    uint64_t progress_ns;      /* WAIT failure bound without progress; 0 = 3 s */
    int sockets[2];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned changes;
    atomic_uint_fast64_t gen, time;
    atomic_uint stop, force, released, cols, rows, budget, synthetic, drained, input;
    atomic_bool eof, vintr_disabled;
} Fake;

static void changed(void *data)
{
    Fake *f = data;
    pthread_mutex_lock(&f->mu);
    ++f->changes;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
}

static uint64_t now(void *data) { return atomic_load(&((Fake *)data)->time); }

static bool spawn(void *data, HostPty *pty, uint64_t gen, unsigned cols, unsigned rows)
{
    Fake *f = data;
    HostPtyLaunch launch = host_pty_launch(pty);
    MD_CHECK(f->pty == pty && !launch.shell && !launch.cwd && !launch.env);
    atomic_store(&f->cols, cols);
    atomic_store(&f->rows, rows);
    atomic_store(&f->gen, gen);
    changed(f);
    return true;
}

static int read_child(void *data, HostPtyChild child, uint8_t *out, size_t len)
{
    Fake *f = data;
    unsigned pending = atomic_load(&f->synthetic);
    if (pending) {
        if (len > pending) len = pending;
        memset(out, 'x', len);
        atomic_fetch_sub(&f->synthetic, (unsigned)len);
        return (int)len;
    }
    if (len > 7) len = 7; /* split escapes and multibyte characters */
    int n = (int)read((int)child.output, out, len);
    if (!n) atomic_store(&f->eof, true);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? HOST_PTY_AGAIN : HOST_PTY_ERROR;
    atomic_fetch_add(&f->drained, (unsigned)n);
    return n;
}

static int write_child(void *data, HostPtyChild child, const uint8_t *in, size_t len)
{
    Fake *f = data;
    unsigned budget = atomic_load(&f->budget);
    if (!budget) return HOST_PTY_AGAIN;
    if (len > budget) len = budget;
    if (len > 2) len = 2;
    int n = (int)write((int)child.input, in, len);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? HOST_PTY_AGAIN : HOST_PTY_ERROR;
    atomic_fetch_sub(&f->budget, (unsigned)n);
    atomic_fetch_add(&f->input, (unsigned)n);
    return n;
}

static bool resize(void *data, HostPtyChild child, unsigned cols, unsigned rows)
{
    Fake *f = data;
    MD_CHECK(child.process == atomic_load(&f->gen));
    atomic_store(&f->cols, cols);
    atomic_store(&f->rows, rows);
    return true;
}

static int interrupt_byte(void *data, HostPtyChild child)
{
    (void)child;
    return atomic_load(&((Fake *)data)->vintr_disabled) ? -1 : 3;
}
static void terminate(void *data, uint64_t gen, bool force)
{
    Fake *f = data;
    MD_CHECK(gen && gen <= atomic_load(&f->gen));
    atomic_fetch_add(force ? &f->force : &f->stop, 1);
    changed(f);
}

static void release(void *data, uint64_t gen, HostPtyChild child)
{
    Fake *f = data;
    MD_CHECK(gen == child.process);
    atomic_fetch_add(&f->released, 1);
    changed(f);
}

static void detach(void *data) { (void)data; }
static const HostPtyLauncher launcher = {spawn, read_child, write_child, resize,
    interrupt_byte, terminate, release, detach, NULL};

static void notify(Fake *f, uint64_t gen, HostPtyEvent event, int code)
{
    uintptr_t fd = (uintptr_t)f->sockets[0];
    host_pty_notify(f->pty, gen, event, (HostPtyChild){fd, fd, gen}, code, 0);
}

/* Real-launcher fixtures pass the shell and directory through the local
 * policy and extra launch entries through HostPtyConfig.env. */
static void init_launch(Fake *f, bool real, const char *shell, const char *const *env)
{
    MD_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, f->sockets) == 0);
    MD_CHECK(fcntl(f->sockets[0], F_SETFL, O_NONBLOCK) == 0);
    MD_CHECK(pthread_mutex_init(&f->mu, NULL) == 0);
    MD_CHECK(md_cond_init_monotonic(&f->cv) == 0);
    atomic_store(&f->time, SEC);
    f->policy = (MdCapabilityPolicy){.enabled = MD_FEATURE_SHELL, .stdio = MD_FEATURE_SHELL};
    if (shell) {
        MD_CHECK(strlen(shell) < sizeof(f->policy.shell_executable));
        strcpy(f->policy.shell_executable, shell);
        MD_CHECK(getcwd(f->policy.shell_cwd, sizeof(f->policy.shell_cwd)));
    }
    MD_CHECK(host_services_init(&f->services, &f->policy));
    host_pty_attach(&f->services, &(HostPtyConfig){.changed = changed, .now_ns = real ? NULL : now,
                                                 .env = env, .data = f});
    f->pty = f->services.pty.instance;
    MD_CHECK(f->pty && !host_pty_ready(f->pty));
}

static void init_with_clock(Fake *f, bool real) { init_launch(f, real, NULL, NULL); }
static void init(Fake *f) { init_with_clock(f, false); }

static void clear(Fake *f)
{
    host_services_destroy(&f->services);
    close(f->sockets[0]); close(f->sockets[1]);
    pthread_cond_destroy(&f->cv);
    pthread_mutex_destroy(&f->mu);
}

static unsigned change_count(Fake *f)
{
    pthread_mutex_lock(&f->mu);
    unsigned n = f->changes;
    pthread_mutex_unlock(&f->mu);
    return n;
}

static void wait_change(Fake *f, unsigned old)
{
    uint64_t limit = md_monotonic_ns() + (f->progress_ns ? f->progress_ns : 3 * SEC);
    pthread_mutex_lock(&f->mu);
    while (old == f->changes) {
        int rc = md_cond_timedwait_until(&f->cv, &f->mu, limit);
        if (rc) { MD_CHECK_MSG(false, "PTY worker did not report progress"); abort(); }
    }
    pthread_mutex_unlock(&f->mu);
}

#define WAIT(f, cond) do { \
    unsigned old = change_count(f); \
    while (!(cond)) { wait_change(f, old); old = change_count(f); } \
} while (0)

static int capture(const char *wire, size_t len, void *data)
{
    (void)len;
    if (data) *(char **)data = strdup(wire);
    return 0;
}

static cJSON *dispatch(MdMcpServer *server, MdMcpCaller caller, const char *rpc)
{
    MdMcpReply reply = {0};
    char *wire = NULL;
    MD_CHECK(md_mcp_server_handle_caller(server, rpc, strlen(rpc), capture, &wire, caller, &reply) == 0);
    if (reply.prefix) wire = md_mcp_reply_render(&reply, NULL);
    cJSON *response = cJSON_Parse(wire);
    free(wire);
    md_mcp_reply_clear(&reply);
    MD_CHECK(response != NULL);
    return response;
}

static const cJSON *get(const cJSON *json, const char *key) { return cJSON_GetObjectItemCaseSensitive(json, key); }
static const char *str(const cJSON *json, const char *key)
{
    const char *s = cJSON_GetStringValue(get(json, key));
    return s ? s : "";
}

static cJSON *call(MdMcpServer *server, MdMcpCaller caller, const char *tool, const char *args)
{
    char rpc[512];
    snprintf(rpc, sizeof(rpc), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"metadesk_shell_%s\",\"arguments\":%s}}", tool, args);
    cJSON *res = dispatch(server, caller, rpc);
    cJSON *meta = cJSON_Parse(str(cJSON_GetArrayItem(get(get(res, "result"), "content"), 0), "text"));
    cJSON_Delete(res);
    MD_CHECK(meta != NULL);
    return meta;
}

static void check(cJSON *meta, const char *key, const char *value)
{
    if (strcmp(str(meta, key), value)) {
        char *json = cJSON_PrintUnformatted(meta);
        fprintf(stderr, "expected %s=%s, got %s\n", key, value, json);
        cJSON_free(json);
        abort();
    }
    cJSON_Delete(meta);
}

static void fixture_output(Fake *f, const char *data, unsigned total)
{
    MD_CHECK(write(f->sockets[1], data, strlen(data)) == (ssize_t)strlen(data));
    notify(f, atomic_load(&f->gen), HOST_PTY_READABLE, 0);
    WAIT(f, atomic_load(&f->drained) == total);
}

static uint32_t live_grants(const char *peer, uint32_t caps, void *data)
{
    return peer[0] == 'a' && caps == MD_CAP_AGENT ? atomic_load((atomic_uint *)data) : 0;
}

static void test_mcp(void)
{
    Fake f = {0};
    init(&f);
    atomic_uint live = MD_FEATURE_SHELL;
    MdMcpContextConfig cfg = {.enabled = MD_FEATURE_SHELL, .stdio = MD_FEATURE_SHELL,
        .providers = &host_pty_mcp_providers, .provider_context = f.pty,
        .live_features = live_grants, .live_data = &live};
    MdMcpServer *s = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &cfg, .write_fn = capture});
    MD_CHECK(s && !host_pty_register_tools(s, f.pty));
    md_test_mcp_handshake(s);
    MdMcpCaller own = {.caps = MD_CAP_AGENT, .connection = 1, .provenance = MD_MCP_STDIO};
    const char *list = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";
    cJSON *reply = dispatch(s, own, list);
    MD_CHECK(cJSON_GetArraySize(get(get(reply, "result"), "tools")) == 0);
    cJSON_Delete(reply);
    check(call(s, own, "open", "{}"), "code", "denied");
    MD_CHECK(host_pty_register(f.pty, &launcher, &f));
    reply = dispatch(s, own, list);
    MD_CHECK(cJSON_GetArraySize(get(get(reply, "result"), "tools")) == 7);
    cJSON_Delete(reply);
    check(call(s, own, "open", "{\"cols\":80,\"cols\":80}"), "code", "invalid_args");
    check(call(s, own, "open", "{\"cwd\":\"/\"}"), "code", "invalid_args");
    cJSON *opened = call(s, own, "open", "{}");
    char handle[33], arg[256], target[80];
    MD_CHECK(strlen(str(opened, "handle")) == 32);
    memcpy(handle, str(opened, "handle"), sizeof(handle));
    check(opened, "state", "pending");
    snprintf(target, sizeof(target), "{\"handle\":\"%s\"}", handle);
    check(call(s, own, "open", "{}"), "code", "busy");
    MdMcpCaller foreign = own;
    foreign.connection = 2;
    check(call(s, foreign, "snapshot", target), "code", "not_found");
    WAIT(&f, atomic_load(&f.gen) != 0);
    uint64_t gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_SPAWNED, 0);
    MD_CHECK(atomic_load(&f.cols) == 80 && atomic_load(&f.rows) == 24);

    const char *main_screen = "\033[2;3Hcaf\303\251\033[?25l\033]52;c;aGVsbG8=\007\033]52;c;?\007"
        "\033]8;;https://example.invalid\033\\!\033]8;;\033\\\033]2;not-a-window-title\007";
    unsigned total = (unsigned)strlen(main_screen);
    fixture_output(&f, main_screen, total);
    reply = call(s, own, "snapshot", target);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(get(reply, "lines"), 1)), "  caf\303\251!"));
    MD_CHECK(cJSON_GetNumberValue(get(get(reply, "cursor"), "x")) == 7);
    MD_CHECK(cJSON_IsFalse(get(get(reply, "cursor"), "visible")));
    MD_CHECK(cJSON_GetNumberValue(get(reply, "output_offset")) == total);
    cJSON_Delete(reply);
    const char *alt = "\033[?1049h\033[Halt";
    total += (unsigned)strlen(alt);
    fixture_output(&f, alt, total);
    reply = call(s, own, "snapshot", target);
    MD_CHECK(cJSON_IsTrue(get(reply, "alternate")));
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(get(reply, "lines"), 0)), "alt"));
    cJSON_Delete(reply);
    const char *unalt = "\033[?1049l";
    total += (unsigned)strlen(unalt);
    fixture_output(&f, unalt, total);
    reply = call(s, own, "snapshot", target);
    MD_CHECK(cJSON_IsFalse(get(reply, "alternate")));
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(get(reply, "lines"), 1)), "  caf\303\251!"));
    cJSON_Delete(reply);

    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":0,\"max_bytes\":4}", handle);
    check(call(s, own, "read", arg), "data", "G1syOw==");
    check(call(s, own, "read", arg), "data", "G1syOw==");
    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":4,\"max_bytes\":4}", handle);
    check(call(s, own, "read", arg), "data", "M0hjYQ==");
    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":0,\"max_bytes\":4}", handle);
    check(call(s, own, "read", arg), "code", "offset_conflict");

    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"cols\":42,\"rows\":9}", handle);
    check(call(s, own, "resize", arg), "state", "open");
    WAIT(&f, atomic_load(&f.rows) == 9);
    reply = call(s, own, "snapshot", target);
    MD_CHECK(cJSON_GetNumberValue(get(reply, "cols")) == 42);
    MD_CHECK(cJSON_GetArraySize(get(reply, "lines")) == 9);
    cJSON_Delete(reply);
    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":0,\"data\":\"YWJjZA==\"}", handle);
    reply = call(s, own, "write", arg);
    MD_CHECK(cJSON_GetNumberValue(get(reply, "next_offset")) == 4);
    cJSON_Delete(reply);
    check(call(s, own, "write", arg), "state", "open");
    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":0,\"data\":\"YR==\"}", handle);
    check(call(s, own, "write", arg), "code", "invalid_args");
    check(call(s, own, "interrupt", target), "state", "open");
    atomic_store(&f.budget, 2);
    notify(&f, gen, HOST_PTY_WRITABLE, 0);
    WAIT(&f, atomic_load(&f.input) == 2);
    char input[8] = {0};
    MD_CHECK(read(f.sockets[1], input, sizeof(input)) == 2 && !memcmp(input, "ab", 2));
    atomic_store(&f.budget, 8);
    notify(&f, gen, HOST_PTY_WRITABLE, 0);
    WAIT(&f, atomic_load(&f.input) >= 5);
    MD_CHECK(read(f.sockets[1], input, sizeof(input)) == 3 && !memcmp(input, "cd\003", 3));
    atomic_store(&f.vintr_disabled, true);
    check(call(s, own, "interrupt", target), "state", "open");
    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":4,\"data\":\"ZQ==\"}", handle);
    check(call(s, own, "write", arg), "state", "open");
    WAIT(&f, atomic_load(&f.input) == 6);
    MD_CHECK(read(f.sockets[1], input, sizeof(input)) == 1 && input[0] == 'e');

    /* Status and cleanup can arrive before the last bytes and PTY EOF. */
    atomic_store(&f.time, 2 * SEC);
    notify(&f, gen, HOST_PTY_EXITED, 7);
    notify(&f, gen, HOST_PTY_CLEANED, 0);
    const char *tail = "tail";
    total += (unsigned)strlen(tail);
    fixture_output(&f, tail, total);
    check(call(s, own, "snapshot", target), "state", "open");
    MD_CHECK(shutdown(f.sockets[1], SHUT_WR) == 0);
    notify(&f, gen, HOST_PTY_READABLE, 0);
    WAIT(&f, atomic_load(&f.released) == 1);
    snprintf(arg, sizeof(arg), "{\"handle\":\"%s\",\"offset\":8,\"max_bytes\":16384}", handle);
    reply = call(s, own, "read", arg);
    MD_CHECK(cJSON_IsTrue(get(reply, "eof")) && cJSON_IsNull(get(reply, "exit_signal")));
    MD_CHECK(cJSON_GetNumberValue(get(reply, "exit_code")) == 7);
    check(reply, "state", "closed");
    atomic_store(&f.time, 32 * SEC);
    check(call(s, own, "snapshot", target), "code", "not_found");
    check(call(s, own, "close", target), "state", "closed");
    atomic_store(&f.time, 62 * SEC);
    check(call(s, own, "close", target), "code", "not_found");

    close(f.sockets[0]); close(f.sockets[1]);
    MD_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, f.sockets) == 0);
    MD_CHECK(fcntl(f.sockets[0], F_SETFL, O_NONBLOCK) == 0);
    own.provenance = MD_MCP_LIVE_NIP98;
    memset(own.pubkey, 'a', sizeof(own.pubkey) - 1);
    const char *open_rpc = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"metadesk_shell_open\",\"arguments\":{}}}";
    MdMcpReply admission = {0};
    MdMcpContext *ctx = md_mcp_server_context(s);
    MD_CHECK(md_mcp_server_handle_caller(s, open_rpc, strlen(open_rpc), NULL, NULL, own, &admission) == 0);
    /* The ACL projection changes, but this owner still has shell. The only
     * copy of its newly admitted handle must remain deliverable. */
    md_mcp_context_project(ctx, live_grants, &live);
    MD_CHECK(md_mcp_reply_can_deliver(&admission));
    MD_CHECK(strlen(admission.outcome.handle) == 32);
    snprintf(target, sizeof(target), "{\"handle\":\"%s\"}", admission.outcome.handle);
    md_mcp_reply_clear(&admission);
    WAIT(&f, atomic_load(&f.gen) != gen);
    uint64_t new_gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_CLEANUP_FAILED, 0); /* stale notification */
    notify(&f, new_gen, HOST_PTY_SPAWNED, 0);
    MdMcpReply queued = {0};
    char rpc[256];
    snprintf(rpc, sizeof(rpc), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"metadesk_shell_snapshot\",\"arguments\":%s}}", target);
    MD_CHECK(md_mcp_server_handle_caller(s, rpc, strlen(rpc), NULL, NULL, own, &queued) == 0);
    MD_CHECK(queued.outcome.payload && md_mcp_reply_can_deliver(&queued));
    unsigned stop = atomic_load(&f.stop);
    atomic_store(&live, 0);
    md_mcp_context_project(ctx, live_grants, &live);
    check(call(s, own, "snapshot", target), "code", "denied");
    atomic_store(&live, MD_FEATURE_SHELL);
    md_mcp_context_project(ctx, live_grants, &live);
    MD_CHECK(!md_mcp_reply_can_deliver(&queued));
    md_mcp_reply_clear(&queued);
    check(call(s, own, "read", target), "code", "invalid_args");
    check(call(s, own, "snapshot", target), "code", "not_found");
    WAIT(&f, atomic_load(&f.stop) > stop);
    check(call(s, own, "open", "{}"), "code", "busy"); /* cleanup still owns the slot */
    atomic_store(&f.time, 64 * SEC);
    host_pty_wake(f.pty);
    WAIT(&f, atomic_load(&f.force) == 1);
    notify(&f, new_gen, HOST_PTY_CLEANUP_FAILED, 0);
    WAIT(&f, atomic_load(&f.released) == 2);
    MD_CHECK(!host_pty_ready(f.pty));
    check(call(s, own, "open", "{}"), "code", "denied");
    md_mcp_server_destroy(s);
    clear(&f);
}

static void test_stream(void);

/* Wait for the existing asynchronous stderr sink, not for a timer or a
 * process exit (the audit writer is deliberately detached). */
static void test_audit(void)
{
    int capture[2];
    int original = dup(STDERR_FILENO);
    if (original < 0 || pipe(capture) < 0) {
        MD_CHECK(false);
        if (original >= 0) close(original);
        return;
    }
    int redirected = dup2(capture[1], STDERR_FILENO);
    close(capture[1]);
    if (redirected != STDERR_FILENO) {
        MD_CHECK(false);
        close(original);
        close(capture[0]);
        return;
    }

    test_mcp();
    test_stream(); /* includes targeted Stop after exit, before EOF dequeue */
    char log[16384] = {0};
    size_t used = 0;
    uint64_t deadline = md_monotonic_ns() + 5 * SEC;
    const char *last, *local;
    const char target[] = "stop owner_class=viewer transport=stream generation=2 reason=local_stop ";
    for (;;) {
        last = strstr(log, "reason=unconfirmed");
        local = strstr(log, target);
        if (last && strchr(last, '\n') && local && strchr(local, '\n')) break;
        uint64_t now = md_monotonic_ns();
        if (now >= deadline || used == sizeof(log) - 1) break;
        struct pollfd ready = {capture[0], POLLIN, 0};
        if (poll(&ready, 1, (int)((deadline - now + 999999) / 1000000)) != 1) break;
        ssize_t n = read(capture[0], log + used, sizeof(log) - used - 1);
        if (n <= 0) break;
        used += (size_t)n;
    }
    MD_CHECK(dup2(original, STDERR_FILENO) == STDERR_FILENO);
    close(original);
    close(capture[0]);

    MD_CHECK(last && strchr(last, '\n'));
    MD_CHECK(local && strchr(local, '\n') && !strstr(local + sizeof(target) - 1, target));
    MD_CHECK(strstr(log, "open owner_class=local transport=stdio"));
    MD_CHECK(strstr(log, "open owner_class=live_nip98 transport=nip98"));
    MD_CHECK(strstr(log, "refusal owner_class=local transport=stdio"));
    MD_CHECK(strstr(log, "exit owner_class=local transport=stdio"));
    MD_CHECK(strstr(log, "stop owner_class=local transport=stdio"));
    MD_CHECK(strstr(log, "close owner_class=local transport=stdio generation=1 reason=complete duration_ms=1000 "));
    MD_CHECK(strstr(log, "input=5 written=5 output="));
    MD_CHECK(strstr(log, "exited=1 exit_code=7 exit_signal=0"));
    MD_CHECK(!strstr(log, "abcd") && !strstr(log, "YWJjZA=="));
    MD_CHECK(!strstr(log, "not-a-window-title") && !strstr(log, "example.invalid"));
    MD_CHECK(!strstr(log, "aaaaaaaaaaaaaaaa"));
}

typedef struct {
    unsigned states, credits, chunks;
    uint64_t position;
    uint32_t window;
    bool reject, real;
    int exit_code;
    size_t output_size;
    char output[8192];
    MdFeatureSendClass state_class;
    MdSendQueue *queue;
    char state[16], code[32];
} Wire;

static bool send_wire(void *data, const MdFeatureFrame *frame, MdFeatureSendClass kind, bool discard)
{
    Wire *w = data;
    if (discard && w->queue) md_feature_queue_cancel_for_replacement(w->queue, frame->operation_id);
    if (w->real && w->queue && frame->kind == MD_FEATURE_DATA) {
        /* Hold the trailing DATA in the real writer queue until Stop. */
        char pending[MD_FEATURE_DATA_MAX + 1];
        memcpy(pending, frame->body, frame->body_len);
        pending[frame->body_len] = 0;
        if (!strstr(pending, "echo-real")) return false;
    }
    if (w->reject || (w->queue && !md_feature_queue_push(w->queue, frame, MD_FEATURE_HOST, 3, kind, 0))) return false;
    if (frame->kind == MD_FEATURE_STATE) {
        cJSON *json = md_feature_parse_json(frame);
        MD_CHECK(json != NULL);
        ++w->states;
        w->state_class = kind;
        snprintf(w->state, sizeof(w->state), "%s", str(json, "state"));
        snprintf(w->code, sizeof(w->code), "%s", str(json, "code"));
        const cJSON *exit_code = get(json, "exit_code"); /* absent or null before exit */
        w->exit_code = cJSON_IsNumber(exit_code) ? (int)exit_code->valuedouble : 0;
        cJSON_Delete(json);
    } else if (frame->kind == MD_FEATURE_CREDIT) {
        MD_CHECK(!strcmp(w->state, "open"));
        ++w->credits;
        w->position = frame->position;
        w->window = frame->value;
    } else if (frame->kind == MD_FEATURE_DATA) {
        MD_CHECK(!strcmp(w->state, "open"));
        if (w->real) {
            MD_CHECK(frame->position == w->output_size);
            MD_CHECK(w->output_size + frame->body_len < sizeof(w->output));
            memcpy(w->output + w->output_size, frame->body, frame->body_len);
            w->output_size += frame->body_len;
        } else {
            MD_CHECK(frame->position == w->chunks * MD_FEATURE_DATA_MAX);
            MD_CHECK(frame->body_len == MD_FEATURE_DATA_MAX && frame->body[0] == 'x');
        }
        ++w->chunks;
    } else abort();
    return true;
}

static MdFeatureAdmission viewer(Fake *f, MdFeatureOperations *ops, Wire *wire, MdFeatureKind kind,
                                uint64_t id, uint64_t position, uint32_t value, const char *body)
{
    size_t len = body ? strlen(body) : 0;
    MdFeatureFrame in = {.feature = MD_WIRE_SHELL, .kind = kind, .operation_id = id,
        .position = position, .value = value, .body = (const uint8_t *)body, .body_len = len};
    uint8_t bytes[MD_FEATURE_PAYLOAD_MAX];
    size_t n = md_feature_encode(&in, bytes, sizeof(bytes));
    MD_CHECK(n != 0);
    MdFeatureFrame decoded;
    MdFeatureOperation *op;
    cJSON *json;
    MdFeatureAdmission result = md_feature_receive(ops, bytes, n, MD_FEATURE_VIEWER,
        MD_FEATURE_SHELL, MD_FEATURE_SHELL, &decoded, &op, &json);
    if (result != MD_FEATURE_CLOSE && result != MD_FEATURE_DROP)
        host_pty_stream_receive(f->pty, 3, "peer", &decoded, op, json, result, send_wire, wire);
    cJSON_Delete(json);
    return result;
}

#ifdef MD_HAVE_VIEWER_TERMINAL
typedef struct {
    Fake *fake;
    MdFeatureOperations host, client;
    MdTerminalView terminal;
    unsigned key_ups;
} TerminalFixture;

static bool viewer_recv(void *user, const MdFeatureFrame *f, MdFeatureSendClass cls, bool discard)
{
    (void)cls;
    (void)discard;
    TerminalFixture *t = user;
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    size_t len = md_feature_encode(f, wire, sizeof(wire));
    MdFeatureFrame decoded;
    MdFeatureOperation *op;
    cJSON *json;
    MD_CHECK(md_feature_receive(&t->client, wire, len, MD_FEATURE_HOST,
        MD_FEATURE_SHELL, MD_FEATURE_SHELL, &decoded, &op, &json) == MD_FEATURE_DISPATCH);
    MD_CHECK(md_terminal_receive(&t->terminal, &decoded, json));
    cJSON_Delete(json);
    return true;
}

static bool viewer_send(void *user, const MdFeatureFrame *f, MdFeatureSendClass cls)
{
    (void)cls;
    TerminalFixture *t = user;
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    size_t len = md_feature_encode(f, wire, sizeof(wire));
    MdFeatureFrame decoded;
    MdFeatureOperation *op;
    cJSON *json;
    MdFeatureAdmission result = md_feature_receive(&t->host, wire, len, MD_FEATURE_VIEWER,
        MD_FEATURE_SHELL, MD_FEATURE_SHELL, &decoded, &op, &json);
    MD_CHECK(result == MD_FEATURE_DISPATCH);
    host_pty_stream_receive(t->fake->pty, 3, "peer", &decoded, op, json, result, viewer_recv, t);
    cJSON_Delete(json);
    return true;
}

static void fixture_key(void *user, uint8_t event, uint8_t detail, int16_t x,
                        int16_t y, const char *name)
{
    (void)detail; (void)x; (void)y; (void)name;
    TerminalFixture *t = user;
    if (event == MD_INPUT_EV_KEY_UP) ++t->key_ups;
}

static void test_terminal_viewer(void)
{
    Fake f = {0};
    init(&f);
    MD_CHECK(host_pty_register(f.pty, &launcher, &f));
    TerminalFixture t = {.fake = &f};
    MdTerminalView *v = &t.terminal;
    MD_CHECK(!md_terminal_start(v, &t.client, 1, MD_FEATURE_SHELL, 0, viewer_send, &t));
    MD_CHECK(md_terminal_start(v, &t.client, 1, MD_FEATURE_SHELL, MD_FEATURE_SHELL, viewer_send, &t));
    WAIT(&f, atomic_load(&f.gen) != 0);
    uint64_t gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_SPAWNED, 0);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    MD_CHECK(v->op->opened && v->screen);
    md_terminal_pump(v);

    MdViewerInput desktop = {0};
    SDL_Event key = {.key = {.type = SDL_KEYDOWN,
        .keysym = {.sym = SDLK_c, .scancode = SDL_SCANCODE_C}}};
    MD_CHECK(!md_terminal_event(v, &key, 1));
    md_viewer_input_event(&desktop, &key, true, false, false, 0, 0, 0, fixture_key, &t);
    v->w = v->h = 50;
    SDL_Event click = {.button = {.type = SDL_MOUSEBUTTONDOWN, .button = SDL_BUTTON_LEFT, .x = 5, .y = 5}};
    MD_CHECK(md_terminal_event(v, &click, 0) && v->focus_pending && !v->focused);
    md_terminal_resolve_focus(v, false); /* click covered by another window */
    MD_CHECK(!v->focused && !md_terminal_event(v, &key, 1));
    MD_CHECK(md_terminal_event(v, &click, 0));
    md_terminal_resolve_focus(v, true);
    MD_CHECK(v->focused);
    md_viewer_input_release(&desktop, true, true, fixture_key, &t);
    MD_CHECK(t.key_ups == 1 && !desktop.keys[SDL_SCANCODE_C]);
    MD_CHECK(md_terminal_event(v, &key, 1));
    key.key.keysym.sym = SDLK_x;
    MD_CHECK(md_terminal_event(v, &key, 4));
    SDL_Event text = {.text = {.type = SDL_TEXTINPUT, .text = "é"}};
    MD_CHECK(md_terminal_event(v, &text, 0));
    md_terminal_pump(v);
    atomic_store(&f.budget, 5);
    notify(&f, gen, HOST_PTY_WRITABLE, 0);
    WAIT(&f, atomic_load(&f.input) == 5);
    char bytes[5];
    MD_CHECK(read(f.sockets[1], bytes, sizeof(bytes)) == 5);
    MD_CHECK(!memcmp(bytes, "\003\033xé", 5));
    key.key.keysym.sym = SDLK_ESCAPE;
    MD_CHECK(!md_terminal_event(v, &key, 0) && !v->focused);
    MD_CHECK(!md_terminal_event(v, &text, 0));
    md_terminal_event(v, &click, 0);
    md_terminal_resolve_focus(v, true);
    key.key.keysym.sym = SDLK_F1;
    MD_CHECK(!md_terminal_event(v, &key, 0) && !v->focused);

    v->want_cols = 90; v->want_rows = 30;
    md_terminal_pump(v);
    WAIT(&f, atomic_load(&f.cols) == 90);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    int rows, cols;
    vterm_get_size(v->vt, &rows, &cols);
    MD_CHECK(rows == 30 && cols == 90);

    const char output[] = "\033[?1049hé";
    MD_CHECK(write(f.sockets[1], output, sizeof(output) - 1) == sizeof(output) - 1);
    notify(&f, gen, HOST_PTY_READABLE, 0);
    WAIT(&f, atomic_load(&f.drained) == sizeof(output) - 1);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    VTermScreenCell cell;
    MD_CHECK(vterm_screen_get_cell(v->screen, (VTermPos){0, 0}, &cell) && cell.chars[0] == 0xe9);
    md_terminal_pump(v);
    MD_CHECK(v->op->flow[MD_FEATURE_HOST].consumed == sizeof(output) - 1);
    MD_CHECK(md_terminal_stop(v) && !v->focused && v->closing);
    WAIT(&f, atomic_load(&f.stop) == 1);
    notify(&f, gen, HOST_PTY_EXITED, 0);
    notify(&f, gen, HOST_PTY_CLEANED, 0);
    WAIT(&f, atomic_load(&f.released) == 1);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    MD_CHECK(!v->op && !v->screen && !strcmp(v->status, "Terminal stopped"));
    host_pty_stream_terminal_dequeued(f.pty, 3, &t.host, 1);
    MD_CHECK(md_terminal_start(v, &t.client, 2, MD_FEATURE_SHELL, MD_FEATURE_SHELL, viewer_send, &t));
    WAIT(&f, atomic_load(&f.gen) != gen);
    gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_SPAWNED, 0);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    md_terminal_pump(v);
    MD_CHECK(write(f.sockets[1], "z", 1) == 1);
    MD_CHECK(shutdown(f.sockets[1], SHUT_WR) == 0);
    notify(&f, gen, HOST_PTY_READABLE, 0);
    WAIT(&f, atomic_load(&f.eof));
    notify(&f, gen, HOST_PTY_EXITED, 0);
    notify(&f, gen, HOST_PTY_CLEANED, 0);
    WAIT(&f, atomic_load(&f.released) == 2);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    MD_CHECK(!v->op && v->screen && !strcmp(v->status, "Terminal exited (EOF)"));
    MD_CHECK(vterm_screen_get_cell(v->screen, (VTermPos){0, 0}, &cell) && cell.chars[0] == 'z');
    host_pty_stream_terminal_dequeued(f.pty, 3, &t.host, 2);
    md_terminal_clear(v, "Terminal disconnected");
    MD_CHECK(!v->screen && !v->focused);
    md_feature_operations_clear(&t.client);
    md_feature_operations_clear(&t.host);
    clear(&f);
}

static void read_exact(int fd, char *buf, size_t len)
{
    for (size_t got = 0; got < len;) {
        ssize_t n = read(fd, buf + got, len - got);
        MD_CHECK(n > 0);
        if (n <= 0) return;
        got += (size_t)n;
    }
}

/* Let the fake PTY take len bytes and check they are exactly want. Drain
 * the socket as the host writes: like a PTY it holds only so much (Linux
 * charges each of the fake's 2-byte writes a whole buffer). */
static void expect_input(Fake *f, uint64_t gen, unsigned *total, const char *want, size_t len)
{
    char got[8192];
    MD_CHECK(len <= sizeof(got));
    if (len > sizeof(got)) return;
    atomic_store(&f->budget, (unsigned)len);
    size_t have = 0;
    while (have < len) {
        size_t seen = atomic_load(&f->input) - *total;
        if (seen == have) {
            notify(f, gen, HOST_PTY_WRITABLE, 0);
            WAIT(f, atomic_load(&f->input) - *total > have);
            seen = atomic_load(&f->input) - *total;
        }
        MD_CHECK(seen <= len);
        if (seen > len) return;
        read_exact(f->sockets[1], got + have, seen - have);
        have = seen;
    }
    *total += (unsigned)len;
    MD_CHECK(!memcmp(got, want, len));
}

/* md-z9jj: pasted text reaches the host's terminal as typed input. */
static void test_terminal_paste(void)
{
    Fake f = {0};
    init(&f);
    MD_CHECK(host_pty_register(f.pty, &launcher, &f));
    TerminalFixture t = {.fake = &f};
    MdTerminalView *v = &t.terminal;
    MD_CHECK(!md_terminal_paste(v, "no terminal yet"));
    MD_CHECK(md_terminal_start(v, &t.client, 1, MD_FEATURE_SHELL, MD_FEATURE_SHELL, viewer_send, &t));
    WAIT(&f, atomic_load(&f.gen) != 0);
    uint64_t gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_SPAWNED, 0);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    MD_CHECK(v->op->opened);
    md_terminal_pump(v);
    unsigned total = 0;

    /* Lines end in CR, as typed. */
    MD_CHECK(md_terminal_paste(v, "echo a\nb\r\nc"));
    expect_input(&f, gen, &total, "echo a\rb\rc", 10);
    MD_CHECK(!md_terminal_paste(v, ""));

    /* The host's program asks for bracketed paste (DECSET 2004). */
    const char on[] = "\033[?2004h";
    MD_CHECK(write(f.sockets[1], on, sizeof(on) - 1) == sizeof(on) - 1);
    notify(&f, gen, HOST_PTY_READABLE, 0);
    WAIT(&f, atomic_load(&f.drained) == sizeof(on) - 1);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    md_terminal_pump(v);
    /* An end marker inside the text cannot close the paste early. */
    MD_CHECK(md_terminal_paste(v, "x\033[201~y\n"));
    expect_input(&f, gen, &total, "\033[200~x[201~y\r\033[201~", 20);

    /* More than the 4 KiB input buffer arrives whole and in order, and a
     * key typed after it follows it. */
    static char big[6001], want[6013];
    for (size_t i = 0; i < 6000; ++i) big[i] = (char)('a' + i % 26);
    memcpy(want, "\033[200~", 6);
    memcpy(want + 6, big, 6000);
    memcpy(want + 6006, "\033[201~k", 7);
    MD_CHECK(md_terminal_paste(v, big));
    v->w = v->h = 50;
    SDL_Event click = {.button = {.type = SDL_MOUSEBUTTONDOWN, .button = SDL_BUTTON_LEFT, .x = 5, .y = 5}};
    MD_CHECK(md_terminal_event(v, &click, 0));
    md_terminal_resolve_focus(v, true);
    SDL_Event text = {.text = {.type = SDL_TEXTINPUT, .text = "k"}};
    MD_CHECK(v->focused && md_terminal_event(v, &text, 0));
    md_terminal_pump(v);
    expect_input(&f, gen, &total, want, sizeof(want));

    /* The platform chord pastes the clipboard; Ctrl+V alone is ^V. */
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");
    MD_CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    MD_CHECK(SDL_SetClipboardText("from clipboard") == 0);
    SDL_Event paste = {.key = {.type = SDL_KEYDOWN,
        .keysym = {.sym = SDLK_v, .scancode = SDL_SCANCODE_V}}};
#ifdef __APPLE__
    const unsigned chord = 8;       /* Cmd */
#else
    const unsigned chord = 1 | 2;   /* Ctrl+Shift */
#endif
    MD_CHECK(md_terminal_event(v, &paste, chord));
    expect_input(&f, gen, &total, "\033[200~from clipboard\033[201~", 26);
    MD_CHECK(md_terminal_event(v, &paste, 1));
    md_terminal_pump(v);
    expect_input(&f, gen, &total, "\026", 1);
    SDL_Quit();

    char *huge = malloc(MD_TERM_PASTE_MAX + 2);
    MD_CHECK(huge != NULL);
    if (huge) {
        memset(huge, 'h', MD_TERM_PASTE_MAX + 1);
        huge[MD_TERM_PASTE_MAX + 1] = '\0';
        MD_CHECK(!md_terminal_paste(v, huge) && strstr(v->status, "1 MiB"));
        free(huge);
    }
    md_terminal_pump(v);
    MD_CHECK(atomic_load(&f.input) == total && !v->paste && !v->input_len);

    MD_CHECK(md_terminal_stop(v) && v->closing);
    MD_CHECK(!md_terminal_paste(v, "after stop"));
    WAIT(&f, atomic_load(&f.stop) == 1);
    notify(&f, gen, HOST_PTY_EXITED, 0);
    notify(&f, gen, HOST_PTY_CLEANED, 0);
    WAIT(&f, atomic_load(&f.released) == 1);
    host_pty_stream_pump(f.pty, 3, &t.host, viewer_recv, &t);
    host_pty_stream_terminal_dequeued(f.pty, 3, &t.host, 1);
    const char *responses[] = {
        "{\"state\":\"failed\",\"code\":\"cancelled\"}",
        "{\"state\":\"failed\",\"code\":\"disarmed\"}"
    };
    const char *statuses[] = {"Terminal stopped", "Shell access was stopped on the host"};
    for (unsigned i = 0; i < 2; ++i) {
        /* Inject the terminal state for a request already started by the viewer. */
        v->op = &t.client.active[0];
        *v->op = (MdFeatureOperation){.id = i + 10, .feature = MD_WIRE_SHELL};
        v->status = "Starting…";
        const MdFeatureFrame fail = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_STATE,
            .operation_id = v->op->id};
        cJSON *state = cJSON_Parse(responses[i]);
        MD_CHECK(md_terminal_receive(v, &fail, state) && !v->op && !strcmp(v->status, statuses[i]));
        cJSON_Delete(state);
    }
    md_terminal_clear(v, NULL);
    md_feature_operations_clear(&t.client);
    md_feature_operations_clear(&t.host);
    clear(&f);
}
#endif

static void test_stream(void)
{
    Fake f = {0};
    init(&f);
    MD_CHECK(host_pty_register(f.pty, &launcher, &f));
    MdFeatureOperations ops = {0};
    Wire w = {0};
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_START, 1, 0, 0, "{\"rows\":10}") == MD_FEATURE_DISPATCH);
    WAIT(&f, atomic_load(&f.gen) != 0);
    uint64_t gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_SPAWNED, 0);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(w.states == 1 && w.credits == 1 && w.position == 0 && w.window <= HOST_PTY_INPUT_MAX);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_DATA, 1, 0, 0, "abc") == MD_FEATURE_DISPATCH);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(w.credits == 1); /* queued but not consumed by PTY */
    atomic_store(&f.budget, 2);
    notify(&f, gen, HOST_PTY_WRITABLE, 0);
    WAIT(&f, atomic_load(&f.input) == 2);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(w.credits == 2 && w.position == 2);

    atomic_store(&f.synthetic, HOST_PTY_OUTPUT_MAX);
    notify(&f, gen, HOST_PTY_READABLE, 0);
    WAIT(&f, atomic_load(&f.synthetic) == 0);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(w.chunks == 0);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_CREDIT, 1, 0, MD_FEATURE_DATA_MAX, NULL) == MD_FEATURE_DISPATCH);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(w.chunks == 1);
    /* Queueing to TCP without receiver consumption must not reset stall. */
    atomic_store(&f.time, 11 * SEC);
    host_pty_wake(f.pty);
    WAIT(&f, atomic_load(&f.stop) == 1);
    notify(&f, gen, HOST_PTY_EXITED, 1);
    notify(&f, gen, HOST_PTY_CLEANED, 0);
    WAIT(&f, atomic_load(&f.released) == 1);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(!strcmp(w.state, "failed") && !strcmp(w.code, "timeout"));
    host_pty_stream_terminal_dequeued(f.pty, 3, &ops, 1);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_CREDIT, 1, MD_FEATURE_DATA_MAX, MD_FEATURE_DATA_MAX, NULL) == MD_FEATURE_DROP);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_START, 1, 0, 0, "{}") == MD_FEATURE_CLOSE);
    w.chunks = 0;
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_START, 2, 0, 0, "{}") == MD_FEATURE_DISPATCH);
    WAIT(&f, atomic_load(&f.gen) != gen);
    gen = atomic_load(&f.gen);
    notify(&f, gen, HOST_PTY_SPAWNED, 0);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_COMMAND, 2, 0, 0,
                    "{\"op\":\"resize\",\"cols\":30,\"rows\":7}") == MD_FEATURE_DISPATCH);
    WAIT(&f, atomic_load(&f.rows) == 7);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    atomic_store(&f.synthetic, MD_FEATURE_DATA_MAX);
    MD_CHECK(shutdown(f.sockets[1], SHUT_WR) == 0);
    notify(&f, gen, HOST_PTY_READABLE, 0);
    WAIT(&f, atomic_load(&f.eof) && atomic_load(&f.stop) == 2);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_COMMAND, 2, 0, 0,
                    "{\"op\":\"interrupt\"}") == MD_FEATURE_DISPATCH);
    notify(&f, gen, HOST_PTY_CLEANED, 0);
    MD_CHECK(atomic_load(&f.released) == 1); /* EOF+cleanup is not exit status */
    notify(&f, gen, HOST_PTY_EXITED, 0);
    WAIT(&f, atomic_load(&f.released) == 2);
    Wire refusal = {0};
    MD_CHECK(viewer(&f, &ops, &refusal, MD_FEATURE_START, 3, 0, 0, "{}") == MD_FEATURE_DISPATCH);
    MD_CHECK(!strcmp(refusal.code, "busy")); /* stream's unsent final output owns its reservation */
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(!strcmp(w.state, "open") && w.chunks == 0);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_CREDIT, 2, 0, MD_FEATURE_DATA_MAX, NULL) == MD_FEATURE_DISPATCH);
    MdSendPacket packets[MD_FEATURE_QUEUE_SLOTS];
    MdSendQueue queue = {.slots = packets, .capacity = MD_FEATURE_QUEUE_SLOTS};
    w.queue = &queue;
    MD_CHECK(md_feature_queue_reserve(&queue, 2));
    uint8_t *reservation = queue.terminals[0].data;
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(!strcmp(w.state, "closed") && w.chunks == 1 && queue.count == 2);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_COMMAND, 2, 0, 0, "{\"op\":\"close\"}") == MD_FEATURE_DISPATCH);
    MD_CHECK(queue.count == 1 && queue.slots[queue.head].terminal && queue.slots[queue.head].data == reservation);
    w.queue = NULL;
    md_send_queue_clear(&queue);
    /* Process cleanup has finished but the writer still owns final bytes.
     * The status ID remains usable until terminal dequeue. */
    uint64_t status_id = 0, wire_id = 0;
    pthread_mutex_lock(&f.services.status_mu);
    for (size_t i = 0; i < HOST_FEATURE_ACTIVITY_LIMIT; ++i)
        if (f.services.operations[i].feature == MD_FEATURE_SHELL) status_id = f.services.operations[i].id;
    pthread_mutex_unlock(&f.services.status_mu);
    MD_CHECK(status_id && f.services.pty.stop_operation(f.pty, status_id, &wire_id) && wire_id == 2);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) if (ops.active[i].id == wire_id) {
        ops.active[i].terminal_queued = false;
        ops.active[i].service_error = MD_MCP_CANCELLED;
    }
    w.reject = true;
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    w.reject = false;
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &w);
    MD_CHECK(!strcmp(w.code, "cancelled"));
    host_pty_stream_terminal_dequeued(f.pty, 3, &ops, wire_id);
    MD_CHECK(!f.services.pty.stop_operation(f.pty, status_id, NULL));

    Wire pressured = {.reject = true};
    MD_CHECK(viewer(&f, &ops, &pressured, MD_FEATURE_START, 4, 0, 0,
                    "{\"invalid\":true}") == MD_FEATURE_DISPATCH);
    MD_CHECK(!pressured.states);
    pressured.reject = false;
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &pressured);
    MD_CHECK(pressured.states == 1 && !strcmp(pressured.code, "invalid_args") &&
        pressured.state_class == MD_SEND_TERMINAL);
    host_pty_stream_terminal_dequeued(f.pty, 3, &ops, 4);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        ops.active[i] = (MdFeatureOperation){.id = i + 20, .feature = MD_WIRE_SCREENSHOT};
    MD_CHECK(viewer(&f, &ops, &pressured, MD_FEATURE_START, 5, 0, 0, "{}") == MD_FEATURE_BUSY);
    MD_CHECK(!strcmp(pressured.code, "busy") && pressured.state_class == MD_SEND_REFUSAL);
    md_feature_operations_clear(&ops);
    clear(&f);
}

static void test_limits(void)
{
    Fake f = {0};
    init(&f);
    MD_CHECK(host_pty_register(f.pty, &launcher, &f));
    MdMcpContextConfig cfg = {.enabled = MD_FEATURE_SHELL, .stdio = MD_FEATURE_SHELL,
        .providers = &host_pty_mcp_providers, .provider_context = f.pty};
    MdMcpServer *s = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &cfg, .write_fn = capture});
    MD_CHECK(s && !host_pty_register_tools(s, f.pty));
    md_test_mcp_handshake(s);
    MdMcpCaller a = {.caps = MD_CAP_AGENT, .connection = 1, .provenance = MD_MCP_STDIO};
    MdMcpCaller b = a, c = a;
    b.connection = 2; c.connection = 3;
    cJSON *result = call(s, a, "open", "{}");
    char target[80];
    snprintf(target, sizeof(target), "{\"handle\":\"%s\"}", str(result, "handle"));
    check(result, "state", "pending");
    WAIT(&f, atomic_load(&f.gen) == 1);
    check(call(s, b, "open", "{}"), "state", "pending");
    WAIT(&f, atomic_load(&f.gen) == 2);
    check(call(s, c, "open", "{}"), "code", "busy");
    /* Touch A just before the idle deadline. B, with no interaction, closes. */
    atomic_store(&f.time, 300 * SEC);
    check(call(s, a, "snapshot", target), "state", "pending");
    atomic_store(&f.time, 301 * SEC);
    host_pty_wake(f.pty);
    WAIT(&f, atomic_load(&f.stop) == 1);
    notify(&f, 2, HOST_PTY_CLEANED, 0);
    for (uint64_t t = 599; t < 1801; t += 299) {
        atomic_store(&f.time, t * SEC);
        check(call(s, a, "snapshot", target), "state", "pending");
    }
    atomic_store(&f.time, 1801 * SEC);
    host_pty_wake(f.pty);
    WAIT(&f, atomic_load(&f.stop) == 2);
    notify(&f, 1, HOST_PTY_CLEANED, 0);
    md_mcp_server_destroy(s);
    clear(&f);
}

static void test_cohost(void)
{
    Fake f = {0};
    init(&f);
    host_pty_attach(&f.services, NULL);
    MD_CHECK(f.services.pty.instance == f.pty && host_pty_register(f.pty, &launcher, &f));
    MdMcpContextConfig cfg = {.enabled = MD_FEATURE_SHELL, .stdio = MD_FEATURE_SHELL,
        .providers = &host_pty_mcp_providers, .provider_context = f.services.pty.instance};
    MdMcpServer *s = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &cfg, .write_fn = capture});
    MD_CHECK(s && !host_pty_register_tools(s, f.services.pty.instance));
    md_test_mcp_handshake(s);
    MdMcpCaller own = {.caps = MD_CAP_AGENT, .connection = 1, .provenance = MD_MCP_STDIO};
    cJSON *meta = call(s, own, "open", "{}");
    char target[80];
    snprintf(target, sizeof(target), "{\"handle\":\"%s\"}", str(meta, "handle"));
    check(meta, "state", "pending");
    WAIT(&f, atomic_load(&f.gen) == 1);
    notify(&f, 1, HOST_PTY_SPAWNED, 0);

    MdFeatureOperations ops = {0};
    Wire wire = {0};
    MD_CHECK(viewer(&f, &ops, &wire, MD_FEATURE_START, 1, 0, 0, "{}") == MD_FEATURE_DISPATCH);
    WAIT(&f, atomic_load(&f.gen) == 2);
    MdMcpCaller third = own;
    third.connection = 2;
    check(call(s, third, "open", "{}"), "code", "busy"); /* one MCP + one viewer */

    MdMcpReply queued = {0};
    char rpc[256];
    snprintf(rpc, sizeof(rpc), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"metadesk_shell_snapshot\",\"arguments\":%s}}", target);
    MD_CHECK(md_mcp_server_handle_caller(s, rpc, strlen(rpc), NULL, NULL, own, &queued) == 0);
    MD_CHECK(queued.outcome.payload && md_mcp_reply_can_deliver(&queued));
    check(call(s, own, "close", target), "state", "pending");
    /* The caller still has shell. W1.2's authority recheck alone would let
     * the pre-close screen through; this checks the PTY payload fence. */
    MD_CHECK(!md_mcp_reply_can_deliver(&queued));
    md_mcp_reply_clear(&queued);
    WAIT(&f, atomic_load(&f.stop) == 1);

    md_mcp_server_fence(s);
    host_services_fence(&f.services);
    host_services_invalidate(&f.services);
    MD_CHECK(!host_pty_ready(f.pty));
    md_mcp_context_stop(md_mcp_server_context(s));
    host_services_wake(&f.services);
    host_services_stop(&f.services);
    MD_CHECK(!host_pty_ready(f.pty));
    WAIT(&f, atomic_load(&f.stop) == 2);
    notify(&f, 1, HOST_PTY_EXITED, 0);
    notify(&f, 1, HOST_PTY_CLEANED, 0);
    notify(&f, 2, HOST_PTY_CLEANED, 0);
    md_feature_operations_clear(&ops);
    md_mcp_server_destroy(s);
    clear(&f);
}

static const cJSON *shell_row(MdHostAccess *access, cJSON **status)
{
    *status = cJSON_CreateObject();
    access->feature_snapshot(access->feature_data, *status);
    const cJSON *row;
    cJSON_ArrayForEach(row, get(*status, "feature_status"))
        if (!strcmp(str(row, "feature"), "shell")) return row;
    abort();
}

static int shell_operations(MdHostAccess *access)
{
    cJSON *status;
    const cJSON *row = shell_row(access, &status);
    int count = cJSON_GetArraySize(get(row, "operations"));
    cJSON_Delete(status);
    return count;
}

static void test_local_stop(void)
{
    Fake f = {0};
    init(&f);
    MdHostAccess access;
    MD_CHECK(md_host_access_init(&access) == 0);
    host_services_bind_status(&f.services, &access);
    cJSON *status;
    const cJSON *row = shell_row(&access, &status);
    MD_CHECK(!strcmp(str(row, "state"), "disabled") && cJSON_IsFalse(get(row, "armed")));
    cJSON_Delete(status);
    MD_CHECK(host_pty_register(f.pty, &launcher, &f));
    row = shell_row(&access, &status);
    MD_CHECK(!strcmp(str(row, "state"), "ready") && cJSON_IsTrue(get(row, "armed")));
    cJSON_Delete(status);

    MdFeatureOperations ops = {0};
    Wire wire = {0};
    MD_CHECK(viewer(&f, &ops, &wire, MD_FEATURE_START, 1, 0, 0, "{}") == MD_FEATURE_DISPATCH);
    WAIT(&f, atomic_load(&f.gen) == 1);
    notify(&f, 1, HOST_PTY_SPAWNED, 0);
    MdMcpContextConfig cfg = {.enabled = MD_FEATURE_SHELL, .stdio = MD_FEATURE_SHELL,
        .providers = &host_pty_mcp_providers, .provider_context = f.pty};
    MdMcpServer *s = md_mcp_server_create(&(MdMcpServerConfig){.contextual = &cfg, .write_fn = capture});
    MD_CHECK(s && !host_pty_register_tools(s, f.pty));
    host_services_set_mcp(&f.services, md_mcp_server_context(s));
    md_test_mcp_handshake(s);
    MdMcpCaller own = {.caps = MD_CAP_AGENT, .connection = 1, .provenance = MD_MCP_STDIO};
    check(call(s, own, "open", "{}"), "state", "pending");
    WAIT(&f, atomic_load(&f.gen) == 2);
    notify(&f, 2, HOST_PTY_SPAWNED, 0);

    row = shell_row(&access, &status);
    MD_CHECK(!strcmp(str(row, "state"), "active"));
    const cJSON *activity = get(row, "operations");
    MD_CHECK(cJSON_GetArraySize(activity) == 2);
    const cJSON *viewer_op = cJSON_GetArrayItem(activity, 0), *mcp_op = cJSON_GetArrayItem(activity, 1);
    MD_CHECK(!strcmp(str(viewer_op, "transport"), "stream") && !strcmp(str(viewer_op, "owner_class"), "viewer"));
    MD_CHECK(!strcmp(str(mcp_op, "transport"), "stdio") && !strcmp(str(mcp_op, "owner_class"), "local"));
    /* The local snapshot names the owner: viewer peer or stdio connection. */
    MD_CHECK(!strcmp(str(viewer_op, "owner_pubkey"), "peer") && !get(viewer_op, "owner_connection"));
    MD_CHECK(!strcmp(str(mcp_op, "owner_connection"), "1") && !get(mcp_op, "owner_pubkey"));
    MD_CHECK(!strcmp(str(viewer_op, "direction"), "bidirectional") &&
             !strcmp(str(mcp_op, "direction"), "bidirectional"));
    uint64_t id = strtoull(str(viewer_op, "operation_id"), NULL, 10);
    MD_CHECK(id != 0);
    cJSON_Delete(status);

    MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SHELL, id));
    WAIT(&f, atomic_load(&f.stop) == 1);
    MD_CHECK(host_pty_ready(f.pty) && shell_operations(&access) == 2);
    notify(&f, 1, HOST_PTY_EXITED, 0);
    notify(&f, 1, HOST_PTY_CLEANED, 0);
    WAIT(&f, atomic_load(&f.released) == 1);
    host_pty_stream_pump(f.pty, 3, &ops, send_wire, &wire);
    MD_CHECK(!strcmp(wire.code, "cancelled") && shell_operations(&access) == 2);
    host_pty_stream_terminal_dequeued(f.pty, 3, &ops, 1);
    MD_CHECK(shell_operations(&access) == 1);
    const char *error = access.feature_stop(access.feature_data, MD_FEATURE_SHELL, id);
    MD_CHECK(error && !strcmp(error, "not_found"));

    MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SHELL, 0));
    WAIT(&f, atomic_load(&f.stop) == 2);
    MD_CHECK(!host_pty_ready(f.pty));
    check(call(s, own, "open", "{}"), "code", "denied");
    notify(&f, 2, HOST_PTY_EXITED, 0);
    notify(&f, 2, HOST_PTY_CLEANED, 0);
    WAIT(&f, !shell_operations(&access));
    host_services_status_arm(&f.services, MD_FEATURE_SHELL); /* cannot re-arm locally stopped shell */
    row = shell_row(&access, &status);
    MD_CHECK(!strcmp(str(row, "state"), "disabled") && cJSON_IsFalse(get(row, "armed")));
    cJSON_Delete(status);
    host_services_set_mcp(&f.services, NULL);
    md_mcp_server_destroy(s);
    md_feature_operations_clear(&ops);
    clear(&f);
    md_host_access_destroy(&access);
}

#ifdef HAVE_PTY_POSIX
typedef struct { Fake *f; MdHostAccess *access; MdFeatureOperations *ops; Wire *w; } RealStop;

static bool real_pump(Fake *f, MdFeatureOperations *ops, Wire *w)
{
    host_pty_stream_pump(f->pty, 3, ops, send_wire, w);
    return true;
}

#define PUMP_WAIT(f, ops, w, predicate) WAIT(f, real_pump(f, ops, w) && (predicate))

static bool whole_stop(void *data, uint32_t feature, uint64_t id)
{
    RealStop *ctx = data;
    MD_CHECK(feature == MD_FEATURE_SHELL && !id);
    atomic_fetch_or(&ctx->f->services.disarmed, feature);
    md_host_access_remove_features(ctx->access, feature);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ctx->ops->active[i];
        if (op->id && ctx->w->queue) {
            md_feature_queue_cancel_for_replacement(ctx->w->queue, op->id);
            op->terminal_queued = false;
            op->service_error = MD_MCP_CANCELLED;
        }
    }
    return true;
}

enum RealCase { REAL_EOF, REAL_STOP, REAL_CLOSE, REAL_REVOKE, REAL_LOSS, REAL_BACKPRESSURE,
                REAL_ESCAPE, REAL_ESCAPE_FALLBACK };
enum TreeMode { TREE_WAIT, TREE_FLOOD, TREE_ESCAPE };

/* Failure bounds only: success is always an observed event. Startup covers
 * supervisor and shell exec on a loaded machine; after the shell is ready
 * each step must make progress within REAL_PROGRESS. */
#define REAL_STARTUP (60 * SEC)
#define REAL_PROGRESS (15 * SEC)
#define PROMPT "md-pty-ready$ "
static char self_path[4096]; /* this executable, used as the policy shell */

static int tree_socket(const char *path, bool listen_mode)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (listen_mode ? bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 1)
                    : connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int tree_listener(char *path)
{
    int file = mkstemp(path);
    MD_CHECK(file >= 0);
    close(file);
    MD_CHECK(!unlink(path));
    int fd = tree_socket(path, true);
    MD_CHECK(fd >= 0);
    return fd;
}

static int tree_accept(int listener)
{
    struct pollfd p = {listener, POLLIN, 0};
    if (poll(&p, 1, (int)(REAL_STARTUP / 1000000)) != 1) return -1;
    return accept(listener, NULL, NULL);
}

/* A descendant that ignores SIGHUP. TREE_ESCAPE also leaves the terminal's
 * session and process group (and the PTY) the way a daemon would. Each tree
 * echoes bytes on its socket until the test closes it, so a descendant that
 * outlives cleanup still exits with the test. */
static int tree_child(const char *path, enum TreeMode mode)
{
    signal(SIGHUP, SIG_IGN);
    if (mode == TREE_ESCAPE && setsid() < 0) return 1;
    int fd = tree_socket(path, false);
    if (fd < 0) return 1;
    puts("tree-ready");
    fflush(stdout);
    if (mode == TREE_FLOOD) {
        char output[4096];
        memset(output, 'x', sizeof(output));
        while (write(STDOUT_FILENO, output, sizeof(output)) > 0) {}
        return 1;
    }
    if (mode == TREE_ESCAPE) {
        int null = open("/dev/null", O_RDWR);
        if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 || dup2(null, 2) < 0) return 1;
        if (null > 2) close(null);
    }
    char byte;
    while (read(fd, &byte, 1) == 1)
        if (write(fd, &byte, 1) != 1) break;
    return 0;
}

static int name_order(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Runs as the policy shell (login argv[0] "-test_host_pty"). Reports exactly
 * what the launcher handed the shell (descriptors, terminal, environment
 * names), then becomes a POSIX shell that reads no rc files: sh -i reads only
 * $ENV, which the launcher does not set. */
static int controlled_shell(void)
{
    extern char **environ;
    char line[4096];
    size_t used = (size_t)snprintf(line, sizeof(line), "md-probe fds=");
    struct stat tty, st;
    bool same = !fstat(0, &tty);
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 65536) max = 65536;
    for (int fd = 0, first = 1; fd < max && used < sizeof(line); ++fd) {
        if (fcntl(fd, F_GETFD) < 0) continue;
        same = same && !fstat(fd, &st) && isatty(fd) && st.st_rdev == tty.st_rdev;
        used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%d", first ? "" : ",", fd);
        first = 0;
    }
    char *names[256];
    size_t n = 0;
    for (char **e = environ; *e && n < sizeof(names) / sizeof(*names); ++e) names[n++] = *e;
    qsort(names, n, sizeof(*names), name_order);
    if (used < sizeof(line))
        used += (size_t)snprintf(line + used, sizeof(line) - used, " tty=%s ctty=%s env=",
                                 same ? "same" : "mixed", tcgetsid(0) == getpid() ? "yes" : "no");
    for (size_t i = 0; i < n && used < sizeof(line); ++i)
        used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%.*s", i ? "," : "",
                                 (int)strcspn(names[i], "="), names[i]);
    if (used < sizeof(line)) {
        const char *marker = getenv("MD_PTY_MARKER");
        used += (size_t)snprintf(line + used, sizeof(line) - used, " marker=%s\n", marker ? marker : "-");
    }
    if (used >= sizeof(line)) return 125;
    if (write(STDOUT_FILENO, line, used) != (ssize_t)used) return 125;
    if (setenv("PS1", PROMPT, 1) || setenv("HISTFILE", "/dev/null", 1)) return 125;
    execl("/bin/sh", "sh", "-i", (char *)NULL);
    return 127;
}

/* The probe line the launcher must produce: only fds 0-2 on the PTY slave,
 * which is the controlling terminal, and exactly the launcher's fixed entries
 * plus the trusted launch entries. */
static void expected_probe(const char *const *env, char *out, size_t size)
{
    const char *names[64] = {"HOME", "USER", "LOGNAME", "SHELL", "TERM", "PATH",
#ifdef __APPLE__
        /* CoreFoundation sets this in every process that links it (the
         * supervisor and this probe) at load; it is not inherited host state. */
        "__CF_USER_TEXT_ENCODING",
#else
        "XDG_RUNTIME_DIR",
#endif
    };
    size_t n = 0;
    while (names[n]) ++n;
    /* sdl2-compat (the viewer terminal's clipboard) likewise sets these at
     * load in this binary, which is also the supervisor and the probe. */
    static const char *const load_time[] = {"SDL2_COMPAT", "SDL3_VERSION"};
    for (size_t i = 0; i < sizeof(load_time) / sizeof(*load_time); ++i)
        if (getenv(load_time[i])) names[n++] = load_time[i];
    char storage[32][64];
    for (size_t i = 0; env[i]; ++i) {
        MD_CHECK(i < 32 && strcspn(env[i], "=") < sizeof(storage[i]));
        snprintf(storage[i], sizeof(storage[i]), "%.*s", (int)strcspn(env[i], "="), env[i]);
        bool dup = false;
        for (size_t j = 0; j < n; ++j) dup = dup || !strcmp(names[j], storage[i]);
        if (!dup) names[n++] = storage[i];
    }
    qsort(names, n, sizeof(*names), name_order);
    size_t used = (size_t)snprintf(out, size, "md-probe fds=0,1,2 tty=same ctty=yes env=");
    for (size_t i = 0; i < n; ++i)
        used += (size_t)snprintf(out + used, size - used, "%s%s", i ? "," : "", names[i]);
    snprintf(out + used, size - used, " marker=intended");
}

static void real_pty(enum RealCase mode, const char *loss_fifo, int loss_ready)
{
    bool tree = mode != REAL_EOF;
    bool escape = mode == REAL_ESCAPE || mode == REAL_ESCAPE_FALLBACK;
    /* Host state the shell must not see: an inheritable descriptor and an
     * environment variable present in this (host) process. */
    int leak[2];
    MD_CHECK(pipe(leak) == 0 && !setenv("MD_PTY_HOST_SECRET", "host-only", 1));
    const char *env[16] = {"MD_PTY_MARKER=intended"};
    size_t envc = 1;
    for (const char *const *l = host_pty_locale_env(); *l && envc < 14; ++l) env[envc++] = *l;
    /* An unusable user bus forces the Linux process-group fallback. */
    if (mode == REAL_ESCAPE_FALLBACK)
        env[envc++] = "DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent/metadesk-pty-test";
    Fake f = {0};
    init_launch(&f, true, self_path, env);
    f.progress_ns = REAL_STARTUP;
    MD_CHECK(host_pty_posix_register(f.pty));
    MdHostAccess access;
    MD_CHECK(md_host_access_init(&access) == 0);
    host_services_bind_status(&f.services, &access);
    md_host_access_set_features(&access, MD_FEATURE_SHELL | MD_FEATURE_SCREENSHOT);
    MdFeatureOperations ops = {0};
    MdSendPacket packets[MD_FEATURE_QUEUE_SLOTS];
    MdSendQueue queue = {.slots = packets, .capacity = MD_FEATURE_QUEUE_SLOTS};
    Wire w = {.real = true};
    RealStop stop =
        {&f, &access, &ops, &w};
    f.services.stream_stop = whole_stop;
    f.services.stream_data = &stop;

    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_START, 1, 0, 0, "{}") == MD_FEATURE_DISPATCH);
    PUMP_WAIT(&f, &ops, &w, w.credits);
    pthread_mutex_lock(&f.services.status_mu);
    bool group_only = f.services.shell_group_only;
    pthread_mutex_unlock(&f.services.status_mu);
    const char *expected = getenv("MD_TEST_PTY_CLEANUP");
    if (mode == REAL_ESCAPE_FALLBACK) MD_CHECK(group_only);
    else if (expected) MD_CHECK(!strcmp(expected, group_only ? "group" : "scope"));
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_COMMAND, 1, 0, 0,
        "{\"op\":\"resize\",\"rows\":7,\"cols\":30}") == MD_FEATURE_DISPATCH);
    PUMP_WAIT(&f, &ops, &w, w.states >= 2);
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_CREDIT, 1, 0, tree ? 4096 : MD_FEATURE_BYTE_WINDOW, NULL) == MD_FEATURE_DISPATCH);
    /* Readiness barrier: the shell has printed its prompt and reads input. */
    PUMP_WAIT(&f, &ops, &w, strstr(w.output, PROMPT));
    f.progress_ns = REAL_PROGRESS;
    char probe[1024];
    expected_probe(env, probe, sizeof(probe));
    if (!strstr(w.output, probe)) {
        fprintf(stderr, "expected: %s\nshell output: %s\n", probe, w.output);
        MD_CHECK(false);
    }
    MD_CHECK(!strstr(w.output, "MD_PTY_HOST_SECRET"));
    close(leak[0]);
    close(leak[1]);

    char path[] = "/tmp/md-pty-test-XXXXXX";
    int listener = -1;
    char cmd[4600];
    if (tree) {
        if (!loss_fifo) listener = tree_listener(path);
        snprintf(cmd, sizeof(cmd),
            "exec /bin/sh -c 'trap \"\" HUP; ( \"$1\" %s \"$2\" & wait ) & wait' sh '%s' %s\n",
            mode == REAL_BACKPRESSURE ? "tree-flood" : escape ? "tree-escape" : "tree-child",
            self_path, loss_fifo ? loss_fifo : path);
    } else {
        snprintf(cmd, sizeof(cmd), "exec /bin/sh -c 'stty size; printf \"echo-%%s\\n\" real; exit 37'\n");
    }
    MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_DATA, 1, 0, 0, cmd) == MD_FEATURE_DISPATCH);
    if (tree) {
        PUMP_WAIT(&f, &ops, &w, strstr(w.output, "tree-ready"));
        if (mode == REAL_LOSS) {
            /* Readiness doubles as this forked host's verdict so far. */
            if (atomic_load(&md_test_failures)) _exit(1);
            MD_CHECK(write(loss_ready, "r", 1) == 1);
            for (;;) pause();
        }
        int fd = tree_accept(listener);
        MD_CHECK(fd >= 0 && !unlink(path));
        close(listener);
        char byte;
        if (mode == REAL_STOP)
            MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SHELL, 0));
        if (mode == REAL_CLOSE || escape)
            MD_CHECK(viewer(&f, &ops, &w, MD_FEATURE_COMMAND, 1, 0, 0,
                            "{\"op\":\"close\"}") == MD_FEATURE_DISPATCH);
        if (mode == REAL_REVOKE) host_pty_stream_revoke(f.pty, 3);
        struct pollfd ready = {fd, POLLIN, 0};
        int bound = (int)((mode == REAL_BACKPRESSURE ? 30 : 15) * 1000);
        if (escape) {
            /* closed (not process_failed) means the backend confirmed cleanup. */
            PUMP_WAIT(&f, &ops, &w, !strcmp(w.state, "closed"));
            MD_CHECK(strcmp(w.code, "process_failed") != 0);
            cJSON *status;
            const cJSON *row = shell_row(&access, &status);
            if (group_only) {
                /* The weaker guarantee is reported, and is real: the
                 * descendant that left the session outlives cleanup. */
                MD_CHECK(!strcmp(str(row, "cleanup"), "process_group"));
                MD_CHECK(write(fd, "p", 1) == 1);
                MD_CHECK(poll(&ready, 1, bound) == 1 && read(fd, &byte, 1) == 1 && byte == 'p');
            } else {
                /* The user scope's stop job already removed the escaped tree. */
                MD_CHECK(!get(row, "cleanup"));
                MD_CHECK(poll(&ready, 1, bound) == 1 && read(fd, &byte, 1) == 0);
            }
            cJSON_Delete(status);
        } else {
            MD_CHECK(poll(&ready, 1, bound) == 1 && read(fd, &byte, 1) == 0);
        }
        if (mode == REAL_STOP) PUMP_WAIT(&f, &ops, &w, !strcmp(w.code, "cancelled"));
        if (mode == REAL_CLOSE) PUMP_WAIT(&f, &ops, &w, !strcmp(w.state, "closed"));
        if (mode == REAL_BACKPRESSURE) PUMP_WAIT(&f, &ops, &w, !strcmp(w.code, "timeout"));
        close(fd);
    } else {
        MD_CHECK(md_feature_queue_reserve(&queue, 1));
        w.queue = &queue;
        PUMP_WAIT(&f, &ops, &w, w.state_class == MD_SEND_TERMINAL);
        MD_CHECK(!strcmp(w.state, "closed") && !strcmp(w.code, "") && w.exit_code == 37);
        MD_CHECK(strstr(w.output, "7 30") && strstr(w.output, "echo-real"));
        MD_CHECK(queue.count >= 2);
        MD_CHECK(!access.feature_stop(access.feature_data, MD_FEATURE_SHELL, 0));
        MD_CHECK(queue.count == 0);
        PUMP_WAIT(&f, &ops, &w, !strcmp(w.code, "cancelled"));
        MD_CHECK(queue.count == 1 && queue.slots[queue.head].terminal);
    }
    if (mode == REAL_STOP || mode == REAL_EOF)
        MD_CHECK(md_host_access_features(&access) == MD_FEATURE_SCREENSHOT && !host_pty_ready(f.pty));
    host_pty_stream_terminal_dequeued(f.pty, 3, &ops, 1);
    md_send_queue_clear(&queue);
    md_feature_operations_clear(&ops);
    clear(&f);
    md_host_access_destroy(&access);
}

/* Registration validates policy overrides and launch entries; failures leave
 * shell unregistered rather than falling back to the account default. */
static bool try_register(const char *shell, const char *cwd, const char *const *env)
{
    Fake f = {0};
    init_launch(&f, true, NULL, env);
    if (shell) strcpy(f.policy.shell_executable, shell);
    if (cwd) strcpy(f.policy.shell_cwd, cwd);
    bool ok = host_pty_posix_register(f.pty);
    MD_CHECK(ok == host_pty_ready(f.pty));
    clear(&f);
    return ok;
}

static void test_launch_policy(void)
{
    if (!getuid()) return; /* the launcher refuses root */
    char plain[] = "/tmp/md-pty-plain-XXXXXX";
    int fd = mkstemp(plain);
    MD_CHECK(fd >= 0 && !fchmod(fd, 0600));
    close(fd);
    const char *const ok_env[] = {"MD_PTY_MARKER=intended", "TERM=dumb", NULL};
    const char *const bad_name[] = {"1BAD=x", NULL}, *const no_value[] = {"NOEQUALS", NULL};
    const char *const control[] = {"MD_PTY_MARKER=a\nb", NULL};
    MD_CHECK(try_register(NULL, NULL, NULL));
    MD_CHECK(try_register("/bin/sh", "/", ok_env));
    MD_CHECK(!try_register("/nonexistent/metadesk-shell", NULL, NULL));
    MD_CHECK(!try_register("/tmp", NULL, NULL));        /* a directory */
    MD_CHECK(!try_register(plain, NULL, NULL));         /* not executable */
    MD_CHECK(!try_register("/bin/sh", plain, NULL));    /* cwd is a file */
    MD_CHECK(!try_register("/bin/sh", "/nonexistent/metadesk-cwd", NULL));
    MD_CHECK(!try_register(NULL, NULL, bad_name));
    MD_CHECK(!try_register(NULL, NULL, no_value));
    MD_CHECK(!try_register(NULL, NULL, control));
    MD_CHECK(!unlink(plain));
}

static void real_host_loss(void)
{
    char path[] = "/tmp/md-pty-loss-XXXXXX";
    int listener = tree_listener(path);
    int ready[2];
    MD_CHECK(pipe(ready) == 0);
    pid_t host = fork();
    MD_CHECK(host >= 0);
    if (!host) {
        close(ready[0]);
        close(listener);
        real_pty(REAL_LOSS, path, ready[1]);
        _exit(1);
    }
    close(ready[1]);
    /* The forked host reports readiness only after the tree printed
     * tree-ready, which follows its connection to this listener. */
    struct pollfd start = {ready[0], POLLIN, 0};
    char byte;
    bool started = poll(&start, 1, (int)(2 * REAL_STARTUP / 1000000)) == 1 &&
                   read(ready[0], &byte, 1) == 1;
    close(ready[0]);
    int fd = started ? tree_accept(listener) : -1;
    MD_CHECK(!unlink(path));
    close(listener);
    MD_CHECK(kill(host, SIGKILL) == 0);
    int status;
    MD_CHECK(waitpid(host, &status, 0) == host && WIFSIGNALED(status));
    struct pollfd done = {fd, POLLIN, 0};
    MD_CHECK(started && fd >= 0 && poll(&done, 1, 15000) == 1 && read(fd, &byte, 1) == 0);
    close(fd);
}

#endif

int main(int argc, char **argv)
{
#ifdef HAVE_PTY_POSIX
    if (argv[0][0] == '-') return controlled_shell();
#endif
    if (argc == 2 && !strcmp(argv[1], "audit")) {
        test_audit();
        return md_test_report();
    }
#ifdef HAVE_PTY_POSIX
    if (argc > 1 && !strcmp(argv[1], "--internal-pty-supervisor"))
        return host_pty_posix_helper(argc - 2, argv + 2);
    if (argc == 3 && !strcmp(argv[1], "tree-child")) return tree_child(argv[2], TREE_WAIT);
    if (argc == 3 && !strcmp(argv[1], "tree-flood")) return tree_child(argv[2], TREE_FLOOD);
    if (argc == 3 && !strcmp(argv[1], "tree-escape")) return tree_child(argv[2], TREE_ESCAPE);
    if (argc == 2) {
        if (!getuid()) return 77;
        if (!realpath(argv[0], self_path)) return 1;
        if (!strcmp(argv[1], "eof")) real_pty(REAL_EOF, NULL, -1);
        else if (!strcmp(argv[1], "stop")) real_pty(REAL_STOP, NULL, -1);
        else if (!strcmp(argv[1], "close")) real_pty(REAL_CLOSE, NULL, -1);
        else if (!strcmp(argv[1], "revoke")) real_pty(REAL_REVOKE, NULL, -1);
        else if (!strcmp(argv[1], "host-loss")) real_host_loss();
        else if (!strcmp(argv[1], "backpressure")) real_pty(REAL_BACKPRESSURE, NULL, -1);
        else if (!strcmp(argv[1], "escape")) real_pty(REAL_ESCAPE, NULL, -1);
#ifdef HAVE_PTY_SYSTEMD
        else if (!strcmp(argv[1], "escape-fallback")) real_pty(REAL_ESCAPE_FALLBACK, NULL, -1);
#else
        else if (!strcmp(argv[1], "escape-fallback")) return 77; /* no scope to fall back from */
#endif
        else return 1;
        return md_test_report();
    }
#else
    (void)argc; (void)argv;
#endif
    test_mcp();
    test_stream();
#ifdef MD_HAVE_VIEWER_TERMINAL
    test_terminal_viewer();
    test_terminal_paste();
#endif
    test_limits();
    test_cohost();
    test_local_stop();
#ifdef HAVE_PTY_POSIX
    test_launch_policy();
#endif
    return md_test_report();
}
