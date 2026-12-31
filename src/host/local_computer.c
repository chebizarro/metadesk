#include "local_computer.h"
#include "md_time.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct LocalComputer {
    pthread_mutex_t mu;
    pthread_cond_t changed;
    LocalComputerState state;
    uint64_t epoch;
    LocalComputerApps apps;
    LocalComputerCallbacks ops;
    void *platform;
    void (*on_loss)(void *);
    void *loss_data;

    /* Native input lock: only the submitting worker and edge cleanup use
     * these fields. The platform never acquires that lock. */
    MdInput *input;
    MdInputBackend guarded;
    const MdInputBackend *native;
    uint64_t permit;
    bool confirmed;
    LocalComputerApp target;
    bool (*valid)(void *);
    void *valid_data;
    double pointer_x, pointer_y;
    bool buttons[3];
    LocalComputerApp button_target[3];
    uint32_t keys[128];
    size_t key_count;
};

bool local_computer_profile_valid(bool stdio, bool http, bool stream, bool computer, bool capture,
                                  bool no_input, bool conflicting_options)
{
    return stdio && !http && !stream && computer && capture && !no_input && !conflicting_options;
}

bool local_computer_app_id_valid(const char *id)
{
    if (!id || !*id || strlen(id) >= sizeof(((LocalComputerApp *)0)->app)) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '-')) return false;
    }
    return true;
}

LocalComputer *local_computer_create(const LocalComputerApps *apps, const LocalComputerCallbacks *ops,
                                    void *platform)
{
    if (!apps || apps->count > LOCAL_COMPUTER_APPS_MAX || !ops || !ops->consent ||
        !ops->ready || !ops->inspect || !ops->display) return NULL;
    for (size_t i = 0; i < apps->count; i++)
        if (!local_computer_app_id_valid(apps->apps[i])) return NULL;
    if (!ops->ready(platform) || !ops->consent(platform) || !ops->ready(platform)) return NULL;
    LocalComputer *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    if (pthread_mutex_init(&l->mu, NULL)) { free(l); return NULL; }
    if (md_cond_init_monotonic(&l->changed)) { pthread_mutex_destroy(&l->mu); free(l); return NULL; }
    l->apps = *apps;
    l->ops = *ops;
    l->platform = platform;
    l->state = LOCAL_PAUSED;
    l->epoch = 1;
    l->ops.display(platform, l->state, NULL, NULL, 0);
    return l;
}

LocalComputerState local_computer_state(LocalComputer *l)
{
    pthread_mutex_lock(&l->mu);
    LocalComputerState state = l->state;
    pthread_mutex_unlock(&l->mu);
    return state;
}

/* Approval alone preserves the epoch so only the waiting request can use
 * it. A pause, denied confirmation or stop invalidates that epoch. */
static void transition(LocalComputer *l, LocalComputerState state, bool lost)
{
    l->state = state;
    if (lost) ++l->epoch;
    l->ops.display(l->platform, state, NULL, NULL, 0);
    if (lost && l->on_loss) l->on_loss(l->loss_data);
    pthread_cond_broadcast(&l->changed);
}

void local_computer_activity(LocalComputer *l)
{
    pthread_mutex_lock(&l->mu);
    if (l->state == LOCAL_DRIVING || l->state == LOCAL_CONFIRMING) transition(l, LOCAL_PAUSED, true);
    pthread_mutex_unlock(&l->mu);
}

void local_computer_resume(LocalComputer *l)
{
    pthread_mutex_lock(&l->mu);
    if (l->state == LOCAL_PAUSED) transition(l, LOCAL_DRIVING, false);
    pthread_mutex_unlock(&l->mu);
}

void local_computer_approve(LocalComputer *l, uint64_t ticket)
{
    pthread_mutex_lock(&l->mu);
    if (l->state == LOCAL_CONFIRMING && l->epoch == ticket) transition(l, LOCAL_DRIVING, false);
    pthread_mutex_unlock(&l->mu);
}

void local_computer_stop(LocalComputer *l)
{
    if (!l) return;
    pthread_mutex_lock(&l->mu);
    if (l->state != LOCAL_STOPPED) transition(l, LOCAL_STOPPED, true);
    pthread_mutex_unlock(&l->mu);
}

void local_computer_cancel_confirmation(LocalComputer *l)
{
    if (!l) return;
    pthread_mutex_lock(&l->mu);
    if (l->state == LOCAL_CONFIRMING) transition(l, LOCAL_PAUSED, true);
    pthread_mutex_unlock(&l->mu);
}

static bool admitted(LocalComputer *l, uint64_t epoch)
{
    pthread_mutex_lock(&l->mu);
    bool ok = l->state == LOCAL_DRIVING && l->epoch == epoch;
    pthread_mutex_unlock(&l->mu);
    return ok;
}

