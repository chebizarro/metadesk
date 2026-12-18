/*
 * test_fips_embed.c — embedded FIPS node stream backend (md-yqcl.2).
 *
 * Two unprivileged processes, each running its own in-process node (the
 * library allows one node per process), linked over UDP on loopback with no
 * fipsd and no TUN. The host listens through md_fips_embed_listen() with the
 * usual pinned TLS; the client waits for the route on the node's events,
 * connects, upgrades to TLS against the pin and exchanges framed packets.
 *
 * Exits 77 (skipped) when the build has no embedded node. Nothing here
 * sleeps: every wait is a poll on a descriptor or a bounded library call.
 */
#include "fips_embed.h"
#include "md_socket.h"
#include "md_test.h"
#include "md_time.h"
#include "packet.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The client runs as a second process: the library allows one node each. */
#ifdef _WIN32
#include <process.h>
typedef intptr_t ChildProc;
static ChildProc spawn_client(const char *self, char *const argv[]) {
    return _spawnv(_P_NOWAIT, self, (const char *const *)argv);   /* -1 on failure */
}
/* The child's exit status, or -1. */
static int wait_client(ChildProc child) {
    int status = -1;
    return _cwait(&status, child, 0) == -1 ? -1 : status;
}
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
typedef pid_t ChildProc;
static ChildProc spawn_client(const char *self, char *const argv[]) {
    pid_t pid;
    return posix_spawn(&pid, self, NULL, NULL, argv, environ) == 0 ? pid : -1;
}
static int wait_client(ChildProc child) {
    int status = -1;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}
#endif

#define STREAM_PORT 7700
#define WAIT_MS 30000u
#define PAYLOAD_LEN (192u * 1024u)   /* several TCP windows, many TLS records */

static void fill(uint8_t *buf, uint32_t len, uint8_t seed) {
    uint32_t x = 2166136261u ^ seed;
    for (uint32_t i = 0; i < len; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        buf[i] = (uint8_t)(x >> 24);
    }
}

