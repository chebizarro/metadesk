#include "host_computer.h"
#include "local_computer.h"
#include "mcp_computer_observe.h"
#include "md_time.h"

#include <openssl/evp.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OBSERVATION_LIMIT 16
#define OBSERVATION_MS 30000
#define FRESH_MS 400
#define CAPTURE_MS 2000
#define REFERENCE_WAIT_MS 500
#define VIEWER_LEASE_MS 3000
#define INJECTION_MS 2000
#define HOLD_OVERHEAD_MS 500
#define LOCAL_TYPE_MS 5500

/* Private agent state, swapped into the existing HAL convenience layer only
 * under the host's native lock. The viewer's held state is never released by
 * the agent cleanup path. */
typedef struct {
    bool buttons[3];
    uint16_t keys[128];
    unsigned key_count;
} Edges;

typedef struct {
    MdMcpCaller owner;
    HostScreenshot image;
    int64_t expires;
    MdComputerMarks marks;
    MdComputerPoint last;
    bool has_last;
} Observation;

typedef struct ComputerJob ComputerJob;
typedef struct Published Published;
struct HostComputer {
    HostScreenshotService *screenshots;
    HostCaptureOwner *capture;
    MdInput *input;
    LocalComputer *local;
    pthread_mutex_t mu, standalone_mu, *native_mu;
    pthread_cond_t cv;
    pthread_t cleanup;
    bool stopping, release_pending, release_failed;
    ComputerJob *active;
    MdMcpCaller button_owner;
    int64_t button_expires, viewer_until;
    char button_tag[33];
    Edges edges; /* native_mu */
    Observation observations[OBSERVATION_LIMIT];
    Published *pending; /* bounded by contextual large-reply reservations */
};

struct ComputerJob {
    HostComputer *computer;
    MdMcpCaller caller;
    MdComputerArgs args;
    char id[MD_COMPUTER_ID_MAX + 1], text[1024];
    char mark_id[3]; /* numbered marks 1–50; empty preserves invalid input */
    MdA11ySnapshot *snapshot;
    MdComputerTarget target;
    char keys[MD_COMPUTER_KEYS_MAX][32], modifiers[MD_COMPUTER_MODIFIERS_MAX][32];
    atomic_bool interrupted;
    bool reserved, recover_release;
    uint64_t capture_deadline_ns, input_deadline_ns;
};

struct Published {
    Published *next;
    HostComputer *computer;
    MdMcpCaller owner;
    HostScreenshot image;
    MdComputerMarks marks;
    char button_tag[33];
    bool delivered;
};
typedef enum { NO_INPUT, SUBMITTED, MAY_BE_PARTIAL } Injection;

static bool is_injection(MdComputerAction action)
{
    return action >= MD_COMPUTER_MOUSE_MOVE && action < MD_COMPUTER_WAIT;
}

static unsigned input_budget(const HostComputer *c, const MdComputerArgs *a)
{
    if (a->action == MD_COMPUTER_HOLD_KEY) return a->duration_ms + HOLD_OVERHEAD_MS;
    if (a->action == MD_COMPUTER_TYPE && c->local) return LOCAL_TYPE_MS;
    return INJECTION_MS;
}

static bool same_owner(const MdMcpCaller *a, const MdMcpCaller *b)
{
    return a->context && a->context == b->context && a->provenance == b->provenance &&
        (a->provenance == MD_MCP_STDIO ? a->connection == b->connection : !strcmp(a->pubkey, b->pubkey));
}

static MdMcpCaller owner_key(const MdMcpCaller *caller)
{
    MdMcpCaller key = *caller;
    key.connected = NULL;
    key.transport = NULL;
    return key;
}

static void swap_edges(MdInput *input, Edges *edges)
{
    Edges old;
    memcpy(old.buttons, input->held_buttons, sizeof(old.buttons));
    memcpy(old.keys, input->held_keys, sizeof(old.keys));
    old.key_count = input->held_key_count;
    memcpy(input->held_buttons, edges->buttons, sizeof(edges->buttons));
    memcpy(input->held_keys, edges->keys, sizeof(edges->keys));
    input->held_key_count = edges->key_count;
    *edges = old;
}

static bool have_edges(const Edges *edges)
{
    return edges->key_count || edges->buttons[0] || edges->buttons[1] || edges->buttons[2];
}

static int release_edges(HostComputer *c)
{
    MdInput *input = c->input;
    /* Do not send an up for an edge the viewer acquired in the meantime. */
    for (unsigned b = 0; b < 3; b++)
        if (input->held_buttons[b]) c->edges.buttons[b] = false;
    for (unsigned i = c->edges.key_count; i > 0; i--) {
        for (unsigned j = 0; j < input->held_key_count; j++) {
            if (c->edges.keys[i - 1] != input->held_keys[j]) continue;
            memmove(c->edges.keys + i - 1, c->edges.keys + i,
                (c->edges.key_count - i) * sizeof(c->edges.keys[0]));
            c->edges.key_count--;
            break;
        }
    }
    swap_edges(input, &c->edges);
    int rc = md_input_release_held(input);
    swap_edges(input, &c->edges);
    return rc;
}

/* c->mu is held. Drop ownership, but keep unreleased native edges so
 * the next input request can perform one bounded recovery attempt. */
static void record_release(HostComputer *c, bool failed)
{
    c->button_owner = (MdMcpCaller){0};
    c->button_tag[0] = '\0';
    c->release_pending = false;
    if (failed && !c->release_failed)
        fprintf(stderr, "host[computer]: input release failed; new input is blocked pending recovery\n");
    c->release_failed = failed;
    pthread_cond_broadcast(&c->cv);
}

