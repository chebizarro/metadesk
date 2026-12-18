#include "host_presence.h"
#include "managed_store_controller.h"
#include "md_test.h"
#include "md_time.h"
#include <pthread.h>
#include <stdio.h>
#include "nostr.h"
#include <jansson.h>
#include <json.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SENDER "0000000000000000000000000000000000000000000000000000000000000001"
#define RECIPIENT "0000000000000000000000000000000000000000000000000000000000000002"
#define FIPS_NODE "0000000000000000000000000000000000000000000000000000000000000003"

static void rejects(json_t *j, int64_t now) {
    char *wire = json_dumps(j, JSON_COMPACT);
    MdPresenceMessage out;
    MD_CHECK(wire && !md_presence_decode(wire, now, now, &out));
    free(wire);
}

#ifndef _WIN32
#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; } } while (0)
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv;
static unsigned wakeups;
static void changed(void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&mu);
    ++wakeups;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
}
static uint32_t host_caps(const char *peer, void *ctx) { (void)peer; (void)ctx; return MD_CAP_VIDEO; }
static const char *host_node(void *ctx) { return ctx; }
static void acl_changed(const MdNostrAclView *view, void *ctx) { (void)view; (void)ctx; }

static MdAccountBinding *role(const char *dir, MdAccountRole role, MdSigner *signer, MdAccounts **out) {
    char *pk = NULL;
    if (md_signer_get_pubkey(signer, &pk) || md_accounts_open(dir, NULL, out) ||
        md_accounts_add(*out, MD_SIGNER_DIRECT_KEY, pk, "fixture") ||
        md_accounts_bind_role(*out, role, MD_SIGNER_DIRECT_KEY, pk, signer)) { free(pk); return NULL; }
    free(pk);
    return md_accounts_acquire_role(*out, role);
}

static int live(const char *url, const char *host_dir, const char *client_dir) {
    REQUIRE(!strncmp(url, "ws://127.0.0.1:", 15));
    REQUIRE(!md_cond_init_monotonic(&cv));
    char node[MD_FIPS_EMBED_NPUB_MAX];
    char *pk = nostr_key_get_public(FIPS_NODE), *peer = nostr_key_get_public(SENDER);
    REQUIRE(pk && peer && !md_fips_pubkey_hex_to_npub(pk, node, sizeof(node)));
    MdSigner *host_key = md_signer_create_direct(RECIPIENT), *client_key = md_signer_create_direct(SENDER);
    MdAccounts *ha = NULL, *ca = NULL;
    MdAccountBinding *host_owner = role(host_dir, MD_ACCOUNT_HOST, host_key, &ha);
    MdAccountBinding *client_owner = role(client_dir, MD_ACCOUNT_CLIENT, client_key, &ca);
    REQUIRE(host_owner && client_owner);
    MdNostrConfig cfg = {.owner=host_owner, .relay_urls=&url, .relay_count=1, .live_only_dms=true};
    MdNostrCallbacks callbacks = {.on_acl_winner=acl_changed, .presence_host_caps=host_caps,
                                 .presence_host_node=host_node, .presence_userdata=node};
    MdNostr *host = md_nostr_create(&cfg, &callbacks);
    REQUIRE(host && !md_nostr_wait_history(host, 8000));
    REQUIRE(!md_nostr_allowlist_add(host, peer, "video"));
    uint64_t revision = 0;
    REQUIRE(!md_nostr_presence_enabled(host, &revision, NULL));
    REQUIRE(!md_nostr_presence_set(host, revision, true));
    MdStoreController *store = md_store_controller_open(client_owner, client_dir, changed, NULL);
    MdRelayPlan relays = {0};
    REQUIRE(store && md_relay_plan_add(&relays, url, MD_RELAY_CONFIGURED) && md_store_controller_start(store, &relays));
    char book[80];
    snprintf(book, sizeof(book), "[[\"p\",\"%s\"]]", md_nostr_get_npub(host));
    REQUIRE(md_store_controller_wait(store, MD_STORE_HOSTS, md_monotonic_ns() + UINT64_C(8000000000)) == MD_SYNC_READY);
    REQUIRE(md_store_controller_edit(store, MD_STORE_HOSTS, MD_EDIT_STAGE, "", book) == MD_STORE_PENDING);
    REQUIRE(md_store_controller_flush(store, MD_STORE_HOSTS) == MD_STORE_OK);
    puts("READY"); fflush(stdout);
    REQUIRE(getchar() == 'g');
    md_store_controller_presence_visible(store, true);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(15000000000);
    MdPresenceObservation out[MD_PRESENCE_REFRESH_LIMIT];
    for (;;) {
        pthread_mutex_lock(&mu);
        unsigned generation = wakeups;
        pthread_mutex_unlock(&mu);
        if (md_store_controller_presence_snapshot(store, out) == 1) break;
        pthread_mutex_lock(&mu);
        while (generation == wakeups) REQUIRE(!md_cond_timedwait_until(&cv, &mu, deadline));
        pthread_mutex_unlock(&mu);
    }
    REQUIRE(!strcmp(out[0].key, md_nostr_get_npub(host)) && !strcmp(out[0].fips_node, node));
    puts("OBSERVED"); fflush(stdout);
    REQUIRE(getchar() == 'x');
    md_store_controller_presence_visible(store, false);
    REQUIRE(md_store_controller_presence_snapshot(store, out) == 0);
    md_store_controller_close(store);
    md_relay_plan_clear(&relays);
    md_nostr_stop(host); md_nostr_destroy(host);
    md_account_binding_release(client_owner); md_account_binding_release(host_owner);
    md_accounts_destroy(ca); md_accounts_destroy(ha);
    md_signer_destroy(client_key); md_signer_destroy(host_key);
    free(pk); free(peer);
    pthread_cond_destroy(&cv);
    return 0;
}
#endif

