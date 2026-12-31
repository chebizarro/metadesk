#include "file_root.h"
#include "md_time.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#define OPEN_MAX_HOST 8
#define OPEN_MAX_AUTHORITY 4
#define TERMINALS 32
#define STAGED_MAX (256ull * 1024 * 1024)
#define DAILY_MAX (512ull * 1024 * 1024)
#define SECOND 1000000000ull
#define IDLE (60 * SECOND)
#define LIFETIME (30 * 60 * SECOND)
#define DRAIN (2 * SECOND)

typedef enum { JOB_NONE, JOB_OPEN, JOB_READ, JOB_WRITE, JOB_FINISH } Job;

typedef struct {
    FileRoot *backend;
    char id[33];
    char path[MD_POLICY_PATH_MAX];
} Root;

struct HostFileChunk {
    atomic_uint refs;
    size_t size;
    uint8_t bytes[];
};

typedef struct {
    HostOperationOwner owner;
    HostFileLease lease;
    HostFileDirection direction;
    Root *root;
    char path[HOST_FILE_PATH_MAX + 1];
    uint64_t reservation, born, progress, sequence, deadline;
    HostFileResult result;
    Job job;
    MdMcpCode cancel;
    bool running, revoked, publish_claimed, stat_only;
    size_t request_size;
    uint64_t request_offset;
    HostFileChunk *input;
    Job last;
    size_t last_size;
    HostFileChunk *last_write;
    /* Worker-owned until the slot is retired. */
    FileTransfer *transfer;
    EVP_MD_CTX *hash;
    uint64_t activity; /* local status ID, zero when not reported */
    HostFeatureOwner status;
} Slot;

typedef struct {
    HostOperationOwner owner;
    HostFileLease lease;
    HostFileDirection direction;
    uint64_t expires;
    HostFileResult result;
} Terminal;

typedef enum { BATCH_IDLE, BATCH_PIN, BATCH_OPEN, BATCH_READ, BATCH_WRITE, BATCH_COMMIT } BatchJob;
typedef struct {
    FileRoot *source;
    FileTransfer *file;
    EVP_MD_CTX *hash;
    HostFileResult result;
    char name[HOST_CLIPBOARD_NAME_MAX + 1];
} BatchEntry;
typedef struct {
    HostOperationOwner owner;
    HostFileLease lease;
    HostFileDirection direction;
    HostClipboardResult result;
    MdClipboardFiles local;
    Root *root;
    BatchEntry entries[MD_CLIPBOARD_MAX_FILES];
    BatchJob job;
    size_t index, length;
    uint64_t offset, declared, progress, deadline, born;
    HostFileChunk *input;
    bool used, running, cancelled, cleaned;
} Batch;

struct HostFiles {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t worker;
    atomic_uint refs;
#ifdef _WIN32
    HANDLE instance_handle, recovery_handle;
#else
    int instance_fd, recovery_fd;
#endif
    bool stopping, exited, joined;
    uint64_t generation, sequence, staged, committed, activity;
    HostFileActivity activity_sink;
    unsigned lost_roots[2];
    time_t day;
#ifdef HOST_FILES_TEST
    time_t test_day;
#endif
    Root roots[2][MD_POLICY_ROOT_MAX];
    char clipboard_drop[33];
    bool clipboard_read;
    Slot slots[OPEN_MAX_HOST];
    Batch batches[2];
    Terminal terminals[TERMINALS];
};

#ifdef HOST_FILES_TEST
bool (*host_files_test_hook)(FileTestPoint);
void (*host_files_test_log)(const char *line);
#endif

