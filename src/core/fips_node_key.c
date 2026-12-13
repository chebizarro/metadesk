/*
 * metadesk — fips_node_key.c
 *
 * Owner-only storage of the embedded FIPS node key. See fips_node_key.h.
 */
#include "fips_node_key.h"
#include "managed_store.h"

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#ifdef _WIN32
#include "win_private.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define KEY_FILE "node.key"

static void fail(char *err, size_t err_len, const char *fmt, ...) {
    if (!err || !err_len) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

char *md_fips_node_default_dir(const char *role) {
    if (!role || !*role || strspn(role, "abcdefghijklmnopqrstuvwxyz") != strlen(role))
        return NULL;
    char *base = md_managed_store_default_directory();
    if (!base) return NULL;
#ifdef _WIN32
    const char *sep = "\\fips-";
#else
    const char *sep = "/fips-";
#endif
    size_t size = strlen(base) + strlen(sep) + strlen(role) + 1;
    char *path = malloc(size);
    if (path) snprintf(path, size, "%s%s%s", base, sep, role);
    free(base);
    return path;
}

#ifdef _WIN32

static int read_key(MdWinDirectory *d, uint8_t key[MD_FIPS_NODE_KEY_LEN]) {
    /* Share delete access too: the publisher's rename still holds the file
     * that way for an instant after the name appears, and a reader arriving
     * then must not be turned away with a sharing violation. */
    HANDLE h = md_win_file(d, KEY_FILE, GENERIC_READ, OPEN_EXISTING,
                           FILE_SHARE_READ | FILE_SHARE_DELETE);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? 1 : -1;
    unsigned char *data = NULL;
    size_t size = 0;
    bool ok = md_win_read(h, &data, &size, MD_FIPS_NODE_KEY_LEN) &&
              size == MD_FIPS_NODE_KEY_LEN;
    CloseHandle(h);
    if (ok) memcpy(key, data, MD_FIPS_NODE_KEY_LEN);
    if (data) { OPENSSL_cleanse(data, size); free(data); }
    return ok ? 0 : -1;
}

/* The file key if one is already there; never creates anything.
 * 0: read. 1: none. -1: present but unusable. */
static int peek_file_key(const char *dir, uint8_t key[MD_FIPS_NODE_KEY_LEN]) {
    MdWinDirectory *d = md_win_directory(dir, false);
    if (!d) return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? 1 : -1;
    int rc = read_key(d, key);
    md_win_directory_close(d);
    return rc;
}

static void remove_file_key(const char *dir) {
    MdWinDirectory *d = md_win_directory(dir, false);
    if (d) { md_win_remove(d, KEY_FILE); md_win_directory_close(d); }
}

int md_fips_node_key_load(const char *dir, uint8_t key[MD_FIPS_NODE_KEY_LEN],
                          char *err, size_t err_len) {
    if (!dir || !key) { fail(err, err_len, "no node key directory"); return -1; }
    MdWinDirectory *d = md_win_directory(dir, true);
    if (!d) {
        fail(err, err_len, "%s is not a directory private to this user (error %lu)",
             dir, (unsigned long)GetLastError());
        return -1;
    }
    const char *step = "read";
    int rc = read_key(d, key);
    DWORD error = GetLastError();
    if (rc == 1) {
        /* Published whole and never replaced: of two starts at once, one
         * key wins and the other start reads it. A start that dies midway
         * leaves at most an unused temporary file. */
        uint8_t fresh[MD_FIPS_NODE_KEY_LEN];
        rc = -1;
        step = "create";
        if (RAND_bytes(fresh, sizeof(fresh)) != 1) {
            error = ERROR_GEN_FAILURE;
        } else if (md_win_create(d, KEY_FILE, fresh, sizeof(fresh))) {
            memcpy(key, fresh, sizeof(fresh));
            rc = 0;
        } else if ((error = GetLastError()) == ERROR_ALREADY_EXISTS ||
                   error == ERROR_FILE_EXISTS) {
            step = "read after losing the create";
            rc = read_key(d, key) == 0 ? 0 : -1;
            error = GetLastError();
        }
        OPENSSL_cleanse(fresh, sizeof(fresh));
    }
    md_win_directory_close(d);
    if (rc)
        fail(err, err_len, "node key in %s is unreadable, not private, or the wrong size "
             "(%s, error %lu)", dir, step, (unsigned long)error);
    return rc ? -1 : 0;
}

#else /* POSIX */

/* Create missing components owner-only, then require the final directory to
 * be ours and closed to group and others. Returns its descriptor or -1. */
static int open_private_dir(const char *dir, bool create) {
    if (dir[0] != '/') { errno = EINVAL; return -1; }
    char *copy = create ? strdup(dir) : NULL;
    if (create && !copy) return -1;
    for (char *p = copy ? copy + 1 : NULL; p; p++) {
        if (*p && *p != '/') continue;
        char saved = *p;
        *p = '\0';
        if (mkdir(copy, 0700) != 0 && errno != EEXIST) { free(copy); return -1; }
        *p = saved;
        if (!saved) break;
    }
    free(copy);
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) != 0 || st.st_uid != getuid() || (st.st_mode & 077))) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}