int main(int argc, char **argv) {
#ifndef _WIN32
    if (argc == 4) return live(argv[1], argv[2], argv[3]);
#else
    (void)argc; (void)argv;
#endif
    char *sender = nostr_key_get_public(SENDER), *peer = nostr_key_get_public(RECIPIENT), *node = NULL;
    unsigned char key[32];
    char *node_hex = nostr_key_get_public(FIPS_NODE);
    MD_CHECK(sender && peer && node_hex && nostr_hex2bin(key, node_hex, sizeof(key)) &&
             !nostr_nip19_encode_npub(key, &node));
    free(node_hex);
    if (!node) return md_test_report();
    const int64_t now = time(NULL);
    MdPresenceMessage reply = {.reply = true};
    MdPresenceMessage decoded = {0};
    strcpy(reply.nonce, "0123456789abcdef0123456789abcdef");
    char *old = md_presence_encode(&reply);
    MD_CHECK(md_presence_decode(old, now, now, &decoded) && decoded.reply && !decoded.fips_node[0]);
    free(old);
    strcpy(reply.fips_node, node);
    char *wire = md_presence_encode(&reply);
    MD_CHECK(md_presence_decode(wire, now, now, &decoded) && !strcmp(decoded.fips_node, node));
    json_t *j = json_loads(wire, 0, NULL);
    MD_CHECK(json_object_size(j) == 5);
    json_object_del(j, "fips_node");
    json_object_set_new(j, "unknown", json_string(node)); rejects(j, now);
    json_object_del(j, "unknown");
    json_object_set_new(j, "fips_node", json_true()); rejects(j, now);
    json_object_set_new(j, "fips_node", json_string(sender)); rejects(j, now);
    char corrupted[64]; strcpy(corrupted, node);
    corrupted[62] = corrupted[62] == 'q' ? 'p' : 'q';
    json_object_set_new(j, "fips_node", json_string(corrupted)); rejects(j, now);
    json_object_set_new(j, "fips_node", json_string(node));
    json_object_set_new(j, "unknown", json_true()); rejects(j, now);
    json_object_del(j, "unknown");
    json_object_del(j, "available_to_request");
    json_object_set_new(j, "type", json_string("presence_query")); rejects(j, now);
    json_decref(j);
    reply.reply = false;
    MD_CHECK(!md_presence_encode(&reply));

    /* Both frontends use this same in-memory projection. A LAN-only hint or
     * a reply naming another node cannot mark a saved host. */
    MdFipsLanSnapshot lan = {.count = 1};
    strcpy(lan.nodes[0].npub, node);
    lan.nodes[0].count = 1;
    const uint64_t expires = MD_PRESENCE_REPLY_TTL * UINT64_C(1000000000);
    MdPresenceObservation observation = {.issued = now, .expires_ns = expires};
    MD_CHECK(!md_presence_seen_on_lan(NULL, 0, &lan));
    MD_CHECK(!md_presence_seen_on_lan(&observation, 0, &lan));
    strcpy(observation.fips_node, corrupted);
    MD_CHECK(!md_presence_seen_on_lan(&observation, 0, &lan));
    strcpy(observation.fips_node, decoded.fips_node);
    MD_CHECK(md_presence_seen_on_lan(&observation, expires - 1, &lan));
    MD_CHECK(!md_presence_seen_on_lan(&observation, expires, &lan));
    lan.count = 0;
    MD_CHECK(!md_presence_seen_on_lan(&observation, 0, &lan));

    /* Inspect the v1 reply on the wire, after the outer unwrap, and after
     * opening the account-signed seal. The key occurs only in the rumor. */
    NostrEvent *rumor = nostr_nip17_create_rumor(sender, peer, wire, 0);
    NostrEvent *seal = rumor ? nostr_nip17_create_seal(rumor, SENDER, peer) : NULL;
    NostrEvent *wrap = seal ? md_presence_wrap(seal, peer) : NULL;
    char *outer = wrap ? nostr_event_serialize_compact(wrap) : NULL;
    MD_CHECK(outer && wrap->kind == MD_PRIVATE_PRESENCE_KIND && !strstr(outer, node) && !strstr(outer, "fips_node"));
    MdSigner *recipient = md_signer_create_direct(RECIPIENT);
    NostrEvent *opened_seal = nostr_event_new(), *opened_rumor = nostr_event_new();
    char *plain = NULL;
    if (wrap && recipient && !md_signer_nip44_decrypt(recipient, wrap->pubkey, wrap->content, &plain)) {
        MD_CHECK(!strstr(plain, node) && !strstr(plain, "fips_node"));
        MD_CHECK(!nostr_event_deserialize(opened_seal, plain));
        free(plain); plain = NULL;
        MD_CHECK(!md_signer_nip44_decrypt(recipient, opened_seal->pubkey, opened_seal->content, &plain));
        MD_CHECK(plain && !nostr_event_deserialize(opened_rumor, plain));
        MD_CHECK(nostr_nip17_validate_seal(opened_seal, opened_rumor));
        MD_CHECK(md_presence_decode(opened_rumor->content, opened_rumor->created_at, time(NULL), &decoded) &&
                 decoded.reply && !strcmp(decoded.fips_node, node));
    } else MD_CHECK(false);
    md_signer_destroy(recipient);
    nostr_event_free(wrap); nostr_event_free(seal); nostr_event_free(rumor);
    nostr_event_free(opened_seal); nostr_event_free(opened_rumor);
    free(plain); free(outer); free(wire); free(node); free(peer); free(sender);
    return md_test_report();
}