bool file_root_refuse(char *why, const char *fmt, ...) {
    if (why && !why[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(why, FILE_ROOT_WHY_MAX, fmt, ap);
        va_end(ap);
    }
    return false;
}

/* Operators see one line per refused root, with the check that failed. */
static void root_disabled(HostFileDirection d, const char *id, const char *why) {
    char line[64 + 33 + FILE_ROOT_WHY_MAX];
    snprintf(line, sizeof(line), "host[files]: %s root '%.32s' disabled: %.255s",
             d == HOST_FILE_READ ? "read" : "write", id, why[0] ? why : "unknown reason");
    fprintf(stderr, "%s\n", line);
#ifdef HOST_FILES_TEST
    if (host_files_test_log) host_files_test_log(line);
#endif
}

static uint32_t feature(HostFileDirection d) {
    return d == HOST_FILE_READ ? MD_FEATURE_FILES_READ : MD_FEATURE_FILES_WRITE;
}

static const char *peer(const HostOperationOwner *o) {
    return o->kind == HOST_OWNER_HTTP ? o->id.http_peer :
           o->kind == HOST_OWNER_VIEWER ? o->id.viewer.peer : NULL;
}

static bool same_authority(const HostOperationOwner *a, const HostOperationOwner *b) {
    const char *x = peer(a), *y = peer(b);
    return host_operation_owner_matches(a, b) || (x && y && !strcmp(x, y));
}

static HostFileChunk *chunk_new(const void *data, size_t size) {
    HostFileChunk *c = malloc(sizeof(*c) + size);
    if (!c) return NULL;
    atomic_init(&c->refs, 1);
    c->size = size;
    if (data) memcpy(c->bytes, data, size);
    return c;
}

static void chunk_drop(HostFileChunk *c) {
    if (c && atomic_fetch_sub(&c->refs, 1) == 1) free(c);
}

const uint8_t *host_file_chunk_data(const HostFileChunk *c, size_t *size) {
    *size = c ? c->size : 0;
    return c ? c->bytes : NULL;
}

void host_file_result_clear(HostFileResult *r) {
    chunk_drop(r->chunk);
    r->chunk = NULL;
}

static HostFileResult failure(MdMcpCode code) {
    return (HostFileResult){ .state = HOST_FILE_FAILED, .code = code };
}

static unsigned ascii_upper(unsigned c) {
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

static bool prefix(const char *p, size_t n, const char *upper) {
    size_t len = strlen(upper);
    if (n < len) return false;
    for (size_t i = 0; i < len; ++i)
        if (ascii_upper((unsigned char)p[i]) != (unsigned char)upper[i]) return false;
    return true;
}

static bool valid_component(const char *p, size_t n) {
    if (!n || p[n-1] == '.' || p[n-1] == ' ' || prefix(p, n, ".METADESK-STAGE-")) return false;
    size_t stem = 0;
    while (stem < n && p[stem] != '.') ++stem;
    while (stem && p[stem-1] == ' ') --stem;
    if (stem == 3 && (prefix(p, stem, "CON") || prefix(p, stem, "PRN") ||
                      prefix(p, stem, "AUX") || prefix(p, stem, "NUL"))) return false;
    if ((stem == 6 && prefix(p, stem, "CONIN$")) ||
        (stem == 7 && prefix(p, stem, "CONOUT$"))) return false;
    if (prefix(p, stem, "COM") || prefix(p, stem, "LPT")) {
        if (stem == 4 && p[3] >= '0' && p[3] <= '9') return false;
        if (stem == 5 && (unsigned char)p[3] == 0xc2 &&
            ((unsigned char)p[4] == 0xb9 || (unsigned char)p[4] == 0xb2 ||
             (unsigned char)p[4] == 0xb3)) return false;
    }
    return true;
}

static bool valid_path(const char *p, size_t n) {
    if (!p || !n || n > HOST_FILE_PATH_MAX) return false;
    size_t start = 0;
    unsigned depth = 1;
    for (size_t i = 0; i < n;) {
        unsigned c = (unsigned char)p[i++];
        if (c == '/') {
            if (!valid_component(p + start, i - start - 1) || ++depth > HOST_FILE_DEPTH_MAX)
                return false;
            start = i;
        } else if (c < 0x80) {
            if (c < 32 || c == 127 || strchr("\\:\"<>|?*", (int)c)) return false;
        } else {
            unsigned left, min;
            if (c >= 0xc2 && c <= 0xdf) { c &= 31; left = 1; min = 0x80; }
            else if (c >= 0xe0 && c <= 0xef) { c &= 15; left = 2; min = 0x800; }
            else if (c >= 0xf0 && c <= 0xf4) { c &= 7; left = 3; min = 0x10000; }
            else return false;
            if (left > n-i) return false;
            while (left--) {
                unsigned byte = (unsigned char)p[i++];
                if ((byte & 0xc0) != 0x80) return false;
                c = (c << 6) | (byte & 63);
            }
            if (c < min || c <= 0x9f || (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff)
                return false;
        }
    }
    return valid_component(p + start, n-start);
}

static Root *find_root(HostFiles *f, HostFileDirection d, const char *id) {
    for (size_t i = 0; i < MD_POLICY_ROOT_MAX; ++i)
        if (f->roots[d][i].id[0] && !strcmp(f->roots[d][i].id, id)) return &f->roots[d][i];
    return NULL;
}

static void roll_day(HostFiles *f) {
    time_t now = time(NULL);
    if (now < 0) return;
    time_t day = now / 86400;
#ifdef HOST_FILES_TEST
    if (f->test_day) day = f->test_day;
#endif
    if (day > f->day) { f->day = day; f->committed = 0; }
}

static void clear_terminal(Terminal *t) {
    if (t->result.handle[0]) t->lease.release(t->lease.data);
    *t = (Terminal){0};
}

static void cancel_slot(Slot *s, MdMcpCode why, uint64_t now) {
    if (!s->cancel) {
        s->cancel = why;
        if (s->running && s->deadline > now + DRAIN) s->deadline = now + DRAIN;
    }
}

static void fence_locked(HostFiles *f) {
    f->stopping = true;
    uint64_t now = md_monotonic_ns();
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i)
        if (f->slots[i].result.handle[0]) cancel_slot(&f->slots[i], MD_MCP_CANCELLED, now);
    for (size_t i = 0; i < 2; ++i)
        if (f->batches[i].used) f->batches[i].cancelled = true;
    pthread_cond_broadcast(&f->cv);
}

static uint64_t expire_locked(HostFiles *f, uint64_t now) {
    uint64_t wake = UINT64_MAX;
    for (size_t i = 0; i < TERMINALS; ++i) {
        Terminal *t = &f->terminals[i];
        if (!t->result.handle[0]) continue;
        if (now >= t->expires || !t->lease.valid(t->lease.data)) clear_terminal(t);
        else if (t->expires < wake) wake = t->expires;
    }
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i) {
        Slot *s = &f->slots[i];
        if (!s->result.handle[0]) continue;
        if (s->running && now >= s->deadline) fence_locked(f);
        uint64_t deadline = s->progress + IDLE;
        if (deadline > s->born + LIFETIME) deadline = s->born + LIFETIME;
        if (now >= deadline) cancel_slot(s, MD_MCP_TIMEOUT, now);
        else if (!s->lease.valid(s->lease.data)) {
            s->revoked = true;
            cancel_slot(s, MD_MCP_DENIED, now);
        }
        else if (deadline < wake) wake = deadline;
        if (s->cancel) pthread_cond_signal(&f->cv);
    }
    for (size_t i = 0; i < 2; ++i) {
        Batch *b = &f->batches[i];
        if (!b->used) continue;
        if (b->running && now >= b->deadline) fence_locked(f);
        uint64_t deadline = b->progress + IDLE;
        if (deadline > b->born + LIFETIME) deadline = b->born + LIFETIME;
        if (now >= deadline || !b->lease.valid(b->lease.data)) b->cancelled = true;
        if (deadline < wake) wake = deadline;
        if (b->cancelled) pthread_cond_signal(&f->cv);
    }
    return wake;
}

/* Every active slot leaves through retire(), under f->mu: report there. */
static void report_activity(HostFiles *f, const Slot *s, bool started) {
    const HostFileActivity *sink = &f->activity_sink;
    if (!s->activity) return;
    if (!started) {
        if (sink->finished) sink->finished(sink->data, feature(s->direction), s->activity, s->owner.generation);
    } else if (sink->started) {
        HostFeatureTransport transport = s->owner.kind == HOST_OWNER_STDIO ? HOST_FEATURE_STDIO :
            s->owner.kind == HOST_OWNER_HTTP ? HOST_FEATURE_HTTP : HOST_FEATURE_STREAM;
        sink->started(sink->data, feature(s->direction), s->activity, s->owner.generation, &s->status,
                      transport, s->direction == HOST_FILE_WRITE ? HOST_FEATURE_IN : HOST_FEATURE_OUT);
    }
}

static void retire(HostFiles *f, Slot *s, HostFileResult r, bool cleaned) {
    report_activity(f, s, false);
    Terminal *oldest = &f->terminals[0];
    for (size_t i = 0; i < TERMINALS; ++i) {
        Terminal *t = &f->terminals[i];
        if (!t->result.handle[0]) { oldest = t; break; }
        if (t->expires < oldest->expires) oldest = t;
    }
    clear_terminal(oldest);
    host_file_result_clear(&r);
    *oldest = (Terminal){ .owner = s->owner, .lease = s->lease, .direction = s->direction,
                          .expires = md_monotonic_ns() + IDLE, .result = r };
    if (cleaned) f->staged -= s->reservation;
    if (s->revoked) clear_terminal(oldest);
    chunk_drop(s->input);
    chunk_drop(s->last_write);
    host_file_result_clear(&s->result);
    *s = (Slot){0};
}

static MdMcpCode permit(HostFiles *f, Slot *s, bool publishing) {
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    MdMcpCode code = s->cancel;
    if (!code && publishing) {
        roll_day(f);
        if (s->reservation > DAILY_MAX - f->committed) code = MD_MCP_BUSY;
        else s->publish_claimed = true;
    }
    pthread_mutex_unlock(&f->mu);
    return code;
}

static bool receipt(Slot *s, HostFileResult *r) {
    if (!r->has_receipt)
        r->has_receipt = EVP_DigestFinal_ex(s->hash, r->sha256, NULL) == 1;
    return r->has_receipt;
}

static MdMcpCode execute(HostFiles *f, Slot *s, HostFileResult *r) {
    MdMcpCode code = permit(f, s, false);
    if (code) return code;
    switch (s->job) {
    case JOB_OPEN: {
        code = file_root_open(s->root->backend, s->path, r->handle, &s->transfer, &r->size);
        if (code || s->stat_only) return code;
        uint64_t limit = s->owner.kind == HOST_OWNER_VIEWER ? HOST_FILE_STREAM_MAX : MD_MCP_FILE_MAX;
        if (r->size > limit) return MD_MCP_TOO_LARGE;
        s->hash = EVP_MD_CTX_new();
        return s->hash && EVP_DigestInit_ex(s->hash, EVP_sha256(), NULL) == 1 ?
            MD_MCP_OK : MD_MCP_IO_ERROR;
    }
    case JOB_READ: {
        uint64_t remaining = r->size - r->next_offset;
        size_t n = remaining < s->request_size ? (size_t)remaining : s->request_size;
        r->chunk = chunk_new(NULL, n);
        if (!r->chunk) return MD_MCP_IO_ERROR;
        r->offset = r->next_offset;
        code = file_root_read(s->transfer, r->offset, r->chunk->bytes, n);
        if (code) return code;
        if (n && EVP_DigestUpdate(s->hash, r->chunk->bytes, n) != 1) return MD_MCP_IO_ERROR;
        r->next_offset += n;
        r->eof = r->next_offset == r->size;
        return !r->eof || receipt(s, r) ? MD_MCP_OK : MD_MCP_IO_ERROR;
    }
    case JOB_WRITE:
        code = file_root_append(s->transfer, r->next_offset, s->input->bytes, s->input->size);
        if (code) return code;
        if (EVP_DigestUpdate(s->hash, s->input->bytes, s->input->size) != 1) return MD_MCP_IO_ERROR;
        r->offset = r->next_offset;
        r->next_offset += s->input->size;
        return MD_MCP_OK;
    case JOB_FINISH:
        if (s->direction == HOST_FILE_READ) return MD_MCP_OK;
        code = file_root_prepare(s->transfer);
        if (code) return code;
        if (!receipt(s, r)) return MD_MCP_IO_ERROR;
        /* Atomically claim the right to attempt publication against cancel.
         * The claim is not a successful upload; only rename commits bytes.
         * After the claim a cancel must collect the actual native outcome. */
        code = permit(f, s, true);
        if (code) return code;
        code = file_root_publish(s->transfer);
        if (code) return code;
        r->published = true;
        pthread_mutex_lock(&f->mu);
        roll_day(f);
        f->committed += r->size;
        pthread_mutex_unlock(&f->mu);
        return file_root_sync_dir(s->transfer);
    default:
        return MD_MCP_CANCELLED;
    }
}

static void run_job(HostFiles *f, Slot *s) {
    HostFileResult r = s->result;
    r.chunk = NULL;
    s->running = true;
    s->deadline = md_monotonic_ns() + IDLE;
    pthread_mutex_unlock(&f->mu);
    MdMcpCode code = execute(f, s, &r);
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    if (!s->publish_claimed && s->cancel) code = s->cancel;
    if (code || s->job == JOB_FINISH || s->stat_only) {
        pthread_mutex_unlock(&f->mu);
        bool cleaned = file_root_dispose(s->transfer);
        EVP_MD_CTX_free(s->hash);
        pthread_mutex_lock(&f->mu);
        if (!cleaned) code = MD_MCP_IO_ERROR;
        r.code = code;
        r.state = !code && s->stat_only ? HOST_FILE_COMPLETE : r.published ? (code ? HOST_FILE_FAILED : HOST_FILE_COMPLETE) :
            (code && code != MD_MCP_CANCELLED ? HOST_FILE_FAILED : HOST_FILE_CLOSED);
        if (code == MD_MCP_CANCELLED) r.code = MD_MCP_OK;
        if (!r.published && (code || s->direction == HOST_FILE_WRITE)) r.has_receipt = false;
        retire(f, s, r, cleaned);
    } else {
        s->last = s->job;
        s->last_size = s->request_size;
        chunk_drop(s->last_write);
        s->last_write = s->input;
        s->input = NULL;
        host_file_result_clear(&s->result);
        r.state = HOST_FILE_OPEN;
        s->result = r;
        s->progress = md_monotonic_ns();
        s->job = JOB_NONE;
        s->running = false;
    }
    pthread_cond_broadcast(&f->cv);
}

static void release_files(HostFiles *f) {
    if (atomic_fetch_sub(&f->refs, 1) != 1) return;
    for (size_t d = 0; d < 2; ++d)
        for (size_t i = 0; i < MD_POLICY_ROOT_MAX; ++i)
            file_root_close(f->roots[d][i].backend);
#ifdef _WIN32
    if (f->recovery_handle) CloseHandle(f->recovery_handle);
    if (f->instance_handle) CloseHandle(f->instance_handle);
#else
    if (f->recovery_fd >= 0) close(f->recovery_fd);
    if (f->instance_fd >= 0) close(f->instance_fd);
#endif
    for (size_t i = 0; i < TERMINALS; ++i) clear_terminal(&f->terminals[i]);
    pthread_cond_destroy(&f->cv);
    pthread_mutex_destroy(&f->mu);
    free(f);
}

#include "clipboard_files_worker.inc"

/* Worker only (under f->mu), after any job and its cleanup. No filesystem
 * calls here. The management snapshot never needs to acquire f->mu. */
static void report_root_changes(HostFiles *f) {
    if (!f->activity_sink.readiness || f->stopping) return;
    for (size_t d = 0; d < 2; ++d) {
        unsigned lost = 0;
        bool ready = false;
        for (size_t i = 0; i < MD_POLICY_ROOT_MAX; ++i) {
            FileRoot *r = f->roots[d][i].backend;
            if (file_root_ready(r)) ready = true;
            else if (r) lost |= 1u << i;
        }
        if (lost != f->lost_roots[d]) {
            f->lost_roots[d] = lost;
            f->activity_sink.readiness(f->activity_sink.data, feature(d), ready, lost);
        }
    }
}

static void *worker(void *data) {
    HostFiles *f = data;
    pthread_mutex_lock(&f->mu);
    for (;;) {
        uint64_t wake = expire_locked(f, md_monotonic_ns());
        report_root_changes(f);
        Slot *next = NULL;
        for (size_t i = 0; i < OPEN_MAX_HOST; ++i) {
            Slot *s = &f->slots[i];
            if (!s->result.handle[0]) continue;
            if (s->cancel) { next = s; break; }
            if (s->job && (!next || s->sequence < next->sequence)) next = s;
        }
        Batch *batch = batch_next(f);
        if (batch && batch->cancelled) batch_run(f, batch);
        else if (next) run_job(f, next);
        else if (batch) batch_run(f, batch);
        else if (f->stopping) break;
        else if (wake == UINT64_MAX) pthread_cond_wait(&f->cv, &f->mu);
        else md_cond_timedwait_until(&f->cv, &f->mu, wake);
    }
    f->exited = true;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
    release_files(f);
    return NULL;
}

HostFiles *host_files_create(const MdCapabilityPolicy *p, uint64_t generation,
                             const HostInstanceLock *lock) {
    if (!(p->enabled & (MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE)) || !lock)
        return NULL;
#ifdef _WIN32
    if (!lock->handle || lock->handle == INVALID_HANDLE_VALUE) return NULL;
#else
    if (lock->fd < 0) return NULL;
#endif
    HostFiles *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
#ifndef _WIN32
    f->instance_fd = f->recovery_fd = -1;
#endif
    if (pthread_mutex_init(&f->mu, NULL)) { free(f); return NULL; }
    if (md_cond_init_monotonic(&f->cv)) { pthread_mutex_destroy(&f->mu); free(f); return NULL; }
    atomic_init(&f->refs, 1);
    f->generation = generation;
    /* Status IDs share the MCP local-stop namespace (positive int64). Local
     * stop callers may copy IDs across runs: don't reuse the sequence. */
    if (RAND_bytes((unsigned char *)&f->activity, sizeof(f->activity)) != 1) {
        release_files(f);
        return NULL;
    }
    f->activity &= UINT64_C(0x3fffffffffffffff);
    bool may_write = p->write_count && (p->enabled & MD_FEATURE_FILES_WRITE);
#ifdef _WIN32
    if (!DuplicateHandle(GetCurrentProcess(), lock->handle, GetCurrentProcess(),
                         &f->instance_handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        release_files(f);
        return NULL;
    }
    if (may_write) f->recovery_handle = host_instance_lock_files();
    bool can_recover = f->recovery_handle != NULL;
#else
    f->instance_fd = fcntl(lock->fd, F_DUPFD_CLOEXEC, 0);
    if (f->instance_fd < 0) { release_files(f); return NULL; }
    /* Desktop locks have different names, but their private per-user lock
     * directory is shared. Lock it independently before touching staging:
     * two desktop profiles can point at nested, not just identical, roots. */
    if (may_write && lock->dir_fd >= 0) {
        int fd = openat(lock->dir_fd, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            if (flock(fd, LOCK_EX | LOCK_NB) == 0) f->recovery_fd = fd;
            else close(fd);
        }
    }
    bool can_recover = f->recovery_fd >= 0;
#endif
    strcpy(f->clipboard_drop, p->clipboard_drop);
    f->clipboard_read = !!(p->enabled & MD_FEATURE_FILES_READ);
    char why[2][MD_POLICY_ROOT_MAX][FILE_ROOT_WHY_MAX] = {{{0}}};
    for (size_t d = 0; d < 2; ++d) {
        /* Pin even opposite-direction roots for the physical overlap check. */
        size_t count = d == HOST_FILE_READ ? p->read_count : p->write_count;
        const MdCapabilityRoot *configs = d == HOST_FILE_READ ? p->read_roots : p->write_roots;
        for (size_t i = 0; i < count; ++i) {
            Root *r = &f->roots[d][i];
            strcpy(r->id, configs[i].id);
            strcpy(r->path, configs[i].path);
            if (d == HOST_FILE_READ || can_recover)
                r->backend = file_root_pin(configs[i].path, d, why[d][i]);
            else
                file_root_refuse(why[d][i], "another host process holds the per-user file recovery lock");
        }
    }
    unsigned ready = 0;
    for (size_t i = 0; i < p->write_count; ++i) {
        Root *r = &f->roots[HOST_FILE_WRITE][i];
        for (size_t j = 0; j < p->read_count; ++j)
            if (file_root_overlap(r->backend, f->roots[HOST_FILE_READ][j].backend))
                file_root_refuse(why[HOST_FILE_WRITE][i], "it overlaps read root '%s' (one contains the other)",
                                 f->roots[HOST_FILE_READ][j].id);
        if (why[HOST_FILE_WRITE][i][0] || (r->backend && !file_root_recover(r->backend, why[HOST_FILE_WRITE][i]))) {
            file_root_close(r->backend);
            r->backend = NULL;
        }
        if (r->backend) ++ready;
        else if (p->enabled & MD_FEATURE_FILES_WRITE)
            root_disabled(HOST_FILE_WRITE, r->id, why[HOST_FILE_WRITE][i]);
    }
#ifdef _WIN32
    if (!ready && f->recovery_handle) {
        CloseHandle(f->recovery_handle);
        f->recovery_handle = NULL;
    }
#else
    if (!ready && f->recovery_fd >= 0) {
        close(f->recovery_fd);
        f->recovery_fd = -1;
    }
#endif
    for (size_t i = 0; i < p->read_count; ++i) {
        Root *r = &f->roots[HOST_FILE_READ][i];
        if (!(p->enabled & MD_FEATURE_FILES_READ)) {
            file_root_close(r->backend);
            r->backend = NULL;
        } else if (r->backend) ++ready;
        else root_disabled(HOST_FILE_READ, r->id, why[HOST_FILE_READ][i]);
    }
    if (!ready && !(p->enabled & MD_FEATURE_FILES_READ)) { release_files(f); return NULL; }
    atomic_fetch_add(&f->refs, 1);
    if (pthread_create(&f->worker, NULL, worker, f)) {
        atomic_fetch_sub(&f->refs, 1);
        release_files(f);
        return NULL;
    }
    return f;
}

void host_files_fence(HostFiles *f) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    fence_locked(f);
    pthread_mutex_unlock(&f->mu);
}

void host_files_stop(HostFiles *f) {
    if (!f || f->joined) return;
    pthread_mutex_lock(&f->mu);
    fence_locked(f);
    uint64_t deadline = md_monotonic_ns() + DRAIN;
    while (!f->exited && !md_cond_timedwait_until(&f->cv, &f->mu, deadline)) {}
    bool exited = f->exited;
    if (!exited) f->activity_sink = (HostFileActivity){0};
    pthread_mutex_unlock(&f->mu);
    if (exited) pthread_join(f->worker, NULL);
    else {
        fprintf(stderr, "host[files]: I/O worker did not drain; service disabled\n");
        pthread_detach(f->worker);
    }
    f->joined = true;
}

void host_files_destroy(HostFiles *f) {
    if (!f) return;
    host_files_stop(f);
    release_files(f);
}

static uint32_t file_features(HostFiles *f, bool eligible) {
    if (!f) return 0;
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    uint32_t ready = 0;
    if (!f->stopping)
        for (size_t d = 0; d < 2; ++d)
            for (size_t i = 0; i < MD_POLICY_ROOT_MAX; ++i)
                if (eligible ? file_root_eligible(f->roots[d][i].backend) :
                               file_root_ready(f->roots[d][i].backend)) ready |= feature(d);
    pthread_mutex_unlock(&f->mu);
    return ready;
}

uint32_t host_files_ready(HostFiles *f) {
    return file_features(f, false);
}

uint32_t host_files_eligible(HostFiles *f) {
    return file_features(f, true);
}

uint32_t host_files_viewer_ready(HostFiles *f, bool clipboard_read) {
    uint32_t ready = host_files_ready(f);
    if (!f || !clipboard_read) return ready;
    pthread_mutex_lock(&f->mu);
    if (!f->stopping && f->clipboard_read) ready |= MD_FEATURE_FILES_READ;
    pthread_mutex_unlock(&f->mu);
    return ready;
}

size_t host_files_root_ids(HostFiles *f, HostFileDirection d,
                           char ids[MD_POLICY_ROOT_MAX][33]) {
    if (!f || (d != HOST_FILE_READ && d != HOST_FILE_WRITE)) return 0;
    pthread_mutex_lock(&f->mu);
    size_t count = 0;
    if (!f->stopping)
        for (size_t i = 0; i < MD_POLICY_ROOT_MAX; ++i)
            if (file_root_ready(f->roots[d][i].backend))
                strcpy(ids[count++], f->roots[d][i].id);
    pthread_mutex_unlock(&f->mu);
    return count;
}

bool host_files_clipboard_root(HostFiles *f, char id[33]) {
    if (!f) return false;
    pthread_mutex_lock(&f->mu);
    Root *r = f->clipboard_drop[0] ? find_root(f, HOST_FILE_WRITE, f->clipboard_drop) :
        &f->roots[HOST_FILE_WRITE][0];
    bool ok = !f->stopping && r && file_root_ready(r->backend);
    if (ok) strcpy(id, r->id);
    pthread_mutex_unlock(&f->mu);
    return ok;
}

static void enqueue(HostFiles *f, Slot *s, Job job) {
    s->job = job;
    s->sequence = ++f->sequence;
    pthread_cond_signal(&f->cv);
}

HostFileResult host_files_begin(HostFiles *f, const HostOperationOwner *owner,
                                HostFileLease lease, const HostFileSpec *spec) {
    if (!f) return failure(MD_MCP_UNAVAILABLE);
    if (!spec || (spec->direction != HOST_FILE_READ && spec->direction != HOST_FILE_WRITE) ||
        (spec->stat_only && spec->direction != HOST_FILE_READ) ||
        !spec->root || !valid_path(spec->path, spec->path_len)) return failure(MD_MCP_INVALID_ARGS);
    if (!owner || owner->generation != f->generation || !host_operation_owner_matches(owner, owner) ||
        !lease.valid || !lease.retain || !lease.release) return failure(MD_MCP_DENIED);
    uint64_t reserve = spec->direction == HOST_FILE_WRITE ? spec->size : 0;
    if (reserve > (owner->kind == HOST_OWNER_VIEWER ? HOST_FILE_STREAM_MAX : MD_MCP_FILE_MAX))
        return failure(MD_MCP_TOO_LARGE);
    unsigned char random[16];
    char handle[33];
    if (RAND_bytes(random, sizeof(random)) != 1) return failure(MD_MCP_UNAVAILABLE);
    for (size_t i = 0; i < sizeof(random); ++i) snprintf(handle + 2*i, 3, "%02x", random[i]);
    pthread_mutex_lock(&f->mu);
    uint64_t now = md_monotonic_ns();
    expire_locked(f, now);
    roll_day(f);
    Root *root = find_root(f, spec->direction, spec->root);
    MdMcpCode code = MD_MCP_OK;
    Slot *slot = NULL;
    unsigned owned = 0;
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i) {
        Slot *s = &f->slots[i];
        if (!s->result.handle[0]) slot = s;
        else {
            if (!strcmp(s->result.handle, handle)) code = MD_MCP_BUSY;
            if (same_authority(owner, &s->owner)) ++owned;
        }
    }
    for (size_t i = 0; i < TERMINALS; ++i)
        if (!strcmp(f->terminals[i].result.handle, handle)) code = MD_MCP_BUSY;
    if (f->stopping) code = MD_MCP_UNAVAILABLE;
    else if (!lease.valid(lease.data)) code = MD_MCP_DENIED;
    else if (!root) code = MD_MCP_NOT_FOUND;
    else if (!file_root_eligible(root->backend)) code = MD_MCP_UNAVAILABLE;
    else if (!slot || owned >= OPEN_MAX_AUTHORITY || reserve > STAGED_MAX - f->staged ||
             (spec->direction == HOST_FILE_WRITE && reserve > DAILY_MAX - f->committed))
        code = MD_MCP_BUSY;
    HostFileResult r = failure(code);
    if (!code) {
        r.state = HOST_FILE_PENDING;
        r.size = reserve;
        strcpy(r.handle, handle);
        lease.retain(lease.data);
        *slot = (Slot){ .owner = *owner, .lease = lease, .root = root, .direction = spec->direction,
                        .reservation = reserve, .born = now, .progress = now, .result = r,
                        .stat_only = spec->stat_only };
        memcpy(slot->path, spec->path, spec->path_len);
        if (spec->status) {
            if (f->activity >= INT64_MAX) f->activity = 0;
            slot->activity = ++f->activity;
            slot->status = *spec->status;
            report_activity(f, slot, true);
        }
        f->staged += reserve;
        enqueue(f, slot, JOB_OPEN);
    }
    pthread_mutex_unlock(&f->mu);
    return r;
}

