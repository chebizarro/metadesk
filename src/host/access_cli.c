#include "accounts.h"
#include "fips_addr.h"
#include "nostr.h"
#include "session.h"
#include "management_ipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Match the host's startup history budget; this is not a publish timeout. */
#define ACCESS_HISTORY_TIMEOUT_MS 10000u

static int usage(void) {
    fprintf(stderr,
        "Usage: metadesk-host access [--config-dir ABSOLUTE_DIRECTORY] [--relay URL ...] COMMAND\n"
        "  [--socket PATH | --host-key HEX] features\n"
        "  [--socket PATH | --host-key HEX] stop <feature> [operation-id]\n"
        "  [--socket PATH | --host-key HEX] show-features <npub|hex>\n"
        "  [--socket PATH | --host-key HEX] grant-features <npub|hex> <feature>... [--i-understand-shell-runs-commands]\n"
        "  [--socket PATH | --host-key HEX] revoke-features <npub|hex> <feature>...\n"
        "  [--socket PATH | --host-key HEX] set-features <npub|hex> none|<feature>... [--i-understand-shell-runs-commands]\n"
        "  list\n"
        "  add <npub> [caps]\n"
        "  remove <npub>\n"
        "  migrate [<npub> <caps> ...]  (confirm EVERY source member)\n"
        "Uses the saved host role; no signer override or open mode.\n"
        "caps: none or a comma-separated subset in video,agent,input,monitor,clipboard order (no spaces).\n"
        "Explicit caps replaces the grant; omitted caps preserves existing, defaults new to video.\n"
        "Legacy/mixed lists deny access and require explicit migration.\n"
        "Migration cannot erase historical public copies on relays or observers.\n"
        "list prints lowercase hex public keys and effective caps, tab-separated.\n"
        "Waits for relay history and, on edits, a positive publish acknowledgement.\n"
        "features: screenshot,audio-live,audio-record,files-read,files-write,shell (spaces or commas).\n"
        "Feature edits go through the running host (like the Manager) for an existing allowlisted\n"
        "principal: new features must be enabled by the host capability policy, and granting\n"
        "shell requires --i-understand-shell-runs-commands (it runs arbitrary commands as you).\n");
    return 2;
}

/* Feature names in any order, as separate words or comma lists. */
static int parse_feature_args(int argc, char **argv, bool allow_none, uint32_t *out,
                              bool *confirm_shell) {
    uint32_t bits = 0;
    bool none = false, any = false;
    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--i-understand-shell-runs-commands")) { *confirm_shell = true; continue; }
        char word[256];
        if (snprintf(word, sizeof(word), "%s", argv[i]) >= (int)sizeof(word)) return -1;
        for (char *tok = word, *end; tok; tok = end) {
            end = strchr(tok, ',');
            if (end) *end++ = 0;
            if (!*tok) return -1;
            uint32_t bit;
            const char *name = tok;
            any = true;
            if (allow_none && !strcmp(tok, "none")) { none = true; continue; }
            if (md_features_from_strings(&name, 1, &bit)) {
                fprintf(stderr, "access: unknown feature '%s' (known: screenshot, audio-live, "
                        "audio-record, files-read, files-write, shell)\n", tok);
                return -1;
            }
            bits |= bit;
        }
    }
    if (!any || (none && bits)) return -1;
    *out = bits;
    return 0;
}

static int peer_hex(const char *arg, char out[65]) {
    if (strlen(arg) == 64 && strspn(arg, "0123456789abcdef") == 64) {
        memcpy(out, arg, 65);
        return 0;
    }
    return md_fips_npub_to_pubkey_hex(arg, out, 65);
}

