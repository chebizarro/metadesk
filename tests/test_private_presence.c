#include "host_presence.h"
#include <json.h>
#include <nostr-filter.h>
#include <nostr-kinds.h>
#include <nostr-utils.h>
#include "managed_store_controller.h"
#include "management_ipc.h"
#include "md_time.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef MD_TEST_INBOX_LOOPBACK
bool md_test_inbox_loopback;
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define SENDER "0000000000000000000000000000000000000000000000000000000000000001"
#define RECIPIENT "0000000000000000000000000000000000000000000000000000000000000002"

#define DENIED "0000000000000000000000000000000000000000000000000000000000000003"
#define STRANGER "0000000000000000000000000000000000000000000000000000000000000004"
#define REMOTE "0000000000000000000000000000000000000000000000000000000000000005"
#define FIXTURE_WRAP "0000000000000000000000000000000000000000000000000000000000000011"

/* Use a known ephemeral key solely in the fixture so the wrap can be signed
 * at the far end of the timestamp range, without making randomness a test gate. */
static void publish_query(NostrRelay *relay, const char *secret, const char *peer, bool far) {
    MdPresenceMessage message = {0};
    CHECK(md_presence_nonce(message.nonce));
    char *json = md_presence_encode(&message), *pk = nostr_key_get_public(secret);
    NostrEvent *rumor = nostr_nip17_create_rumor(pk, peer, json, 0);
    NostrEvent *seal = nostr_nip17_create_seal(rumor, secret, peer);
    NostrEvent *wrap;
    if (far) {
        char *plain = nostr_event_serialize_compact(seal), *cipher = NULL;
        unsigned char sk[32], dest[32];
        CHECK(nostr_hex2bin(sk, FIXTURE_WRAP, sizeof(sk)) && nostr_hex2bin(dest, peer, sizeof(dest)));
        CHECK(!nostr_nip44_encrypt_v2(sk, dest, (const uint8_t *)plain, strlen(plain), &cipher));
        wrap = nostr_event_new();
        CHECK(wrap);
        nostr_event_set_tags(wrap, nostr_tags_new(1, nostr_tag_new("p", peer, NULL)));
        nostr_event_set_kind(wrap, MD_PRIVATE_PRESENCE_KIND);
        nostr_event_set_created_at(wrap, time(NULL) - 2 * 86400);
        nostr_event_set_content(wrap, cipher);
        CHECK(!nostr_event_sign(wrap, FIXTURE_WRAP));
        free(plain); free(cipher);
    } else wrap = md_presence_wrap(seal, peer);
    CHECK(wrap && nostr_relay_publish_and_wait_with_context(relay, wrap, 3000, NULL, NULL));
    nostr_event_free(wrap); nostr_event_free(seal); nostr_event_free(rumor);
    free(pk); free(json);
}

static void delivery(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *data) {
    (void)sub;
    CHECK(nostr_simple_pool_get_callback_live_since(data) > 0);
    MdSigner *recipient = md_signer_create_direct(RECIPIENT);
    char *plain = NULL;
    CHECK(!md_signer_nip44_decrypt(recipient, in->event->pubkey, in->event->content, &plain));
    NostrEvent *seal = nostr_event_new(), *rumor = nostr_event_new();
    CHECK(!nostr_event_deserialize(seal, plain));
    free(plain); plain = NULL;
    CHECK(!md_signer_nip44_decrypt(recipient, seal->pubkey, seal->content, &plain));
    CHECK(!nostr_event_deserialize(rumor, plain));
    MdPresenceMessage message;
    CHECK(nostr_nip17_validate_seal(seal, rumor));
    CHECK(md_presence_decode(rumor->content, rumor->created_at, time(NULL), &message) && !message.reply);
    puts("DELIVERED"); fflush(stdout);
    free(plain);
    nostr_event_free(seal); nostr_event_free(rumor); nostr_event_free(in->event);
    md_signer_destroy(recipient);
}

static void acl(const MdNostrAclView *view, void *data) { (void)view; (void)data; }
static uint32_t caps(const char *peer, void *data) { (void)peer; (void)data; return MD_CAP_VIDEO; }
static void dm(const char *peer, const char *json, const MdNostrDmInfo *info, void *data) {
    (void)peer; (void)json; (void)info; (void)data;
}

typedef struct { pthread_mutex_t mu; pthread_cond_t cv; unsigned generation; } Signal;
static void changed(void *data) {
    Signal *signal = data;
    pthread_mutex_lock(&signal->mu);
    ++signal->generation;
    pthread_cond_broadcast(&signal->cv);
    pthread_mutex_unlock(&signal->mu);
}