static void *cleanup_thread(void *ptr)
{
    HostComputer *c = ptr;
    pthread_mutex_lock(&c->mu);
    while (!c->stopping) {
        int64_t now = md_now_ms();
        if (c->button_owner.context && now >= c->button_expires) {
            c->release_pending = true;
            if (c->active) atomic_store(&c->active->interrupted, true);
            pthread_cond_broadcast(&c->cv);
        }
        if (c->release_pending && (!c->active || atomic_load(&c->active->interrupted))) {
            pthread_mutex_unlock(&c->mu);
            pthread_mutex_lock(c->native_mu);
            pthread_mutex_lock(&c->mu);
            bool pending = c->release_pending;
            pthread_mutex_unlock(&c->mu);
            bool failed = pending && release_edges(c) < 0;
            pthread_mutex_lock(&c->mu);
            if (pending) record_release(c, failed);
            pthread_mutex_unlock(c->native_mu);
        } else if (c->button_owner.context && !c->release_pending) {
            md_cond_timedwait_until(&c->cv, &c->mu, (uint64_t)c->button_expires * 1000000u);
        } else pthread_cond_wait(&c->cv, &c->mu);
    }
    pthread_mutex_unlock(&c->mu);
    pthread_mutex_lock(c->native_mu);
    (void)release_edges(c);
    pthread_mutex_unlock(c->native_mu);
    return NULL;
}

HostComputer *host_computer_create(HostScreenshotService *screenshots, HostCaptureOwner *capture,
    MdInput *input, pthread_mutex_t *native_mu)
{
    if (!screenshots || !capture || !md_input_is_ready(input)) return NULL;
    HostComputer *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->screenshots = screenshots;
    c->capture = capture;
    c->input = input;
    c->native_mu = native_mu ? native_mu : &c->standalone_mu;
    if (pthread_mutex_init(&c->mu, NULL)) goto fail;
    if (pthread_mutex_init(&c->standalone_mu, NULL)) goto fail_state;
    if (md_cond_init_monotonic(&c->cv)) goto fail_native;
    if (pthread_create(&c->cleanup, NULL, cleanup_thread, c)) goto fail_cv;
    return c;
fail_cv:
    pthread_cond_destroy(&c->cv);
fail_native:
    pthread_mutex_destroy(&c->standalone_mu);
fail_state:
    pthread_mutex_destroy(&c->mu);
fail:
    free(c);
    return NULL;
}

static void local_input_lost(void *data)
{
    HostComputer *c = data;
    pthread_mutex_lock(&c->mu);
    /* Also interrupt a concurrent read so cleanup can release a prior hold. */
    if (c->active) atomic_store(&c->active->interrupted, true);
    c->release_pending = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

void host_computer_set_local(HostComputer *c, LocalComputer *local)
{
    if (!c || !local) return;
    c->local = local;
    local_computer_attach(local, c->input, local_input_lost, c);
}

void host_computer_destroy(HostComputer *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->stopping = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    pthread_join(c->cleanup, NULL);
    local_computer_detach(c->local);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->standalone_mu);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

static bool revoked(const MdMcpCaller *owner, const MdMcpCaller *caller,
                    MdMcpLiveFeatures lookup, void *data)
{
    if (!owner->context) return false;
    if (caller) return same_owner(owner, caller);
    if (!lookup) return true;
    return owner->provenance == MD_MCP_LIVE_NIP98 &&
        !(lookup(owner->pubkey, MD_CAP_AGENT | MD_CAP_INPUT, data) & MD_FEATURE_SCREENSHOT);
}

void host_computer_revoke(HostComputer *c, const MdMcpCaller *caller, MdMcpLiveFeatures lookup, void *data)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0; i < OBSERVATION_LIMIT; i++)
        if (revoked(&c->observations[i].owner, caller, lookup, data)) c->observations[i] = (Observation){0};
    if (revoked(&c->button_owner, caller, lookup, data)) c->release_pending = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

void host_computer_yield_input(HostComputer *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->viewer_until = md_now_ms() + VIEWER_LEASE_MS;
    if (!have_edges(&c->edges)) { pthread_mutex_unlock(&c->mu); return; }
    if (c->active && is_injection(c->active->args.action)) atomic_store(&c->active->interrupted, true);
    c->button_owner = (MdMcpCaller){0};
    c->button_tag[0] = '\0';
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (release_edges(c) < 0) {
        pthread_mutex_lock(&c->mu);
        c->release_pending = true;
        pthread_cond_broadcast(&c->cv);
        pthread_mutex_unlock(&c->mu);
    }
}

/* Never make a reference usable while its transport write is pending. Wake
 * a next request that arrives between receiving the bytes and our write ack. */
static void unlink_publication(HostComputer *c, const Published *p)
{
    Published **link = &c->pending;
    while (*link && *link != p) link = &(*link)->next;
    if (*link) *link = p->next;
    pthread_cond_broadcast(&c->cv);
}

static void publish(void *ptr, const MdMcpCaller *caller)
{
    Published *p = ptr;
    HostComputer *c = p->computer;
    pthread_mutex_lock(&c->mu);
    p->delivered = true;
    unlink_publication(c, p);
    if (!p->image.screenshot_id[0]) { pthread_mutex_unlock(&c->mu); return; }
    size_t slot = 0;
    for (size_t i = 0; i < OBSERVATION_LIMIT; i++) {
        if (same_owner(caller, &c->observations[i].owner)) { slot = i; break; }
        if (c->observations[i].expires < c->observations[slot].expires) slot = i;
    }
    Observation *old = &c->observations[slot];
    bool keep_last = old->has_last && same_owner(caller, &old->owner) &&
        old->image.generation == p->image.generation;
    *old = (Observation){.owner = owner_key(caller), .image = p->image,
        .expires = md_now_ms() + OBSERVATION_MS, .marks = p->marks,
        .last = old->last, .has_last = keep_last};
    pthread_mutex_unlock(&c->mu);
}

