#include "host_pty.h"
#include "md_time.h"
#include "pty_vt_profile.h"

#include <math.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEC UINT64_C(1000000000)
#define ACTIVE HOST_PTY_SESSION_LIMIT
#define TOMBS 32
#define AUDIT_SLOTS 64
#define AUDIT_LINE 384
#define MAX_COLS 240
#define MAX_ROWS 100
#define IO_BURST MD_MCP_PTY_CHUNK_MAX
#define INTERNAL_INPUT 256u
#define STREAM_WINDOW (HOST_PTY_INPUT_MAX - INTERNAL_INPUT)

_Static_assert(MD_MCP_PTY_CHUNK_MAX == MD_FEATURE_DATA_MAX, "PTY chunk size");
_Static_assert(TOMBS > MD_FEATURE_ACTIVE_MAX, "room for stream reservations and tombstones");

typedef enum { STARTING, RUNNING, CLOSING, CLOSED, FAILED } PtyState;
typedef struct {
    MdMcpContext *context;
    MdMcpProvenance provenance;
    uint32_t caps, epoch;
    uint64_t connection; /* MCP stdio instance or stream operation id */
    char peer[65];
} Owner;

typedef struct {
    atomic_uint refs;
    atomic_bool valid;
} PayloadFence;

static void fence_release(void *data)
{
    PayloadFence *f = data;
    if (f && atomic_fetch_sub(&f->refs, 1) == 1) free(f);
}

static bool fence_valid(const void *data)
{
    const PayloadFence *f = data;
    return atomic_load(&f->valid);
}

typedef struct {
    PayloadFence *fence;
    VTerm *vt;
    VTermScreen *screen;
    uint8_t in[HOST_PTY_INPUT_MAX], counted[HOST_PTY_INPUT_MAX];
    uint8_t out[HOST_PTY_OUTPUT_MAX], last_write[IO_BURST];
    size_t head, queued, last_write_len;
    uint64_t accepted, written;
    uint64_t first, end, read_next;
    size_t read_len;
    bool cursor_visible, alternate;
} Terminal;

typedef struct {
    Owner owner;
    char handle[33];
    uint64_t gen, start, interaction, closing, full_since, ended, final_until, final_cursor;
    uint64_t activity_id, host_generation;
    PtyState state;
    MdMcpCode error;
    Terminal *term;
    unsigned cols, rows;
    HostPtyChild child;
    bool submitted, spawned, exited, eof, cleanup, cleanup_failed, forced, graceful;
    bool drain, revoked, readable, writable, resize_pending;
    bool stream_geometry, stream_closing, stream_done;
    int exit_code, exit_signal;
    bool io_discarded, locally_stopped;
} Slot;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool closed;
    unsigned head, size, dropped;
    char lines[AUDIT_SLOTS][AUDIT_LINE];
} Audit;

struct HostPty {
    HostServices *services; /* outlives worker and all status publications */
    HostPtyConfig cfg;
    Audit *audit;
    HostPtyLauncher launcher;
    void *backend;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t worker;
    atomic_bool ready;
    bool stopping, disarmed, registered, dirty;
    uint64_t generation, next_activity;
    Slot active[ACTIVE], tomb[TOMBS];
};

static uint64_t now_ns(HostPty *pty)
{
    return pty->cfg.now_ns ? pty->cfg.now_ns(pty->cfg.data) : md_monotonic_ns();
}

static void wake(HostPty *pty)
{
    pty->dirty = true;
    pthread_cond_signal(&pty->cv);
}

static bool same_owner(const Owner *a, const Owner *b)
{
    /* A public key has one terminal quota even across viewer and live MCP.
     * Quota identity is deliberately broader than handle lookup identity. */
    if (!a->context && !b->context && a->epoch == b->epoch) return true;
    if (a->peer[0] && b->peer[0]) return !strcmp(a->peer, b->peer);
    return a->context == b->context && a->provenance == b->provenance &&
        a->connection == b->connection;
}

static bool same_caller(const Owner *a, const Owner *b)
{
    return a->context == b->context && a->provenance == b->provenance &&
        a->connection == b->connection && !strcmp(a->peer, b->peer);
}

static const char *state_name(PtyState state)
{
    static const char *const names[] = {"pending", "open", "pending", "closed", "failed"};
    return names[state];
}

/* The sink can block (e.g. redirected stderr). It owns only this bounded
 * queue, not a service reference, and cannot hold up process cleanup. */
static void *audit_output(void *data)
{
    Audit *a = data;
    for (;;) {
        pthread_mutex_lock(&a->mu);
        while (!a->closed && !a->size && !a->dropped) pthread_cond_wait(&a->cv, &a->mu);
        if (!a->size && !a->dropped) { pthread_mutex_unlock(&a->mu); break; }
        unsigned dropped = a->dropped;
        a->dropped = 0;
        char line[AUDIT_LINE] = {0};
        if (a->size) {
            memcpy(line, a->lines[a->head], sizeof(line));
            a->head = (a->head + 1) % AUDIT_SLOTS;
            --a->size;
        }
        pthread_mutex_unlock(&a->mu);
        if (dropped) fprintf(stderr, "host[pty]: audit queue dropped %u metadata records\n", dropped);
        if (line[0]) fputs(line, stderr);
    }
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mu);
    free(a);
    return NULL;
}

static Audit *audit_create(void)
{
    Audit *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    if (pthread_mutex_init(&a->mu, NULL)) goto fail;
    if (pthread_cond_init(&a->cv, NULL)) goto mutex;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) goto cond;
    pthread_t thread;
    int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!rc) rc = pthread_create(&thread, &attr, audit_output, a);
    pthread_attr_destroy(&attr);
    if (!rc) return a;
cond:
    pthread_cond_destroy(&a->cv);
mutex:
    pthread_mutex_destroy(&a->mu);
fail:
    free(a);
    return NULL;
}

static void audit_close(Audit *a)
{
    pthread_mutex_lock(&a->mu);
    a->closed = true;
    pthread_cond_signal(&a->cv);
    pthread_mutex_unlock(&a->mu);
}

static void audit(HostPty *pty, const Owner *owner, uint64_t generation, const char *event,
                  const char *reason, const Slot *slot, uint64_t now)
{
    const char *transport = !owner->context ? "stream" :
        owner->provenance == MD_MCP_STDIO ? "stdio" : "nip98";
    const char *owner_class = !owner->context ? "viewer" :
        owner->provenance == MD_MCP_STDIO ? "local" : "live_nip98";
    Audit *a = pty->audit;
    pthread_mutex_lock(&a->mu);
    if (a->size >= (slot ? AUDIT_SLOTS : AUDIT_SLOTS - 16)) ++a->dropped;
    else {
        char *line = a->lines[(a->head + a->size++) % AUDIT_SLOTS];
        snprintf(line, AUDIT_LINE, "host[pty]: %s owner_class=%s transport=%s generation=%llu"
        " reason=%s duration_ms=%llu input=%llu written=%llu output=%llu exited=%d exit_code=%d exit_signal=%d\n",
        event, owner_class, transport, (unsigned long long)generation, reason,
        (unsigned long long)(slot && now >= slot->start ? (now - slot->start) / 1000000 : 0),
        (unsigned long long)(slot && slot->term ? slot->term->accepted : 0),
        (unsigned long long)(slot && slot->term ? slot->term->written : 0),
        (unsigned long long)(slot && slot->term ? slot->term->end : 0),
        slot && slot->exited, slot ? slot->exit_code : 0, slot ? slot->exit_signal : 0);
    }
    pthread_cond_signal(&a->cv);
    pthread_mutex_unlock(&a->mu);
}

static bool input_append(Terminal *t, const uint8_t *bytes, size_t len, bool counted)
{
    if (len > HOST_PTY_INPUT_MAX - t->queued || (!counted &&
        len > INTERNAL_INPUT - (t->queued - (size_t)(t->accepted - t->written)))) return false;
    size_t at = (t->head + t->queued) % HOST_PTY_INPUT_MAX;
    size_t n = HOST_PTY_INPUT_MAX - at;
    if (n > len) n = len;
    memcpy(t->in + at, bytes, n);
    memcpy(t->in, bytes + n, len - n);
    memset(t->counted + at, counted, n);
    memset(t->counted, counted, len - n);
    t->queued += len;
    if (counted) t->accepted += len;
    return true;
}

static bool queue_interrupt(Terminal *t)
{
    uint8_t placeholder = 0;
    size_t at = (t->head + t->queued) % HOST_PTY_INPUT_MAX;
    if (!input_append(t, &placeholder, 1, false)) return false;
    t->counted[at] = 2; /* resolve VINTR in input order on the owner thread */
    return true;
}

