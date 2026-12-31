#include "../src/host/file_root.h"
#include "md_test.h"
#include "md_time.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "host_files_win_fixture.h"
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int FixtureDir;
#endif

HostFileResult host_files_test_wait(HostFiles *, const HostOperationOwner *, HostFileDirection,
                                    const char *);
void host_files_test_committed(HostFiles *, uint64_t);
void host_files_test_wall_day(HostFiles *, int);
void host_files_test_expire_io(HostFiles *);
void host_files_test_idle(HostFiles *);

#define MIB (1024u * 1024u)
#define STALE ".metadesk-stage-00112233445566778899aabbccddeeff"
#define FAKE ".metadesk-stage-00112233445566778899aabbccddeefa"
#define LINK ".metadesk-stage-00112233445566778899aabbccddeefb"

static const HostOperationOwner owner = {
    .kind = HOST_OWNER_HTTP, .generation = 123, .id.http_peer = "authority",
};
static const HostOperationOwner viewer = {
    .kind = HOST_OWNER_VIEWER, .generation = 123,
    .id.viewer = { .session = "binding", .peer = "authority" },
};
static const HostOperationOwner other = {
    .kind = HOST_OWNER_VIEWER, .generation = 123,
    .id.viewer = { .session = "binding", .peer = "other" },
};

typedef struct { atomic_bool valid; atomic_int refs; } Lease;
static Lease auth = { .valid = true };
static bool valid(void *p) { return atomic_load(&((Lease *)p)->valid); }
static void retain(void *p) { atomic_fetch_add(&((Lease *)p)->refs, 1); }
static void release(void *p) { atomic_fetch_sub(&((Lease *)p)->refs, 1); }
static HostFileLease lease(Lease *l) { return (HostFileLease){l, valid, retain, release}; }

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
        MD_CHECK(md_cond_timedwait_until(&barrier.cv, &barrier.mu, deadline) == 0);
    pthread_mutex_unlock(&barrier.mu);
}

static void resume(bool success) {
    pthread_mutex_lock(&barrier.mu);
    barrier.success = success;
    barrier.resume = true;
    pthread_cond_broadcast(&barrier.cv);
    pthread_mutex_unlock(&barrier.mu);
}

static HostFileResult start_as(HostFiles *f, const HostOperationOwner *o, Lease *l,
                              HostFileDirection d, const char *path, uint64_t size) {
    HostFileSpec spec = {d, d == HOST_FILE_READ ? "export" : "drop", path, strlen(path), size, false, NULL};
    return host_files_begin(f, o, lease(l), &spec);
}

static HostFileResult start(HostFiles *f, HostFileDirection d, const char *path, uint64_t size) {
    return start_as(f, &owner, &auth, d, path, size);
}

static HostFileResult opened(HostFiles *f, HostFileDirection d, const char *path, uint64_t size) {
    HostFileResult r = start(f, d, path, size);
    MD_CHECK(r.state == HOST_FILE_PENDING);
    return host_files_test_wait(f, &owner, d, r.handle);
}

/* Local status sink: the registry contract is one start, then one finish. */
typedef struct {
    uint32_t feature;
    uint64_t id, generation;
    bool started;
    HostFeatureOwner owner;
    HostFeatureTransport transport;
    HostFeatureDirection direction;
} StatusEvent;
static struct {
    pthread_mutex_t mu;
    StatusEvent events[64];
    size_t count;
} status_log = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void status_push(StatusEvent e) {
    pthread_mutex_lock(&status_log.mu);
    MD_CHECK(status_log.count < sizeof(status_log.events) / sizeof(*status_log.events));
    if (status_log.count < sizeof(status_log.events) / sizeof(*status_log.events))
        status_log.events[status_log.count++] = e;
    pthread_mutex_unlock(&status_log.mu);
}

static void status_started(void *data, uint32_t feature, uint64_t id, uint64_t generation,
                           const HostFeatureOwner *o, HostFeatureTransport t, HostFeatureDirection d) {
    MD_CHECK(data == &status_log);
    status_push((StatusEvent){feature, id, generation, true, *o, t, d});
}

static void status_finished(void *data, uint32_t feature, uint64_t id, uint64_t generation) {
    MD_CHECK(data == &status_log);
    status_push((StatusEvent){.feature = feature, .id = id, .generation = generation});
}

static void status_reset(void) {
    pthread_mutex_lock(&status_log.mu);
    status_log.count = 0;
    pthread_mutex_unlock(&status_log.mu);
}

/* Started/finished counts for one ID; a finish never precedes its start. */
static unsigned status_count(uint64_t id, bool started) {
    unsigned n = 0, starts = 0;
    pthread_mutex_lock(&status_log.mu);
    for (size_t i = 0; i < status_log.count; ++i) {
        const StatusEvent *e = &status_log.events[i];
        if (e->id != id) continue;
        if (e->started) ++starts;
        else MD_CHECK(starts);
        if (e->started == started) ++n;
    }
    pthread_mutex_unlock(&status_log.mu);
    return n;
}

static bool status_reported_once(uint64_t id) {
    return status_count(id, true) == 1 && status_count(id, false) == 1;
}

static const HostFeatureOwner http_status = { .kind = "live_nip98", .peer = "authority" };
static const HostFeatureOwner stdio_status = { .kind = "local", .connection = 9 };
static const HostOperationOwner stdio_owner = {
    .kind = HOST_OWNER_STDIO, .generation = 123, .id.stdio_connection = 9,
};

