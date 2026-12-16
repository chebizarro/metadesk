/* Pairing with remote signers: nostrc's own signer side on a private relay.
 * Throwaway keys and an in-memory credential store only. */
#include "nip46_pair.h"
#include "md_test.h"
#include <nostr-keys.h>
#include <nostr-utils.h>
#include <nostr/nip46/nip46_bunker.h>
#include <nostr/nip46/nip46_uri.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static const char USER_SK[] = "0000000000000000000000000000000000000000000000000000000000000001";
static const char TRANSPORT_SK[] = "0000000000000000000000000000000000000000000000000000000000000003";
static const char SECRET[] = "one time secret & more";

/* The signer: signs with the user's key, talks with its own. */
typedef struct {
    NostrNip46Session *session;
    MdSigner *user;
    pthread_mutex_t mu;
    pthread_cond_t changed;
    bool silent;          /* nobody looks at the prompt */
    char client[65];      /* who paired */
    char permissions[256];
    unsigned asked;       /* requests left unanswered */
} Remote;

static void on_request(NostrNip46BunkerRequest *request, void *data) {
    Remote *r = data;
    const NostrNip46Request *rpc = nostr_nip46_bunker_request_rpc(request);
    const char *client = nostr_nip46_bunker_request_client(request);
    pthread_mutex_lock(&r->mu);
    if (r->silent) {
        r->asked++;
        pthread_cond_broadcast(&r->changed);
        pthread_mutex_unlock(&r->mu);
        return;
    }
    char *out = NULL, *json = NULL;
    if (!strcmp(rpc->method, "connect")) {
        if (!r->client[0] && rpc->n_params >= 2 && !strcmp(rpc->params[1], SECRET)) {
            snprintf(r->client, sizeof(r->client), "%s", client);
            if (rpc->n_params >= 3) snprintf(r->permissions, sizeof(r->permissions), "%s", rpc->params[2]);
            json = strdup("\"ack\"");
        }
    } else if (!strcmp(r->client, client)) {
        int rc = -1;
        if (!strcmp(rpc->method, "get_public_key")) rc = md_signer_get_pubkey(r->user, &out);
        else if (!strcmp(rpc->method, "nip44_encrypt") && rpc->n_params == 2)
            rc = md_signer_nip44_encrypt(r->user, rpc->params[0], rpc->params[1], &out);
        else if (!strcmp(rpc->method, "nip44_decrypt") && rpc->n_params == 2)
            rc = md_signer_nip44_decrypt(r->user, rpc->params[0], rpc->params[1], &out);
        if (!rc && out && (json = malloc(strlen(out) + 3))) sprintf(json, "\"%s\"", out);
    }
    pthread_mutex_unlock(&r->mu);
    nostr_nip46_bunker_request_complete(request, json, json ? NULL : "unauthorized");
    free(out); free(json);
}

static bool remote_start(Remote *r, const char *relay) {
    memset(r, 0, sizeof(*r));
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->changed, NULL);
    r->user = md_signer_create_direct(USER_SK);
    r->session = nostr_nip46_bunker_new(NULL);
    unsigned char key[32];
    return r->user && r->session && nostr_hex2bin(key, TRANSPORT_SK, 32) &&
        !nostr_nip46_bunker_set_transport_key(r->session, key) &&
        !nostr_nip46_bunker_set_request_handler(r->session, on_request, r) &&
        !nostr_nip46_bunker_listen(r->session, &relay, 1);
}
static void remote_stop(Remote *r) {
    nostr_nip46_bunker_stop(r->session);
    nostr_nip46_session_free(r->session);
    md_signer_destroy(r->user);
}
static char *link_for(Remote *r, const char *relay, const char *secret) {
    char *key = nostr_key_get_public(TRANSPORT_SK), *link = NULL;
    nostr_nip46_bunker_issue_bunker_uri(r->session, key, &relay, 1, secret, &link);
    free(key);
    return link;
}