static void terminal_reply(const char *bytes, size_t len, void *data)
{
    /* Only VT DA/DSR/CPR responses. No OSC replies or queries to host state. */
    if (len < 3 || bytes[0] != '\033' || bytes[1] != '[' ||
        !strchr("cnR", bytes[len - 1]) || !bytes[len - 1]) return;
    for (size_t i = 2; i + 1 < len; ++i)
        if (!strchr("0123456789;?><", bytes[i]) || !bytes[i]) return;
    input_append(data, (const uint8_t *)bytes, len, false);
}

static int terminal_property(VTermProp prop, VTermValue *value, void *data)
{
    Terminal *t = data;
    if (prop == VTERM_PROP_CURSORVISIBLE) t->cursor_visible = value->boolean;
    if (prop == VTERM_PROP_ALTSCREEN) t->alternate = value->boolean;
    return 1;
}

static Terminal *terminal_new(unsigned cols, unsigned rows)
{
    Terminal *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fence = malloc(sizeof(*t->fence));
    if (!t->fence) { free(t); return NULL; }
    atomic_init(&t->fence->refs, 1);
    atomic_init(&t->fence->valid, true);
    t->vt = vterm_new((int)rows, (int)cols);
    if (!t->vt) { fence_release(t->fence); free(t); return NULL; }
    static const VTermScreenCallbacks callbacks = {.settermprop = terminal_property};
    t->screen = md_pty_vt_screen(t->vt);
    vterm_screen_set_callbacks(t->screen, &callbacks, t);
    vterm_output_set_callback(t->vt, terminal_reply, t);
    t->cursor_visible = true;
    vterm_screen_reset(t->screen, 1);
    return t;
}

static void terminal_free(Terminal *t)
{
    if (!t) return;
    atomic_store(&t->fence->valid, false);
    fence_release(t->fence);
    vterm_free(t->vt);
    free(t);
}

static void retire_slot(Slot *s)
{
    terminal_free(s->term);
    *s = (Slot){0};
}

static bool stream_pending(const Slot *s)
{
    return s->gen && !s->owner.context && !s->stream_done;
}

static void finish_activity(HostPty *pty, Slot *s)
{
    if (s->activity_id)
        host_services_op_finished(pty->services, MD_FEATURE_SHELL, s->activity_id, s->host_generation);
    s->activity_id = 0;
}

static void discard_tomb(HostPty *pty, Slot *s)
{
    finish_activity(pty, s);
    retire_slot(s);
}

static void begin_close(HostPty *pty, Slot *s, uint64_t now, const char *reason,
                        MdMcpCode code, bool drain, bool revoke)
{
    if (revoke) s->revoked = true;
    if (s->state >= CLOSED) {
        s->drain = false;
        terminal_free(s->term);
        s->term = NULL;
        return;
    }
    if (s->state < CLOSING) {
        audit(pty, &s->owner, s->gen, "stop", reason, s, now);
        s->state = CLOSING;
        s->closing = now;
        s->drain = drain;
        if (s->resize_pending && s->term) {
            int rows, cols;
            vterm_get_size(s->term->vt, &rows, &cols);
            s->cols = (unsigned)cols; s->rows = (unsigned)rows;
            s->resize_pending = s->stream_geometry = false;
        }
    } else if (!drain) s->drain = false;
    if (!s->drain && s->term) atomic_store(&s->term->fence->valid, false);
    if (code && !s->error) s->error = code;
    wake(pty);
}

/* An owner can supersede normal exit/drain while the operation is still
 * visible, including when an unsent EOF is already queued. Audit that Stop
 * once even though begin_close no longer makes a state transition. */
static void local_stop(HostPty *pty, Slot *s, bool revoke)
{
    uint64_t now = now_ns(pty);
    if (!s->locally_stopped && s->state >= CLOSING)
        audit(pty, &s->owner, s->gen, "stop", "local_stop", s, now);
    s->locally_stopped = true;
    begin_close(pty, s, now, "local_stop", MD_MCP_CANCELLED, false, revoke);
}

static void finish(HostPty *pty, Slot *s, uint64_t now)
{
    if (!s->cleanup) {
        atomic_store(&pty->ready, false);
        host_services_status_set(pty->services, MD_FEATURE_SHELL, HOST_FEATURE_FAILED);
        for (size_t i = 0; i < ACTIVE; ++i) {
            Slot *other = &pty->active[i];
            if (other != s && other->gen)
                begin_close(pty, other, now, "backend_disarmed", MD_MCP_UNAVAILABLE, false, false);
        }
    }
    audit(pty, &s->owner, s->gen, "close", s->cleanup ? "complete" : "unconfirmed", s, now);
    if (s->spawned) pty->launcher.release(pty->backend, s->gen, s->child);
    if (!stream_pending(s)) finish_activity(pty, s);
    s->state = s->error ? FAILED : CLOSED;
    s->ended = now;
    if (s->term) s->final_cursor = s->drain ? s->term->end : s->term->read_next;
    if (s->drain && !s->revoked && !s->error && s->term) {
        s->final_until = now + 30 * SEC;
        memset(s->term->in, 0, sizeof(s->term->in));
        memset(s->term->last_write, 0, sizeof(s->term->last_write));
        unsigned retained = 0;
        Slot *oldest = NULL;
        for (size_t i = 0; i < TOMBS; ++i) if (pty->tomb[i].term) {
            ++retained;
            if (pty->tomb[i].owner.context && (!oldest || pty->tomb[i].ended < oldest->ended))
                oldest = &pty->tomb[i];
        }
        if (retained >= ACTIVE && oldest) { terminal_free(oldest->term); oldest->term = NULL; }
    } else { terminal_free(s->term); s->term = NULL; }
    if (stream_pending(s) || (!s->revoked && s->owner.context)) {
        Slot *target = NULL;
        for (size_t i = 0; i < TOMBS; ++i) {
            Slot *t = &pty->tomb[i];
            if (stream_pending(t)) continue;
            if (!target || !t->gen || t->ended < target->ended) target = t;
            if (!t->gen) break;
        }
        /* At most MD_FEATURE_ACTIVE_MAX stream operations await dequeue. */
        discard_tomb(pty, target);
        *target = *s;
        s->term = NULL;
    }
    retire_slot(s);
    wake(pty);
}

static void output_copy(Terminal *t, uint64_t offset, uint8_t *data, size_t len)
{
    size_t at = offset % HOST_PTY_OUTPUT_MAX;
    size_t n = HOST_PTY_OUTPUT_MAX - at;
    if (n > len) n = len;
    memcpy(data, t->out + at, n);
    memcpy(data + n, t->out, len - n);
}

static void read_pty(HostPty *pty, Slot *s, uint64_t now)
{
    Terminal *t = s->term;
    size_t room = HOST_PTY_OUTPUT_MAX - (size_t)(t->end - t->first);
    if (!room) return;
    uint8_t buffer[IO_BURST];
    if (room > sizeof(buffer)) room = sizeof(buffer);
    int n = pty->launcher.read(pty->backend, s->child, buffer, room);
    if (n == HOST_PTY_AGAIN) s->readable = false;
    else if (n == 0) {
        s->eof = true;
        begin_close(pty, s, now, "eof", MD_MCP_OK, true, false);
    } else if (n < 0 || (size_t)n > room) {
        s->eof = true;
        begin_close(pty, s, now, "read_error", MD_MCP_IO_ERROR, false, false);
    } else {
        size_t at = t->end % HOST_PTY_OUTPUT_MAX;
        size_t first = HOST_PTY_OUTPUT_MAX - at;
        if (first > (size_t)n) first = (size_t)n;
        memcpy(t->out + at, buffer, first);
        memcpy(t->out, buffer + first, (size_t)n - first);
        t->end += (unsigned)n;
        vterm_input_write(t->vt, (const char *)buffer, (size_t)n);
        if (t->end - t->first == HOST_PTY_OUTPUT_MAX) s->full_since = now;
        wake(pty);
    }
}