/* Begin a reported handle; its start is reported before begin returns. */
static HostFileResult start_reported(HostFiles *f, const HostOperationOwner *o, const HostFeatureOwner *status,
                                     Lease *l, HostFileDirection d, const char *path, uint64_t size,
                                     bool stat_only, uint64_t *id) {
    HostFileSpec spec = {d, d == HOST_FILE_READ ? "export" : "drop", path, strlen(path), size, stat_only, status};
    pthread_mutex_lock(&status_log.mu);
    size_t before = status_log.count;
    pthread_mutex_unlock(&status_log.mu);
    HostFileResult r = host_files_begin(f, o, lease(l), &spec);
    *id = 0;
    /* Only this thread begins; concurrent events are worker finishes. */
    pthread_mutex_lock(&status_log.mu);
    for (size_t i = before; r.state == HOST_FILE_PENDING && i < status_log.count; ++i)
        if (status_log.events[i].started) {
            MD_CHECK(!*id);
            *id = status_log.events[i].id;
        }
    pthread_mutex_unlock(&status_log.mu);
    MD_CHECK(r.state != HOST_FILE_PENDING || (*id && *id <= INT64_MAX));
    return r;
}

static void status_reports(HostFiles *f) {
    status_reset();
    /* Viewer-style handles (no status owner) are reported by the stream. */
    HostFileResult h = opened(f, HOST_FILE_READ, "abc", 0);
    host_files_cancel(f, &owner, HOST_FILE_READ, h.handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);
    MD_CHECK(status_log.count == 0);

    /* Read: open, chunk and finish. Owner, transport, direction, generation. */
    uint64_t id, ids[8];
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "abc", 0, false, &id);
    ids[0] = id;
    pthread_mutex_lock(&status_log.mu);
    const StatusEvent e = status_log.events[0];
    pthread_mutex_unlock(&status_log.mu);
    MD_CHECK(e.feature == MD_FEATURE_FILES_READ && e.generation == 123 && !strcmp(e.owner.kind, "live_nip98") &&
             !strcmp(e.owner.peer, "authority") && !e.owner.connection &&
             e.transport == HOST_FEATURE_HTTP && e.direction == HOST_FEATURE_OUT);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_OPEN);
    MD_CHECK(host_files_read(f, &owner, h.handle, 0, 8).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).eof);
    MD_CHECK(status_count(id, true) == 1 && !status_count(id, false));
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);
    MD_CHECK(status_reported_once(id));
    /* Collecting the retained terminal result reports nothing more. */
    MD_CHECK(host_files_take(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);
    MD_CHECK(status_reported_once(id));

    /* Write committed by a stdio owner: the connection, never a pubkey. */
    size_t at = status_log.count;
    h = start_reported(f, &stdio_owner, &stdio_status, &auth, HOST_FILE_WRITE, "status-upload", 3, false, &id);
    ids[1] = id;
    pthread_mutex_lock(&status_log.mu);
    const StatusEvent w = status_log.events[at];
    pthread_mutex_unlock(&status_log.mu);
    MD_CHECK(w.feature == MD_FEATURE_FILES_WRITE && !strcmp(w.owner.kind, "local") && w.owner.connection == 9 &&
             !w.owner.peer[0] && w.transport == HOST_FEATURE_STDIO && w.direction == HOST_FEATURE_IN);
    MD_CHECK(host_files_test_wait(f, &stdio_owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_OPEN);
    MD_CHECK(host_files_write(f, &stdio_owner, h.handle, 0, "abc", 3).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &stdio_owner, HOST_FILE_WRITE, h.handle).next_offset == 3);
    MD_CHECK(host_files_finish(f, &stdio_owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
    HostFileResult done = host_files_test_wait(f, &stdio_owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(done.state == HOST_FILE_COMPLETE && done.published);
    MD_CHECK(status_reported_once(id));

    /* Owner cancel. */
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_WRITE, "status-cancel", 3, false, &id);
    ids[2] = id;
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_OPEN);
    host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_CLOSED);
    MD_CHECK(status_reported_once(id));

    /* Grant revocation, and a lease that stops validating. */
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "abc", 0, false, &id);
    ids[3] = id;
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_OPEN);
    host_files_revoke(f, &owner, MD_FEATURE_FILES_READ);
    host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle);
    MD_CHECK(status_reported_once(id));
    Lease lost = { .valid = true };
    h = start_reported(f, &owner, &http_status, &lost, HOST_FILE_READ, "abc", 0, false, &id);
    ids[4] = id;
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_OPEN);
    atomic_store(&lost.valid, false);
    /* The next service call observes the lost lease; then await retirement. */
    MD_CHECK(host_files_take(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_DENIED);
    host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle);
    MD_CHECK(status_reported_once(id) && !atomic_load(&lost.refs));

    /* Idle expiry, worker open failure and exact-path stat. */
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "abc", 0, false, &id);
    ids[5] = id;
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_OPEN);
    host_files_test_idle(f);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_TIMEOUT);
    MD_CHECK(status_reported_once(id));
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "missing", 0, false, &id);
    ids[6] = id;
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_FAILED);
    MD_CHECK(status_reported_once(id));
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "abc", 0, true, &id);
    ids[7] = id;
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_COMPLETE);
    MD_CHECK(status_reported_once(id));
    for (size_t i = 0; i < 8; ++i)
        for (size_t j = 0; j < i; ++j) MD_CHECK(ids[i] != ids[j]);

    /* A refused begin never reports. */
    at = status_log.count;
    HostFileSpec bad = {HOST_FILE_READ, "nope", "abc", 3, 0, false, &http_status};
    MD_CHECK(host_files_begin(f, &owner, lease(&auth), &bad).code == MD_MCP_NOT_FOUND);
    MD_CHECK(status_log.count == at);

    /* Local Stop by ID: exactly that handle, feature-checked, then gone. */
    HostFileResult keep = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "abc", 0, false, &ids[0]);
    h = start_reported(f, &owner, &http_status, &auth, HOST_FILE_READ, "abc", 0, false, &id);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, keep.handle).state == HOST_FILE_OPEN);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_OPEN);
    MD_CHECK(!host_files_stop_operation(f, MD_FEATURE_FILES_WRITE, id));
    MD_CHECK(!host_files_stop_operation(f, MD_FEATURE_FILES_READ, 0));
    MD_CHECK(!host_files_stop_operation(f, MD_FEATURE_FILES_READ, ids[1]));
    MD_CHECK(host_files_stop_operation(f, MD_FEATURE_FILES_READ, id));
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_NOT_FOUND);
    MD_CHECK(status_reported_once(id) && !host_files_stop_operation(f, MD_FEATURE_FILES_READ, id));
    MD_CHECK(host_files_take(f, &owner, HOST_FILE_READ, keep.handle).state == HOST_FILE_OPEN);
    MD_CHECK(status_count(ids[0], true) == 1 && !status_count(ids[0], false));
    host_files_cancel(f, &owner, HOST_FILE_READ, keep.handle);
    host_files_test_wait(f, &owner, HOST_FILE_READ, keep.handle);
    MD_CHECK(status_reported_once(ids[0]));
}