static void destroy_publication(void *ptr)
{
    Published *p = ptr;
    HostComputer *c = p->computer;
    pthread_mutex_lock(&c->mu);
    if (!p->delivered) {
        if (p->button_tag[0] && !strcmp(p->button_tag, c->button_tag)) c->release_pending = true;
        unlink_publication(c, p);
    }
    pthread_mutex_unlock(&c->mu);
    free(p);
}

static bool current_image_locked(ComputerJob *job, HostScreenshot *image)
{
    HostComputer *c = job->computer;
    for (size_t i = 0; i < OBSERVATION_LIMIT; i++) {
        const Observation *o = &c->observations[i];
        if (same_owner(&job->caller, &o->owner) && md_now_ms() < o->expires &&
            !strcmp(job->args.screenshot_id, o->image.screenshot_id)) {
            if (image) {
                *image = o->image;
                const MdComputerTarget *target = md_mcp_computer_mark(&o->marks, job->args.target_id);
                if (target) job->target = *target;
            }
            return true;
        }
    }
    return false;
}

static bool find_image(ComputerJob *job, HostScreenshot *image)
{
    HostComputer *c = job->computer;
    uint64_t until = md_monotonic_ns() + REFERENCE_WAIT_MS * UINT64_C(1000000);
    pthread_mutex_lock(&c->mu);
    bool found = false;
    while (!atomic_load(&job->interrupted)) {
        if ((found = current_image_locked(job, image))) break;
        const Published *p = c->pending;
        while (p && !(same_owner(&p->owner, &job->caller) &&
               !strcmp(p->image.screenshot_id, job->args.screenshot_id))) p = p->next;
        if (!p || md_cond_timedwait_until(&c->cv, &c->mu, until)) break;
    }
    pthread_mutex_unlock(&c->mu);
    return found;
}

static bool map_point(const HostScreenshot *image, bool normalized, MdComputerPoint point,
    int *x, int *y)
{
    uint32_t fx, fy;
    if (!image || !x || !y) return false;
    if (normalized && (!md_mcp_computer_normalized_pixel(point.x, image->width, &point.x) ||
                       !md_mcp_computer_normalized_pixel(point.y, image->height, &point.y))) return false;
    if (!host_screenshot_to_frame(image, point.x, point.y, &fx, &fy) || fx > INT32_MAX || fy > INT32_MAX)
        return false;
    *x = (int)fx;
    *y = (int)fy;
    return true;
}

/* Record successful pointer movement, not an observation of where the OS
 * placed the cursor. A replacement screenshot can reuse it on this geometry. */
static void remember_position(ComputerJob *job, uint64_t generation, int x, int y)
{
    HostComputer *c = job->computer;
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0; i < OBSERVATION_LIMIT; i++) {
        Observation *o = &c->observations[i];
        if (!same_owner(&job->caller, &o->owner) || o->image.generation != generation) continue;
        o->last = (MdComputerPoint){(uint32_t)x, (uint32_t)y};
        o->has_last = true;
        break;
    }
    pthread_mutex_unlock(&c->mu);
}

static bool wait_ms(ComputerJob *job, unsigned duration)
{
    HostComputer *c = job->computer;
    uint64_t until = md_monotonic_ns() + (uint64_t)duration * 1000000u;
    pthread_mutex_lock(&c->mu);
    while (!atomic_load(&job->interrupted) && md_monotonic_ns() < until) {
        if (md_cond_timedwait_until(&c->cv, &c->mu, until)) break;
    }
    bool valid = !atomic_load(&job->interrupted);
    pthread_mutex_unlock(&c->mu);
    return valid;
}

static bool operation_current(ComputerJob *job, const MdMcpLease *lease, uint64_t geometry)
{
    return !atomic_load(&job->interrupted) && md_mcp_lease_before_deadline(lease) &&
        (!job->input_deadline_ns || md_monotonic_ns() < job->input_deadline_ns) &&
        host_screenshot_service_generation(job->computer->screenshots) == geometry &&
        md_input_is_ready(job->computer->input);
}

typedef struct {
    ComputerJob *job;
    const MdMcpLease *lease;
    uint64_t geometry;
} LocalInjection;

static bool local_injection_valid(void *data)
{
    LocalInjection *l = data;
    return operation_current(l->job, l->lease, l->geometry);
}

/* Single admission point for computer side effects, including native
 * semantic activation. Called with native_mu held, before each submission. */
static bool can_inject(ComputerJob *job, const MdMcpLease *lease, uint64_t geometry,
                       bool semantic, int x, int y)
{
    return operation_current(job, lease, geometry) &&
        local_computer_can_submit(job->computer->local, semantic, x, y);
}

static MdInputBounds observation_frame(const HostScreenshot *image)
{
    return (MdInputBounds){image->source_width, image->source_height, image->rect.x,
                           image->rect.y, image->rect.width, image->rect.height};
}

