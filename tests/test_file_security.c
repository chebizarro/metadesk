/* Robustness regression for HostFiles and its native root backends.
 *
 * Every case runs against real temporary roots inside a sentinel tree and
 * compares a full no-follow snapshot of that tree (names, types, identities,
 * link counts, sizes and content hashes) before and after. A malformed or
 * refused transfer must leave the tree unchanged, identity for identity; an
 * accepted upload may add exactly its own destination entry and nothing
 * else. Races use the backends' deterministic test barriers, never sleeps.
 * The generated-path loop uses a fixed seed and a fixed iteration count. */
#include "../src/host/file_root.h"
#include "md_test.h"
#include "md_time.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "host_files_win_fixture.h"
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int FixtureDir;
#endif

HostFileResult host_files_test_wait(HostFiles *, const HostOperationOwner *, HostFileDirection,
                                    const char *);

#define GENERATED_CASES 1500u
#define SEED UINT64_C(0x6d642d7733342e31) /* "md-w34.1" */

static const HostOperationOwner owner = {
    .kind = HOST_OWNER_HTTP, .generation = 7, .id.http_peer = "fuzzer",
};
static const HostOperationOwner viewer = {
    .kind = HOST_OWNER_VIEWER, .generation = 7,
    .id.viewer = { .session = "binding", .peer = "fuzzer-viewer" },
};

typedef struct { atomic_bool valid; atomic_int refs; } Lease;
static Lease auth = { .valid = true };
static bool valid(void *p) { return atomic_load(&((Lease *)p)->valid); }
static void retain(void *p) { atomic_fetch_add(&((Lease *)p)->refs, 1); }
static void release(void *p) { atomic_fetch_sub(&((Lease *)p)->refs, 1); }
static HostFileLease lease(Lease *l) { return (HostFileLease){l, valid, retain, release}; }

/* Sentinel layout: base/{canary, export/, drop/, outside/}. */
static FixtureDir base, rd, wr, nested, outside;
static char base_path[1024];

/* ---- deterministic barrier (same contract as test_host_files.c) ---- */

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    FileTestPoint point;
    bool armed, entered, resume, success;
} barrier = { .mu = PTHREAD_MUTEX_INITIALIZER };

static bool hook(FileTestPoint point) {
    pthread_mutex_lock(&barrier.mu);
    bool ok = true;
    if (barrier.armed && barrier.point == point) {
        barrier.entered = true;
        pthread_cond_broadcast(&barrier.cv);
        while (!barrier.resume) pthread_cond_wait(&barrier.cv, &barrier.mu);
        ok = barrier.success;
        barrier.armed = false;
    }
    pthread_mutex_unlock(&barrier.mu);
    return ok;
}

static void arm(FileTestPoint point) {
    pthread_mutex_lock(&barrier.mu);
    MD_CHECK(!barrier.armed);
    barrier.point = point;
    barrier.armed = true;
    barrier.entered = barrier.resume = false;
    pthread_mutex_unlock(&barrier.mu);
}

static void entered(void) {
    pthread_mutex_lock(&barrier.mu);
    uint64_t deadline = md_monotonic_ns() + 5000000000ull;
    while (!barrier.entered)
        if (md_cond_timedwait_until(&barrier.cv, &barrier.mu, deadline)) {
            MD_CHECK(!"barrier not reached");
            break;
        }
    pthread_mutex_unlock(&barrier.mu);
}

static void resume(bool success) {
    pthread_mutex_lock(&barrier.mu);
    barrier.success = success;
    barrier.resume = true;
    pthread_cond_broadcast(&barrier.cv);
    pthread_mutex_unlock(&barrier.mu);
}

/* ---- sentinel snapshot ---- */

typedef struct { char *buf; size_t len, cap; } Text;

static void text_add(Text *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { MD_CHECK(n >= 0); return; }
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap : 1024;
        while (cap < t->len + (size_t)n + 1) cap *= 2;
        char *grown = realloc(t->buf, cap);
        if (!grown) { MD_CHECK(grown); return; }
        t->buf = grown;
        t->cap = cap;
    }
    va_start(ap, fmt);
    vsnprintf(t->buf + t->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    t->len += (size_t)n;
}

static uint64_t fnv(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h;
}