static void test_links(void) {
#define KEY "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
    static const struct { const char *text; bool ok; } cases[] = {
        {"bunker://" KEY "?relay=wss%3A%2F%2Frelay.example.test&secret=x", true},
        {"  \nbunker://" KEY "?relay=wss://relay.example.test\n", true},
        {"bunker://" KEY, false}, {"bunker://" KEY "?secret=x", false},
        {"bunker://abc?relay=wss://relay.example.test", false},
        {"nostrconnect://" KEY "?relay=wss://relay.example.test&secret=x", false},
        {KEY, false}, {"", false}, {NULL, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
        MD_CHECK_MSG(md_nip46_is_link(cases[i].text) == cases[i].ok, cases[i].text ? cases[i].text : "(null)");
}

/* Pairing again must not cost a working pairing when the accounts file can't be
 * written. The file's directory turns read-only once the credentials are in. */
static MdCredentialStore *inner;
static const char *locked_directory;
static int get_inner(void *p, const char *key, char **out) {
    (void)p;
    MdNip46Credentials *c = NULL;
    int rc = md_credential_store_get(inner, key, &c);
    if (!rc) rc = md_nip46_credentials_encode(c, out);
    md_nip46_credentials_free(c);
    return rc;
}
static int put_inner(void *p, const char *key, const char *payload) {
    (void)p; (void)key;
    MdNip46Credentials *c = NULL;
    int rc = md_nip46_credentials_parse(payload, &c);
    if (!rc) rc = md_credential_store_put(inner, c);
    md_nip46_credentials_free(c);
    chmod(locked_directory, 0500);
    return rc;
}
static int remove_inner(void *p, const char *key) { (void)p; return md_credential_store_remove(inner, key); }
static void check_rollback(const char *directory, MdCredentialStore *store, const MdNip46Credentials *c) {
    if (geteuid() == 0) return; /* root writes anywhere */
    static const MdCredentialStoreOps ops = {.get = get_inner, .put = put_inner, .remove = remove_inner};
    MD_CHECK(md_credential_store_put(store, c) == 0);
    inner = store; locked_directory = directory;
    MdCredentialStore *failing = md_credential_store_custom(&ops, NULL);
    MdNip46Credentials again = *c, *kept = NULL;
    memset(again.client_secret, '2', 64);
    int rc = md_accounts_save_pairing(directory, failing, NULL, &again, "New name");
    chmod(directory, 0700);
    MD_CHECK(rc != 0);
    MD_CHECK(md_credential_store_get(store, c->user_pubkey, &kept) == 0 && kept && !strcmp(kept->client_secret, c->client_secret));
    md_nip46_credentials_free(kept);
    md_credential_store_destroy(failing);
}
static void check_paired(const char *directory, const MdNip46Credentials *c, const char *relay,
                         const char *label, const char *expected_label) {
    char *user = nostr_key_get_public(USER_SK), *transport = nostr_key_get_public(TRANSPORT_SK);
    MD_CHECK(c != NULL);
    if (c) {
        MD_CHECK(!strcmp(c->user_pubkey, user) && !strcmp(c->remote_pubkey, transport));
        MD_CHECK(c->relay_count == 1 && !strcmp(c->relays[0], relay));
        MdCredentialStore *store = md_credential_store_memory();
        MD_CHECK(md_accounts_save_pairing(directory, store, NULL, c, label) == 0);
        MdAccounts *a = NULL;
        MD_CHECK(md_accounts_open(directory, store, &a) == 0);
        MD_CHECK(md_accounts_count(a) == 1);
        const MdAccount *item = md_accounts_at(a, 0);
        MD_CHECK(item && item->backend == MD_SIGNER_NIP46 && !strcmp(item->pubkey, user) &&
                 !strcmp(item->label, expected_label));
        md_accounts_destroy(a);
        /* What was saved is enough to come back later without pairing again. */
        MdSigner *signer = NULL;
        MD_CHECK(md_accounts_connect_signer(MD_SIGNER_NIP46, user, store, &signer) == 0);
        char *cipher = NULL, *plain = NULL;
        MD_CHECK(signer && !md_signer_nip44_encrypt(signer, transport, "restored", &cipher));
        MdSigner *peer = md_signer_create_direct(TRANSPORT_SK);
        MD_CHECK(cipher && !md_signer_nip44_decrypt(peer, user, cipher, &plain) && !strcmp(plain, "restored"));
        free(cipher); free(plain);
        md_signer_destroy(peer);
        md_signer_destroy(signer);
        md_credential_store_destroy(store);
    }
    free(user); free(transport);
}

static void test_link(const char *relay, const char *directory) {
    Remote r;
    MD_CHECK(remote_start(&r, relay));
    char *wrong = link_for(&r, relay, "not it"), *link = link_for(&r, relay, SECRET);
    MdNip46Credentials *c = NULL;
    MdNip46Pairing *p = md_nip46_pairing_new();
    MD_CHECK(md_nip46_pair_link(p, "npub1nope", &c) == MD_SIGNER_ERR_INVALID && !c);
    MD_CHECK(md_nip46_pair_link(p, wrong, &c) == MD_SIGNER_ERR_DENIED && !c);
    MD_CHECK(md_nip46_pair_link(p, link, &c) == 0);
    MD_CHECK(!strcmp(r.permissions, "get_public_key,nip44_encrypt,nip44_decrypt,sign_event:13,sign_event:22242"));
    check_paired(directory, c, relay, "Phone", "Phone");
    /* Pairing the same account again keeps its name. */
    check_paired(directory, c, relay, NULL, "Phone");
    /* Nothing is stored for an account that could not be recorded. */
    MdCredentialStore *store = md_credential_store_memory();
    MdAccounts *lock = NULL;
    MdNip46Credentials *kept = NULL;
    MD_CHECK(md_accounts_open(directory, NULL, &lock) == 0);
    MD_CHECK(c && md_accounts_save_pairing(directory, store, NULL, c, NULL) == MD_ACCOUNTS_BUSY);
    MD_CHECK(md_nip46_pair_ready(directory, store, "Phone") == MD_ACCOUNTS_BUSY);
    MD_CHECK(c && md_credential_store_get(store, c->user_pubkey, &kept) == MD_CREDENTIAL_NOT_FOUND);
    md_accounts_destroy(lock);
    /* What would stop saving shows before the signer is asked. */
    MD_CHECK(md_nip46_pair_ready(directory, store, "Phone") == 0 && md_nip46_pair_ready(directory, store, NULL) == 0);
    MD_CHECK(md_nip46_pair_ready(directory, NULL, "Phone") != 0);
    MD_CHECK(md_nip46_pair_ready(directory, store, link) == MD_ACCOUNTS_INVALID);
    MD_CHECK(md_nip46_pair_ready(directory, store, "my nsec1 key") == MD_ACCOUNTS_INVALID);
    check_rollback(directory, store, c);
    /* Cancelled while the answer was on its way: nothing is written. */
    md_credential_store_remove(store, c->user_pubkey);
    md_nip46_pairing_cancel(p);
    MD_CHECK(md_accounts_save_pairing(directory, store, p, c, NULL) == MD_SIGNER_ERR_CANCELLED);
    MD_CHECK(md_credential_store_get(store, c->user_pubkey, &kept) == MD_CREDENTIAL_NOT_FOUND);
    md_credential_store_destroy(store);
    md_nip46_credentials_free(c);
    md_nip46_pairing_free(p);
    free(wrong); free(link);
    remote_stop(&r);
}

typedef struct { MdNip46Pairing *p; const char *link; int rc; } Waiting;
static void *pair_thread(void *data) {
    Waiting *w = data;
    MdNip46Credentials *c = NULL;
    w->rc = md_nip46_pair_link(w->p, w->link, &c);
    md_nip46_credentials_free(c);
    return NULL;
}
static void test_cancel_link(const char *relay) {
    Remote r;
    MD_CHECK(remote_start(&r, relay));
    r.silent = true;
    char *link = link_for(&r, relay, SECRET);
    Waiting w = {.p = md_nip46_pairing_new(), .link = link};
    pthread_t thread;
    MD_CHECK(pthread_create(&thread, NULL, pair_thread, &w) == 0);
    pthread_mutex_lock(&r.mu);
    while (!r.asked) pthread_cond_wait(&r.changed, &r.mu);
    pthread_mutex_unlock(&r.mu);
    md_nip46_pairing_cancel(w.p);
    pthread_join(thread, NULL);
    MD_CHECK(w.rc == MD_SIGNER_ERR_CANCELLED);
    md_nip46_pairing_free(w.p);
    free(link);
    remote_stop(&r);
}

typedef struct { Remote *r; char *code; pthread_t thread; unsigned shown; MdNip46Pairing *cancel; } Scanner;
static void *scan(void *data) {
    Scanner *s = data;
    NostrNip46ConnectURI uri = {0};
    MD_CHECK(nostr_nip46_uri_parse_connect(s->code, &uri) == 0);
    MD_CHECK(uri.name && !strcmp(uri.name, "Metadesk") && uri.perms_csv && uri.secret && uri.n_relays == 1);
    pthread_mutex_lock(&s->r->mu);
    snprintf(s->r->client, sizeof(s->r->client), "%s", uri.client_pubkey_hex);
    pthread_mutex_unlock(&s->r->mu);
    /* Someone who knows the key but not the code's secret gets nowhere. */
    char *secret = uri.secret, *forged = NULL;
    uri.secret = "guess";
    MD_CHECK(nostr_nip46_uri_build_connect(&uri, &forged) == 0);
    uri.secret = secret;
    MD_CHECK(nostr_nip46_bunker_connect_to_client(s->r->session, forged) == 0);
    MD_CHECK(nostr_nip46_bunker_connect_to_client(s->r->session, s->code) == 0);
    free(forged);
    nostr_nip46_uri_connect_free(&uri);
    return NULL;
}
static void shown(const char *code, void *data) {
    Scanner *s = data;
    s->shown++;
    if (s->cancel) { md_nip46_pairing_cancel(s->cancel); return; }
    s->code = strdup(code);
    MD_CHECK(pthread_create(&s->thread, NULL, scan, s) == 0);
}
static void test_code(const char *relay, const char *directory) {
    Remote r;
    MD_CHECK(remote_start(&r, relay));
    Scanner s = {.r = &r};
    MdNip46Pairing *p = md_nip46_pairing_new();
    MdNip46Credentials *c = NULL;
    MD_CHECK(md_nip46_pair_code(p, &relay, 0, shown, &s, &c) == MD_SIGNER_ERR_INVALID);
    MD_CHECK(md_nip46_pair_code(p, &relay, 1, shown, &s, &c) == 0);
    MD_CHECK(s.shown == 1);
    if (s.shown) pthread_join(s.thread, NULL);
    check_paired(directory, c, relay, "", "Phone");
    md_nip46_credentials_free(c);
    md_nip46_pairing_free(p);
    free(s.code);

    Scanner cancelled = {.r = &r, .cancel = md_nip46_pairing_new()};
    c = NULL;
    MD_CHECK(md_nip46_pair_code(cancelled.cancel, &relay, 1, shown, &cancelled, &c) == MD_SIGNER_ERR_CANCELLED);
    MD_CHECK(cancelled.shown == 1 && !c);
    MD_CHECK(md_nip46_pair_code(cancelled.cancel, &relay, 1, shown, &cancelled, &c) == MD_SIGNER_ERR_CANCELLED);
    MD_CHECK(cancelled.shown == 1);
    md_nip46_pairing_free(cancelled.cancel);
    remote_stop(&r);
}

static void test_no_relay(void) {
    const char *relay = "ws://127.0.0.1:1/";
    MdNip46Pairing *p = md_nip46_pairing_new();
    Scanner s = {.cancel = p};
    MdNip46Credentials *c = NULL;
    /* nostrc may take a connection attempt for a connection; then the code is
     * shown while it keeps trying, and only the user can give up. */
    int rc = md_nip46_pair_code(p, &relay, 1, shown, &s, &c);
    MD_CHECK(rc == (s.shown ? MD_SIGNER_ERR_CANCELLED : MD_SIGNER_ERR_CONNECT));
    MD_CHECK(!c);
    md_nip46_pairing_free(p);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    test_links();
    test_link(argv[1], argv[2]);
    test_cancel_link(argv[1]);
    test_code(argv[1], argv[2]);
    test_no_relay();
    return md_test_report();
}