#ifndef _WIN32
static void make_file(int parent, const char *name, const char *value, mode_t mode) {
    int fd = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    MD_CHECK(fd >= 0 && fchmod(fd, mode) == 0);
    MD_CHECK(write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    MD_CHECK(close(fd) == 0);
}

static bool exists(int dir, const char *name) {
    struct stat st;
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0) return true;
    MD_CHECK(errno == ENOENT);
    return false;
}

static void expect_text(int dir, const char *name, const char *value) {
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
    char buf[16];
    MD_CHECK(fd >= 0 && read(fd, buf, sizeof(buf)) == (ssize_t)strlen(value));
    MD_CHECK(!memcmp(buf, value, strlen(value)) && close(fd) == 0);
}

static size_t stages(int dir) {
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(fd >= 0);
    DIR *scan = fdopendir(fd);
    MD_CHECK(scan);
    size_t n = 0;
    struct dirent *e;
    while ((e = readdir(scan)))
        if (!strncmp(e->d_name, ".metadesk-stage-", 16)) ++n;
    MD_CHECK(closedir(scan) == 0);
    return n;
}

static void clear_directory(int dir) {
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(fd >= 0);
    DIR *scan = fdopendir(fd);
    MD_CHECK(scan);
    struct dirent *e;
    while ((e = readdir(scan))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        MD_CHECK(fstatat(dir, e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0);
        if (S_ISDIR(st.st_mode)) {
            int child = openat(dir, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            MD_CHECK(child >= 0);
            clear_directory(child);
            MD_CHECK(close(child) == 0 && unlinkat(dir, e->d_name, AT_REMOVEDIR) == 0);
        } else MD_CHECK(unlinkat(dir, e->d_name, 0) == 0);
    }
    MD_CHECK(closedir(scan) == 0);
}

#endif

static void expect_sha(HostFileResult r) {
    static const uint8_t expected[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad,
    };
    MD_CHECK(r.has_receipt && !memcmp(r.sha256, expected, sizeof(expected)));
}

static void traversal(HostFiles *f, FixtureDir root, FixtureDir rd) {
    const char *bad[] = {"../escape", "a/../escape", ".", "", "/absolute", "x//y", "x/",
        "a\\b", "a:b", "foo/Con.txt", "AUX", "LPT\xc2\xb2.txt", "end.", "end ",
        "a\t", "\xc0\x80", "\xc2\x85", ".METADESK-STAGE-reserved",
        "a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a"};
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i)
        MD_CHECK(start(f, HOST_FILE_READ, bad[i], 0).code == MD_MCP_INVALID_ARGS);
    HostFileSpec nul = { HOST_FILE_READ, "export", "a\0b", 3, 0, false, NULL };
    MD_CHECK(host_files_begin(f, &owner, lease(&auth), &nul).code == MD_MCP_INVALID_ARGS);
    MD_CHECK(opened(f, HOST_FILE_READ, "link/secret", 0).code == MD_MCP_DENIED);
    MD_CHECK(opened(f, HOST_FILE_READ, "symlink", 0).code == MD_MCP_DENIED);
    MD_CHECK(opened(f, HOST_FILE_READ, "hard", 0).code == MD_MCP_DENIED);
    MD_CHECK(opened(f, HOST_FILE_READ, "original", 0).code == MD_MCP_DENIED);
#ifdef _WIN32
    MD_CHECK(opened(f, HOST_FILE_READ, "sub", 0).code == MD_MCP_DENIED);
#else
    MD_CHECK(opened(f, HOST_FILE_READ, "pipe", 0).code == MD_MCP_DENIED);
    MD_CHECK(fchmodat(rd, "sub", 0777, 0) == 0);
    MD_CHECK(opened(f, HOST_FILE_READ, "sub/secret", 0).code == MD_MCP_DENIED);
    MD_CHECK(fchmodat(rd, "sub", 0700, 0) == 0);
#endif
    MD_CHECK(opened(f, HOST_FILE_WRITE, "shared/no", 0).code == MD_MCP_DENIED);
    MD_CHECK(opened(f, HOST_FILE_WRITE, "symlink", 0).code == MD_MCP_NAME_EXISTS);
    MD_CHECK(opened(f, HOST_FILE_WRITE, "alias/no", 0).code == MD_MCP_DENIED);

    arm(FILE_TEST_PARENT);
    HostFileResult r = start(f, HOST_FILE_READ, "sub/secret", 0);
    MD_CHECK(r.state == HOST_FILE_PENDING);
    entered();
#ifdef _WIN32
    MD_CHECK(!move_dir(rd, "sub", root, "moved"));
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, r.handle).state == HOST_FILE_OPEN);
    host_files_cancel(f, &owner, HOST_FILE_READ, r.handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, r.handle).state == HOST_FILE_CLOSED);