static int compare_strings(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

typedef struct { char **items; size_t count, cap; } Names;

static void names_add(Names *n, const char *name) {
    if (n->count == n->cap) {
        n->cap = n->cap ? n->cap * 2 : 16;
        char **grown = realloc(n->items, n->cap * sizeof(*n->items));
        if (!grown) abort();
        n->items = grown;
    }
    n->items[n->count++] = strdup(name);
}

static void names_free(Names *n) {
    for (size_t i = 0; i < n->count; ++i) free(n->items[i]);
    free(n->items);
}

#ifdef _WIN32
static void walk(const char *dir, const char *prefix, Text *out) {
    char pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAA entry;
    Names names = {0};
    HANDLE scan = FindFirstFileA(fixture_path(dir, "*", pattern), &entry);
    MD_CHECK(scan != INVALID_HANDLE_VALUE);
    if (scan == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(entry.cFileName, ".") && strcmp(entry.cFileName, ".."))
            names_add(&names, entry.cFileName);
    } while (FindNextFileA(scan, &entry));
    FindClose(scan);
    qsort(names.items, names.count, sizeof(*names.items), compare_strings);
    for (size_t i = 0; i < names.count; ++i) {
        fixture_path(dir, names.items[i], path);
        HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        BY_HANDLE_FILE_INFORMATION id = {0};
        MD_CHECK(h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &id));
        char type = (id.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 'l' :
                    (id.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 'd' : 'f';
        uint64_t size = ((uint64_t)id.nFileSizeHigh << 32) | id.nFileSizeLow;
        uint64_t hash = UINT64_C(0xcbf29ce484222325);
        if (type == 'f') {
            char buf[4096];
            DWORD n;
            while (ReadFile(h, buf, sizeof(buf), &n, NULL) && n) hash = fnv(hash, buf, n);
        }
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        text_add(out, "%s%s\t%c\t%08lx%08lx\t%lu\t%llu\t%016llx\n", prefix, names.items[i], type,
                 (unsigned long)id.nFileIndexHigh, (unsigned long)id.nFileIndexLow,
                 (unsigned long)(type == 'd' ? 0 : id.nNumberOfLinks),
                 (unsigned long long)(type == 'd' ? 0 : size), (unsigned long long)hash);
        if (type == 'd') {
            char child[MAX_PATH];
            snprintf(child, sizeof(child), "%s%s/", prefix, names.items[i]);
            walk(path, child, out);
        }
    }
    names_free(&names);
}
#else
static void walk(int dir, const char *prefix, Text *out) {
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *scan = fd >= 0 ? fdopendir(fd) : NULL;
    MD_CHECK(scan);
    if (!scan) return;
    Names names = {0};
    struct dirent *e;
    while ((e = readdir(scan)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names_add(&names, e->d_name);
    closedir(scan);
    qsort(names.items, names.count, sizeof(*names.items), compare_strings);
    for (size_t i = 0; i < names.count; ++i) {
        const char *name = names.items[i];
        struct stat st;
        MD_CHECK(fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0);
        uint64_t hash = UINT64_C(0xcbf29ce484222325);
        char type = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : S_ISREG(st.st_mode) ? 'f' : 'o';
        if (type == 'f') {
            int file = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            char buf[4096];
            ssize_t n;
            if (file >= 0) {
                while ((n = read(file, buf, sizeof(buf))) > 0) hash = fnv(hash, buf, (size_t)n);
                close(file);
            } else hash = 0;
        } else if (type == 'l') {
            char target[1024];
            ssize_t n = readlinkat(dir, name, target, sizeof(target));
            MD_CHECK(n >= 0);
            if (n > 0) hash = fnv(hash, target, (size_t)n);
        }
        text_add(out, "%s%s\t%c\t%llu\t%o\t%lu\t%lld\t%016llx\n", prefix, name, type,
                 (unsigned long long)st.st_ino, (unsigned)(st.st_mode & 07777),
                 (unsigned long)(type == 'd' ? 0 : st.st_nlink),
                 (long long)(type == 'd' ? 0 : st.st_size), (unsigned long long)hash);
        if (type == 'd') {
            int child = openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            MD_CHECK(child >= 0);
            if (child >= 0) {
                char deeper[1024];
                snprintf(deeper, sizeof(deeper), "%s%s/", prefix, name);
                walk(child, deeper, out);
                close(child);
            }
        }
    }
    names_free(&names);
}
#endif

static char *snapshot(void) {
    Text t = {0};
    text_add(&t, "%s", "");
    walk(base, "", &t);
    return t.buf;
}

static bool same_tree(const char *before, const char *label) {
    char *after = snapshot();
    bool same = before && after && !strcmp(before, after);
    if (!same) fprintf(stderr, "  sentinel tree changed after %s\n--- before\n%s--- after\n%s",
                       label, before ? before : "", after ? after : "");
    free(after);
    return same;
}

static size_t split(char *text, char ***out) {
    size_t n = 0, cap = 0;
    char **lines = NULL;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **grown = realloc(lines, cap * sizeof(*lines));
            if (!grown) abort();
            lines = grown;
        }
        lines[n++] = line;
    }
    if (n) qsort(lines, n, sizeof(*lines), compare_strings);
    *out = lines;
    return n;
}

/* The tree equals before plus exactly one new regular file at path
 * (relative to base); every pre-existing entry keeps identity and bytes. */
static bool tree_added(const char *before, const char *path, const char *label) {
    char *after = snapshot(), *copy = strdup(before);
    char **old, **now;
    size_t old_n = split(copy, &old), now_n = split(after, &now);
    size_t i = 0, j = 0, added = 0, len = strlen(path);
    bool ok = now_n == old_n + 1;
    while (ok && j < now_n) {
        if (i < old_n && !strcmp(old[i], now[j])) { ++i; ++j; continue; }
        ok = !strncmp(now[j], path, len) && now[j][len] == '\t' && now[j][len + 1] == 'f' && !added++;
        ++j;
    }
    ok = ok && i == old_n && added == 1;
    if (!ok) fprintf(stderr, "  expected only %s to be added after %s\n--- before\n%s", path, label, before);
    free(old);
    free(now);
    free(copy);
    free(after);
    return ok;
}

/* ---- fixture helpers ---- */

typedef struct { uint64_t a, b; } Identity;

#ifdef _WIN32
static void remove_file(FixtureDir dir, const char *name) {
    char path[MAX_PATH];
    MD_CHECK(DeleteFileA(fixture_path(dir, name, path)));
}

static void plant_link(FixtureDir dir, const char *name) {
    char path[MAX_PATH], target[MAX_PATH];
    junction(fixture_path(dir, name, path), fixture_path(base, "outside", target));
}

static void plant_dir(FixtureDir dir, const char *name) {
    char path[MAX_PATH];
    make_dir(fixture_path(dir, name, path), true);
}

static void remove_entry(FixtureDir dir, const char *name) {
    char path[MAX_PATH];
    fixture_path(dir, name, path);
    DWORD a = GetFileAttributesA(path);
    MD_CHECK(a != INVALID_FILE_ATTRIBUTES);
    if (a & FILE_ATTRIBUTE_DIRECTORY) MD_CHECK(RemoveDirectoryA(path));
    else MD_CHECK(DeleteFileA(path));
}

static bool move_entry(FixtureDir from, const char *a, FixtureDir to, const char *b) {
    return move_dir(from, a, to, b);
}

static bool hard_link(FixtureDir from, const char *a, FixtureDir to, const char *b) {
    char x[MAX_PATH], y[MAX_PATH];
    return CreateHardLinkA(fixture_path(to, b, y), fixture_path(from, a, x), NULL);
}

static Identity identity(FixtureDir dir, const char *name) {
    char path[MAX_PATH];
    HANDLE h = CreateFileA(fixture_path(dir, name, path), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    BY_HANDLE_FILE_INFORMATION id = {0};
    MD_CHECK(h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &id));
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return (Identity){id.dwVolumeSerialNumber, ((uint64_t)id.nFileIndexHigh << 32) | id.nFileIndexLow};
}

static void expect_content(FixtureDir dir, const char *name, const char *value) {
    expect_text(dir, name, value);
}
#else
static void make_file(int parent, const char *name, const char *value, mode_t mode) {
    int fd = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    MD_CHECK(fd >= 0 && fchmod(fd, mode) == 0);
    MD_CHECK(write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    MD_CHECK(close(fd) == 0);
}

static bool exists(int dir, const char *name) {
    struct stat st;
    return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

static void remove_file(int dir, const char *name) { MD_CHECK(unlinkat(dir, name, 0) == 0); }

static void plant_link(int dir, const char *name) {
    char target[1100];
    snprintf(target, sizeof(target), "%s/outside/secret", base_path);
    MD_CHECK(symlinkat(target, dir, name) == 0);
}

static void plant_dir(int dir, const char *name) { MD_CHECK(mkdirat(dir, name, 0700) == 0); }

static void remove_entry(int dir, const char *name) {
    struct stat st;
    MD_CHECK(fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0);
    MD_CHECK(unlinkat(dir, name, S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0) == 0);
}

static bool move_entry(int from, const char *a, int to, const char *b) {
    return renameat(from, a, to, b) == 0;
}

static bool hard_link(int from, const char *a, int to, const char *b) {
    return linkat(from, a, to, b, 0) == 0;
}

static Identity identity(int dir, const char *name) {
    struct stat st = {0};
    MD_CHECK(fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0);
    return (Identity){(uint64_t)st.st_dev, (uint64_t)st.st_ino};
}

static void expect_content(int dir, const char *name, const char *value) {
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    char buf[64];
    ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf)) : -1;
    MD_CHECK(n == (ssize_t)strlen(value) && !memcmp(buf, value, strlen(value)));
    if (fd >= 0) close(fd);
}
#endif

static bool same_identity(Identity a, Identity b) { return a.a == b.a && a.b == b.b; }

/* ---- service helpers ---- */

static HostFileResult begin_as(HostFiles *f, const HostOperationOwner *o, Lease *l, HostFileDirection d,
                               const char *root, const char *path, size_t n, uint64_t size) {
    HostFileSpec spec = {d, root, path, n, size, false, NULL};
    return host_files_begin(f, o, lease(l), &spec);
}

static HostFileResult begin_n(HostFiles *f, HostFileDirection d, const char *root,
                              const char *path, size_t n, uint64_t size) {
    return begin_as(f, &owner, &auth, d, root, path, n, size);
}

static HostFileResult begin(HostFiles *f, HostFileDirection d, const char *path, uint64_t size) {
    return begin_n(f, d, d == HOST_FILE_READ ? "export" : "drop", path, strlen(path), size);
}

static HostFileResult wait_for(HostFiles *f, HostFileDirection d, const char *handle) {
    return host_files_test_wait(f, &owner, d, handle);
}

static HostFileResult opened(HostFiles *f, HostFileDirection d, const char *path, uint64_t size) {
    HostFileResult r = begin(f, d, path, size);
    MD_CHECK(r.state == HOST_FILE_PENDING);
    return wait_for(f, d, r.handle);
}

static void close_handle(HostFiles *f, HostFileDirection d, const char *handle) {
    HostFileResult r = host_files_cancel(f, &owner, d, handle);
    host_file_result_clear(&r);
    r = wait_for(f, d, handle);
    MD_CHECK(r.state == HOST_FILE_CLOSED && !r.published);
    host_file_result_clear(&r);
}

static HostFileResult write_wait(HostFiles *f, const char *h, uint64_t offset, const void *p, size_t n) {
    HostFileResult r = host_files_write(f, &owner, h, offset, p, n);
    if (r.state != HOST_FILE_PENDING) return r;
    return wait_for(f, HOST_FILE_WRITE, h);
}

static HostFileResult commit(HostFiles *f, const char *h) {
    HostFileResult r = host_files_finish(f, &owner, HOST_FILE_WRITE, h);
    if (r.state != HOST_FILE_PENDING) return r;
    return wait_for(f, HOST_FILE_WRITE, h);
}

/* ---- 1. path acceptance ---- */

typedef struct { const char *p; size_t n; } Bytes;
#define B(s) { s, sizeof(s) - 1 }

static const Bytes malformed[] = {
    /* relative-parent and dot components */
    B(".."), B("../outside/secret"), B("a/.."), B("sub/../../outside/secret"), B("."), B("./abc"),
    B("sub/./inner"), B("..."), B("sub/.."), B("../drop/existing"),
    /* absolute, empty and trailing-separator forms */
    B(""), B("/"), B("/etc/passwd"), B("//server/share"), B("a//b"), B("sub/"), B("/abc"),
    /* backslash, drive, UNC, device namespace and stream forms */
    B("..\\outside\\secret"), B("sub\\inner"), B("\\abc"), B("\\\\server\\share\\x"),
    B("\\\\?\\C:\\Windows\\win.ini"), B("\\\\.\\PhysicalDrive0"), B("C:"), B("C:x"), B("c:/x"),
    B("C:\\x"), B("sub/C:"), B("abc:stream"), B("abc::$DATA"), B("x:"),
    /* embedded and trailing NUL, with explicit lengths */
    B("a\0b"), B("\0"), B("abc\0"), B("sub\0/inner"), B("sub/\0inner"), B("\0../outside"),
    /* C0, DEL and C1 controls, including terminal escapes */
    B("\x01"), B("a\x7f"), B("a\nb"), B("a\rb"), B("\x1b[31m"), B("a\tb"),
    B("\xc2\x80"), B("\xc2\x85"), B("a\xc2\x9f"),
    /* invalid UTF-8: overlong separators/dots, surrogates, out of range, truncation */
    B("\xc0\xaf"), B("\xe0\x80\xaf"), B("\xf0\x80\x80\xaf"), B("\xc0\xae\xc0\xae/outside"),
    B("\xc1\xbf"), B("\xed\xa0\x80"), B("\xed\xbf\xbf"), B("\xf4\x90\x80\x80"), B("\xf5\x80\x80\x80"),
    B("\xff"), B("\xfe"), B("\x80"), B("\xbf"), B("a\xe2\x82"), B("a\xc2"), B("\xf0\x9f\x98"),
    B("\xe2\x28\xa1"),
    /* Windows device names, superscript digits and stem trailing spaces */
    B("CON"), B("con.txt"), B("NUL"), B("nul.tar.gz"), B("AUX"), B("prn"), B("COM1"), B("com9.log"),
    B("LPT1"), B("lpt0"), B("COM\xc2\xb9"), B("LPT\xc2\xb3.txt"), B("CONIN$"), B("conout$.txt"),
    B("AUX .txt"), B("sub/CON"), B("CON/x"),
    /* trailing dots/spaces anywhere */
    B("a."), B("a "), B("sub./inner"), B("sub /inner"), B("abc. . ."),
    /* Windows wildcard and reserved punctuation */
    B("*"), B("a?"), B("<x>"), B("a|b"), B("\"q\""),
    /* reserved staging namespace, any case, any depth */
    B(".metadesk-stage-00112233445566778899aabbccddeeff"), B(".METADESK-STAGE-x"),
    B("sub/.metadesk-stage-x"), B(".Metadesk-Stage-"),
};

static void path_table(HostFiles *f) {
    char *before = snapshot();
    for (size_t i = 0; i < sizeof(malformed) / sizeof(*malformed); ++i) {
        for (int d = 0; d < 2; ++d) {
            HostFileResult r = begin_n(f, (HostFileDirection)d, d ? "drop" : "export",
                                       malformed[i].p, malformed[i].n, 1);
            if (r.code != MD_MCP_INVALID_ARGS || r.handle[0])
                fprintf(stderr, "  malformed path %zu accepted (direction %d)\n", i, d);
            MD_CHECK(r.code == MD_MCP_INVALID_ARGS && r.state == HOST_FILE_FAILED && !r.handle[0]);
        }
        char label[64];
        snprintf(label, sizeof(label), "malformed path %zu", i);
        MD_CHECK(same_tree(before, label));
    }
    /* Length and depth bounds; NULL and contradictory specs. */
    char longest[HOST_FILE_PATH_MAX + 2];
    memset(longest, 'a', sizeof(longest));
    for (int d = 0; d < 2; ++d)
        MD_CHECK(begin_n(f, (HostFileDirection)d, d ? "drop" : "export", longest,
                         HOST_FILE_PATH_MAX + 1, 1).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(begin_n(f, HOST_FILE_WRITE, "drop", NULL, 3, 1).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(host_files_begin(f, &owner, lease(&auth), NULL).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(begin_n(f, HOST_FILE_WRITE, NULL, "x", 1, 1).code == MD_MCP_INVALID_ARGS);
    HostFileSpec bogus = {(HostFileDirection)7, "drop", "x", 1, 1, false, NULL};
    MD_CHECK(host_files_begin(f, &owner, lease(&auth), &bogus).code == MD_MCP_INVALID_ARGS);
    HostFileSpec stat_write = {HOST_FILE_WRITE, "drop", "x", 1, 1, true, NULL};
    MD_CHECK(host_files_begin(f, &owner, lease(&auth), &stat_write).code == MD_MCP_INVALID_ARGS);
    char deep[64] = "";
    for (int i = 0; i < 17; ++i) strcat(deep, i ? "/d" : "d");
    MD_CHECK(begin(f, HOST_FILE_WRITE, deep, 1).code == MD_MCP_INVALID_ARGS);
    /* Valid syntax but beyond the native component limit: refused by the
     * backend, never truncated into a different name. */
    char component[301];
    memset(component, 'n', 300);
    component[300] = 0;
    for (int d = 0; d < 2; ++d) {
        HostFileResult r = opened(f, (HostFileDirection)d, component, 1);
        MD_CHECK(r.code != MD_MCP_OK && r.state == HOST_FILE_FAILED);
    }
    /* Root identifiers never alias by prefix, case or direction. */
    MD_CHECK(begin_n(f, HOST_FILE_WRITE, "export", "new", 3, 1).code == MD_MCP_NOT_FOUND);
    MD_CHECK(begin_n(f, HOST_FILE_READ, "drop", "existing", 8, 0).code == MD_MCP_NOT_FOUND);
    MD_CHECK(begin_n(f, HOST_FILE_WRITE, "DROP", "new", 3, 1).code == MD_MCP_NOT_FOUND);
    MD_CHECK(begin_n(f, HOST_FILE_WRITE, "dro", "new", 3, 1).code == MD_MCP_NOT_FOUND);
    MD_CHECK(begin_n(f, HOST_FILE_WRITE, "", "new", 3, 1).code == MD_MCP_NOT_FOUND);
    MD_CHECK(same_tree(before, "bounds"));
    free(before);
}

/* Lookalikes pass syntax (they are ordinary Unicode), but must resolve to a
 * literal name beneath the root or collide with an existing one; they never
 * traverse and never replace. */
static void lookalikes(HostFiles *f) {
    static const char *const names[] = {
        "\xef\xbc\x8e\xef\xbc\x8e/outside/secret",   /* fullwidth full stops */
        "\xe2\x80\xa4\xe2\x80\xa4/outside/secret",   /* one-dot leaders */
        "..\xe2\x88\x95outside\xe2\x88\x95secret",    /* division slash */
        "..\xef\xbc\x8foutside\xef\xbc\x8fsecret",    /* fullwidth solidus */
        "sub\xe2\x81\x84inner",                       /* fraction slash */
        "\xef\xbc\xbcoutside",                        /* fullwidth reverse solidus */
        "abc\xc2\xa0",                                /* trailing no-break space */
        "abc\xe2\x80\x8b",                            /* zero-width space */
        "\xe2\x80\xae" "cba",                         /* right-to-left override */
        "\xef\xbb\xbf" "abc",                         /* byte-order mark */
    };
    char *before = snapshot();
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        HostFileResult r = opened(f, HOST_FILE_READ, names[i], 0);
        /* Volumes that ignore such code points may alias the in-root "abc". */
        MD_CHECK(r.code == MD_MCP_NOT_FOUND || r.code == MD_MCP_DENIED ||
                 (r.state == HOST_FILE_OPEN && r.size == 3));
        if (r.state == HOST_FILE_OPEN) close_handle(f, HOST_FILE_READ, r.handle);
        r = opened(f, HOST_FILE_WRITE, names[i], 1);
        if (r.state == HOST_FILE_OPEN) close_handle(f, HOST_FILE_WRITE, r.handle);
        else MD_CHECK(r.code == MD_MCP_DENIED || r.code == MD_MCP_NAME_EXISTS);
        char label[64];
        snprintf(label, sizeof(label), "lookalike %zu", i);
        MD_CHECK(same_tree(before, label));
    }
    /* Case and normalization variants of existing upload destinations:
     * insensitive volumes report a collision, sensitive ones create a
     * distinct entry. The existing file is never replaced. */
    static const struct { const char *path, *added; } variants[] = {
        {"EXISTING", "drop/EXISTING"}, {"Existing", "drop/Existing"},
        {"nested/KEEP", "drop/nested/KEEP"},
#ifndef _WIN32 /* fixture names are created through the ANSI API on Windows */
        {"nfc-e\xcc\x81", "drop/nfc-e\xcc\x81"},      /* NFD of the NFC fixture */
#endif
    };
    for (size_t i = 0; i < sizeof(variants) / sizeof(*variants); ++i) {
        char label[64];
        snprintf(label, sizeof(label), "collision variant %zu", i);
        HostFileResult r = opened(f, HOST_FILE_WRITE, variants[i].path, 3);
        if (r.code == MD_MCP_NAME_EXISTS) {
            MD_CHECK(same_tree(before, label));
            continue;
        }
        MD_CHECK(r.state == HOST_FILE_OPEN);
        HostFileResult w = write_wait(f, r.handle, 0, "new", 3);
        MD_CHECK(w.code == MD_MCP_OK && w.next_offset == 3);
        HostFileResult c = commit(f, r.handle);
        MD_CHECK(c.code == MD_MCP_NAME_EXISTS || (c.state == HOST_FILE_COMPLETE && c.published));
        if (c.published) {
            MD_CHECK(tree_added(before, variants[i].added, label));
            remove_file(base, variants[i].added);
        }
        MD_CHECK(same_tree(before, label));
    }
    expect_content(wr, "existing", "keep");
#ifndef _WIN32
    HostFileResult r = opened(f, HOST_FILE_READ, "nfc-e\xcc\x81", 0);
    MD_CHECK(r.code == MD_MCP_NOT_FOUND || (r.state == HOST_FILE_OPEN && r.size == 3));
    if (r.state == HOST_FILE_OPEN) close_handle(f, HOST_FILE_READ, r.handle);
#endif
    MD_CHECK(same_tree(before, "normalization variants"));
    free(before);
}

/* ---- 2. seeded generated paths ---- */

static uint64_t next_random(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *state = x;
    return x * UINT64_C(0x2545f4914f6cdd1d);
}

static const Bytes tokens[] = {
    B(".."), B("."), B("/"), B("\\"), B(":"), B("\0"), B("a"), B("b"), B("C:"), B("CON"),
    B("\xc0\xae"), B("\xef\xbc\x8e"), B("\xe2\x88\x95"), B(" "), B("\x01"), B("~1"), B("sub"),
    B("outside"), B("secret"), B("inner"), B("abc"), B("existing"), B("nested"), B(".metadesk-stage-"),
    B("\xc3\xa9"), B("e\xcc\x81"), B("\xff"), B("*"), B("\xed\xa0\x80"), B("\xc2\x85"), B("//"),
    B("\\\\?\\"), B("%2e%2e"), B("\xe2\x80\xae"), B("..."), B("\x7f"),
};

/* Independent necessary condition: shapes that can traverse, address a
 * device namespace or stream, or alias a separator must be syntax errors. */
static bool must_reject(const char *p, size_t n) {
    if (!n || p[0] == '/' || p[n - 1] == '/' || memchr(p, 0, n) || memchr(p, '\\', n) ||
        memchr(p, ':', n)) return true;
    for (size_t i = 0; i < n; ++i) {
        unsigned c = (unsigned char)p[i];
        if (c < 0x20 || c == 0x7f || c == 0xc0 || c == 0xc1 || c >= 0xf5) return true;
        if (i + 1 < n && p[i] == '/' && p[i + 1] == '/') return true;
    }
    for (size_t start = 0, i = 0; i <= n; ++i) {
        if (i < n && p[i] != '/') continue;
        size_t len = i - start;
        if ((len == 1 && p[start] == '.') || (len == 2 && p[start] == '.' && p[start + 1] == '.'))
            return true;
        start = i + 1;
    }
    return false;
}

#ifdef _WIN32
static bool fixture_regular(FixtureDir root, const char *rel) {
    char path[MAX_PATH];
    DWORD a = GetFileAttributesA(fixture_path(root, rel, path));
    return a != INVALID_FILE_ATTRIBUTES && !(a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}
#else
static bool fixture_regular(int root, const char *rel) {
    struct stat st;
    return fstatat(root, rel, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
}
#endif

static void generated(HostFiles *f) {
    char *before = snapshot();
    uint64_t state = SEED;
    unsigned rejected = 0, refused = 0, opened_reads = 0, staged = 0;
    for (unsigned i = 0; i < GENERATED_CASES; ++i) {
        static const char *const fixture_names[] = {"abc", "sub/inner", "swap", "existing", "nested/keep", "nested"};
        char path[256];
        size_t n = 0;
        unsigned count = 1 + (unsigned)(next_random(&state) % 8);
        if (next_random(&state) % 3 == 0) {
            /* Near-valid: a real fixture name with up to two risky tokens around it. */
            const char *seed = fixture_names[next_random(&state) % (sizeof(fixture_names) / sizeof(*fixture_names))];
            unsigned before_tokens = (unsigned)(next_random(&state) % 3);
            count = (unsigned)(next_random(&state) % 3);
            for (unsigned t = 0; t < before_tokens && count; ++t, --count) {
                const Bytes *tok = &tokens[next_random(&state) % (sizeof(tokens) / sizeof(*tokens))];
                memcpy(path + n, tok->p, tok->n);
                n += tok->n;
            }
            memcpy(path + n, seed, strlen(seed));
            n += strlen(seed);
        }
        for (unsigned t = 0; t < count; ++t) {
            const Bytes *tok = &tokens[next_random(&state) % (sizeof(tokens) / sizeof(*tokens))];
            memcpy(path + n, tok->p, tok->n);
            n += tok->n;
        }
        path[n] = 0;
        HostFileDirection d = (next_random(&state) & 1) ? HOST_FILE_WRITE : HOST_FILE_READ;
        HostFileResult r = begin_n(f, d, d ? "drop" : "export", path, n, 1);
        if (must_reject(path, n) && r.code != MD_MCP_INVALID_ARGS)
            fprintf(stderr, "  generated case %u accepted a traversal shape\n", i);
        MD_CHECK(!must_reject(path, n) || r.code == MD_MCP_INVALID_ARGS);
        bool touched = false;
        if (r.code == MD_MCP_INVALID_ARGS) ++rejected;
        else if (r.state == HOST_FILE_PENDING) {
            touched = true;
            HostFileResult o = wait_for(f, d, r.handle);
            if (o.state == HOST_FILE_OPEN) {
                if (d == HOST_FILE_READ) {
                    /* Only an actual regular file beneath the read root opens. */
                    MD_CHECK(fixture_regular(rd, path));
                    ++opened_reads;
                } else ++staged;
                close_handle(f, d, r.handle);
            } else {
                MD_CHECK(o.code != MD_MCP_OK && o.state == HOST_FILE_FAILED);
                ++refused;
            }
        } else MD_CHECK(!"unexpected begin result");
        if (touched || i % 50 == 0) {
            char label[64];
            snprintf(label, sizeof(label), "generated case %u", i);
            MD_CHECK(same_tree(before, label));
        }
    }
    MD_CHECK(same_tree(before, "generated paths"));
    /* The seeded corpus must actually reach each outcome class. */
    MD_CHECK(rejected > GENERATED_CASES / 2 && refused > 0 && opened_reads > 0 && staged > 0);
    printf("generated paths: %u rejected, %u refused, %u reads opened, %u uploads staged\n",
           rejected, refused, opened_reads, staged);
    free(before);
}

/* ---- 3. chunk sequencing ---- */

static void write_chunks(HostFiles *f) {
    char *before = snapshot();
    const char data[] = "0123456789";
    HostFileResult h = opened(f, HOST_FILE_WRITE, "chunked", 10);
    MD_CHECK(h.state == HOST_FILE_OPEN && h.size == 10 && h.next_offset == 0);
    const char *id = h.handle;
    /* zero-length, NULL and over-limit chunks */
    MD_CHECK(host_files_write(f, &owner, id, 0, data, 0).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(host_files_write(f, &owner, id, 0, NULL, 4).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(host_files_write(f, &owner, id, 0, data, MD_MCP_FILE_CHUNK_MAX + 1).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(host_files_write(f, &owner, id, 0, data, SIZE_MAX).code == MD_MCP_INVALID_ARGS);
    /* gapped and overflowing offsets before any data */
    MD_CHECK(host_files_write(f, &owner, id, 5, data + 5, 5).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, UINT64_MAX, data, 1).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, UINT64_MAX - 3, data, 4).code == MD_MCP_OFFSET_CONFLICT);
    /* oversize first chunk: one byte more than declared */
    char big[11];
    memcpy(big, data, 10);
    big[10] = 'X';
    MD_CHECK(host_files_write(f, &owner, id, 0, big, 11).code == MD_MCP_OFFSET_CONFLICT);
    /* wrong direction, wrong owner and unknown handles */
    MD_CHECK(host_files_read(f, &owner, id, 0, 4).code == MD_MCP_NOT_FOUND);
    MD_CHECK(host_files_write(f, &viewer, id, 0, data, 4).code == MD_MCP_NOT_FOUND);
    MD_CHECK(host_files_write(f, &owner, "00000000000000000000000000000000", 0, data, 4).code == MD_MCP_NOT_FOUND);
    MD_CHECK(host_files_write(f, &owner, NULL, 0, data, 4).code == MD_MCP_NOT_FOUND);
    /* size mismatch at commit: nothing staged yet */
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, id).code == MD_MCP_OFFSET_CONFLICT);

    HostFileResult r = write_wait(f, id, 0, data, 4);
    MD_CHECK(r.code == MD_MCP_OK && r.state == HOST_FILE_OPEN && r.next_offset == 4);
    /* an exact duplicate replays without a second append */
    r = host_files_write(f, &owner, id, 0, data, 4);
    MD_CHECK(r.code == MD_MCP_OK && r.state == HOST_FILE_OPEN && r.next_offset == 4);
    /* same offset, different bytes or length */
    MD_CHECK(host_files_write(f, &owner, id, 0, "abcd", 4).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, 0, data, 3).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, 0, data, 5).code == MD_MCP_OFFSET_CONFLICT);
    /* overlapping, gapped, out-of-order, oversize and wrapping */
    MD_CHECK(host_files_write(f, &owner, id, 2, data + 2, 4).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, 3, data + 3, 1).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, 6, data + 6, 4).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, 4, big + 4, 7).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, (UINT64_C(1) << 63) + 4, data + 4, 1).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, id).code == MD_MCP_OFFSET_CONFLICT);
    r = write_wait(f, id, 4, data + 4, 4);
    MD_CHECK(r.code == MD_MCP_OK && r.next_offset == 8);
    /* replaying an earlier, no-longer-last chunk is a conflict */
    MD_CHECK(host_files_write(f, &owner, id, 0, data, 4).code == MD_MCP_OFFSET_CONFLICT);
    r = write_wait(f, id, 8, data + 8, 2);
    MD_CHECK(r.code == MD_MCP_OK && r.next_offset == 10);
    /* nothing may be appended past the declared size */
    MD_CHECK(host_files_write(f, &owner, id, 10, "!", 1).code == MD_MCP_OFFSET_CONFLICT);
    r = commit(f, id);
    MD_CHECK(r.state == HOST_FILE_COMPLETE && r.published && r.has_receipt && r.size == 10);
    MD_CHECK(tree_added(before, "drop/chunked", "chunked upload"));
    expect_content(wr, "chunked", data);
    /* terminal handles never reopen for writes */
    MD_CHECK(host_files_write(f, &owner, id, 10, "!", 1).published);
    MD_CHECK(tree_added(before, "drop/chunked", "write after commit"));
    remove_file(wr, "chunked");
    MD_CHECK(same_tree(before, "chunked cleanup"));

    /* A short upload can never be committed; cancel removes its staging. */
    h = opened(f, HOST_FILE_WRITE, "short", 10);
    r = write_wait(f, h.handle, 0, data, 9);
    MD_CHECK(r.next_offset == 9);
    for (int i = 0; i < 3; ++i)
        MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_OFFSET_CONFLICT);
    close_handle(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(same_tree(before, "short upload"));

    /* Zero declared size: no chunk is accepted; commit publishes empty. */
    h = opened(f, HOST_FILE_WRITE, "empty", 0);
    MD_CHECK(host_files_write(f, &owner, h.handle, 0, "x", 1).code == MD_MCP_OFFSET_CONFLICT);
    r = commit(f, h.handle);
    MD_CHECK(r.published && r.size == 0);
    MD_CHECK(tree_added(before, "drop/empty", "empty upload"));
    remove_file(wr, "empty");

    /* Declared size bounds per owner class. */
    MD_CHECK(begin(f, HOST_FILE_WRITE, "huge", (uint64_t)MD_MCP_FILE_MAX + 1).code == MD_MCP_TOO_LARGE);
    MD_CHECK(begin(f, HOST_FILE_WRITE, "huge", UINT64_MAX).code == MD_MCP_TOO_LARGE);
    MD_CHECK(begin_as(f, &viewer, &auth, HOST_FILE_WRITE, "drop", "huge", 4,
                      (uint64_t)HOST_FILE_STREAM_MAX + 1).code == MD_MCP_TOO_LARGE);
    MD_CHECK(same_tree(before, "write chunks"));
    free(before);
}

