/*
 * test_fips_control.c — FIPS control socket client seam tests.
 */
#include "fips_control.h"
#include "fips_embed.h"
#include "md_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "md_socket.h"
#include <pthread.h>
#ifndef _WIN32
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif


#ifndef _WIN32
static int run_fips_dir_exists(void)
{
    struct stat st;
    return stat("/run/fips", &st) == 0 && S_ISDIR(st.st_mode);
}
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
static int var_run_fips_dir_exists(void)
{
    struct stat st;
    return stat("/var/run/fips", &st) == 0 && S_ISDIR(st.st_mode);
}
#endif

static void test_result_strings(void)
{
    MD_CHECK(strcmp(md_fips_control_result_string(MD_FIPS_CONTROL_OK), "ok") == 0);
    MD_CHECK(strcmp(md_fips_control_result_string(MD_FIPS_CONTROL_DAEMON_ERROR),
                  "daemon_error") == 0);
    MD_CHECK(strcmp(md_fips_control_result_string(MD_FIPS_CONTROL_DAEMON_UNAVAILABLE),
                  "daemon_unavailable") == 0);
    PASS("result strings");
}

static void test_path_override(void)
{
    char path[MD_FIPS_CONTROL_PATH_MAX];
#ifdef _WIN32
    MD_CHECK(md_fips_control_resolve_socket_path("12345", path, sizeof(path)) == 0);
    MD_CHECK(strcmp(path, "12345") == 0);
    const char *bad[] = {"0", "65536", "-1", " 21210", "127.0.0.1:21210", "localhost"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        MD_CHECK(md_fips_control_resolve_socket_path(bad[i], path, sizeof(path)) < 0);
#else
    MD_CHECK(md_fips_control_resolve_socket_path("/tmp/custom-fips.sock",
                                               path, sizeof(path)) == 0);
    MD_CHECK(strcmp(path, "/tmp/custom-fips.sock") == 0);
#endif
    PASS("explicit socket path override");
}

static void test_default_path_order(void)
{
    char path[MD_FIPS_CONTROL_PATH_MAX];

#ifndef _WIN32
    const char *old_xdg = getenv("XDG_RUNTIME_DIR");
    char *old_xdg_copy = NULL;
    if (old_xdg) {
        old_xdg_copy = malloc(strlen(old_xdg) + 1);
        MD_CHECK(old_xdg_copy != NULL);
        strcpy(old_xdg_copy, old_xdg);
    }

    setenv("XDG_RUNTIME_DIR", "/tmp/md-fips-control-xdg", 1);
    MD_CHECK(md_fips_control_resolve_socket_path(NULL, path, sizeof(path)) == 0);
    if (run_fips_dir_exists())
        MD_CHECK(strcmp(path, MD_FIPS_CONTROL_RUN_SOCKET) == 0);
#if defined(__APPLE__) || defined(__FreeBSD__)
    else if (var_run_fips_dir_exists())
        MD_CHECK(strcmp(path, MD_FIPS_CONTROL_VAR_RUN_SOCKET) == 0);
#endif
    else
        MD_CHECK(strcmp(path, "/tmp/md-fips-control-xdg/fips/control.sock") == 0);

    unsetenv("XDG_RUNTIME_DIR");
    MD_CHECK(md_fips_control_resolve_socket_path(NULL, path, sizeof(path)) == 0);
    if (run_fips_dir_exists())
        MD_CHECK(strcmp(path, MD_FIPS_CONTROL_RUN_SOCKET) == 0);
#if defined(__APPLE__) || defined(__FreeBSD__)
    else if (var_run_fips_dir_exists())
        MD_CHECK(strcmp(path, MD_FIPS_CONTROL_VAR_RUN_SOCKET) == 0);
#endif
    else
        MD_CHECK(strcmp(path, MD_FIPS_CONTROL_TMP_SOCKET) == 0);

    if (old_xdg_copy) {
        setenv("XDG_RUNTIME_DIR", old_xdg_copy, 1);
        free(old_xdg_copy);
    }
#else
    MD_CHECK(md_fips_control_resolve_socket_path(NULL, path, sizeof(path)) == 0);
    MD_CHECK(strcmp(path, "21210") == 0);
#endif

    PASS("default socket path order");
}

static void test_parse_ok_response(void)
{
    const char *json = "{\"status\":\"ok\",\"data\":{\"state\":\"running\",\"peer_count\":2}}\n";
    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_parse_response(json, strlen(json), &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.data != NULL);
    cJSON *state = cJSON_GetObjectItemCaseSensitive(resp.data, "state");
    MD_CHECK(cJSON_IsString(state));
    MD_CHECK(strcmp(state->valuestring, "running") == 0);
    md_fips_control_response_free(&resp);
    PASS("parse ok response");
}

static void test_parse_show_metrics_response(void)
{
    const char *json = "{\"status\":\"ok\",\"data\":{\"forwarding\":{\"packets_sent\":100},\"errors\":{\"total\":0}}}\n";
    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_parse_response(json, strlen(json), &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.data != NULL);

    cJSON *forwarding = cJSON_GetObjectItemCaseSensitive(resp.data, "forwarding");
    MD_CHECK(cJSON_IsObject(forwarding));
    cJSON *packets_sent = cJSON_GetObjectItemCaseSensitive(forwarding, "packets_sent");
    MD_CHECK(cJSON_IsNumber(packets_sent));
    MD_CHECK(packets_sent->valueint == 100);

    cJSON *errors = cJSON_GetObjectItemCaseSensitive(resp.data, "errors");
    MD_CHECK(cJSON_IsObject(errors));
    cJSON *total = cJSON_GetObjectItemCaseSensitive(errors, "total");
    MD_CHECK(cJSON_IsNumber(total));
    MD_CHECK(total->valueint == 0);

    md_fips_control_response_free(&resp);
    PASS("parse show_metrics response");
}

static void test_parse_daemon_error_response(void)
{
    const char *json = "{\"status\":\"error\",\"message\":\"unknown command: nope\"}\n";
    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_parse_response(json, strlen(json), &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_DAEMON_ERROR);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_DAEMON_ERROR);
    MD_CHECK(resp.message != NULL);
    MD_CHECK(strcmp(resp.message, "unknown command: nope") == 0);
    md_fips_control_response_free(&resp);
    PASS("parse daemon error response");
}

