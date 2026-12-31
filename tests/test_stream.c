/*
 * metadesk — tests/test_stream.c
 * TCP stream transport tests.
 *
 * Tests server/client connection, packet framing round-trip,
 * and ping/pong latency measurement.
 */
#include "stream.h"
#include "stream_rtt_window.h"
#include "md_socket.h"
#include "packet.h"
#include "send_queue.h"
#include "session.h"
#include "md_time.h"
#include <libavcodec/defs.h>
#include <libavutil/buffer.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#ifndef _WIN32
#include <poll.h>
#include <signal.h>
#endif
#include <errno.h>
#include "md_test.h"

#ifdef __linux__
#include <dlfcn.h>
#include <stdatomic.h>
/* md-z6nw: OpenSSL forbids two threads inside one SSL object at once, and
 * neither TSan nor ASan can see that inside the uninstrumented libssl. So
 * on Linux, where libmetadesk.so's SSL calls bind to these definitions, the
 * test counts the threads inside each SSL object itself. */
#define SSL_CALL_SLOTS 16
static struct { const void *ssl; int inside; } ssl_calls[SSL_CALL_SLOTS];
static pthread_mutex_t ssl_calls_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_int ssl_overlaps;

static void ssl_enter(const void *ssl, int delta) {
    pthread_mutex_lock(&ssl_calls_mu);
    int slot = -1;
    for (int i = 0; i < SSL_CALL_SLOTS && slot < 0; i++)
        if (ssl_calls[i].ssl == ssl) slot = i;
    for (int i = 0; i < SSL_CALL_SLOTS && slot < 0; i++)
        if (ssl_calls[i].inside == 0) slot = i;   /* reuse an idle slot */
    if (slot >= 0) {
        ssl_calls[slot].ssl = ssl;
        if (delta > 0 && ssl_calls[slot].inside > 0)
            atomic_fetch_add(&ssl_overlaps, 1);
        ssl_calls[slot].inside += delta;
    }
    pthread_mutex_unlock(&ssl_calls_mu);
}

static void *ssl_real(const char *name) {
    void *fn = dlsym(RTLD_NEXT, name);
    if (!fn) abort();
    return fn;
}

/* The real function, resolved once per call site without a racy static. */
#define SSL_CALL(rtype, name, params, args) \
    rtype name params { \
        static _Atomic(rtype (*) params) real; \
        rtype (*fn) params = atomic_load(&real); \
        if (!fn) { fn = (rtype (*) params)ssl_real(#name); atomic_store(&real, fn); } \
        ssl_enter(ssl, 1); \
        rtype r = fn args; \
        ssl_enter(ssl, -1); \
        return r; \
    }
SSL_CALL(int, SSL_read, (SSL *ssl, void *buf, int num), (ssl, buf, num))
SSL_CALL(int, SSL_write, (SSL *ssl, const void *buf, int num), (ssl, buf, num))
SSL_CALL(int, SSL_get_error, (const SSL *ssl, int rc), (ssl, rc))
SSL_CALL(int, SSL_pending, (const SSL *ssl), (ssl))
#define SSL_CALLS_COUNTED 1
#else
#define SSL_CALLS_COUNTED 0
static atomic_int ssl_overlaps; /* stays 0: no interposition here */
#endif

/* A broken setup must not cascade into stream operations or thread joins. */
#define REQUIRE(cond) do { \
    int ok = !!(cond); \
    MD_CHECK_MSG(ok, #cond); \
    if (!ok) exit(md_test_report()); \
} while (0)

/* ── Test: server create and destroy ─────────────────────────── */

static int test_server_lifecycle(void) {
    printf("  test_server_lifecycle... ");

    MdStreamServer *srv = md_stream_server_create(NULL, 0);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    md_stream_server_destroy(srv);
    printf("OK\n");
    return 0;
}

static int test_bind_addresses(void) {
    printf("  test_bind_addresses... ");
    const char *addresses[] = { "127.0.0.1", "::1", "::ffff:127.0.0.1" };
    for (size_t i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
        MdStreamServer *srv = md_stream_server_create(addresses[i], 0);
        REQUIRE(srv != NULL);
        REQUIRE(md_stream_server_port(srv) != 0);
        MdStream *client = md_stream_connect(addresses[i],
                                             md_stream_server_port(srv), 3000);
        REQUIRE(client != NULL);
        MdStream *peer = md_stream_server_accept(srv, 3000);
        REQUIRE(peer != NULL);
        md_stream_destroy(peer);
        md_stream_destroy(client);
        md_stream_server_destroy(srv);
    }
    const char *invalid[] = { "not-an-address", "127.0.0.999", "::gg", "" };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        errno = 0;
        MdStreamServer *srv = md_stream_server_create(invalid[i], 0);
        MD_CHECK(srv == NULL);
        MD_CHECK(errno == EINVAL);
        md_stream_server_destroy(srv);
    }
    printf("OK\n");
    return 0;
}

/* ── Test: connect and send/receive ──────────────────────────── */

typedef struct {
    MdStreamServer *srv;
    MdStream *client;
    int done;
} ServerThread;

static void *server_thread(void *arg) {
    ServerThread *st = arg;
    st->client = md_stream_server_accept(st->srv, 5000);
    st->done = 1;
    return NULL;
}

static int test_connect_and_send(void) {
    printf("  test_connect_and_send... ");

    /* Start server */
    MdStreamServer *srv = md_stream_server_create(NULL, 0);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);

    /* Connect client */
    MdStream *client = md_stream_connect("127.0.0.1", md_stream_server_port(srv), 3000);
    REQUIRE(client != NULL);
    MD_CHECK(md_stream_is_connected(client));

    /* Wait for server to accept */
    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);
    MD_CHECK(md_stream_is_connected(st.client));

    /* Client sends a video frame packet */
    uint8_t payload[] = "hello from client";
    int ret = md_stream_send(client, MD_PKT_VIDEO_FRAME, 1,
                             payload, sizeof(payload));
    MD_CHECK(ret == 0);

    /* Server receives it */
    MdPacketHeader hdr;
    uint8_t *recv_payload = NULL;
    ret = md_stream_recv(st.client, &hdr, &recv_payload, 3000);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_VIDEO_FRAME);
    MD_CHECK(hdr.sequence == 1);
    MD_CHECK(hdr.payload_len == sizeof(payload));
    MD_CHECK(memcmp(recv_payload, payload, sizeof(payload)) == 0);
    free(recv_payload);

    /* Server sends back */
    uint8_t reply[] = "hello from server";
    ret = md_stream_send(st.client, MD_PKT_SESSION_INFO, 42,
                         reply, sizeof(reply));
    MD_CHECK(ret == 0);

    /* Client receives */
    recv_payload = NULL;
    ret = md_stream_recv(client, &hdr, &recv_payload, 3000);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_SESSION_INFO);
    MD_CHECK(hdr.sequence == 42);
    MD_CHECK(memcmp(recv_payload, reply, sizeof(reply)) == 0);
    free(recv_payload);

    /* Verify stats */
    MdStreamStats stats;
    md_stream_get_stats(client, &stats);
    MD_CHECK(stats.packets_sent == 1);
    MD_CHECK(stats.packets_recv == 1);

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);

    printf("OK\n");
    return 0;
}

/* ── Test: ping/pong RTT measurement ─────────────────────────── */

static void test_rtt_window(void) {
    MdRttWindow w = {0};
    /* Most probes see 70 ms under sustained congestion. The initial 20 ms
     * baseline ages out, but the intervening 30 ms probe must survive. */
    MD_CHECK(md_rtt_window_add(&w, 0, 20) == 20);
    for (uint32_t t = 1000; t < 10000; t += 1000)
        MD_CHECK(md_rtt_window_add(&w, t, t == 6000 ? 30 : 70) == 20);
    MD_CHECK(md_rtt_window_add(&w, 10000, 240) == 20);
    for (uint32_t t = 11000; t < 15000; t += 1000)
        MD_CHECK(md_rtt_window_add(&w, t, 70) == 20);
    uint32_t min = md_rtt_window_add(&w, 15000, 240);
    MD_CHECK(min == 30 && 70 - (int)min >= 10);
    MD_CHECK(md_rtt_window_add(&w, 20000, 70) == 70);

    w = (MdRttWindow){0};
    MD_CHECK(md_rtt_window_add(&w, 0, 20) == 20);
    for (uint32_t t = 1000; t < 15000; t += 1000)
        MD_CHECK(md_rtt_window_add(&w, t, t < 2500 ? 20 : 70) == 20);
    MD_CHECK(md_rtt_window_add(&w, 15000, 70) == 70);
}

static int test_ping_pong(void) {
    printf("  test_ping_pong... ");

    MdStreamServer *srv = md_stream_server_create(NULL, 0);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);

    MdStream *client = md_stream_connect("127.0.0.1", md_stream_server_port(srv), 3000);
    REQUIRE(client != NULL);
    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);

    MdStreamStats stats;
    MdPacketHeader hdr = {.type = MD_PKT_PONG};
    md_stream_handle_pong(client, &hdr);
    md_stream_get_stats(client, &stats);
    REQUIRE(!stats.last_rtt_ms && !stats.avg_rtt_ms);

    /* Client sends ping */
    int ret = md_stream_send_ping(client);
    MD_CHECK(ret == 0);

    /* Server receives ping */
    uint8_t *payload = NULL;
    ret = md_stream_recv(st.client, &hdr, &payload, 3000);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_PING);
    free(payload);

    /* Server sends pong */
    ret = md_stream_send(st.client, MD_PKT_PONG, 0, NULL, 0);
    MD_CHECK(ret == 0);

    /* Client receives pong */
    ret = md_stream_recv(client, &hdr, &payload, 3000);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_PONG);
    free(payload);

    /* Handle pong for RTT */
    md_stream_handle_pong(client, &hdr);
    md_stream_get_stats(client, &stats);
    /* RTT should be very small (localhost) — just verify it's recorded */
    MD_CHECK(stats.last_rtt_ms < 1000);
    MD_CHECK(stats.avg_rtt_ms < 1000);

    printf("OK (rtt=%ums)\n", stats.last_rtt_ms);

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);
    return 0;
}

