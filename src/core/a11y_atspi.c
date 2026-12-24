/*
 * metadesk — a11y_atspi.c
 * Linux accessibility backend: AT-SPI2 via D-Bus.
 *
 * Uses libatspi-2.0 to:
 *   1. Connect to the AT-SPI2 D-Bus registry
 *   2. Walk the accessibility tree from the desktop root
 *   3. Extract node attributes: id, role, label, states, bounds
 *   4. Build an MdA11yNode tree
 *   5. Compute deltas by comparing current vs previous snapshot
 *
 * Serialization is handled by the platform-agnostic a11y.c.
 *
 * See spec §3.3 and §10 for tree formats and agent API.
 */
#include "a11y.h"
#include "atspi.h"
#include "a11y_x11.h"

#include <atspi/atspi.h>

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "log.h"
#define MD_LOG_TAG "a11y_atspi"

/* Maximum tree depth to prevent infinite recursion from cyclic trees */
#define MD_ATSPI_MAX_DEPTH 32

/* Maximum children per node to prevent OOM on enormous trees */
#define MD_ATSPI_MAX_CHILDREN 256

#define MD_ATSPI_ROLE_ASSERT(native, role) _Static_assert(role >= 0 && role < MD_A11Y_ROLE_COUNT, "invalid AT-SPI role");
MD_A11Y_ROLE_ALIASES(MD_ATSPI_ROLE_ASSERT)
#undef MD_ATSPI_ROLE_ASSERT

/* ── Backend-private state ───────────────────────────────────── */

typedef struct {
    GMutex mu;
    GCond changed;
    char *app_bus;
    bool seen;
} ActionObservation;

typedef struct {
    ActionObservation   *observing;     /* borrowed, dispatcher thread only */
    atomic_bool          connected;     /* event-driven, never takes tree lock   */
    DBusConnection      *bus;           /* borrowed from libatspi until exit     */
    uint64_t             next_id;        /* monotonic ID counter for node IDs     */
    GMutex               lock;           /* protects next_id + backend state      */
    AtspiEventListener  *listener;       /* push-change listener registered below */
    GThread             *event_thread;   /* runs the AT-SPI/GLib event loop       */
    GMainLoop           *event_loop;     /* owned; never libatspi's global loop   */
    gboolean             subscribed;     /* listener registered; the callback
                                          * itself lives on the MdA11yCtx         */
} AtspiState;

/* libatspi is a process-wide runtime, not a per-MdA11yCtx connection.
 * In 2.52, atspi_exit disposes app caches but retains the app-name table;
 * reinitialization or deferred dispatch then resolves disposed NULL caches.
 * Keep library caches alive across backend instances and exit once,
 * at process shutdown, after all instance listeners/filters have detached. */
static gboolean atspi_runtime_initialized;
static gboolean atspi_runtime_exit_registered;

/* ── Internal: convert AtspiAccessible to MdA11yNode ─────────── */

static char *atspi_element_id(AtspiAccessible *acc) {
    AtspiObject *object = ATSPI_OBJECT(acc);
    if (!object || !object->app || !object->app->bus_name || !object->path)
        return NULL;
    return g_strdup_printf("atspi:%s:%s", object->app->bus_name, object->path);
}

/* Map one AT-SPI state to its canonical wire name, or NULL if metadesk has
 * no vocabulary entry for it (e.g. HORIZONTAL, OPAQUE, MANAGES_DESCENDANTS). */
static const char *atspi_state_name(AtspiStateType st) {
    const char *name = NULL;
    switch (st) {
        case ATSPI_STATE_ACTIVE:     name = md_a11y_state_name(MD_A11Y_STATE_ACTIVE);     break;
        case ATSPI_STATE_ENABLED:    name = md_a11y_state_name(MD_A11Y_STATE_ENABLED);    break;
        case ATSPI_STATE_FOCUSED:    name = md_a11y_state_name(MD_A11Y_STATE_FOCUSED);    break;
        case ATSPI_STATE_VISIBLE:    name = md_a11y_state_name(MD_A11Y_STATE_VISIBLE);    break;
        case ATSPI_STATE_SHOWING:    name = md_a11y_state_name(MD_A11Y_STATE_SHOWING);    break;
        case ATSPI_STATE_SELECTED:   name = md_a11y_state_name(MD_A11Y_STATE_SELECTED);   break;
        case ATSPI_STATE_CHECKED:    name = md_a11y_state_name(MD_A11Y_STATE_CHECKED);    break;
        case ATSPI_STATE_EDITABLE:   name = md_a11y_state_name(MD_A11Y_STATE_EDITABLE);   break;
        case ATSPI_STATE_EXPANDABLE: name = md_a11y_state_name(MD_A11Y_STATE_EXPANDABLE); break;
        case ATSPI_STATE_EXPANDED:   name = md_a11y_state_name(MD_A11Y_STATE_EXPANDED);   break;
        case ATSPI_STATE_FOCUSABLE:  name = md_a11y_state_name(MD_A11Y_STATE_FOCUSABLE);  break;
        case ATSPI_STATE_SENSITIVE:  name = md_a11y_state_name(MD_A11Y_STATE_SENSITIVE);   break;
        case ATSPI_STATE_SELECTABLE: name = md_a11y_state_name(MD_A11Y_STATE_SELECTABLE); break;
        case ATSPI_STATE_MODAL:      name = md_a11y_state_name(MD_A11Y_STATE_MODAL);      break;
        case ATSPI_STATE_MULTI_LINE: name = md_a11y_state_name(MD_A11Y_STATE_MULTILINE);  break;
        case ATSPI_STATE_SINGLE_LINE:name = md_a11y_state_name(MD_A11Y_STATE_SINGLELINE); break;
        case ATSPI_STATE_DEFUNCT:    name = md_a11y_state_name(MD_A11Y_STATE_DEFUNCT);     break;
        default: break;
        }
    return name;
}

/* Fill node->states with the canonical names of the mapped states only.
 * The array is compacted: state_count is the number of mapped states and
 * there are never NULL holes, so consumers may index states[0..count) freely.
 * Unmapped AT-SPI states are dropped (they have no metadesk vocabulary). */
void md_atspi_extract_states(AtspiStateSet *state_set, MdA11yNode *node) {
    if (!state_set || !node) return;

    GArray *states = atspi_state_set_get_states(state_set);
    if (!states || states->len == 0) {
        if (states) g_array_free(states, TRUE);
        return;
    }

    char **names = calloc((size_t)states->len, sizeof(char *));
    if (!names) {
        g_array_free(states, TRUE);
        return;
    }

    int count = 0;
    for (guint i = 0; i < states->len; i++) {
        const char *name =
            atspi_state_name(g_array_index(states, AtspiStateType, i));
        if (!name) continue;
        char *dup = strdup(name);
        if (!dup) continue;
        names[count++] = dup;
    }
    g_array_free(states, TRUE);

    if (count == 0) {
        free(names);
        return;
    }

    node->states = names;
    node->state_count = count;
}