typedef enum { REQUEST_TAKE, REQUEST_READ, REQUEST_WRITE, REQUEST_FINISH, REQUEST_CANCEL, REQUEST_OWNER_STOP } Request;

static HostFileResult request(HostFiles *f, const HostOperationOwner *owner, HostFileDirection d,
                              const char *handle, Request action, uint64_t offset,
                              const void *data, size_t size) {
    if (!f) return failure(MD_MCP_UNAVAILABLE);
    if (!owner || !handle) return failure(MD_MCP_NOT_FOUND);
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    HostFileResult r = failure(f->stopping ? MD_MCP_UNAVAILABLE : MD_MCP_NOT_FOUND);
    if (f->stopping) goto done;
    for (size_t i = 0; i < TERMINALS; ++i) {
        Terminal *t = &f->terminals[i];
        if (t->result.handle[0] && t->direction == d && !strcmp(t->result.handle, handle) &&
            host_operation_owner_matches(owner, &t->owner)) {
            r = t->result;
            goto done;
        }
    }
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i) {
        Slot *s = &f->slots[i];
        if (!s->result.handle[0] || s->direction != d || strcmp(s->result.handle, handle) ||
            !host_operation_owner_matches(owner, &s->owner)) continue;
        if (s->revoked || !s->lease.valid(s->lease.data)) { r = failure(MD_MCP_DENIED); break; }
        r = s->result;
        r.chunk = NULL;
        if (action == REQUEST_CANCEL || action == REQUEST_OWNER_STOP) {
            cancel_slot(s, action == REQUEST_OWNER_STOP ? MD_MCP_STOPPED_BY_OWNER : MD_MCP_CANCELLED,
                        md_monotonic_ns());
            pthread_cond_signal(&f->cv);
        }
        if (s->cancel || s->job) {
            if (!s->cancel && s->job == JOB_WRITE && action == REQUEST_WRITE &&
                (offset != s->request_offset || size != s->input->size ||
                 memcmp(data, s->input->bytes, size))) r = failure(MD_MCP_OFFSET_CONFLICT);
            else if (!s->cancel && s->job == JOB_READ && action == REQUEST_READ &&
                (offset != s->request_offset || size != s->request_size))
                r = failure(MD_MCP_OFFSET_CONFLICT);
            else r.state = HOST_FILE_PENDING;
        } else if (action == REQUEST_READ || action == REQUEST_WRITE) {
            Job job = action == REQUEST_READ ? JOB_READ : JOB_WRITE;
            if (s->last == job && offset == r.offset && (job == JOB_WRITE || size == s->last_size)) {
                if (job == JOB_WRITE &&
                    (size != s->last_write->size || memcmp(data, s->last_write->bytes, size)))
                    r = failure(MD_MCP_OFFSET_CONFLICT);
                else if (s->result.chunk) {
                    r.chunk = s->result.chunk;
                    atomic_fetch_add(&r.chunk->refs, 1);
                }
                break;
            }
            if (offset != r.next_offset || (job == JOB_WRITE && size > r.size - offset)) {
                r = failure(MD_MCP_OFFSET_CONFLICT);
                break;
            }
            if (s->result.chunk && atomic_load(&s->result.chunk->refs) > 1) {
                r = failure(MD_MCP_BUSY); /* previous read still in delivery */
                break;
            }
            if (job == JOB_WRITE) {
                s->input = chunk_new(data, size);
                if (!s->input) { r = failure(MD_MCP_IO_ERROR); break; }
            }
            chunk_drop(s->last_write);
            s->last_write = NULL;
            host_file_result_clear(&s->result);
            s->result.eof = false;
            s->request_size = size;
            s->request_offset = offset;
            enqueue(f, s, job);
            r.state = HOST_FILE_PENDING;
        } else if (action == REQUEST_FINISH) {
            if (d == HOST_FILE_WRITE && r.next_offset != r.size) r = failure(MD_MCP_OFFSET_CONFLICT);
            else {
                enqueue(f, s, JOB_FINISH);
                r.state = HOST_FILE_PENDING;
            }
        }
        break;
    }
