/* The manager's FIPS preferences on the private launch channel (md-yqcl.11):
 * what the manager may send, and that the client reads back exactly that. */
#include "managed_launch.h"
#include "md_test.h"
#include "identity_resolver.h"
#include "session.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define KEY "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
#define OTHER_KEY "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5"

static MdManagedLaunch base(void) {
    MdManagedLaunch c = { .port = 7700, .relay_count = 1, .capabilities = MD_CAP_VIDEO };
    snprintf(c.address, sizeof(c.address), "%s", KEY);
    snprintf(c.pin, sizeof(c.pin), "%s", KEY);
    snprintf(c.signer, sizeof(c.signer), "%s", OTHER_KEY);
    snprintf(c.relays[0], sizeof(c.relays[0]), "ws://127.0.0.1:1");
    return c;
}

static void set(MdManagedLaunch *c, const char *mode, const char *stun, const char *config) {
    memset(c->fips_mode, 0, sizeof(c->fips_mode));
    memset(c->fips_stun, 0, sizeof(c->fips_stun));
    memset(c->fips_config, 0, sizeof(c->fips_config));
    snprintf(c->fips_mode, sizeof(c->fips_mode), "%s", mode);
    c->fips_stun_count = 0;
    if (stun) snprintf(c->fips_stun[c->fips_stun_count++], sizeof(c->fips_stun[0]), "%s", stun);
    if (config) snprintf(c->fips_config, sizeof(c->fips_config), "%s", config);
}

/* The manager and the client are two processes: the writer gets its own
 * thread, as a message larger than the socket buffer needs its reader. */
typedef struct { int fd; const MdManagedLaunch *c; bool ok; } Writer;

static void *write_launch(void *arg) {
    Writer *w = arg;
    w->ok = md_managed_launch_write(w->fd, w->c);
    if (!w->ok) shutdown(w->fd, SHUT_WR); /* nothing was sent: do not leave the reader waiting */
    return NULL;
}

/* One configuration through a fresh channel; whether it arrived intact. */
static bool carried(const MdManagedLaunch *c) {
    int pair[2];
#ifdef __linux__
    int type = SOCK_SEQPACKET;
#else
    int type = SOCK_STREAM;
#endif
    if (socketpair(AF_UNIX, type, 0, pair) != 0) return false;
    static MdManagedLaunch got;
    Writer w = { .fd = pair[0], .c = c };
    pthread_t tid;
    if (pthread_create(&tid, NULL, write_launch, &w) != 0) { close(pair[0]); close(pair[1]); return false; }
    bool arrived = md_managed_launch_read(pair[1], &got);
    pthread_join(tid, NULL);
    bool ok = w.ok && arrived &&
              !strcmp(got.fips_mode, c->fips_mode) && got.fips_stun_count == c->fips_stun_count &&
              !strcmp(got.fips_config, c->fips_config) && !strcmp(got.address, c->address) &&
              got.relay_count == c->relay_count && got.port == c->port;
    for (size_t i = 0; ok && i < c->relay_count; ++i) ok = !strcmp(got.relays[i], c->relays[i]);
    for (size_t i = 0; ok && i < c->fips_stun_count; ++i) ok = !strcmp(got.fips_stun[i], c->fips_stun[i]);
    close(pair[0]);
    close(pair[1]);
    return ok;
}