static MdMcpCode inject(ComputerJob *job, const MdMcpLease *lease, const HostScreenshot *image,
                       uint64_t geometry, Injection *injection)
{
    const MdComputerArgs *a = &job->args;
    HostComputer *c = job->computer;
    MdInput *input = c->input;
    int x[MD_COMPUTER_PATH_MAX], y[MD_COMPUTER_PATH_MAX];
    size_t count = a->path_len;
    if (count) {
        for (size_t i = 0; i < count; i++)
            if (!map_point(image, a->normalized_1000, a->path[i], &x[i], &y[i]))
                return MD_MCP_INVALID_ARGS;
    } else {
        if (a->has_start_coordinate && !map_point(image, a->normalized_1000,
            a->start_coordinate, &x[count], &y[count])) return MD_MCP_INVALID_ARGS;
        count += a->has_start_coordinate;
        if (a->has_coordinate && !map_point(image, a->normalized_1000,
            a->coordinate, &x[count], &y[count])) return MD_MCP_INVALID_ARGS;
        count += a->has_coordinate;
    }
    MdA11yCtx *a11y = NULL;
    if (a->target_id) {
        MdMcpCode target_code = md_mcp_computer_target_check(job->snapshot, &job->target);
        if (target_code) return target_code;
        a11y = md_a11y_snapshot_backend(job->snapshot);
        count++;
    }
    if (!md_mcp_lease_valid(lease)) return MD_MCP_CANCELLED;
    pthread_mutex_lock(c->native_mu);
    pthread_mutex_lock(&c->mu);
    MdMcpCode code = md_now_ms() < c->viewer_until ? MD_MCP_HUMAN_ACTIVE : MD_MCP_OK;
    pthread_mutex_unlock(&c->mu);
    if (code) goto unlock;
    if (!operation_current(job, lease, geometry)) { code = MD_MCP_CANCELLED; goto unlock; }
    if (count) {
        pthread_mutex_lock(&c->mu);
        bool current = current_image_locked(job, NULL);
        pthread_mutex_unlock(&c->mu);
        if (!current) { code = MD_MCP_STALE_GEOMETRY; goto unlock; }
    }
    const MdInputBackend *v = input->vtable;
    if ((count && !v->mouse_move) || (a->modifier_count && !v->key_event) ||
        (a->action == MD_COMPUTER_TYPE && !v->type_text) ||
        (a->action == MD_COMPUTER_SCROLL && !v->mouse_scroll) ||
        ((a->action == MD_COMPUTER_HOLD_KEY || a->action == MD_COMPUTER_KEY) && !v->key_event) ||
        (a->action >= MD_COMPUTER_LEFT_CLICK && a->action <= MD_COMPUTER_LEFT_MOUSE_UP && !v->mouse_button)) {
        code = MD_MCP_UNAVAILABLE;
        goto unlock;
    }
    if (a->action == MD_COMPUTER_LEFT_MOUSE_UP && !c->edges.buttons[MD_MOUSE_LEFT]) goto unlock;
    if (input->held_key_count || input->held_buttons[0] || input->held_buttons[1] || input->held_buttons[2]) {
        code = MD_MCP_HUMAN_ACTIVE;
        goto unlock;
    }
    if (c->edges.buttons[MD_MOUSE_LEFT] && a->action != MD_COMPUTER_LEFT_MOUSE_UP &&
        a->action != MD_COMPUTER_MOUSE_MOVE) { code = MD_MCP_BUSY; goto unlock; }
    MdInputConfig old = input->config;
    MdInputBounds frame = observation_frame(image);
    if (count && (!frame.output_width || !frame.output_height || md_input_set_bounds(input, &frame))) {
        code = MD_MCP_UNAVAILABLE;
        goto unlock;
    }
    /* Resolve the marked destination before presenting the local prompt.
     * The prompt must name the app at the verified hit, not the foreground
     * app or an untrusted label from the original observation. */
    int local_gx = 0, local_gy = 0;
    if (c->local && a->target_id &&
        (!md_mcp_computer_target_center(&job->target, &frame, &local_gx, &local_gy) ||
         !md_mcp_computer_target_point(a11y, &job->target, &frame, local_gx, local_gy,
                                       &x[count - 1], &y[count - 1]))) {
        input->config = old;
        code = MD_MCP_STALE_TARGET;
        goto unlock;
    }
    LocalInjection local = {job, lease, geometry};
    code = local_computer_begin(c->local, &job->caller, a, x, y, count, local_injection_valid, &local);
    if (!code && c->local && count) {
        pthread_mutex_lock(&c->mu);
        bool current = current_image_locked(job, NULL);
        pthread_mutex_unlock(&c->mu);
        if (!current) code = MD_MCP_STALE_GEOMETRY;
    }
    if (code) {
        local_computer_end(c->local);
        if (count) input->config = old;
        goto unlock;
    }
    job->input_deadline_ns = md_monotonic_ns() + input_budget(c, a) * UINT64_C(1000000);
    swap_edges(input, &c->edges);
    int rc = 0;
#define REQUIRE_INJECTION(semantic, x, y) do { \
    if (!can_inject(job, lease, geometry, semantic, x, y)) { code = MD_MCP_CANCELLED; goto finish; } \
} while (0)
#define EDGE(expr) do { \
    REQUIRE_INJECTION(false, 0, 0); \
    *injection = MAY_BE_PARTIAL; \
    if ((rc = (expr)) < 0) { code = MD_MCP_IO_ERROR; goto finish; } \
} while (0)
#define POSITION(expr, p) do { \
    EDGE(expr); \
    remember_position(job, geometry, x[p], y[p]); \
} while (0)
    if (a->target_id) {
        int gx, gy;
        if (c->local) {
            code = md_mcp_computer_target_check(job->snapshot, &job->target);
            if (code) goto finish;
            if (!md_mcp_computer_target_point(a11y, &job->target, &frame, local_gx, local_gy,
                                              &x[count - 1], &y[count - 1])) {
                code = MD_MCP_STALE_TARGET;
                goto finish;
            }
        }
        if (a->action == MD_COMPUTER_LEFT_CLICK && !a->modifier_count && a11y->vtable->act) {
            /* Same exact-element semantic handler as metadesk_click. Keep it
             * inside the computer lease and native-input fence. */
            MdA11yActResult result = {0};
            int fx = c->local ? x[count - 1] : 0;
            int fy = c->local ? y[count - 1] : 0;
            REQUIRE_INJECTION(true, fx, fy);
            MdA11yActOutcome outcome = a11y->vtable->act(a11y, job->target.node_id,
                                                        MD_A11Y_VERB_CLICK, &result);
            md_a11y_snapshot_invalidate(job->snapshot);
            if (outcome == MD_A11Y_ACT_DONE) {
                *injection = result.unconfirmed ? MAY_BE_PARTIAL : SUBMITTED;
                if (result.unconfirmed) code = MD_MCP_IO_ERROR;
                goto finish;
            }
            if (outcome != MD_A11Y_ACT_POINT) {
                if (result.unconfirmed) *injection = MAY_BE_PARTIAL;
                code = result.unconfirmed ? MD_MCP_IO_ERROR : MD_MCP_STALE_TARGET;
                goto finish;
            }
            gx = result.x;
            gy = result.y;
        } else if (!md_mcp_computer_target_center(&job->target, &frame, &gx, &gy)) {
            code = MD_MCP_STALE_TARGET;
            goto finish;
        }
        if (!md_mcp_computer_target_point(a11y, &job->target, &frame, gx, gy,
                                          &x[count - 1], &y[count - 1])) {
            code = MD_MCP_STALE_TARGET;
            goto finish;
        }
    }
    /* Scroll modifiers apply only to the wheel event, not the cursor move. */
    if (a->action == MD_COMPUTER_SCROLL) POSITION(md_input_mouse_move(input, x[0], y[0]), 0);
    for (size_t i = 0; i < a->modifier_count; i++) EDGE(md_input_key_edge(input, a->modifiers[i], true));
    switch (a->action) {
    case MD_COMPUTER_MOUSE_MOVE: POSITION(md_input_mouse_move(input, x[0], y[0]), 0); break;
    case MD_COMPUTER_LEFT_CLICK: case MD_COMPUTER_MIDDLE_CLICK: case MD_COMPUTER_RIGHT_CLICK:
    case MD_COMPUTER_DOUBLE_CLICK: case MD_COMPUTER_TRIPLE_CLICK: {
        int button = a->action == MD_COMPUTER_RIGHT_CLICK ? MD_MOUSE_RIGHT :
            (a->action == MD_COMPUTER_MIDDLE_CLICK ? MD_MOUSE_MIDDLE : MD_MOUSE_LEFT);
        unsigned clicks = a->action == MD_COMPUTER_TRIPLE_CLICK ? 3 : (a->action == MD_COMPUTER_DOUBLE_CLICK ? 2 : 1);
        if (clicks > 1 && v->begin_click_series) {
            REQUIRE_INJECTION(false, 0, 0);
            v->begin_click_series(input, button);
        }
        for (unsigned i = 0; i < clicks; i++) {
            POSITION(md_input_button_down(input, x[0], y[0], button), 0);
            /* 5 ms per gap: nominally 10 ms between consecutive presses. */
            if (clicks > 1) md_input_settle();
            EDGE(md_input_button_up(input, button, false, 0, 0));
            if (i + 1 < clicks) md_input_settle();
        }
        break;
    }
    case MD_COMPUTER_LEFT_CLICK_DRAG:
        POSITION(md_input_button_down(input, x[0], y[0], MD_MOUSE_LEFT), 0);
        for (size_t i = 1; i < count; i++) POSITION(md_input_mouse_move(input, x[i], y[i]), i);
        EDGE(md_input_button_up(input, MD_MOUSE_LEFT, false, 0, 0));
        break;
    case MD_COMPUTER_LEFT_MOUSE_DOWN:
        if (count) POSITION(md_input_button_down(input, x[0], y[0], MD_MOUSE_LEFT), 0);
        else EDGE(md_input_button_down_current(input, MD_MOUSE_LEFT));
        break;
    case MD_COMPUTER_LEFT_MOUSE_UP: EDGE(md_input_button_up(input, MD_MOUSE_LEFT, false, 0, 0)); break;
    case MD_COMPUTER_SCROLL: EDGE(md_input_scroll(input, a->dx, a->dy)); break;
    case MD_COMPUTER_TYPE: EDGE(md_input_type_text(input, a->text)); break;
    case MD_COMPUTER_KEY:
        for (unsigned r = 0; r < a->repeat; r++) {
            for (size_t i = 0; i < a->key_count; i++) EDGE(md_input_key_edge(input, a->keys[i], true));
            for (size_t i = a->key_count; i > 0; i--) EDGE(md_input_key_edge(input, a->keys[i-1], false));
        }
        break;
    case MD_COMPUTER_HOLD_KEY:
        EDGE(md_input_key_edge(input, a->keys[0], true));
        swap_edges(input, &c->edges);
        pthread_mutex_unlock(c->native_mu);
        bool waited = wait_ms(job, a->duration_ms);
        pthread_mutex_lock(c->native_mu);
        swap_edges(input, &c->edges);
        if (!waited) { code = MD_MCP_CANCELLED; goto finish; }
        EDGE(md_input_key_edge(input, a->keys[0], false));
        break;
    default: code = MD_MCP_UNAVAILABLE; goto finish;
    }
    for (size_t i = a->modifier_count; i > 0; i--) EDGE(md_input_key_edge(input, a->modifiers[i-1], false));
    if (*injection != NO_INPUT) *injection = SUBMITTED;