#else
    MD_CHECK(renameat(rd, "sub", root, "moved") == 0 && symlinkat("../outside", rd, "sub") == 0);
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, r.handle).code == MD_MCP_DENIED);
    MD_CHECK(unlinkat(rd, "sub", 0) == 0 && renameat(root, "moved", rd, "sub") == 0);
#endif
}

static void reads(HostFiles *f, FixtureDir rd) {
    HostFileResult h = opened(f, HOST_FILE_READ, "abc", 0);
    MD_CHECK(h.state == HOST_FILE_OPEN && h.size == 3);
    MD_CHECK(host_files_take(f, &viewer, HOST_FILE_READ, h.handle).code == MD_MCP_NOT_FOUND);
    MD_CHECK(host_files_take(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_NOT_FOUND);
    MD_CHECK(host_files_read(f, &owner, h.handle, 1, 2).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_read(f, &owner, h.handle, 0, 2).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).next_offset == 2);
    for (int retry = 0; retry < 2; ++retry) {
        HostFileResult r = host_files_read(f, &owner, h.handle, 0, 2);
        size_t n;
        const uint8_t *p = host_file_chunk_data(r.chunk, &n);
        MD_CHECK(n == 2 && !memcmp(p, "ab", 2) && !r.eof);
        MD_CHECK(host_files_read(f, &owner, h.handle, 2, 8).code == MD_MCP_BUSY);
        host_file_result_clear(&r);
    }
    MD_CHECK(host_files_read(f, &owner, h.handle, 2, 8).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).eof);
    HostFileResult r = host_files_read(f, &owner, h.handle, 2, 8);
    size_t n;
    const uint8_t *p = host_file_chunk_data(r.chunk, &n);
    MD_CHECK(n == 1 && *p == 'c' && r.eof);
    expect_sha(r);
    host_file_result_clear(&r);
    MD_CHECK(host_files_read(f, &owner, h.handle, 3, 8).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).eof);
    r = host_files_read(f, &owner, h.handle, 3, 8);
    host_file_chunk_data(r.chunk, &n);
    MD_CHECK(!n && r.eof);
    host_file_result_clear(&r);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);

    h = opened(f, HOST_FILE_READ, "change", 0);
    MD_CHECK(host_files_read(f, &owner, h.handle, 0, 1).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).next_offset == 1);
#ifdef _WIN32
    resize_file(rd, "change", 1);
#else
    int fd = openat(rd, "change", O_WRONLY | O_CLOEXEC);
    MD_CHECK(fd >= 0 && ftruncate(fd, 1) == 0 && close(fd) == 0);
#endif
    MD_CHECK(host_files_read(f, &owner, h.handle, 1, 1).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_SOURCE_LOST);

    h = opened(f, HOST_FILE_READ, "change", 0);
    arm(FILE_TEST_READ_CHECKED);
    MD_CHECK(host_files_read(f, &owner, h.handle, 0, 1).state == HOST_FILE_PENDING);
    entered();
#ifdef _WIN32
    change_mtime(rd);
#else
    fd = openat(rd, "change", O_WRONLY | O_CLOEXEC);
    const struct timespec replacement[] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = 1}};
    MD_CHECK(fd >= 0 && pwrite(fd, "z", 1, 0) == 1 && futimens(fd, replacement) == 0 && close(fd) == 0);
#endif
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_SOURCE_LOST);

    MD_CHECK(opened(f, HOST_FILE_READ, "large", 0).code == MD_MCP_TOO_LARGE);
    h = start_as(f, &viewer, &auth, HOST_FILE_READ, "large", 0);
    MD_CHECK(host_files_test_wait(f, &viewer, HOST_FILE_READ, h.handle).size == 17 * MIB);
    host_files_cancel(f, &viewer, HOST_FILE_READ, h.handle);
    MD_CHECK(host_files_test_wait(f, &viewer, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);
}

static void writes(HostFiles *f, FixtureDir wr, FixtureDir nested) {
    HostFileResult h = opened(f, HOST_FILE_WRITE, "nested/received", 3);
    MD_CHECK(h.state == HOST_FILE_OPEN && h.size == 3 && stages(nested) == 1);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, h.handle, 0, "abcd", 4).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, h.handle, 0, "ab", 2).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).next_offset == 2);
    MD_CHECK(host_files_write(f, &owner, h.handle, 0, "aa", 2).code == MD_MCP_OFFSET_CONFLICT);
    MD_CHECK(host_files_write(f, &owner, h.handle, 0, "ab", 2).next_offset == 2);
    MD_CHECK(host_files_write(f, &owner, h.handle, 2, "c", 1).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).next_offset == 3);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
    HostFileResult r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.state == HOST_FILE_COMPLETE && r.published && stages(nested) == 0);
    expect_text(nested, "received", "abc");
#ifdef _WIN32
    expect_private(nested, "received");
    HostFileResult single = opened(f, HOST_FILE_WRITE, "x", 0);
    MD_CHECK(single.state == HOST_FILE_OPEN);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, single.handle).state == HOST_FILE_PENDING);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, single.handle).published);