/* A UDP port that was free a moment ago, for the host node's transport. */
static int free_udp_port(void) {
    if (md_socket_init() != 0) return -1;
    MdSocket fd = md_socket_open(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(a);
    int port = -1;
    if (fd >= 0 && md_socket_bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        md_socket_getname(fd, (struct sockaddr *)&a, &len) == 0)
        port = ntohs(a.sin_port);
    if (fd >= 0) md_socket_close(fd);
    return port;
}

/* ── client process ──────────────────────────────────────────── */

static int browse_for_host(const char *host, MdFipsLanSnapshot *hints) {
    MdFipsEmbed *browser = md_fips_embed_lan_browser();
    if (!browser) return errno;
    int r = ETIMEDOUT;
    MdPollFd fd = {.fd = md_fips_embed_lan_fd(browser), .events = POLLIN};
    int64_t deadline = md_now_ms() + 8000;
    while (md_now_ms() < deadline) {
        r = md_fips_embed_lan_read(browser, hints);
        if (r) break;
        for (size_t i = 0; i < hints->count; ++i) {
            if (!strcmp(host, hints->nodes[i].npub) && hints->nodes[i].count) goto out;
        }
        r = ETIMEDOUT;
        int64_t now = md_now_ms();
        if (now >= deadline || md_socket_poll(&fd, 1, (int)(deadline - now)) <= 0) break;
    }
out:
    md_fips_embed_stop(browser);
    return r;
}

static int run_client(const char *host_npub, const char *udp_port, const char *pin) {
    bool lan = !strcmp(udp_port, "lan");
    MdFipsLanSnapshot hints;
    if (lan) {
        int r = browse_for_host(host_npub, &hints);
        if (r) { fprintf(stderr, "client: LAN snapshot: %s\n", strerror(r)); return 1; }
        fprintf(stderr, "client: exact host found in native LAN snapshot\n");
    }
    char yaml[512], err[256];
    snprintf(yaml, sizeof(yaml),
             "transports:\n  udp: {bind_addr: '127.0.0.1:0'}\n"
             "peers:\n  - npub: '%s'\n    addresses: [{transport: udp, addr: '127.0.0.1:%s'}]\n",
             host_npub, udp_port);
    /* In LAN mode the mesh has neither mDNS nor a configured peer. Its only
     * route can come from the explicit dial using the report-only copy. */
    MdFipsEmbedConfig cfg = { .yaml = lan ? "transports:\n  udp: {bind_addr: '0.0.0.0:0'}\n" : yaml };
    MdFipsEmbed *node = md_fips_embed_start(&cfg, err, sizeof(err));
    if (!node) { fprintf(stderr, "client: start: %s\n", err); return 1; }

    int rc = 1;
    MdStream *s = NULL;
    uint8_t *expect = malloc(PAYLOAD_LEN), *got = NULL;
    MdFipsPeerReadiness ready;
    if (lan) {
        char own[MD_FIPS_EMBED_NPUB_MAX];
        if (md_fips_embed_identity(node, own, NULL) ||
            md_fips_embed_lan_dial(node, own, &hints) != ENOENT) {
            fprintf(stderr, "client: a nonmatching key must not select a LAN endpoint\n");
            goto out;
        }
        MdFipsLanSnapshot off_link = {.count = 1};
        strcpy(off_link.nodes[0].npub, host_npub);
        off_link.nodes[0].count = 1;
        off_link.nodes[0].endpoints[0] = (MdFipsLanEndpoint){
            .address = {127, 0, 0, 1}, .address_len = 4, .port = 9};
        if (md_fips_embed_lan_dial(node, host_npub, &off_link) != ENOENT) {
            fprintf(stderr, "client: exact key must not select an off-link endpoint\n");
            goto out;
        }
        int r = md_fips_embed_lan_dial(node, host_npub, &hints);
        if (r) { fprintf(stderr, "client: exact LAN dial: %s\n", strerror(r)); goto out; }
    }
    if (md_fips_embed_wait_peer_ready(node, host_npub, WAIT_MS, &ready) != MD_FIPS_PEER_READY) {
        fprintf(stderr, "client: host route not ready: %s\n", ready.detail);
        goto out;
    }
    s = md_fips_embed_connect(node, host_npub, STREAM_PORT, WAIT_MS);
    if (!s) { fprintf(stderr, "client: connect: %s\n", strerror(errno)); goto out; }
    /* A marker for fips_embed_session.py, which runs this client as a node
     * the host's session never named. */
    fprintf(stderr, "client: connected\n");

    if (!strcmp(pin, "stall")) {
        /* A caller that never starts its handshake: it only learns that the
         * host hung up. 3 tells that apart from every other failure. */
        MdPacketHeader none;
        if (md_stream_recv(s, &none, &got, WAIT_MS) != 0) {
            fprintf(stderr, "client: host closed the connection\n");
            rc = 3;
        }
        goto out;
    }

    MdStreamTlsConfig tls = { .enabled = true, .cert_sha256 = pin };
    if (md_stream_start_tls(s, WAIT_MS, &tls) != 0 || !md_stream_is_tls(s)) {
        fprintf(stderr, "client: pinned TLS failed\n");
        goto out;
    }
    fill(expect, PAYLOAD_LEN, 1);
    if (md_stream_send(s, MD_PKT_SCREENSHOT, 7, expect, PAYLOAD_LEN) != 0) {
        fprintf(stderr, "client: send failed\n");
        goto out;
    }
    MdPacketHeader hdr;
    fill(expect, PAYLOAD_LEN, 2);
    if (md_stream_recv(s, &hdr, &got, WAIT_MS) != 0 || hdr.type != MD_PKT_UI_TREE ||
        hdr.sequence != 8 || hdr.payload_len != PAYLOAD_LEN ||
        memcmp(got, expect, PAYLOAD_LEN) != 0) {
        fprintf(stderr, "client: reply missing or corrupt\n");
        goto out;
    }
    rc = 0;
out:
    free(got);
    free(expect);
    md_stream_destroy(s);
    md_fips_embed_stop(node);
    return rc;
}

/* ── host process (the test) ─────────────────────────────────── */

static void test_invalid_arguments(void) {
    char err[128] = "";
    MD_CHECK(md_fips_embed_start(NULL, err, sizeof(err)) == NULL);
    MD_CHECK(err[0] != '\0');
    if (md_fips_embed_supported()) {
        /* A configuration the node refuses is reported, with its reason. */
        MdFipsEmbedConfig bad = { .yaml = "transports: [this is not a mapping\n" };
        errno = 0;
        err[0] = '\0';
        MD_CHECK(md_fips_embed_start(&bad, err, sizeof(err)) == NULL);
        MD_CHECK(errno == EINVAL);
        MD_CHECK(err[0] != '\0');
    }
    MD_CHECK(md_fips_embed_connect(NULL, "npub1x", STREAM_PORT, 1) == NULL);
    MD_CHECK(md_fips_embed_listen(NULL, STREAM_PORT, NULL) == NULL);
    MdFipsPeerReadiness r;
    MD_CHECK(md_fips_embed_wait_peer_ready(NULL, "npub1x", 0, &r) == MD_FIPS_PEER_ERROR);
    /* Rendezvous health without a node, and what the user is told. */
    MdFipsRendezvous m = { .state = MD_FIPS_RENDEZVOUS_UP };
    MD_CHECK(md_fips_embed_wait_rendezvous(NULL, 0, &m) == MD_FIPS_RENDEZVOUS_UNKNOWN &&
             m.state == MD_FIPS_RENDEZVOUS_UNKNOWN);
    MD_CHECK(!md_fips_rendezvous_reachable(NULL) && !md_fips_rendezvous_reachable(&m));
    char text[320];
    m = (MdFipsRendezvous){ .state = MD_FIPS_RENDEZVOUS_UP, .relays = 2, .relays_usable = 2, .relays_live = 1 };
    MD_CHECK(!md_fips_rendezvous_reachable(&m));
    MD_CHECK(strstr(md_fips_rendezvous_describe(&m, text, sizeof(text)), "STUN") != NULL);
    m.advert_published = true;
    MD_CHECK(md_fips_rendezvous_reachable(&m));
    MD_CHECK(strcmp(md_fips_rendezvous_describe(&m, text, sizeof(text)), "on 1 of 2 relays, address advert accepted") == 0);
    m = (MdFipsRendezvous){ .state = MD_FIPS_RENDEZVOUS_FAILED, .relays = 1 };
    MD_CHECK(strstr(md_fips_rendezvous_describe(&m, text, sizeof(text)), "NIP-40") != NULL);
    m.state = MD_FIPS_RENDEZVOUS_CONNECTING;
    MD_CHECK(strstr(md_fips_rendezvous_describe(&m, text, sizeof(text)), "not on any relay yet") != NULL);
    char tiny[8];
    MD_CHECK(strlen(md_fips_rendezvous_describe(&m, tiny, sizeof(tiny))) == 7);
    MD_CHECK(md_fips_rendezvous_describe(NULL, text, sizeof(text))[0] != '\0');
    md_fips_embed_stop(NULL);
    if (!md_fips_embed_lan_supported()) {
        MdFipsLanSnapshot snap = {.generation = 42};
        MD_CHECK(md_fips_embed_lan_browser() == NULL && errno == ENOTSUP);
        MD_CHECK(md_fips_embed_lan_read(NULL, &snap) == ENOTSUP && snap.generation == 42);
        MD_CHECK(md_fips_embed_lan_dial(NULL, "npub1x", NULL) == ENOTSUP);
    }
}

static void test_two_process_session(const char *self, bool lan) {
    int udp_port = lan ? 0 : free_udp_port();
    MD_CHECK(lan || udp_port > 0);
    char yaml[160], err[256], port_arg[16];
    snprintf(yaml, sizeof(yaml), "%stransports:\n  udp: {bind_addr: '%s:%d'}\n",
             lan ? "node: {rendezvous: {lan: {enabled: true}}}\n" : "",
             lan ? "0.0.0.0" : "127.0.0.1", udp_port);
    snprintf(port_arg, sizeof(port_arg), "%d", udp_port);

    MdFipsEmbedConfig cfg = { .yaml = yaml };
    MdFipsEmbed *node = md_fips_embed_start(&cfg, err, sizeof(err));
    MD_CHECK_MSG(node != NULL, err);
    if (!node) return;

    /* One node per process. */
    errno = 0;
    MD_CHECK(md_fips_embed_start(&cfg, err, sizeof(err)) == NULL);
    MD_CHECK(errno == EBUSY);

    char npub[MD_FIPS_EMBED_NPUB_MAX] = "", ipv6[MD_FIPS_EMBED_IPV6_MAX] = "";
    MD_CHECK(md_fips_embed_identity(node, npub, ipv6) == 0);
    MD_CHECK(strncmp(npub, "npub1", 5) == 0);
    MD_CHECK(strncmp(ipv6, "fd", 2) == 0);

    /* A node configured with peers only has no rendezvous to report on, and
     * a wait on it returns at once. An older library cannot say. */
    MdFipsRendezvous meeting;
    MD_CHECK(md_fips_embed_wait_rendezvous(node, 5000, &meeting) ==
             (md_fips_embed_abi() >= 5 ? MD_FIPS_RENDEZVOUS_NONE : MD_FIPS_RENDEZVOUS_UNKNOWN));
    MD_CHECK(!md_fips_rendezvous_reachable(&meeting));

    /* Readiness snapshots: a bad npub is an error, not "not found". */
    MdFipsPeerReadiness r;
    MD_CHECK(md_fips_embed_wait_peer_ready(node, "not-an-npub", 0, &r) == MD_FIPS_PEER_ERROR);

    MdStreamTlsConfig tls = { .enabled = true };
    MdStreamServer *srv = md_fips_embed_listen(node, STREAM_PORT, &tls);
    MD_CHECK(srv != NULL);
    char pin[65] = "";
    MD_CHECK(srv && md_stream_server_tls_fingerprint(srv, pin) == 0);
    MD_CHECK(srv && md_stream_server_port(srv) == STREAM_PORT);
    /* The port is taken on this node now. */
    MD_CHECK(md_fips_embed_listen(node, STREAM_PORT, &tls) == NULL);

    /* A fixed argv[0]: _spawnv does not quote, and the path may hold spaces. */
    char *argv[] = { "test_fips_embed", "client", npub, lan ? "lan" : port_arg, pin, NULL };
    ChildProc child = srv ? spawn_client(self, argv) : -1;
    MD_CHECK(child != -1);

    MdStream *s = child != -1 ? md_stream_server_accept(srv, WAIT_MS) : NULL;
    MD_CHECK(s != NULL);
    uint8_t *expect = malloc(PAYLOAD_LEN), *got = NULL;
    if (s) {
        MD_CHECK(md_stream_is_tls(s));
        MdPacketHeader hdr;
        fill(expect, PAYLOAD_LEN, 1);
        MD_CHECK(md_stream_recv(s, &hdr, &got, WAIT_MS) == 0);
        MD_CHECK(got && hdr.type == MD_PKT_SCREENSHOT && hdr.sequence == 7 &&
                 hdr.payload_len == PAYLOAD_LEN && memcmp(got, expect, PAYLOAD_LEN) == 0);
        fill(expect, PAYLOAD_LEN, 2);
        MD_CHECK(md_stream_send(s, MD_PKT_UI_TREE, 8, expect, PAYLOAD_LEN) == 0);
    }
    /* The client exits 0 only after it has read and verified the reply, so
     * its exit is also the proof that the reply crossed the mesh. */
    MD_CHECK(child != -1 && wait_client(child) == 0);

    free(got);
    free(expect);
    md_stream_destroy(s);
    md_stream_server_destroy(srv);
    md_fips_embed_stop(node);
}

int main(int argc, char **argv) {
    /* SIGPIPE keeps its default disposition on purpose: the library's own
     * writes, TLS included, must not raise it when the peer has gone
     * (md-yqcl.8). */
    if (argc == 2 && strcmp(argv[1], "abi") == 0) { /* for the session tests: what the library can do */
        printf("%u\n", md_fips_embed_abi());
        return 0;
    }
    if (argc == 5 && strcmp(argv[1], "client") == 0)
        return run_client(argv[2], argv[3], argv[4]);

    bool opt_in = argc == 2 && !strcmp(argv[1], "lan-opt-in");
    const char *native = getenv("MD_TEST_NATIVE_LAN");
    if (opt_in && (!native || strcmp(native, "1"))) {
        puts("SKIP: set MD_TEST_NATIVE_LAN=1 for native multicast");
        return 77;
    }
    test_invalid_arguments();
    if (!md_fips_embed_supported()) {
        MdFipsEmbedConfig cfg = { .yaml = "transports: {}\n" };
        errno = 0;
        MD_CHECK(md_fips_embed_start(&cfg, NULL, 0) == NULL && errno == ENOTSUP);
        int failed = md_test_report();
        if (failed) return failed;
        printf("SKIP: built without the embedded FIPS node\n");
        return 77;
    }
    bool lan = opt_in || (argc == 2 && !strcmp(argv[1], "lan"));
    if (lan) {
        MdFipsEmbed *browser = md_fips_embed_lan_browser();
        if (!browser && errno == ENOTSUP) return 77;
        MD_CHECK(browser != NULL);
        if (!browser) { perror("LAN browser"); return md_test_report(); }
        MD_CHECK(md_fips_embed_identity(browser, NULL, NULL) == -1);
        md_fips_embed_stop(browser);
    }
    test_two_process_session(argv[0], lan);
    return md_test_report();
}
