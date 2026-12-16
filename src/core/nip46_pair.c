#include "nip46_pair.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MD_SIGNER_ENABLE_NIP46
#include <nostr/nip46/nip46_client.h>
#include <nostr/nip46/nip46_types.h>
#include "md_time.h"

/* A person has to pick up the other device and approve. */
enum { APPROVE_MS = 120 * 1000, SCAN_MS = 300 * 1000 };
/* What every session needs. Anything else asks when it happens. */
static const char PERMISSIONS[] =
    "get_public_key,nip44_encrypt,nip44_decrypt,sign_event:13,sign_event:22242";

struct MdNip46Pairing {
    pthread_mutex_t mu;
    pthread_cond_t changed;
    bool cancelled; /* mu */
    NostrNip46CancelHandle *handle;
    atomic_uint refs;
};

static void pairing_unref(MdNip46Pairing *p) {
    if (!p || atomic_fetch_sub(&p->refs, 1) != 1) return;
    nostr_nip46_cancel_handle_unref(p->handle);
    pthread_cond_destroy(&p->changed);
    pthread_mutex_destroy(&p->mu);
    free(p);
}
MdNip46Pairing *md_nip46_pairing_new(void) {
    MdNip46Pairing *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->handle = nostr_nip46_cancel_handle_new();
    if (!p->handle) { free(p); return NULL; }
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->changed, NULL);
    atomic_init(&p->refs, 1);
    return p;
}
void md_nip46_pairing_free(MdNip46Pairing *p) { pairing_unref(p); }
void md_nip46_pairing_cancel(MdNip46Pairing *p) {
    if (!p) return;
    nostr_nip46_cancel_handle_cancel(p->handle);
    pthread_mutex_lock(&p->mu);
    p->cancelled = true;
    pthread_cond_broadcast(&p->changed);
    pthread_mutex_unlock(&p->mu);
}
bool md_nip46_pairing_cancelled(const MdNip46Pairing *p) {
    return p && nostr_nip46_cancel_handle_is_cancelled(p->handle);
}

static void wipe_free(char *text) { md_credential_free(text); }

bool md_nip46_pair_supported(void) { return true; }

/* Pasted links come with surrounding whitespace. */
static char *trimmed(const char *text) {
    if (!text) return NULL;
    text += strspn(text, " \t\r\n");
    size_t n = strlen(text);
    while (n && strchr(" \t\r\n", text[n - 1])) --n;
    char *copy = malloc(n + 1);
    if (copy) { memcpy(copy, text, n); copy[n] = 0; }
    return copy;
}
static bool parse_link(const char *link) {
    NostrNip46BunkerURI uri = {0};
    if (strncmp(link, "bunker://", 9) || nostr_nip46_uri_parse_bunker(link, &uri)) return false;
    bool ok = uri.remote_signer_pubkey_hex && strlen(uri.remote_signer_pubkey_hex) == 64 &&
              strspn(uri.remote_signer_pubkey_hex, "0123456789abcdef") == 64 && uri.n_relays;
    nostr_nip46_uri_bunker_free(&uri);
    return ok;
}
bool md_nip46_is_link(const char *text) {
    char *link = trimmed(text);
    bool ok = link && parse_link(link);
    wipe_free(link);
    return ok;
}

/* The remote signer's answer tells which account this is; its own transport
 * key may differ from the user's key. */
static int finish(MdNip46Pairing *p, NostrNip46Session *s, MdNip46Credentials **out) {
    NostrNip46RequestOptions options = {.cancel_handle = p->handle};
    char *user = NULL, *remote = NULL, *secret = NULL, **relays = NULL;
    size_t count = 0;
    int rc = MD_SIGNER_ERR_DENIED;
    if (nostr_nip46_client_get_public_key_rpc_opts(s, &options, &user) || !user) goto done;
    rc = MD_SIGNER_ERR_INTERNAL;
    if (nostr_nip46_session_get_remote_pubkey(s, &remote) || !remote ||
        nostr_nip46_session_get_secret(s, &secret) || !secret ||
        nostr_nip46_session_get_relays(s, &relays, &count)) goto done;
    MdNip46Credentials *c = calloc(1, sizeof(*c));
    if (!c) goto done;
    snprintf(c->user_pubkey, sizeof(c->user_pubkey), "%s", user);
    snprintf(c->remote_pubkey, sizeof(c->remote_pubkey), "%s", remote);
    snprintf(c->client_secret, sizeof(c->client_secret), "%s", secret);
    c->relays = relays; c->relay_count = count;
    relays = NULL;
    /* The store's own rules: canonical keys, plain ws(s) relays. */
    char *payload = NULL;
    rc = md_nip46_credentials_encode(c, &payload) ? MD_SIGNER_ERR_INTERNAL : 0;
    md_credential_free(payload);
    if (!rc) *out = c; else md_nip46_credentials_free(c);
done:
    for (size_t i = 0; relays && i < count; ++i) free(relays[i]);
    free(relays); free(user); free(remote);
    wipe_free(secret);
    return rc;
}
/* The library reports one failure value; tell the cases apart. */
static int failure(MdNip46Pairing *p, int rc, int64_t asked_ms) {
    if (!rc) return 0;
    if (md_nip46_pairing_cancelled(p)) return MD_SIGNER_ERR_CANCELLED;
    return rc == MD_SIGNER_ERR_DENIED && md_now_ms() - asked_ms >= APPROVE_MS ? MD_SIGNER_ERR_TIMEOUT : rc;
}