done:
    pthread_mutex_unlock(&f->mu);
    return r;
}

HostFileResult host_files_take(HostFiles *f, const HostOperationOwner *o, HostFileDirection d,
                                const char *h) {
    return request(f, o, d, h, REQUEST_TAKE, 0, NULL, 0);
}

HostFileResult host_files_read(HostFiles *f, const HostOperationOwner *o, const char *h,
                                uint64_t offset, size_t size) {
    if (!size || size > MD_MCP_FILE_CHUNK_MAX) return failure(MD_MCP_INVALID_ARGS);
    return request(f, o, HOST_FILE_READ, h, REQUEST_READ, offset, NULL, size);
}

HostFileResult host_files_write(HostFiles *f, const HostOperationOwner *o, const char *h,
                                 uint64_t offset, const void *data, size_t size) {
    if (!data || !size || size > MD_MCP_FILE_CHUNK_MAX) return failure(MD_MCP_INVALID_ARGS);
    return request(f, o, HOST_FILE_WRITE, h, REQUEST_WRITE, offset, data, size);
}

HostFileResult host_files_finish(HostFiles *f, const HostOperationOwner *o, HostFileDirection d,
                                  const char *h) {
    return request(f, o, d, h, REQUEST_FINISH, 0, NULL, 0);
}