/* 0: read. 1: no key yet. -1: present but unusable. */
static int read_key(int dirfd, uint8_t key[MD_FIPS_NODE_KEY_LEN]) {
    /* O_NONBLOCK: a FIFO planted under the name must not hang the start.
     * The link count is not checked: publishing below passes through two
     * links, and only this user can add one in an owner-only directory. */
    int fd = openat(dirfd, KEY_FILE, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 1 : -1;
    struct stat st;
    int rc = -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
        !(st.st_mode & 077) && st.st_size == MD_FIPS_NODE_KEY_LEN &&
        read(fd, key, MD_FIPS_NODE_KEY_LEN) == MD_FIPS_NODE_KEY_LEN)
        rc = 0;
    close(fd);
    return rc;
}

/* The file key if one is already there; never creates anything.
 * 0: read. 1: none. -1: present but unusable. */
static int peek_file_key(const char *dir, uint8_t key[MD_FIPS_NODE_KEY_LEN]) {
    int dirfd = open_private_dir(dir, false);
    if (dirfd < 0) return errno == ENOENT ? 1 : -1;
    int rc = read_key(dirfd, key);
    close(dirfd);
    return rc;
}

static void remove_file_key(const char *dir) {
    int dirfd = open_private_dir(dir, false);
    if (dirfd >= 0) { unlinkat(dirfd, KEY_FILE, 0); fsync(dirfd); close(dirfd); }
}

int md_fips_node_key_load(const char *dir, uint8_t key[MD_FIPS_NODE_KEY_LEN],
                          char *err, size_t err_len) {
    if (!dir || !key) { fail(err, err_len, "no node key directory"); return -1; }
    int dirfd = open_private_dir(dir, true);
    if (dirfd < 0) {
        fail(err, err_len, "%s is not a directory private to this user (%s)",
             dir, strerror(errno));
        return -1;
    }
    int rc = read_key(dirfd, key);
    if (rc == 1) {
        /* Write the whole key under a private name, then link it into
         * place. link fails if another process got there first, and that
         * process's key is then the one both use: no reader ever sees a
         * partial file. A start that dies before the unlink leaves a spare
         * link to the same key, which is harmless. */
        uint8_t fresh[MD_FIPS_NODE_KEY_LEN], tag[8];
        char tmp[48];
        rc = -1;
        int fd = -1;
        if (RAND_bytes(fresh, sizeof(fresh)) == 1 && RAND_bytes(tag, sizeof(tag)) == 1) {
            /* Unique per attempt, so threads of one process do not collide. */
            snprintf(tmp, sizeof(tmp), KEY_FILE ".%02x%02x%02x%02x%02x%02x%02x%02x.tmp",
                     tag[0], tag[1], tag[2], tag[3], tag[4], tag[5], tag[6], tag[7]);
            fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        }
        if (fd >= 0) {
            bool ok = write(fd, fresh, sizeof(fresh)) == (ssize_t)sizeof(fresh) && fsync(fd) == 0;
            close(fd);
            if (ok && (linkat(dirfd, tmp, dirfd, KEY_FILE, 0) == 0 || errno == EEXIST)) {
                unlinkat(dirfd, tmp, 0);
                fsync(dirfd); /* the published name should outlive a crash */
                rc = read_key(dirfd, key) == 0 ? 0 : -1;
            } else {
                unlinkat(dirfd, tmp, 0);
            }
        }
        OPENSSL_cleanse(fresh, sizeof(fresh));
    }
    close(dirfd);
    if (rc) fail(err, err_len, "node key in %s is unreadable, not private, or the wrong size", dir);
    return rc ? -1 : 0;
}

#endif

/* ── Storage profiles ────────────────────────────────────────── */

bool md_fips_node_key_native_profile(void) {
#ifdef MD_STORAGE_NATIVE
    return true;
#else
    return false;
#endif
}

static bool role_name(const char *role) {
    return role && *role && strlen(role) <= 16 &&
           strspn(role, "abcdefghijklmnopqrstuvwxyz") == strlen(role);
}

static void to_hex(const uint8_t key[MD_FIPS_NODE_KEY_LEN], char hex[2 * MD_FIPS_NODE_KEY_LEN + 1]) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < MD_FIPS_NODE_KEY_LEN; i++) {
        hex[2 * i] = digits[key[i] >> 4];
        hex[2 * i + 1] = digits[key[i] & 15];
    }
    hex[2 * MD_FIPS_NODE_KEY_LEN] = '\0';
}