static void write_pty(HostPty *pty, Slot *s, uint64_t now)
{
    Terminal *t = s->term;
    size_t n = HOST_PTY_INPUT_MAX - t->head;
    if (n > t->queued) n = t->queued;
    if (n > IO_BURST) n = IO_BURST;
    for (size_t i = 0; i < n; ++i) {
        size_t at = t->head + i;
        if (t->counted[at] != 2) continue;
        if (i) { n = i; break; }
        int ch = pty->launcher.interrupt_byte(pty->backend, s->child);
        if (ch == -1) { /* VINTR disabled; consume the marker, not a byte */
            t->head = (t->head + 1) % HOST_PTY_INPUT_MAX;
            --t->queued;
            wake(pty);
            return;
        }
        if (ch < -1 || ch > 255) {
            begin_close(pty, s, now, "interrupt_unavailable", MD_MCP_IO_ERROR, false, false);
            return;
        }
        t->in[at] = (uint8_t)ch;
        t->counted[at] = 0;
    }
    int wrote = pty->launcher.write(pty->backend, s->child, t->in + t->head, n);
    if (wrote == HOST_PTY_AGAIN) s->writable = false;
    else if (wrote <= 0 || (size_t)wrote > n)
        begin_close(pty, s, now, "write_error", MD_MCP_IO_ERROR, false, false);
    else {
        for (int i = 0; i < wrote; ++i) t->written += t->counted[t->head + (size_t)i];
        t->head = (t->head + (size_t)wrote) % HOST_PTY_INPUT_MAX;
        t->queued -= (size_t)wrote;
        wake(pty);
    }
}

static bool output_full(const Slot *s)
{
    return s->term && s->term->end - s->term->first == HOST_PTY_OUTPUT_MAX;
}

static uint64_t slot_deadline(const Slot *s)
{
    uint64_t limit = s->start + 1800 * SEC;
    if (s->interaction + 300 * SEC < limit) limit = s->interaction + 300 * SEC;
    if (output_full(s) && s->full_since + 10 * SEC < limit) limit = s->full_since + 10 * SEC;
    return limit;
}

static void step(HostPty *pty, Slot *s, uint64_t now, uint64_t *deadline)
{
    bool io_allowed = host_pty_ready(pty);
    if (!s->gen || (!io_allowed && s->state < CLOSING)) return;
    if (s->cleanup_failed) { finish(pty, s, now); return; }
    uint64_t limit = slot_deadline(s);
    if ((s->state < CLOSING || s->drain) && now >= limit)
        begin_close(pty, s, now, "deadline", MD_MCP_TIMEOUT, false, false);
    if (s->state == STARTING && !s->submitted) {
        s->submitted = pty->launcher.spawn(pty->backend, pty, s->gen, s->cols, s->rows);
        if (!s->submitted) begin_close(pty, s, now, "spawn", MD_MCP_PROCESS_FAILED, false, false);
    }
    if (io_allowed && s->spawned && !s->eof && s->readable && (s->state == RUNNING || s->drain))
        read_pty(pty, s, now);
    if (s->state == RUNNING) {
        if (s->resize_pending) {
            s->resize_pending = false;
            if (!pty->launcher.resize(pty->backend, s->child, s->cols, s->rows))
                begin_close(pty, s, now, "resize_error", MD_MCP_IO_ERROR, false, false);
            else { vterm_set_size(s->term->vt, (int)s->rows, (int)s->cols); wake(pty); }
        }
        if (s->state == RUNNING && s->writable && s->term->queued) write_pty(pty, s, now);
    }
    if (s->state == CLOSING) {
        if (s->spawned && !s->drain && !s->io_discarded && pty->launcher.discard_io) {
            s->io_discarded = true;
            pty->launcher.discard_io(pty->backend, s->child);
        }
        if (!s->submitted) s->cleanup = true;
        if (s->cleanup && (!s->spawned || s->exited) && (!s->drain || s->eof)) {
            finish(pty, s, now);
            return;
        }
        if (!s->graceful && !s->cleanup) {
            s->graceful = true;
            pty->launcher.terminate_tree(pty->backend, s->gen, false);
        }
        if (!s->forced && now >= s->closing + 2 * SEC) {
            s->forced = true;
            if (!s->cleanup) pty->launcher.terminate_tree(pty->backend, s->gen, true);
        }
        /* Once the process scope is empty and status is known, let the
         * normal ring/interaction deadlines govern draining the endpoint. */
        bool draining_cleaned = s->cleanup && s->exited && s->drain;
        if (!draining_cleaned && now >= s->closing + 4 * SEC) {
            s->error = s->cleanup ? MD_MCP_IO_ERROR : MD_MCP_PROCESS_FAILED;
            finish(pty, s, now);
            return;
        }
        uint64_t closing_limit = s->closing + (s->forced ? 4 : 2) * SEC;
        if (!draining_cleaned && (!s->drain || closing_limit < limit)) limit = closing_limit;
    }
    if (limit < *deadline) *deadline = limit;
}

static void *worker(void *data)
{
    HostPty *pty = data;
    pthread_mutex_lock(&pty->mu);
    for (;;) {
        uint64_t now = now_ns(pty), deadline = UINT64_MAX;
        bool changed = pty->dirty;
        pty->dirty = false;
        for (size_t i = 0; i < ACTIVE; ++i) step(pty, &pty->active[i], now, &deadline);
        for (size_t i = 0; i < TOMBS; ++i) {
            Slot *s = &pty->tomb[i];
            if (!s->gen) continue;
            if (!stream_pending(s) && now >= s->ended + 60 * SEC) { discard_tomb(pty, s); continue; }
            if (s->term && now >= s->final_until) { terminal_free(s->term); s->term = NULL; pty->dirty = true; }
            uint64_t when = s->term ? s->final_until : stream_pending(s) ? UINT64_MAX : s->ended + 60 * SEC;
            if (when < deadline) deadline = when;
        }
        bool again = pty->dirty;
        if (pty->stopping && !pty->active[0].gen && !pty->active[1].gen) break;
        if ((changed || again) && pty->cfg.changed) {
            pthread_mutex_unlock(&pty->mu);
            pty->cfg.changed(pty->cfg.data);
            pthread_mutex_lock(&pty->mu);
        } else if (again) {
            /* Yield the lock between bounded bursts. */
            pthread_mutex_unlock(&pty->mu);
            pthread_mutex_lock(&pty->mu);
        }
        if (again || pty->dirty) continue;
        if (deadline == UINT64_MAX || pty->cfg.now_ns) pthread_cond_wait(&pty->cv, &pty->mu);
        else if (deadline > md_monotonic_ns()) md_cond_timedwait_until(&pty->cv, &pty->mu, deadline);
    }
    pthread_mutex_unlock(&pty->mu);
    return NULL;
}

static HostPty *host_pty_create(HostServices *services, const HostPtyConfig *cfg)
{
    HostPty *pty = calloc(1, sizeof(*pty));
    if (!pty) return NULL;
    pty->services = services;
    pty->next_activity = atomic_load(&services->generation) & UINT64_C(0x3fffffffffffffff);
    if (cfg) pty->cfg = *cfg;
    atomic_init(&pty->ready, false);
    if (pthread_mutex_init(&pty->mu, NULL)) goto fail;
    if (md_cond_init_monotonic(&pty->cv)) goto mutex;
    pty->audit = audit_create();
    if (!pty->audit) goto cond;
    if (pthread_create(&pty->worker, NULL, worker, pty)) {
        audit_close(pty->audit);
        goto cond;
    }
    return pty;
cond:
    pthread_cond_destroy(&pty->cv);
mutex:
    pthread_mutex_destroy(&pty->mu);
fail:
    free(pty);
    return NULL;
}

HostPtyLaunch host_pty_launch(const HostPty *pty)
{
    const MdCapabilityPolicy *policy = pty->services->policy;
    return (HostPtyLaunch){
        .shell = policy->shell_executable[0] ? policy->shell_executable : NULL,
        .cwd = policy->shell_cwd[0] ? policy->shell_cwd : NULL,
        .env = pty->cfg.env,
    };
}

static const char *locale_list[10];
static pthread_once_t locale_once = PTHREAD_ONCE_INIT;

static void locale_init(void)
{
#ifndef _WIN32
    static const char *const names[] = {"LANG", "LC_ALL", "LC_CTYPE", "LC_COLLATE", "LC_MESSAGES",
                                        "LC_MONETARY", "LC_NUMERIC", "LC_TIME"};
    static char locale_storage[9][160];
    size_t n = 0;
    bool charset = false;
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        const char *value = getenv(names[i]);
        if (!value || !*value) continue;
        bool printable = true;
        for (const unsigned char *p = (const unsigned char *)value; *p; ++p)
            if (*p <= ' ' || *p == 127) printable = false;
        int len = snprintf(locale_storage[n], sizeof(locale_storage[n]), "%s=%s", names[i], value);
        if (!printable || len < 0 || (size_t)len >= sizeof(locale_storage[n])) continue;
        charset = charset || i < 3;
        locale_list[n] = locale_storage[n];
        ++n;
    }
    /* A launchd or systemd host often has no locale; keep UTF-8 output usable. */
    if (!charset) {
        snprintf(locale_storage[n], sizeof(locale_storage[n]), "LANG=en_US.UTF-8");
        locale_list[n] = locale_storage[n];
    }
