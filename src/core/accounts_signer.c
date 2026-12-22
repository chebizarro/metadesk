#include "accounts.h"
#include <stdlib.h>
#include <string.h>
#ifdef MD_SIGNER_ENABLE_NIP46
#include <nostr/nip46/nip46_client.h>
#endif

void md_account_startup_clear(MdAccountStartup *s) {
    if (!s) return;
    md_accounts_destroy(s->accounts);
    md_account_binding_release(s->binding);
    md_credential_store_destroy(s->store);
    memset(s, 0, sizeof(*s));
}
int md_account_startup_open_pinned(MdAccountRole role, const char *expected, MdAccountStartup *s) {
    if (!s) return MD_ACCOUNTS_INVALID;
    memset(s, 0, sizeof(*s));
    s->store = md_credential_store_default();
    int rc = md_accounts_open_snapshot(NULL, s->store, &s->accounts);
#ifdef _WIN32
    /* Saved accounts are unsupported here; preserve explicit/direct-IP use. */
    if (rc == MD_ACCOUNTS_UNSUPPORTED) rc = MD_ACCOUNTS_NOT_FOUND;
#endif
    if (expected && !rc) {
        const MdAccount *selected = md_accounts_role(s->accounts, role);
        if (!selected || strcmp(expected, selected->pubkey)) rc = MD_SIGNER_ERR_KEY_CHANGED;
    }
    MdAccountRestoreDetail detail = {0};
    if (!rc) rc = md_accounts_restore_role_detail(s->accounts, role, &s->binding, &detail);
    if (rc == MD_ACCOUNTS_NOT_FOUND) { md_account_startup_clear(s); return 0; }
    if (rc) {
        md_account_startup_clear(s);
        s->detail = detail;
    }
    return rc;
}

int md_account_startup_open(MdAccountRole role, MdAccountStartup *s) {
    return md_account_startup_open_pinned(role, NULL, s);
}

#if defined(MD_SIGNER_ENABLE_NIP46) && !defined(MD_NIP46_IDENTITY_DIAGNOSTIC)
static void describe_relay_origins(MdAccountRestoreDetail *detail, const MdNip46Credentials *c) {
    if (!detail) return;
    strcpy(detail->text, "signer relay origins: ");
    size_t used = strlen(detail->text);
    for (size_t i = 0; i < c->relay_count; i++) {
        const char *url = c->relays[i];
        size_t scheme = strncmp(url, "wss://", 6) == 0 ? 6 : 5;
        size_t length = scheme + strcspn(url + scheme, "/?");
        size_t sep = i ? 2 : 0;
        if (used + sep + length + 6 > sizeof(detail->text)) {
            strcpy(detail->text + used, i ? ", ..." : "...");
            break;
        }
        if (sep) { memcpy(detail->text + used, ", ", sep); used += sep; }
        for (size_t j = 0; j < length; j++) {
            unsigned char ch = (unsigned char)url[j];
            detail->text[used++] = ch < 127 ? (char)ch : '?';
        }
        detail->text[used] = 0;
    }
}
#endif

int md_accounts_connect_signer(MdSignerType type, const char *pubkey,
    MdCredentialStore *store, MdSigner **out) {
    return md_accounts_connect_signer_detail(type, pubkey, store, out, NULL);
}

int md_accounts_connect_signer_detail(MdSignerType type, const char *pubkey,
    MdCredentialStore *store, MdSigner **out, MdAccountRestoreDetail *detail) {
    if (detail) *detail = (MdAccountRestoreDetail){0};
    if (!out) return MD_ACCOUNTS_INVALID;
    *out = NULL;
    if (!pubkey || strlen(pubkey) != 64 || strspn(pubkey, "0123456789abcdef") != 64)
        return MD_ACCOUNTS_INVALID;
    MdSigner *s = NULL;
    switch (type) {
    case MD_SIGNER_NIP55L: s = md_signer_create_nip55l_for(pubkey); break;
    case MD_SIGNER_NIP5F: s = md_signer_create_nip5f(NULL); break;
    case MD_SIGNER_NIP46: {
#ifdef MD_SIGNER_ENABLE_NIP46
        MdNip46Credentials *c = NULL;
        int rc = md_credential_store_get(store, pubkey, &c);
        if (rc) return rc;
#ifndef MD_NIP46_IDENTITY_DIAGNOSTIC
        describe_relay_origins(detail, c);
#endif
        NostrNip46Session *session = nostr_nip46_client_new();
        bool configured = session &&
            !nostr_nip46_client_set_secret(session, c->client_secret) &&
            !nostr_nip46_client_set_signer_pubkey(session, c->remote_pubkey) &&
            !nostr_nip46_session_set_relays(session, (const char *const *)c->relays, c->relay_count);
        if (!configured) rc = MD_SIGNER_ERR_INTERNAL;
        else {
            nostr_nip46_client_set_timeout(session, 30000);
#ifndef MD_NIP46_IDENTITY_DIAGNOSTIC
            if (nostr_nip46_client_start(session)) rc = MD_SIGNER_ERR_NIP46_RELAY_START;
#endif
        }
        /* A pairing token authorizes a new connection, not unattended
         * recovery of a forgotten or revoked client grant. */
        if (!rc) {
            s = md_signer_create_nip46_from_session(session, c->remote_pubkey);
            if (!s) rc = MD_SIGNER_ERR_INTERNAL;
        }
        if (!s && session) nostr_nip46_session_free(session);
        md_nip46_credentials_free(c);
        if (rc) return rc;
#else
        (void)store;
        return MD_CREDENTIAL_UNAVAILABLE;
#endif
        break;
    }
    case MD_SIGNER_DIRECT_KEY: return MD_ACCOUNTS_NOT_READY;
    default: return MD_ACCOUNTS_INVALID;
    }
    if (!s) return MD_SIGNER_ERR_CONNECT;
    int rc;
#ifdef MD_NIP46_IDENTITY_DIAGNOSTIC
    rc = md_signer_check_connection_detail(s, detail ? detail->text : NULL,
                                          detail ? sizeof(detail->text) : 0);
#else
    rc = md_signer_check_connection(s);
#endif
    char *live = NULL;
    if (!rc) rc = md_signer_get_pubkey(s, &live);
    if (!rc && strcmp(pubkey, live)) rc = MD_SIGNER_ERR_KEY_CHANGED;
    free(live);
    if (rc) { md_signer_destroy(s); return rc; }
    *out = s; return 0;
}