#endif
    expect_sha(r);
    MD_CHECK(host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle).published);
    MD_CHECK(host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle).published);

    h = opened(f, HOST_FILE_WRITE, "raced", 0);
    arm(FILE_TEST_PUBLISHING);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    make_file(wr, "raced", "original", 0600);
    resume(true);
    r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_NAME_EXISTS && !r.published);
    expect_text(wr, "raced", "original");

    h = opened(f, HOST_FILE_WRITE, "claimed", 0);
    arm(FILE_TEST_CLAIMED);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    MD_CHECK(host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
    make_file(wr, "claimed", "existing", 0600);
    resume(true);
    r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_NAME_EXISTS && !r.published);
    expect_text(wr, "claimed", "existing");

    h = opened(f, HOST_FILE_WRITE, "nested/moved-parent", 0);
    arm(FILE_TEST_PUBLISHING);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
#ifdef _WIN32
    MD_CHECK(!move_dir(wr, "nested", wr, "old-nested"));
    resume(true);
    r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.published && exists(nested, "moved-parent") && !stages(nested));
#else
    MD_CHECK(renameat(wr, "nested", wr, "old-nested") == 0 && mkdirat(wr, "nested", 0700) == 0);
    resume(true);
    r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_SOURCE_LOST && !exists(nested, "moved-parent") && !stages(nested));
    MD_CHECK(unlinkat(wr, "nested", AT_REMOVEDIR) == 0 && renameat(wr, "old-nested", wr, "nested") == 0);
#endif

    size_t before = stages(wr);
    arm(FILE_TEST_STAGED);
    h = start(f, HOST_FILE_WRITE, "failing", MD_MCP_FILE_MAX);
    entered();
    MD_CHECK(stages(wr) == before+1 && !exists(wr, "failing"));
    resume(false);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_IO_ERROR);
    MD_CHECK(stages(wr) == before && !exists(wr, "failing"));

    h = opened(f, HOST_FILE_WRITE, "cancelled", 0);
    arm(FILE_TEST_PUBLISHING);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    MD_CHECK(host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
    resume(true);
    r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.state == HOST_FILE_CLOSED && !r.published && !exists(wr, "cancelled") && stages(wr) == before);

    Lease revocable = { .valid = true };
    h = start_as(f, &owner, &revocable, HOST_FILE_WRITE, "revoked", 0);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_OPEN);
    arm(FILE_TEST_PUBLISHING);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    atomic_store(&revocable.valid, false);
    host_files_revoke(f, &owner, MD_FEATURE_FILES_WRITE);
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).code == MD_MCP_NOT_FOUND);
    MD_CHECK(!atomic_load(&revocable.refs) && !exists(wr, "revoked") && stages(wr) == before);

    h = opened(f, HOST_FILE_WRITE, "published", 0);
    arm(FILE_TEST_PUBLISHED);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    MD_CHECK(exists(wr, "published"));
    MD_CHECK(host_files_cancel(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_PENDING);
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle).state == HOST_FILE_COMPLETE);

    h = opened(f, HOST_FILE_WRITE, "not-durable", 0);
    arm(FILE_TEST_PUBLISHED);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    entered();
    resume(false);
    r = host_files_test_wait(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_IO_ERROR && r.published && exists(wr, "not-durable"));
    r = host_files_finish(f, &owner, HOST_FILE_WRITE, h.handle);
    MD_CHECK(r.code == MD_MCP_IO_ERROR && r.published && stages(wr) == before);
}

static void quota(HostFiles *f) {
    HostFileResult h[8];
    MD_CHECK(start(f, HOST_FILE_WRITE, "too-big", 17*MIB).code == MD_MCP_TOO_LARGE);
    MD_CHECK(start_as(f, &viewer, &auth, HOST_FILE_WRITE, "large", 65*MIB).code == MD_MCP_TOO_LARGE);
    for (size_t i = 0; i < 4; ++i) {
        char name[] = "reservation0";
        name[11] += (char)i;
        h[i] = start_as(f, &viewer, &auth, HOST_FILE_WRITE, name, 64*MIB);
        MD_CHECK(h[i].state == HOST_FILE_PENDING);
    }
    MD_CHECK(start(f, HOST_FILE_READ, "abc", 0).code == MD_MCP_BUSY);
    MD_CHECK(start_as(f, &other, &auth, HOST_FILE_WRITE, "extra", 1).code == MD_MCP_BUSY);
    for (size_t i = 4; i < 8; ++i) {
        h[i] = start_as(f, &other, &auth, HOST_FILE_READ, "abc", 0);
        MD_CHECK(h[i].state == HOST_FILE_PENDING);
    }
    HostOperationOwner third = other;
    strcpy(third.id.viewer.peer, "third");
    MD_CHECK(start_as(f, &third, &auth, HOST_FILE_READ, "abc", 0).code == MD_MCP_BUSY);
    for (size_t i = 0; i < 8; ++i) {
        const HostOperationOwner *o = i < 4 ? &viewer : &other;
        HostFileDirection d = i < 4 ? HOST_FILE_WRITE : HOST_FILE_READ;
        host_files_cancel(f, o, d, h[i].handle);
        MD_CHECK(host_files_test_wait(f, o, d, h[i].handle).state == HOST_FILE_CLOSED);
    }
    host_files_test_committed(f, 512ull*MIB);
    MD_CHECK(start(f, HOST_FILE_WRITE, "daily", 1).code == MD_MCP_BUSY);
    host_files_test_wall_day(f, -1);
    MD_CHECK(start(f, HOST_FILE_WRITE, "daily", 1).code == MD_MCP_BUSY);
    host_files_test_wall_day(f, 0);
    MD_CHECK(start(f, HOST_FILE_WRITE, "daily", 1).code == MD_MCP_BUSY);
    host_files_test_wall_day(f, 1);
    h[0] = opened(f, HOST_FILE_WRITE, "daily", 1);
    MD_CHECK(h[0].state == HOST_FILE_OPEN);
    host_files_write(f, &owner, h[0].handle, 0, "a", 1);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h[0].handle).next_offset == 1);
    host_files_test_committed(f, 512ull*MIB);
    host_files_finish(f, &owner, HOST_FILE_WRITE, h[0].handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, h[0].handle).code == MD_MCP_BUSY);
    host_files_test_committed(f, 0);
}