HostFileResult host_files_cancel(HostFiles *f, const HostOperationOwner *o, HostFileDirection d,
                                  const char *h) {
    return request(f, o, d, h, REQUEST_CANCEL, 0, NULL, 0);
}

HostFileResult host_files_stop_viewer(HostFiles *f, const HostOperationOwner *o, HostFileDirection d,
                                      const char *h) {
    if (!o || o->kind != HOST_OWNER_VIEWER) return failure(MD_MCP_DENIED);
    return request(f, o, d, h, REQUEST_OWNER_STOP, 0, NULL, 0);
}

typedef bool (*OwnerFilter)(const HostOperationOwner *, uint32_t, const void *);

static void revoke_matching(HostFiles *f, uint32_t mask, OwnerFilter match, const void *data) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    uint64_t now = md_monotonic_ns();
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i) {
        Slot *s = &f->slots[i];
        uint32_t bit = feature(s->direction);
        if (s->result.handle[0] && (mask & bit) && match(&s->owner, bit, data)) {
            s->revoked = true;
            cancel_slot(s, MD_MCP_DENIED, now);
        }
    }
    for (size_t i = 0; i < TERMINALS; ++i) {
        Terminal *t = &f->terminals[i];
        uint32_t bit = feature(t->direction);
        if (t->result.handle[0] && (mask & bit) && match(&t->owner, bit, data))
            clear_terminal(t);
    }
    for (size_t i = 0; i < 2; ++i) {
        Batch *b = &f->batches[i];
        uint32_t bit = feature(b->direction);
        if (b->used && (mask & bit) && match(&b->owner, bit, data)) b->cancelled = true;
    }
    pthread_cond_signal(&f->cv);
    pthread_mutex_unlock(&f->mu);
}