/* ── Test: empty payload packets ─────────────────────────────── */

static int test_empty_payload(void) {
    printf("  test_empty_payload... ");

    MdStreamServer *srv = md_stream_server_create(NULL, 0);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);

    MdStream *client = md_stream_connect("127.0.0.1", md_stream_server_port(srv), 3000);
    REQUIRE(client != NULL);
    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);

    /* Send packet with no payload */
    int ret = md_stream_send(client, MD_PKT_PING, 99, NULL, 0);
    MD_CHECK(ret == 0);

    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    ret = md_stream_recv(st.client, &hdr, &payload, 3000);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_PING);
    MD_CHECK(hdr.payload_len == 0);
    MD_CHECK(payload == NULL);

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);

    printf("OK\n");
    return 0;
}

/* ── Test: recv timeout ──────────────────────────────────────── */

/* md-a4ne: a read deadline may split either header or payload. No timed
 * sender/sleep: queue a prefix, observe timeout, then queue the exact suffix. */
static int test_partial_recv_timeout(void) {
    printf("  test_partial_recv_timeout... ");
    const size_t prefixes[] = { 1, MD_PACKET_HEADER_SIZE - 1,
                                MD_PACKET_HEADER_SIZE, MD_PACKET_HEADER_SIZE + 3 };
    uint8_t wire[MD_PACKET_HEADER_SIZE + 8];
    REQUIRE(md_packet_encode(MD_PKT_VIDEO_FRAME, 1234, 99,
        (const uint8_t *)"fragment", 8, wire, sizeof(wire)) == (int)sizeof(wire));
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        MdStreamServer *srv = md_stream_server_create("127.0.0.1", 0);
        REQUIRE(srv != NULL);
        MdSocket raw = md_socket_open(AF_INET, SOCK_STREAM, 0);
        REQUIRE(raw != (MdSocket)-1);
        struct sockaddr_in addr = { .sin_family = AF_INET,
            .sin_port = htons(md_stream_server_port(srv)) };
        REQUIRE(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
        REQUIRE(md_socket_connect(raw, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        MdStream *peer = md_stream_server_accept(srv, 1000);
        REQUIRE(peer != NULL);
        REQUIRE(md_socket_send(raw, wire, prefixes[i], 0) == (ssize_t)prefixes[i]);
        MdPacketHeader header;
        uint8_t *payload = NULL;
        REQUIRE(md_stream_recv(peer, &header, &payload, 5) == 1);
        REQUIRE(payload == NULL && md_stream_is_connected(peer));
        MdStreamStats stats;
        md_stream_get_stats(peer, &stats);
        REQUIRE(stats.packets_recv == 0 && stats.bytes_recv == 0);
        size_t remaining = sizeof(wire) - prefixes[i];
        REQUIRE(md_socket_send(raw, wire + prefixes[i], remaining, 0) == (ssize_t)remaining);
        REQUIRE(md_stream_recv(peer, &header, &payload, 100) == 0);
        REQUIRE(header.sequence == 1234 && header.payload_len == 8);
        REQUIRE(payload != NULL && memcmp(payload, "fragment", 8) == 0);
        free(payload); payload = NULL;
        REQUIRE(md_socket_send(raw, wire, sizeof(wire), 0) == (ssize_t)sizeof(wire));
        REQUIRE(md_stream_recv(peer, &header, &payload, 100) == 0);
        REQUIRE(header.sequence == 1234 && memcmp(payload, "fragment", 8) == 0);
        free(payload); payload = NULL;
        md_stream_get_stats(peer, &stats);
        REQUIRE(stats.packets_recv == 2 && stats.bytes_recv == 2 * sizeof(wire));
        REQUIRE(md_socket_send(raw, wire, MD_PACKET_HEADER_SIZE + 1, 0) == MD_PACKET_HEADER_SIZE + 1);
        REQUIRE(md_stream_recv(peer, &header, &payload, 5) == 1);
        md_stream_destroy(peer); /* pending allocation must be released */
        md_socket_close(raw);
        md_stream_server_destroy(srv);
    }
    printf("OK\n");
    return 0;
}

static int test_recv_timeout(void) {
    printf("  test_recv_timeout... ");

    MdStreamServer *srv = md_stream_server_create(NULL, 0);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);

    MdStream *client = md_stream_connect("127.0.0.1", md_stream_server_port(srv), 3000);
    REQUIRE(client != NULL);
    REQUIRE(pthread_join(tid, NULL) == 0);

    REQUIRE(st.client != NULL);

    /* Try to recv with a short timeout — should return 1 (timeout) */
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    int ret = md_stream_recv(client, &hdr, &payload, 100);
    MD_CHECK(ret == 1);

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);

    printf("OK\n");
    return 0;
}

/* ── Test: TLS server/client round-trip ───────────────────────── */

static int test_tls_roundtrip(void) {
    printf("  test_tls_roundtrip... ");

    /* Create TLS server with ephemeral self-signed cert */
    MdStreamTlsConfig tls_cfg = { .enabled = true };
    MdStreamServer *srv = md_stream_server_create_tls(NULL, 0, &tls_cfg);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);

    /* TLS client (no peer verification for self-signed) */
    MdStreamTlsConfig client_tls = { .enabled = true, .verify_peer = false };
    MdStream *client = md_stream_connect_tls("127.0.0.1", md_stream_server_port(srv),
                                             5000, &client_tls);
    REQUIRE(client != NULL);
    MD_CHECK(md_stream_is_tls(client));

    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);
    MD_CHECK(md_stream_is_tls(st.client));

    /* Coalescing into one TLS record must preserve two packets for a peer
     * that knows nothing about batching. */
    const uint8_t clock[] = {1, 2, 3}, frame[] = {4, 5, 6, 7};
    MdStreamStats before, after;
    md_stream_get_stats(st.client, &before);
    REQUIRE(md_stream_send_stamped_video(st.client, 10, clock, sizeof(clock),
                                         11, frame, sizeof(frame)) == 0);
    MdPacketHeader paired;
    uint8_t *part = NULL;
    REQUIRE(md_stream_recv(client, &paired, &part, 1000) == 0);
    MD_CHECK(paired.type == MD_PKT_FEATURE && paired.sequence == 10);
    MD_CHECK(part && paired.payload_len == sizeof(clock) && !memcmp(part, clock, sizeof(clock)));
    free(part);
    part = NULL;
    REQUIRE(md_stream_recv(client, &paired, &part, 1000) == 0);
    MD_CHECK(paired.type == MD_PKT_VIDEO_FRAME && paired.sequence == 11);
    MD_CHECK(part && paired.payload_len == sizeof(frame) && !memcmp(part, frame, sizeof(frame)));
    free(part);
    md_stream_get_stats(st.client, &after);
    MD_CHECK(after.packets_sent - before.packets_sent == 2);
    MD_CHECK(after.bytes_sent - before.bytes_sent == 2 * MD_PACKET_HEADER_SIZE + sizeof(clock) + sizeof(frame));

    /* Send a packet through TLS and verify */
    const char *msg = "hello-tls";
    int ret = md_stream_send(client, MD_PKT_SESSION_INFO, 1,
                             (const uint8_t *)msg, (uint32_t)strlen(msg));
    MD_CHECK(ret == 0);

    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    ret = md_stream_recv(st.client, &hdr, &payload, 5000);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_SESSION_INFO);
    MD_CHECK(hdr.payload_len == strlen(msg));
    MD_CHECK(payload != NULL);
    MD_CHECK(memcmp(payload, msg, strlen(msg)) == 0);
    free(payload);

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);

    printf("OK\n");
    return 0;
}

/* A terminating MITM has its own valid TLS certificate but not the host's key.
 * A transparent forwarder can relay TLS, but cannot decrypt it (Python gate). */
