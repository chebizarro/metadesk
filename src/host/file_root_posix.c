#include "file_root.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/acl.h>
#include <sys/mount.h>
#else
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <linux/openat2.h>
#include <linux/fs.h>
#endif

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#define STAGE_PREFIX ".metadesk-stage-"
#define STAGE_NAME_SIZE (sizeof(STAGE_PREFIX) + 32)

struct FileRoot {
    bool clipboard;
    int fd;
    char path[MD_POLICY_PATH_MAX];
    struct stat identity;
    bool write;
    atomic_bool enabled, current;
};

struct FileTransfer {
    FileRoot *root;
    int parent, fd;
    struct stat identity;
    char path[HOST_FILE_PATH_MAX + 1];
    char stage[STAGE_NAME_SIZE];
};

static bool same(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool controlled_why(int fd, const struct stat *st, bool write, char *why) {
    unsigned uid = (unsigned)st->st_uid, me = (unsigned)geteuid(), mode = st->st_mode & 07777;
    if (write && uid != me)
        return file_root_refuse(why, "owner uid %u is not the host user (uid %u)", uid, me);
    if (write && (mode & 077))
        return file_root_refuse(why, "mode %04o allows group or other access; write roots need 0700", mode);
    if (!write && uid != me && uid != 0)
        return file_root_refuse(why, "owner uid %u is neither the host user (uid %u) nor root", uid, me);
    if (!write && (mode & 022))
        return file_root_refuse(why, "mode %04o lets group or other write; read roots must not", mode);
#ifdef __APPLE__
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (!acl) return errno == ENOENT || file_root_refuse(why, "cannot read its ACL: %s", strerror(errno));
    acl_entry_t entry;
    unsigned entries = 0;
    int rc;
    while ((rc = acl_get_entry(acl, entries ? ACL_NEXT_ENTRY : ACL_FIRST_ENTRY, &entry)) == 0) ++entries;
    int error = errno;
    acl_free(acl);
    /* Darwin returns 0 for an entry and -1/EINVAL at end. */
    if (error != EINVAL) return file_root_refuse(why, "cannot read its ACL: %s", strerror(error));
    return !entries || file_root_refuse(why, "it carries an ACL (%u entr%s; see ls -led)",
                                        entries, entries == 1 ? "y" : "ies");
#else
    (void)fd;
    return true;
#endif
}

static bool controlled_dir(int fd, const struct stat *st, bool write) {
    return controlled_why(fd, st, write, NULL);
}

static int beneath(int parent, const char *name, int flags) {
#ifdef __linux__
    const struct open_how how = {
        .flags = (uint64_t)flags,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV,
    };
    return (int)syscall(SYS_openat2, parent, name, &how, sizeof(how));
#else
    return openat(parent, name, flags);
#endif
}

static bool local_fs(int fd, char *why) {
    struct statfs fs;
    if (fstatfs(fd, &fs)) return file_root_refuse(why, "cannot read its filesystem: %s", strerror(errno));
#ifdef __APPLE__
    if ((fs.f_flags & MNT_LOCAL) &&
        (!strcmp(fs.f_fstypename, "apfs") || !strcmp(fs.f_fstypename, "hfs"))) return true;
    return file_root_refuse(why, "filesystem '%s'%s is not local APFS or HFS+", fs.f_fstypename,
                            fs.f_flags & MNT_LOCAL ? "" : " (not local)");
#else
    switch ((unsigned long)fs.f_type) {
    case 0xef53:       /* ext family */
    case 0x58465342:   /* XFS */
    case 0x9123683e:   /* Btrfs */
    case 0x1021994:    /* tmpfs */
        return true;
    default:
        return file_root_refuse(why, "filesystem type 0x%lx is not ext2/3/4, XFS, Btrfs or tmpfs",
                                (unsigned long)fs.f_type);
    }
#endif
}

static void component_refused(int parent, const char *name, int error, char *why) {
    struct stat st;
    if (!fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode))
        file_root_refuse(why, "path component '%s' is a symbolic link", name);
    else if (error == ENOTDIR || (!fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) && !S_ISDIR(st.st_mode)))
        file_root_refuse(why, "path component '%s' is not a directory", name);
    else
        file_root_refuse(why, "cannot open path component '%s': %s", name, strerror(error));
}

/* Config paths are trusted, but aliases through symlink ancestors undermine
 * direction/config separation. Pin using no-follow on every component. */