int md_nip46_pair_link(MdNip46Pairing *p, const char *text, MdNip46Credentials **out) {
    if (!p || !out) return MD_SIGNER_ERR_INVALID;
    *out = NULL;
    char *link = trimmed(text);
    NostrNip46Session *s = NULL;
    int rc = MD_SIGNER_ERR_INVALID;
    int64_t asked_ms = md_now_ms();
    if (!link || !parse_link(link)) goto done;
    s = nostr_nip46_client_new();
    if (!s || nostr_nip46_client_connect(s, link, NULL)) goto done;
    rc = MD_SIGNER_ERR_CONNECT;
    if (md_nip46_pairing_cancelled(p) || nostr_nip46_client_start(s)) goto done;
    nostr_nip46_client_set_timeout(s, APPROVE_MS);
    NostrNip46RequestOptions options = {.cancel_handle = p->handle};
    char *ack = NULL;
    rc = MD_SIGNER_ERR_DENIED;
    asked_ms = md_now_ms();
    /* NULL: the secret that came with the link. */
    if (nostr_nip46_client_connect_rpc_opts(s, NULL, PERMISSIONS, &options, &ack)) goto done;
    wipe_free(ack);
    asked_ms = md_now_ms();
    rc = finish(p, s, out);
done:
    rc = failure(p, rc, asked_ms);
    nostr_nip46_session_free(s);
    wipe_free(link);
    return rc;
}

/* nostrc's wait for the scan cannot be interrupted, so it runs on a thread of
 * its own. After a cancel the thread is left to time out; by then the session
 * is stopped and nothing can pair with it any more. */
typedef struct {
    MdNip46Pairing *pairing;
    NostrNip46Session *session;
    char *token;
    bool done, matched; /* pairing->mu */
    atomic_uint refs;
} Scan;
static void scan_unref(Scan *scan) {
    if (atomic_fetch_sub(&scan->refs, 1) != 1) return;
    nostr_nip46_session_free(scan->session);
    wipe_free(scan->token);
    pairing_unref(scan->pairing);
    free(scan);
}
static void *scan_wait(void *data) {
    Scan *scan = data;
    char *signer = NULL;
    bool matched = !nostr_nip46_client_await_connect(scan->session, scan->token, SCAN_MS, &signer);
    free(signer);
    pthread_mutex_lock(&scan->pairing->mu);
    scan->done = true; scan->matched = matched;
    pthread_cond_broadcast(&scan->pairing->changed);
    pthread_mutex_unlock(&scan->pairing->mu);
    scan_unref(scan);
    return NULL;
}

int md_nip46_pair_code(MdNip46Pairing *p, const char *const *relays, size_t count,
    MdNip46ShowCode show, void *data, MdNip46Credentials **out) {
    if (!p || !relays || !count || count > 16 || !show || !out) return MD_SIGNER_ERR_INVALID;
    *out = NULL;
    Scan *scan = calloc(1, sizeof(*scan));
    if (!scan) return MD_SIGNER_ERR_INTERNAL;
    atomic_init(&scan->refs, 1);
    atomic_fetch_add(&p->refs, 1);
    scan->pairing = p;
    char *code = NULL;
    int rc = MD_SIGNER_ERR_INTERNAL;
    int64_t asked_ms = 0;
    scan->session = nostr_nip46_client_new();
    if (!scan->session || nostr_nip46_client_new_qr_session(scan->session, relays, count,
            PERMISSIONS, "Metadesk", &code) ||
        nostr_nip46_session_get_connect_token(scan->session, &scan->token) || !scan->token) goto done;
    rc = MD_SIGNER_ERR_CONNECT;
    /* Listening before the code is visible, so that no reply can be missed. */
    if (md_nip46_pairing_cancelled(p) || nostr_nip46_client_start(scan->session)) goto done;
    pthread_t thread;
    atomic_fetch_add(&scan->refs, 1);
    if (pthread_create(&thread, NULL, scan_wait, scan)) {
        atomic_fetch_sub(&scan->refs, 1);
        rc = MD_SIGNER_ERR_INTERNAL;
        goto done;
    }
    pthread_detach(thread);
    show(code, data);
    pthread_mutex_lock(&p->mu);
    while (!scan->done && !p->cancelled) pthread_cond_wait(&p->changed, &p->mu);
    bool matched = scan->matched && !p->cancelled;
    pthread_mutex_unlock(&p->mu);
    if (!matched) {
        nostr_nip46_client_stop(scan->session);
        rc = MD_SIGNER_ERR_TIMEOUT;
        goto done;
    }
    nostr_nip46_client_set_timeout(scan->session, APPROVE_MS);
    asked_ms = md_now_ms();
    rc = finish(p, scan->session, out);
done:
    rc = failure(p, rc, asked_ms);
    wipe_free(code);
    scan_unref(scan);
    return rc;
}