static int test_tls_pinning(void) {
    printf("  test_tls_pinning... ");
    MdStreamTlsConfig cfg = { .enabled = true };
    MdStreamServer *host = md_stream_server_create_tls("127.0.0.1", 0, &cfg);
    MdStreamServer *mitm = md_stream_server_create_tls("127.0.0.1", 0, &cfg);
    REQUIRE(host && mitm);
    char pin[65], attacker_pin[65];
    REQUIRE(md_stream_server_tls_fingerprint(host, pin) == 0);
    REQUIRE(md_stream_server_tls_fingerprint(mitm, attacker_pin) == 0);
    REQUIRE(strlen(pin) == 64 && strcmp(pin, attacker_pin));
    MdSession session; md_session_init(&session);
    REQUIRE(md_session_accept(&session, "pinned-session", MD_CAP_VIDEO) == 0);
    MdSessionAccept acceptance;
    REQUIRE(md_session_prepare_binding(&session, &acceptance, md_monotonic_ns() / 1000000u) == 0);
    char *proof = md_session_bind_to_json(&acceptance);
    REQUIRE(proof);
    const char *pins[] = {pin, pin, pin, "not-a-sha256-digest"};
    for (unsigned i = 0; i < 4; i++) {
        MdStreamServer *endpoint = i == 2 ? mitm : host;
        ServerThread st = { .srv = endpoint };
        pthread_t tid;
        /* Malformed pins fail before ClientHello, so do not start an accept. */
        if (i != 3) REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);
        cfg.cert_sha256 = pins[i];
        MdStream *client = md_stream_connect_tls("127.0.0.1", md_stream_server_port(endpoint), 1000, &cfg);
        if (i != 3) REQUIRE(pthread_join(tid, NULL) == 0);
        if (i < 2) {
            REQUIRE(client && st.client);
            REQUIRE(md_stream_is_tls(client));
            REQUIRE(md_stream_send(client, MD_PKT_SESSION_INFO, 0,
                (const uint8_t *)proof, (uint32_t)strlen(proof)) == 0);
            int bound = md_stream_accept_binding(st.client, &session);
            REQUIRE(i == 0 ? bound == 0 : bound < 0);
            REQUIRE(md_stream_has_capability(st.client, MD_CAP_VIDEO) == (i == 0));
            REQUIRE(!session.stream_token[0]);
        } else {
            REQUIRE(!client);
            if (st.client) {
                MdPacketHeader h; uint8_t *payload = NULL;
                REQUIRE(md_stream_recv(st.client, &h, &payload, 1000) < 0);
                REQUIRE(payload == NULL); /* no binding token reaches wrong cert */
            }
        }
        md_stream_destroy(client);
        md_stream_destroy(st.client);
    }
    free(proof);
    /* Plaintext/silent peers cannot strand the single host accept thread. */
    MdStream *silent = md_stream_connect("127.0.0.1", md_stream_server_port(mitm), 1000);
    REQUIRE(silent);
    REQUIRE(md_stream_server_accept(mitm, 20) == NULL);
    md_stream_destroy(silent);
    md_stream_server_destroy(mitm);
    md_stream_server_destroy(host);
    printf("OK\n");
    return 0;
}

/* ── Test: plaintext stream reports no TLS ───────────────────── */

static int test_plaintext_no_tls(void) {
    printf("  test_plaintext_no_tls... ");

    MdStreamServer *srv = md_stream_server_create(NULL, 0);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) != 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);

    MdStream *client = md_stream_connect("127.0.0.1", md_stream_server_port(srv), 5000);
    REQUIRE(client != NULL);
    MD_CHECK(!md_stream_is_tls(client));

    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);
    MD_CHECK(!md_stream_is_tls(st.client));

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);

    printf("OK\n");
    return 0;
}

/* ── Test: concurrent send + recv on one stream, peer closes ── */

/* md-9sa6: the host sends video from its capture thread while the main
 * thread receives, polls md_stream_is_connected and reads stats on the same
 * stream. Either direction may clear `connected` when the peer goes away.
 * Under TSan (-Db_sanitize=thread) this reported a data race on connected
 * and on the traffic counters before they became atomics. */

#define CONCURRENT_PAYLOAD 4096

typedef struct {
    MdStream *s;
    uint32_t sends_ok;
} Sender;

static void *sender_main(void *arg) {
    Sender *x = arg;
    static const uint8_t frame[CONCURRENT_PAYLOAD];
    uint32_t seq = 0;
    while (md_stream_send(x->s, MD_PKT_VIDEO_FRAME, seq++,
                          frame, sizeof(frame)) == 0)
        x->sends_ok++;
    return NULL;
}

typedef struct {
    MdStream *s;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool client_got_packet;      /* set by the client's receive loop */
} Peer;

/* Takes a few frames, answers with pings, and goes away only once the
 * client's receive loop has taken one: by then that loop has read stats and
 * received while the sender was still streaming (nothing fails a send
 * before this close). */
static void *peer_main(void *arg) {
    Peer *p = arg;
    for (int i = 0; i < 4; i++) {
        MdPacketHeader hdr;
        uint8_t *payload = NULL;
        MD_CHECK(md_stream_recv(p->s, &hdr, &payload, 5000) == 0);
        MD_CHECK(hdr.type == MD_PKT_VIDEO_FRAME);
        free(payload);
    }
    for (uint32_t i = 0; i < 3; i++)
        MD_CHECK(md_stream_send(p->s, MD_PKT_PING, i, NULL, 0) == 0);
    const uint64_t until = md_monotonic_ns() + 10000000000ull;
    pthread_mutex_lock(&p->mu);
    while (!p->client_got_packet &&
           md_cond_timedwait_until(&p->cv, &p->mu, until) != ETIMEDOUT) {}
    pthread_mutex_unlock(&p->mu);
    md_stream_destroy(p->s);
    return NULL;
}

/* A connected pair: *client dialled, *peer accepted; TLS uses the server's
 * ephemeral self-signed certificate, unverified. */
static MdStreamServer *connect_pair(bool tls, MdStream **client, MdStream **peer) {
    MdStreamTlsConfig srv_tls = { .enabled = true };
    MdStreamServer *srv = md_stream_server_create_tls(NULL, 0, tls ? &srv_tls : NULL);
    REQUIRE(srv != NULL);
    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);
    MdStreamTlsConfig cli_tls = { .enabled = true, .verify_peer = false };
    *client = tls ? md_stream_connect_tls("127.0.0.1", md_stream_server_port(srv),
                                          3000, &cli_tls)
                  : md_stream_connect("127.0.0.1", md_stream_server_port(srv), 3000);
    REQUIRE(*client != NULL);
    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);
    REQUIRE(md_stream_is_tls(*client) == tls && md_stream_is_tls(st.client) == tls);
    *peer = st.client;
    return srv;
}

static int test_feature_outer_bound(void) {
    MdStream *client = NULL, *peer = NULL;
    MdStreamServer *srv = connect_pair(false, &client, &peer);
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX + 1] = {0};
    REQUIRE(md_stream_send(client, MD_PKT_FEATURE, 0, wire, sizeof(wire)) < 0);
    REQUIRE(md_stream_is_connected(client));
    REQUIRE(!md_stream_send(client, MD_PKT_FEATURE, 0, wire, sizeof(wire) - 1));
    MdPacketHeader hdr;
    uint8_t *body = NULL;
    REQUIRE(!md_stream_recv(peer, &hdr, &body, 1000) && hdr.payload_len == sizeof(wire) - 1);
    free(body);
    hdr.payload_len++;
    /* Bypass the sender cap, and send only the header. A receiver that
     * allocates then waits for its body times out rather than rejecting it. */
    REQUIRE(md_packet_header_write(&hdr, wire, sizeof(wire)) == MD_PACKET_HEADER_SIZE);
    REQUIRE(md_socket_send(md_stream_get_fd(client), wire, MD_PACKET_HEADER_SIZE, 0) == MD_PACKET_HEADER_SIZE);
    REQUIRE(md_stream_recv(peer, &hdr, &body, 1000) < 0 && !body && !md_stream_is_connected(peer));
    md_stream_destroy(client);
    md_stream_destroy(peer);
    md_stream_server_destroy(srv);
    return 0;
}

static int test_feature_not_keepalive(void) {
    MdStream *client = NULL, *peer = NULL;
    MdStreamServer *srv = connect_pair(true, &client, &peer);
    static const uint8_t feature[] = {1, 1, 6, 0, 1, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(!md_stream_start_liveness(peer));
    uint64_t deadline = md_now_ms() + 2 * MD_SESSION_SILENCE_MS;
    unsigned complete = 0;
    MdPacketHeader hdr;
    do {
        /* Both frames must be delivered, but neither counts as a ping. Use
         * the receive API's timeout, not a sleep or an expiry margin. */
        if (md_stream_send_until(client, 0x7f, 0, feature, sizeof(feature), deadline) ||
            md_stream_send_until(client, MD_PKT_FEATURE, 1, feature, sizeof(feature), deadline)) break;
        if (md_stream_recv(peer, &hdr, NULL, 1000)) break;
        REQUIRE(hdr.type == 0x7f);
        if (md_stream_recv(peer, &hdr, NULL, 1000)) break;
        REQUIRE(hdr.type == MD_PKT_FEATURE);
        complete++;
        int rc = md_stream_recv(peer, &hdr, NULL, 500);
        if (rc < 0) break;
        REQUIRE(rc == 1);
    } while ((uint64_t)md_now_ms() < deadline);
    REQUIRE(complete && md_stream_silence_expired(peer));
    md_stream_destroy(client);
    md_stream_destroy(peer);
    md_stream_server_destroy(srv);
    return 0;
}

static int test_feature_blocked_receiver(void) {
    MdStream *client = NULL, *peer = NULL;
    MdStreamServer *srv = connect_pair(true, &client, &peer);
    int small = 32768;
    REQUIRE(!md_socket_setopt(md_stream_get_fd(client), SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)));
    REQUIRE(!md_socket_setopt(md_stream_get_fd(peer), SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)));
    static const uint8_t body[MD_FEATURE_DATA_MAX] = {0};
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    MdFeatureFrame f = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_DATA,
        .operation_id = 1, .body = body, .body_len = sizeof(body)};
    /* Keep the receiver blocked deliberately; the TCP writer, not feature
     * queue pressure, eventually hits its unchanged write deadline. */
    uint64_t deadline = md_now_ms() + 200;
    int rc = 0;
    for (uint32_t seq = 0; seq < 1024 && !rc; seq++) {
        f.position = (uint64_t)seq * sizeof(body);
        REQUIRE(md_feature_encode(&f, wire, sizeof(wire)) == sizeof(wire));
        rc = md_stream_send_until(client, MD_PKT_FEATURE, seq, wire, sizeof(wire), deadline);
    }
    REQUIRE(rc < 0 && !md_stream_is_connected(client));
    md_stream_destroy(client);
    md_stream_destroy(peer);
    md_stream_server_destroy(srv);
    return 0;
}

