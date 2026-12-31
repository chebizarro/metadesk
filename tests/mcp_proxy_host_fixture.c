/*
 * Private e2e host for `metadesk-host mcp-proxy` (md-ah9.14 / md-ah9.3).
 *
 * The production MCP HTTP server and the production host-allowlist NIP-98
 * source (src/host/mcp_nostr_acl.c: saved host role -> live kind-30000 REQ)
 * on loopback, without the accessibility/input backends a real desktop host
 * needs. Tools, gated like the real ones (md-5km): "echo" and "notify"
 * (broadcasts one SSE notification) need agent; "act" stands in for an
 * action tool and needs agent+input. The allowlist change feed is wired
 * as in the host (md-ht7), so grant changes reach the SSE streams.
 *
 * --files DIR serves the production file tools instead of the screenshot
 * stand-in: HostServices with read root "export" (DIR/export) and write root
 * "drop" (DIR/drop), live NIP-98 feature grants and the ordered revoke hook.
 * Stdin "files-wait HANDLE" is a service barrier on that handle's worker.
 *
 * Usage: mcp_proxy_host_fixture RELAY_URL... [--allow-npub NPUB] [--files DIR]
 * Prints "PORT <n>" on stdout once listening; exits when stdin closes.
 */
#include "file_mcp.h"
#include "host_files.h"
#include "host_mcp.h"
#include "mcp_http.h"
#include "mcp_server.h"
#include "session.h"
#include "log.h"
#include "md_time.h"
#ifdef MD_HAVE_SCREENSHOT
#include "mcp_tools.h"
#include "host_computer.h"
#include "screenshot_service.h"
#endif

#include <cjson/cJSON.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static MdMcpHttp *g_http;

static cJSON *text_result(const char *text) {
    cJSON *content = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text);
    cJSON_AddItemToArray(content, item);
    return content;
}

static cJSON *echo_tool(const cJSON *args, bool *is_error, char **msg, void *ud) {
    (void)is_error; (void)msg; (void)ud;
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(args, "text");
    return text_result(cJSON_IsString(text) ? text->valuestring : "");
}

/* The proxy reports "notification stream open" when the GET's 200 headers
 * arrive; the server marks the client ready right after writing them. This
 * bounded wait for {"text": "<n>"} (default 1) ready streams covers that
 * sub-millisecond hand-off for the test only. */
static cJSON *notify_tool(const cJSON *args, bool *is_error, char **msg, void *ud) {
    (void)ud;
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(args, "text");
    int want = cJSON_IsString(text) ? atoi(text->valuestring) : 1;
    int64_t deadline = md_now_ms() + 5000;
    while (md_mcp_http_sse_client_count(g_http) < (want > 0 ? want : 1) && md_now_ms() < deadline)
        sched_yield();
    static const char note[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\","
        "\"params\":{\"level\":\"info\",\"data\":\"fixture-notify\"}}";
    if (md_mcp_http_write(note, sizeof(note) - 1, g_http) != 0) {
        *is_error = true;
        *msg = strdup("broadcast failed");
        return NULL;
    }
    return text_result("notified");
}

static cJSON *act_tool(const cJSON *args, bool *is_error, char **msg, void *ud) {
    (void)args; (void)is_error; (void)msg; (void)ud;
    return text_result("acted");
}

static void *serve(void *arg) {
    md_mcp_http_run(arg);
    return NULL;
}

HostFileResult host_files_test_wait(HostFiles *, const HostOperationOwner *, HostFileDirection, const char *);

static uint32_t files_ready(void *data) { return host_files_ready(host_services_files(data)); }
static void files_revoke(void *data, MdMcpContext *ctx, const MdMcpCaller *owner, uint32_t features,
                         MdMcpLiveFeatures lookup, void *lookup_data) {
    host_files_mcp_revoke(host_services_files(data), ctx, owner, features, lookup, lookup_data);
}
static const MdMcpHostProviders file_providers = {.ready = files_ready, .revoke = files_revoke};

static bool files_start(HostServices *services, MdCapabilityPolicy *policy, HostInstanceLock *lock,
                        const char *dir) {
    *policy = (MdCapabilityPolicy){.enabled = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE,
        .read_count = 1, .write_count = 1, .read_roots = {{.id = "export"}}, .write_roots = {{.id = "drop"}}};
    policy->stdio = policy->enabled;
    char lock_path[MD_POLICY_PATH_MAX];
    if (snprintf(policy->read_roots[0].path, MD_POLICY_PATH_MAX, "%s/export", dir) >= MD_POLICY_PATH_MAX ||
        snprintf(policy->write_roots[0].path, MD_POLICY_PATH_MAX, "%s/drop", dir) >= MD_POLICY_PATH_MAX ||
        snprintf(lock_path, sizeof(lock_path), "%s/instance.lock", dir) >= (int)sizeof(lock_path))
        return false;
    lock->dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    lock->fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock->dir_fd < 0 || lock->fd < 0 || flock(lock->fd, LOCK_EX | LOCK_NB) ||
        !host_services_init(services, policy)) return false;
    host_services_start_files(services, lock);
    return host_files_ready(host_services_files(services)) == policy->enabled;
}

