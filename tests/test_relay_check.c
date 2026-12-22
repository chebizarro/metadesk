/* The Managers' shared relay check. Without arguments: parsing, wording and
 * the loopback cases that need no relay (refused, no answer, cancel). With
 * name=url arguments (from relay_check_fixture.py): one result line each. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "md_time.h"
#include "relay_check.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static const char *reach_name(MdRelayReach reach) {
    static const char *names[] = {"reachable", "invalid", "dns", "refused", "network", "tls",
                                  "timeout", "not_relay", "failed", "cancelled"};
    return names[reach];
}

static MdRelayCheckResult run(const char *url, uint32_t timeout_ms) {
    MdRelayCheck *check = md_relay_check_new();
    CHECK(check);
    MdRelayCheckResult result;
    md_relay_check_run(check, url, timeout_ms, &result);
    md_relay_check_free(check);
    return result;
}

static const char *describe(MdRelayCheckResult r) {
    static char text[256];
    return md_relay_check_describe(&r, text, sizeof(text));
}

/* A port that accepts TCP (backlog) but never answers. */
static int silent_listener(unsigned *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(a);
    CHECK(fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof(a)) && !listen(fd, 8) &&
          !getsockname(fd, (struct sockaddr *)&a, &len));
    *port = ntohs(a.sin_port);
    return fd;
}

typedef struct { MdRelayCheck *check; char url[64]; MdRelayCheckResult result; } Running;
static void *run_thread(void *data) {
    Running *r = data;
    md_relay_check_run(r->check, r->url, MD_RELAY_CHECK_TIMEOUT_MS, &r->result);
    return NULL;
}

static void offline(void) {
    MdRelayCheckResult r = {.reach = MD_RELAY_CHECK_REACHABLE, .encrypted = true};
    CHECK(md_relay_check_read_info("{\"supported_nips\":[1,11,40],\"limitation\":{\"auth_required\":false}}", &r));
    CHECK(r.info && r.auth == MD_RELAY_AUTH_NOT_ADVERTISED && r.expiration && !r.payment_required);
    CHECK(!strcmp(describe(r), "Reachable · No sign-in required"));
    CHECK(md_relay_check_read_info("{\"supported_nips\":[1],\"limitation\":{\"auth_required\":true,"
                                   "\"payment_required\":true,\"restricted_writes\":true}}", &r));
    CHECK(r.auth == MD_RELAY_AUTH_REQUIRED && r.payment_required && r.restricted_writes && !r.expiration);
    CHECK(!strcmp(describe(r), "Reachable · Sign-in required · Payment required · Posting restricted · "
                               "Hosts can’t announce here (no NIP-40)"));
    CHECK(!md_relay_check_read_info("not JSON", &r) && !r.info && r.auth == MD_RELAY_AUTH_UNKNOWN);
    r.encrypted = false;
    CHECK(!strcmp(describe(r), "Reachable · No relay information, so hosts can’t announce here · Unencrypted"));
    static const char *reasons[][2] = {
        {"dns", "Can’t reach relay: the server name wasn’t found"},
        {"refused", "Can’t reach relay: the connection was refused"},
        {"network", "Can’t reach relay: the network can’t reach the server"},
        {"tls", "Can’t reach relay: the secure connection failed"},
        {"timeout", "Can’t reach relay: no answer in time"},
        {"not_relay", "Can’t reach relay: the server didn’t accept a relay connection"},
        {"failed", "Can’t reach relay: the connection failed"},
        {"invalid", "Not a valid relay address"},
        {"cancelled", "Not checked"},
    };
    for (size_t i = 0; i < sizeof(reasons) / sizeof(*reasons); ++i) {
        MdRelayCheckResult failed = {0};
        for (failed.reach = MD_RELAY_CHECK_INVALID; strcmp(reach_name(failed.reach), reasons[i][0]); ++failed.reach) {}
        CHECK(!strcmp(describe(failed), reasons[i][1]));
    }
    char text[64];
    CHECK(!strcmp(md_relay_check_pending("wss://relay.example/", false, text, sizeof(text)), "Not checked"));
    CHECK(!strcmp(md_relay_check_pending("ws://relay.example/", true, text, sizeof(text)), "Checking… · Unencrypted"));

    for (const char *const *bad = (const char *const[]){"https://relay.example/", "wss://user@relay.example/",
                                                        "not a url", "", NULL}; *bad; ++bad)
        CHECK(run(*bad, 1000).reach == MD_RELAY_CHECK_INVALID);

    /* Refused: a port that was just bound and released. */
    unsigned port;
    close(silent_listener(&port));
    char url[64];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%u/", port);
    r = run(url, MD_RELAY_CHECK_TIMEOUT_MS);
    CHECK(r.reach == MD_RELAY_CHECK_REFUSED && !r.info);

    /* No answer: the deadline ends the check, not a fixed sleep. */
    int silent = silent_listener(&port);
    snprintf(url, sizeof(url), "ws://127.0.0.1:%u/", port);
    uint64_t start = md_monotonic_ns();
    r = run(url, 1500);
    uint64_t elapsed_ms = (md_monotonic_ns() - start) / 1000000ULL;
    CHECK(r.reach == MD_RELAY_CHECK_TIMEOUT && elapsed_ms >= 1400 && elapsed_ms < 6000);

    /* Cancel once the dial reaches the listener: the check ends promptly. */
    Running running = {.check = md_relay_check_new()};
    CHECK(running.check);
    snprintf(running.url, sizeof(running.url), "ws://127.0.0.1:%u/", port);
    pthread_t thread;
    start = md_monotonic_ns();
    CHECK(!pthread_create(&thread, NULL, run_thread, &running));
    struct pollfd pending = {.fd = silent, .events = POLLIN};
    CHECK(poll(&pending, 1, MD_RELAY_CHECK_TIMEOUT_MS) == 1);
    md_relay_check_cancel(running.check);
    CHECK(!pthread_join(thread, NULL));
    elapsed_ms = (md_monotonic_ns() - start) / 1000000ULL;
    CHECK(running.result.reach == MD_RELAY_CHECK_CANCELLED && elapsed_ms < MD_RELAY_CHECK_TIMEOUT_MS / 2);
    md_relay_check_free(running.check);
    close(silent);
    puts("relay check: parsing, wording, invalid, refused, timeout and cancel");
}

int main(int argc, char **argv) {
    if (argc == 1) { offline(); return 0; }
    for (int i = 1; i < argc; ++i) {
        char *url = strchr(argv[i], '=');
        CHECK(url);
        *url++ = '\0';
        MdRelayCheckResult r = run(url, 5000);
        printf("%s %s info=%d auth=%d nip40=%d tls=%d | %s\n", argv[i], reach_name(r.reach), r.info,
               r.auth == MD_RELAY_AUTH_REQUIRED, r.expiration, r.encrypted, describe(r));
    }
    return 0;
}