static void extract_states(AtspiStateSet *state_set, MdA11yNode *node) {
    md_atspi_extract_states(state_set, node);
}

static MdA11yNode *walk_accessible(AtspiState *st, AtspiAccessible *acc,
                                   int depth) {
    if (!acc || depth > MD_ATSPI_MAX_DEPTH)
        return NULL;

    GError *error = NULL;

    MdA11yNode *node = calloc(1, sizeof(MdA11yNode));
    if (!node) return NULL;

    node->id = atspi_element_id(acc);

    /* Role */
    gchar *role_name = atspi_accessible_get_role_name(acc, &error);
    if (role_name) {
        node->role = strdup(md_a11y_role_name(md_a11y_role_lookup(role_name)));
        g_free(role_name);
    } else {
        node->role = strdup(md_a11y_role_name(MD_A11Y_ROLE_UNKNOWN));
    }
    if (error) { g_error_free(error); error = NULL; }

    /* Label (accessible name) */
    gchar *name = atspi_accessible_get_name(acc, &error);
    if (name && name[0] != '\0')
        node->label = strdup(name);
    if (name) g_free(name);
    if (error) { g_error_free(error); error = NULL; }

    /* States */
    AtspiStateSet *state_set = atspi_accessible_get_state_set(acc);
    if (state_set) {
        extract_states(state_set, node);
        g_object_unref(state_set);
    }

    /* Bounds (component interface) */
    AtspiComponent *comp = atspi_accessible_get_component_iface(acc);
    if (comp) {
        AtspiRect *extent = atspi_component_get_extents(
            comp, ATSPI_COORD_TYPE_SCREEN, &error);
        if (extent) {
            node->x = extent->x;
            node->y = extent->y;
            node->w = extent->width;
            node->h = extent->height;
            g_free(extent);
        }
        if (error) { g_error_free(error); error = NULL; }
        g_object_unref(comp);
    }

    /* Children */
    int child_count = atspi_accessible_get_child_count(acc, &error);
    if (error) { g_error_free(error); error = NULL; child_count = 0; }

    if (child_count > MD_ATSPI_MAX_CHILDREN)
        child_count = MD_ATSPI_MAX_CHILDREN;

    if (child_count > 0) {
        node->children = calloc((size_t)child_count, sizeof(MdA11yNode *));
        if (node->children) {
            int actual = 0;
            for (int i = 0; i < child_count; i++) {
                AtspiAccessible *child = atspi_accessible_get_child_at_index(
                    acc, i, &error);
                if (error) { g_error_free(error); error = NULL; }
                if (!child) continue;

                /* Skip defunct children */
                AtspiStateSet *child_states = atspi_accessible_get_state_set(child);
                bool defunct = false;
                if (child_states) {
                    defunct = atspi_state_set_contains(child_states, ATSPI_STATE_DEFUNCT);
                    g_object_unref(child_states);
                }

                if (!defunct) {
                    MdA11yNode *child_node = walk_accessible(st, child, depth + 1);
                    if (child_node)
                        node->children[actual++] = child_node;
                }
                g_object_unref(child);
            }
            node->child_count = actual;
        }
    }

    return node;
}

/* ── Change subscriptions ────────────────────────────────────── */

static const char *const atspi_change_events[] = {
    "object:state-changed",
    "object:children-changed",
    "object:property-change:accessible-name",
    "object:text-changed",
    "window:activate",
};

static gpointer atspi_event_loop_thread(gpointer data) {
    AtspiState *st = data;

    g_main_loop_run(st->event_loop);
    return NULL;
}

/* Another default-context dispatcher may run this before our thread has
 * entered run(). Keep the source pending until the owned loop is running;
 * quitting before run() would otherwise be lost. */