#ifdef MD_HAVE_SCREENSHOT
typedef struct {
    HostScreenshotService *screenshots;
    HostComputer *computer;
} ComputerFixture;

static uint64_t computer_geometry(void *ud)
{
    return host_screenshot_service_generation(((ComputerFixture *)ud)->screenshots);
}

static uint32_t computer_ready(void *ud)
{
    return computer_geometry(ud) ? MD_FEATURE_SCREENSHOT : 0;
}

static MdMcpOutcome computer_call(void *ud, const MdMcpCaller *caller, const MdComputerArgs *args,
    MdA11ySnapshot *snapshot)
{
    /* This fixture proves signed retrieval, never desktop input. */
    if (args->action != MD_COMPUTER_SCREENSHOT) return (MdMcpOutcome){.code = MD_MCP_UNAVAILABLE};
    return host_computer_call(((ComputerFixture *)ud)->computer, caller, args, snapshot);
}

static const MdMcpHostProviders computer_providers = {
    .ready = computer_ready, .screenshot_geometry = computer_geometry, .computer = computer_call,
};
#endif

static cJSON *schema(void) {
    return cJSON_Parse("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}}}");
}

int main(int argc, char **argv) {
    const char *npub = NULL, *files_dir = NULL;
    int relay_count = 0;
    bool computer = false;
    for (int i = 1; i < argc; ++i) {
        bool option = !strcmp(argv[i], "--allow-npub") || !strcmp(argv[i], "--files");
        if (!strcmp(argv[i], "--computer") && i + 1 == argc) computer = true;
        else if (!option) {
            if (npub || files_dir) return 2; /* relays come first */
            ++relay_count;
        } else if (i + 1 == argc) return 2;
        else if (argv[i][2] == 'a') npub = argv[++i];
        else files_dir = argv[++i];
    }
    if (!relay_count || (files_dir && computer)) return 2;
#ifndef MD_HAVE_SCREENSHOT
    if (computer) return 2;
#endif
    sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGINT);
    sigaddset(&term, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &term, NULL);
    signal(SIGPIPE, SIG_IGN);

    HostMcpAcl *acl = host_mcp_acl_start((const char *const *)&argv[1], relay_count);
    if (!acl) return 1;
    MdMcpServerConfig scfg = { .server_name = "mcp-proxy-fixture", .server_version = "0" };
    HostServices files;
    MdCapabilityPolicy policy;
    HostInstanceLock lock = {.fd = -1, .dir_fd = -1};
    MdMcpContextConfig files_context = { .providers = &file_providers, .provider_context = &files,
        .live_features = host_mcp_acl_features, .live_data = acl };
    if (files_dir) {
        if (!files_start(&files, &policy, &lock, files_dir)) {
            fprintf(stderr, "fixture: file service unavailable\n");
            return 1;
        }
        files_context.enabled = policy.enabled;
        files_context.stdio = policy.stdio;
        scfg.contextual = &files_context;
    }
#ifdef MD_HAVE_SCREENSHOT
    HostCaptureOwner *owner = host_capture_owner_create_bounded(&(MdCaptureConfig){.output = "near-cap"});
    HostCaptureFrame frame;
    if (host_capture_owner_arm(owner, 0, &frame)) return 1;
    HostScreenshotService *service = host_screenshot_service_create(owner);
    if (!service) return 1;
    MdMcpToolCtx tools = { .host_providers = &host_screenshot_providers,
                          .host_provider_context = service };
    MdInput input = {.ready = true};
    ComputerFixture desktop = {.screenshots = service};
    if (computer) {
        desktop.computer = host_computer_create(service, owner, &input, NULL);
        if (!desktop.computer) return 1;
        tools.host_providers = &computer_providers;
        tools.host_provider_context = &desktop;
    }
    MdMcpContextConfig context = { .enabled = MD_FEATURE_SCREENSHOT, .providers = tools.host_providers,
        .provider_context = tools.host_provider_context, .live_features = host_mcp_acl_features, .live_data = acl };
    if (!files_dir) scfg.contextual = &context;