void host_clipboard_test_wait(HostFiles *, const HostOperationOwner *, HostFileDirection);

static void batch_open_two(HostFiles *f, const char *one, const char *two) {
    MD_CHECK(host_clipboard_begin(f, &viewer, lease(&auth), HOST_FILE_WRITE, NULL, 2, 0) == MD_MCP_OK);
    MD_CHECK(host_clipboard_open_write(f, &viewer, 0, one, 0) == MD_MCP_OK);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);
    MD_CHECK(host_clipboard_open_write(f, &viewer, 1, two, 0) == MD_MCP_OK);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);
}

static void clipboard_commit_cases(HostFiles *f, FixtureDir wr) {
    size_t before = stages(wr);
    batch_open_two(f, "preflight-one", "preflight-two");
    make_file(wr, "preflight-two", "existing", 0600);
    MD_CHECK(host_clipboard_commit(f, &viewer) == MD_MCP_OK);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);
    HostClipboardResult r = host_clipboard_take(f, &viewer, HOST_FILE_WRITE);
    MD_CHECK(r.state == HOST_CLIPBOARD_FAILED && r.code == MD_MCP_NAME_EXISTS &&
             r.published == 0 && r.failed_index == 1);
    MD_CHECK(!exists(wr, "preflight-one") && stages(wr) == before);
    expect_text(wr, "preflight-two", "existing");
    host_clipboard_cancel(f, &viewer, HOST_FILE_WRITE);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);

    batch_open_two(f, "partial-one", "partial-two");
    arm(FILE_TEST_PUBLISHED);
    MD_CHECK(host_clipboard_commit(f, &viewer) == MD_MCP_OK);
    entered(); /* first publish has happened, all destinations were preflighted */
    make_file(wr, "partial-two", "racer", 0600);
    resume(true);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);
    r = host_clipboard_take(f, &viewer, HOST_FILE_WRITE);
    MD_CHECK(r.state == HOST_CLIPBOARD_FAILED && r.code == MD_MCP_NAME_EXISTS &&
             r.published == 1 && r.failed_index == 1);
    MD_CHECK(exists(wr, "partial-one") && stages(wr) == before);
    expect_text(wr, "partial-two", "racer");
    host_clipboard_cancel(f, &viewer, HOST_FILE_WRITE);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);

    MD_CHECK(host_clipboard_begin(f, &viewer, lease(&auth), HOST_FILE_WRITE, NULL, 2, 0) == MD_MCP_OK);
    arm(FILE_TEST_STAGED);
    MD_CHECK(host_clipboard_open_write(f, &viewer, 0, "revoked-batch", 0) == MD_MCP_OK);
    entered();
    host_files_revoke(f, &viewer, MD_FEATURE_FILES_WRITE);
    resume(true);
    host_clipboard_test_wait(f, &viewer, HOST_FILE_WRITE);
    r = host_clipboard_take(f, &viewer, HOST_FILE_WRITE);
    MD_CHECK(r.code == MD_MCP_NOT_FOUND && !exists(wr, "revoked-batch") && stages(wr) == before);
}