finish:
#undef POSITION
#undef EDGE
    local_computer_end(c->local);
#undef REQUIRE_INJECTION
    swap_edges(input, &c->edges);
    if (count) input->config = old;
    bool released = code && *injection != NO_INPUT;
    bool release_failed = released && release_edges(c) < 0;
    pthread_mutex_lock(&c->mu);
    if (released) record_release(c, release_failed);
    else if (!code && a->action == MD_COMPUTER_LEFT_MOUSE_DOWN && c->edges.buttons[MD_MOUSE_LEFT]) {
        c->button_owner = job->caller;
        c->button_expires = md_now_ms() + OBSERVATION_MS;
        memcpy(c->button_tag, md_mcp_lease_handle(lease), sizeof(c->button_tag));
    } else if (!c->edges.buttons[MD_MOUSE_LEFT]) {
        c->button_owner = (MdMcpCaller){0};
        c->button_tag[0] = '\0';
    }
    if (!released && (code || atomic_load(&job->interrupted)) && have_edges(&c->edges)) c->release_pending = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
unlock:
    pthread_mutex_unlock(c->native_mu);
    return code;
}

static bool job_cancelled(void *data)
{
    ComputerJob *job = data;
    return atomic_load(&job->interrupted) || md_monotonic_ns() >= job->capture_deadline_ns;
}