static int pin_absolute(const char *path, char *why) {
    if (path[0] != '/' || strlen(path) >= MD_POLICY_PATH_MAX) {
        file_root_refuse(why, "path is not absolute or is longer than %d bytes", MD_POLICY_PATH_MAX - 1);
        return -1;
    }
    if (!path[1]) return open("/", DIR_FLAGS);
    char copy[MD_POLICY_PATH_MAX];
    strcpy(copy, path + 1);
    int fd = open("/", DIR_FLAGS);
    char *part = copy;
    while (fd >= 0) {
        char *slash = strchr(part, '/');
        if (slash) *slash = 0;
        int next = -1;
        if (!*part || !strcmp(part, ".") || !strcmp(part, ".."))
            file_root_refuse(why, "path has an empty, '.' or '..' component");
        else if ((next = openat(fd, part, DIR_FLAGS)) < 0)
            component_refused(fd, part, errno, why);
        close(fd);
        fd = next;
        if (!slash) break;
        part = slash + 1;
    }
    return fd;
}

static FileRoot *pin_root(const char *path, HostFileDirection dir, bool clipboard, char *why) {
    if (!clipboard && !strcmp(path, "/")) {
        file_root_refuse(why, "the filesystem root / cannot be a file root");
        return NULL;
    }
    FileRoot *r = calloc(1, sizeof(*r));
    if (!r) {
        file_root_refuse(why, "out of memory");
        return NULL;
    }
    r->write = dir == HOST_FILE_WRITE;
    r->clipboard = clipboard;
    r->fd = pin_absolute(path, why);
    bool ok = r->fd >= 0;
    if (ok && fstat(r->fd, &r->identity))
        ok = file_root_refuse(why, "cannot stat it: %s", strerror(errno));
    ok = ok && local_fs(r->fd, why) &&
        (clipboard || controlled_why(r->fd, &r->identity, r->write, why));
    if (ok && r->write && flock(r->fd, LOCK_EX | LOCK_NB))
        ok = errno == EWOULDBLOCK ?
            file_root_refuse(why, "another process (a second host or desktop profile) holds its lock") :
            file_root_refuse(why, "cannot lock it: %s", strerror(errno));
    int probe = ok ? beneath(r->fd, ".", DIR_FLAGS) : -1;
    if (ok && probe < 0)
        file_root_refuse(why, "cannot reopen it beneath itself: %s", strerror(errno));
    if (probe < 0) { file_root_close(r); return NULL; }
    close(probe);
    strcpy(r->path, path);
    atomic_init(&r->enabled, true);
    atomic_init(&r->current, true);
    return r;
}

FileRoot *file_root_pin(const char *path, HostFileDirection dir, char *why) {
    return pin_root(path, dir, false, why);
}
FileRoot *file_root_pin_clipboard(const char *path) {
    return pin_root(path, HOST_FILE_READ, true, NULL);
}

void file_root_close(FileRoot *r) {
    if (!r) return;
    if (r->fd >= 0) close(r->fd);
    free(r);
}

bool file_root_eligible(const FileRoot *r) {
    return r && atomic_load(&r->enabled);
}

bool file_root_ready(const FileRoot *r) {
    return file_root_eligible(r) && atomic_load(&r->current);
}

static bool root_current_why(FileRoot *r, char *why) {
    struct stat st, pinned;
    if (!file_root_eligible(r)) return file_root_refuse(why, "it was disabled after pinning");
    /* Resolve without symlinks all the way from /. A matching device/inode
     * must still be held by the original fd, which prevents inode reuse.
     * Never use the check fd (or a substitute directory) for transfer I/O. */
    int check = pin_absolute(r->path, why);
    bool ok = check >= 0;
    if (ok && (fstat(check, &st) || !same(&st, &r->identity) ||
               fstat(r->fd, &pinned) || !same(&pinned, &r->identity)))
        ok = file_root_refuse(why, "its path now names a different directory than the one pinned");
    if (ok && !r->clipboard)
        ok = controlled_why(r->fd, &pinned, r->write, why);
    if (check >= 0) close(check);
    atomic_store(&r->current, ok);
    return ok;
}

static bool root_current(FileRoot *r) {
    return root_current_why(r, NULL);
}