#endif
}

const char *const *host_pty_locale_env(void)
{
    pthread_once(&locale_once, locale_init);
    return locale_list;
}

bool host_pty_register(HostPty *pty, const HostPtyLauncher *launcher, void *data)
{
    if (!pty || !launcher || !launcher->spawn || !launcher->read || !launcher->write ||
        !launcher->resize || !launcher->interrupt_byte || !launcher->terminate_tree || !launcher->release || !launcher->detach)
        return false;
    pthread_mutex_lock(&pty->mu);
    bool ok = !pty->registered && !pty->disarmed && !atomic_load(&pty->services->fenced) &&
        !(atomic_load(&pty->services->disarmed) & MD_FEATURE_SHELL);
    if (ok) {
        pty->registered = true;
        pty->launcher = *launcher;
        pty->backend = data;
        atomic_store(&pty->ready, true);
        host_services_status_arm(pty->services, MD_FEATURE_SHELL);
    }
    pthread_mutex_unlock(&pty->mu);
    return ok;
}

bool host_pty_ready(const HostPty *pty)
{
    return pty && atomic_load(&pty->ready) && !atomic_load(&pty->services->fenced) &&
        !(atomic_load(&pty->services->disarmed) & MD_FEATURE_SHELL);
}

void host_pty_wake(HostPty *pty)
{
    pthread_mutex_lock(&pty->mu);
    wake(pty);
    pthread_mutex_unlock(&pty->mu);
}

void host_pty_notify(HostPty *pty, uint64_t gen, HostPtyEvent event,
                     HostPtyChild child, int code, int signal)
{
    if (!gen) return;
    pthread_mutex_lock(&pty->mu);
    for (size_t i = 0; i < ACTIVE; ++i) {
        Slot *s = &pty->active[i];
        if (s->gen != gen || !s->submitted) continue;
        uint64_t now = now_ns(pty);
        switch (event) {
        case HOST_PTY_SPAWNED:
            if (s->spawned) break;
            s->spawned = true;
            s->child = child;
            s->readable = s->writable = true;
            if (s->state == STARTING) s->state = RUNNING;
            break;
        case HOST_PTY_SPAWN_FAILED:
            if (!s->spawned) {
                s->submitted = false;
                begin_close(pty, s, now, "spawn", MD_MCP_PROCESS_FAILED, false, false);
            }
            break;
        case HOST_PTY_READABLE: s->readable = true; break;
        case HOST_PTY_WRITABLE: s->writable = true; break;
        case HOST_PTY_EXITED:
            if (s->exited) break;
            s->exited = true; s->exit_code = code; s->exit_signal = signal;
            audit(pty, &s->owner, s->gen, "exit", "status", s, now);
            /* Drain remaining bytes. EOF may precede or follow this event. */
            begin_close(pty, s, now, "exit", MD_MCP_OK, true, false);
            break;
        case HOST_PTY_CLEANED:
            s->cleanup = true;
            break;
        case HOST_PTY_GROUP_ONLY:
            host_services_shell_group_only(pty->services);
            break;
        case HOST_PTY_CLEANUP_FAILED:
            atomic_store(&pty->ready, false);
            begin_close(pty, s, now, "cleanup_failed", MD_MCP_PROCESS_FAILED, false, false);
            s->cleanup_failed = true;
            break;
        }
        wake(pty);
        break;
    }
    pthread_mutex_unlock(&pty->mu);
}

static void fence_locked(HostPty *pty)
{
    pty->disarmed = true;
    atomic_store(&pty->ready, false);
    for (size_t i = 0; i < ACTIVE; ++i) if (pty->active[i].term)
        atomic_store(&pty->active[i].term->fence->valid, false);
    for (size_t i = 0; i < TOMBS; ++i) if (pty->tomb[i].term)
        atomic_store(&pty->tomb[i].term->fence->valid, false);
}

static void slot_invalidate(void *data)
{
    HostPty *pty = data;
    pthread_mutex_lock(&pty->mu);
    fence_locked(pty);
    pthread_mutex_unlock(&pty->mu);
}

static void stop_locked(HostPty *pty)
{
    fence_locked(pty);
    bool shutdown = pty->stopping || atomic_load(&pty->services->fenced);
    for (size_t i = 0; i < ACTIVE; ++i) if (pty->active[i].gen) {
        if (shutdown) pty->active[i].stream_done = true;
        local_stop(pty, &pty->active[i], true);
    }
    for (size_t i = 0; i < TOMBS; ++i) {
        Slot *s = &pty->tomb[i];
        if (stream_pending(s) && !shutdown) {
            local_stop(pty, s, true);
            s->error = MD_MCP_CANCELLED;
        } else discard_tomb(pty, s);
    }
    wake(pty);
}

static void slot_stop(void *data)
{
    HostPty *pty = data;
    pthread_mutex_lock(&pty->mu);
    stop_locked(pty);
    pthread_mutex_unlock(&pty->mu);
}

