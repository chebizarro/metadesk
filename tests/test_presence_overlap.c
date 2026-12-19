/* White-box access to inspect the queue while the real worker is held in
 * the signer. All ingress still goes through the real relay subscription. */
#include "../src/core/nostr.c"
#include "management_ipc.h"
#include <nostr/nip19/nip19.h>
#include <nostr-utils.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define CLIENT "0000000000000000000000000000000000000000000000000000000000000001"
#define HOST "0000000000000000000000000000000000000000000000000000000000000002"
#define WRONG_NONCE "00000000000000000000000000000001"
#define DROPPED_NONCE "00000000000000000000000000000002"
#define QUERY_NONCE "00000000000000000000000000000003"

static pthread_mutex_t probe_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t probe_cv;
static unsigned arrivals, decrypts, release_stage, query_decrypt, ready;
static const MdSignerOps *direct;
static const char *client_pubkey, *host_pubkey;

static bool accepting(void *data) {
    (void)data;
    pthread_mutex_lock(&probe_mu);
    ++arrivals;
    pthread_cond_broadcast(&probe_cv);
    pthread_mutex_unlock(&probe_mu);
    return true;
}

static void presence_boundary_notice(bool eose, void *data) {
    (void)data;
    if (!eose) return;
    pthread_mutex_lock(&probe_mu);
    ready = 1;
    pthread_cond_broadcast(&probe_cv);
    pthread_mutex_unlock(&probe_mu);
}

static int record_decrypt(MdSigner *signer, const char *peer, const char *text, char **out) {
    if (!strcmp(peer, host_pubkey)) return direct->nip44_decrypt(signer, peer, text, out);
    pthread_mutex_lock(&probe_mu);
    unsigned call = ++decrypts;
    unsigned stage = call == 1 ? 1 : call == query_decrypt ? 2 : 0;
    pthread_cond_broadcast(&probe_cv);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(8000000000);
    while (release_stage < stage)
        CHECK(!md_cond_timedwait_until(&probe_cv, &probe_mu, deadline));
    pthread_mutex_unlock(&probe_mu);
    return direct->nip44_decrypt(signer, peer, text, out);
}

static int check_reply(MdSigner *signer, const char *peer, const char *text, char **out) {
    if (strcmp(peer, client_pubkey)) return direct->nip44_encrypt(signer, peer, text, out);
    NostrEvent *rumor = nostr_event_new();
    MdPresenceMessage reply;
    CHECK(rumor && !nostr_event_deserialize(rumor, text));
    CHECK(md_presence_decode(rumor->content, rumor->created_at, time(NULL), &reply));
    CHECK(reply.reply && !strcmp(reply.nonce, QUERY_NONCE));
    nostr_event_free(rumor);
    return direct->nip44_encrypt(signer, peer, text, out);
}

static void wait_for(unsigned *value, unsigned target) {
    pthread_mutex_lock(&probe_mu);
    uint64_t deadline = md_monotonic_ns() + UINT64_C(8000000000);
    while (*value < target)
        CHECK(!md_cond_timedwait_until(&probe_cv, &probe_mu, deadline));
    pthread_mutex_unlock(&probe_mu);
}

static void release_worker(void) {
    pthread_mutex_lock(&probe_mu);
    ++release_stage;
    pthread_cond_broadcast(&probe_cv);
    pthread_mutex_unlock(&probe_mu);
}

static void unexpected_dm(const char *peer, const char *json, const MdNostrDmInfo *info, void *data) {
    (void)peer; (void)json; (void)info; (void)data;
    CHECK(!"presence overlap reached the session DM callback");
}

static void acl_notice(const MdNostrAclView *view, void *data) { (void)view; (void)data; }
static uint32_t host_caps(const char *peer, void *data) { (void)peer; (void)data; return MD_CAP_VIDEO; }