int md_host_access_cli(int argc, char **argv) {
    const char *dir = NULL;
    const char **relays = calloc((size_t)argc + 1, sizeof(*relays));
    if (!relays) return 1;
    const char *socket = NULL, *host_key = NULL;
    int relay_count = 0, arg = 0;
    while (arg < argc && argv[arg][0] == '-') {
        if (!strcmp(argv[arg], "--config-dir") && !dir && arg + 1 < argc)
            dir = argv[++arg];
        else if (!strcmp(argv[arg],"--socket") && !socket && !host_key && arg + 1 < argc)
            socket = argv[++arg];
        else if (!strcmp(argv[arg],"--host-key") && !host_key && !socket && arg + 1 < argc)
            host_key = argv[++arg];
        else if (!strcmp(argv[arg], "--relay") && arg + 1 < argc)
            relays[relay_count++] = argv[++arg];
        else { free(relays); return usage(); }
        ++arg;
    }
    int remaining = argc - arg;
    const char *cmd = remaining ? argv[arg] : "";
    static const char *const grant_cmds[] = {"show-features","grant-features","revoke-features","set-features"};
    int grant_op = -1;
    for (int i = 0; i < 4; ++i) if (!strcmp(cmd, grant_cmds[i])) grant_op = i;
    if (!strcmp(cmd,"features") || !strcmp(cmd,"stop") || grant_op >= 0) {
        free(relays);
        if (relay_count || (socket && dir)) return usage();
        char peer[65];
        uint32_t features = 0;
        bool confirm_shell = false;
        if (grant_op >= 0 && (remaining < 2 || peer_hex(argv[arg + 1], peer) ||
            (grant_op == MD_GRANTS_SHOW ? remaining != 2 :
             parse_feature_args(remaining - 2, argv + arg + 2, grant_op == MD_GRANTS_SET,
                                &features, &confirm_shell))))
            return usage();
        char path[512];
        MdAccounts *accounts = NULL;
        if (!socket) {
            if (!host_key && !md_accounts_open_snapshot(dir,NULL,&accounts)) {
                const MdAccount *role = md_accounts_role(accounts,MD_ACCOUNT_HOST);
                if (role) host_key = role->pubkey;
            }
            int rc = md_management_path(host_key ? host_key : MD_MANAGEMENT_MCP_KEY,path,sizeof(path));
            md_accounts_destroy(accounts);
            if (rc) { fprintf(stderr,"access: use --socket to select a management endpoint\n"); return 1; }
            socket = path;
        }
        if (grant_op >= 0)
            return md_management_grants_cli(socket, (MdGrantsOp)grant_op, peer, features, confirm_shell);
        int rc = md_management_features_cli(socket,remaining,argv+arg);
        return rc == 2 ? usage() : rc;
    }
    if (socket || host_key) { free(relays); return usage(); }
    bool list = !strcmp(cmd, "list"), add = !strcmp(cmd, "add");
    bool migrate = !strcmp(cmd, "migrate");
    char pk[65] = {0};
    const char *caps = add && remaining == 3 ? argv[arg + 2] : NULL;
    uint32_t parsed;
    if ((list && remaining != 1) ||
        (!list && !migrate && ((!add && strcmp(cmd, "remove")) ||
                   (add ? remaining != 2 && remaining != 3 : remaining != 2))) ||
        (migrate && remaining % 2 != 1) ||
        (caps && md_nostr_parse_caps(caps, &parsed)) ||
        (!list && !migrate && md_fips_npub_to_pubkey_hex(argv[arg + 1], pk, sizeof(pk)))) {
        free(relays);
        return usage();
    }
    size_t confirmed_count = migrate ? (size_t)(remaining - 1) / 2 : 0;
    MdAllowlistEntry *confirmed = confirmed_count ? calloc(confirmed_count, sizeof(*confirmed)) : NULL;
    if (confirmed_count && !confirmed) { free(relays); return 1; }
    for (size_t i = 0; i < confirmed_count; i++) {
        const char *scope = argv[arg + 2 + 2 * i];
        if (md_fips_npub_to_pubkey_hex(argv[arg + 1 + 2 * i], confirmed[i].pubkey_hex, 65) ||
            md_nostr_parse_caps(scope, &parsed)) {
            free(confirmed); free(relays); return usage();
        }
        snprintf(confirmed[i].caps, sizeof(confirmed[i].caps), "%s", scope);
    }
    if (!relay_count) relays[relay_count++] = MD_DEFAULT_RELAY;

    MdCredentialStore *store = md_credential_store_default();
    MdAccounts *accounts = NULL;
    MdAccountBinding *binding = NULL;
    MdNostr *nostr = NULL;
    int rc = md_accounts_open_snapshot(dir, store, &accounts);
    MdAccountRestoreDetail detail = {0};
    if (!rc) rc = md_accounts_restore_role_detail(accounts, MD_ACCOUNT_HOST, &binding, &detail);
    if (rc || !binding) {
        fprintf(stderr, "access: host account restore: %s%s%s\n",
                md_accounts_error_string(rc ? rc : MD_ACCOUNTS_NOT_FOUND),
                detail.text[0] ? "; " : "", detail.text);
        if (!rc) rc = MD_ACCOUNTS_NOT_FOUND;
        goto done;
    }
    MdNostrConfig cfg = {
        .signer = md_account_binding_signer(binding), .owner = binding,
        .relay_urls = relays, .relay_count = relay_count,
        .acl_history_timeout_ms = ACCESS_HISTORY_TIMEOUT_MS,
    };
    nostr = md_nostr_create(&cfg, NULL);
    if (!nostr) {
        fprintf(stderr, "access: could not start host relay bridge\n");
        rc = -1;
        goto done;
    }
    if (list) {
        MdAllowlistEntry *entries = NULL;
        size_t count = 0;
        rc = md_nostr_allowlist_snapshot(nostr, &entries, &count);
        if (!rc) for (size_t i = 0; i < count; ++i) {
            printf("%s\t%s%s", entries[i].pubkey_hex, entries[i].caps,
                   entries[i].review_required ? "\tlegacy-public-review-required" : "");
            const char *names[MD_FEATURE_COUNT];
            int n = md_features_to_strings(entries[i].features, names, MD_FEATURE_COUNT);
            for (int j = 0; j < n; ++j) printf("%s%s", j ? "," : "\tfeatures_v1:", names[j]);
            if (entries[i].feature_locked) printf("\tunknown-feature-vocabulary");
            putchar('\n');
        }
        free(entries);
        if (!rc && fflush(stdout)) rc = -1;
    } else if (migrate) {
        fprintf(stderr, "access migrate: confirming all listed principals/scopes; historical public copies cannot be erased\n");
        for (size_t i = 0; i < confirmed_count; i++)
            fprintf(stderr, "%s\t%s\n", confirmed[i].pubkey_hex, confirmed[i].caps);
        rc = md_nostr_allowlist_migrate(nostr, confirmed, confirmed_count);
    } else {
        rc = add ? md_nostr_allowlist_add(nostr, pk, caps)
                 : md_nostr_allowlist_remove(nostr, pk);
    }
    if (rc == MD_NOSTR_ACL_HISTORY_TIMEOUT) {
        char *pending = md_nostr_pending_history_relays(nostr);
        fprintf(stderr, "access %s: timed out waiting for relay history (%u ms)%s%s\n",
                cmd, ACCESS_HISTORY_TIMEOUT_MS, pending ? "; still pending: " : "",
                pending ? pending : "");
        free(pending);
    } else if (rc) fprintf(stderr, "access: operation failed (history unavailable, signer/publish failure, concurrent replacement, or review-required policy: use migrate with every member and explicit caps); reread list before retrying\n");
done:
    md_nostr_destroy(nostr);
    md_account_binding_release(binding);
    md_accounts_destroy(accounts);
    md_credential_store_destroy(store);
    free(confirmed);
    free(relays);
    return rc ? 1 : 0;
}