/* Hold only the first targeted operation, not address-book encryption. */
static Signal signer_probe = {.mu=PTHREAD_MUTEX_INITIALIZER};
static bool release_encrypt;
static unsigned seals_signed;
static const MdSignerOps *direct_ops;
static int probing_sign(MdSigner *signer, const char *event, char **out) {
    NostrEvent *parsed = nostr_event_new();
    CHECK(parsed && !nostr_event_deserialize(parsed, event));
    if (parsed->kind == NOSTR_KIND_SEAL) ++seals_signed;
    nostr_event_free(parsed);
    return direct_ops->sign_event(signer, event, out);
}
static int probing_encrypt(MdSigner *signer, const char *peer, const char *plain, char **out) {
    if (strstr(plain, "presence_query")) {
        pthread_mutex_lock(&signer_probe.mu);
        if (++signer_probe.generation == 1) {
            pthread_cond_broadcast(&signer_probe.cv);
            uint64_t deadline = md_monotonic_ns() + UINT64_C(8000000000);
            while (!release_encrypt) CHECK(!md_cond_timedwait_until(&signer_probe.cv, &signer_probe.mu, deadline));
        }
        pthread_mutex_unlock(&signer_probe.mu);
    }
    return direct_ops->nip44_encrypt(signer, peer, plain, out);
}

static MdAccountBinding *bind_fixture(const char *directory, MdAccountRole role, MdSigner *signer, MdAccounts **accounts) {
    char *pk = NULL;
    CHECK(!md_signer_get_pubkey(signer, &pk));
    MdSignerType type = md_signer_get_type(signer);
    CHECK(!md_accounts_open(directory, NULL, accounts));
    CHECK(!md_accounts_add(*accounts, type, pk, "private fixture"));
    CHECK(!md_accounts_bind_role(*accounts, role, type, pk, signer));
    free(pk);
    MdAccountBinding *binding = md_accounts_acquire_role(*accounts, role);
    CHECK(binding);
    return binding;
}

static void stage_hosts(MdStoreController *controller, const char *peer, const char *other) {
    char book[160];
    if (other) snprintf(book, sizeof(book), "[[\"p\",\"%s\"],[\"p\",\"%s\"]]", peer, other);
    else snprintf(book, sizeof(book), "[[\"p\",\"%s\"]]", peer);
    CHECK(md_store_controller_wait(controller, MD_STORE_HOSTS, md_monotonic_ns() + UINT64_C(8000000000)) == MD_SYNC_READY);
    CHECK(md_store_controller_edit(controller, MD_STORE_HOSTS, MD_EDIT_STAGE, "", book) == MD_STORE_PENDING);
    CHECK(md_store_controller_flush(controller, MD_STORE_HOSTS) == MD_STORE_OK);
}

static void advertise(const char *relay_url, const char *inbox_url) {
    NostrEvent *ev = nostr_event_new();
    CHECK(ev && !strncmp(inbox_url, "ws://127.0.0.1:", 15));
    nostr_event_set_kind(ev, 10050);
    nostr_event_set_created_at(ev, time(NULL));
    nostr_event_set_content(ev, "");
    nostr_event_set_tags(ev, nostr_tags_new(1, nostr_tag_new("relay", inbox_url, NULL)));
    CHECK(!nostr_event_sign(ev, RECIPIENT));
    NostrRelay *relay = nostr_relay_new(NULL, relay_url, NULL);
    CHECK(relay && nostr_relay_connect(relay, NULL) &&
        nostr_relay_wait_established_with_context(relay, 3000, NULL, NULL));
    CHECK(nostr_relay_publish_and_wait_with_context(relay, ev, 3000, NULL, NULL));
    nostr_relay_free(relay);
    nostr_event_free(ev);
}

static void wait_presence(MdStoreController *controller, Signal *signal, const char *peer) {
    uint64_t deadline = md_monotonic_ns() + UINT64_C(15000000000);
    MdPresenceObservation status[MD_PRESENCE_REFRESH_LIMIT];
    for (;;) {
        pthread_mutex_lock(&signal->mu);
        unsigned generation = signal->generation;
        pthread_mutex_unlock(&signal->mu);
        if (md_store_controller_presence_snapshot(controller, status) == 1) break;
        pthread_mutex_lock(&signal->mu);
        while (generation == signal->generation)
            CHECK(!md_cond_timedwait_until(&signal->cv, &signal->mu, deadline));
        pthread_mutex_unlock(&signal->mu);
    }
    CHECK(!strcmp(status[0].key, peer));
    CHECK(time(NULL) - status[0].issued >= 0 && time(NULL) - status[0].issued < MD_PRESENCE_REPLY_TTL);
}