static bool match_owner(const HostOperationOwner *owner, uint32_t bit, const void *data) {
    (void)bit;
    return host_operation_owner_matches(data, owner);
}

void host_files_revoke(HostFiles *f, const HostOperationOwner *o, uint32_t mask) {
    if (o) revoke_matching(f, mask, match_owner, o);
}

typedef struct {
    MdMcpContext *context;
    const MdMcpCaller *caller;
    MdMcpLiveFeatures lookup;
    void *data;
} McpRevoke;

static bool match_mcp(const HostOperationOwner *o, uint32_t bit, const void *data) {
    const McpRevoke *r = data;
    if (o->mcp_context != r->context) return false;
    if (r->caller) {
        if (r->caller->provenance == MD_MCP_STDIO)
            return o->kind == HOST_OWNER_STDIO && o->id.stdio_connection == r->caller->connection;
        if (r->caller->provenance != MD_MCP_LIVE_NIP98 || o->kind != HOST_OWNER_HTTP ||
            strcmp(o->id.http_peer, r->caller->pubkey)) return false;
    }
    return !r->lookup || (o->kind == HOST_OWNER_HTTP &&
        !(r->lookup(o->id.http_peer, o->mcp_caps, r->data) & bit));
}

void host_files_mcp_revoke(HostFiles *f, MdMcpContext *ctx, const MdMcpCaller *caller,
                           uint32_t mask, MdMcpLiveFeatures lookup, void *data) {
    McpRevoke r = {ctx, caller, lookup, data};
    if (ctx) revoke_matching(f, mask, match_mcp, &r);
}