static gboolean atspi_quit_from_loop(gpointer data) {
    GMainLoop *loop = data;
    if (!g_main_loop_is_running(loop)) return G_SOURCE_CONTINUE;
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

static void atspi_change_event_cb(AtspiEvent *event, void *user_data) {
    MdA11yCtx *ctx = user_data;
    AtspiState *st = ctx ? ctx->backend_data : NULL;

    if (st && st->observing && event && event->source) {
        ActionObservation *obs = st->observing;
        AtspiApplication *app = ATSPI_OBJECT(event->source)->app;
        const char *kind = event->type;
        if (app && g_strcmp0(app->bus_name, obs->app_bus) == 0 &&
            (g_str_has_prefix(kind, "object:text-changed") ||
             g_str_has_prefix(kind, "object:children-changed") ||
             !strcmp(kind, "object:property-change:accessible-name") ||
             !strcmp(kind, "object:state-changed:checked") ||
             !strcmp(kind, "object:state-changed:expanded"))) {
            g_mutex_lock(&obs->mu);
            if (!obs->seen) {
                MD_LOG_D("action observation: %s", kind);
                obs->seen = true;
                g_cond_signal(&obs->changed);
            }
            g_mutex_unlock(&obs->mu);
        }
    }
    if (st) md_a11y_change_dispatch(ctx);

    if (event)
        g_boxed_free(ATSPI_TYPE_EVENT, event);
}

static int atspi_register_change_events(AtspiState *st) {
    for (size_t i = 0; i < sizeof(atspi_change_events) / sizeof(atspi_change_events[0]); i++) {
        GError *error = NULL;
        if (!atspi_event_listener_register(st->listener, atspi_change_events[i], &error)) {
            if (error) {
                MD_LOG_E("failed to register %s: %s", atspi_change_events[i], error->message);
                g_error_free(error);
            } else {
                MD_LOG_E("failed to register %s", atspi_change_events[i]);
            }

            for (size_t j = 0; j < i; j++) {
                GError *dereg_error = NULL;
                atspi_event_listener_deregister(st->listener,
                                                atspi_change_events[j],
                                                &dereg_error);
                if (dereg_error) g_error_free(dereg_error);
            }
            return -1;
        }
    }
    return 0;
}

static void atspi_deregister_change_events(AtspiEventListener *listener) {
    if (!listener) return;

    for (size_t i = 0; i < sizeof(atspi_change_events) / sizeof(atspi_change_events[0]); i++) {
        GError *error = NULL;
        atspi_event_listener_deregister(listener, atspi_change_events[i], &error);
        if (error) g_error_free(error);
    }
}

typedef struct {
    GSourceFunc callback;
    gpointer data;
    pthread_mutex_t lock;
    pthread_cond_t done_cond;
    bool done;
    atomic_bool published;
} AtspiContextOp;

static gboolean atspi_context_op(gpointer data) {
    AtspiContextOp *op = data;
    /* Explicit publication across the GLib source boundary, before touching
     * the request's mutex or borrowed stack payload. */
    if (!atomic_load_explicit(&op->published, memory_order_acquire)) abort();
    pthread_mutex_lock(&op->lock);
    GSourceFunc callback = op->callback;
    gpointer callback_data = op->data;
    pthread_mutex_unlock(&op->lock);
    callback(callback_data);
    pthread_mutex_lock(&op->lock);
    op->done = true;
    pthread_cond_signal(&op->done_cond);
    pthread_mutex_unlock(&op->lock);
    return G_SOURCE_REMOVE;
}

/* The owned dispatcher exists before every handoff. Publish both the request
 * and its completion through one pthread mutex, including stack-owned data.
 * Shutdown must enqueue: invoke_full can run inline and ignore priority. */
static void atspi_invoke_sync_priority(GSourceFunc callback, gpointer data,
                                        int priority) {
    GMainContext *context = g_main_context_default();
    bool owner = g_main_context_is_owner(context);
    if (owner && priority != G_PRIORITY_LOW) {
        callback(data);
        return;
    }
    AtspiContextOp op = { .callback = callback, .data = data };
    pthread_mutex_init(&op.lock, NULL);
    pthread_cond_init(&op.done_cond, NULL);
    atomic_init(&op.published, false);
    pthread_mutex_lock(&op.lock);
    GSource *source = g_idle_source_new();
    g_source_set_priority(source, priority);
    g_source_set_callback(source, atspi_context_op, &op, NULL);
    atomic_store_explicit(&op.published, true, memory_order_release);
    g_source_attach(source, context);
    g_source_unref(source);
    while (!op.done) {
        if (owner) {
            /* exit() can be called from a context callback. Drain the queued
             * low-priority operation without waiting on our own ownership. */
            pthread_mutex_unlock(&op.lock);
            g_main_context_iteration(context, TRUE);
            pthread_mutex_lock(&op.lock);
        } else {
            pthread_cond_wait(&op.done_cond, &op.lock);
        }
    }
    pthread_mutex_unlock(&op.lock);
    pthread_cond_destroy(&op.done_cond);
    pthread_mutex_destroy(&op.lock);
}

static void atspi_invoke_sync(GSourceFunc callback, gpointer data) {
    atspi_invoke_sync_priority(callback, data, G_PRIORITY_DEFAULT);
}

typedef struct {
    AtspiState *st;
    AtspiEventListener *listener;
    gboolean add;
    int result;
} AtspiListenerOp;

static gboolean atspi_listener_op(gpointer data) {
    AtspiListenerOp *op = data;
    if (op->add)
        op->result = atspi_register_change_events(op->st);
    else
        atspi_deregister_change_events(op->listener);
    return G_SOURCE_REMOVE;
}

static int atspi_update_listener(AtspiState *st, AtspiEventListener *listener,
                                  gboolean add) {
    AtspiListenerOp op = { .st = st, .listener = listener, .add = add };
    atspi_invoke_sync(atspi_listener_op, &op);
    return op.result;
}

/* Disconnect dispatch outlives subscriptions. Own both loop and quit source
 * so a competing default-context dispatcher cannot issue a premature quit
 * or leave a stale source targeting the next backend instance. */
static void atspi_stop_event_thread(AtspiState *st) {
    if (!st) return;

    g_mutex_lock(&st->lock);
    GThread *event_thread = st->event_thread;
    st->event_thread = NULL;
    g_mutex_unlock(&st->lock);
    if (!event_thread) return;

    GSource *quit = g_idle_source_new();
    g_source_set_priority(quit, G_PRIORITY_HIGH);
    g_source_set_callback(quit, atspi_quit_from_loop,
                          g_main_loop_ref(st->event_loop),
                          (GDestroyNotify)g_main_loop_unref);
    g_source_attach(quit, g_main_loop_get_context(st->event_loop));
    g_thread_join(event_thread);
    g_source_destroy(quit);
    g_source_unref(quit);
}

static void atspi_teardown_subscription(AtspiState *st) {
    g_mutex_lock(&st->lock);
    AtspiEventListener *listener = st->listener;
    st->listener = NULL;
    st->subscribed = FALSE;
    g_mutex_unlock(&st->lock);
    if (listener) {
        atspi_update_listener(st, listener, FALSE);
        g_object_unref(listener);
    }
}

/* libatspi dispatches this local signal on its GLib event context. Do not
 * take the tree lock here: a synchronous backend call may be holding it. */
static DBusHandlerResult atspi_bus_filter(DBusConnection *bus,
                                          DBusMessage *message, void *data) {
    (void)bus;
    AtspiState *st = data;
    if (dbus_message_is_signal(message, DBUS_INTERFACE_LOCAL, "Disconnected"))
        atomic_store(&st->connected, false);
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

typedef struct { AtspiState *st; int result; } AtspiInitOp;

static void atspi_runtime_shutdown(void);

static gboolean atspi_init_on_context(gpointer data) {
    AtspiInitOp *op = data;
    AtspiState *st = op->st;
    op->result = atspi_runtime_initialized ? 1 : atspi_init();
    if (op->result != 0 && op->result != 1) return G_SOURCE_REMOVE;
    atspi_runtime_initialized = TRUE;
    if (!atspi_runtime_exit_registered) {
        if (atexit(atspi_runtime_shutdown) != 0) { op->result = -1; return G_SOURCE_REMOVE; }
        atspi_runtime_exit_registered = TRUE;
    }

    st->bus = atspi_get_a11y_bus();
    if (!st->bus) goto fail;
    /* Install the disconnect policy/filter before this context can dispatch
     * a disconnect, not after returning to the initializing caller. */
    dbus_connection_set_exit_on_disconnect(st->bus, FALSE);
    if (!dbus_connection_add_filter(st->bus, atspi_bus_filter, st, NULL))
        goto fail;
    if (!dbus_connection_get_is_connected(st->bus))
        atomic_store(&st->connected, false);
    return G_SOURCE_REMOVE;

fail:
    op->result = -1;
    return G_SOURCE_REMOVE;
}

static gboolean atspi_detach_on_context(gpointer data) {
    AtspiState *st = data;
    if (st->bus) dbus_connection_remove_filter(st->bus, atspi_bus_filter, st);
    st->bus = NULL;
    return G_SOURCE_REMOVE;
}

static gboolean atspi_runtime_exit_on_context(gpointer data) {
    AtspiState *runtime = data;
    if (atspi_runtime_initialized) atspi_exit();
    atspi_runtime_initialized = FALSE;
    /* No dispatch turn may run after disposing the global caches. The exit
     * operation runs below deferred-message priority, draining queued work
     * first, and quits in this same context operation, not a later idle. */
    g_main_loop_quit(runtime->event_loop);
    return G_SOURCE_REMOVE;
}

static void atspi_runtime_shutdown(void) {
    if (!atspi_runtime_initialized) return;
    /* Backend instances have detached and joined their dispatchers. Own a
     * dispatcher for the final context handoff, even when no caller has a
     * default main loop. Do not leave a thread alive between instances. */
    AtspiState runtime = {0};
    g_mutex_init(&runtime.lock);
    runtime.event_loop = g_main_loop_new(NULL, FALSE);
    runtime.event_thread = g_thread_new("md-atspi-exit", atspi_event_loop_thread, &runtime);
    atspi_invoke_sync_priority(atspi_runtime_exit_on_context, &runtime, G_PRIORITY_LOW);
    atspi_stop_event_thread(&runtime);
    g_main_loop_unref(runtime.event_loop);
    g_mutex_clear(&runtime.lock);
}

/* ── Vtable implementation ───────────────────────────────────── */

static int atspi_init_backend(MdA11yCtx *ctx) {
    AtspiState *st = calloc(1, sizeof(*st));
    if (!st) return -1;
    g_mutex_init(&st->lock);
    st->event_loop = g_main_loop_new(NULL, FALSE);
    atomic_init(&st->connected, true);
    st->event_thread = g_thread_try_new("md-atspi-events", atspi_event_loop_thread, st, NULL);
    if (!st->event_thread) goto fail;
    AtspiInitOp op = { .st = st };
    atspi_invoke_sync(atspi_init_on_context, &op);
    if (op.result != 0 && op.result != 1) {
        MD_LOG_E("failed to initialize AT-SPI2 (code %d)", op.result);
        goto fail;
    }
    ctx->backend_data = st;
    return 0;
fail:
    atspi_stop_event_thread(st);
    g_main_loop_unref(st->event_loop);
    g_mutex_clear(&st->lock);
    free(st);
    return -1;
}

/* The 2.52 libatspi desktop cache is initially populated by GetChildren;
 * an embed after that snapshot can be absent until the signal is dispatched.
 * Read registry membership live when resolving a tree or an action, without
 * disabling the caches of every toolkit application. */
static AtspiAccessible *registry_desktop(void) {
    AtspiAccessible *desktop = atspi_get_desktop(0);
    if (desktop) atspi_accessible_clear_cache_single(desktop);
    return desktop;
}

static int atspi_get_tree_unlocked(MdA11yCtx *ctx, MdA11yNode **out_root) {
    AtspiState *st = ctx->backend_data;
    if (!st || !atomic_load(&st->connected) || !out_root) return -1;

    AtspiAccessible *desktop = registry_desktop();
    if (!desktop) {
        MD_LOG_E("failed to get desktop");
        return -1;
    }

    GError *error = NULL;
    int app_count = atspi_accessible_get_child_count(desktop, &error);
    if (error) { g_error_free(error); error = NULL; }

    MdA11yNode *root = calloc(1, sizeof(MdA11yNode));
    if (!root) {
        g_object_unref(desktop);
        return -1;
    }

    st->next_id = 0;

    root->id = strdup("desktop");
    root->role = strdup(md_a11y_role_name(MD_A11Y_ROLE_DESKTOP));
    root->label = strdup("Desktop");

    if (app_count > 0) {
        if (app_count > MD_ATSPI_MAX_CHILDREN)
            app_count = MD_ATSPI_MAX_CHILDREN;

        root->children = calloc((size_t)app_count, sizeof(MdA11yNode *));
        if (root->children) {
            int actual = 0;
            for (int i = 0; i < app_count; i++) {
                AtspiAccessible *app = atspi_accessible_get_child_at_index(
                    desktop, i, &error);
                if (error) { g_error_free(error); error = NULL; }
                if (!app) continue;

                MdA11yNode *app_node = walk_accessible(st, app, 1);
                if (app_node)
                    root->children[actual++] = app_node;
                g_object_unref(app);
            }
            root->child_count = actual;
        }
    }

    g_object_unref(desktop);
    *out_root = root;
    return 0;
}

typedef struct { MdA11yCtx *ctx; MdA11yNode **out_root; int result; } AtspiTreeOp;

static gboolean atspi_get_tree_on_context(gpointer data) {
    AtspiTreeOp *op = data;
    AtspiState *st = op->ctx->backend_data;
    g_mutex_lock(&st->lock);
    op->result = atspi_get_tree_unlocked(op->ctx, op->out_root);
    g_mutex_unlock(&st->lock);
    return G_SOURCE_REMOVE;
}

/* libatspi is single-threaded. Its async requests arm their notify only
 * after dbus_connection_send_with_reply() returns (get_application's
 * GetApplicationBusAddress from atspi_get_desktop, for example), and its
 * synchronous calls dispatch the connection from the calling thread. Walking
 * on a caller thread while another thread dispatches the default context lets
 * a reply complete before the notify is armed; libdbus then never runs it,
 * stranding libatspi's DBusPendingCall reference and reply (md-x16). Walk on
 * the context so no dispatch can interleave with libatspi's calls. */
static int atspi_get_tree(MdA11yCtx *ctx, MdA11yNode **out_root) {
    AtspiState *st = ctx ? ctx->backend_data : NULL;
    if (!st) return -1;

    AtspiTreeOp op = { .ctx = ctx, .out_root = out_root, .result = -1 };
    atspi_invoke_sync(atspi_get_tree_on_context, &op);
    return op.result;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AtspiAccessible, g_object_unref)

typedef struct {
    const char *id;
    int x, y;
    bool activate;
    const char *refusal;
} AtspiClickOp;

static AtspiRect *screen_extent(AtspiAccessible *obj) {
    AtspiComponent *c = atspi_accessible_get_component_iface(obj);
    if (!c) return NULL;
    GError *error = NULL;
    AtspiRect *r = atspi_component_get_extents(c, ATSPI_COORD_TYPE_SCREEN, &error);
    g_object_unref(c);
    if (error) { g_error_free(error); g_free(r); return NULL; }
    return r;
}

static bool atspi_showing(AtspiAccessible *obj) {
    atspi_accessible_clear_cache(obj);
    AtspiStateSet *states = atspi_accessible_get_state_set(obj);
    if (!states) return false;
    bool ok = atspi_state_set_contains(states, ATSPI_STATE_VISIBLE) &&
              atspi_state_set_contains(states, ATSPI_STATE_SHOWING) &&
              !atspi_state_set_contains(states, ATSPI_STATE_DEFUNCT);
    g_object_unref(states);
    return ok;
}

/* Bind the server's topmost managed X client to exactly one accessible
 * toplevel using its local PID, a unique title, and its screen frame.
 * Do not use AT-SPI desktop children as a stacking order. */
static AtspiAccessible *atspi_window(const MdA11yX11Window *native) {
    AtspiAccessible *desktop = registry_desktop(), *match = NULL;
    if (!desktop) return NULL;
    GError *error = NULL;
    int apps = atspi_accessible_get_child_count(desktop, &error);
    if (apps > MD_ATSPI_MAX_CHILDREN) goto fail;
    for (int i = 0; i < apps && !error; ++i) {
        g_autoptr(AtspiAccessible) app = atspi_accessible_get_child_at_index(desktop, i, &error);
        if (!app || error) goto fail;
        guint pid = atspi_accessible_get_process_id(app, NULL);
        if (pid != native->pid) continue;
        atspi_accessible_clear_cache(app);
        int count = atspi_accessible_get_child_count(app, &error);
        if (count < 0 || count > MD_ATSPI_MAX_CHILDREN) goto fail;
        for (int j = 0; j < count && !error; ++j) {
            g_autoptr(AtspiAccessible) win = atspi_accessible_get_child_at_index(app, j, &error);
            if (!win || error) goto fail;
            atspi_accessible_clear_cache(win);
            AtspiRole role = atspi_accessible_get_role(win, &error);
            if (error) goto fail;
            if (role != ATSPI_ROLE_FRAME && role != ATSPI_ROLE_WINDOW &&
                role != ATSPI_ROLE_DIALOG) continue;
            g_autofree char *name = atspi_accessible_get_name(win, &error);
            if (error) goto fail;
            if (!name || strcmp(name, native->title)) continue;
            if (match) goto fail;
            g_autofree AtspiRect *r = screen_extent(win);
            if (!r || r->x != native->x || r->y != native->y ||
                r->width != native->width || r->height != native->height ||
                !atspi_showing(win)) goto fail;
            match = g_object_ref(win);
        }
    }
    if (!error) { g_object_unref(desktop); return match; }
fail:
    g_clear_error(&error);
    g_clear_object(&match);
    g_object_unref(desktop);
    return NULL;
}

static AtspiAccessible *atspi_deepest_hit(AtspiAccessible *window, int x, int y) {
    AtspiAccessible *hit = g_object_ref(window);
    /* AT-SPI GetAccessibleAtPoint is a *child* query, not a global hit.
     * Stay within this application's tree and bound misbehaving providers. */
    for (int depth = 0; depth < MD_ATSPI_MAX_DEPTH; ++depth) {
        AtspiComponent *c = atspi_accessible_get_component_iface(hit);
        if (!c) break;
        GError *error = NULL;
        AtspiAccessible *next = atspi_component_get_accessible_at_point(
            c, x, y, ATSPI_COORD_TYPE_SCREEN, &error);
        g_object_unref(c);
        if (error) { g_error_free(error); g_clear_object(&next); break; }
        if (!next) return hit;
        if (ATSPI_OBJECT(next)->app != ATSPI_OBJECT(window)->app || next == hit) {
            g_object_unref(next);
            break;
        }
        g_object_unref(hit);
        hit = next;
    }
    g_object_unref(hit);
    return NULL;
}

/* SENSITIVE expressly covers user interaction. GTK4 does not set ENABLED;
 * enabled-only is not enough when the provider has not marked it sensitive. */
static const char *atspi_click_state(AtspiAccessible *obj, bool target, bool window) {
    atspi_accessible_clear_cache_single(obj);
    AtspiStateSet *states = atspi_accessible_get_state_set(obj);
    if (!states) return "AT-SPI state unavailable";
    const char *reason = NULL;
    if (atspi_state_set_contains(states, ATSPI_STATE_DEFUNCT) ||
        atspi_state_set_contains(states, ATSPI_STATE_STALE))
        reason = "stale AT-SPI element or ancestor";
    else if (window && atspi_state_set_contains(states, ATSPI_STATE_ICONIFIED))
        reason = "AT-SPI toplevel is minimised";
    else if (!atspi_state_set_contains(states, ATSPI_STATE_SHOWING) ||
             !atspi_state_set_contains(states, ATSPI_STATE_VISIBLE))
        reason = "AT-SPI element or ancestor is not showing and visible";
    else if (target && !atspi_state_set_contains(states, ATSPI_STATE_SENSITIVE))
        reason = "AT-SPI target is not sensitive";
    g_object_unref(states);
    return reason;
}

static int atspi_primary_action(AtspiAction *action, GError **error) {
    int index = -1, count = atspi_action_get_n_actions(action, error);
    for (int i = 0; i < count && count <= MD_ATSPI_MAX_CHILDREN && !*error; ++i) {
        g_autofree char *name = atspi_action_get_action_name(action, i, error);
        if (name && (!strcmp(name, "click") || !strcmp(name, "activate"))) {
            if (index >= 0) return -1;
            index = i;
        }
    }
    return *error ? -1 : index;
}

static gboolean atspi_x11_screen_click(gpointer data) {
    AtspiClickOp *op = data;
    MdA11yX11Window native = {0};
    op->refusal = md_a11y_x11_window_at(op->x, op->y, &native);
    if (op->refusal) return G_SOURCE_REMOVE;

    g_autoptr(AtspiAccessible) win = atspi_window(&native);
    op->refusal = "topmost X11 window does not uniquely match an AT-SPI toplevel";
    if (!win) return G_SOURCE_REMOVE;

    g_autoptr(AtspiAccessible) hit = atspi_deepest_hit(win, op->x, op->y);
    g_autofree char *id = hit ? atspi_element_id(hit) : NULL;
    op->refusal = "toolkit hit does not match the requested element";
    if (!id || strcmp(id, op->id)) return G_SOURCE_REMOVE;
    op->refusal = atspi_click_state(hit, true, false);
    if (op->refusal) return G_SOURCE_REMOVE;

    g_autofree AtspiRect *r = screen_extent(hit);
    op->refusal = "AT-SPI target bounds invalid or centre changed";
    if (!r || r->width <= 0 || r->height <= 0 ||
        (int64_t)r->x + r->width / 2 != op->x ||
        (int64_t)r->y + r->height / 2 != op->y) return G_SOURCE_REMOVE;

    AtspiAction *action = atspi_accessible_get_action_iface(hit);
    op->refusal = "AT-SPI target has no unambiguous click or activate action";
    if (!action) return G_SOURCE_REMOVE;
    GError *error = NULL;
    int index = atspi_primary_action(action, &error);
    if (index >= 0) {
        MdA11yX11Window current = {0};
        op->refusal = md_a11y_x11_window_at(op->x, op->y, &current);
        if (!op->refusal &&
            (native.xid != current.xid || native.pid != current.pid ||
             native.x != current.x || native.y != current.y ||
             native.width != current.width || native.height != current.height ||
             strcmp(native.title, current.title)))
            op->refusal = "X11 window changed during target verification";
        if (!op->refusal) op->refusal = atspi_click_state(hit, true, false);
        if (!op->refusal && op->activate) {
            if (!atspi_action_do_action(action, index, &error) || error)
                op->refusal = "AT-SPI DoAction failed; no pointer fallback";
        }
    }
    g_clear_error(&error);
    g_object_unref(action);
    return G_SOURCE_REMOVE;
}

/* Only the explicit session type selects the weaker contract. In particular,
 * failure of native X11 verification must not take this path. */
bool md_atspi_wayland_session(void) {
    return g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0;
}

/* DoAction acknowledges dispatch, not completion. Watch semantic changes
 * from the target application (not focus/hover/press animation) before
 * invoking it; a no-op must still return a bounded observational snapshot. */
#define MD_ATSPI_OBSERVE_US (750 * G_TIME_SPAN_MILLISECOND)

static gboolean stop_action_observation(gpointer data) {
    AtspiState *st = data;
    st->observing = NULL;
    return G_SOURCE_REMOVE;
}

static int atspi_subscribe_changes(MdA11yCtx *ctx, MdA11yChangeCb cb, void *userdata);

typedef struct {
    const char *id;
    bool activate;
    const char *refusal;
    AtspiAccessible *target, *window;
    ActionObservation *observation;
    AtspiState *state;
    unsigned budget;
} LocalClick;

static bool same_accessible(AtspiAccessible *a, AtspiAccessible *b) {
    return a && b && ATSPI_OBJECT(a)->app == ATSPI_OBJECT(b)->app &&
           g_strcmp0(ATSPI_OBJECT(a)->path, ATSPI_OBJECT(b)->path) == 0;
}

/* Search only the application named by the ID, but require one unique match
 * across its toplevels. Bounded search/error is uncertainty, not a miss that
 * may be ignored after encountering a candidate. */
static bool find_local_target(LocalClick *op, AtspiAccessible *node,
                         AtspiAccessible *app, AtspiAccessible *window, int depth) {
    if (!op->budget || depth > MD_ATSPI_MAX_DEPTH) return false;
    --op->budget;
    if (ATSPI_OBJECT(node)->app != ATSPI_OBJECT(app)->app) return true;
    g_autofree char *id = atspi_element_id(node);
    if (id && !strcmp(id, op->id)) {
        if (op->target) return false;
        op->target = g_object_ref(node);
        if (window) op->window = g_object_ref(window);
    }
    g_autoptr(GError) error = NULL;
    atspi_accessible_clear_cache_single(node);
    int count = atspi_accessible_get_child_count(node, &error);
    if (error || count < 0 || count > MD_ATSPI_MAX_CHILDREN) return false;
    for (int i = 0; i < count; ++i) {
        g_autoptr(AtspiAccessible) child = atspi_accessible_get_child_at_index(node, i, &error);
        if (error || !child ||
            !find_local_target(op, child, app, depth == 0 ? child : window, depth + 1))
            return false;
    }
    return true;
}

static AtspiRect *window_extent(AtspiAccessible *obj, bool *has_component) {
    AtspiComponent *component = atspi_accessible_get_component_iface(obj);
    if (has_component) *has_component = component != NULL;
    if (!component) return NULL;
    g_autoptr(GError) error = NULL;
    AtspiRect *r = atspi_component_get_extents(component, ATSPI_COORD_TYPE_WINDOW, &error);
    g_object_unref(component);
    if (error) { g_free(r); return NULL; }
    return r;
}

static const char *check_local_geometry(LocalClick *op, AtspiAccessible *app,
                                         int *local_x, int *local_y) {
    g_autoptr(GError) error = NULL;
    AtspiRole role = atspi_accessible_get_role(op->window, &error);
    if (error || (role != ATSPI_ROLE_FRAME && role != ATSPI_ROLE_WINDOW &&
                  role != ATSPI_ROLE_DIALOG))
        return "no unambiguous AT-SPI toplevel";
    const char *reason = atspi_click_state(op->window, false, true);
    if (reason) return reason;
    reason = atspi_click_state(op->target, true, same_accessible(op->target, op->window));
    if (reason) return reason;

    g_autofree AtspiRect *r = window_extent(op->target, NULL);
    if (!r) return "AT-SPI target window-relative bounds unavailable";
    if (r->width <= 0 || r->height <= 0) return "AT-SPI target has empty bounds";
    int64_t x = (int64_t)r->x + r->width / 2, y = (int64_t)r->y + r->height / 2;
    if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX)
        return "AT-SPI target centre out of range";
    if (local_x) *local_x = (int)x;
    if (local_y) *local_y = (int)y;
    g_autoptr(AtspiAccessible) current = g_object_ref(op->target);
    bool saw_window = same_accessible(op->target, op->window);
    /* Walk the live parent chain to check the found toplevel and reject
     * locally off-screen/clipped points. Structural nodes may have no bounds;
     * the toplevel must. No compositor coordinates or z-order are inferred. */
    for (int depth = 0; depth <= MD_ATSPI_MAX_DEPTH; ++depth) {
        atspi_accessible_clear_cache_single(current);
        AtspiAccessible *parent = atspi_accessible_get_parent(current, &error);
        g_clear_object(&current);
        current = parent;
        if (error || !current) break;
        if (same_accessible(current, app))
            return saw_window ? NULL : "AT-SPI target ancestry changed";
        if (saw_window || ATSPI_OBJECT(current)->app != ATSPI_OBJECT(app)->app) break;
        saw_window = same_accessible(current, op->window);
        reason = atspi_click_state(current, false, saw_window);
        if (reason) return reason;
        bool has_component;
        g_autofree AtspiRect *bounds = window_extent(current, &has_component);
        if ((saw_window || has_component) && !bounds)
            return "AT-SPI toplevel or ancestor window-relative bounds unavailable";
        if (bounds && (bounds->width <= 0 || bounds->height <= 0 ||
                       x < bounds->x || y < bounds->y ||
                       x >= (int64_t)bounds->x + bounds->width ||
                       y >= (int64_t)bounds->y + bounds->height))
            return "AT-SPI target centre outside the toplevel or an ancestor";
    }
    return "AT-SPI target ancestry changed or is ambiguous";
}

static AtspiAccessible *find_click_application(const char *id, const char **refusal) {
    g_autoptr(AtspiAccessible) desktop = registry_desktop(), app = NULL;
    g_autoptr(GError) error = NULL;
    *refusal = "AT-SPI application registry unavailable or ambiguous";
    if (!desktop) return NULL;
    int count = atspi_accessible_get_child_count(desktop, &error);
    if (error || count < 0 || count > MD_ATSPI_MAX_CHILDREN) return NULL;
    for (int i = 0; i < count; ++i) {
        g_autoptr(AtspiAccessible) candidate = atspi_accessible_get_child_at_index(desktop, i, &error);
        if (error || !candidate) return NULL;
        const AtspiApplication *owner = ATSPI_OBJECT(candidate)->app;
        if (!owner || !owner->bus_name || owner->bus_name[0] != ':') continue;
        g_autofree char *prefix = g_strdup_printf("atspi:%s:", owner->bus_name);
        if (!g_str_has_prefix(id, prefix)) continue;
        if (app) return NULL;
        app = g_object_ref(candidate);
    }
    *refusal = "stale AT-SPI ID: application no longer in the tree";
    return g_steal_pointer(&app);
}

static gboolean wayland_click_on_context(gpointer data) {
    LocalClick *op = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(AtspiAccessible) app = find_click_application(op->id, &op->refusal);
    if (!app) return G_SOURCE_REMOVE;
    op->refusal = "stale AT-SPI ID: application or element no longer in the tree";
    if (!app) return G_SOURCE_REMOVE;
    if (!find_local_target(op, app, app, NULL, 0)) {
        op->refusal = "AT-SPI target identity ambiguous or application tree incomplete";
        goto done;
    }
    if (!op->target) goto done;
    op->refusal = "no unambiguous AT-SPI toplevel";
    if (!op->window) goto done;
    op->refusal = check_local_geometry(op, app, NULL, NULL);
    if (op->refusal) goto done;
    AtspiAction *action = atspi_accessible_get_action_iface(op->target);
    op->refusal = "AT-SPI target has no unambiguous click or activate action";
    if (action) {
        int index = atspi_primary_action(action, &error);
        if (index >= 0) {
            op->refusal = NULL;
            if (op->activate) {
                if (op->observation && !op->state->observing) {
                    op->observation->app_bus = g_strdup(ATSPI_OBJECT(app)->app->bus_name);
                    op->state->observing = op->observation;
                }
                if (!atspi_action_do_action(action, index, &error) || error)
                    op->refusal = "AT-SPI DoAction failed; no pointer fallback";
            }
        }
        g_object_unref(action);
    }
done:
    g_clear_object(&op->target);
    g_clear_object(&op->window);
    return G_SOURCE_REMOVE;
}

/* GTK4 returns a deepest widget from the toplevel hit. A plain, inert
 * label directly inside the named button is part of that button, not an
 * alternate control. Do not promote arbitrary actionable descendants. */
static bool gtk4_local_hit(AtspiAccessible *window, AtspiAccessible *target, int x, int y) {
    AtspiComponent *component = atspi_accessible_get_component_iface(window);
    if (!component) return false;
    g_autoptr(GError) error = NULL;
    g_autoptr(AtspiAccessible) hit = atspi_component_get_accessible_at_point(
        component, x, y, ATSPI_COORD_TYPE_WINDOW, &error);
    g_object_unref(component);
    if (error || !hit) return false;
    if (same_accessible(hit, target)) return true;
    if (ATSPI_OBJECT(hit)->app != ATSPI_OBJECT(target)->app ||
        atspi_accessible_get_role(hit, &error) != ATSPI_ROLE_LABEL || error ||
        atspi_accessible_get_role(target, &error) != ATSPI_ROLE_PUSH_BUTTON || error)
        return false;
    /* GtkLabel advertises its class actions even on plain text. GTK4 makes
     * selectable/link labels focusable; do not treat those as decoration. */
    atspi_accessible_clear_cache_single(hit);
    AtspiStateSet *states = atspi_accessible_get_state_set(hit);
    if (!states) return false;
    bool plain = !atspi_state_set_contains(states, ATSPI_STATE_FOCUSABLE) &&
                 !atspi_state_set_contains(states, ATSPI_STATE_DEFUNCT) &&
                 !atspi_state_set_contains(states, ATSPI_STATE_STALE);
    g_object_unref(states);
    if (!plain) return false;
    g_autoptr(AtspiAccessible) parent = atspi_accessible_get_parent(hit, &error);
    return !error && same_accessible(parent, target);
}

/* Refuse accessible-side title ambiguity as well as native-side ambiguity.
 * Geometry only validates the unique match; it never breaks a title tie. */
static bool gtk4_unique_toplevel(AtspiAccessible *app, AtspiAccessible *window, const char *title) {
    if (!title || !*title) return false;
    g_autoptr(GError) error = NULL;
    atspi_accessible_clear_cache_single(app);
    int count = atspi_accessible_get_child_count(app, &error);
    if (error || count < 0 || count > MD_ATSPI_MAX_CHILDREN) return false;
    bool found = false;
    for (int i = 0; i < count; ++i) {
        g_autoptr(AtspiAccessible) child = atspi_accessible_get_child_at_index(app, i, &error);
        if (error || !child) return false;
        atspi_accessible_clear_cache_single(child);
        g_autofree char *name = atspi_accessible_get_name(child, &error);
        if (error) return false;
        if (!name || strcmp(name, title)) continue;
        if (found || !same_accessible(child, window)) return false;
        found = true;
    }
    return found;
}

static const char *gtk4_x11_verify_click(LocalClick *op, AtspiAccessible *app) {
    if (!find_local_target(op, app, app, NULL, 0))
        return "GTK4 AT-SPI target identity ambiguous or tree incomplete";
    if (!op->target || !op->window) return "GTK4 AT-SPI target or toplevel not found";
    int x, y;
    const char *reason = check_local_geometry(op, app, &x, &y);
    if (reason) return reason;
    g_autoptr(GError) error = NULL;
    guint pid = atspi_accessible_get_process_id(app, &error);
    if (error || !pid) return "GTK4 AT-SPI process identity unavailable";
    g_autofree char *title = atspi_accessible_get_name(op->window, &error);
    g_autofree AtspiRect *frame = window_extent(op->window, NULL);
    if (error || !title || !frame || frame->x || frame->y)
        return "GTK4 AT-SPI window identity or origin unavailable";
    if (!gtk4_unique_toplevel(app, op->window, title))
        return "GTK4 AT-SPI toplevel title missing or ambiguous";
    MdA11yX11Window native = {0}, current = {0};
    reason = md_a11y_x11_gtk_window_at(pid, title, frame->width, frame->height, x, y, &native);
    if (reason) return reason;
    if (!gtk4_local_hit(op->window, op->target, x, y))
        return "GTK4 toolkit hit does not match the requested button";
    AtspiAction *action = atspi_accessible_get_action_iface(op->target);
    if (!action) return "AT-SPI target has no unambiguous click or activate action";
    int index = atspi_primary_action(action, &error);
    reason = "AT-SPI target has no unambiguous click or activate action";
    if (index >= 0) {
        reason = md_a11y_x11_gtk_window_at(pid, title, frame->width, frame->height, x, y, &current);
        if (!reason && (native.xid != current.xid || native.x != current.x || native.y != current.y))
            reason = "GTK4 X11 window changed during target verification";
        if (!reason) {
            int cx, cy;
            reason = check_local_geometry(op, app, &cx, &cy);
            if (!reason && (cx != x || cy != y || !gtk4_local_hit(op->window, op->target, cx, cy)))
                reason = "GTK4 target or toolkit hit changed during verification";
        }
        if (!reason && op->activate && (!atspi_action_do_action(action, index, &error) || error))
            reason = "AT-SPI DoAction failed; no pointer fallback";
    }
    g_object_unref(action);
    return reason;
}

static gboolean atspi_click_on_context(gpointer data) {
    AtspiClickOp *op = data;
    /* GTK4 4.x does not supply useful screen coordinates even on X11.
     * Select its window-relative verifier by provider, not as a fallback for
     * a failed native hit. A failure never uses the unverified Wayland path. */
    if (g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "x11") == 0) {
        const char *unused;
        g_autoptr(AtspiAccessible) app = find_click_application(op->id, &unused);
        if (app) {
            g_autoptr(GError) error = NULL;
            g_autofree char *toolkit = atspi_accessible_get_toolkit_name(app, &error);
            if (!error && toolkit && !strcmp(toolkit, "GTK")) {
                g_autofree char *version = atspi_accessible_get_toolkit_version(app, &error);
                if (!error && version && g_str_has_prefix(version, "4.")) {
                    LocalClick local = { .id = op->id, .activate = op->activate, .budget = 4096 };
                    op->refusal = gtk4_x11_verify_click(&local, app);
                    g_clear_object(&local.target);
                    g_clear_object(&local.window);
                    return G_SOURCE_REMOVE;
                }
            }
        }
    }
    return atspi_x11_screen_click(data);
}

