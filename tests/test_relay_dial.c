/* Exercise the bridge's actual mixed-provenance pool registration and DNS
 * worker, with only the worker's system lookup replaced at compile time. */
#undef getaddrinfo
#include <netdb.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <nostr-simple-pool.h>
#include "md_time.h"
#include "relay_plan.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static atomic_uint lookups;

int md_test_getaddrinfo(const char *host, const char *service, const struct addrinfo *hints,
                        struct addrinfo **answers) {
    CHECK(!strcmp(host, "localhost"));
    unsigned call = atomic_fetch_add(&lookups, 1);
    /* Only the planning lookup sees a public address; there is no public
     * service in this test. Change both answer and address family at redial. */
    const char *address = call == 0 ? "8.8.8.8" : call == 1 ? "127.0.0.1" : "::ffff:127.0.0.1";
    struct addrinfo numeric = *hints;
    numeric.ai_flags |= AI_NUMERICHOST;
    return getaddrinfo(address, service, &numeric, answers);
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned failures;
} DialProbe;

static void observe(NostrRelay *relay, NostrRelayConnectionState old,
                    NostrRelayConnectionState state, void *data) {
    (void)old;
    if (state != NOSTR_RELAY_STATE_BACKOFF) return;
    DialProbe *probe = data;
    pthread_mutex_lock(&probe->mu);
    unsigned failure = ++probe->failures;
    if (failure <= 3) {
        CHECK(atomic_load(&lookups) == failure + 1);
        CHECK(nostr_relay_get_reconnect_attempt(relay) == (failure == 2 ? 2 : 1));
        uint64_t pending = nostr_relay_get_next_reconnect_ms(relay);
        CHECK(pending <= (failure == 2 ? 1250 : 625));
        /* Run the explicit wake on the dial owner at the BACKOFF boundary,
         * before it can start another attempt. Check the scheduled deadline
         * and streak, not elapsed wall time across threads. */
        if (failure == 2) {
            nostr_relay_reconnect_now(relay);
            CHECK(nostr_relay_get_next_reconnect_ms(relay) == 0);
            CHECK(nostr_relay_get_reconnect_attempt(relay) == 0);
        } else if (failure == 3) {
            nostr_relay_reconnect_now(relay);
            CHECK(nostr_relay_get_reconnect_attempt(relay) == 1);
        }
    }
    pthread_cond_signal(&probe->cv);
    pthread_mutex_unlock(&probe->mu);
}

int main(void) {
    int trap = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(trap >= 0);
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    CHECK(bind(trap, (struct sockaddr *)&local, sizeof(local)) == 0);
    CHECK(listen(trap, 8) == 0 && fcntl(trap, F_SETFL, O_NONBLOCK) == 0);
    socklen_t len = sizeof(local);
    CHECK(getsockname(trap, (struct sockaddr *)&local, &len) == 0);
    char url[100];
    snprintf(url, sizeof(url), "wss://localhost:%u", (unsigned)ntohs(local.sin_port));
    MdRelayPlan plan = {0};
    CHECK(md_relay_plan_add(&plan, url, MD_RELAY_DM_LIST));
    CHECK(atomic_load(&lookups) == 1);
    NostrSimplePool *pool = nostr_simple_pool_new();
    CHECK(pool);
    nostr_simple_pool_disconnect_all(pool);
    NostrRelay *relay = md_relay_session_register(pool, &plan.target[0]);
    CHECK(relay);
    DialProbe probe = { .mu = PTHREAD_MUTEX_INITIALIZER };
    CHECK(!md_cond_init_monotonic(&probe.cv));
    nostr_relay_set_state_callback(relay, observe, &probe);
    nostr_simple_pool_start(pool);
    pthread_mutex_lock(&probe.mu);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(10000000000);
    while (probe.failures < 3)
        CHECK(!md_cond_timedwait_until(&probe.cv, &probe.mu, deadline));
    pthread_mutex_unlock(&probe.mu);
    nostr_simple_pool_free(pool);
    CHECK(accept(trap, NULL, NULL) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    close(trap);
    pthread_cond_destroy(&probe.cv);
    pthread_mutex_destroy(&probe.mu);
    md_relay_plan_clear(&plan);
    puts("initial and repeat dials rejected changed DNS; BACKOFF wake reset the streak and coalesced");
    return 0;
}
