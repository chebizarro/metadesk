/*
 * metadesk — test_fips_node_key.c
 *
 * The embedded FIPS node's own key (md-yqcl.7): created once, owner-only,
 * stable across loads, and refused rather than replaced when its storage is
 * not private.
 */
#include "fips_embed.h"
#include "fips_node_key.h"
#include "md_test.h"

#include <pthread.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define SEP "\\"
#else
#include <sys/stat.h>
#include <unistd.h>
#define SEP "/"
#endif

static char g_root[512];

static void make_root(void) {
#ifdef _WIN32
    const char *tmp = getenv("TEMP");
    snprintf(g_root, sizeof(g_root), "%s\\md-node-key-%d-%lu", tmp ? tmp : "C:\\Windows\\Temp",
             _getpid(), (unsigned long)GetTickCount());
#else
    const char *tmp = getenv("TMPDIR");
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/md-node-key-XXXXXX", tmp && tmp[0] == '/' ? tmp : "/tmp");
    char *made = mkdtemp(pattern);
    /* Resolve symlinked temporary roots (/var -> /private/var on macOS). */
    char *real = made ? realpath(made, NULL) : NULL;
    snprintf(g_root, sizeof(g_root), "%s", real ? real : "");
    free(real);
#endif
}

static void path_in(char *out, size_t len, const char *name) {
    snprintf(out, len, "%s" SEP "%s", g_root, name);
}

/* The built-in node configuration (md-yqcl.3): answers nobody by itself, and
 * names only the servers it was given. */