int md_atspi_resolve_click(MdA11yCtx *ctx, const char *id, int x, int y, bool activate) {
    AtspiState *st = md_atspi_is_backend(ctx) ? ctx->backend_data : NULL;
    if (!st || !atomic_load(&st->connected) || !id || !*id) {
        MD_LOG_E("target click refused: AT-SPI unavailable or missing target");
        return -1;
    }
    AtspiClickOp op = { .id = id, .x = x, .y = y, .activate = activate };
    atspi_invoke_sync(atspi_click_on_context, &op);
    if (op.refusal) {
        MD_LOG_E("target click refused: %s", op.refusal);
        return -1;
    }
    MD_LOG_I("target click %s: X11 stack + AT-SPI hit; path=atspi-action",
             activate ? "activated" : "verified (read-only)");
    return 0;
}

int md_atspi_wayland_click(MdA11yCtx *ctx, const char *id, bool activate) {
    AtspiState *st = md_atspi_is_backend(ctx) ? ctx->backend_data : NULL;
    if (!md_atspi_wayland_session() || !st || !atomic_load(&st->connected) || !id || !*id) {
        MD_LOG_E("Wayland target click refused: session, AT-SPI or target unavailable");
        return -1;
    }
    ActionObservation obs = {0};
    g_mutex_init(&obs.mu);
    g_cond_init(&obs.changed);
    /* Reuse MCP's listener if present. A second listener with overlapping
     * registry registrations can deregister the first one's events. */
    bool observing = activate && atspi_subscribe_changes(ctx, NULL, NULL) == 0;
    LocalClick op = { .id = id, .activate = activate, .budget = 4096,
                      .observation = observing ? &obs : NULL, .state = st };
    atspi_invoke_sync(wayland_click_on_context, &op);
    if (!op.refusal && obs.app_bus) {
        gint64 end = g_get_monotonic_time() + MD_ATSPI_OBSERVE_US;
        g_mutex_lock(&obs.mu);
        while (!obs.seen && g_cond_wait_until(&obs.changed, &obs.mu, end)) {}
        g_mutex_unlock(&obs.mu);
    }
    if (obs.app_bus) atspi_invoke_sync(stop_action_observation, st);
    g_free(obs.app_bus);
    g_cond_clear(&obs.changed);
    g_mutex_clear(&obs.mu);
    if (op.refusal) {
        MD_LOG_E("Wayland target click refused: %s", op.refusal);
        return -1;
    }
    MD_LOG_I("Wayland target click %s; path=atspi-action-occlusion-unverified",
             activate ? "activated" : "eligible (read-only)");
    return 0;
}