static bool inspect(LocalComputer *l, bool pointer, double x, double y, LocalComputerApp *target)
{
    LocalComputerApp found = {0};
    if (!l->ops.inspect(l->platform, pointer, x, y, &found) || found.pid <= 0 ||
        !memchr(found.app, '\0', sizeof(found.app))) return false;
    for (size_t i = 0; i < l->apps.count; i++) {
        if (strcmp(found.app, l->apps.apps[i])) continue;
        if (target->pid) return target->pid == found.pid && !strcmp(target->app, found.app);
        *target = found;
        return true;
    }
    return false;
}

/* Approvals do not bypass the local keyboard policy. Whitelist ordinary
 * keys by HAL identity (including aliases), not by a shortcut denylist. */
static bool ordinary_key(const char *name)
{
    const char *allowed = "abcdefghijklmnopqrstuvwxyz0123456789";
    uint32_t sym = md_input_keysym_from_name(name);
    if (!sym) return false;
    for (const char *p = allowed; *p; p++)
        if (sym == md_input_keysym_from_name((char[]){*p, 0})) return true;
    const char *editing[] = {"space", "enter", "backspace", "delete", "left", "right", "up", "down"};
    for (size_t i = 0; i < sizeof(editing) / sizeof(editing[0]); i++)
        if (sym == md_input_keysym_from_name(editing[i])) return true;
    return false;
}

#define PREVIEW_BYTES 32
#define SUMMARY_SIZE (PREVIEW_BYTES * 4 + 64)
static void approval_summary(const MdComputerArgs *a, char summary[SUMMARY_SIZE])
{
    const char *label;
    switch (a->action) {
    case MD_COMPUTER_TYPE: {
        const unsigned char *text = (const unsigned char *)a->text;
        size_t bytes = strlen(a->text), shown = bytes < PREVIEW_BYTES ? bytes : PREVIEW_BYTES;
        char preview[PREVIEW_BYTES * 4 + 1], *p = preview;
        for (size_t i = 0; i < shown; i++) {
            unsigned char ch = text[i];
            if (ch >= 0x20 && ch <= 0x7e && ch != '"' && ch != '\\') *p++ = (char)ch;
            else { snprintf(p, 5, "\\x%02X", (unsigned)ch); p += 4; }
        }
        *p = 0;
        snprintf(summary, SUMMARY_SIZE, "Type %zu bytes: \"%s\"%s", bytes, preview, shown < bytes ? "..." : "");
        return;
    }
    case MD_COMPUTER_KEY:
        snprintf(summary, SUMMARY_SIZE, "Key: %s (repeat %u)", a->keys[0], a->repeat);
        return;
    case MD_COMPUTER_HOLD_KEY:
        snprintf(summary, SUMMARY_SIZE, "Hold key: %s (%u ms)", a->keys[0], a->duration_ms);
        return;
    case MD_COMPUTER_SCROLL: label = "Scroll"; break;
    case MD_COMPUTER_LEFT_CLICK_DRAG: label = "Drag with left button"; break;
    case MD_COMPUTER_LEFT_MOUSE_DOWN: label = "Hold left button (allows dragging within this app)"; break;
    case MD_COMPUTER_RIGHT_CLICK: label = "Right click"; break;
    case MD_COMPUTER_MIDDLE_CLICK: label = "Middle click"; break;
    case MD_COMPUTER_DOUBLE_CLICK: label = "Double click"; break;
    case MD_COMPUTER_TRIPLE_CLICK: label = "Triple click"; break;
    default: label = "Left click"; break;
    }
    snprintf(summary, SUMMARY_SIZE, "%s", label);
}