static void interrupt(void *data)
{
    ComputerJob *job = data;
    HostComputer *c = job->computer;
    atomic_store(&job->interrupted, true);
    pthread_mutex_lock(&c->mu);
    if (same_owner(&job->caller, &c->button_owner)) c->release_pending = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    local_computer_cancel_confirmation(c->local);
}

static void destroy_job(void *data)
{
    ComputerJob *job = data;
    HostComputer *c = job->computer;
    if (job->reserved) host_screenshot_service_release(c->screenshots);
    pthread_mutex_lock(&c->mu);
    c->active = NULL;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    free(job);
}

static bool zoom_region(const MdComputerArgs *a, const HostScreenshot *ref, MdCaptureRegion *region)
{
    if (a->region_max.x > ref->width || a->region_max.y > ref->height) return false;
    int64_t x1 = (int64_t)a->region_min.x * ref->region.width / ref->width;
    int64_t y1 = (int64_t)a->region_min.y * ref->region.height / ref->height;
    int64_t x2 = ((int64_t)a->region_max.x * ref->region.width + ref->width - 1) / ref->width;
    int64_t y2 = ((int64_t)a->region_max.y * ref->region.height + ref->height - 1) / ref->height;
    *region = (MdCaptureRegion){ref->region.x + x1, ref->region.y + y1, x2 - x1, y2 - y1};
    return true;
}

static MdMcpBlob *cursor_result(ComputerJob *job, const MdMcpLease *lease, uint64_t geometry)
{
    HostComputer *c = job->computer;
    Observation ref = {0};
    if (!md_mcp_lease_valid(lease))
        return md_mcp_lease_result(lease, NULL, MD_MCP_CANCELLED, NULL, NULL, NULL, 0);
    pthread_mutex_lock(c->native_mu);
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0; i < OBSERVATION_LIMIT; i++) {
        const Observation *o = &c->observations[i];
        if (same_owner(&job->caller, &o->owner) && md_now_ms() < o->expires &&
            o->image.generation == geometry) { ref = *o; break; }
    }
    pthread_mutex_unlock(&c->mu);
    MdMcpCode code = MD_MCP_OK;
    const char *source = NULL;
    double x = 0, y = 0;
    const HostScreenshot *image = &ref.image;
    if (!operation_current(job, lease, geometry)) code = MD_MCP_CANCELLED;
    else if (!ref.owner.context) code = MD_MCP_STALE_GEOMETRY;
    else if (image->rect.width && image->rect.height && c->input->vtable->cursor_position &&
        c->input->vtable->cursor_position(c->input, &x, &y) && isfinite(x) && isfinite(y)) {
        source = "native";
        x = (x - image->rect.x) * image->source_width / image->rect.width;
        y = (y - image->rect.y) * image->source_height / image->rect.height;
    } else if (ref.has_last) {
        source = "last_injected";
        x = ref.last.x + 0.5;
        y = ref.last.y + 0.5;
    } else code = MD_MCP_UNAVAILABLE;
    pthread_mutex_unlock(c->native_mu);

    cJSON *meta = NULL;
    if (!code) {
        x -= image->region.x;
        y -= image->region.y;
        bool in_bounds = x >= 0 && y >= 0 && x < image->region.width && y < image->region.height;
        meta = cJSON_CreateObject();
        int pixel[] = {0, 0};
        if (in_bounds) {
            pixel[0] = (int)(x * image->width / image->region.width);
            pixel[1] = (int)(y * image->height / image->region.height);
        }
        cJSON *coord = in_bounds ? cJSON_CreateIntArray(pixel, 2) : cJSON_CreateNull();
        if (!cJSON_AddItemToObject(meta, "coordinate", coord)) { cJSON_Delete(coord); code = MD_MCP_IO_ERROR; }
        if (!code && (!cJSON_AddStringToObject(meta, "source", source) ||
                      !cJSON_AddStringToObject(meta, "screenshot_id", image->screenshot_id) ||
                      !cJSON_AddBoolToObject(meta, "in_bounds", in_bounds) ||
                      !cJSON_AddStringToObject(meta, "effect", "none") ||
                      !cJSON_AddStringToObject(meta, "injection", "none"))) code = MD_MCP_IO_ERROR;
        if (code) { cJSON_Delete(meta); meta = NULL; }
    }
    MdMcpBlob *blob = md_mcp_lease_result(lease, "ready", code, meta, NULL, NULL, 0);
    if (!code) md_mcp_blob_screenshot_fence(blob, geometry);
    return blob;
}

