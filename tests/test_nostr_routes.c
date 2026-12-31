#include "nostr.h"
#include "md_time.h"
#include <nostr-kinds.h>
#include <json.h>
#include <nostr-tag.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SK "0000000000000000000000000000000000000000000000000000000000000001"
#define PEER_SK "0000000000000000000000000000000000000000000000000000000000000002"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static char *event_json(int kind, const char *sk, const char *url) {
    NostrEvent *event = nostr_event_new();
    CHECK(event);
    char *pk = md_nostr_get_pubkey(sk);
    CHECK(pk);
    nostr_event_set_pubkey(event, pk);
    free(pk);
    nostr_event_set_kind(event, kind);
    nostr_event_set_created_at(event, (int64_t)time(NULL));
    nostr_event_set_content(event, "");
    if (url) {
        NostrTags *tags = nostr_tags_new(0);
        CHECK(tags);
        NostrTag *tag = kind == NOSTR_KIND_DM_RELAY_LIST ? nostr_tag_new("relay", url, NULL) :
                                                        nostr_tag_new("r", url, "write", NULL);
        CHECK(tag);
        nostr_tags_append(tags, tag);
        nostr_event_set_tags(event, tags);
    }
    CHECK(!nostr_event_sign(event, sk));
    char *json = nostr_event_serialize(event);
    nostr_event_free(event);
    CHECK(json);
    return json;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const char *url;
    MdNostr *host;
    bool refused, answered, reply_acknowledged;
} Exchange;

static void dm(const char *sender, const char *content, const MdNostrDmInfo *info, void *data) {
    (void)sender; (void)info;
    Exchange *exchange = data;
    pthread_mutex_lock(&exchange->mu);
    exchange->answered |= !strcmp(content, "{\"answer\":1}");
    pthread_cond_signal(&exchange->cv);
    pthread_mutex_unlock(&exchange->mu);
}

/* Like metadesk-host: reads and answers on its configured relay only, and
 * does not look up the client's inbox list. */
static void host_dm(const char *sender, const char *content, const MdNostrDmInfo *info, void *data) {
    (void)content; (void)info;
    Exchange *exchange = data;
    CHECK(md_nostr_send_session_accept(exchange->host, sender, "{\"answer\":1}") == 0);
    pthread_mutex_lock(&exchange->mu);
    exchange->reply_acknowledged = true;
    pthread_cond_signal(&exchange->cv);
    pthread_mutex_unlock(&exchange->mu);
}

static void refused(const char *url, const char *reason, void *data) {
    Exchange *exchange = data;
    CHECK((!exchange->url || !strcmp(url, exchange->url)) && reason &&
          !strcmp(reason, "restricted: fixture inbox refusal"));
    pthread_mutex_lock(&exchange->mu);
    exchange->refused = true;
    pthread_cond_signal(&exchange->cv);
    pthread_mutex_unlock(&exchange->mu);
}

static void request_result(const char *id, bool ok, void *data) {
    (void)id; (void)ok; (void)data;
}

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "events")) {
        char *events[] = {event_json(NOSTR_KIND_DM_RELAY_LIST, SK, argv[2]),
            event_json(NOSTR_KIND_DM_RELAY_LIST, PEER_SK, argv[3]),
            event_json(NOSTR_KIND_RELAY_LIST_METADATA, SK, argv[4])};
        for (size_t i = 0; i < 3; ++i) { puts(events[i]); free(events[i]); }
        return 0;
    }
    bool fallback = argc == 7 && !strcmp(argv[6], "fallback");
    bool cache = argc == 7 && !strcmp(argv[6], "cache");
    CHECK(argc == 6 || fallback || cache);
    const char **urls = (const char **)&argv[1];
    const int count = 5;
    MdRelayPlan bootstrap = {0};
    for (int i = 0; i < count; ++i)
        CHECK(md_relay_plan_add(&bootstrap, urls[i], MD_RELAY_CONFIGURED));
    char *peer_key = md_nostr_get_pubkey(PEER_SK), *other = md_nostr_get_pubkey(SK);
    CHECK(peer_key && other);
    MdIdentity peer = {0};
    memcpy(peer.pubkey, peer_key, sizeof(peer.pubkey));
    Exchange exchange = {.mu = PTHREAD_MUTEX_INITIALIZER, .url = fallback ? NULL : urls[2]};
    CHECK(!md_cond_init_monotonic(&exchange.cv));
    MdNostrCallbacks host_cbs = {.on_dm = host_dm, .dm_userdata = &exchange};
    MdNostrConfig host_cfg = {.sk_hex = PEER_SK, .relay_urls = &urls[3], .relay_count = 1};
    exchange.host = md_nostr_create(&host_cfg, &host_cbs);
    CHECK(exchange.host);
    MdNostrCallbacks cbs = {.on_dm = dm, .dm_userdata = &exchange, .on_dm_relay_unavailable = refused};
    if (cache) cbs.on_client_request_result = request_result;
    MdNostrConfig cfg = {.sk_hex = SK, .relay_urls = urls, .relay_count = count,
        .bootstrap_plan = &bootstrap, .session_peer = &peer};
    MdNostr *bridge = md_nostr_create(&cfg, &cbs);
    CHECK(bridge);
    CHECK(md_nostr_send_session_request(bridge, other, "{}") == -1);
    CHECK(md_nostr_send_session_request(bridge, peer_key, "{}") == 0);
    char *doc = event_json(NOSTR_KIND_TEXT_NOTE, SK, NULL);
    CHECK(md_nostr_publish_signed_json(bridge, doc) == 0);
    free(doc);
    uint64_t deadline = md_monotonic_ns() + 5000000000ULL;
    pthread_mutex_lock(&exchange.mu);
    /* Our own inbox relay refuses us; the answer is on the host's relay.
     * Client EVENT delivery and the host publisher observing OK are independent.
     * Destroying the host before both finish can cancel the publish in flight. */
    while (!(exchange.refused && exchange.answered && exchange.reply_acknowledged) &&
           !md_cond_timedwait_until(&exchange.cv, &exchange.mu, deadline)) {}
    CHECK(exchange.refused);
    CHECK(exchange.answered);
    CHECK(exchange.reply_acknowledged);
    pthread_mutex_unlock(&exchange.mu);
    md_nostr_destroy(bridge);
    md_nostr_destroy(exchange.host);
    md_nostr_shutdown();
    pthread_cond_destroy(&exchange.cv);
    pthread_mutex_destroy(&exchange.mu);
    md_relay_plan_clear(&bootstrap);
    free(peer_key); free(other);
    return 0;
}