MdMcpCode local_computer_begin(LocalComputer *l, const MdMcpCaller *caller, const MdComputerArgs *a,
                              const int *x, const int *y, size_t count, bool (*valid)(void *), void *data)
{
    if (!l) return MD_MCP_OK;
    if (caller->provenance != MD_MCP_STDIO || !caller->connection || (a->target_id && !count))
        return MD_MCP_DENIED;
    if (a->modifier_count || ((a->action == MD_COMPUTER_KEY || a->action == MD_COMPUTER_HOLD_KEY) &&
        (a->key_count != 1 || !ordinary_key(a->keys[0])))) return MD_MCP_DENIED;
    if (!l->ops.ready(l->platform)) { local_computer_stop(l); return MD_MCP_UNAVAILABLE; }
    pthread_mutex_lock(&l->mu);
    uint64_t epoch = l->state == LOCAL_DRIVING ? l->epoch : 0;
    pthread_mutex_unlock(&l->mu);
    if (!epoch) return MD_MCP_DENIED;

    LocalComputerApp target = {0};
    bool release = a->action == MD_COMPUTER_LEFT_MOUSE_UP;
    if (!release) {
        /* A later move may continue an approved hold, but not turn it
         * into a drag into a different process. */
        for (size_t i = 0; i < 3; i++)
            if (l->buttons[i]) target = l->button_target[i];
        for (size_t i = 0; i < count; i++) {
            double gx, gy;
            md_input_map_to_output(&l->input->config, x[i], y[i], &gx, &gy);
            if (!valid(data) || !admitted(l, epoch)) return MD_MCP_CANCELLED;
            if (!inspect(l, true, gx, gy, &target)) {
                if (l->buttons[0] || l->buttons[1] || l->buttons[2]) local_computer_activity(l);
                return MD_MCP_DENIED;
            }
        }
        if (!count) {
            bool current_pointer = a->action == MD_COMPUTER_LEFT_MOUSE_DOWN;
            if (!inspect(l, current_pointer, NAN, NAN, &target)) return MD_MCP_DENIED;
        }
    }
    bool sensitive = !release && a->action != MD_COMPUTER_MOUSE_MOVE;
    if (sensitive) {
        char summary[SUMMARY_SIZE];
        approval_summary(a, summary);
        uint64_t deadline = md_monotonic_ns() + LOCAL_COMPUTER_CONFIRM_MS * UINT64_C(1000000);
        pthread_mutex_lock(&l->mu);
        if (l->state != LOCAL_DRIVING || l->epoch != epoch || !valid(data)) {
            pthread_mutex_unlock(&l->mu);
            return MD_MCP_CANCELLED;
        }
        epoch = ++l->epoch;
        l->state = LOCAL_CONFIRMING;
        l->ops.display(l->platform, LOCAL_CONFIRMING, target.app, summary, epoch);
        while (l->state == LOCAL_CONFIRMING && l->epoch == epoch && valid(data) &&
               md_monotonic_ns() < deadline)
            md_cond_timedwait_until(&l->changed, &l->mu, deadline);
        if (l->state == LOCAL_CONFIRMING && l->epoch == epoch) transition(l, LOCAL_PAUSED, true);
        bool approved = l->state == LOCAL_DRIVING && l->epoch == epoch && md_monotonic_ns() < deadline;
        pthread_mutex_unlock(&l->mu);
        if (!approved) return MD_MCP_DENIED;
    }
    if (!valid(data) || !admitted(l, epoch)) return MD_MCP_CANCELLED;
    l->permit = epoch;
    l->confirmed = sensitive;
    l->target = target;
    l->valid = valid;
    l->valid_data = data;
    return MD_MCP_OK;
}

void local_computer_end(LocalComputer *l)
{
    if (l) l->permit = 0;
}

/* Only the explicit set of guarded HAL primitives is exposed. New backend
 * capabilities are unavailable in local mode until given a safety check. */
static LocalComputer *policy_for(MdInput *input)
{
    return (LocalComputer *)((char *)input->vtable - offsetof(LocalComputer, guarded));
}

static bool permits(LocalComputer *l, bool pointer, double x, double y)
{
    if (!l->permit || !l->valid(l->valid_data) || !admitted(l, l->permit)) return false;
    if (!l->ops.ready(l->platform)) { local_computer_stop(l); return false; }
    LocalComputerApp expected = l->target;
    if (!expected.pid || !inspect(l, pointer, x, y, &expected)) {
        local_computer_activity(l);
        return false;
    }
    return l->valid(l->valid_data) && admitted(l, l->permit);
}

bool local_computer_can_submit(LocalComputer *l, bool semantic, int x, int y)
{
    if (!l) return true;
    if (!l->permit || !admitted(l, l->permit)) return false;
    if (!semantic) return true; /* the wrapped native primitives also inspect their destinations */
    double gx, gy;
    md_input_map_to_output(&l->input->config, x, y, &gx, &gy);
    return l->confirmed && permits(l, true, gx, gy);
}

static bool guarded_cursor(MdInput *input, double *x, double *y)
{
    return policy_for(input)->native->cursor_position(input, x, y);
}

static void guarded_click_series(MdInput *input, int button)
{
    LocalComputer *l = policy_for(input);
    /* The backend only resets its click count; each actual edge is guarded. */
    if (l->confirmed && local_computer_can_submit(l, false, 0, 0))
        l->native->begin_click_series(input, button);
}

static int guarded_move(MdInput *input, int x, int y)
{
    LocalComputer *l = policy_for(input);
    double gx, gy;
    md_input_map_to_output(&input->config, x, y, &gx, &gy);
    if (!permits(l, true, gx, gy)) return -1;
    int rc = l->native->mouse_move(input, x, y);
    if (!rc) { l->pointer_x = gx; l->pointer_y = gy; }
    return rc;
}