static int test_feature_admission(void) {
    MdFeatureOperations ops = {0};
    MdFeatureOperation *op = NULL;
    const uint32_t bit = MD_FEATURE_SHELL;
    MdFeatureFrame f = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_START,
        .operation_id = 5, .body = (const uint8_t *)"{}", .body_len = 2};
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, 0, bit, &op) == MD_FEATURE_CLOSE);
    /* Each CLOSE verdict says why, so a dropped session can name it. */
    REQUIRE(ops.close_reason && strstr(ops.close_reason, "not bound"));
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, 0, &op) == MD_FEATURE_DROP);
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_HOST, bit, bit, &op) == MD_FEATURE_CLOSE);
    REQUIRE(strstr(ops.close_reason, "wrong direction"));
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_DISPATCH && op);
    MdFeatureOperation *active = op;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_CLOSE);
    f.kind = MD_FEATURE_CREDIT; f.body_len = 0; f.value = MD_FEATURE_BYTE_WINDOW;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_DISPATCH);
    REQUIRE(active->flow[MD_FEATURE_HOST].cap == MD_FEATURE_BYTE_WINDOW && !active->flow[MD_FEATURE_VIEWER].cap);
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_DROP);
    f.kind = MD_FEATURE_DATA; f.body_len = 2; f.value = 0;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_HOST, bit, bit, &op) == MD_FEATURE_FLOW_ERROR);
    active->opened = true;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_HOST, bit, bit, &op) == MD_FEATURE_DISPATCH);
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_HOST, bit, bit, &op) == MD_FEATURE_FLOW_ERROR);
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_FLOW_ERROR);
    f.kind = MD_FEATURE_CANCEL; f.body_len = 0;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, 0, &op) == MD_FEATURE_DROP && active->id == 5);
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_CANCELLED && !active->id);
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_DROP);
    f.operation_id = 4;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, bit, bit, &op) == MD_FEATURE_CLOSE);
    REQUIRE(strstr(ops.close_reason, "never started"));
    REQUIRE(!strcmp(md_feature_wire_name(MD_WIRE_AUDIO_LIVE), "audio-live") &&
            !strcmp(md_feature_kind_name(MD_FEATURE_STATE), "STATE") &&
            !strcmp(md_feature_wire_name(MD_WIRE_FEATURE_END), "?") &&
            !strcmp(md_feature_kind_name((MdFeatureKind)0), "?"));
    uint8_t junk[MD_FEATURE_HEADER_SIZE] = {2, MD_WIRE_SHELL, MD_FEATURE_DATA};
    MdFeatureFrame decoded;
    cJSON *json = NULL;
    REQUIRE(md_feature_receive(&ops, junk, sizeof(junk), MD_FEATURE_HOST, bit, bit, &decoded, &op, &json) ==
            MD_FEATURE_CLOSE && strstr(ops.close_reason, "undecodable") &&
            decoded.feature == MD_WIRE_SHELL && decoded.kind == MD_FEATURE_DATA && !json);
    f.operation_id = 5; f.feature = MD_WIRE_SCREENSHOT;
    REQUIRE(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, MD_FEATURE_ALL, MD_FEATURE_ALL, &op) == MD_FEATURE_CLOSE);
    md_feature_operations_clear(&ops);
    REQUIRE(md_feature_stall_deadline(MD_WIRE_SHELL, 123) == UINT64_C(10000000123));
    REQUIRE(md_feature_stall_deadline(MD_WIRE_FILES_READ, 123) == UINT64_C(30000000123));
    REQUIRE(md_feature_stall_deadline(MD_WIRE_AUDIO_LIVE, 123) == 0);
    return 0;
}

static size_t test_file_room(void *ctx) { return *(size_t *)ctx; }