static void send_payload(NostrRelay *relay, const char *sender, const char *recipient,
                         const char *payload, int64_t expiration) {
    NostrEvent *rumor = nostr_nip17_create_rumor(sender, recipient, payload, time(NULL));
    CHECK(rumor && rumor->kind == 14 && (!rumor->sig || !rumor->sig[0]));
    NostrEvent *seal = nostr_nip17_create_seal(rumor, CLIENT, recipient);
    CHECK(seal && seal->kind == 13 && nostr_nip17_validate_seal(seal, rumor));
    NostrEvent *wrap;
    if (expiration) {
        /* Use the FIPS envelope tags and a fresh one-time key. */
        char *key = nostr_key_generate_private(), *plain = nostr_event_serialize_compact(seal), *cipher = NULL;
        uint8_t sk[32], pk[32];
        char expiry[32];
        snprintf(expiry, sizeof(expiry), "%lld", (long long)expiration);
        CHECK(key && plain && nostr_hex2bin(sk, key, sizeof(sk)) && nostr_hex2bin(pk, recipient, sizeof(pk)));
        CHECK(!nostr_nip44_encrypt_v2(sk, pk, (const uint8_t *)plain, strlen(plain), &cipher));
        wrap = nostr_event_new();
        CHECK(wrap);
        nostr_event_set_kind(wrap, 21059);
        nostr_event_set_created_at(wrap, time(NULL));
        nostr_event_set_tags(wrap, nostr_tags_new(2, nostr_tag_new("p", recipient, NULL),
                                                     nostr_tag_new("expiration", expiry, NULL)));
        nostr_event_set_content(wrap, cipher);
        CHECK(!nostr_event_sign(wrap, key));
        free(cipher); free(plain); free(key);
    } else {
        wrap = md_presence_wrap(seal, recipient);
    }
    char id[65];
    CHECK(wrap && wrap->kind == 21059);
    CHECK(nostr_event_validate(wrap, id) == NOSTR_EVENT_VALIDATION_OK);
    CHECK(nostr_relay_publish_and_wait_with_context(relay, wrap, 3000, NULL, NULL));
    nostr_event_free(wrap); nostr_event_free(seal); nostr_event_free(rumor);
}

static void send_offer(NostrRelay *relay, const char *sender, const char *recipient, unsigned index, bool expiry) {
    char *from = NULL, *to = NULL, payload[1024];
    uint8_t from_key[32], to_key[32];
    CHECK(nostr_hex2bin(from_key, sender, sizeof(from_key)) && nostr_hex2bin(to_key, recipient, sizeof(to_key)));
    CHECK(!nostr_nip19_encode_npub(from_key, &from) && !nostr_nip19_encode_npub(to_key, &to));
    long long now = time(NULL);
    int len = snprintf(payload, sizeof(payload),
        "{\"type\":\"offer\",\"sessionId\":\"%032x\",\"issuedAt\":%lld,\"expiresAt\":%lld,"
        "\"nonce\":\"%032x\",\"senderNpub\":\"%s\",\"recipientNpub\":\"%s\","
        "\"reflexiveAddress\":null,\"localAddresses\":[{\"protocol\":\"udp\",\"ip\":\"192.0.2.1\",\"port\":12345}],"
        "\"stunServer\":null}", index, now * 1000, (now + 30) * 1000, index, from, to);
    CHECK(len > 0 && (size_t)len < sizeof(payload));
    send_payload(relay, sender, recipient, payload, expiry ? now + 30 : 0);
    free(from); free(to);
}

static void send_query(NostrRelay *relay, const char *sender, const char *recipient, const char *nonce) {
    MdPresenceMessage message = {0};
    memcpy(message.nonce, nonce, sizeof(message.nonce));
    char *wire = md_presence_encode(&message);
    CHECK(wire);
    send_payload(relay, sender, recipient, wire, 0);
    free(wire);
}

static void check_queue(MdNostr *host, size_t count) {
    pthread_mutex_lock(&host->work_mu);
    CHECK(host->presence_count == count);
    pthread_mutex_unlock(&host->work_mu);
}

