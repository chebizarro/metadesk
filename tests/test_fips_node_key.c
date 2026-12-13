/*
 * metadesk — test_fips_node_key.c
 *
 * The embedded FIPS node's own key (md-yqcl.7): created once, owner-only,
 * stable across loads, and refused rather than replaced when its storage is
 * not private.
 */
#include "fips_node_key.h"
#include "md_test.h"

#include <pthread.h>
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

int main(void) {
    make_root();
    MD_CHECK(g_root[0] != '\0');
    test_default_dir();
    test_create_and_reload();
#ifndef _WIN32
    test_unsafe_storage_refused();
#endif
    test_concurrent_first_use();
    return md_test_report();
}