static bool slot_stop_operation(void *data, uint64_t id, uint64_t *wire_id)
{
    HostPty *pty = data;
    bool found = false;
    if (wire_id) *wire_id = 0;
    pthread_mutex_lock(&pty->mu);
    for (size_t i = 0; i < ACTIVE + TOMBS; ++i) {
        Slot *s = i < ACTIVE ? &pty->active[i] : &pty->tomb[i - ACTIVE];
        if (s->gen && id && s->activity_id == id) {
            local_stop(pty, s, false);
            if (s->state >= CLOSED) { s->state = FAILED; s->error = MD_MCP_CANCELLED; }
            if (wire_id && stream_pending(s)) *wire_id = s->owner.connection;
            wake(pty);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&pty->mu);
    return found;
}

static void slot_destroy(void *data)
{
    HostPty *pty = data;
    pthread_mutex_lock(&pty->mu);
    pty->stopping = true;
    stop_locked(pty);
    pthread_mutex_unlock(&pty->mu);
    pthread_join(pty->worker, NULL);
    if (pty->registered) pty->launcher.detach(pty->backend);
    audit_close(pty->audit);
    pthread_cond_destroy(&pty->cv);
    pthread_mutex_destroy(&pty->mu);
    free(pty);
}

static void slot_wake(void *pty) { host_pty_wake(pty); }

void host_pty_attach(HostServices *services, const HostPtyConfig *cfg)
{
    if (services->pty.instance || atomic_load(&services->fenced) ||
        !(services->policy->enabled & MD_FEATURE_SHELL)) return;
    services->pty = (HostServiceSlot){.instance = host_pty_create(services, cfg), .invalidate = slot_invalidate,
        .wake = slot_wake, .stop = slot_stop, .destroy = slot_destroy, .stop_operation = slot_stop_operation};
    if (!services->pty.instance) host_services_status_set(services, MD_FEATURE_SHELL, HOST_FEATURE_FAILED);
#ifdef _WIN32
    else if (!host_pty_register_conpty(services->pty.instance))
        host_services_status_set(services, MD_FEATURE_SHELL, HOST_FEATURE_FAILED);
#endif
}

static MdMcpCode admit(HostPty *pty, const Owner *owner, unsigned cols, unsigned rows, Slot **out)
{
    MdMcpCode code = MD_MCP_UNAVAILABLE;
    if (!host_pty_ready(pty) || pty->generation == UINT64_MAX || pty->next_activity == UINT64_MAX)
        goto refuse;
    Slot *slot = NULL;
    for (size_t i = 0; i < ACTIVE; ++i) {
        Slot *s = &pty->active[i];
        if (!s->gen) slot = s;
        else if (same_owner(owner, &s->owner)) { slot = NULL; break; }
    }
    unsigned held = 0;
    for (size_t i = 0; i < ACTIVE; ++i) held += pty->active[i].gen != 0;
    for (size_t i = 0; i < TOMBS; ++i) {
        const Slot *s = &pty->tomb[i];
        if (!s->term || s->owner.context) continue;
        ++held; /* reserve reliable output until queued, cancelled or expired */
        if (same_owner(owner, &s->owner)) slot = NULL;
    }
    if (!slot || held >= ACTIVE) { code = MD_MCP_BUSY; goto refuse; }
    char handle[33] = {0};
    if (owner->context) {
        uint8_t random[16];
        if (RAND_bytes(random, sizeof(random)) != 1) goto refuse;
        for (size_t i = 0; i < sizeof(random); ++i)
            snprintf(handle + i * 2, 3, "%02x", (unsigned)random[i]);
    }
    Terminal *term = terminal_new(cols, rows);
    if (!term) goto refuse;
    uint64_t now = now_ns(pty);
    *slot = (Slot){.gen = ++pty->generation, .owner = *owner, .start = now,
        .interaction = now, .cols = cols, .rows = rows, .term = term,
        .activity_id = ++pty->next_activity, .host_generation = atomic_load(&pty->services->generation)};
    HostFeatureTransport transport = !owner->context ? HOST_FEATURE_STREAM :
        owner->provenance == MD_MCP_STDIO ? HOST_FEATURE_STDIO : HOST_FEATURE_HTTP;
    /* Status identifies the owner; the audit log below stays metadata-only. */
    HostFeatureOwner status_owner = host_feature_owner_viewer(owner->peer);
    if (transport != HOST_FEATURE_STREAM) {
        MdMcpCaller caller = {.provenance = owner->provenance, .connection = owner->connection};
        memcpy(caller.pubkey, owner->peer, sizeof(caller.pubkey));
        status_owner = host_feature_owner_mcp(&caller);
    }
    host_services_op_started(pty->services, MD_FEATURE_SHELL, slot->activity_id, slot->host_generation,
        &status_owner, transport, HOST_FEATURE_DUPLEX);
    memcpy(slot->handle, handle, sizeof(handle));
    *out = slot;
    audit(pty, owner, slot->gen, "open", "admitted", slot, now);
    wake(pty);
    return MD_MCP_OK;
refuse:
    audit(pty, owner, 0, "refusal", md_mcp_code_name(code), NULL, 0);
    return code;
}

static Owner mcp_owner(const MdMcpCaller *caller)
{
    Owner owner = {.context = caller->context, .caps = caller->required_caps | MD_CAP_AGENT,
        .provenance = caller->provenance,
        .connection = caller->provenance == MD_MCP_STDIO ? caller->connection : 0};
    memcpy(owner.peer, caller->pubkey, sizeof(owner.peer));
    return owner;
}

static bool loses_grant(const Slot *s, MdMcpContext *ctx, const Owner *owner,
                        MdMcpLiveFeatures lookup, void *data)
{
    return s->gen && s->owner.context == ctx && (!owner || same_caller(owner, &s->owner)) &&
        (!lookup || (s->owner.provenance == MD_MCP_LIVE_NIP98 &&
         !(lookup(s->owner.peer, s->owner.caps, data) & MD_FEATURE_SHELL)));
}

static void mcp_revoke(void *host, MdMcpContext *ctx, const MdMcpCaller *caller,
                       uint32_t features, MdMcpLiveFeatures lookup, void *data)
{
    HostPty *pty = host;
    if (!pty || !(features & MD_FEATURE_SHELL)) return;
    Owner owner = caller ? mcp_owner(caller) : (Owner){0};
    const Owner *filter = caller ? &owner : NULL;
    pthread_mutex_lock(&pty->mu);
    for (size_t i = 0; i < ACTIVE; ++i) if (loses_grant(&pty->active[i], ctx, filter, lookup, data))
        begin_close(pty, &pty->active[i], now_ns(pty), "revoked", MD_MCP_CANCELLED, false, true);
    for (size_t i = 0; i < TOMBS; ++i) if (loses_grant(&pty->tomb[i], ctx, filter, lookup, data))
        retire_slot(&pty->tomb[i]);
    pthread_mutex_unlock(&pty->mu);
}

static uint32_t mcp_ready(void *host) { return host_pty_ready(host) ? MD_FEATURE_SHELL : 0; }

const MdMcpHostProviders host_pty_mcp_providers = {.ready = mcp_ready, .revoke = mcp_revoke};

static Slot *mcp_find(HostPty *pty, const Owner *owner, const char *handle, uint64_t now)
{
    for (size_t i = 0; i < ACTIVE; ++i) {
        Slot *s = &pty->active[i];
        if (s->gen && !s->revoked && same_caller(&s->owner, owner) && !strcmp(s->handle, handle)) return s;
    }
    for (size_t i = 0; i < TOMBS; ++i) {
        Slot *s = &pty->tomb[i];
        if (s->gen && now < s->ended + 60 * SEC && same_caller(&s->owner, owner) &&
            !strcmp(s->handle, handle)) {
            if (s->term && now >= s->final_until) { terminal_free(s->term); s->term = NULL; }
            return s;
        }
    }
    return NULL;
}

static bool integer(const cJSON *args, const char *key, uint64_t min, uint64_t max,
                    uint64_t fallback, uint64_t *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!v && fallback) { *out = fallback; return true; }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < (double)min ||
        v->valuedouble > (double)max || floor(v->valuedouble) != v->valuedouble) return false;
    *out = (uint64_t)v->valuedouble;
    return true;
}

static bool dimensions(const cJSON *args, bool defaults, unsigned *cols, unsigned *rows)
{
    uint64_t c, r;
    if (!integer(args, "cols", 20, MAX_COLS, defaults ? 80 : 0, &c) ||
        !integer(args, "rows", 5, MAX_ROWS, defaults ? 24 : 0, &r)) return false;
    *cols = (unsigned)c; *rows = (unsigned)r;
    return true;
}

static bool write_input(Slot *s, const uint8_t *data, size_t len, uint64_t offset, MdMcpCode *code)
{
    Terminal *t = s->term;
    if (offset != t->accepted) {
        if (len == t->last_write_len && offset == t->accepted - len &&
            !memcmp(data, t->last_write, len)) return true;
        *code = MD_MCP_OFFSET_CONFLICT;
        return false;
    }
    if (!input_append(t, data, len, true)) { *code = MD_MCP_BUSY; return false; }
    memcpy(t->last_write, data, len);
    t->last_write_len = len;
    return true;
}

typedef enum { TOOL_OPEN, TOOL_READ, TOOL_WRITE, TOOL_RESIZE, TOOL_INTERRUPT, TOOL_SNAPSHOT, TOOL_CLOSE } Tool;
typedef struct {
    PayloadFence *fence;
    Tool tool;
    uint64_t offset, next;
    size_t len;
    bool eof, exited, visible, alternate;
    int exit_code, exit_signal, cols, rows, x, y;
    unsigned char bytes[];
} Reply;

static bool exit_metadata(cJSON *o, int code, int signal)
{
    return (signal ? cJSON_AddNullToObject(o, "exit_code") : cJSON_AddNumberToObject(o, "exit_code", code)) &&
        (signal ? cJSON_AddNumberToObject(o, "exit_signal", signal) : cJSON_AddNullToObject(o, "exit_signal"));
}