static void test_default_config(void) {
    const char *relays[] = { "wss://relay.example/path", "ws://127.0.0.1:7777" };
    const char *stun[] = { "stun:stun.example:3478" };
    char err[256] = "x";
    char *yaml = md_fips_embed_default_yaml(relays, 2, stun, 1, err, sizeof(err));
    MD_CHECK(yaml != NULL);
    if (yaml) {
        MD_CHECK(strstr(yaml, "      policy: configured_only\n") != NULL);
        MD_CHECK(strstr(yaml, "      enabled: true\n") != NULL);
        MD_CHECK(strstr(yaml, "      advert_relays: ['wss://relay.example/path', 'ws://127.0.0.1:7777']\n") != NULL);
        MD_CHECK(strstr(yaml, "      dm_relays: ['wss://relay.example/path', 'ws://127.0.0.1:7777']\n") != NULL);
        MD_CHECK(strstr(yaml, "      stun_servers: ['stun:stun.example:3478']\n") != NULL);
        MD_CHECK(strstr(yaml, "advertise_on_nostr: true") != NULL);
        MD_CHECK(!strstr(yaml, "peers") && !strstr(yaml, "open") && !strstr(yaml, "identity"));
        /* Nothing metadesk was not given: fipsd's defaults name public servers. */
        MD_CHECK(!strstr(yaml, "nos.lol") && !strstr(yaml, "google") && !strstr(yaml, "cloudflare"));
    }
    free(yaml);

    struct { const char *relay, *stun; size_t relays, stuns; const char *why; } bad[] = {
        { "wss://relay.example", "stun:s:1", 0, 1, "needs a relay" },
        { "wss://relay.example", "stun:s:1", 1, 0, "--fips-stun" },
        { "https://relay.example", "stun:s:1", 1, 1, "not a ws:// or wss:// relay URL" },
        { "wss://", "stun:s:1", 1, 1, "not a ws:// or wss:// relay URL" },
        { "wss://relay.example', 'wss://other", "stun:s:1", 1, 1, "not a ws:// or wss:// relay URL" },
        { "wss://relay.example\npeers: []", "stun:s:1", 1, 1, "not a ws:// or wss:// relay URL" },
        { "wss://relay.example", "turn:s:1", 1, 1, "not a stun:HOST:PORT server" },
        { "wss://relay.example", "stun:s:1 #", 1, 1, "not a stun:HOST:PORT server" },
        { "wss://relay.example", "stun:", 1, 1, "not a stun:HOST:PORT server" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        errno = 0;
        err[0] = '\0';
        yaml = md_fips_embed_default_yaml(&bad[i].relay, bad[i].relays, &bad[i].stun, bad[i].stuns,
                                          err, sizeof(err));
        MD_CHECK_MSG(yaml == NULL && errno == EINVAL && strstr(err, bad[i].why) != NULL, bad[i].why);
        free(yaml);
    }
    const char *many[MD_FIPS_EMBED_STUN_MAX + 1];
    for (size_t i = 0; i <= MD_FIPS_EMBED_STUN_MAX; ++i) many[i] = "stun:s:1";
    MD_CHECK(md_fips_embed_default_yaml(relays, 1, many, MD_FIPS_EMBED_STUN_MAX + 1, err, sizeof(err)) == NULL);
    yaml = md_fips_embed_default_yaml(relays, 1, many, MD_FIPS_EMBED_STUN_MAX, NULL, 0);
    MD_CHECK(yaml != NULL);
    free(yaml);
#ifdef _WIN32
    /* No relay rendezvous on Windows yet: the built-in configuration is
     * refused before any node state is created. */
    MdFipsEmbedOpen open = { .role = "host", .state_dir = "Z:\\nowhere\\md-yqcl", .relays = relays,
                             .relay_count = 1, .stun_servers = stun, .stun_count = 1 };
    errno = 0;
    MD_CHECK(md_fips_embed_open(&open, err, sizeof(err)) == NULL && errno == ENOTSUP);
#endif
    /* Releasing a node that was never started is nothing to do. */
    MD_CHECK(md_fips_embed_admit(NULL, NULL) == 0);
    MD_CHECK(md_fips_embed_admit(NULL, "npub1x") != 0);
}

static void test_default_dir(void) {
    char *host = md_fips_node_default_dir("host"), *client = md_fips_node_default_dir("client");
    MD_CHECK(host && client && strcmp(host, client) != 0);
    MD_CHECK(host && strlen(host) > 9 && !strcmp(host + strlen(host) - 9, "fips-host"));
    free(host);
    free(client);
    MD_CHECK(md_fips_node_default_dir(NULL) == NULL);
    MD_CHECK(md_fips_node_default_dir("") == NULL);
    MD_CHECK(md_fips_node_default_dir("../host") == NULL);
    MD_CHECK(md_fips_node_default_dir("a/b") == NULL);
}

static void test_create_and_reload(void) {
    char dir[600], err[256] = "";
    path_in(dir, sizeof(dir), "fresh" SEP "nested");
    uint8_t first[MD_FIPS_NODE_KEY_LEN] = {0}, again[MD_FIPS_NODE_KEY_LEN] = {0},
            zero[MD_FIPS_NODE_KEY_LEN] = {0};
    MD_CHECK(md_fips_node_key_load(dir, first, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(first, zero, sizeof(zero)) != 0);
    MD_CHECK(md_fips_node_key_load(dir, again, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(first, again, sizeof(first)) == 0);

    /* Another directory is another node. */
    char other[600];
    uint8_t second[MD_FIPS_NODE_KEY_LEN] = {0};
    path_in(other, sizeof(other), "other");
    MD_CHECK(md_fips_node_key_load(other, second, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(first, second, sizeof(first)) != 0);

    MD_CHECK(md_fips_node_key_load(NULL, again, err, sizeof(err)) != 0 && err[0]);
    MD_CHECK(md_fips_node_key_load(dir, NULL, err, sizeof(err)) != 0);
#ifndef _WIN32
    MD_CHECK(md_fips_node_key_load("relative/dir", again, err, sizeof(err)) != 0);
    struct stat st;
    char key[700];
    snprintf(key, sizeof(key), "%s/node.key", dir);
    MD_CHECK(stat(dir, &st) == 0 && (st.st_mode & 0777) == 0700);
    MD_CHECK(stat(key, &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size == MD_FIPS_NODE_KEY_LEN);
#endif
}

#ifndef _WIN32
/* Storage that is not private to this user is refused, and the key that is
 * there is left alone: no silent replacement, no temporary identity. */
static void test_unsafe_storage_refused(void) {
    char dir[600], key[700], err[256];
    uint8_t good[MD_FIPS_NODE_KEY_LEN], out[MD_FIPS_NODE_KEY_LEN];
    struct stat st;
    path_in(dir, sizeof(dir), "unsafe");
    snprintf(key, sizeof(key), "%s/node.key", dir);
    MD_CHECK(md_fips_node_key_load(dir, good, err, sizeof(err)) == 0);

    MD_CHECK(chmod(key, 0640) == 0);
    err[0] = '\0';
    MD_CHECK(md_fips_node_key_load(dir, out, err, sizeof(err)) != 0 && err[0]);
    MD_CHECK(chmod(key, 0600) == 0);

    MD_CHECK(chmod(dir, 0750) == 0);
    MD_CHECK(md_fips_node_key_load(dir, out, err, sizeof(err)) != 0);
    MD_CHECK(chmod(dir, 0700) == 0);
    MD_CHECK(md_fips_node_key_load(dir, out, err, sizeof(err)) == 0 &&
             memcmp(out, good, sizeof(good)) == 0);

    /* Wrong size. */
    FILE *f = fopen(key, "ab");
    MD_CHECK(f && fputc('x', f) != EOF && fclose(f) == 0);
    MD_CHECK(md_fips_node_key_load(dir, out, err, sizeof(err)) != 0);
    MD_CHECK(stat(key, &st) == 0 && st.st_size == MD_FIPS_NODE_KEY_LEN + 1);

    /* A symbolic link where the key should be, even to a well-formed key. */
    char elsewhere[700], linked_dir[600], linked_key[700];
    path_in(linked_dir, sizeof(linked_dir), "linked");
    snprintf(linked_key, sizeof(linked_key), "%s/node.key", linked_dir);
    path_in(elsewhere, sizeof(elsewhere), "fresh/nested/node.key");
    MD_CHECK(mkdir(linked_dir, 0700) == 0 && symlink(elsewhere, linked_key) == 0);
    MD_CHECK(md_fips_node_key_load(linked_dir, out, err, sizeof(err)) != 0);

    /* A symbolic link where the directory should be. */
    char dir_link[600], real_dir[600];
    path_in(dir_link, sizeof(dir_link), "dir-link");
    path_in(real_dir, sizeof(real_dir), "other");
    MD_CHECK(symlink(real_dir, dir_link) == 0);
    MD_CHECK(md_fips_node_key_load(dir_link, out, err, sizeof(err)) != 0);
}
#endif

/* Host and client, or two launches of one, may start at the same moment on
 * a new install: they must end up with one key, not one each. */
#define RACERS 8
typedef struct {
    const char *dir;
    uint8_t key[MD_FIPS_NODE_KEY_LEN];
    int rc;
    char err[256];
} Racer;

static void *race(void *arg) {
    Racer *r = arg;
    r->rc = md_fips_node_key_load(r->dir, r->key, r->err, sizeof(r->err));
    return NULL;
}

static void test_concurrent_first_use(void) {
    for (int round = 0; round < 8; round++) {
        char name[32], dir[600];
        snprintf(name, sizeof(name), "race-%d", round);
        path_in(dir, sizeof(dir), name);
        Racer racers[RACERS];
        pthread_t threads[RACERS];
        for (int i = 0; i < RACERS; i++) {
            racers[i] = (Racer){ .dir = dir, .rc = -1 };
            MD_CHECK(pthread_create(&threads[i], NULL, race, &racers[i]) == 0);
        }
        for (int i = 0; i < RACERS; i++) pthread_join(threads[i], NULL);
        for (int i = 0; i < RACERS; i++) {
            MD_CHECK(racers[i].rc == 0);
            if (racers[i].rc != 0) fprintf(stderr, "  racer %d: %s\n", i, racers[i].err);
            MD_CHECK(memcmp(racers[i].key, racers[0].key, MD_FIPS_NODE_KEY_LEN) == 0);
        }
    }
}

/* ── Native storage profile (md-yqcl.10) ─────────────────────── */

static bool file_key_exists(const char *dir) {
    char key[700];
    snprintf(key, sizeof(key), "%s" SEP "node.key", dir);
    FILE *f = fopen(key, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* A store that answers every call with one error, like a locked keyring. */
static int refuse_get(void *ctx, const char *k, char **out) { (void)k; (void)out; return *(int *)ctx; }
static int refuse_put(void *ctx, const char *k, const char *p) { (void)k; (void)p; return *(int *)ctx; }
static int refuse_remove(void *ctx, const char *k) { (void)k; return *(int *)ctx; }
static const MdCredentialStoreOps refuse_ops = { refuse_get, refuse_put, refuse_remove, NULL };

/* A store that has no item and cannot take one: an unlocked service whose
 * default collection is locked. */
static int empty_get(void *ctx, const char *k, char **out) { (void)ctx; (void)k; (void)out; return MD_CREDENTIAL_NOT_FOUND; }
static const MdCredentialStoreOps readonly_ops = { empty_get, refuse_put, refuse_remove, NULL };

static void native_roundtrip(MdCredentialStore *store, const char *dir_name) {
    char dir[600], err[256] = "";
    path_in(dir, sizeof(dir), dir_name);
    uint8_t first[MD_FIPS_NODE_KEY_LEN] = {0}, again[MD_FIPS_NODE_KEY_LEN] = {0},
            client[MD_FIPS_NODE_KEY_LEN] = {0}, zero[MD_FIPS_NODE_KEY_LEN] = {0};
    MdFipsNodeKeyInfo info = { .source = MD_FIPS_NODE_KEY_FILE, .store_error = 99 };
    MD_CHECK(store != NULL);
    MD_CHECK(md_credential_store_remove_secret(store, "fips-node-host") == 0);
    MD_CHECK(md_credential_store_remove_secret(store, "fips-node-client") == 0);
    MD_CHECK(md_fips_node_key_load_native(store, "host", dir, first, &info, err, sizeof(err)) == 0);
    if (err[0]) fprintf(stderr, "  native load: %s\n", err);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_SECURE_STORE && info.store_error == 0);
    MD_CHECK(memcmp(first, zero, sizeof(zero)) != 0);
    MD_CHECK(!file_key_exists(dir)); /* nothing on disk when the store has it */
    MD_CHECK(md_fips_node_key_load_native(store, "host", dir, again, &info, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(first, again, sizeof(first)) == 0);
    /* Each role is its own item. */
    MD_CHECK(md_fips_node_key_load_native(store, "client", dir, client, &info, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(first, client, sizeof(first)) != 0);
    MD_CHECK(md_fips_node_key_load_native(store, "host", dir, again, NULL, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(first, again, sizeof(first)) == 0);
    MD_CHECK(md_credential_store_remove_secret(store, "fips-node-host") == 0);
    MD_CHECK(md_credential_store_remove_secret(store, "fips-node-client") == 0);
}

static void test_native_profile(void) {
    char err[256];
    uint8_t key[MD_FIPS_NODE_KEY_LEN], other[MD_FIPS_NODE_KEY_LEN];
    MdFipsNodeKeyInfo info;

    /* Secret names can never collide with an account's public key. */
    MdCredentialStore *memory = md_credential_store_memory();
    char *payload = NULL;
    MD_CHECK(md_credential_store_put_secret(memory,
        "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798", "x") == MD_CREDENTIAL_INVALID);
    MD_CHECK(md_credential_store_put_secret(memory, "nodash", "x") == MD_CREDENTIAL_INVALID);
    MD_CHECK(md_credential_store_put_secret(memory, "Fips-Node", "x") == MD_CREDENTIAL_INVALID);
    MD_CHECK(md_credential_store_put_secret(memory, "fips-node-host", "") == MD_CREDENTIAL_INVALID);
    MD_CHECK(md_credential_store_get_secret(memory, "fips-node-host", &payload) == MD_CREDENTIAL_NOT_FOUND);
    MD_CHECK(md_credential_store_get_secret(NULL, "fips-node-host", &payload) == MD_CREDENTIAL_UNAVAILABLE);

    native_roundtrip(memory, "native-memory");
    MD_CHECK(md_fips_node_key_load_native(memory, "../host", g_root, key, &info, err, sizeof(err)) != 0);
    MD_CHECK(md_fips_node_key_load_native(memory, NULL, g_root, key, &info, err, sizeof(err)) != 0);

    /* No usable store (a headless host): the owner-only file, and it says so. */
    char dir[600];
    path_in(dir, sizeof(dir), "native-fallback");
    MD_CHECK(md_fips_node_key_load_native(NULL, "host", dir, key, &info, err, sizeof(err)) == 0);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_FILE_FALLBACK && info.store_error == MD_CREDENTIAL_UNAVAILABLE);
    MD_CHECK(file_key_exists(dir));
    int locked_error = MD_CREDENTIAL_LOCKED;
    MdCredentialStore *locked = md_credential_store_custom(&refuse_ops, &locked_error);
    MD_CHECK(md_fips_node_key_load_native(locked, "host", dir, other, &info, err, sizeof(err)) == 0);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_FILE_FALLBACK && info.store_error == MD_CREDENTIAL_LOCKED);
    MD_CHECK(memcmp(key, other, sizeof(key)) == 0); /* the same fallback identity each time */
    MdCredentialStore *readonly = md_credential_store_custom(&readonly_ops, &locked_error);
    MD_CHECK(md_fips_node_key_load_native(readonly, "host", dir, other, &info, err, sizeof(err)) == 0);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_FILE_FALLBACK && memcmp(key, other, sizeof(key)) == 0);
    MD_CHECK(file_key_exists(dir)); /* a failed move leaves the file in place */

    /* The store becomes usable later: the fallback key moves in, the node
     * keeps its identity, and the file is gone. */
    MD_CHECK(md_fips_node_key_load_native(memory, "host", dir, other, &info, err, sizeof(err)) == 0);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_SECURE_STORE && memcmp(key, other, sizeof(key)) == 0);
    MD_CHECK(!file_key_exists(dir));
    MD_CHECK(md_fips_node_key_load_native(memory, "host", dir, other, &info, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(key, other, sizeof(key)) == 0);

    /* A move that was interrupted after the store took the key leaves the
     * same key on disk: the next start with a working store removes it. */
    char leftover[600];
    uint8_t planted[MD_FIPS_NODE_KEY_LEN];
    path_in(leftover, sizeof(leftover), "native-leftover");
    MD_CHECK(md_fips_node_key_load(leftover, planted, err, sizeof(err)) == 0);
    MD_CHECK(md_credential_store_remove_secret(memory, "fips-node-client") == 0);
    MD_CHECK(md_fips_node_key_load_native(memory, "client", leftover, other, &info, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(planted, other, sizeof(planted)) == 0 && !file_key_exists(leftover));
    MD_CHECK(md_fips_node_key_load(leftover, planted, err, sizeof(err)) == 0); /* the file is gone, so this makes a new key */
    MD_CHECK(memcmp(planted, other, sizeof(planted)) != 0);
    /* That file now holds a different key (what a start without the store
     * would have made): it is that fallback's identity and is left alone. */
    MD_CHECK(md_fips_node_key_load_native(memory, "client", leftover, key, &info, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(key, other, sizeof(key)) == 0 && file_key_exists(leftover));
    MD_CHECK(md_fips_node_key_load_native(NULL, "client", leftover, key, &info, err, sizeof(err)) == 0);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_FILE_FALLBACK && memcmp(key, planted, sizeof(key)) == 0);

    /* A damaged item is an error, not a reason to mint or fall back. */
    const char *damaged[] = { "not-hex", "00", "79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798",
        "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f8179800" };
    path_in(dir, sizeof(dir), "native-damaged");
    for (unsigned i = 0; i < sizeof(damaged) / sizeof(damaged[0]); i++) {
        MD_CHECK(md_credential_store_put_secret(memory, "fips-node-host", damaged[i]) == 0);
        err[0] = '\0';
        MD_CHECK(md_fips_node_key_load_native(memory, "host", dir, other, &info, err, sizeof(err)) != 0 && err[0]);
        MD_CHECK(!file_key_exists(dir));
        MD_CHECK(md_credential_store_get_secret(memory, "fips-node-host", &payload) == 0 &&
                 payload && !strcmp(payload, damaged[i]));
        md_credential_free(payload);
        payload = NULL;
    }
    int failed_error = MD_CREDENTIAL_FAILED;
    MdCredentialStore *broken = md_credential_store_custom(&refuse_ops, &failed_error);
    MD_CHECK(md_fips_node_key_load_native(broken, "host", dir, other, &info, err, sizeof(err)) != 0);
    MD_CHECK(!file_key_exists(dir));

    /* The profile entry point: this build's profile decides. */
    path_in(dir, sizeof(dir), "profile");
    if (!md_fips_node_key_native_profile()) {
        MD_CHECK(md_fips_node_key_open("host", dir, key, &info, err, sizeof(err)) == 0);
        MD_CHECK(info.source == MD_FIPS_NODE_KEY_FILE && file_key_exists(dir));
    }
    md_credential_store_destroy(broken);
    md_credential_store_destroy(readonly);
    md_credential_store_destroy(locked);
    md_credential_store_destroy(memory);
}

#ifdef __APPLE__
#include <Security/Security.h>
#include <dirent.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
/* The real Keychain backend, against a private keychain file that is never
 * added to the user's search list (as tests/test_accounts.c does). */
static void test_keychain(void) {
    char dir[] = "/private/tmp/md-node-keychain-XXXXXX";
    char path[sizeof(dir) + sizeof("/fixture.keychain")];
    if (!mkdtemp(dir)) { MD_CHECK(false); return; }
    snprintf(path, sizeof(path), "%s/fixture.keychain", dir);
    SecKeychainRef kc = NULL;
    OSStatus status = SecKeychainCreate(path, 4, "test", false, NULL, &kc);
    MD_CHECK(status == errSecSuccess && kc);
    if (!status && kc) {
        MdCredentialStore *store = md_credential_store_keychain(path);
        native_roundtrip(store, "native-keychain");
        md_credential_store_destroy(store);
    }
    if (kc) CFRelease(kc);
    DIR *files = opendir(dir);
    struct dirent *entry;
    while (files && (entry = readdir(files))) {
        char file[600];
        if (entry->d_name[0] == '.' && (!entry->d_name[1] || !strcmp(entry->d_name, ".."))) continue;
        snprintf(file, sizeof(file), "%s/%s", dir, entry->d_name);
        unlink(file);
    }
    if (files) closedir(files);
    MD_CHECK(rmdir(dir) == 0);
}

/* An account with no default keychain gets the owner-only file, not an
 * error. Runs with HOME pointing at an empty directory (meson.build) and
 * touches the default store only after the system says there is none, so it
 * can never reach the user's login keychain. */
static void test_no_default_keychain(void) {
    SecKeychainRef kc = NULL;
    OSStatus status = SecKeychainCopyDefault(&kc);
    if (kc) CFRelease(kc);
    MD_CHECK(status == errSecNoDefaultKeychain);
    if (status != errSecNoDefaultKeychain) return;
    char dir[600];
    uint8_t key[MD_FIPS_NODE_KEY_LEN], again[MD_FIPS_NODE_KEY_LEN];
    char err[256] = "";
    MdFipsNodeKeyInfo info;
    path_in(dir, sizeof(dir), "no-default-keychain");
    MdCredentialStore *store = md_credential_store_keychain(NULL);
    MD_CHECK(md_fips_node_key_load_native(store, "host", dir, key, &info, err, sizeof(err)) == 0);
    MD_CHECK(info.source == MD_FIPS_NODE_KEY_FILE_FALLBACK && info.store_error == MD_CREDENTIAL_UNAVAILABLE);
    MD_CHECK(file_key_exists(dir));
    MD_CHECK(md_fips_node_key_load_native(store, "host", dir, again, &info, err, sizeof(err)) == 0);
    MD_CHECK(memcmp(key, again, sizeof(key)) == 0);
    md_credential_store_destroy(store);
}
#pragma clang diagnostic pop
#endif

int main(int argc, char **argv) {
    make_root();
    if (argc == 2 && !strcmp(argv[1], "--secret-service")) {
        /* Only ever against tests/test_account_keyring.py's private bus. */
        if (!getenv("MD_PRIVATE_KEYRING_FIXTURE")) { fprintf(stderr, "Private fixture required\n"); return 1; }
        MdCredentialStore *store = md_credential_store_secret_service();
        native_roundtrip(store, "native-secret-service");
        md_credential_store_destroy(store);
        return md_test_report();
    }
#ifdef __APPLE__
    if (argc == 2 && !strcmp(argv[1], "--keychain")) {
        test_keychain();
        return md_test_report();
    }
    if (argc == 2 && !strcmp(argv[1], "--no-default-keychain")) {
        test_no_default_keychain();
        return md_test_report();
    }
#endif
#ifdef _WIN32
    if (argc == 2 && !strcmp(argv[1], "--dpapi")) {
        /* The real DPAPI backend in a private directory of its own. Needs an
         * interactive logon: DPAPI has no user key in a network logon. */
        char dir[600];
        path_in(dir, sizeof(dir), "credentials");
        MdCredentialStore *store = md_credential_store_windows(dir);
        native_roundtrip(store, "native-dpapi");
        md_credential_store_destroy(store);
        return md_test_report();
    }
#endif
    MD_CHECK(g_root[0] != '\0');
    test_default_config();
    test_default_dir();
    test_create_and_reload();
#ifndef _WIN32
    test_unsafe_storage_refused();
#endif
    test_concurrent_first_use();
    test_native_profile();
    return md_test_report();
}