static MdMcpBlob *work(const MdMcpLease *lease, void *data)
{
    ComputerJob *job = data;
    HostComputer *c = job->computer;
    const MdComputerArgs *a = &job->args;
    bool zoom = a->action == MD_COMPUTER_ZOOM;
    bool observe = a->action == MD_COMPUTER_OBSERVE;
    bool picture_only = zoom || observe || a->action == MD_COMPUTER_SCREENSHOT;
    bool want_image = picture_only || a->screenshot_after;
    HostScreenshot ref = {0}, image = {0};
    MdCaptureRegion region;
    MdMcpCode code = MD_MCP_OK, observation = MD_MCP_OK;
    Injection injection = NO_INPUT;
    char *encoded = NULL;
    char id[36];
    bool fresh = false;
    uint64_t geometry = host_screenshot_service_generation(c->screenshots);
    if (a->action == MD_COMPUTER_CURSOR_POSITION) return cursor_result(job, lease, geometry);
    if (!geometry || !md_input_is_ready(c->input)) { code = MD_MCP_UNAVAILABLE; goto result; }
    if (a->screenshot_id && (!find_image(job, &ref) || ref.generation != geometry)) {
        code = MD_MCP_STALE_GEOMETRY;
        goto result;
    }
    if (zoom && !zoom_region(a, &ref, &region)) { code = MD_MCP_INVALID_ARGS; goto result; }
    if (want_image) {
        code = host_screenshot_service_reserve(c->screenshots);
        if (code) goto result;
        job->reserved = true;
    }
    if (a->action == MD_COMPUTER_WAIT) {
        if (!wait_ms(job, a->duration_ms)) { code = MD_MCP_CANCELLED; goto result; }
    } else if (!picture_only) {
        code = inject(job, lease, &ref, geometry, &injection);
        if (code) goto result;
    }
    if (want_image) {
        uint64_t after = picture_only ? 0 : md_capture_clock_ns();
        if (after) (void)host_capture_owner_wait_after(c->capture, geometry, after,
            md_monotonic_ns() + FRESH_MS * UINT64_C(1000000), &job->interrupted);
        snprintf(id, sizeof(id), "s-%s", md_mcp_lease_handle(lease));
        job->capture_deadline_ns = md_monotonic_ns() + CAPTURE_MS * UINT64_C(1000000);
        observation = host_screenshot_service_capture_scaled(c->screenshots,
            zoom ? &region : NULL, geometry, zoom ? ref.screenshot_id : id,
            a->max_long_edge, job_cancelled, job, &image);
        if (md_monotonic_ns() >= job->capture_deadline_ns &&
            (!observation || observation == MD_MCP_CANCELLED) && !atomic_load(&job->interrupted))
            observation = MD_MCP_TIMEOUT;
        if (!observation) {
            encoded = malloc(4 * ((image.png_size + 2) / 3) + 1);
            if (!encoded || EVP_EncodeBlock((unsigned char *)encoded, image.png, (int)image.png_size) < 0)
                observation = MD_MCP_UNAVAILABLE;
            fresh = after && image.capture_ns > after;
        }
        code = observation;
    }
result:
    if (code && a->action == MD_COMPUTER_LEFT_MOUSE_DOWN && injection != NO_INPUT) interrupt(job);
    cJSON *meta = cJSON_CreateObject();
    bool ok = cJSON_AddStringToObject(meta, "effect", injection == NO_INPUT ? "none" : "unverified") &&
        cJSON_AddStringToObject(meta, "injection", injection == NO_INPUT ? "none" :
            injection == SUBMITTED ? "submitted" : "possibly_partial");
    if (ok && observation) ok = cJSON_AddStringToObject(meta, "observation_code", md_mcp_code_name(observation)) != NULL;
    if (ok && !code && encoded) {
        cJSON *scale = cJSON_AddObjectToObject(meta, "scale");
        ok = scale && cJSON_AddNumberToObject(scale, "x", image.scale_x) &&
            cJSON_AddNumberToObject(scale, "y", image.scale_y) &&
            cJSON_AddStringToObject(meta, "screenshot_id", image.screenshot_id) &&
            cJSON_AddNumberToObject(meta, "width", image.width) &&
            cJSON_AddNumberToObject(meta, "height", image.height) &&
            cJSON_AddBoolToObject(meta, "fresh", fresh) &&
            cJSON_AddBoolToObject(meta, "coordinate_reference", !zoom);
    }
    MdComputerMarks marks = {0};
    if (ok && !code && encoded && observe) {
        MdInputBounds frame = observation_frame(&image);
        ok = md_mcp_computer_observe(job->snapshot, &frame, image.width, image.height, meta, &marks);
    }
    free(image.png);
    image.png = NULL;
    MdMcpBlob *blob = NULL;
    Published *publication = NULL;
    bool hold = !code && a->action == MD_COMPUTER_LEFT_MOUSE_DOWN && injection == SUBMITTED;
    if (ok && !code && ((encoded && !zoom) || hold)) {
        publication = calloc(1, sizeof(*publication));
        if (!publication) ok = false;
        else {
            publication->computer = c;
            publication->owner = job->caller;
            if (encoded && !zoom) publication->image = image;
            if (observe) publication->marks = marks;
            if (hold) memcpy(publication->button_tag, md_mcp_lease_handle(lease), sizeof(publication->button_tag));
            pthread_mutex_lock(&c->mu);
            publication->next = c->pending;
            c->pending = publication;
            pthread_mutex_unlock(&c->mu);
        }
    }
    if (ok && !code && encoded && a->resource_link)
        blob = md_mcp_lease_screenshot_link(lease, meta, encoded, image.png_size, image.generation);
    else if (ok) blob = md_mcp_lease_result(lease, "ready", code, meta,
        !code && encoded ? "image/png" : NULL, encoded, image.png_size);
    else cJSON_Delete(meta);
    if (blob && !code && encoded) md_mcp_blob_screenshot_fence(blob, image.generation);
    if (publication) md_mcp_blob_on_delivery(blob, publication, publish, destroy_publication);
    else if (hold) interrupt(job);
    free(encoded);
    return blob;
}

