#include "host_presence.h"
#include <json.h>
#include <nostr-filter.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define SENDER "0000000000000000000000000000000000000000000000000000000000000001"
#define RECIPIENT "0000000000000000000000000000000000000000000000000000000000000002"

static void boundary(NostrPoolSubscription *sub, NostrRelay *relay, const char *state,
    const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub; (void)relay; (void)reason; (void)info; (void)data;
    if (!strcmp(state, "EOSE")) { puts("EOSE"); fflush(stdout); }
}

static void auth(NostrRelayAuthRequest *req, void *data) {
    (void)data;
    NostrEvent *event = nostr_event_copy(nostr_relay_auth_request_get_event(req));
    bool ok = event && !nostr_event_sign(event, RECIPIENT);
    nostr_relay_auth_request_complete(req, ok ? event : NULL, ok ? NULL : "fixture signing failed");
    nostr_event_free(event);
}

/* Standalone loopback prerequisite probe; run via private_presence_refire_fixture.py.
 * Mirror the real host bridge's recovery-window configuration. */
static int refire(const char *url) {
    CHECK(!strncmp(url, "ws://127.0.0.1:", 15));
    NostrSimplePool *pool = nostr_simple_pool_new();
    CHECK(pool);
    nostr_simple_pool_set_auto_unsub_on_eose(pool, false);
    CHECK(nostr_simple_pool_set_recovery_window(pool, 2 * 86400 + 300));
    nostr_simple_pool_ensure_relay_async(pool, url);
    CHECK(pool->relay_count == 1);
    char *pk = nostr_key_get_public(RECIPIENT);
    CHECK(pk && nostr_relay_set_auth_signer_full(pool->relays[0], NOSTR_RELAY_AUTH_ON_CHALLENGE,
        1, pk, auth, NULL, NULL));
    NostrFilters *filters = nostr_filters_new();
    NostrFilter *f = nostr_filter_builder_build(nostr_filter_builder_tag(nostr_filter_builder_kinds(
        nostr_filter_builder_new(), MD_PRIVATE_PRESENCE_KIND, -1), "p", pk));
    CHECK(filters && f && nostr_filters_add(filters, f));
    nostr_filter_free(f);
    NostrPoolSubscription *sub = nostr_simple_pool_subscription_open(pool, &url, 1, filters,
        false, NULL, boundary, NULL);
    nostr_filters_free(filters);
    CHECK(sub);
    nostr_simple_pool_start(pool);
    CHECK(getchar() == '\n');
    nostr_pool_subscription_free(sub);
    nostr_simple_pool_stop(pool);
    nostr_simple_pool_free(pool);
    free(pk);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--refire")) return refire(argv[2]);
    CHECK(argc == 1);
    int64_t now = time(NULL);
    MdPresenceMessage query = {0}, out;
    CHECK(md_presence_nonce(query.nonce));
    char *wire = md_presence_encode(&query);
    CHECK(wire && md_presence_decode(wire, now, now + 9, &out));
    CHECK(!out.reply && !strcmp(out.nonce, query.nonce));
    CHECK(!md_presence_decode(wire, now, now + 10, &out));
    CHECK(!md_presence_decode(wire, now, now - 1, &out));
    CHECK(!md_presence_decode("{\"type\":\"presence_query\",\"v\":1,\"v\":1,"
        "\"nonce\":\"00000000000000000000000000000000\"}", now, now, &out));

    char *sender = nostr_key_get_public(SENDER), *recipient = nostr_key_get_public(RECIPIENT);
    CHECK(sender && recipient && strcmp(sender, recipient));
    NostrEvent *rumor = nostr_nip17_create_rumor(sender, recipient, wire, now);
    CHECK(rumor);
    NostrEvent *seal = nostr_nip17_create_seal(rumor, SENDER, recipient);
    CHECK(seal);
    NostrEvent *first = md_presence_wrap(seal, recipient);
    NostrEvent *second = md_presence_wrap(seal, recipient);
    CHECK(first && second);
    CHECK(strcmp(first->pubkey, second->pubkey) && strcmp(first->id, second->id));
    MdSigner *key = md_signer_create_direct(RECIPIENT);
    CHECK(key);
    for (unsigned i = 0; i < 2; ++i) {
        NostrEvent *wrap = i ? second : first;
        char id[65];
        CHECK(nostr_event_validate(wrap, id) == NOSTR_EVENT_VALIDATION_OK);
        CHECK(wrap->kind == MD_PRIVATE_PRESENCE_KIND && strcmp(wrap->pubkey, sender) && strcmp(wrap->pubkey, recipient));
        CHECK(wrap->created_at >= now - 2 * 86400 && wrap->created_at <= time(NULL));
        CHECK(nostr_tags_size(wrap->tags) == 1);
        NostrTag *p = nostr_tags_get(wrap->tags, 0);
        CHECK(nostr_tag_size(p) == 2 && !strcmp(nostr_tag_get(p, 0), "p") && !strcmp(nostr_tag_get(p, 1), recipient));
        char *outer = nostr_event_serialize_compact(wrap);
        CHECK(outer && !strstr(outer, sender) && !strstr(outer, query.nonce) && !strstr(outer, "presence_query"));
        free(outer);
        char *sealed = NULL;
        CHECK(md_signer_nip44_decrypt(key, wrap->pubkey, wrap->content, &sealed) == MD_SIGNER_OK);
        NostrEvent *decoded = nostr_event_new();
        CHECK(decoded && !nostr_event_deserialize(decoded, sealed));
        CHECK(nostr_nip17_validate_seal(decoded, rumor) && !strcmp(decoded->pubkey, sender));
        CHECK(!strcmp(decoded->id, seal->id));
        nostr_event_free(decoded);
        free(sealed);
    }
    md_signer_destroy(key);
    nostr_event_free(first);
    nostr_event_free(second);
    nostr_event_free(seal);
    nostr_event_free(rumor);
    free(recipient);
    free(sender);
    free(wire);

    query.reply = true;
    wire = md_presence_encode(&query);
    CHECK(wire && md_presence_decode(wire, now, now + 299, &out));
    CHECK(out.reply && !strcmp(out.nonce, query.nonce));
    CHECK(!md_presence_decode(wire, now, now + 300, &out));
    CHECK(!md_presence_decode("{\"type\":\"presence_reply\",\"v\":1,"
        "\"nonce\":\"00000000000000000000000000000000\",\"available_to_request\":false}", now, now, &out));
    free(wire);
    return 0;
}