#endif
    MdMcpServer *server = md_mcp_server_create(&scfg);
    MdMcpTool echo = { .name = "echo", .description = "echo text",
                       .input_schema = schema(), .handler = echo_tool,
                       .required_caps = MD_CAP_AGENT };
    MdMcpTool notify = { .name = "notify", .description = "broadcast one notification",
                         .input_schema = schema(), .handler = notify_tool,
                         .required_caps = MD_CAP_AGENT };
    MdMcpTool act = { .name = "act", .description = "stand-in action tool",
                      .input_schema = schema(), .handler = act_tool,
                      .required_caps = MD_CAP_AGENT | MD_CAP_INPUT };
    const char *npubs[] = { npub };
    MdMcpHttpConfig hcfg = {
        .server = server, .ephemeral_port = true,
        .allow_npubs = npubs, .allow_npub_count = npub ? 1 : 0,
        .nip98_grant = host_mcp_acl_grant, .nip98_grant_userdata = acl,
        .nip98_grant_watch = host_mcp_acl_watch,
    };
    if (!server || md_mcp_server_register_tool(server, &echo) ||
        md_mcp_server_register_tool(server, &notify) ||
        md_mcp_server_register_tool(server, &act) ||
#ifdef MD_HAVE_SCREENSHOT
        (computer && md_mcp_register_computer(server, &tools)) ||
        (!files_dir && !computer && (md_mcp_register_screenshot_tools(server, &tools) ||
                        md_mcp_register_media_cancel(server, MD_FEATURE_SCREENSHOT))) ||
#endif
        (files_dir && host_files_register_tools(server, &files)) ||
        !(g_http = md_mcp_http_create(&hcfg)) ||
        md_mcp_server_set_write_fn(server, md_mcp_http_write, g_http)) {
        fprintf(stderr, "fixture: setup failed\n");
        return 1;
    }
    host_mcp_acl_set_context(acl, md_mcp_server_context(server));
    pthread_t tid;
    pthread_create(&tid, NULL, serve, g_http);
    printf("PORT %u\n", md_mcp_http_port(g_http));
    fflush(stdout);

    char buf[64];
    while (fgets(buf, sizeof(buf), stdin)) {
        if (!strcmp(buf, "wait-idle\n")) {
            if (!md_mcp_context_wait_idle(md_mcp_server_context(server), md_now_ms() + 5000)) abort();
            fprintf(stderr, "fixture: contextual workers idle\n");
        } else if (files_dir && !strncmp(buf, "files-wait ", 11) && strlen(buf) == 11 + 32 + 1) {
            buf[11 + 32] = 0;
            for (int d = HOST_FILE_READ; d <= HOST_FILE_WRITE; ++d) {
                HostFileResult r = host_files_test_wait(host_services_files(&files), NULL, d, buf + 11);
                host_file_result_clear(&r);
            }
            fprintf(stderr, "fixture: files idle %s\n", buf + 11);
        }
    }

    md_mcp_http_shutdown(g_http);
    /* Wake the accept loop promptly (as tests/test_mcp_http.c does). */
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 addr = { .sin6_family = AF_INET6,
        .sin6_port = htons(md_mcp_http_port(g_http)), .sin6_addr = in6addr_loopback };
    if (fd >= 0) { connect(fd, (struct sockaddr *)&addr, sizeof(addr)); close(fd); }
    pthread_join(tid, NULL);
    md_mcp_http_destroy(g_http);
    host_mcp_acl_set_context(acl, NULL);
    md_mcp_server_destroy(server);
    if (files_dir) {
        host_services_destroy(&files);
        close(lock.fd);
        close(lock.dir_fd);
    }
#ifdef MD_HAVE_SCREENSHOT
    host_computer_destroy(desktop.computer);
    host_screenshot_service_destroy(service);
    host_capture_owner_destroy(owner);
#endif
    host_mcp_acl_stop(acl);
    return 0;
}