static MdMcpBlob *recover_release(const MdMcpLease *lease, void *data)
{
    ComputerJob *job = data;
    HostComputer *c = job->computer;
    pthread_mutex_lock(c->native_mu);
    bool failed = release_edges(c) < 0;
    pthread_mutex_lock(&c->mu);
    record_release(c, failed);
    pthread_mutex_unlock(&c->mu);
    pthread_mutex_unlock(c->native_mu);
    /* Recovery never replays the request that triggered it. */
    return md_mcp_lease_result(lease, NULL, failed ? MD_MCP_INPUT_RELEASE_FAILED : MD_MCP_INPUT_RECOVERED,
        NULL, NULL, NULL, 0);
}

MdMcpOutcome host_computer_call(HostComputer *c, const MdMcpCaller *caller, const MdComputerArgs *args,
    MdA11ySnapshot *snapshot)
{
    if (!c || !md_input_is_ready(c->input) ||
        ((args->action == MD_COMPUTER_LEFT_MOUSE_DOWN || args->action == MD_COMPUTER_HOLD_KEY) &&
         caller->provenance != MD_MCP_STDIO))
        return (MdMcpOutcome){.code = MD_MCP_UNAVAILABLE};
    ComputerJob *job = calloc(1, sizeof(*job));
    if (!job) return (MdMcpOutcome){.code = MD_MCP_UNAVAILABLE};
    job->computer = c;
    job->caller = owner_key(caller);
    job->args = *args;
    job->snapshot = snapshot;
    if (args->target_id) {
        if (strlen(args->target_id) < sizeof(job->mark_id)) strcpy(job->mark_id, args->target_id);
        job->args.target_id = job->mark_id;
    }
    atomic_init(&job->interrupted, false);
    if (args->screenshot_id) {
        strcpy(job->id, args->screenshot_id);
        job->args.screenshot_id = job->id;
    }
    if (args->text) {
        strcpy(job->text, args->text);
        job->args.text = job->text;
    }
    for (size_t i = 0; i < args->key_count; i++) {
        snprintf(job->keys[i], sizeof(job->keys[i]), "%s", args->keys[i]);
        job->args.keys[i] = job->keys[i];
    }
    for (size_t i = 0; i < args->modifier_count; i++) {
        snprintf(job->modifiers[i], sizeof(job->modifiers[i]), "%s", args->modifiers[i]);
        job->args.modifiers[i] = job->modifiers[i];
    }
    pthread_mutex_lock(&c->mu);
    if (c->button_owner.context && md_now_ms() >= c->button_expires) {
        c->release_pending = true;
        if (c->active) atomic_store(&c->active->interrupted, true);
        pthread_cond_broadcast(&c->cv);
    }
    bool injecting = is_injection(args->action);
    MdMcpCode admission = MD_MCP_OK;
    if (c->stopping) admission = MD_MCP_UNAVAILABLE;
    else if (injecting && !c->release_failed && md_now_ms() < c->viewer_until) admission = MD_MCP_HUMAN_ACTIVE;
    else if (c->active || c->release_pending ||
             (c->button_owner.context && !same_owner(&c->button_owner, caller))) admission = MD_MCP_BUSY;
    else {
        job->recover_release = injecting && c->release_failed;
        c->active = job;
    }
    pthread_mutex_unlock(&c->mu);
    if (admission) {
        free(job);
        return (MdMcpOutcome){.code = admission};
    }
    if (job->recover_release)
        return md_mcp_operation_one_shot(caller, INJECTION_MS, recover_release, job, destroy_job, interrupt);
    /* Reserve separate reference, confirmation, injection and capture windows
     * in the outer lease. The inner input clock starts only after confirmation. */
    unsigned budget = args->screenshot_id ? REFERENCE_WAIT_MS : 0;
    if (injecting) budget += input_budget(c, args) + (c->local ? LOCAL_COMPUTER_CONFIRM_MS : 0);
    if (args->action == MD_COMPUTER_WAIT) budget += args->duration_ms;
    budget += CAPTURE_MS + (args->screenshot_after ? FRESH_MS : 0);
    /* Local type/hold reserve 5.5 s for injection; their largest total is
     * 5 s confirmation + 5.5 s injection + 2.4 s capture = 12.9 s. */
    return md_mcp_operation_one_shot(caller, budget, work, job, destroy_job, interrupt);
}