static size_t utf8(char *out, uint32_t cp)
{
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    unsigned n = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    for (unsigned i = n - 1; i; --i) { out[i] = (char)(0x80 | (cp & 0x3f)); cp >>= 6; }
    out[0] = (char)((n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | cp);
    return n;
}

typedef uint32_t Cell[VTERM_MAX_CHARS_PER_CELL];

static bool snapshot_lines(cJSON *o, const Reply *r)
{
    cJSON *lines = cJSON_AddArrayToObject(o, "lines");
    const Cell *cells = (const Cell *)r->bytes;
    for (int y = 0; lines && y < r->rows; ++y) {
        char line[MAX_COLS * sizeof(Cell) + 1];
        size_t n = 0;
        for (int x = 0; x < r->cols; ++x) {
            const uint32_t *cell = cells[y * r->cols + x];
            if (cell[0] == UINT32_MAX) continue; /* wide glyph continuation */
            if (!cell[0]) line[n++] = ' ';
            else for (size_t i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell[i]; ++i) n += utf8(line + n, cell[i]);
        }
        while (n && line[n - 1] == ' ') --n;
        line[n] = 0;
        cJSON *text = cJSON_CreateString(line);
        if (!text || !cJSON_AddItemToArray(lines, text)) { cJSON_Delete(text); return false; }
    }
    return lines != NULL;
}

static cJSON *reply_metadata(const void *payload)
{
    const Reply *r = payload;
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    bool ok = true;
    switch (r->tool) {
    case TOOL_READ: {
        unsigned char encoded[4 * ((IO_BURST + 2) / 3) + 1];
        EVP_EncodeBlock(encoded, r->bytes, (int)r->len);
        ok = cJSON_AddNumberToObject(o, "offset", (double)r->offset) &&
            cJSON_AddNumberToObject(o, "next_offset", (double)r->next) &&
            cJSON_AddBoolToObject(o, "eof", r->eof) && cJSON_AddStringToObject(o, "data", (char *)encoded) &&
            (!r->exited || exit_metadata(o, r->exit_code, r->exit_signal));
        break;
    }
    case TOOL_WRITE: ok = cJSON_AddNumberToObject(o, "next_offset", (double)r->next) != NULL; break;
    case TOOL_SNAPSHOT: {
        cJSON *cursor = cJSON_AddObjectToObject(o, "cursor");
        ok = cursor && cJSON_AddNumberToObject(cursor, "x", r->x) && cJSON_AddNumberToObject(cursor, "y", r->y) &&
            cJSON_AddBoolToObject(cursor, "visible", r->visible) && cJSON_AddBoolToObject(o, "alternate", r->alternate) &&
            cJSON_AddNumberToObject(o, "output_offset", (double)r->offset) && snapshot_lines(o, r) &&
            cJSON_AddNumberToObject(o, "cols", r->cols) && cJSON_AddNumberToObject(o, "rows", r->rows);
        break;
    }
    case TOOL_RESIZE:
        ok = cJSON_AddNumberToObject(o, "cols", r->cols) && cJSON_AddNumberToObject(o, "rows", r->rows);
        break;
    default: break;
    }
    if (!ok) { cJSON_Delete(o); return NULL; }
    return o;
}

static bool reply_valid(const void *payload)
{
    const Reply *r = payload;
    return fence_valid(r->fence);
}

static void reply_free(void *payload)
{
    Reply *r = payload;
    fence_release(r->fence);
    free(r);
}

static Reply *new_reply(MdMcpOutcome *out, Tool tool, size_t size, Terminal *term)
{
    Reply *r = calloc(1, sizeof(*r) + size);
    if (!r) { out->code = MD_MCP_IO_ERROR; return NULL; }
    r->tool = tool;
    out->payload = r;
    out->metadata = reply_metadata;
    out->free_payload = reply_free;
    if (term) {
        out->payload_valid = reply_valid;
        r->fence = term->fence;
        atomic_fetch_add(&r->fence->refs, 1);
    }
    return r;
}

static void mcp_read(Slot *s, MdMcpOutcome *out, uint64_t offset, size_t max)
{
    Terminal *t = s->term;
    if (!t) {
        if (offset != s->final_cursor) { out->code = MD_MCP_NOT_FOUND; return; }
        Reply *r = new_reply(out, TOOL_READ, 0, NULL);
        if (!r) return;
        r->offset = r->next = offset;
        r->eof = true;
        r->exited = s->exited; r->exit_code = s->exit_code; r->exit_signal = s->exit_signal;
        return;
    }
    bool replay = offset == t->first && t->read_len;
    if ((!replay && offset != t->read_next) || (replay && max < t->read_len)) {
        out->code = MD_MCP_OFFSET_CONFLICT;
        return;
    }
    size_t len = replay ? t->read_len : (size_t)(t->end - offset);
    if (len > max) len = max;
    Reply *r = new_reply(out, TOOL_READ, len, t);
    if (!r) return;
    if (!replay) { t->first = offset; t->read_next = offset + len; t->read_len = len; }
    output_copy(t, offset, r->bytes, len);
    r->offset = offset; r->next = offset + len; r->len = len;
    r->eof = s->state == CLOSED && r->next == t->end;
    r->exited = s->state == CLOSED && s->exited;
    r->exit_code = s->exit_code; r->exit_signal = s->exit_signal;
}

static void mcp_snapshot(Slot *s, MdMcpOutcome *out)
{
    if (!s->term) { out->code = MD_MCP_NOT_FOUND; return; }
    int rows, cols;
    vterm_get_size(s->term->vt, &rows, &cols);
    Reply *r = new_reply(out, TOOL_SNAPSHOT, (size_t)rows * (size_t)cols * sizeof(Cell), s->term);
    if (!r) return;
    r->rows = rows; r->cols = cols;
    VTermPos pos;
    vterm_state_get_cursorpos(vterm_obtain_state(s->term->vt), &pos);
    r->x = pos.col; r->y = pos.row;
    r->visible = s->term->cursor_visible; r->alternate = s->term->alternate;
    r->offset = s->term->end;
    Cell *cells = (Cell *)r->bytes;
    for (int y = 0; y < rows; ++y) for (int x = 0; x < cols; ++x) {
        VTermScreenCell cell = {0};
        if (vterm_screen_get_cell(s->term->screen, (VTermPos){y, x}, &cell))
            memcpy(cells[y * cols + x], cell.chars, sizeof(Cell));
    }
}

typedef struct {
    HostPty *pty;
    Tool tool;
    unsigned cols, rows;
    uint64_t offset;
    size_t len;
    uint8_t bytes[IO_BURST + 2];
    const char *handle;
} Request;

static MdMcpOutcome mcp_commit(const MdMcpCaller *caller, const cJSON *args, void *data)
{
    (void)args;
    Request *r = data;
    HostPty *pty = r->pty;
    Owner owner = mcp_owner(caller);
    MdMcpOutcome out = {0};
    /* Only bounded state copies/queue admission here. The worker owns all
     * launcher submissions and uses only nonblocking I/O under this lock. */
    pthread_mutex_lock(&pty->mu);
    uint64_t now = now_ns(pty);
    Slot *s = NULL;
    if (!host_pty_ready(pty)) out.code = MD_MCP_UNAVAILABLE;
    else if (r->tool == TOOL_OPEN) out.code = admit(pty, &owner, r->cols, r->rows, &s);
    else if (!(s = mcp_find(pty, &owner, r->handle, now))) out.code = MD_MCP_NOT_FOUND;
    if (!s) goto done;
    memcpy(out.handle, s->handle, sizeof(out.handle));
    out.state = state_name(s->state);
    if (r->tool == TOOL_OPEN) {
        /* The handle exists now. Fence its only admission receipt against
         * this terminal, not against unrelated changes to the ACL view. */
        atomic_fetch_add(&s->term->fence->refs, 1);
        out.payload = s->term->fence;
        out.payload_valid = fence_valid;
        out.free_payload = fence_release;
    }
    if (s->state == FAILED) { out.code = s->error; goto done; }
    if (s->state < CLOSED && (s->state < CLOSING || s->drain) && now >= slot_deadline(s)) {
        begin_close(pty, s, now, "deadline", MD_MCP_TIMEOUT, false, false);
        out.code = MD_MCP_TIMEOUT;
        goto done;
    }
    if (r->tool == TOOL_CLOSE) {
        begin_close(pty, s, now, "owner_close", MD_MCP_OK, false, false);
        out.state = state_name(s->state);
    } else if (s->state == CLOSING && !s->drain) goto done;
    else if (s->state != STARTING) {
        /* Natural exit still permits reads and snapshots while draining. */
        if (s->state == CLOSING && s->drain) out.state = "open";
        if (r->tool == TOOL_READ) mcp_read(s, &out, r->offset, r->len);
        else if (r->tool == TOOL_SNAPSHOT) mcp_snapshot(s, &out);
        else if (s->state == RUNNING && r->tool == TOOL_WRITE) {
            Reply *reply = new_reply(&out, TOOL_WRITE, 0, s->term);
            if (reply && write_input(s, r->bytes, r->len, r->offset, &out.code)) reply->next = s->term->accepted;
        } else if (s->state == RUNNING && r->tool == TOOL_RESIZE) {
            Reply *reply = new_reply(&out, TOOL_RESIZE, 0, s->term);
            if (reply) {
                reply->cols = (int)(s->cols = r->cols); reply->rows = (int)(s->rows = r->rows);
                s->resize_pending = true;
            }
        } else if (s->state == RUNNING && r->tool == TOOL_INTERRUPT) {
            if (!queue_interrupt(s->term)) out.code = MD_MCP_BUSY;
        } else if (r->tool != TOOL_CLOSE && r->tool != TOOL_OPEN) {
            if (s->state == CLOSED) out.code = MD_MCP_CANCELLED;
            else out.state = "pending";
        }
    }
    if (!out.code && s->state < CLOSED) { s->interaction = now; wake(pty); }
done:
    pthread_mutex_unlock(&pty->mu);
    return out;
}

static const char *const open_keys[] = {"cols", "rows"}, *const handle_keys[] = {"handle"};
static const char *const read_keys[] = {"handle", "offset", "max_bytes"};
static const char *const write_keys[] = {"handle", "offset", "data"};
static const char *const resize_keys[] = {"handle", "cols", "rows"};

static MdMcpOutcome mcp_tool(const MdMcpCaller *caller, const cJSON *args, void *data, Tool tool)
{
    MdMcpOutcome invalid = {.code = MD_MCP_INVALID_ARGS};
    Request r = {.pty = data, .tool = tool};
    if (tool != TOOL_OPEN) {
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(args, "handle");
        if (!cJSON_IsString(h) || strlen(h->valuestring) != 32 ||
            strspn(h->valuestring, "0123456789abcdef") != 32) return invalid;
        r.handle = h->valuestring;
    }
    if ((tool == TOOL_OPEN || tool == TOOL_RESIZE) && !dimensions(args, tool == TOOL_OPEN, &r.cols, &r.rows))
        return invalid;
    if ((tool == TOOL_READ || tool == TOOL_WRITE) &&
        !integer(args, "offset", 0, UINT64_C(9007199254740991), 0, &r.offset)) return invalid;
    if (tool == TOOL_READ) {
        uint64_t max;
        if (!integer(args, "max_bytes", 1, IO_BURST, 0, &max)) return invalid;
        r.len = (size_t)max;
    } else if (tool == TOOL_WRITE) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, "data");
        if (!cJSON_IsString(v)) return invalid;
        MdMcpCode code = md_mcp_base64_size(v->valuestring, IO_BURST, &r.len);
        if (code) return (MdMcpOutcome){.code = code};
        if (!r.len || EVP_DecodeBlock(r.bytes, (const unsigned char *)v->valuestring,
                                     (int)strlen(v->valuestring)) < 0) return invalid;
    }
    return md_mcp_caller_commit(caller, args, &r, mcp_commit);
}