static void test_parse_invalid_response(void)
{
    const char *json = "{\"status\":\"maybe\"}";
    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_parse_response(json, strlen(json), &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_INVALID_RESPONSE);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_INVALID_RESPONSE);
    MD_CHECK(resp.message != NULL);
    md_fips_control_response_free(&resp);
    PASS("parse invalid response");
}

static void test_response_reuse(void)
{
    MdFipsControlResponse resp;
    md_fips_control_response_init(&resp);

    const char *ok = "{\"status\":\"ok\",\"data\":{\"state\":\"running\"}}";
    MD_CHECK(md_fips_control_parse_response(ok, strlen(ok), &resp) ==
           MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.data != NULL);

    const char *err = "{\"status\":\"error\",\"message\":\"query timeout\"}";
    MD_CHECK(md_fips_control_parse_response(err, strlen(err), &resp) ==
           MD_FIPS_CONTROL_DAEMON_ERROR);
    MD_CHECK(resp.data == NULL);
    MD_CHECK(resp.message != NULL);
    MD_CHECK(strcmp(resp.message, "query timeout") == 0);

    md_fips_control_response_free(&resp);
    PASS("response reuse clears owned fields");
}

static void test_params_must_be_object(void)
{
    cJSON *params = cJSON_CreateArray();
    MD_CHECK(params != NULL);
    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_request(NULL,
                                                    "connect", params, 10, &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_INVALID_ARGUMENT);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_INVALID_ARGUMENT);
    cJSON_Delete(params);
    md_fips_control_response_free(&resp);
    PASS("params object validation");
}

typedef struct {
    MdSocket srv_fd;
    const char *response;
    char request[512];
    ssize_t request_len;
} FakeServer;

static void *fake_server_thread(void *arg)
{
    FakeServer *srv = arg;
    MdSocket fd = md_socket_accept(srv->srv_fd, NULL, NULL);
    MD_CHECK(fd >= 0);

    size_t off = 0;
    while (off + 1 < sizeof(srv->request)) {
        char ch;
        ssize_t n = md_socket_recv(fd, &ch, 1, 0);
        MD_CHECK(n == 1);
        srv->request[off++] = ch;
        if (ch == '\n') break;
    }
    srv->request[off] = '\0';
    srv->request_len = (ssize_t)off;

    if (srv->response) {
        size_t response_len = strlen(srv->response);
        ssize_t written = md_socket_send(fd, srv->response, response_len, 0);
        MD_CHECK(written == (ssize_t)response_len);
    } else {
        char unused;
        MD_CHECK(md_socket_recv(fd, &unused, 1, 0) == 0);
    }
    md_socket_close(fd);
    return NULL;
}

