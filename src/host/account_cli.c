#include "nip46_pair.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <signal.h>
#include <termios.h>
#include <unistd.h>
#endif

static int usage(void) {
    fprintf(stderr,
        "Usage: metadesk-host account [--config-dir ABSOLUTE_DIRECTORY] COMMAND\n"
        "  list\n"
        "  add BACKEND PUBKEY [LABEL]\n"
        "  label BACKEND PUBKEY LABEL\n"
        "  remove BACKEND PUBKEY\n"
        "  pair [LABEL]                 (NIP-46: reads your signer's bunker:// link from stdin)\n"
        "  pair --relay URL... [LABEL]  (NIP-46: prints a nostrconnect:// code for your signer)\n"
        "  bind-role client|host BACKEND PUBKEY [--secret-stdin] [--fips-node PUBKEY]\n"
        "  unbind-role client|host\n"
        "  check-fips-host NODE_PUBKEY\n"
        "Backends: direct, nip46, nip55l, nip5f. Pubkeys are lowercase hex.\n"
        "Direct binding requires --secret-stdin (explicit integration only).\n"
        "Credentials/keys must be piped on stdin, never placed in argv.\n"
        "Bound roles are restored at the next host/client startup unless an explicit\n"
        "signer option (--bunker, --dbus-signer, --socket-signer, --auto-signer) overrides them.\n");
    return 2;
}
static int parse_role(const char *s, MdAccountRole *role) {
    if (!strcmp(s, "client")) *role = MD_ACCOUNT_CLIENT;
    else if (!strcmp(s, "host")) *role = MD_ACCOUNT_HOST;
    else return MD_ACCOUNTS_INVALID;
    return 0;
}
static int read_private_input(char **out) {
    *out = NULL;
    if (isatty(fileno(stdin))) {
        fprintf(stderr, "Pipe private input from a trusted source; terminal echo and argv are not allowed.\n");
        return MD_ACCOUNTS_INVALID;
    }
    char *buffer = calloc(65538, 1);
    if (!buffer) return MD_ACCOUNTS_IO;
    size_t n = fread(buffer, 1, 65537, stdin);
    int rc = MD_ACCOUNTS_INVALID;
    if (!ferror(stdin) && n > 0 && n <= 65536 && !memchr(buffer, 0, n)) {
        *out = malloc(n + 1);
        if (*out) { memcpy(*out, buffer, n); (*out)[n] = 0; rc = 0; }
        else rc = MD_ACCOUNTS_IO;
    }
    md_credential_wipe(buffer, 65538); free(buffer); return rc;
}
/* A pasted link, not echoed: it holds a one-time secret. The terminal's
 * settings also come back when the user gives up with Ctrl-C. */
#ifdef _WIN32
static int read_hidden_line(char **out) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(in, &mode)) return MD_ACCOUNTS_IO;
    SetConsoleMode(in, mode & ~(DWORD)ENABLE_ECHO_INPUT);
#else
static struct termios shown;
static void interrupted(int signal_number) {
    tcsetattr(STDIN_FILENO, TCSANOW, &shown);
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}
static int read_hidden_line(char **out) {
    if (tcgetattr(STDIN_FILENO, &shown)) return MD_ACCOUNTS_IO;
    struct termios hidden = shown;
    hidden.c_lflag &= ~(tcflag_t)ECHO;
    void (*on_int)(int) = signal(SIGINT, interrupted), (*on_term)(int) = signal(SIGTERM, interrupted);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden);
#endif
    fprintf(stderr, "Paste the bunker:// link from your signer (it is not shown), then press Enter:\n");
    char line[4096];
    *out = fgets(line, sizeof(line), stdin) ? strdup(line) : NULL;
    md_credential_wipe(line, sizeof(line));
#ifdef _WIN32
    SetConsoleMode(in, mode);
#else
    tcsetattr(STDIN_FILENO, TCSANOW, &shown);
    signal(SIGINT, on_int);
    signal(SIGTERM, on_term);