#define SHELL_TOOL(name, type) \
    static MdMcpOutcome tool_##name(const MdMcpCaller *c, const cJSON *a, void *d) \
    { return mcp_tool(c, a, d, type); }
SHELL_TOOL(open, TOOL_OPEN)
SHELL_TOOL(read, TOOL_READ)
SHELL_TOOL(write, TOOL_WRITE)
SHELL_TOOL(resize, TOOL_RESIZE)
SHELL_TOOL(interrupt, TOOL_INTERRUPT)
SHELL_TOOL(snapshot, TOOL_SNAPSHOT)
SHELL_TOOL(close, TOOL_CLOSE)
#undef SHELL_TOOL

int host_pty_register_tools(MdMcpServer *server, HostPty *pty)
{
#define HANDLE "\"handle\":{\"type\":\"string\",\"pattern\":\"^[0-9a-f]{32}$\"}"
#define SIZE "\"cols\":{\"type\":\"integer\",\"minimum\":20,\"maximum\":240}," \
             "\"rows\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":100}"
#define OFFSET "\"offset\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":9007199254740991}"
#define ROW(name, desc, props, required) {"metadesk_shell_" #name, desc, \
    "{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{" props \
    "},\"required\":[" required "]}", tool_##name}
    static const struct {
        const char *name, *description, *schema;
        MdMcpOutcome (*call)(const MdMcpCaller *, const cJSON *, void *);
    } tools[] = {
        ROW(open, "Open the desktop user's locally enabled terminal", SIZE, ""),
        ROW(read, "Read a bounded terminal output chunk", HANDLE "," OFFSET
            ",\"max_bytes\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":16384}", "\"handle\",\"offset\",\"max_bytes\""),
        ROW(write, "Enqueue terminal input (canonical padded base64)", HANDLE "," OFFSET
            ",\"data\":{\"type\":\"string\",\"minLength\":4,\"maxLength\":21848}", "\"handle\",\"offset\",\"data\""),
        ROW(resize, "Resize the terminal", HANDLE "," SIZE, "\"handle\",\"cols\",\"rows\""),
        ROW(interrupt, "Send the terminal interrupt character; do not retry automatically", HANDLE, "\"handle\""),
        ROW(snapshot, "Read the current terminal screen, not scrollback", HANDLE, "\"handle\""),
        ROW(close, "Close the terminal and clean up its process tree", HANDLE, "\"handle\""),
    };
#undef ROW
#undef HANDLE
#undef SIZE
#undef OFFSET
    size_t i = 0;
    for (; i < sizeof(tools)/sizeof(tools[0]); ++i) {
        const char *const *keys = i == TOOL_OPEN ? open_keys : i == TOOL_READ ? read_keys :
            i == TOOL_WRITE ? write_keys : i == TOOL_RESIZE ? resize_keys : handle_keys;
        size_t count = i == TOOL_OPEN ? 2 : keys == handle_keys ? 1 : 3;
        MdMcpTool tool = {.name = tools[i].name, .description = tools[i].description,
            .input_schema = cJSON_Parse(tools[i].schema), .userdata = pty, .required_caps = MD_CAP_AGENT,
            .argument_keys = keys, .argument_count = count, .required_arguments = i == TOOL_OPEN ? 0 : count,
            .required_feature = MD_FEATURE_SHELL, .contextual = tools[i].call,
            .large_reply = i == TOOL_SNAPSHOT};
        if (!tool.input_schema || md_mcp_server_register_tool(server, &tool)) {
            cJSON_Delete(tool.input_schema);
            while (i) md_mcp_server_unregister_tool(server, tools[--i].name);
            return -1;
        }
    }
    return 0;
}

static Slot *stream_find(HostPty *pty, uint32_t epoch, uint64_t id)
{
    for (size_t i = 0; i < ACTIVE + TOMBS; ++i) {
        Slot *s = i < ACTIVE ? &pty->active[i] : &pty->tomb[i - ACTIVE];
        if (stream_pending(s) && s->owner.epoch == epoch &&
            s->owner.connection == id) return s;
    }
    return NULL;
}

static void stream_done(HostPty *pty, Slot *s)
{
    if (!s) return;
    s->stream_done = true;
    if (s->state >= CLOSED) discard_tomb(pty, s);
}

void host_pty_stream_terminal_dequeued(HostPty *pty, uint32_t epoch, MdFeatureOperations *ops, uint64_t id)
{
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ops->active[i];
        if (op->id != id || op->feature != MD_WIRE_SHELL || !op->terminal_queued) continue;
        if (pty) {
            pthread_mutex_lock(&pty->mu);
            stream_done(pty, stream_find(pty, epoch, id));
            pthread_mutex_unlock(&pty->mu);
        }
        md_feature_retire(op);
        break;
    }
}

static bool stream_state(HostPtySend send, void *data, uint64_t id, const char *state,
                         const Slot *s, MdMcpCode code, MdFeatureSendClass kind, bool discard)
{
    cJSON *o = cJSON_CreateObject();
    bool ok = o && cJSON_AddStringToObject(o, "state", code ? "failed" : state);
    if (ok && code)
        ok = cJSON_AddStringToObject(o, "code", md_mcp_code_name(code)) &&
            cJSON_AddStringToObject(o, "message", md_mcp_code_message(code));
    else if (ok && kind == MD_SEND_TERMINAL) ok = cJSON_AddBoolToObject(o, "eof", true) &&
        (!s || !s->exited || exit_metadata(o, s->exit_code, s->exit_signal));
    else if (ok && s && !strcmp(state, "open"))
        ok = cJSON_AddNumberToObject(o, "cols", s->cols) && cJSON_AddNumberToObject(o, "rows", s->rows);
    char *json = ok ? cJSON_PrintUnformatted(o) : NULL;
    MdFeatureFrame frame = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_STATE, .operation_id = id,
        .body = (const uint8_t *)json, .body_len = json ? strlen(json) : 0};
    ok = json && send(data, &frame, kind, discard);
    cJSON_free(json);
    cJSON_Delete(o);
    return ok;
}

/* A close can replace a successful terminal that hasn't reached dequeue.
 * Construct its small fixed-shape state without risking a payload allocation
 * before the writer gets to purge and reclaim that operation's reservation. */
static bool stream_closed_early(HostPtySend send, void *data, uint64_t id, const Slot *s)
{
    char body[128];
    const char *prefix = "{\"state\":\"closed\",\"eof\":true";
    int len;
    if (!s->exited) len = snprintf(body, sizeof(body), "%s}", prefix);
    else if (s->exit_signal)
        len = snprintf(body, sizeof(body), "%s,\"exit_code\":null,\"exit_signal\":%d}", prefix, s->exit_signal);
    else len = snprintf(body, sizeof(body), "%s,\"exit_code\":%d,\"exit_signal\":null}", prefix, s->exit_code);
    if (len < 0 || (size_t)len >= sizeof(body)) return false;
    MdFeatureFrame frame = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_STATE, .operation_id = id,
        .body = (const uint8_t *)body, .body_len = (size_t)len};
    return send(data, &frame, MD_SEND_TERMINAL, true);
}

static bool stream_close_command(const cJSON *args)
{
    const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(args, "op");
    static const char *const keys[] = {"op"};
    return cJSON_IsString(cmd) && !strcmp(cmd->valuestring, "close") && md_mcp_args_exact(args, keys, 1, 1);
}