#else /* !MD_SIGNER_ENABLE_NIP46 */
struct MdNip46Pairing { atomic_bool cancelled; };
MdNip46Pairing *md_nip46_pairing_new(void) { return calloc(1, sizeof(MdNip46Pairing)); }
void md_nip46_pairing_free(MdNip46Pairing *p) { free(p); }
void md_nip46_pairing_cancel(MdNip46Pairing *p) { if (p) atomic_store(&p->cancelled, true); }
bool md_nip46_pairing_cancelled(const MdNip46Pairing *p) { return p && atomic_load(&p->cancelled); }
bool md_nip46_pair_supported(void) { return false; }
bool md_nip46_is_link(const char *text) { (void)text; return false; }
int md_nip46_pair_link(MdNip46Pairing *p, const char *link, MdNip46Credentials **out) {
    (void)p; (void)link;
    if (out) *out = NULL;
    return MD_SIGNER_ERR_NOT_INIT;
}
int md_nip46_pair_code(MdNip46Pairing *p, const char *const *relays, size_t count,
    MdNip46ShowCode show, void *data, MdNip46Credentials **out) {
    (void)p; (void)relays; (void)count; (void)show; (void)data;
    if (out) *out = NULL;
    return MD_SIGNER_ERR_NOT_INIT;
}
#endif

const char *md_nip46_pair_error_string(int rc) {
    switch (rc) {
    case 0: return "Paired";
    case MD_SIGNER_ERR_INVALID: return "That is not a usable bunker:// link. Copy the whole link from your signer; it must name at least one relay.";
    case MD_SIGNER_ERR_CONNECT: return "Could not reach the relays used for pairing. Check the network and the relay addresses.";
    case MD_SIGNER_ERR_DENIED: return "The signer did not accept the pairing. A link works only once: check that the signer is online, create a new link in it, and try again.";
    case MD_SIGNER_ERR_TIMEOUT: return "The signer did not answer in time. Open it, then try again.";
    case MD_SIGNER_ERR_CANCELLED: return "Pairing cancelled.";
    case MD_SIGNER_ERR_NOT_INIT: return "This build has no support for remote signers (NIP-46).";
    default: return "Pairing failed. Try again.";
    }
}

bool md_nip46_label_valid(const char *label) {
    if (!label) return true;
    /* Labels are public metadata: a link holds a secret. */
    return md_accounts_label_valid(label) && !strstr(label, "://") &&
           !strstr(label, "nsec1") && !strstr(label, "NSEC1") &&
           !strstr(label, "ncryptsec1") && !strstr(label, "client_secret");
}
int md_nip46_pair_ready(const char *directory, MdCredentialStore *store, const char *label) {
    if (!md_nip46_label_valid(label)) return MD_ACCOUNTS_INVALID;
    if (!store) return MD_CREDENTIAL_UNAVAILABLE;
    MdAccounts *a = NULL;
    int rc = md_accounts_open(directory, store, &a);
    md_accounts_destroy(a);
    if (rc) return rc;
    /* Nobody has this key; a locked or missing store says so. */
    MdNip46Credentials *none = NULL;
    rc = md_credential_store_get(store, "0000000000000000000000000000000000000000000000000000000000000000", &none);
    md_nip46_credentials_free(none);
    return rc == MD_CREDENTIAL_NOT_FOUND ? 0 : rc;
}
int md_accounts_save_pairing(const char *directory, MdCredentialStore *store, MdNip46Pairing *pairing,
    const MdNip46Credentials *c, const char *label) {
    if (!store || !c || !md_nip46_label_valid(label)) return MD_ACCOUNTS_INVALID;
    MdAccounts *a = NULL;
    MdNip46Credentials *old = NULL;
    int rc = md_accounts_open(directory, store, &a);
    if (rc) return rc;
    bool exists = false, named = label && *label;
    for (size_t i = 0; i < md_accounts_count(a); ++i) {
        const MdAccount *item = md_accounts_at(a, i);
        exists |= item->backend == MD_SIGNER_NIP46 && !strcmp(item->pubkey, c->user_pubkey);
    }
    if (!exists) rc = md_accounts_add(a, MD_SIGNER_NIP46, c->user_pubkey, named ? label : "");
    else if (named) rc = md_accounts_label(a, MD_SIGNER_NIP46, c->user_pubkey, label);
    if (rc) goto done;
    int had = md_credential_store_get(store, c->user_pubkey, &old);
    if (md_nip46_pairing_cancelled(pairing)) { rc = MD_SIGNER_ERR_CANCELLED; goto done; }
    rc = md_credential_store_put(store, c);
    if (!rc && (!exists || named) && (rc = md_accounts_save(a))) {
        int undo = !had ? md_credential_store_put(store, old) :
                   had == MD_CREDENTIAL_NOT_FOUND ? md_credential_store_remove(store, c->user_pubkey) : 0;
        if (undo) rc = undo;
    }
done:
    md_nip46_credentials_free(old);
    md_accounts_destroy(a);
    return rc;
}