#endif
    return *out ? 0 : MD_ACCOUNTS_INVALID;
}
static void print_code(const char *code, void *data) {
    (void)data;
    printf("%s\n", code);
    fflush(stdout);
    fprintf(stderr, "Open this code in your signer, as text or as a QR code. Waiting up to 5 minutes...\n");
}
/* Without the accounts lock: a person is approving on another device. */
static int pair(const char *dir, int argc, char **argv) {
    const char *relays[16], *label = NULL;
    size_t count = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--relay") && i + 1 < argc && count < 16) relays[count++] = argv[++i];
        else if (!label && argv[i][0] != '-' && !strstr(argv[i], "://")) label = argv[i];
        else return usage();
    }
    if (!md_nip46_pair_supported()) { fprintf(stderr, "account: %s\n", md_nip46_pair_error_string(MD_SIGNER_ERR_NOT_INIT)); return 1; }
    char *link = NULL;
    if (!count) {
        int bad = isatty(fileno(stdin)) ? read_hidden_line(&link) : read_private_input(&link);
        if (bad || !md_nip46_is_link(link)) {
            fprintf(stderr, "account: %s\n", md_nip46_pair_error_string(MD_SIGNER_ERR_INVALID));
            md_credential_free(link);
            return 1;
        }
    }
    /* Before the one-time link is spent. */
    MdCredentialStore *store = md_credential_store_default();
    int ready = md_nip46_pair_ready(dir, store, label);
    if (ready) {
        fprintf(stderr, "account: a pairing could not be saved: %s\n", !md_nip46_label_valid(label) ?
            "the label is too long, or holds a link or key" : md_accounts_error_string(ready));
        md_credential_free(link);
        md_credential_store_destroy(store);
        return 1;
    }
    MdNip46Pairing *pairing = md_nip46_pairing_new();
    MdNip46Credentials *credentials = NULL;
    int rc = pairing ? 0 : MD_SIGNER_ERR_INTERNAL;
    if (!rc && count) rc = md_nip46_pair_code(pairing, relays, count, print_code, NULL, &credentials);
    else if (!rc) {
        fprintf(stderr, "Waiting for your signer; approve Metadesk there if it asks...\n");
        rc = md_nip46_pair_link(pairing, link, &credentials);
    }
    md_credential_free(link);
    if (rc) fprintf(stderr, "account: %s\n", md_nip46_pair_error_string(rc));
    else {
        rc = md_accounts_save_pairing(dir, store, pairing, credentials, label);
        if (rc) fprintf(stderr, "account: paired, but not saved: %s\n", md_accounts_error_string(rc));
        else printf("nip46\t%s\t%s\n", credentials->user_pubkey, label ? label : "");
    }
    md_nip46_credentials_free(credentials);
    md_nip46_pairing_free(pairing);
    md_credential_store_destroy(store);
    return rc ? 1 : 0;
}
int md_host_account_cli(int argc, char **argv) {
    const char *dir = NULL;
    if (argc >= 2 && !strcmp(argv[0], "--config-dir")) { dir = argv[1]; argc -= 2; argv += 2; }
    if (!argc || !strcmp(argv[0], "--help")) return usage();
    if (!strcmp(argv[0], "pair")) return pair(dir, argc, argv);
    MdCredentialStore *store = md_credential_store_default();
    MdAccounts *a = NULL;
    int rc = md_accounts_open(dir, store, &a);
    if (rc) goto done;
    bool save = false;
    const char *cmd = argv[0];
    if (!strcmp(cmd, "list") && argc == 1) {
        for (size_t i = 0; i < md_accounts_count(a); ++i) {
            const MdAccount *info = md_accounts_at(a, i);
            printf("%s\t%s\t%s", md_accounts_backend_name(info->backend), info->pubkey, info->label);
            if (md_accounts_role(a, MD_ACCOUNT_CLIENT) == info) printf("\tclient");
            if (md_accounts_role(a, MD_ACCOUNT_HOST) == info) printf("\thost");
            putchar('\n');
        }
    } else if ((!strcmp(cmd, "add") && (argc == 3 || argc == 4)) ||
               (!strcmp(cmd, "label") && argc == 4) || (!strcmp(cmd, "remove") && argc == 3)) {
        MdSignerType type;
        rc = md_accounts_parse_backend(argv[1], &type);
        if (!rc) {
            if (!strcmp(cmd, "add")) rc = md_accounts_add(a, type, argv[2], argc == 4 ? argv[3] : "");
            else if (!strcmp(cmd, "label")) rc = md_accounts_label(a, type, argv[2], argv[3]);
            else rc = md_accounts_remove(a, type, argv[2]);
            save = !rc;
        }
    } else if (!strcmp(cmd, "bind-role") && argc >= 4) {
        MdAccountRole role; MdSignerType type;
        rc = parse_role(argv[1], &role);
        if (!rc) rc = md_accounts_parse_backend(argv[2], &type);
        bool secret_stdin = false; const char *node = NULL;
        for (int i = 4; !rc && i < argc; ++i) {
            if (!strcmp(argv[i], "--secret-stdin") && !secret_stdin) secret_stdin = true;
            else if (!strcmp(argv[i], "--fips-node") && !node && i + 1 < argc) node = argv[++i];
            else rc = MD_ACCOUNTS_INVALID;
        }
        if (!rc && ((secret_stdin && type != MD_SIGNER_DIRECT_KEY) || (node && role != MD_ACCOUNT_HOST)))
            rc = MD_ACCOUNTS_INVALID;
        if (!rc && node && (strlen(node) != 64 || strspn(node, "0123456789abcdef") != 64)) rc = MD_ACCOUNTS_INVALID;
        if (!rc && node && strcmp(node, argv[3])) rc = MD_ACCOUNTS_FIPS_KEY_MISMATCH;
        MdSigner *s = NULL;
        if (!rc && type == MD_SIGNER_DIRECT_KEY) {
            char *secret = NULL;
            rc = secret_stdin ? read_private_input(&secret) : MD_ACCOUNTS_NOT_READY;
            if (!rc) {
                size_t n = strlen(secret);
                while (n && (secret[n - 1] == '\n' || secret[n - 1] == '\r')) secret[--n] = 0;
                if (n == 64 && strspn(secret, "0123456789abcdef") == 64) s = md_signer_create_direct(secret);
                rc = s ? 0 : MD_ACCOUNTS_INVALID;
            }
            md_credential_free(secret);
        } else if (!rc) rc = md_accounts_connect_signer(type, argv[3], store, &s);
        if (!rc) rc = md_accounts_bind_role(a, role, type, argv[3], s);
        md_signer_destroy(s); save = !rc;
    } else if (!strcmp(cmd, "unbind-role") && argc == 2) {
        MdAccountRole role;
        rc = parse_role(argv[1], &role);
        if (!rc) rc = md_accounts_unbind_role(a, role);
        save = !rc;
    } else if (!strcmp(cmd, "check-fips-host") && argc == 2) {
        rc = md_accounts_check_fips_host(a, argv[1]);
    } else { rc = MD_ACCOUNTS_INVALID; usage(); }
    if (save) {
        rc = md_accounts_save(a);
        if (rc) fprintf(stderr, "Account changes were NOT saved; rerun after fixing metadata storage.\n");
    }
done:
    if (rc) fprintf(stderr, "account: %s\n", md_accounts_error_string(rc));
    md_accounts_destroy(a); md_credential_store_destroy(store);
    return rc ? 1 : 0;
}