int main(void) {
#ifdef _WIN32
    char root[MAX_PATH], cwd[MAX_PATH], rd[MAX_PATH], wr[MAX_PATH], outside[MAX_PATH];
    char nested[MAX_PATH], sub[MAX_PATH], shared[MAX_PATH], a[MAX_PATH], b[MAX_PATH];
    const char *path = root;
    DWORD cwd_len = GetCurrentDirectoryA(MAX_PATH, cwd);
    if (!cwd_len || cwd_len >= MAX_PATH || !GetTempFileNameA(cwd, "mdf", 0, root) ||
        !DeleteFileA(root)) return 1;
    make_dir(root, true);
    make_dir(fixture_path(root, "export", rd), true);
    make_dir(fixture_path(root, "drop", wr), true);
    make_dir(fixture_path(root, "outside", outside), true);
    make_dir(fixture_path(rd, "sub", sub), true);
    make_dir(fixture_path(wr, "nested", nested), true);
    make_dir(fixture_path(wr, "shared", shared), false);

    make_file(rd, "abc", "abc", 0600);
    make_file(rd, "change", "abc", 0600);
    make_file(rd, "original", "hardlinked", 0600);
    make_file(sub, "secret", "allowed", 0600);
    make_file(outside, "secret", "outside", 0600);
    make_file(rd, "large", "", 0600);
    resize_file(rd, "large", 17*MIB);
    junction(fixture_path(rd, "link", a), outside);
    junction(fixture_path(rd, "symlink", a), outside);
    junction(fixture_path(wr, "alias", a), outside);
    junction(fixture_path(wr, "symlink", a), rd);
    MD_CHECK(CreateHardLinkA(fixture_path(rd, "hard", a), fixture_path(rd, "original", b), NULL));
    make_file(rd, STALE, "not a write root", 0600);
    make_file(wr, STALE, "", 0600);
    make_file(nested, STALE, "", 0600);
    make_file(outside, STALE, "outside", 0600);
    make_file(shared, STALE, "not private", 0600);
    make_file(wr, FAKE, "invalid ACL", 0644);
    junction(fixture_path(wr, LINK, a), outside);
    MD_CHECK(CreateHardLinkA(fixture_path(wr, ".metadesk-stage-00112233445566778899aabbccddeefc", a),
                            fixture_path(rd, STALE, b), NULL));
    make_dir(fixture_path(wr, ".metadesk-stage-00112233445566778899aabbccddeefd", a), true);
    make_file(wr, ".metadesk-stage-wrong", "not ours", 0600);
    make_dir(fixture_path(root, "runtime", a), true);
    MD_CHECK(SetEnvironmentVariableA("LOCALAPPDATA", a));
    for (char *p = root; *p; ++p) if (*p == '\\') *p = '/';
#else
    char temp[] = "host-files.XXXXXX";
    MD_CHECK(mkdtemp(temp));
    char *path = realpath(temp, NULL);
    MD_CHECK(path);
    int root = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(root >= 0);
    MD_CHECK(mkdirat(root, "export", 0700) == 0 && mkdirat(root, "drop", 0700) == 0 &&
             mkdirat(root, "outside", 0700) == 0);
    int rd = openat(root, "export", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int wr = openat(root, "drop", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int outside = openat(root, "outside", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(rd >= 0 && wr >= 0 && outside >= 0);
    MD_CHECK(mkdirat(rd, "sub", 0700) == 0 && mkdirat(wr, "nested", 0700) == 0 &&
             mkdirat(wr, "shared", 0755) == 0);
    int nested = openat(wr, "nested", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int sub = openat(rd, "sub", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int shared = openat(wr, "shared", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(nested >= 0 && sub >= 0 && shared >= 0 && fchmod(shared, 0755) == 0);
    make_file(rd, "abc", "abc", 0600);
    make_file(rd, "change", "abc", 0600);
    make_file(rd, "original", "hardlinked", 0600);
    make_file(sub, "secret", "allowed", 0600);
    make_file(outside, "secret", "outside", 0600);
    make_file(rd, "large", "", 0600);
    int large = openat(rd, "large", O_WRONLY | O_CLOEXEC);
    MD_CHECK(large >= 0 && ftruncate(large, 17*MIB) == 0 && close(large) == 0);
    MD_CHECK(symlinkat("../outside", rd, "link") == 0 && symlinkat("abc", rd, "symlink") == 0 &&
             symlinkat("../outside", wr, "alias") == 0 && symlinkat("../export/abc", wr, "symlink") == 0);
    MD_CHECK(linkat(rd, "original", rd, "hard", 0) == 0 && mkfifoat(rd, "pipe", 0600) == 0);

    make_file(rd, STALE, "not a write root", 0600);
    make_file(wr, STALE, "", 0600);
    make_file(nested, STALE, "", 0000); /* restrictive umask, crash before fchmod */
    make_file(outside, STALE, "outside", 0600);
    make_file(shared, STALE, "not private", 0600);
    make_file(wr, FAKE, "invalid mode", 0644);
    MD_CHECK(symlinkat("../outside/secret", wr, LINK) == 0);
    MD_CHECK(linkat(rd, STALE, wr, ".metadesk-stage-00112233445566778899aabbccddeefc", 0) == 0);
    MD_CHECK(mkdirat(wr, ".metadesk-stage-00112233445566778899aabbccddeefd", 0700) == 0);
    make_file(wr, ".metadesk-stage-wrong", "not ours", 0600);

#endif

    MdCapabilityPolicy policy = {
        .enabled = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE, .read_count = 1, .write_count = 1,
        .read_roots = {{.id = "export"}}, .write_roots = {{.id = "drop"}}, .clipboard_drop = "drop",
    };
    MD_CHECK(snprintf(policy.read_roots[0].path, MD_POLICY_PATH_MAX, "%s/export", path) < MD_POLICY_PATH_MAX);
    MD_CHECK(snprintf(policy.write_roots[0].path, MD_POLICY_PATH_MAX, "%s/drop", path) < MD_POLICY_PATH_MAX);
#ifdef _WIN32
    junction(fixture_path(root, "drop-alias", a), wr);
    char alias[MD_POLICY_PATH_MAX];
    snprintf(alias, sizeof(alias), "%s/drop-alias", path);
    FileRoot *alias_root = file_root_pin(alias, HOST_FILE_WRITE, NULL);
    MD_CHECK(!alias_root);
    file_root_close(alias_root);
    HostInstanceLock lock = {0};
    MD_CHECK(!host_files_create(&policy, 123, &lock) && exists(wr, STALE));
    if (!host_instance_lock(&lock, true)) return 1;
#else
    /* Existing aliases also fail policy separation, not just the root pin. */
    MD_CHECK(symlinkat("drop", root, "drop-alias") == 0);
    char config[MD_POLICY_PATH_MAX], json[2 * MD_POLICY_PATH_MAX + 128];
    MD_CHECK(snprintf(config, sizeof(config), "%s/policy.json", path) < (int)sizeof(config));
    MD_CHECK(snprintf(json, sizeof(json), "{\"v\":1,\"read_roots\":[{\"id\":\"export\",\"path\":\"%s/drop-alias\"}],"
        "\"write_roots\":[{\"id\":\"drop\",\"path\":\"%s/drop\"}]}", path, path) < (int)sizeof(json));
    make_file(root, "policy.json", json, 0600);
    MdCapabilityPolicy rejected;
    MD_CHECK(!md_capability_policy_load(config, &rejected));
    HostInstanceLock lock = { .fd = -1, .dir_fd = root };
    MD_CHECK(!host_files_create(&policy, 123, &lock) && exists(wr, STALE));
    lock.fd = openat(root, "instance.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    MD_CHECK(lock.fd >= 0 && flock(lock.fd, LOCK_EX | LOCK_NB) == 0);
#endif
    MD_CHECK(md_cond_init_monotonic(&barrier.cv) == 0);
    host_files_test_hook = hook;
    HostFiles *f = host_files_create(&policy, 123, &lock);
    MD_CHECK(f && host_files_ready(f) == policy.enabled);
    if (!f || host_files_ready(f) != policy.enabled) return md_test_report();
    host_files_set_activity(f, (HostFileActivity){.data = &status_log, .started = status_started, .finished = status_finished});
    MD_CHECK(!exists(wr, STALE) && !exists(nested, STALE));
    MD_CHECK(exists(wr, FAKE) && exists(wr, LINK) && exists(rd, STALE) && exists(shared, STALE) &&
             exists(wr, ".metadesk-stage-00112233445566778899aabbccddeefc") &&
             exists(wr, ".metadesk-stage-00112233445566778899aabbccddeefd") &&
             exists(wr, ".metadesk-stage-wrong") && exists(outside, STALE));
    char id[33];
    MD_CHECK(host_files_clipboard_root(f, id) && !strcmp(id, "drop"));
    HostFileResult live = opened(f, HOST_FILE_WRITE, "nested/live", 0);
    MD_CHECK(live.state == HOST_FILE_OPEN && stages(nested) == 1);
#ifdef _WIN32
    /* Reuse the held instance lease: the independent recovery lease must
     * still exclude a second service aimed at an overlapping nested root. */
    HostInstanceLock second = lock;
#else
    HostInstanceLock second = { .dir_fd = root,
        .fd = openat(root, "second-instance.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600) };
    MD_CHECK(second.fd >= 0 && flock(second.fd, LOCK_EX | LOCK_NB) == 0);
#endif
    MdCapabilityPolicy competing = policy;
    competing.enabled = MD_FEATURE_FILES_WRITE;
    MD_CHECK(snprintf(competing.write_roots[0].path, MD_POLICY_PATH_MAX, "%s/drop/nested", path) < MD_POLICY_PATH_MAX);
    MD_CHECK(!host_files_create(&competing, 456, &second) && stages(nested) == 1);
#ifndef _WIN32
    MD_CHECK(close(second.fd) == 0);
#endif
    host_files_cancel(f, &owner, HOST_FILE_WRITE, live.handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, live.handle).state == HOST_FILE_CLOSED);
    traversal(f, root, rd);
    reads(f, rd);
    writes(f, wr, nested);
    clipboard_commit_cases(f, wr);
    quota(f);
    status_reports(f);

    arm(FILE_TEST_PARENT);
    HostFileResult h = start(f, HOST_FILE_READ, "abc", 0);
    entered();
#ifdef _WIN32
    MD_CHECK(!move_dir(root, "export", root, "export-old"));
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_OPEN);
    host_files_cancel(f, &owner, HOST_FILE_READ, h.handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);
#else
    MD_CHECK(renameat(root, "export", root, "export-old") == 0 && mkdirat(root, "export", 0700) == 0);
    resume(true);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_UNAVAILABLE);
    MD_CHECK(!(host_files_ready(f) & MD_FEATURE_FILES_READ));
    MD_CHECK(host_files_eligible(f) & MD_FEATURE_FILES_READ);
    MD_CHECK(unlinkat(root, "export", AT_REMOVEDIR) == 0);
    MD_CHECK(symlinkat("export-old", root, "export") == 0);
    h = start(f, HOST_FILE_READ, "abc", 0);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).code == MD_MCP_UNAVAILABLE);
    MD_CHECK(unlinkat(root, "export", 0) == 0 && renameat(root, "export-old", root, "export") == 0);
    h = opened(f, HOST_FILE_READ, "abc", 0);
    MD_CHECK(h.state == HOST_FILE_OPEN && (host_files_ready(f) & MD_FEATURE_FILES_READ));
    host_files_cancel(f, &owner, HOST_FILE_READ, h.handle);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_READ, h.handle).state == HOST_FILE_CLOSED);

#endif

    h = opened(f, HOST_FILE_WRITE, "shutdown", 0);
    MD_CHECK(h.state == HOST_FILE_OPEN);
    /* The service fence finishes reported handles: idle and stuck in I/O. */
    uint64_t fenced_id, stalled_id;
    size_t before = stages(wr);
    HostFileResult fenced = start_reported(f, &owner, &http_status, &auth, HOST_FILE_WRITE, "fenced", 0, false, &fenced_id);
    MD_CHECK(host_files_test_wait(f, &owner, HOST_FILE_WRITE, fenced.handle).state == HOST_FILE_OPEN);
    arm(FILE_TEST_STAGED);
    MD_CHECK(start_reported(f, &owner, &http_status, &auth, HOST_FILE_WRITE, "stalled", 0, false,
                            &stalled_id).state == HOST_FILE_PENDING);
    entered();
    host_files_test_expire_io(f);
    MD_CHECK(!host_files_ready(f) && start(f, HOST_FILE_WRITE, "stopped", 0).code == MD_MCP_UNAVAILABLE);
    resume(true);
    host_files_destroy(f);
    MD_CHECK(status_reported_once(fenced_id) && status_reported_once(stalled_id));
    MD_CHECK(stages(wr) == before-1 && !exists(wr, "shutdown") && !exists(wr, "stalled") &&
             !exists(wr, "fenced") && exists(wr, "published"));
    MD_CHECK(!atomic_load(&auth.refs));
#ifdef _WIN32
    host_instance_unlock(&lock);
#else
    MD_CHECK(close(lock.fd) == 0);
#endif
    MD_CHECK(pthread_cond_destroy(&barrier.cv) == 0 && pthread_mutex_destroy(&barrier.mu) == 0);
#ifdef _WIN32
    clear_directory(root);
    MD_CHECK(RemoveDirectoryA(root));
#else
    MD_CHECK(close(rd) == 0 && close(wr) == 0 && close(outside) == 0 && close(nested) == 0 &&
             close(sub) == 0 && close(shared) == 0);
    clear_directory(root);
    MD_CHECK(close(root) == 0 && rmdir(path) == 0);
    free(path);
#endif
    return md_test_report();
}