int main(int argc, char **argv) {
    CHECK(argc == 5 && !strncmp(argv[1], "ws://127.0.0.1:", 15));
    bool full = !strcmp(argv[4], "full");
    CHECK(full || !strcmp(argv[4], "quiet"));
    query_decrypt = full ? 35 : 5;
    CHECK(!md_cond_init_monotonic(&probe_cv));
    MdSigner *signer = md_signer_create_direct(HOST);
    CHECK(signer);
    direct = signer->ops;
    MdSignerOps ops = *direct;
    ops.nip44_decrypt = record_decrypt;
    ops.nip44_encrypt = check_reply;
    signer->ops = &ops;
    char *host_key = nostr_key_get_public(HOST), *client = nostr_key_get_public(CLIENT);
    CHECK(host_key && client);
    host_pubkey = host_key;
    client_pubkey = client;
    MdAccounts *accounts = NULL;
    CHECK(!md_accounts_open(argv[2], NULL, &accounts));
    CHECK(!md_accounts_add(accounts, MD_SIGNER_DIRECT_KEY, host_key, "overlap fixture"));
    CHECK(!md_accounts_bind_role(accounts, MD_ACCOUNT_HOST, MD_SIGNER_DIRECT_KEY, host_key, signer));
    MdAccountBinding *owner = md_accounts_acquire_role(accounts, MD_ACCOUNT_HOST);
    const char *url = argv[1];
    MdNostrConfig config = {.owner=owner, .relay_urls=&url, .relay_count=1, .live_only_dms=true};
    MdNostrCallbacks callbacks = {.on_dm=unexpected_dm, .on_acl_winner=acl_notice,
        .presence_host_caps=host_caps, .presence_accepting=accepting,
        .presence_boundary=presence_boundary_notice};
    MdNostr *host = md_nostr_create(&config, &callbacks);
    CHECK(host && !md_nostr_wait_history(host, 8000));
    CHECK(!md_nostr_allowlist_add(host, client, "video"));
    pthread_mutex_lock(&host->allowlist_mu);
    CHECK(projected_grant(host, client) & MD_CAP_VIDEO);
    pthread_mutex_unlock(&host->allowlist_mu);
    MdHostAccess access;
    CHECK(!md_host_access_init(&access));
    MdManagementIpc *ipc = md_management_start_host(&access, host, host_key, argv[3],
        MD_CAP_VIDEO, NULL, NULL, false, owner, true);
    CHECK(ipc);
    puts("HOST READY"); fflush(stdout);
    CHECK(getchar() == 'g');
    wait_for(&ready, 1);

    NostrRelay *relay = nostr_relay_new(NULL, url, NULL);
    CHECK(relay && nostr_relay_connect(relay, NULL) &&
        nostr_relay_wait_established_with_context(relay, 3000, NULL, NULL));
    /* Park the worker on a p-only offer, before the first signer operation
     * returns. While parked, only relay callbacks advance arrivals. */
    send_offer(relay, client, host_key, 1, false);
    wait_for(&decrypts, 1);
    send_offer(relay, client, host_key, 2, true);
    send_offer(relay, client, host_key, 3, true); /* wire-order marker */
    wait_for(&arrivals, 4);
    check_queue(host, 0);
    CHECK(decrypts == 1);
    puts("EXACT: 0 decrypts, 0 queued"); fflush(stdout);

    if (full) {
        for (unsigned i = 0; i < 16; ++i) send_offer(relay, client, host_key, 10 + i, false);
        send_query(relay, client, host_key, DROPPED_NONCE);
        send_offer(relay, client, host_key, 30, true); /* query enqueue decision is complete */
        wait_for(&arrivals, 22);
        check_queue(host, 16);
    } else {
        send_payload(relay, client, host_key,
            "{\"type\":\"offer\",\"v\":1,\"nonce\":\"" WRONG_NONCE "\"}", 0);
        send_query(relay, client, host_key, QUERY_NONCE);
        send_offer(relay, client, host_key, 30, true);
        wait_for(&arrivals, 7);
        check_queue(host, 2);
    }
    release_worker();
    if (full) {
        wait_for(&decrypts, 34); /* 17 offers have each reached both decrypt calls. */
        check_queue(host, 0);
        send_query(relay, client, host_key, QUERY_NONCE);
    }
    wait_for(&decrypts, query_decrypt);
    /* The genuine query's first decrypt is held; all preceding work has
     * finished, and no stray should have consumed a reply cooldown. */
    CHECK(!host->presence_next);
    puts(full ? "FULL: 34 offer decrypts, query dropped" : "QUIET: 2 offer decrypts, 2 wrong-type decrypts");
    fflush(stdout);
    CHECK(getchar() == 'q');
    release_worker();
    CHECK(getchar() == 'x');
    nostr_relay_free(relay);
    md_nostr_stop(host); md_management_stop(ipc); md_nostr_destroy(host);
    CHECK(decrypts == query_decrypt + 1);
    md_host_access_destroy(&access);
    md_account_binding_release(owner);
    md_accounts_destroy(accounts);
    md_signer_destroy(signer);
    free(host_key); free(client);
    pthread_cond_destroy(&probe_cv); pthread_mutex_destroy(&probe_mu);
    return 0;
}
