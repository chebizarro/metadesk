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
static int open_private_dir(const char *dir) {
    if (dir[0] != '/') { errno = EINVAL; return -1; }
    char *copy = strdup(dir);
    if (!copy) return -1;
    for (char *p = copy + 1;; p++) {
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

int md_fips_node_key_load(const char *dir, uint8_t key[MD_FIPS_NODE_KEY_LEN],
                          char *err, size_t err_len) {
    if (!dir || !key) { fail(err, err_len, "no node key directory"); return -1; }
    int dirfd = open_private_dir(dir);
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