int main(void) {
    MdManagedLaunch c = base();
    MD_CHECK(md_managed_launch_fips_valid(&c) && carried(&c)); /* no preference: the client's default */

    struct { const char *mode, *stun, *config; bool valid; } cases[] = {
        { "daemon", NULL, NULL, true },
        { "auto", NULL, NULL, true },
        { "auto", "stun:stun.example:3478", NULL, true },
        { "auto", NULL, "/etc/metadesk/fips.yaml", true },
        { "embedded", "stun:stun.example:3478", NULL, true },
        { "embedded", NULL, "/etc/metadesk/fips.yaml", true },
        { "embedded", NULL, NULL, false },                       /* nothing to be found by */
        { "embedded", "stun:s:1", "/etc/metadesk/fips.yaml", false },
        { "auto", "stun:s:1", "/etc/metadesk/fips.yaml", false },
        { "daemon", "stun:s:1", NULL, false },
        { "", "stun:s:1", NULL, false },
        { "", NULL, "/etc/metadesk/fips.yaml", false },
        { "embedded", "turn:s:1", NULL, false },
        { "embedded", "stun:", NULL, false },
        { "embedded", "stun:s", NULL, false },                   /* no port */
        { "embedded", "stun::3478", NULL, false },               /* no host */
        { "embedded", "stun:s:", NULL, false },
        { "embedded", "stun:s:0", NULL, false },
        { "embedded", "stun:s:65536", NULL, false },
        { "embedded", "stun:s:34a8", NULL, false },
        { "embedded", "stun:s p:3478", NULL, false },
        { "embedded", "stun:s\n:3478", NULL, false },
        { "embedded", "stun:2001:db8::1:3478", NULL, false },    /* IPv6 goes in brackets */
        { "embedded", "stun:[2001:db8::1]:3478", NULL, true },
        { "embedded", "stun:[]:3478", NULL, false },
        { "embedded", "stun:192.0.2.7:65535", NULL, true },
        { "embedded", NULL, "relative/fips.yaml", false },
        { "sideways", NULL, NULL, false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        set(&c, cases[i].mode, cases[i].stun, cases[i].config);
        MD_CHECK_MSG(md_managed_launch_fips_valid(&c) == cases[i].valid, cases[i].mode);
        MD_CHECK_MSG(carried(&c) == cases[i].valid, cases[i].mode);
    }

    /* The largest message there is: every relay and every STUN slot at full
     * length, in one packet. */
    set(&c, "embedded", NULL, NULL);
    for (size_t i = 0; i < MD_MANAGED_FIPS_STUN_MAX; ++i) {
        memset(c.fips_stun[i], 'a', MD_MANAGED_FIPS_URL_MAX);
        memcpy(c.fips_stun[i], "stun:", 5);
        memcpy(c.fips_stun[i] + MD_MANAGED_FIPS_URL_MAX - 5, ":3478", 5);
        c.fips_stun[i][5] = (char)('b' + i); /* each its own */
    }
    c.fips_stun_count = MD_MANAGED_FIPS_STUN_MAX;
    MD_CHECK(md_managed_launch_fips_valid(&c) && carried(&c));
    for (size_t i = 0; i < MD_RELAY_TARGET_MAX; ++i) {
        memset(c.relays[i], 'r', MD_RELAY_URL_MAX);
        memcpy(c.relays[i], "wss://", 6);
        c.relays[i][6] = (char)('a' + i);
    }
    c.relay_count = MD_RELAY_TARGET_MAX;
    MD_CHECK(carried(&c));
    /* And the other shape: the longest configuration path instead. */
    c.fips_stun_count = 0;
    memset(c.fips_stun, 0, sizeof(c.fips_stun));
    memset(c.fips_config, 'p', MD_MANAGED_FIPS_PATH_MAX);
    c.fips_config[0] = '/';
    MD_CHECK(md_managed_launch_fips_valid(&c) && carried(&c));
    memset(c.fips_config, 0, sizeof(c.fips_config));
    c.relay_count = 1;
    c.fips_stun_count = MD_MANAGED_FIPS_STUN_MAX;
    for (size_t i = 0; i < MD_MANAGED_FIPS_STUN_MAX; ++i) snprintf(c.fips_stun[i], sizeof(c.fips_stun[i]), "stun:s:1");
    c.fips_stun_count = MD_MANAGED_FIPS_STUN_MAX + 1;
    MD_CHECK(!md_managed_launch_fips_valid(&c) && !carried(&c));
    c.fips_stun_count = 1;
    memset(c.fips_stun[0], 'a', sizeof(c.fips_stun[0])); /* not terminated */
    MD_CHECK(!md_managed_launch_fips_valid(&c));

    /* A direct route is plain TCP to an address: never an embedded-node session. */
    c = base();
    snprintf(c.route, sizeof(c.route), "::1");
    set(&c, "embedded", "stun:s:1", NULL);
    MD_CHECK(md_managed_launch_fips_valid(&c) && !carried(&c));
    set(&c, "auto", "stun:s:1", NULL);
    MD_CHECK(carried(&c));
    return md_test_report();
}