static int atspi_subscribe_changes(MdA11yCtx *ctx, MdA11yChangeCb cb,
                                   void *userdata) {
    AtspiState *st = ctx ? ctx->backend_data : NULL;
    /* Event registration requires an initialized bus, not just a resolved
     * action provider. Without one the caller can only sample a snapshot. */
    if (!st || !st->bus || !atomic_load(&st->connected)) return -1;
    (void)cb;
    (void)userdata; /* callback + userdata are stored on ctx by a11y.c */

    g_mutex_lock(&st->lock);
    if (st->subscribed) {
        /* Listener already registered; a11y.c swapped the callback. */
        g_mutex_unlock(&st->lock);
        return 0;
    }
    g_mutex_unlock(&st->lock);

    AtspiEventListener *listener = atspi_event_listener_new(
        atspi_change_event_cb, ctx, NULL);
    if (!listener) {
        MD_LOG_E("failed to create event listener");
        return -1;
    }

    g_mutex_lock(&st->lock);
    st->listener = listener;
    g_mutex_unlock(&st->lock);

    if (atspi_update_listener(st, listener, TRUE) != 0) {
        g_mutex_lock(&st->lock);
        st->listener = NULL;
        g_mutex_unlock(&st->lock);
        g_object_unref(listener);
        return -1;
    }

    g_mutex_lock(&st->lock);
    st->subscribed = TRUE;
    g_mutex_unlock(&st->lock);

    return 0;
}