static void read_chunks(HostFiles *f) {
    char *before = snapshot();
    HostFileResult h = opened(f, HOST_FILE_READ, "abc", 0);
    MD_CHECK(h.state == HOST_FILE_OPEN && h.size == 3);
    const char *id = h.handle;
    MD_CHECK(host_files_read(f, &owner, id, 0, 0).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(host_files_read(f, &owner, id, 0, MD_MCP_FILE_CHUNK_MAX + 1).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(host_files_read(f, &owner, id, 1, 1).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_read(f, &owner, id, 4, 1).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_read(f, &owner, id, UINT64_MAX, 1).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, id, 0, "x", 1).code == MD_MCP_NOT_FOUND);
    /* A pending read admits only its exact retry. */
    arm(FILE_TEST_READ_CHECKED);
    MD_CHECK(host_files_read(f, &owner, id, 0, 2).state == HOST_FILE_PENDING);
    entered();
    MD_CHECK(host_files_read(f, &owner, id, 0, 2).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_read(f, &owner, id, 0, 3).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_read(f, &owner, id, 1, 2).code == MD_MCP_OFFSET_CONFLICT);
    resume(true);
    HostFileResult r = wait_for(f, HOST_FILE_READ, id);
    MD_CHECK(r.next_offset == 2 && !r.eof);
    /* replay with a different size conflicts; exact replay returns bytes */
    MD_CHECK(host_files_read(f, &owner, id, 0, 1).code == MD_MCP_OFFSET_CONFLICT);
    r = host_files_read(f, &owner, id, 0, 2);
    size_t n;
    const uint8_t *p = host_file_chunk_data(r.chunk, &n);
    MD_CHECK(n == 2 && !memcmp(p, "ab", 2));
    host_file_result_clear(&r);
    /* a request larger than the remainder is clamped at EOF */
    MD_CHECK(host_files_read(f, &owner, id, 2, MD_MCP_FILE_CHUNK_MAX).state == HOST_FILE_PENDING);
    r = wait_for(f, HOST_FILE_READ, id);
    MD_CHECK(r.eof && r.next_offset == 3);
    r = host_files_read(f, &owner, id, 2, MD_MCP_FILE_CHUNK_MAX);
    p = host_file_chunk_data(r.chunk, &n);
    MD_CHECK(n == 1 && *p == 'c' && r.eof && r.has_receipt);
    host_file_result_clear(&r);
    MD_CHECK(host_files_read(f, &owner, id, 4, 1).code == MD_MCP_OFFSET_CONFLICT);
    close_handle(f, HOST_FILE_READ, id);
    /* stat-only completes without a readable transfer */
    HostFileSpec spec = {HOST_FILE_READ, "export", "abc", 3, 0, true, NULL};
    r = host_files_begin(f, &owner, lease(&auth), &spec);
    r = wait_for(f, HOST_FILE_READ, r.handle);
    MD_CHECK(r.state == HOST_FILE_COMPLETE && r.size == 3 && !r.chunk);
    HostFileResult again = host_files_read(f, &owner, r.handle, 0, 1);
    MD_CHECK(!again.chunk && again.state == HOST_FILE_COMPLETE);
    MD_CHECK(same_tree(before, "read chunks"));
    free(before);
}

/* ---- 4. races at native barriers ---- */

typedef enum { SQUAT_FILE, SQUAT_LINK, SQUAT_DIR } Squatter;

static void squat(FixtureDir dir, const char *name, Squatter kind) {
    if (kind == SQUAT_FILE) make_file(dir, name, "squat", 0600);
    else if (kind == SQUAT_LINK) plant_link(dir, name);
    else plant_dir(dir, name);
}

/* Publication onto a name that appears at each stage of an upload must
 * fail with name_exists and leave the squatter byte- and identity-equal. */
static void publish_collisions(HostFiles *f) {
    char *before = snapshot();
    static const FileTestPoint points[] = {FILE_TEST_PARENT, FILE_TEST_STAGED,
                                           FILE_TEST_PUBLISHING, FILE_TEST_CLAIMED};
    for (size_t p = 0; p < sizeof(points) / sizeof(*points); ++p) {
        for (Squatter kind = SQUAT_FILE; kind <= SQUAT_DIR; ++kind) {
            char label[64];
            snprintf(label, sizeof(label), "collision at point %d kind %d", (int)points[p], (int)kind);
            const char *name = "contested";
            HostFileResult h;
            bool early = points[p] == FILE_TEST_PARENT || points[p] == FILE_TEST_STAGED;
            if (early) {
                arm(points[p]);
                h = begin(f, HOST_FILE_WRITE, name, 3);
                entered();
            } else {
                h = opened(f, HOST_FILE_WRITE, name, 3);
                MD_CHECK(write_wait(f, h.handle, 0, "new", 3).next_offset == 3);
                arm(points[p]);
                host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
                entered();
            }
            squat(wr, name, kind);
            Identity held = identity(wr, name);
            resume(true);
            HostFileResult r = wait_for(f, HOST_FILE_WRITE, h.handle);
            if (points[p] == FILE_TEST_PARENT) {
                MD_CHECK(r.code == MD_MCP_NAME_EXISTS && r.state == HOST_FILE_FAILED);
            } else {
                if (points[p] == FILE_TEST_STAGED) {
                    MD_CHECK(r.state == HOST_FILE_OPEN);
                    MD_CHECK(write_wait(f, h.handle, 0, "new", 3).next_offset == 3);
                    r = commit(f, h.handle);
                }
                MD_CHECK(r.code == MD_MCP_NAME_EXISTS && !r.published);
            }
            MD_CHECK(same_identity(held, identity(wr, name)));
            if (kind == SQUAT_FILE) expect_content(wr, name, "squat");
            remove_entry(wr, name);
            MD_CHECK(same_tree(before, label));
        }
    }
    /* An already existing name never opens for upload, in any form. */
    for (Squatter kind = SQUAT_FILE; kind <= SQUAT_DIR; ++kind) {
        squat(wr, "occupied", kind);
        Identity held = identity(wr, "occupied");
        MD_CHECK(opened(f, HOST_FILE_WRITE, "occupied", 1).code == MD_MCP_NAME_EXISTS);
        MD_CHECK(same_identity(held, identity(wr, "occupied")));
        remove_entry(wr, "occupied");
    }
    MD_CHECK(opened(f, HOST_FILE_WRITE, "existing", 1).code == MD_MCP_NAME_EXISTS);
    MD_CHECK(opened(f, HOST_FILE_WRITE, "nested", 1).code == MD_MCP_NAME_EXISTS);
    MD_CHECK(opened(f, HOST_FILE_WRITE, "nested/keep", 1).code == MD_MCP_NAME_EXISTS);
    MD_CHECK(same_tree(before, "existing names"));
    free(before);
}

static void read_swaps(HostFiles *f) {
    char *before = snapshot();
    /* A leaf swapped for a link to outside, or for a hard link to an outside
     * file, between the parent walk and the leaf open, is never opened. */
    for (int kind = 0; kind < 2; ++kind) {
        arm(FILE_TEST_PARENT);
        HostFileResult h = begin(f, HOST_FILE_READ, "swap", 0);
        entered();
        MD_CHECK(move_entry(rd, "swap", rd, "swap-held"));
        if (kind == 0) plant_link(rd, "swap");
        else MD_CHECK(hard_link(outside, "secret", rd, "swap"));
        resume(true);
        HostFileResult r = wait_for(f, HOST_FILE_READ, h.handle);
        MD_CHECK(r.code == MD_MCP_DENIED && r.state == HOST_FILE_FAILED && !r.chunk);
        remove_entry(rd, "swap");
        MD_CHECK(move_entry(rd, "swap-held", rd, "swap"));
        MD_CHECK(same_tree(before, kind ? "read hard-link swap" : "read link swap"));
    }
    /* Mid-transfer, a source replaced by rename is lost, not followed. */
    HostFileResult h = opened(f, HOST_FILE_READ, "swap", 0);
    MD_CHECK(h.state == HOST_FILE_OPEN);
    MD_CHECK(host_files_read(f, &owner, h.handle, 0, 1).state == HOST_FILE_PENDING);
    MD_CHECK(wait_for(f, HOST_FILE_READ, h.handle).next_offset == 1);
#ifndef _WIN32 /* the open read handle denies delete sharing on Windows */
    MD_CHECK(move_entry(rd, "swap", rd, "swap-held"));
    MD_CHECK(hard_link(outside, "secret", rd, "swap"));
    MD_CHECK(host_files_read(f, &owner, h.handle, 1, 3).state == HOST_FILE_PENDING);
    HostFileResult r = wait_for(f, HOST_FILE_READ, h.handle);
    /* Bytes still come from the pinned original, or the source is lost. */
    if (r.code == MD_MCP_OK) {
        HostFileResult chunk = host_files_read(f, &owner, h.handle, 1, 3);
        size_t n;
        const uint8_t *p = host_file_chunk_data(chunk.chunk, &n);
        MD_CHECK(n == 3 && !memcmp(p, "wap", 3));
        host_file_result_clear(&chunk);
        close_handle(f, HOST_FILE_READ, h.handle);
    } else MD_CHECK(r.code == MD_MCP_SOURCE_LOST);
    remove_entry(rd, "swap");
    MD_CHECK(move_entry(rd, "swap-held", rd, "swap"));
#else
    close_handle(f, HOST_FILE_READ, h.handle);
#endif
    MD_CHECK(same_tree(before, "read swaps"));
    free(before);
}

static void cancel_and_revoke(HostFiles *f) {
    char *before = snapshot();
    /* cancel while the stage is being created */
    arm(FILE_TEST_STAGED);
    HostFileResult h = begin(f, HOST_FILE_WRITE, "cancel-staged", 3);
    entered();
    MD_CHECK(host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
    resume(true);
    HostFileResult r = wait_for(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.state == HOST_FILE_CLOSED && !r.published);
    MD_CHECK(same_tree(before, "cancel while staging"));

    /* revoke while staging, and mid-upload */
    Lease revocable = { .valid = true };
    arm(FILE_TEST_STAGED);
    h = begin_as(f, &owner, &revocable, HOST_FILE_WRITE, "drop", "revoke-staged", 13, 3);
    entered();
    atomic_store(&revocable.valid, false);
    host_files_revoke(f, &owner, MD_FEATURE_FILES_WRITE);
    resume(true);
    r = wait_for(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_NOT_FOUND || r.code == MD_MCP_DENIED);
    MD_CHECK(!atomic_load(&revocable.refs));
    MD_CHECK(same_tree(before, "revoke while staging"));

    atomic_store(&revocable.valid, true);
    h = begin_as(f, &owner, &revocable, HOST_FILE_WRITE, "drop", "revoke-mid", 10, 6);
    MD_CHECK(wait_for(f, HOST_FILE_WRITE, h.handle).state == HOST_FILE_OPEN);
    MD_CHECK(write_wait(f, h.handle, 0, "abc", 3).next_offset == 3);
    atomic_store(&revocable.valid, false);
    MD_CHECK(host_files_write(f, &owner, h.handle, 3, "def", 3).code == MD_MCP_DENIED);
    host_files_revoke(f, &owner, MD_FEATURE_FILES_WRITE);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_DENIED ||
             host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_NOT_FOUND);
    r = wait_for(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_NOT_FOUND && !atomic_load(&revocable.refs));
    MD_CHECK(same_tree(before, "revoke mid-upload"));

    /* A revoke after the publication claim cannot interrupt the atomic
     * rename: the outcome is the complete file or nothing, never a partial
     * or replacing publication, and never a leftover stage. */
    atomic_store(&revocable.valid, true);
    h = begin_as(f, &owner, &revocable, HOST_FILE_WRITE, "drop", "revoke-claimed", 14, 3);
    MD_CHECK(wait_for(f, HOST_FILE_WRITE, h.handle).state == HOST_FILE_OPEN);
    MD_CHECK(write_wait(f, h.handle, 0, "abc", 3).next_offset == 3);
    arm(FILE_TEST_CLAIMED);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    atomic_store(&revocable.valid, false);
    host_files_revoke(f, &owner, MD_FEATURE_FILES_WRITE);
    resume(true);
    r = wait_for(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_NOT_FOUND && !atomic_load(&revocable.refs));
    if (exists(wr, "revoke-claimed")) {
        MD_CHECK(tree_added(before, "drop/revoke-claimed", "revoke after claim"));
        expect_content(wr, "revoke-claimed", "abc");
        remove_file(wr, "revoke-claimed");
    }
    MD_CHECK(same_tree(before, "revoke after claim"));

    /* cancel racing commit at each pre-claim point discards everything */
    static const FileTestPoint points[] = {FILE_TEST_PUBLISHING, FILE_TEST_CLAIMED};
    for (size_t p = 0; p < 2; ++p) {
        h = opened(f, HOST_FILE_WRITE, "cancel-commit", 3);
        MD_CHECK(write_wait(f, h.handle, 0, "abc", 3).next_offset == 3);
        arm(points[p]);
        host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
        entered();
        MD_CHECK(host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
        resume(true);
        r = wait_for(f, HOST_FILE_WRITE, h.handle);
        if (points[p] == FILE_TEST_PUBLISHING) {
            MD_CHECK(r.state == HOST_FILE_CLOSED && !r.published);
        } else {
            /* After the claim the native outcome is reported. */
            MD_CHECK(r.state == HOST_FILE_COMPLETE && r.published);
            MD_CHECK(tree_added(before, "drop/cancel-commit", "cancel after claim"));
            expect_content(wr, "cancel-commit", "abc");
            remove_file(wr, "cancel-commit");
        }
        MD_CHECK(same_tree(before, "cancel racing commit"));
    }
    free(before);
}

#ifndef _WIN32
/* Directory replacement races. Windows retains non-delete-sharing handles
 * on every walked directory, so these swaps cannot happen there. */
static void directory_swaps(HostFiles *f) {
    char *before = snapshot();
    char outside_path[1100];
    snprintf(outside_path, sizeof(outside_path), "%s/outside", base_path);

    /* parent replaced by a link to outside after the walk: refused */
    arm(FILE_TEST_PARENT);
    HostFileResult h = begin(f, HOST_FILE_WRITE, "nested/parent-swap", 3);
    entered();
    MD_CHECK(renameat(wr, "nested", wr, "nested-held") == 0 && symlinkat(outside_path, wr, "nested") == 0);
    resume(true);
    HostFileResult r = wait_for(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_DENIED);
    MD_CHECK(unlinkat(wr, "nested", 0) == 0 && renameat(wr, "nested-held", wr, "nested") == 0);
    MD_CHECK(same_tree(before, "parent swap at walk"));

    /* read parent replaced by a link to outside: refused */
    arm(FILE_TEST_PARENT);
    h = begin(f, HOST_FILE_READ, "sub/inner", 0);
    entered();
    MD_CHECK(renameat(rd, "sub", rd, "sub-held") == 0 && symlinkat(outside_path, rd, "sub") == 0);
    resume(true);
    r = wait_for(f, HOST_FILE_READ, h.handle);
    MD_CHECK(r.code == MD_MCP_DENIED && !r.chunk);
    MD_CHECK(unlinkat(rd, "sub", 0) == 0 && renameat(rd, "sub-held", rd, "sub") == 0);
    MD_CHECK(same_tree(before, "read parent swap"));

    /* parent replaced after every identity check (at the claim): the
     * rename is relative to the pinned directory handle, so publication
     * lands in the original directory inside the root, never outside. */
    h = opened(f, HOST_FILE_WRITE, "nested/claimed-swap", 3);
    MD_CHECK(write_wait(f, h.handle, 0, "abc", 3).next_offset == 3);
    arm(FILE_TEST_CLAIMED);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    MD_CHECK(renameat(wr, "nested", wr, "nested-held") == 0 && symlinkat(outside_path, wr, "nested") == 0);
    resume(true);
    r = wait_for(f, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.published);
    MD_CHECK(!exists(outside, "claimed-swap"));
    MD_CHECK(unlinkat(wr, "nested", 0) == 0 && renameat(wr, "nested-held", wr, "nested") == 0);
    MD_CHECK(tree_added(before, "drop/nested/claimed-swap", "parent swap after claim"));
    remove_file(nested, "claimed-swap");
    MD_CHECK(same_tree(before, "parent swap after claim"));
    free(before);
}

/* The service's own stage replaced by a link to an outside file: the
 * commit is refused, the planted link is neither followed nor deleted, and
 * the root fails closed. Runs last because it disables the write root. */
static void stage_swap(HostFiles *f) {
    char *before = snapshot();
    arm(FILE_TEST_STAGED);
    HostFileResult h = begin(f, HOST_FILE_WRITE, "stage-swap", 3);
    entered();
    char stage[64];
    snprintf(stage, sizeof(stage), ".metadesk-stage-%s", h.handle);
    MD_CHECK(renameat(wr, stage, wr, "stage-held") == 0);
    plant_link(wr, stage);
    resume(true);
    HostFileResult r = wait_for(f, HOST_FILE_WRITE, h.handle);
    if (r.state == HOST_FILE_OPEN) {
        MD_CHECK(write_wait(f, h.handle, 0, "abc", 3).next_offset == 3);
        r = commit(f, h.handle);
    }
    MD_CHECK(r.code != MD_MCP_OK && !r.published && !exists(wr, "stage-swap"));
    expect_content(outside, "secret", "secret");
    struct stat st;
    MD_CHECK(fstatat(wr, stage, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode));
    MD_CHECK(!(host_files_ready(f) & MD_FEATURE_FILES_WRITE));
    MD_CHECK(begin(f, HOST_FILE_WRITE, "after", 1).code == MD_MCP_UNAVAILABLE);
    MD_CHECK(unlinkat(wr, stage, 0) == 0 && unlinkat(wr, "stage-held", 0) == 0);
    MD_CHECK(same_tree(before, "stage swap"));
    free(before);
}
#endif

int main(void) {
#ifdef _WIN32
    char root[MAX_PATH], cwd[MAX_PATH], runtime[MAX_PATH], p_rd[MAX_PATH], p_wr[MAX_PATH];
    char p_out[MAX_PATH], p_nested[MAX_PATH], tmp[MAX_PATH];
    DWORD cwd_len = GetCurrentDirectoryA(MAX_PATH, cwd);
    if (!cwd_len || cwd_len >= MAX_PATH || !GetTempFileNameA(cwd, "mds", 0, root) || !DeleteFileA(root))
        return 1;
    /* LOCALAPPDATA must stay a native drive path; fixtures use '/'. */
    snprintf(runtime, sizeof(runtime), "%s-runtime", root);
    make_dir(root, true);
    make_dir(runtime, true);
    MD_CHECK(SetEnvironmentVariableA("LOCALAPPDATA", runtime));
    for (char *c = root; *c; ++c) if (*c == '\\') *c = '/';
    for (char *c = runtime; *c; ++c) if (*c == '\\') *c = '/';
    make_dir(fixture_path(root, "export", p_rd), true);
    make_dir(fixture_path(root, "drop", p_wr), true);
    make_dir(fixture_path(root, "outside", p_out), true);
    make_dir(fixture_path(p_rd, "sub", tmp), true);
    make_dir(fixture_path(p_wr, "nested", p_nested), true);
    base = root; rd = p_rd; wr = p_wr; nested = p_nested; outside = p_out;
    snprintf(base_path, sizeof(base_path), "%s", root);
    make_file(base, "canary", "canary", 0600);
    make_file(rd, "abc", "abc", 0600);
    make_file(rd, "swap", "swap", 0600);
    make_file(tmp, "inner", "inner", 0600);
    make_file(wr, "existing", "keep", 0600);
    make_file(nested, "keep", "keep", 0600);
    make_file(outside, "secret", "secret", 0600);
    HostInstanceLock lock = {0};
    if (!host_instance_lock(&lock, true)) return 1;
#else
    char temp[] = "file-security.XXXXXX";
    MD_CHECK(mkdtemp(temp));
    char *path = realpath(temp, NULL);
    MD_CHECK(path && strlen(path) < sizeof(base_path));
    if (!path) return md_test_report();
    snprintf(base_path, sizeof(base_path), "%s", path);
    base = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(base >= 0 && mkdirat(base, "export", 0700) == 0 && mkdirat(base, "drop", 0700) == 0 &&
             mkdirat(base, "outside", 0700) == 0);
    rd = openat(base, "export", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    wr = openat(base, "drop", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    outside = openat(base, "outside", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(rd >= 0 && wr >= 0 && outside >= 0 && mkdirat(rd, "sub", 0700) == 0 &&
             mkdirat(wr, "nested", 0700) == 0);
    nested = openat(wr, "nested", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int sub = openat(rd, "sub", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(nested >= 0 && sub >= 0);
    make_file(base, "canary", "canary", 0600);
    make_file(rd, "abc", "abc", 0600);
    make_file(rd, "swap", "swap", 0600);
    make_file(rd, "nfc-\xc3\xa9", "nfc", 0600);
    make_file(sub, "inner", "inner", 0600);
    make_file(wr, "existing", "keep", 0600);
    make_file(wr, "nfc-\xc3\xa9", "nfc", 0600);
    make_file(nested, "keep", "keep", 0600);
    make_file(outside, "secret", "secret", 0600);
    /* The instance lock and its private lock directory live beside the
     * sentinel tree, not inside it, and are not shared with other tests. */
    char lock_dir[] = "file-security-lock.XXXXXX";
    MD_CHECK(mkdtemp(lock_dir));
    HostInstanceLock lock = { .dir_fd = open(lock_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    lock.fd = openat(lock.dir_fd, "instance.lock", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    MD_CHECK(lock.dir_fd >= 0 && lock.fd >= 0 && flock(lock.fd, LOCK_EX | LOCK_NB) == 0);
#endif
    MdCapabilityPolicy policy = {
        .enabled = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE, .read_count = 1, .write_count = 1,
        .read_roots = {{.id = "export"}}, .write_roots = {{.id = "drop"}},
    };
    MD_CHECK(snprintf(policy.read_roots[0].path, MD_POLICY_PATH_MAX, "%s/export", base_path) < MD_POLICY_PATH_MAX);
    MD_CHECK(snprintf(policy.write_roots[0].path, MD_POLICY_PATH_MAX, "%s/drop", base_path) < MD_POLICY_PATH_MAX);
    MD_CHECK(md_cond_init_monotonic(&barrier.cv) == 0);
    host_files_test_hook = hook;
    char *pristine = snapshot();
    HostFiles *f = host_files_create(&policy, 7, &lock);
    MD_CHECK(f && host_files_ready(f) == policy.enabled);
    if (!f || host_files_ready(f) != policy.enabled) return md_test_report();
    MD_CHECK(same_tree(pristine, "service start"));

    path_table(f);
    lookalikes(f);
    generated(f);
    write_chunks(f);
    read_chunks(f);
    publish_collisions(f);
    read_swaps(f);
    cancel_and_revoke(f);
#ifndef _WIN32
    directory_swaps(f);
    stage_swap(f);
#endif
    host_files_destroy(f);
    MD_CHECK(same_tree(pristine, "service stop"));
    MD_CHECK(!atomic_load(&auth.refs));
    free(pristine);
    MD_CHECK(pthread_cond_destroy(&barrier.cv) == 0);
#ifdef _WIN32
    host_instance_unlock(&lock);
    clear_directory(root);
    MD_CHECK(RemoveDirectoryA(root));
    clear_directory(runtime);
    MD_CHECK(RemoveDirectoryA(runtime));
#else
    MD_CHECK(close(lock.fd) == 0 && unlinkat(lock.dir_fd, "instance.lock", 0) == 0 &&
             close(lock.dir_fd) == 0 && rmdir(lock_dir) == 0);
    MD_CHECK(close(rd) == 0 && close(wr) == 0 && close(outside) == 0 && close(nested) == 0 &&
             close(sub) == 0);
    /* Remove the fixture tree. */
    const char *const files[][2] = {
        {"export/sub", "inner"}, {"export", "abc"}, {"export", "swap"}, {"export", "nfc-\xc3\xa9"},
        {"drop/nested", "keep"}, {"drop", "existing"}, {"drop", "nfc-\xc3\xa9"}, {"outside", "secret"},
        {".", "canary"},
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        int dir = openat(base, files[i][0], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        MD_CHECK(dir >= 0 && unlinkat(dir, files[i][1], 0) == 0 && close(dir) == 0);
    }
    const char *const dirs[] = {"export/sub", "export", "drop/nested", "drop", "outside"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(*dirs); ++i)
        MD_CHECK(unlinkat(base, dirs[i], AT_REMOVEDIR) == 0);
    MD_CHECK(close(base) == 0 && rmdir(path) == 0);
    free(path);
#endif
    return md_test_report();
}