static MdMcpCode stream_command(Slot *s, const cJSON *args)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, "op");
    if (!cJSON_IsString(item)) return MD_MCP_INVALID_ARGS;
    static const char *const resize[] = {"op", "cols", "rows"}, *const control[] = {"op"};
    if (!strcmp(item->valuestring, "resize")) {
        unsigned cols, rows;
        if (!md_mcp_args_exact(args, resize, 3, 3) || !dimensions(args, false, &cols, &rows))
            return MD_MCP_INVALID_ARGS;
        if (s->state != RUNNING) return MD_MCP_OK; /* valid command raced teardown */
        s->cols = cols; s->rows = rows;
        s->resize_pending = s->stream_geometry = true;
    } else if (!strcmp(item->valuestring, "interrupt")) {
        if (!md_mcp_args_exact(args, control, 1, 1)) return MD_MCP_INVALID_ARGS;
        if (s->state != RUNNING) return MD_MCP_OK; /* valid command raced teardown */
        if (!queue_interrupt(s->term)) return MD_MCP_BUSY;
    } else return MD_MCP_INVALID_ARGS;
    return MD_MCP_OK;
}

void host_pty_stream_receive(HostPty *pty, uint32_t epoch, const char *peer,
    const MdFeatureFrame *f, MdFeatureOperation *op, const cJSON *json, MdFeatureAdmission admission,
    HostPtySend send, void *data)
{
    uint64_t id = f->operation_id;
    if (!pty) {
        if (admission != MD_FEATURE_CANCELLED) {
            bool queued = stream_state(send, data, id, NULL, NULL, MD_MCP_UNAVAILABLE,
                op ? MD_SEND_TERMINAL : MD_SEND_REFUSAL, op != NULL);
            if (op) {
                op->terminal_queued = queued;
                op->service_error = MD_MCP_UNAVAILABLE;
            }
        }
        return;
    }
    pthread_mutex_lock(&pty->mu);
    Slot *s = stream_find(pty, epoch, id);
    MdMcpCode code = MD_MCP_OK;
    uint64_t now = now_ns(pty);
    if (admission == MD_FEATURE_CANCELLED) {
        if (s) {
            begin_close(pty, s, now, "cancelled", MD_MCP_CANCELLED, false, true);
            stream_done(pty, s);
        }
        goto done;
    }
    bool close = admission == MD_FEATURE_DISPATCH && f->kind == MD_FEATURE_COMMAND && stream_close_command(json);
    if (op && op->terminal_queued) {
        if (close && !op->service_error && s && s->state == CLOSED && !s->revoked) {
            begin_close(pty, s, now, "owner_close", MD_MCP_OK, false, false);
            op->terminal_queued = stream_closed_early(send, data, id, s);
        }
        goto done;
    }
    if (op && op->service_error) goto done;
    if (admission == MD_FEATURE_BUSY) code = MD_MCP_BUSY;
    else if (admission == MD_FEATURE_FLOW_ERROR) code = MD_MCP_OFFSET_CONFLICT;
    else if (f->kind == MD_FEATURE_START) {
        static const char *const keys[] = {"cols", "rows"};
        unsigned cols, rows;
        if (!md_mcp_args_exact(json, keys, 0, 2) || !dimensions(json, true, &cols, &rows))
            code = MD_MCP_INVALID_ARGS;
        else {
            Owner owner = {.epoch = epoch, .connection = id};
            snprintf(owner.peer, sizeof(owner.peer), "%s", peer);
            code = admit(pty, &owner, cols, rows, &s);
        }
    } else if (!s) code = MD_MCP_NOT_FOUND;
    else if (s->state < CLOSED && (s->state < CLOSING || s->drain) && now >= slot_deadline(s))
        code = MD_MCP_TIMEOUT;
    else if (f->kind == MD_FEATURE_DATA) {
        if (s->state != RUNNING) goto done; /* already fenced */
        if (!input_append(s->term, f->body, f->body_len, true)) code = MD_MCP_BUSY;
    } else if (f->kind == MD_FEATURE_CREDIT) {
        if (s->term && f->position > s->term->first) s->term->first = f->position;
    } else if (f->kind == MD_FEATURE_COMMAND) {
        if (close)
            begin_close(pty, s, now, "owner_close", MD_MCP_OK, false, false);
        else code = stream_command(s, json);
    }
    if (code) {
        if (s) begin_close(pty, s, now, "stream_error", code, false, true);
        bool queued = stream_state(send, data, id, NULL, NULL, code,
            op ? MD_SEND_TERMINAL : MD_SEND_REFUSAL, op != NULL);
        if (op) { op->terminal_queued = queued; op->service_error = code; }
    } else if (s) { s->interaction = now; wake(pty); }
done:
    pthread_mutex_unlock(&pty->mu);
}

void host_pty_stream_pump(HostPty *pty, uint32_t epoch, MdFeatureOperations *ops, HostPtySend send, void *data)
{
    if (pty) pthread_mutex_lock(&pty->mu);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ops->active[i];
        uint64_t id = op->id;
        if (!id || op->feature != MD_WIRE_SHELL || op->terminal_queued) continue;
        if (op->service_error) {
            op->terminal_queued = stream_state(send, data, id, NULL, NULL,
                (MdMcpCode)op->service_error, MD_SEND_TERMINAL, true);
            continue;
        }
        if (!pty) continue;
        Slot *s = stream_find(pty, epoch, id);
        if (!s || s->state == FAILED || s->revoked) {
            op->terminal_queued = stream_state(send, data, id, NULL, s,
                s ? s->error : MD_MCP_TIMEOUT, MD_SEND_TERMINAL, true);
            continue;
        }
        if (s->state == STARTING) continue;
        if (s->state == CLOSING && !s->drain) {
            if (!s->stream_closing)
                s->stream_closing = stream_state(send, data, id, "pending", s, MD_MCP_OK, MD_SEND_ORDERED, true);
            continue;
        }
        if (s->state == CLOSED && !s->term) {
            MdMcpCode code = s->drain ? MD_MCP_TIMEOUT : MD_MCP_OK;
            op->terminal_queued = stream_state(send, data, id, "closed", s, code, MD_SEND_TERMINAL, true);
            continue;
        }
        if (!op->opened && s->resize_pending) continue;
        if (!op->opened || (s->stream_geometry && !s->resize_pending)) {
            if (!stream_state(send, data, id, "open", s, MD_MCP_OK, MD_SEND_ORDERED, false)) continue;
            op->opened = true;
            s->stream_geometry = false;
        }
        Terminal *t = s->term;
        MdFeatureFlow *input = &op->flow[MD_FEATURE_VIEWER], *output = &op->flow[MD_FEATURE_HOST];
        if (s->state == RUNNING && input->cap != t->written + STREAM_WINDOW) {
            MdFeatureFrame credit = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_CREDIT,
                .operation_id = id, .position = t->written, .value = STREAM_WINDOW};
            if (send(data, &credit, MD_SEND_PROGRESS, false))
                md_feature_credit(input, false, credit.position, credit.value);
        }
        if (output->next < t->end && output->next < output->cap) {
            uint64_t len = t->end - output->next;
            if (len > output->cap - output->next) len = output->cap - output->next;
            if (len > IO_BURST) len = IO_BURST;
            uint8_t chunk[IO_BURST];
            output_copy(t, output->next, chunk, (size_t)len);
            MdFeatureFrame f = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_DATA,
                .operation_id = id, .position = output->next, .body_len = (size_t)len, .body = chunk};
            if (send(data, &f, MD_SEND_ORDERED, false)) md_feature_data(output, false, f.position, f.body_len);
        }
        if (s->state == CLOSED && output->next == t->end)
            op->terminal_queued = stream_state(send, data, id, "closed", s, MD_MCP_OK, MD_SEND_TERMINAL, false);
    }
    if (pty) pthread_mutex_unlock(&pty->mu);
}

void host_pty_stream_revoke(HostPty *pty, uint32_t epoch)
{
    if (!pty) return;
    pthread_mutex_lock(&pty->mu);
    for (size_t i = 0; i < ACTIVE; ++i) {
        Slot *s = &pty->active[i];
        if (stream_pending(s) && s->owner.epoch == epoch) {
            s->stream_done = true;
            begin_close(pty, s, now_ns(pty), "session_end", MD_MCP_CANCELLED, false, true);
        }
    }
    for (size_t i = 0; i < TOMBS; ++i) {
        Slot *s = &pty->tomb[i];
        if (stream_pending(s) && s->owner.epoch == epoch) discard_tomb(pty, s);
    }
    pthread_mutex_unlock(&pty->mu);
}