void host_files_set_activity(HostFiles *f, HostFileActivity sink) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    f->activity_sink = sink;
    pthread_mutex_unlock(&f->mu);
}

bool host_files_stop_operation(HostFiles *f, uint32_t bit, uint64_t id) {
    if (!f || !id) return false;
    bool found = false;
    pthread_mutex_lock(&f->mu);
    for (size_t i = 0; i < OPEN_MAX_HOST && !found; ++i) {
        Slot *s = &f->slots[i];
        if (!s->result.handle[0] || s->activity != id || feature(s->direction) != bit) continue;
        s->revoked = true;
        cancel_slot(s, MD_MCP_DENIED, md_monotonic_ns());
        pthread_cond_signal(&f->cv);
        found = true;
    }
    pthread_mutex_unlock(&f->mu);
    return found;
}

#ifdef HOST_FILES_TEST
void host_clipboard_test_wait(HostFiles *f, const HostOperationOwner *o, HostFileDirection d) {
    pthread_mutex_lock(&f->mu);
    uint64_t deadline = md_monotonic_ns() + 5 * SECOND;
    for (;;) {
        const Batch *b = batch_find(f, o, d);
        if (!b || (!b->job && !b->running && !b->cancelled) ||
            md_cond_timedwait_until(&f->cv, &f->mu, deadline)) break;
    }
    pthread_mutex_unlock(&f->mu);
}