static int end_to_end(const char *url, const char *host_dir, const char *client_dir, const char *host_socket,
    const char *external_dir, const char *inbox_url) {
    CHECK(!strncmp(url, "ws://127.0.0.1:", 15));
#ifdef MD_TEST_INBOX_LOOPBACK
    md_test_inbox_loopback = inbox_url != NULL;
#endif
    MdSigner *host_key = md_signer_create_direct(RECIPIENT), *client_key = md_signer_create_direct(SENDER);
    MdSigner *external = md_signer_create_direct(REMOTE);
    /* No real signer process or network credential: exercise the same
     * backend classification with a fixture key bound as a remote signer. */
    external->type = MD_SIGNER_NIP46;
    direct_ops = external->ops;
    MdSignerOps probe_ops = *direct_ops;
    probe_ops.nip44_encrypt = probing_encrypt;
    probe_ops.sign_event = probing_sign;
    external->ops = &probe_ops;
    CHECK(!md_cond_init_monotonic(&signer_probe.cv));
    MdAccounts *ha = NULL, *ca = NULL, *ea = NULL;
    MdAccountBinding *owner = bind_fixture(host_dir, MD_ACCOUNT_HOST, host_key, &ha);
    MdAccountBinding *client = bind_fixture(client_dir, MD_ACCOUNT_CLIENT, client_key, &ca);
    MdAccountBinding *remote = bind_fixture(external_dir, MD_ACCOUNT_CLIENT, external, &ea);
    MdNostrConfig config = {.owner=owner, .relay_urls=&url, .relay_count=1, .live_only_dms=true};
    MdNostrCallbacks callbacks = {.on_dm=dm, .on_acl_winner=acl, .presence_host_caps=caps};
    MdNostr *host = md_nostr_create(&config, &callbacks);
    CHECK(host && !md_nostr_wait_history(host, 8000));
    char *denied = nostr_key_get_public(DENIED), *allowed = nostr_key_get_public(SENDER);
    char peer[65];
    memcpy(peer, md_nostr_get_npub(host), sizeof(peer));
    char *remote_key = nostr_key_get_public(REMOTE);
    CHECK(!md_nostr_allowlist_add(host, allowed, "video"));
    CHECK(!md_nostr_allowlist_add(host, remote_key, "video"));
    CHECK(!md_nostr_allowlist_add(host, denied, "video"));
    CHECK(md_nostr_local_revoke(host, denied, NULL, NULL, NULL) == MD_LOCAL_DENY_OK);
    MdHostAccess access;
    CHECK(!md_host_access_init(&access));
    MdManagementIpc *ipc = md_management_start_host(&access, host, peer, host_socket,
        MD_CAP_VIDEO, NULL, NULL, false, owner, true);
    CHECK(ipc);

    Signal signal = {.mu=PTHREAD_MUTEX_INITIALIZER};
    CHECK(!md_cond_init_monotonic(&signal.cv));
    MdStoreController *store = md_store_controller_open(client, client_dir, changed, &signal);
    MdStoreController *ineligible = md_store_controller_open(remote, external_dir, NULL, &signal);
    md_store_controller_on_presence_changed(ineligible, changed);
    CHECK(store && ineligible && md_store_controller_presence_eligible(store) &&
        !md_store_controller_presence_eligible(ineligible));
    MdRelayPlan bootstrap = {0};
    CHECK(md_relay_plan_add(&bootstrap, url, MD_RELAY_CONFIGURED));
    CHECK(md_store_controller_start(store, &bootstrap));
    CHECK(md_store_controller_start(ineligible, &bootstrap));
    stage_hosts(store, peer, NULL);
    stage_hosts(ineligible, peer, denied);
    CHECK(!md_store_controller_presence_check(ineligible, peer));
    if (inbox_url) advertise(url, inbox_url);
    md_store_controller_presence_visible(ineligible, true);
    md_store_controller_presence_refresh(ineligible);
    md_store_controller_presence_refresh(store);
    puts("HIDDEN"); fflush(stdout);
    CHECK(getchar() == 'g');

    /* The relay's wire-order EOSE is observed by the fixture before 'g'.
     * These two requests precede the authorized query on the host REQ. */
    NostrRelay *relay = nostr_relay_new(NULL, url, NULL);
    CHECK(relay && nostr_relay_connect(relay, NULL) &&
        nostr_relay_wait_established_with_context(relay, 3000, NULL, NULL));
    publish_query(relay, STRANGER, peer, false);
    publish_query(relay, DENIED, peer, false);
    nostr_relay_free(relay);

    md_store_controller_presence_visible(store, true);
    wait_presence(store, &signal, peer);
    MdPresenceObservation status[MD_PRESENCE_REFRESH_LIMIT];
    CHECK(!md_store_controller_presence_snapshot(ineligible, status));
    md_store_controller_presence_visible(store, false);
    md_store_controller_presence_refresh(store);
    CHECK(!md_store_controller_presence_snapshot(store, status));
    puts("OBSERVED"); fflush(stdout);
    CHECK(getchar() == 'r');
    /* Isolate the manual case from the preceding host-wide reply cooldown. */
    md_nostr_stop(host); md_management_stop(ipc); md_nostr_destroy(host);
    host = md_nostr_create(&config, &callbacks);
    CHECK(host && !md_nostr_wait_history(host, 8000));
    puts("RESTARTED"); fflush(stdout);
    CHECK(getchar() == 'm');
    pthread_mutex_lock(&signer_probe.mu);
    CHECK(!signer_probe.generation);
    pthread_mutex_unlock(&signer_probe.mu);
    CHECK(md_store_controller_presence_check(ineligible, peer));
    /* The relay holds the manual REQ's EOSE until this assertion runs. */
    CHECK(!md_store_controller_presence_check(ineligible, peer));
    puts("REQUESTED"); fflush(stdout);
    pthread_mutex_lock(&signer_probe.mu);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(8000000000);
    while (!signer_probe.generation)
        CHECK(!md_cond_timedwait_until(&signer_probe.cv, &signer_probe.mu, deadline));
    md_store_controller_presence_visible(ineligible, false);
    CHECK(!md_store_controller_presence_snapshot(ineligible, status));
    release_encrypt = true;
    pthread_cond_broadcast(&signer_probe.cv);
    pthread_mutex_unlock(&signer_probe.mu);
    puts("CANCELLED"); fflush(stdout);
    CHECK(getchar() == 'a');
    md_store_controller_presence_visible(ineligible, true);
    CHECK(md_store_controller_presence_check(ineligible, peer));
    wait_presence(ineligible, &signal, peer);
    md_store_controller_presence_visible(ineligible, false);
    CHECK(!md_store_controller_presence_snapshot(ineligible, status));
    CHECK(!md_store_controller_presence_check(ineligible, peer));
    puts("MANUAL OBSERVED"); fflush(stdout);
    CHECK(getchar() == 'x');
    md_store_controller_close(ineligible);
    md_store_controller_close(store);
    CHECK(signer_probe.generation == 2 && seals_signed == 1);
    md_nostr_destroy(host);
    md_host_access_destroy(&access);
    md_relay_plan_clear(&bootstrap);
    md_account_binding_release(owner); md_account_binding_release(client); md_account_binding_release(remote);
    md_accounts_destroy(ha); md_accounts_destroy(ca); md_accounts_destroy(ea);
    md_signer_destroy(host_key); md_signer_destroy(client_key); md_signer_destroy(external);
    pthread_cond_destroy(&signal.cv); pthread_mutex_destroy(&signal.mu);
    pthread_cond_destroy(&signer_probe.cv); pthread_mutex_destroy(&signer_probe.mu);
    free(allowed); free(denied); free(remote_key);
    return 0;
}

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
    NostrPoolSubscription *sub = nostr_simple_pool_subscription_open_full(pool, &url, 1, filters,
        false, true, delivery, boundary, pool);
    nostr_filters_free(filters);
    CHECK(sub);
    nostr_simple_pool_start(pool);
    int command;
    while ((command = getchar()) != '\n') {
        CHECK(command == 'd' || command == 'f');
        NostrRelay *sender = nostr_relay_new(NULL, url, NULL);
        CHECK(sender && nostr_relay_connect(sender, NULL) &&
            nostr_relay_wait_established_with_context(sender, 3000, NULL, NULL));
        publish_query(sender, SENDER, pk, command == 'f');
        nostr_relay_free(sender);
    }
    nostr_pool_subscription_free(sub);
    nostr_simple_pool_stop(pool);
    nostr_simple_pool_free(pool);
    free(pk);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--refire")) return refire(argv[2]);
    if ((argc == 7 || argc == 8) && !strcmp(argv[1], "--end-to-end"))
        return end_to_end(argv[2], argv[3], argv[4], argv[5], argv[6], argc == 8 ? argv[7] : NULL);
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