static bool ancestor(const FileRoot *a, const FileRoot *b) {
    int fd = fcntl(b->fd, F_DUPFD_CLOEXEC, 0);
    bool overlap = true; /* unreadable ancestry: fail closed */
    while (fd >= 0) {
        struct stat st, parent;
        if (fstat(fd, &st) || same(&a->identity, &st)) break;
        int next = openat(fd, "..", DIR_FLAGS);
        close(fd);
        fd = next;
        if (fd < 0 || fstat(fd, &parent)) break;
        if (same(&st, &parent)) { overlap = false; break; }
    }
    if (fd >= 0) close(fd);
    return overlap;
}

bool file_root_overlap(FileRoot *a, FileRoot *b) {
    return a && b && (ancestor(a, b) || ancestor(b, a));
}

static bool stage_name(const char *name) {
    size_t prefix = sizeof(STAGE_PREFIX) - 1;
    return !strncmp(name, STAGE_PREFIX, prefix) && strlen(name + prefix) == 32 &&
        strspn(name + prefix, "0123456789abcdef") == 32;
}

static bool owned_stage(const struct stat *st, dev_t device) {
    return st->st_dev == device && S_ISREG(st->st_mode) && st->st_nlink == 1 &&
        st->st_uid == geteuid() && !(st->st_mode & 07177); /* includes crash before fchmod */
}

static int rename_exclusive(int parent, const char *from, const char *to) {
#ifdef __APPLE__
    return renameatx_np(parent, from, parent, to, RENAME_EXCL);
#else
    return (int)syscall(SYS_renameat2, parent, from, parent, to, RENAME_NOREPLACE);
#endif
}

static int make_stage(int parent, const char *name) {
    return openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
}

/* Staging is in the actual destination directory, including nested drops.
 * Walk only owner-private directories, on the pinned volume, bounded to the
 * accepted path depth. Never unlink directories or anything outside our
 * reserved namespace. A per-root flock also excludes other desktop sessions. */
static bool recover_dir(int parent, dev_t device, unsigned depth) {
    int fd = beneath(parent, ".", DIR_FLAGS);
    if (fd < 0) return false;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return false; }
    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { ok = ok && !errno; break; }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno != ENOENT) ok = false;
            continue;
        }
        if (st.st_dev != device) continue;
        if (stage_name(name) && owned_stage(&st, device)) {
            ok = unlinkat(fd, name, 0) == 0 && ok;
        } else if (S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077) &&
                   depth + 1 < HOST_FILE_DEPTH_MAX) {
            int child = beneath(fd, name, DIR_FLAGS);
            if (child < 0) {
                if (errno != ENOENT && errno != EXDEV) ok = false;
                continue;
            }
            struct stat opened;
            if (fstat(child, &opened) || !same(&st, &opened)) ok = false;
            else if (controlled_dir(child, &opened, true))
                ok = recover_dir(child, device, depth + 1) && ok;
            close(child);
        }
    }
    closedir(dir);
    return ok;
}

#ifdef __APPLE__
#define EXCLUSIVE_RENAME "renameatx_np RENAME_EXCL"
#else
#define EXCLUSIVE_RENAME "renameat2 RENAME_NOREPLACE"
#endif

bool file_root_recover(FileRoot *r, char *why) {
    if (!r->write) return file_root_refuse(why, "it is not a write root");
    if (!root_current_why(r, why)) return false;
    if (!recover_dir(r->fd, r->identity.st_dev, 0))
        return file_root_refuse(why, "leftover " STAGE_PREFIX "* files could not be removed");
    /* Qualify the native primitive on this filesystem. No replacing fallback. */
    unsigned char random[16];
    char a[STAGE_NAME_SIZE], b[STAGE_NAME_SIZE];
    if (RAND_bytes(random, sizeof(random)) != 1) return file_root_refuse(why, "the random source failed");
    strcpy(a, STAGE_PREFIX);
    for (size_t i = 0; i < sizeof(random); ++i)
        snprintf(a + sizeof(STAGE_PREFIX) - 1 + 2*i, 3, "%02x", random[i]);
    strcpy(b, a);
    b[sizeof(b)-2] = a[sizeof(a)-2] == '0' ? '1' : '0';
    int first = make_stage(r->fd, a);
    if (first < 0) return file_root_refuse(why, "cannot create a staging file in it: %s", strerror(errno));
    int second = make_stage(r->fd, b);
    bool ok = false;
    if (second < 0) {
        file_root_refuse(why, "cannot create a staging file in it: %s", strerror(errno));
    } else {
        if (fchmod(first, 0600) || fchmod(second, 0600)) {
            file_root_refuse(why, "cannot set staging file mode 0600: %s", strerror(errno));
        } else if (rename_exclusive(r->fd, a, b) == 0) {
            file_root_refuse(why, "exclusive rename (" EXCLUSIVE_RENAME ") replaced an existing file");
        } else {
            ok = errno == EEXIST ||
                file_root_refuse(why, "exclusive rename (" EXCLUSIVE_RENAME ") is unsupported: %s", strerror(errno));
        }
        close(second);
        if (unlinkat(r->fd, b, 0))
            ok = file_root_refuse(why, "cannot remove a staging file: %s", strerror(errno));
    }
    close(first);
    if (ok && rename_exclusive(r->fd, a, b) == 0) {
        if (!unlinkat(r->fd, b, 0)) return true;
        return file_root_refuse(why, "cannot remove a staging file: %s", strerror(errno));
    }
    if (ok) file_root_refuse(why, "exclusive rename (" EXCLUSIVE_RENAME ") failed: %s", strerror(errno));
    unlinkat(r->fd, a, 0);
    return false;
}