static bool from_hex(const char *hex, uint8_t key[MD_FIPS_NODE_KEY_LEN]) {
    if (strlen(hex) != 2 * MD_FIPS_NODE_KEY_LEN) return false;
    for (size_t i = 0; i < 2 * MD_FIPS_NODE_KEY_LEN; i++) {
        char c = hex[i];
        unsigned nibble = c >= '0' && c <= '9' ? (unsigned)(c - '0')
                        : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a') + 10u : 16u;
        if (nibble > 15u) return false;
        key[i / 2] = (uint8_t)(i % 2 ? key[i / 2] | nibble : nibble << 4);
    }
    return true;
}

/* 0: read into key. Otherwise the store's error code. */
static int stored_key(MdCredentialStore *store, const char *name, uint8_t key[MD_FIPS_NODE_KEY_LEN]) {
    char *payload = NULL;
    int rc = md_credential_store_get_secret(store, name, &payload);
    if (!rc && !from_hex(payload, key)) rc = MD_CREDENTIAL_INVALID;
    md_credential_free(payload);
    return rc;
}

int md_fips_node_key_load_native(MdCredentialStore *store, const char *role, const char *dir,
                                 uint8_t key[MD_FIPS_NODE_KEY_LEN],
                                 MdFipsNodeKeyInfo *info, char *err, size_t err_len) {
    MdFipsNodeKeyInfo local = { .source = MD_FIPS_NODE_KEY_SECURE_STORE };
    if (!info) info = &local;
    *info = local;
    if (!role_name(role) || !dir || !key) { fail(err, err_len, "no node role or key directory"); return -1; }
    char name[32];
    snprintf(name, sizeof(name), "fips-node-%s", role);

    uint8_t file_key[MD_FIPS_NODE_KEY_LEN];
    int rc = stored_key(store, name, key);
    if (rc == MD_CREDENTIAL_NOT_FOUND) {
        /* First use of the store. A key left by an earlier fallback moves
         * in, so the node keeps its identity; otherwise make one. */
        char hex[2 * MD_FIPS_NODE_KEY_LEN + 1];
        int had_file = peek_file_key(dir, file_key);
        if (had_file < 0) {
            OPENSSL_cleanse(file_key, sizeof(file_key));
            fail(err, err_len, "node key file in %s is unreadable, not private, or the wrong size", dir);
            return -1;
        }
        if (had_file == 1 && RAND_bytes(file_key, sizeof(file_key)) != 1) {
            OPENSSL_cleanse(file_key, sizeof(file_key));
            fail(err, err_len, "no random bytes for a node key");
            return -1;
        }
        to_hex(file_key, hex);
        rc = md_credential_store_put_secret(store, name, hex);
        OPENSSL_cleanse(hex, sizeof(hex));
        /* Read back what the store now holds: if another start stored a key
         * at the same moment, the later reader uses the one that stayed. */
        if (!rc) rc = stored_key(store, name, key);
    }
    if (!rc) {
        /* The store has the key. An owner-only file holding that same key
         * is a leftover of a move that did not finish (now or on an earlier
         * run): remove it. A file holding a different key is the identity
         * used while the store was out of reach, and stays for the next
         * time that happens. */
        if (peek_file_key(dir, file_key) == 0 && CRYPTO_memcmp(file_key, key, sizeof(file_key)) == 0)
            remove_file_key(dir);
        OPENSSL_cleanse(file_key, sizeof(file_key));
        return 0;
    }
    OPENSSL_cleanse(file_key, sizeof(file_key));
    if (rc == MD_CREDENTIAL_LOCKED || rc == MD_CREDENTIAL_UNAVAILABLE) {
        info->source = MD_FIPS_NODE_KEY_FILE_FALLBACK;
        info->store_error = rc;
        return md_fips_node_key_load(dir, key, err, err_len);
    }
    if (rc == MD_CREDENTIAL_INVALID || rc == MD_CREDENTIAL_AMBIGUOUS)
        fail(err, err_len, "node key in the OS secure store is unusable (%s); "
             "remove the 'Metadesk secret' item %s there to start over",
             rc == MD_CREDENTIAL_INVALID ? "malformed" : "more than one item", name);
    else
        fail(err, err_len, "the OS secure store failed while reading or saving the node key %s", name);
    return -1;
}

int md_fips_node_key_open(const char *role, const char *dir,
                          uint8_t key[MD_FIPS_NODE_KEY_LEN],
                          MdFipsNodeKeyInfo *info, char *err, size_t err_len) {
    if (!md_fips_node_key_native_profile()) {
        if (info) *info = (MdFipsNodeKeyInfo){ .source = MD_FIPS_NODE_KEY_FILE };
        return md_fips_node_key_load(dir, key, err, err_len);
    }
    MdCredentialStore *store = md_credential_store_default();
    int rc = md_fips_node_key_load_native(store, role, dir, key, info, err, err_len);
    md_credential_store_destroy(store);
    return rc;
}