static MdSocket make_fake_listener(char *path, size_t cap, const char *label)
{
#ifdef _WIN32
    (void)label;
    MdSocket fd = md_socket_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    MD_CHECK(fd >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    MD_CHECK(md_socket_listener_reuse(fd) == 0);
    MD_CHECK(md_socket_bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    MD_CHECK(md_socket_getname(fd, (struct sockaddr *)&addr, &len) == 0);
    snprintf(path, cap, "%u", (unsigned)ntohs(addr.sin_port));
#else
    snprintf(path, cap, "/tmp/md-fips-%s-%d.sock", label, (int)getpid());
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    MD_CHECK(fd >= 0);

    unlink(path);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    MD_CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
#endif
    MD_CHECK(md_socket_listen(fd, 1) == 0);
    return fd;
}

static void close_fake_listener(MdSocket fd, const char *path)
{
    md_socket_close(fd);
#ifndef _WIN32
    unlink(path);
#else
    (void)path;
#endif
}

static void test_one_shot_request(void)
{
    char path[108];
    FakeServer srv = {
        .srv_fd = make_fake_listener(path, sizeof(path), "status"),
        .response = "{\"status\":\"ok\",\"data\":{\"state\":\"running\"}}\n",
        .request = {0},
        .request_len = 0,
    };

    pthread_t tid;
    MD_CHECK(pthread_create(&tid, NULL, fake_server_thread, &srv) == 0);

    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_request(path, "show_status", NULL,
                                                    1000, &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_OK);
    MD_CHECK(resp.socket_path != NULL);
    MD_CHECK(strcmp(resp.socket_path, path) == 0);
    MD_CHECK(resp.data != NULL);

    MD_CHECK(pthread_join(tid, NULL) == 0);
    MD_CHECK(srv.request_len > 0);
    MD_CHECK(srv.request[srv.request_len - 1] == '\n');
    MD_CHECK(strstr(srv.request, "\"command\":\"show_status\"") != NULL);
    MD_CHECK(strstr(srv.request, "fips-nat") == NULL);

    md_fips_control_response_free(&resp);
    close_fake_listener(srv.srv_fd, path);
    PASS("one-shot line-delimited request");
}

/* --fips-mode auto (md-yqcl.15): an answering daemon wins; otherwise the
 * embedded node, when the build has one. */
static void test_auto_mode_choice(void)
{
    char path[108], why[512] = "";
    MdSocket unused = make_fake_listener(path, sizeof(path), "missing-auto");
    close_fake_listener(unused, path);
    MD_CHECK(md_fips_embed_auto(path, 200, why, sizeof(why)) == md_fips_embed_supported());
    MD_CHECK(strstr(why, "no FIPS daemon answers on ") != NULL && strstr(why, path) != NULL);
    MD_CHECK((strstr(why, "this build has no embedded node") == NULL) == md_fips_embed_supported());

    FakeServer srv = {
        .srv_fd = make_fake_listener(path, sizeof(path), "auto"),
        .response = "{\"status\":\"ok\",\"data\":{\"state\":\"running\"}}\n",
    };
    pthread_t tid;
    MD_CHECK(pthread_create(&tid, NULL, fake_server_thread, &srv) == 0);
    MD_CHECK(!md_fips_embed_auto(path, 1000, why, sizeof(why)));
    MD_CHECK(strstr(why, "a FIPS daemon answers on ") != NULL && strstr(why, path) != NULL);
    MD_CHECK(pthread_join(tid, NULL) == 0);
    MD_CHECK(strstr(srv.request, "\"command\":\"show_status\"") != NULL);

    /* A socket that answers with a daemon error is not a usable daemon. */
    srv.response = "{\"status\":\"error\",\"message\":\"starting\"}\n";
    MD_CHECK(pthread_create(&tid, NULL, fake_server_thread, &srv) == 0);
    MD_CHECK(md_fips_embed_auto(path, 1000, NULL, 0) == md_fips_embed_supported());
    MD_CHECK(pthread_join(tid, NULL) == 0);
    close_fake_listener(srv.srv_fd, path);
    PASS("auto mode prefers an answering daemon");
}

static void test_daemon_unavailable(void)
{
    char path[108];
    MdSocket unused = make_fake_listener(path, sizeof(path), "missing");
    close_fake_listener(unused, path);

    MdFipsControlResponse resp = {0};
    MdFipsControlResult r = md_fips_control_request(path, "show_status", NULL,
                                                    100, &resp);
    MD_CHECK(r == MD_FIPS_CONTROL_DAEMON_UNAVAILABLE);
    MD_CHECK(resp.result == MD_FIPS_CONTROL_DAEMON_UNAVAILABLE);
    MD_CHECK(resp.message != NULL);
    MD_CHECK(resp.socket_path != NULL);
    MD_CHECK(strcmp(resp.socket_path, path) == 0);
    md_fips_control_response_free(&resp);
    PASS("daemon unavailable is distinct");
}

static void test_peer_ready_from_show_peers(void)
{
    char path[108];
    FakeServer srv = {
        .srv_fd = make_fake_listener(path, sizeof(path), "ready"),
        .response = "{\"status\":\"ok\",\"data\":{\"peers\":[{\"npub\":\"npub1peer\",\"connectivity\":\"connected\",\"link_id\":7}]}}\n",
        .request = {0},
        .request_len = 0,
    };

    pthread_t tid;
    MD_CHECK(pthread_create(&tid, NULL, fake_server_thread, &srv) == 0);

    MdFipsPeerReadiness ready;
    MdFipsPeerReadinessState state = md_fips_control_wait_peer_ready(
        path, "npub1peer", 1000, 10, &ready);
    MD_CHECK(state == MD_FIPS_PEER_READY);
    MD_CHECK(ready.state == MD_FIPS_PEER_READY);
    MD_CHECK(ready.control_result == MD_FIPS_CONTROL_OK);
    MD_CHECK(strstr(ready.detail, "show_peers") != NULL);

    MD_CHECK(pthread_join(tid, NULL) == 0);
    MD_CHECK(strstr(srv.request, "\"command\":\"show_peers\"") != NULL);

    close_fake_listener(srv.srv_fd, path);
    PASS("peer readiness from show_peers");
}
static void *stale_session_server(void *data) {
    FakeServer *srv = data;
    fake_server_thread(srv);
    srv->response = "{\"status\":\"ok\",\"data\":{\"sessions\":[{\"npub\":\"npub1peer\",\"state\":\"established\"}]}}\n";
    fake_server_thread(srv);
    return NULL;
}
static void test_stale_session_not_ready(void) {
    char path[108];
    FakeServer srv = {
        .srv_fd = make_fake_listener(path, sizeof(path), "stale"),
        .response = "{\"status\":\"ok\",\"data\":{\"peers\":[{\"npub\":\"npub1peer\",\"connectivity\":\"disconnected\"}]}}\n",
    };
    pthread_t tid;
    MD_CHECK(pthread_create(&tid, NULL, stale_session_server, &srv) == 0);
    MdFipsPeerReadiness ready;
    MD_CHECK(md_fips_control_wait_peer_ready(path, "npub1peer", 100, 100, &ready)
             == MD_FIPS_PEER_CONVERGING);
    MD_CHECK(strstr(ready.detail, "route unverified"));
    pthread_join(tid, NULL);
    close_fake_listener(srv.srv_fd, path);
    PASS("stale established session without link is not ready");
}

static void test_stalled_response(void)
{
    char path[108];
    FakeServer srv = { .srv_fd = make_fake_listener(path, sizeof(path), "stall") };
    pthread_t tid;
    MD_CHECK(pthread_create(&tid, NULL, fake_server_thread, &srv) == 0);
    MdFipsControlResponse resp = {0};
    MD_CHECK(md_fips_control_request(path, "show_status", NULL, 200, &resp) ==
             MD_FIPS_CONTROL_DAEMON_UNAVAILABLE);
    MD_CHECK(strstr(resp.message, "read timeout") != NULL);
    MD_CHECK(pthread_join(tid, NULL) == 0);
    MD_CHECK(strstr(srv.request, "show_status") != NULL);
    close_fake_listener(srv.srv_fd, path);
    md_fips_control_response_free(&resp);
    PASS("stalled response times out and closes socket");
}

int main(void)
{
    printf("test_fips_control:\n");
    test_result_strings();
    test_path_override();
    test_default_path_order();
    test_parse_ok_response();
    test_parse_show_metrics_response();
    test_parse_daemon_error_response();
    test_parse_invalid_response();
    test_response_reuse();
    test_params_must_be_object();
    test_one_shot_request();
    test_daemon_unavailable();
    test_auto_mode_choice();
    test_peer_ready_from_show_peers();
    test_stale_session_not_ready();
    test_stalled_response();
    return md_test_report();
}