static int test_feature_queue(void) {
    MdSendPacket slots[MD_FEATURE_QUEUE_SLOTS];
    MdSendQueue q = {.slots = slots, .capacity = MD_FEATURE_QUEUE_SLOTS};
    MdFeatureFileBucket files;
    const uint64_t now = 700;
    uint64_t at;
    md_feature_file_bucket_init(&files, now);
    uint8_t bytes[MD_FEATURE_DATA_MAX] = {0};
    MdFeatureFrame audio = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_DATA,
        .operation_id = 2, .body = bytes, .body_len = 9};
    for (uint64_t i = 0; i < 10; i++) {
        audio.position = i;
        REQUIRE(md_feature_queue_push(&q, &audio, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    }
    REQUIRE(q.count == MD_FEATURE_AUDIO_WINDOW);
    MdFeatureFrame a = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_DATA,
        .operation_id = 3, .body = bytes, .body_len = sizeof(bytes)};
    REQUIRE(md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(!md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    MdFeatureFrame b = a;
    b.operation_id = 4; b.feature = MD_WIRE_SHELL;
    REQUIRE(md_feature_queue_push(&q, &b, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    MdSendPacket p;
    REQUIRE(md_feature_queue_take(&q, true, &files, now, &p, &at));
    REQUIRE(p.feature.operation_id == 2 && p.feature.position == 2); free(p.data);
    REQUIRE(md_feature_queue_take(&q, true, &files, now, &p, &at));
    REQUIRE(p.feature.operation_id == 3); free(p.data);
    REQUIRE(!md_feature_queue_take(&q, true, &files, now, &p, &at));
    REQUIRE(md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    /* Idle video: continue round robin from op 3, including when op 3
     * immediately refills. The seven queued audio blocks have gone stale. */
    REQUIRE(md_feature_queue_take(&q, false, &files, now + 160000000, &p, &at));
    REQUIRE(p.feature.operation_id == 4 && q.count == 1); free(p.data);
    md_feature_queue_cancel(&q, a.operation_id);
    REQUIRE(!q.count && !q.bytes);

    MdFeatureFrame state = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_STATE,
        .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2};
    REQUIRE(md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 0, MD_SEND_ORDERED, now));
    REQUIRE(md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    MdFeatureFrame credit = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_CREDIT, .operation_id = 1};
    REQUIRE(md_feature_queue_push(&q, &credit, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    credit.position++;
    REQUIRE(md_feature_queue_push(&q, &credit, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(q.count == 3);
    REQUIRE(md_feature_queue_reserve(&q, state.operation_id));
    REQUIRE(md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 0, MD_SEND_TERMINAL, now));
    REQUIRE(!md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    p = md_send_queue_pop(&q); REQUIRE(p.ordered && !p.terminal); free(p.data);
    p = md_send_queue_pop(&q); REQUIRE(p.feature.kind == MD_FEATURE_CREDIT && p.feature.position == 1); free(p.data);
    p = md_send_queue_pop(&q); REQUIRE(p.terminal); free(p.data);
    REQUIRE(md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    state.operation_id++;
    REQUIRE(md_feature_queue_push(&q, &state, MD_FEATURE_HOST, 1, MD_SEND_PROGRESS, now));
    md_feature_queue_prune(&q, MD_FEATURE_SHELL, 1);
    REQUIRE(q.count == 1);
    md_feature_queue_prune(&q, 0, 1);
    REQUIRE(!q.count && !q.bytes);

    /* RX and TX charges share the host bucket. Token starvation doesn't
     * hold up an uncharged PTY packet, even with an older file op pending. */
    md_feature_file_bucket_init(&files, now);
    REQUIRE(md_feature_file_take(&files, MD_FEATURE_BYTE_WINDOW, now, NULL));
    REQUIRE(md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(md_feature_queue_push(&q, &b, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(md_feature_queue_take(&q, false, &files, now, &p, &at));
    REQUIRE(p.feature.operation_id == 4); free(p.data);
    REQUIRE(!md_feature_queue_take(&q, false, &files, now, &p, &at));
    REQUIRE(at == now + 31250000);
    REQUIRE(md_feature_queue_take(&q, false, &files, at, &p, &at));
    REQUIRE(p.feature.operation_id == 3); free(p.data);
    REQUIRE(!q.count && !q.bytes);
    /* An idle turn bypasses the bucket, but respects the socket backlog.
     * The progress deadline bypasses video and backlog, not reliable work. */
    size_t room = 0;
    REQUIRE(md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(md_feature_queue_push(&q, &b, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(md_feature_queue_take_scavenger(&q, false, test_file_room, &room, 0, false, now, &p, &at));
    REQUIRE(p.feature.operation_id == 4); free(p.data);
    REQUIRE(!md_feature_queue_take_scavenger(&q, false, test_file_room, &room, 0, false, now, &p, &at));
    REQUIRE(at > now && q.count == 1);
    room = MD_FEATURE_PAYLOAD_MAX;
    REQUIRE(!md_feature_queue_take_scavenger(&q, true, test_file_room, &room, 0, false, now, &p, &at));
    REQUIRE(at == 0);
    REQUIRE(md_feature_queue_take_scavenger(&q, false, test_file_room, &room, 0, false, now, &p, &at));
    REQUIRE(p.feature.operation_id == 3); free(p.data);
    room = 0;
    REQUIRE(md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(md_feature_queue_push(&q, &b, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    q.reliable_sent = false;
    REQUIRE(md_feature_queue_take_scavenger(&q, true, test_file_room, &room, now, false, now, &p, &at));
    REQUIRE(p.feature.operation_id == 4); free(p.data);
    REQUIRE(!md_feature_queue_take_scavenger(&q, true, test_file_room, &room, now + 1, false, now, &p, &at));
    REQUIRE(md_feature_queue_take_scavenger(&q, true, test_file_room, &room, now + 1, false, now + 1, &p, &at));
    REQUIRE(p.feature.operation_id == 3); free(p.data);
    room = MD_FEATURE_PAYLOAD_MAX;
    REQUIRE(md_feature_queue_push(&q, &a, MD_FEATURE_HOST, 0, MD_SEND_PROGRESS, now));
    REQUIRE(!md_feature_queue_take_scavenger(&q, false, test_file_room, &room, now + 1, true, now, &p, &at));
    REQUIRE(at == now + 1);
    REQUIRE(md_feature_queue_take_scavenger(&q, false, test_file_room, &room, now + 1, true, now + 1, &p, &at));
    REQUIRE(p.feature.operation_id == 3); free(p.data);
    /* The viewer can cancel every admitted START without overtaking it,
     * even if cancelled operations have not drained yet. */
    for (uint64_t id = 1; id <= MD_FEATURE_ACTIVE_MAX; id++) {
        MdFeatureFrame start = state;
        start.operation_id = id;
        start.kind = MD_FEATURE_START;
        REQUIRE(md_feature_queue_reserve(&q, id));
        REQUIRE(md_feature_queue_push(&q, &start, MD_FEATURE_VIEWER, 0, MD_SEND_ORDERED, now));
        MdFeatureFrame cancel = {.feature = start.feature, .kind = MD_FEATURE_CANCEL,
            .operation_id = id};
        REQUIRE(md_feature_queue_push(&q, &cancel, MD_FEATURE_VIEWER, 0, MD_SEND_TERMINAL, now));
    }
    REQUIRE(!md_feature_queue_reserve(&q, MD_FEATURE_ACTIVE_MAX + 1));
    bool started[MD_FEATURE_ACTIVE_MAX + 1] = {0};
    for (unsigned i = 0; i < 2 * MD_FEATURE_ACTIVE_MAX; i++) {
        REQUIRE(md_feature_queue_take(&q, false, &files, now, &p, &at));
        REQUIRE(p.feature.operation_id && p.feature.operation_id <= MD_FEATURE_ACTIVE_MAX);
        REQUIRE(started[p.feature.operation_id] == p.terminal);
        started[p.feature.operation_id] = true;
        free(p.data);
    }
    REQUIRE(!q.count && !q.bytes);
    return 0;
}

static int test_deadline_send(void) {
    printf("  test_deadline_send... ");
    MdStream *client = NULL, *peer = NULL;
    MdStreamServer *srv = connect_pair(true, &client, &peer);
    uint8_t sample[] = {1, 2, 3};
    REQUIRE(md_stream_send_until(peer, MD_PKT_VIDEO_FRAME, 0, NULL, sizeof(sample),
                                  md_now_ms() + 1000) < 0);
    REQUIRE(md_stream_is_connected(peer));
    REQUIRE(md_stream_send_until(peer, MD_PKT_VIDEO_FRAME, 0, sample, sizeof(sample),
                                  md_now_ms() + 1000) == 0);
    MdPacketHeader hdr;
    uint8_t *body = NULL;
    REQUIRE(md_stream_recv(client, &hdr, &body, 1000) == 0);
    REQUIRE(hdr.sequence == 0 && hdr.payload_len == sizeof(sample) && !memcmp(body, sample, sizeof(sample)));
    free(body);
    int small = 32768;
    REQUIRE(!md_socket_setopt(md_stream_get_fd(peer), SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)));
    REQUIRE(!md_socket_setopt(md_stream_get_fd(client), SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)));
    body = calloc(1, MD_STREAM_MAX_PAYLOAD);
    REQUIRE(body);
    int64_t started = md_now_ms();
    REQUIRE(md_stream_send_until(peer, MD_PKT_VIDEO_FRAME, 1, body, MD_STREAM_MAX_PAYLOAD,
                                  started + 200) < 0);
    REQUIRE(md_now_ms() - started < MD_STREAM_WRITE_STALL_MS);
    free(body);
    REQUIRE(!md_stream_is_connected(peer));
    REQUIRE(md_stream_send(peer, MD_PKT_VIDEO_FRAME, 2, sample, sizeof(sample)) < 0);
    REQUIRE(md_stream_recv(client, &hdr, &body, 1000) < 0 && !body);
    md_stream_destroy(peer);
    md_stream_destroy(client);
    md_stream_server_destroy(srv);
    PASS();
    return 0;
}

static int test_reject_without_handshake(void) {
    printf("  test_reject_without_handshake... ");
    MdStreamTlsConfig tls = {.enabled = true};
    MdStreamServer *srv = md_stream_server_create_tls(NULL, 0, &tls);
    REQUIRE(srv);
    uint16_t port = md_stream_server_port(srv);
    MdStream *first = md_stream_connect("127.0.0.1", port, 1000);
    REQUIRE(first);
    md_stream_server_reject_one(srv, 1);
    MdPacketHeader hdr;
    REQUIRE(md_stream_recv(first, &hdr, NULL, 1000) < 0);
    MdStream *second = md_stream_connect("127.0.0.1", port, 1000);
    REQUIRE(second && md_stream_recv(second, &hdr, NULL, 20) == 1);
    md_stream_server_reject_one(srv, 1);
    REQUIRE(md_stream_recv(second, &hdr, NULL, 1000) < 0);
    md_stream_destroy(second);
    md_stream_destroy(first);
    md_stream_server_destroy(srv);
    PASS();
    return 0;
}

/* md-z6nw: on TLS both directions drive one SSL object. */
static int test_concurrent_send_recv_peer_close(bool tls) {
    printf("  test_concurrent_send_recv_peer_close%s... ", tls ? " (TLS)" : "");

    MdStream *client = NULL, *accepted = NULL;
    MdStreamServer *srv = connect_pair(tls, &client, &accepted);
    ServerThread st = { .srv = srv, .client = accepted };
    Peer peer = { .s = st.client };
    REQUIRE(pthread_mutex_init(&peer.mu, NULL) == 0);
    REQUIRE(md_cond_init_monotonic(&peer.cv) == 0);

    Sender x = { .s = client };
    pthread_t sender, peer_tid;
    REQUIRE(pthread_create(&sender, NULL, sender_main, &x) == 0);
    REQUIRE(pthread_create(&peer_tid, NULL, peer_main, &peer) == 0);

    /* The host's receive loop, on the stream the sender is using. */
    const int64_t deadline = md_now_ms() + 10000;
    bool got_packet = false;
    while (md_stream_is_connected(client) && md_now_ms() < deadline) {
        MdStreamStats stats;
        md_stream_get_stats(client, &stats);
        MdPacketHeader hdr;
        uint8_t *payload = NULL;
        if (md_stream_recv(client, &hdr, &payload, 10) != 0) continue;
        free(payload);
        if (!got_packet) {
            got_packet = true;
            pthread_mutex_lock(&peer.mu);
            peer.client_got_packet = true;
            pthread_cond_signal(&peer.cv);
            pthread_mutex_unlock(&peer.mu);
        }
    }
    /* The peer's close cleared connected from one side or the other. */
    MD_CHECK(!md_stream_is_connected(client));
    /* On a timeout, shutdown() still wakes a sender blocked in send(). */
    md_stream_close(client);
    REQUIRE(pthread_join(sender, NULL) == 0);
    REQUIRE(pthread_join(peer_tid, NULL) == 0);

    MdStreamStats stats;
    md_stream_get_stats(client, &stats);
    MD_CHECK(got_packet);
    MD_CHECK(stats.packets_recv >= 1);
    MD_CHECK(stats.bytes_recv == (uint64_t)stats.packets_recv * MD_PACKET_HEADER_SIZE);
    MD_CHECK(x.sends_ok >= 4);
    MD_CHECK(stats.packets_sent == x.sends_ok);
    MD_CHECK(stats.bytes_sent ==
             (uint64_t)x.sends_ok * (MD_PACKET_HEADER_SIZE + CONCURRENT_PAYLOAD));
    MD_CHECK(atomic_load(&ssl_overlaps) == 0); /* never two threads in one SSL */

    pthread_cond_destroy(&peer.cv);
    pthread_mutex_destroy(&peer.mu);
    md_stream_destroy(client);
    md_stream_server_destroy(srv);
    printf("OK\n");
    return 0;
}

/* ── Test: TLS full duplex on both ends at once (md-z6nw) ────── */

/* Each end sends from one thread while another receives, as the host does.
 * Packets are big enough that every sender fills its socket buffer and
 * waits on WANT_WRITE while the receivers decrypt. The client only starts
 * sending once it holds half the server's packets, so for that first half
 * the server's receiver waits in md_stream_recv with nothing to read while
 * its sender streams: a lock held across that wait would starve the sender
 * and leave both ends stuck until the receive timeout. */

#define DUPLEX_PACKETS 48
#define DUPLEX_MAX_LEN (192 * 1024)

static uint32_t duplex_len(uint32_t seq) {
    return 1 + (seq * 40503u) % DUPLEX_MAX_LEN;
}

static uint8_t duplex_byte(uint8_t tag, uint32_t seq, uint32_t i) {
    return (uint8_t)(tag * 131u + seq * 31u + i * 7u);
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool open;
} Gate;

typedef struct {
    MdStream *s;
    uint8_t tag;          /* mixed into every byte this direction carries */
    Gate *gate;           /* tx: wait for it; rx: open it at half way */
    uint32_t done;        /* packets sent or received intact */
    uint64_t bytes;
} Duplex;

static void gate_open(Gate *g) {
    pthread_mutex_lock(&g->mu);
    g->open = true;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->mu);
}

static void *duplex_tx(void *arg) {
    Duplex *d = arg;
    if (d->gate) {
        const uint64_t until = md_monotonic_ns() + 20000000000ull;
        pthread_mutex_lock(&d->gate->mu);
        while (!d->gate->open &&
               md_cond_timedwait_until(&d->gate->cv, &d->gate->mu, until) != ETIMEDOUT) {}
        const bool open = d->gate->open;
        pthread_mutex_unlock(&d->gate->mu);
        if (!open) return NULL;
    }
    uint8_t *buf = malloc(DUPLEX_MAX_LEN);
    if (!buf) return NULL;
    for (uint32_t seq = 0; seq < DUPLEX_PACKETS; seq++) {
        const uint32_t len = duplex_len(seq);
        for (uint32_t i = 0; i < len; i++) buf[i] = duplex_byte(d->tag, seq, i);
        if (md_stream_send(d->s, MD_PKT_VIDEO_FRAME, seq, buf, len) != 0) break;
        d->done++;
        d->bytes += MD_PACKET_HEADER_SIZE + len;
    }
    free(buf);
    return NULL;
}

static void *duplex_rx(void *arg) {
    Duplex *d = arg;
    for (uint32_t seq = 0; seq < DUPLEX_PACKETS; seq++) {
        MdPacketHeader hdr;
        uint8_t *payload = NULL;
        if (md_stream_recv(d->s, &hdr, &payload, 20000) != 0) break;
        bool intact = hdr.type == MD_PKT_VIDEO_FRAME && hdr.sequence == seq &&
                      hdr.payload_len == duplex_len(seq) && payload;
        for (uint32_t i = 0; intact && i < hdr.payload_len; i++)
            intact = payload[i] == duplex_byte(d->tag, seq, i);
        free(payload);
        if (!intact) break;
        d->done++;
        d->bytes += MD_PACKET_HEADER_SIZE + hdr.payload_len;
        if (d->gate && d->done == DUPLEX_PACKETS / 2) gate_open(d->gate);
    }
    if (d->gate) gate_open(d->gate); /* never strand the sender */
    return NULL;
}

static int test_tls_concurrent_duplex(void) {
    printf("  test_tls_concurrent_duplex... ");
    MdStream *client = NULL, *server = NULL;
    MdStreamServer *srv = connect_pair(true, &client, &server);

    Gate gate = { .open = false };
    REQUIRE(pthread_mutex_init(&gate.mu, NULL) == 0);
    REQUIRE(md_cond_init_monotonic(&gate.cv) == 0);
    Duplex srv_rx = { .s = server, .tag = 2 };
    Duplex srv_tx = { .s = server, .tag = 1 };
    Duplex cli_rx = { .s = client, .tag = 1, .gate = &gate };
    Duplex cli_tx = { .s = client, .tag = 2, .gate = &gate };
    Duplex *ends[] = { &srv_rx, &cli_rx, &srv_tx, &cli_tx };
    void *(*mains[])(void *) = { duplex_rx, duplex_rx, duplex_tx, duplex_tx };
    pthread_t tids[4];
    const uint64_t start = md_monotonic_ns();
    for (int i = 0; i < 4; i++)
        REQUIRE(pthread_create(&tids[i], NULL, mains[i], ends[i]) == 0);
    for (int i = 0; i < 4; i++)
        REQUIRE(pthread_join(tids[i], NULL) == 0);
    const uint64_t elapsed_ms = (md_monotonic_ns() - start) / 1000000u;

    for (int i = 0; i < 4; i++)
        MD_CHECK(ends[i]->done == DUPLEX_PACKETS);
    MD_CHECK(srv_tx.bytes == cli_rx.bytes && cli_tx.bytes == srv_rx.bytes);
    /* No direction waited out a 20 s receive timeout. */
    MD_CHECK(elapsed_ms < 20000);
    MdStreamStats ss, cs;
    md_stream_get_stats(server, &ss);
    md_stream_get_stats(client, &cs);
    MD_CHECK(ss.packets_sent == DUPLEX_PACKETS && ss.packets_recv == DUPLEX_PACKETS);
    MD_CHECK(cs.packets_sent == DUPLEX_PACKETS && cs.packets_recv == DUPLEX_PACKETS);
    MD_CHECK(ss.bytes_sent == srv_tx.bytes && ss.bytes_recv == srv_rx.bytes);
    MD_CHECK(cs.bytes_sent == cli_tx.bytes && cs.bytes_recv == cli_rx.bytes);
    MD_CHECK(md_stream_is_connected(server) && md_stream_is_connected(client));
    MD_CHECK(atomic_load(&ssl_overlaps) == 0); /* never two threads in one SSL */

    pthread_cond_destroy(&gate.cv);
    pthread_mutex_destroy(&gate.mu);
    md_stream_destroy(client);
    md_stream_destroy(server);
    md_stream_server_destroy(srv);
    printf("OK (%llu ms%s)\n", (unsigned long long)elapsed_ms,
           SSL_CALLS_COUNTED ? ", SSL calls counted" : "");
    return 0;
}

/* ── Main ───────────────────────────────────────────────────── */

/* ── Test: acceptor-backed server and adopted sockets (md-yqcl.2) ── */

#ifndef _WIN32
#include <sys/socket.h>

typedef struct {
    int next;        /* handed out by the next accept; -1 once taken */
    int accepts;
    int closed;
} PairAcceptor;

static MdSocket pair_accept(void *ctx, uint32_t timeout_ms, char *peer, size_t peer_len) {
    PairAcceptor *a = ctx;
    (void)timeout_ms;
    a->accepts++;
    int fd = a->next;
    a->next = -1;
    if (fd >= 0) snprintf(peer, peer_len, "pair-peer");
    return fd;
}

static void pair_close(void *ctx) { ((PairAcceptor *)ctx)->closed++; }

/* A server fed by an acceptor instead of a TCP listener, and a client stream
 * adopted from a connected local socket: the same pinned TLS and framing as
 * over TCP. This is the path the embedded FIPS node's streams take. */
static int test_acceptor_and_adopt(void) {
    printf("  test_acceptor_and_adopt... ");
    int sv[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    PairAcceptor pa = { .next = sv[0] };
    MdStreamAcceptor acceptor = { .accept = pair_accept, .close = pair_close, .ctx = &pa };
    MdStreamTlsConfig cfg = { .enabled = true };

    /* A create that fails leaves the acceptor with the caller. */
    MdStreamAcceptor none = { .close = pair_close, .ctx = &pa };
    REQUIRE(md_stream_server_create_acceptor(&none, 7700, &cfg) == NULL);
    REQUIRE(md_stream_server_create_acceptor(NULL, 7700, &cfg) == NULL);
    REQUIRE(pa.closed == 0);

    MdStreamServer *srv = md_stream_server_create_acceptor(&acceptor, 7700, &cfg);
    REQUIRE(srv != NULL);
    REQUIRE(md_stream_server_port(srv) == 7700);
    char pin[65];
    REQUIRE(md_stream_server_tls_fingerprint(srv, pin) == 0);

    ServerThread st = { .srv = srv };
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, server_thread, &st) == 0);
    MdStream *client = md_stream_adopt(sv[1]);
    REQUIRE(client != NULL);
    REQUIRE(!md_stream_is_tls(client));
    cfg.cert_sha256 = pin;
    REQUIRE(md_stream_start_tls(client, 5000, &cfg) == 0);
    REQUIRE(pthread_join(tid, NULL) == 0);
    REQUIRE(st.client != NULL);
    REQUIRE(md_stream_is_tls(client) && md_stream_is_tls(st.client));
    /* The acceptor's label names the accepted peer; an outbound stream has none. */
    REQUIRE(strcmp(md_stream_peer(st.client), "pair-peer") == 0);
    REQUIRE(md_stream_peer(client)[0] == '\0' && md_stream_peer(NULL)[0] == '\0');

    uint8_t out[4096];
    for (size_t i = 0; i < sizeof(out); i++) out[i] = (uint8_t)(i * 31u);
    REQUIRE(md_stream_send(client, MD_PKT_UI_TREE, 3, out, sizeof(out)) == 0);
    MdPacketHeader hdr;
    uint8_t *in = NULL;
    REQUIRE(md_stream_recv(st.client, &hdr, &in, 5000) == 0);
    REQUIRE(hdr.type == MD_PKT_UI_TREE && hdr.sequence == 3 &&
            hdr.payload_len == sizeof(out) && memcmp(in, out, sizeof(out)) == 0);
    free(in);

    /* Nothing more to accept: the acceptor's refusal is a NULL stream. */
    REQUIRE(md_stream_server_accept(srv, 10) == NULL);
    REQUIRE(pa.accepts == 2);

    md_stream_destroy(client);
    md_stream_destroy(st.client);
    md_stream_server_destroy(srv);
    REQUIRE(pa.closed == 1);

    /* Plaintext over a local pair: a frame written just before the writer
     * closed is still delivered (the reader sees POLLIN with POLLHUP), and
     * only then the end of stream. A socket handed over non-blocking works. */
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    REQUIRE(md_socket_nonblocking(sv[1], true) == 0);
    MdStream *writer = md_stream_adopt(sv[0]);
    MdStream *reader = md_stream_adopt(sv[1]);
    REQUIRE(writer && reader);
    /* The application backlog cap must never enlarge a native socketpair's
     * buffer. On Darwin POLLOUT also depends on room in the peer receive
     * buffer; an enlarged sender can wait while the peer drains bytes. */
    int small = 8192, before, after;
    socklen_t optlen = sizeof(before);
    REQUIRE(md_socket_setopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    REQUIRE(md_socket_getopt(sv[0], SOL_SOCKET, SO_SNDBUF, &before, &optlen) == 0);
    REQUIRE(md_stream_limit_send_backlog(writer) == 0);
    optlen = sizeof(after);
    REQUIRE(md_socket_getopt(sv[0], SOL_SOCKET, SO_SNDBUF, &after, &optlen) == 0);
    REQUIRE(before == after);
    REQUIRE(md_stream_send(writer, MD_PKT_UI_TREE, 9, out, sizeof(out)) == 0);
    md_stream_destroy(writer);
    in = NULL;
    REQUIRE(md_stream_recv(reader, &hdr, &in, 5000) == 0);
    REQUIRE(hdr.sequence == 9 && hdr.payload_len == sizeof(out) &&
            memcmp(in, out, sizeof(out)) == 0);
    free(in);
    in = NULL;
    REQUIRE(md_stream_recv(reader, &hdr, &in, 5000) < 0);
    REQUIRE(in == NULL);
    md_stream_destroy(reader);
    PASS();
    return 0;
}
#endif

#ifndef _WIN32
#include <sys/wait.h>

/* md-ky28: a session must never end silently. Each transport failure
 * records the first reason, and both peers log it. */
#if defined(__APPLE__) && defined(TCP_NOTSENT_LOWAT)
static int test_darwin_send_backlog(void) {
    printf("  test_darwin_send_backlog... ");
    MdStreamServer *server = md_stream_server_create("127.0.0.1", 0);
    REQUIRE(server);
    MdStream *peer = md_stream_connect("127.0.0.1", md_stream_server_port(server), 1000);
    MdStream *host = md_stream_server_accept(server, 1000);
    REQUIRE(peer && host);
    REQUIRE(md_stream_limit_send_backlog(host) == 0);
    int lowat = 0;
    socklen_t len = sizeof(lowat);
    REQUIRE(md_socket_getopt(md_stream_get_fd(host), IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, &len) == 0);
    REQUIRE(lowat == 128 * 1024);
    md_stream_destroy(peer);
    md_stream_destroy(host);
    md_stream_server_destroy(server);

    /* POSIX embedded FIPS hands the app one end of an AF_UNIX socketpair.
     * TCP options do not reach lwIP through that descriptor. */
    int sv[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    host = md_stream_adopt(sv[0]);
    REQUIRE(host);
    REQUIRE(md_stream_limit_send_backlog(host) == 0);
    len = sizeof(lowat);
    REQUIRE(md_socket_getopt(sv[0], IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, &len) != 0);
    REQUIRE(md_socket_getopt(sv[0], SOL_SOCKET, SO_SNDBUF, &lowat, &len) == 0);
    REQUIRE(lowat <= 128 * 1024);
    md_stream_destroy(host);
    close(sv[1]);
    PASS();
    return 0;
}
#endif

static int test_video_chunk_stream(void) {
    printf("  test_video_chunk_stream... ");
    uint8_t chunk[MD_VIDEO_CHUNK_PREFIX + 2] = {0};
    int sv[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    MdStream *sender = md_stream_adopt(sv[0]), *receiver = md_stream_adopt(sv[1]);
    REQUIRE(sender && receiver);
    md_stream_enable_video_chunks(receiver);
    md_video_chunk_prefix(chunk, 4, 0);
    memcpy(chunk + MD_VIDEO_CHUNK_PREFIX, "ab", 2);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 1, chunk, sizeof(chunk)));
    REQUIRE(!md_stream_send(sender, MD_PKT_PING, 2, NULL, 0));
    md_video_chunk_prefix(chunk, 4, 2);
    memcpy(chunk + MD_VIDEO_CHUNK_PREFIX, "cd", 2);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 3, chunk, sizeof(chunk)));
    MdPacketHeader h;
    uint8_t *payload = NULL;
    REQUIRE(!md_stream_recv(receiver, &h, &payload, 1000) && h.type == MD_PKT_PING && h.sequence == 2);
    REQUIRE(!payload);
    REQUIRE(!md_stream_recv(receiver, &h, &payload, 1000) && h.type == MD_PKT_VIDEO_FRAME && h.sequence == 3);
    REQUIRE(h.payload_len == 4 && !memcmp(payload, "abcd", 4));
    free(payload);
    md_video_chunk_prefix(chunk, 4, 0);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 4, chunk, sizeof(chunk)));
    md_stream_destroy(sender);
    REQUIRE(md_stream_recv(receiver, &h, &payload, 1000) < 0 && !payload);
    md_stream_destroy(receiver);

    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    sender = md_stream_adopt(sv[0]);
    receiver = md_stream_adopt(sv[1]);
    REQUIRE(sender && receiver);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 1, chunk, sizeof(chunk)));
    REQUIRE(md_stream_recv(receiver, &h, NULL, 1000) < 0);
    md_stream_destroy(sender);
    md_stream_destroy(receiver);
    PASS();
    return 0;
}

static int test_video_receive_ref(void) {
    printf("  test_video_receive_ref... ");
    int sv[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    MdStream *sender = md_stream_adopt(sv[0]), *receiver = md_stream_adopt(sv[1]);
    REQUIRE(sender && receiver);
    uint8_t data[256];
    memset(data, 0xff, sizeof(data));
    uint8_t *payload = NULL;
    AVBufferRef *ref = NULL;
    MdPacketHeader hdr;
    /* Legacy peer: no chunk negotiation. A short receive must clear bytes
     * overwritten by the larger previous packet in the same pool slot. */
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_FRAME, 1, data, sizeof(data)));
    REQUIRE(!md_stream_recv_video_ref(receiver, &hdr, &payload, &ref, 1000));
    REQUIRE(ref && payload == ref->data && hdr.payload_len == sizeof(data));
    uint8_t *slot = payload;
    av_buffer_unref(&ref);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_FRAME, 2, data, 1));
    REQUIRE(!md_stream_recv_video_ref(receiver, &hdr, &payload, &ref, 1000));
    REQUIRE(ref && payload == slot && hdr.payload_len == 1 && payload[0] == 0xff);
    for (size_t i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; i++) REQUIRE(payload[1+i] == 0);
    av_buffer_unref(&ref);

    md_stream_enable_video_chunks(receiver);
    uint8_t chunk[MD_VIDEO_CHUNK_PREFIX + 2];
    md_video_chunk_prefix(chunk, 4, 0);
    memcpy(chunk + MD_VIDEO_CHUNK_PREFIX, "ab", 2);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 3, chunk, sizeof(chunk)));
    REQUIRE(md_stream_recv_video_ref(receiver, &hdr, &payload, &ref, 10) == 1 && !ref && !payload);
    md_video_chunk_prefix(chunk, 4, 2);
    memcpy(chunk + MD_VIDEO_CHUNK_PREFIX, "cd", 2);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 4, chunk, sizeof(chunk)));
    REQUIRE(!md_stream_recv_video_ref(receiver, &hdr, &payload, &ref, 1000));
    REQUIRE(ref && payload == slot && hdr.type == MD_PKT_VIDEO_FRAME && hdr.payload_len == 4);
    AVBufferRef *retained = av_buffer_ref(ref);
    REQUIRE(retained);
    av_buffer_unref(&ref);

    /* Disconnection discards an incomplete assembly, not an outstanding
     * reference handed to a decoder on the previous complete frame. */
    md_video_chunk_prefix(chunk, 4, 0);
    REQUIRE(!md_stream_send(sender, MD_PKT_VIDEO_CHUNK, 5, chunk, sizeof(chunk)));
    md_stream_destroy(sender);
    REQUIRE(md_stream_recv_video_ref(receiver, &hdr, &payload, &ref, 1000) < 0 && !ref);
    md_stream_destroy(receiver);
    REQUIRE(!memcmp(retained->data, "abcd", 4));
    for (size_t i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; i++) REQUIRE(retained->data[4+i] == 0);
    av_buffer_unref(&retained);
    PASS();
    return 0;
}

static void note_test_pressure(void *data) {
    ++*(unsigned *)data;
}

static int test_close_reasons(void) {
    printf("  test_close_reasons... ");
    int sv[2];
    MdPacketHeader hdr;
    uint8_t *in = NULL;
    uint8_t out[64] = {1, 2, 3};

    /* Peer end of stream, after a delivered packet. */
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    MdStream *a = md_stream_adopt(sv[0]), *b = md_stream_adopt(sv[1]);
    REQUIRE(a && b && !md_stream_close_reason(a) && !md_stream_close_reason(NULL));
    REQUIRE(md_stream_send(a, MD_PKT_UI_TREE, 1, out, sizeof(out)) == 0);
    md_stream_destroy(a);
    REQUIRE(md_stream_recv(b, &hdr, &in, 5000) == 0);
    free(in);
    in = NULL;
    REQUIRE(md_stream_recv(b, &hdr, &in, 5000) < 0);
    REQUIRE(md_stream_close_reason(b) && strstr(md_stream_close_reason(b), "peer closed the connection"));
    md_stream_destroy(b);

    /* An invalid header names its type and length. */
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    b = md_stream_adopt(sv[1]);
    uint8_t bad[MD_PACKET_HEADER_SIZE] = {0xee, 0x42};
    REQUIRE(write(sv[0], bad, sizeof(bad)) == (ssize_t)sizeof(bad));
    REQUIRE(md_stream_recv(b, &hdr, &in, 5000) < 0);
    REQUIRE(md_stream_close_reason(b) && strstr(md_stream_close_reason(b), "invalid packet header"));
    close(sv[0]);
    md_stream_destroy(b);

    /* A reader that stops reading: the progress watchdog names the stall,
     * the packet type and its size, never a bare disconnect. */
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    a = md_stream_adopt(sv[0]);
    REQUIRE(md_stream_limit_send_backlog(a) == 0);
    size_t big = 1024 * 1024;
    uint8_t *payload = calloc(1, big);
    REQUIRE(payload);
    unsigned shed = 0;
    md_stream_set_write_pressure(a, note_test_pressure, &shed);
    REQUIRE(md_stream_send_progress(a, MD_PKT_VIDEO_FRAME, 1, payload, (uint32_t)big) < 0);
    REQUIRE(shed == 1);
    free(payload);
    const char *why = md_stream_close_reason(a);
    REQUIRE(why && strstr(why, "send stalled") && strstr(why, "type 0x01") && strstr(why, "1048576 bytes"));
    /* The first reason wins over later closes, explicit or not. */
    md_stream_close_because(a, "later reason");
    md_stream_close(a);
    REQUIRE(md_stream_close_reason(a) == why && strstr(why, "send stalled"));
    md_stream_destroy(a);
    close(sv[1]);

    /* An explicit application reason, and a bare close. */
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    a = md_stream_adopt(sv[0]);
    b = md_stream_adopt(sv[1]);
    md_stream_close_because(a, "viewer rejected host %s frame", "audio-live STATE");
    REQUIRE(!md_stream_is_connected(a) &&
            !strcmp(md_stream_close_reason(a), "viewer rejected host audio-live STATE frame"));
    REQUIRE(md_stream_recv(b, &hdr, &in, 5000) < 0);
    REQUIRE(strstr(md_stream_close_reason(b), "peer closed the connection"));
    md_stream_destroy(a);
    md_stream_destroy(b);
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    a = md_stream_adopt(sv[0]);
    b = md_stream_adopt(sv[1]);
    md_stream_close(a);
    REQUIRE(!strcmp(md_stream_close_reason(a), "closed locally"));
    REQUIRE(md_stream_recv(b, &hdr, &in, 5000) < 0);
    REQUIRE(strstr(md_stream_close_reason(b), "peer closed"));
    md_stream_destroy(a);
    md_stream_destroy(b);
    PASS();
    return 0;
}

/* What a process that has NOT ignored SIGPIPE must survive (md-yqcl.8): the
 * library's TLS writes go to a peer that has gone. Returns only if no
 * signal killed it; the number says which step failed. */
static int sigpipe_child(void) {
    signal(SIGPIPE, SIG_DFL);
    MdStreamTlsConfig cfg = { .enabled = true };

    /* A handshake toward a peer that is already closed. */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 10;
    close(sv[0]);
    MdStream *orphan = md_stream_adopt(sv[1]);
    if (!orphan) return 11;
    if (md_stream_start_tls(orphan, 2000, &cfg) == 0) return 12;
    md_stream_destroy(orphan);

    /* An established TLS stream whose peer goes away: data, then the
     * close_notify that md_stream_destroy() writes. */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 20;
    PairAcceptor pa = { .next = sv[0] };
    MdStreamAcceptor acceptor = { .accept = pair_accept, .close = pair_close, .ctx = &pa };
    MdStreamServer *srv = md_stream_server_create_acceptor(&acceptor, 7700, &cfg);
    char pin[65];
    if (!srv || md_stream_server_tls_fingerprint(srv, pin) != 0) return 21;
    ServerThread st = { .srv = srv };
    pthread_t tid;
    if (pthread_create(&tid, NULL, server_thread, &st) != 0) return 22;
    MdStream *client = md_stream_adopt(sv[1]);
    cfg.cert_sha256 = pin;
    if (!client || md_stream_start_tls(client, 5000, &cfg) != 0) return 23;
    if (pthread_join(tid, NULL) != 0 || !st.client) return 24;
    /* The peer closes; its socket is gone when the writes below happen. */
    md_stream_destroy(client);
    uint8_t out[4096] = {0};
    int failed = 0;
    for (int i = 0; i < 64 && !failed; i++)
        failed = md_stream_send(st.client, MD_PKT_UI_TREE, (uint32_t)i, out, sizeof(out)) != 0;
    if (!failed) return 25;
    md_stream_destroy(st.client);

    /* And the side that is closed first while its peer already hung up. */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 30;
    pa = (PairAcceptor){ .next = sv[0] };
    st = (ServerThread){ .srv = srv };
    if (pthread_create(&tid, NULL, server_thread, &st) != 0) return 31;
    MdStream *second = md_stream_adopt(sv[1]);
    if (!second || md_stream_start_tls(second, 5000, &cfg) != 0) return 32;
    if (pthread_join(tid, NULL) != 0 || !st.client) return 33;
    md_stream_destroy(st.client);
    md_stream_destroy(second);   /* close_notify into a closed peer */
    md_stream_server_destroy(srv);
    return 0;
}

/* A peer that takes the ClientHello and hangs up. The client has by then
 * been told "nothing to read yet" once, and the close that follows must
 * still read as a close: at once, not when the handshake timeout runs out. */
static void *swallow_and_close(void *arg) {
    int fd = *(int *)arg;
    char byte;
    if (read(fd, &byte, 1) == 1) {
        /* Let the client's first read find nothing before the close. */
        struct pollfd idle = { .fd = fd, .events = POLLOUT };
        poll(&idle, 1, 0);
        usleep(100 * 1000);
    }
    close(fd);
    return NULL;
}

static int test_tls_handshake_sees_peer_close(void) {
    printf("  test_tls_handshake_sees_peer_close... ");
    int sv[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pthread_t tid;
    REQUIRE(pthread_create(&tid, NULL, swallow_and_close, &sv[0]) == 0);
    MdStream *client = md_stream_adopt(sv[1]);
    REQUIRE(client != NULL);
    MdStreamTlsConfig cfg = { .enabled = true };
    uint32_t start = md_stream_now_ms();
    REQUIRE(md_stream_start_tls(client, 8000, &cfg) != 0);
    uint32_t took = md_stream_now_ms() - start;
    REQUIRE(pthread_join(tid, NULL) == 0);
    if (took >= 4000) printf("took %u ms ", took);
    REQUIRE(took < 4000);
    md_stream_destroy(client);
    PASS();
    return 0;
}

static int test_tls_writes_raise_no_sigpipe(void) {
    printf("  test_tls_writes_raise_no_sigpipe... ");
    fflush(stdout);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) _exit(sigpipe_child());
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    if (WIFSIGNALED(status)) printf("killed by signal %d ", WTERMSIG(status));
    else if (WEXITSTATUS(status)) printf("child step %d ", WEXITSTATUS(status));
    REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    PASS();
    return 0;
}
#endif

int main(void) {
    /* Ignore SIGPIPE — normal for socket tests where peers disconnect */
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif

    printf("test_stream: TCP stream transport tests\n");

    int failures = 0;
    failures += test_server_lifecycle();
    failures += test_bind_addresses();
    failures += test_connect_and_send();
    test_rtt_window();
    failures += test_ping_pong();
    failures += test_empty_payload();
    failures += test_recv_timeout();
    failures += test_partial_recv_timeout();
    failures += test_tls_roundtrip();
    failures += test_tls_pinning();
    failures += test_plaintext_no_tls();
    failures += test_concurrent_send_recv_peer_close(false);
    failures += test_concurrent_send_recv_peer_close(true);
    failures += test_tls_concurrent_duplex();
    failures += test_deadline_send();
    failures += test_feature_outer_bound();
    failures += test_feature_not_keepalive();
    failures += test_feature_blocked_receiver();
    failures += test_feature_admission();
    failures += test_feature_queue();
    failures += test_reject_without_handshake();
#ifndef _WIN32
    failures += test_acceptor_and_adopt();
    failures += test_video_chunk_stream();
    failures += test_video_receive_ref();
#if defined(__APPLE__) && defined(TCP_NOTSENT_LOWAT)
    failures += test_darwin_send_backlog();
#endif
    failures += test_close_reasons();
    failures += test_tls_handshake_sees_peer_close();
    failures += test_tls_writes_raise_no_sigpipe();
#endif

    md_test_failures += failures;
    return md_test_report();
}