static int guarded_button(MdInput *input, int button, int down)
{
    LocalComputer *l = policy_for(input);
    if (button < 0 || button >= 3) return -1;
    if (down) {
        if (!l->confirmed || !permits(l, true, l->pointer_x, l->pointer_y)) return -1;
        l->buttons[button] = true;
        l->button_target[button] = l->target;
    } else if (!l->buttons[button]) return 0;
    int rc = l->native->mouse_button(input, button, down);
    if (!down && !rc) l->buttons[button] = false;
    return rc;
}

static int guarded_button_down_at(MdInput *input, int button, double x, double y)
{
    LocalComputer *l = policy_for(input);
    if (button < 0 || button >= 3 || !l->confirmed || !l->native->button_down_at ||
        !permits(l, true, x, y)) return -1;
    l->buttons[button] = true;
    l->button_target[button] = l->target;
    return l->native->button_down_at(input, button, x, y);
}

static int guarded_scroll(MdInput *input, int dx, int dy)
{
    LocalComputer *l = policy_for(input);
    /* Scroll events go to the physical cursor, not a stored AX point. */
    return l->confirmed && permits(l, true, NAN, NAN) ? l->native->mouse_scroll(input, dx, dy) : -1;
}

static int guarded_key(MdInput *input, uint32_t key, int down)
{
    LocalComputer *l = policy_for(input);
    size_t i = 0;
    while (i < l->key_count && l->keys[i] != key) ++i;
    if (down) {
        if (!l->confirmed || !permits(l, false, 0, 0)) return -1;
        if (i == l->key_count) {
            if (i == sizeof(l->keys) / sizeof(l->keys[0])) return -1;
            l->keys[l->key_count++] = key;
        }
    } else if (i == l->key_count) return 0;
    int rc = l->native->key_event(input, key, down);
    if (!down && !rc) l->keys[i] = l->keys[--l->key_count];
    return rc;
}

static int guarded_type(MdInput *input, const char *text)
{
    LocalComputer *l = policy_for(input);
    /* The schema already validates UTF-8. Bound the in-flight native call
     * to one scalar (its matching key-ups are part of that call). */
    if (!l->confirmed) return -1;
    unsigned scalars = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        size_t n = 1;
        while (n < 4 && (p[n] & 0xc0) == 0x80) ++n;
        char scalar[5] = {0};
        memcpy(scalar, p, n);
        if ((scalars++ % 32 == 0 && !permits(l, false, 0, 0)) ||
            !l->valid(l->valid_data) || !admitted(l, l->permit) ||
            l->native->type_text(input, scalar) < 0) return -1;
        p += n;
    }
    return 0;
}

static bool guarded_ready(const MdInput *input)
{
    const LocalComputer *l = (const LocalComputer *)((const char *)input->vtable - offsetof(LocalComputer, guarded));
    return !l->native->is_ready || l->native->is_ready(input);
}

void local_computer_attach(LocalComputer *l, MdInput *input, void (*on_loss)(void *), void *data)
{
    l->input = input;
    l->native = input->vtable;
    l->guarded = (MdInputBackend){
        .is_ready = guarded_ready,
        .mouse_move = l->native->mouse_move ? guarded_move : NULL,
        .mouse_button = l->native->mouse_button ? guarded_button : NULL,
        .button_down_at = guarded_button_down_at,
        .mouse_scroll = l->native->mouse_scroll ? guarded_scroll : NULL,
        .key_event = l->native->key_event ? guarded_key : NULL,
        .type_text = l->native->type_text ? guarded_type : NULL,
        .cursor_position = l->native->cursor_position ? guarded_cursor : NULL,
        .begin_click_series = l->native->begin_click_series ? guarded_click_series : NULL,
    };
    input->vtable = &l->guarded;
    pthread_mutex_lock(&l->mu);
    l->on_loss = on_loss;
    l->loss_data = data;
    pthread_mutex_unlock(&l->mu);
}

void local_computer_detach(LocalComputer *l)
{
    if (!l) return;
    pthread_mutex_lock(&l->mu);
    l->on_loss = NULL;
    l->loss_data = NULL;
    pthread_mutex_unlock(&l->mu);
    if (l->input) l->input->vtable = l->native;
    l->input = NULL;
}

void local_computer_destroy(LocalComputer *l)
{
    if (!l) return;
    local_computer_stop(l);
    local_computer_detach(l);
    pthread_cond_destroy(&l->changed);
    pthread_mutex_destroy(&l->mu);
    free(l);
}