HostFileResult host_files_test_wait(HostFiles *f, const HostOperationOwner *o, HostFileDirection d,
                                     const char *handle) {
    pthread_mutex_lock(&f->mu);
    uint64_t deadline = md_monotonic_ns() + 5 * SECOND;
    for (;;) {
        bool pending = false;
        for (size_t i = 0; i < OPEN_MAX_HOST; ++i) {
            Slot *s = &f->slots[i];
            if (!strcmp(s->result.handle, handle))
                pending = s->job || s->running || s->cancel;
        }
        if (!pending || md_cond_timedwait_until(&f->cv, &f->mu, deadline)) break;
    }
    pthread_mutex_unlock(&f->mu);
    return host_files_take(f, o, d, handle);
}

void host_files_test_expire_io(HostFiles *f) {
    pthread_mutex_lock(&f->mu);
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i)
        if (f->slots[i].running) f->slots[i].deadline = 0;
    pthread_mutex_unlock(&f->mu);
}

/* Age idle handles past their idle budget and apply expiry; the worker retires them. */
void host_files_test_idle(HostFiles *f) {
    pthread_mutex_lock(&f->mu);
    uint64_t now = md_monotonic_ns(), aged = now > IDLE ? now - IDLE : 0;
    for (size_t i = 0; i < OPEN_MAX_HOST; ++i)
        if (f->slots[i].result.handle[0] && !f->slots[i].running) f->slots[i].progress = aged;
    expire_locked(f, now);
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
}

void host_files_test_committed(HostFiles *f, uint64_t bytes) {
    pthread_mutex_lock(&f->mu);
    roll_day(f);
    f->committed = bytes;
    pthread_mutex_unlock(&f->mu);
}

void host_files_test_wall_day(HostFiles *f, int adjustment) {
    pthread_mutex_lock(&f->mu);
    f->test_day = f->day + adjustment;
    pthread_mutex_unlock(&f->mu);
}
#endif