static void atspi_unsubscribe_changes(MdA11yCtx *ctx) {
    AtspiState *st = ctx ? ctx->backend_data : NULL;
    if (!st) return;
    atspi_teardown_subscription(st);
}

static void atspi_destroy_backend(MdA11yCtx *ctx) {
    AtspiState *st = ctx->backend_data;
    if (!st) return;

    atspi_teardown_subscription(st);
    /* Drain removal on the shared dispatcher before freeing filter userdata.
     * atspi_exit is process-wide and must not run on instance teardown. */
    atspi_invoke_sync(atspi_detach_on_context, st);
    atspi_stop_event_thread(st);
    g_main_loop_unref(st->event_loop);
    g_mutex_clear(&st->lock);
    free(st);
    ctx->backend_data = NULL;
}

/* ── Singleton vtable ────────────────────────────────────────── */

static bool atspi_is_connected(const MdA11yCtx *ctx) {
    const AtspiState *st = ctx->backend_data;
    return st && atomic_load(&st->connected);
}

static const MdA11yBackend atspi_backend = {
    .is_connected      = atspi_is_connected,
    .init              = atspi_init_backend,
    .get_tree          = atspi_get_tree,
    .subscribe_changes   = atspi_subscribe_changes,
    .unsubscribe_changes = atspi_unsubscribe_changes,
    .destroy             = atspi_destroy_backend,
};

bool md_atspi_is_backend(const MdA11yCtx *ctx) {
    return ctx && ctx->vtable == &atspi_backend;
}

const MdA11yBackend *md_a11y_backend_create(void) {
    return &atspi_backend;
}