static const char *leaf(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int walk_parent(FileRoot *root, const char *path) {
    if (!root_current(root)) return -1;
    char copy[HOST_FILE_PATH_MAX + 1];
    strcpy(copy, path);
    int parent = fcntl(root->fd, F_DUPFD_CLOEXEC, 0);
    char *part = copy, *slash;
    while (parent >= 0 && (slash = strchr(part, '/'))) {
        *slash = 0;
        int next = beneath(parent, part, DIR_FLAGS);
        close(parent);
        parent = next;
        if (parent < 0) break;
        struct stat st;
        if (fstat(parent, &st) || st.st_dev != root->identity.st_dev ||
            !controlled_dir(parent, &st, root->write)) {
            close(parent);
            return -1;
        }
        part = slash + 1;
    }
    return parent;
}

static bool parent_current(FileTransfer *f) {
    int parent = walk_parent(f->root, f->path);
    if (parent < 0) return false;
    struct stat a, b;
    bool ok = fstat(parent, &a) == 0 && fstat(f->parent, &b) == 0 && same(&a, &b);
    close(parent);
    return ok;
}

static bool regular(const struct stat *st, FileRoot *r) {
    return S_ISREG(st->st_mode) && st->st_dev == r->identity.st_dev && st->st_nlink == 1;
}

MdMcpCode file_root_open(FileRoot *r, const char *path, const char *token,
                         FileTransfer **out, uint64_t *size) {
    FileTransfer *f = calloc(1, sizeof(*f));
    if (!f) return MD_MCP_IO_ERROR;
    f->root = r;
    f->fd = -1;
    strcpy(f->path, path);
    f->parent = walk_parent(r, path);
    MdMcpCode code = file_root_ready(r) ? MD_MCP_DENIED : MD_MCP_UNAVAILABLE;
    if (f->parent < 0) goto fail;
    if (!FILE_HOOK(FILE_TEST_PARENT)) { code = MD_MCP_IO_ERROR; goto fail; }
    if (!parent_current(f)) goto fail;
    struct stat st;
    const char *name = leaf(path);
    int found = fstatat(f->parent, name, &st, AT_SYMLINK_NOFOLLOW);
    if (r->write) {
        if (!found) { code = MD_MCP_NAME_EXISTS; goto fail; }
        if (errno != ENOENT) goto fail;
        char stage[STAGE_NAME_SIZE];
        snprintf(stage, sizeof(stage), STAGE_PREFIX "%s", token);
        f->fd = make_stage(f->parent, stage);
        if (f->fd < 0) { code = MD_MCP_IO_ERROR; goto fail; }
        strcpy(f->stage, stage);
        if (fchmod(f->fd, 0600) || !FILE_HOOK(FILE_TEST_STAGED)) {
            *out = f; /* worker owns cleanup and keeps the reservation on failure */
            return MD_MCP_IO_ERROR;
        }
    } else {
        if (found) { if (errno == ENOENT) code = MD_MCP_NOT_FOUND; goto fail; }
        if (!regular(&st, r)) goto fail;
        f->fd = beneath(f->parent, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (f->fd < 0 || fstat(f->fd, &f->identity) || !same(&st, &f->identity) ||
            !regular(&f->identity, r) || f->identity.st_size < 0 || !parent_current(f)) goto fail;
        *size = (uint64_t)f->identity.st_size;
    }
    *out = f;
    return MD_MCP_OK;
fail:
    file_root_dispose(f);
    return file_root_ready(r) ? code : MD_MCP_UNAVAILABLE;
}

#ifdef __APPLE__
#define MTIME st_mtimespec
#define CTIME st_ctimespec
#else
#define MTIME st_mtim
#define CTIME st_ctim
#endif

static bool equal_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static bool unchanged(FileTransfer *f) {
    struct stat st;
    return root_current(f->root) && !fstat(f->fd, &st) && regular(&st, f->root) &&
        same(&f->identity, &st) && st.st_size == f->identity.st_size &&
        equal_time(st.MTIME, f->identity.MTIME) && equal_time(st.CTIME, f->identity.CTIME);
}

MdMcpCode file_root_read(FileTransfer *f, uint64_t offset, void *data, size_t n) {
    if (!unchanged(f)) return MD_MCP_SOURCE_LOST;
    if (!FILE_HOOK(FILE_TEST_READ_CHECKED)) return MD_MCP_IO_ERROR;
    size_t done = 0;
    while (done < n) {
        ssize_t count = pread(f->fd, (char *)data + done, n-done, (off_t)(offset+done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count == 0 ? MD_MCP_SOURCE_LOST : MD_MCP_IO_ERROR;
        done += (size_t)count;
    }
    return unchanged(f) ? MD_MCP_OK : MD_MCP_SOURCE_LOST;
}

MdMcpCode file_root_append(FileTransfer *f, uint64_t offset, const void *data, size_t n) {
    if (!root_current(f->root)) return MD_MCP_UNAVAILABLE;
    size_t done = 0;
    while (done < n) {
        ssize_t count = pwrite(f->fd, (const char *)data + done, n-done, (off_t)(offset+done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return MD_MCP_IO_ERROR;
        done += (size_t)count;
    }
    return MD_MCP_OK;
}

MdMcpCode file_root_prepare(FileTransfer *f) {
    if (fsync(f->fd)) return MD_MCP_IO_ERROR;
    struct stat entry, opened;
    if (!FILE_HOOK(FILE_TEST_PUBLISHING)) return MD_MCP_IO_ERROR;
    if (!parent_current(f) || fstat(f->fd, &opened) ||
        fstatat(f->parent, f->stage, &entry, AT_SYMLINK_NOFOLLOW) ||
        !same(&entry, &opened) || !owned_stage(&entry, f->root->identity.st_dev) ||
        (entry.st_mode & 07777) != 0600)
        return MD_MCP_SOURCE_LOST;
    return MD_MCP_OK;
}

MdMcpCode file_root_preflight(FileTransfer *f) {
    struct stat st;
    if (!parent_current(f)) return MD_MCP_SOURCE_LOST;
    if (!fstatat(f->parent, leaf(f->path), &st, AT_SYMLINK_NOFOLLOW))
        return MD_MCP_NAME_EXISTS;
    return errno == ENOENT ? MD_MCP_OK : MD_MCP_IO_ERROR;
}

MdMcpCode file_root_publish(FileTransfer *f) {
    if (!FILE_HOOK(FILE_TEST_CLAIMED)) return MD_MCP_IO_ERROR;
    if (rename_exclusive(f->parent, f->stage, leaf(f->path))) {
        if (errno == EEXIST) return MD_MCP_NAME_EXISTS;
        if (errno == ENOSYS || errno == ENOTSUP || errno == EINVAL)
            atomic_store(&f->root->enabled, false);
        return MD_MCP_IO_ERROR;
    }
    f->stage[0] = 0;
    return MD_MCP_OK;
}

MdMcpCode file_root_sync_dir(FileTransfer *f) {
    if (!FILE_HOOK(FILE_TEST_PUBLISHED)) return MD_MCP_IO_ERROR;
    if (fsync(f->parent) && errno != EINVAL && errno != ENOTSUP) return MD_MCP_IO_ERROR;
    return MD_MCP_OK;
}

bool file_root_dispose(FileTransfer *f) {
    if (!f) return true;
    bool ok = true;
    if (f->stage[0]) {
        struct stat entry, opened;
        if (fstatat(f->parent, f->stage, &entry, AT_SYMLINK_NOFOLLOW)) ok = errno == ENOENT;
        else ok = !fstat(f->fd, &opened) && same(&entry, &opened) &&
            unlinkat(f->parent, f->stage, 0) == 0;
        if (!ok) atomic_store(&f->root->enabled, false);
    }
    if (f->fd >= 0) close(f->fd);
    if (f->parent >= 0) close(f->parent);
    free(f);
    return ok;
}
