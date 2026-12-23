/* AT-SPI adapter with an ordered X11 hit and a two-level toolkit hit.
 * No bus, display, provider, or input device is created. */
#include <atspi/atspi.h>
#include "md_test.h"
#include "a11y_x11.h"
#include <string.h>

static AtspiAccessible *desktop, *app, *window, *container, *target, *front, *extra_window;
static const char *native_refusal;
static uint32_t pid = 42;
static bool point_error, showing = true, available = true, moved, zero_size;
static bool native_changed;
static bool wayland, gtk4, inert_label, focusable_label, enabled = true, sensitive = true, visible = true, minimised;
static bool defunct, duplicate, bad_parent, missing_window_bounds, bad_role, action_failed;
static bool offscreen, duplicate_action, bad_ancestor_bounds, duplicate_window;
static unsigned stack_checks, activations;
static const char *action_name = "click";

static const char *fake_native(int x, int y, MdA11yX11Window *native) {
    MD_CHECK(x == 140 && y == 220);
    *native = (MdA11yX11Window){ .xid = 10, .pid = 42, .x = 5, .y = 10,
        .width = 800, .height = 600, .title = "Owned" };
    if (++stack_checks == 2 && native_changed) ++native->xid;
    return native_refusal;
}
static const char *fake_gtk_native(uint32_t owner, const char *title, int w, int h,
                                    int x, int y, MdA11yX11Window *native) {
    MD_CHECK(owner == 42 && strcmp(title, "Owned") == 0 && w == 800 && h == 600);
    return fake_native(x, y, native);
}
static AtspiAccessible *fake_desktop(int index) {
    MD_CHECK(index == 0);
    return g_object_ref(desktop);
}
static int fake_count(AtspiAccessible *a, GError **error) {
    (void)error;
    if (!wayland) { MD_CHECK(a == desktop || a == app); return 1; }
    if (a == app && duplicate_window) return 2;
    if (a == container) return duplicate ? 2 : 1;
    return a == target || a == extra_window ? 0 : 1;
}
static AtspiAccessible *fake_child(AtspiAccessible *a, int i, GError **error) {
    (void)error;
    MD_CHECK(i == 0 || (i == 1 && ((duplicate && a == container) ||
                                  (duplicate_window && a == app))));
    AtspiAccessible *child = a == desktop ? app : a == app ? (i == 0 ? window : extra_window) :
                             a == window ? container : target;
    return g_object_ref(child);
}
static AtspiAccessible *fake_parent(AtspiAccessible *a, GError **error) {
    (void)error;
    if (gtk4 && a == front && inert_label) return g_object_ref(target);
    return g_object_ref(a == target ? (bad_parent ? desktop : container) :
                        a == container ? window : app);
}
static guint fake_pid(AtspiAccessible *a, GError **error) {
    (void)error;
    MD_CHECK(a == app);
    return pid;
}
static void fake_clear(AtspiAccessible *a) { (void)a; }
static AtspiRole fake_role(AtspiAccessible *a, GError **error) {
    (void)error;
    if (gtk4 && a == target) return ATSPI_ROLE_PUSH_BUTTON;
    if (gtk4 && a == front && a != target) return inert_label ? ATSPI_ROLE_LABEL : ATSPI_ROLE_PUSH_BUTTON;
    MD_CHECK(a == window);
    return bad_role ? ATSPI_ROLE_FILLER : ATSPI_ROLE_FRAME;
}
static gchar *fake_name(AtspiAccessible *a, GError **error) {
    (void)error;
    MD_CHECK(a == window || (duplicate_window && a == extra_window));
    return g_strdup("Owned");
}
static AtspiStateSet *fake_states(AtspiAccessible *a) {
    AtspiStateSet *s = atspi_state_set_new(NULL);
    if (a != target || showing) {
        if (visible || a != target) atspi_state_set_add(s, ATSPI_STATE_VISIBLE);
        atspi_state_set_add(s, ATSPI_STATE_SHOWING);
    }
    if (a == target && enabled) atspi_state_set_add(s, ATSPI_STATE_ENABLED);
    if (a == target && sensitive) atspi_state_set_add(s, ATSPI_STATE_SENSITIVE);
    if (a == target && defunct) atspi_state_set_add(s, ATSPI_STATE_DEFUNCT);
    if (gtk4 && a == front && focusable_label) atspi_state_set_add(s, ATSPI_STATE_FOCUSABLE);
    if (a == window && minimised) atspi_state_set_add(s, ATSPI_STATE_ICONIFIED);
    return s;
}
static AtspiComponent *fake_component(AtspiAccessible *a) {
    return a == window && missing_window_bounds ? NULL : (AtspiComponent *)g_object_ref(a);
}
static AtspiRect *fake_extent(AtspiComponent *c, AtspiCoordType coords, GError **error) {
    (void)error;
    MD_CHECK(coords == (wayland ? ATSPI_COORD_TYPE_WINDOW : ATSPI_COORD_TYPE_SCREEN));
    if (bad_ancestor_bounds && (AtspiAccessible *)c == container) return NULL;
    AtspiRect *r = g_new(AtspiRect, 1);
    *r = (AtspiAccessible *)c != target ? (AtspiRect){gtk4 ? 0 : 5, gtk4 ? 0 : 10, 800, 600} :
         (AtspiRect){offscreen ? -100 : moved ? 121 : 120, 200, zero_size ? 0 : 40, 40};
    return r;
}
static AtspiAccessible *fake_point(AtspiComponent *c, int x, int y,
                                    AtspiCoordType coords, GError **error) {
    MD_CHECK(x == 140 && y == 220 &&
             coords == (gtk4 ? ATSPI_COORD_TYPE_WINDOW : ATSPI_COORD_TYPE_SCREEN));
    AtspiAccessible *a = (AtspiAccessible *)c;
    if (gtk4) { MD_CHECK(a == window); return front ? g_object_ref(front) : NULL; }
    if (point_error) g_set_error_literal(error, g_quark_from_static_string("fixture"), 1, "error");
    return a == window ? g_object_ref(container) :
           (a == container && front ? g_object_ref(front) : NULL);
}
static AtspiAction *fake_action(AtspiAccessible *a) {
    if (gtk4 && a == front && inert_label) return NULL;
    MD_CHECK(a == target);
    return available ? (AtspiAction *)g_object_ref(a) : NULL;
}
static gint fake_action_count(AtspiAction *a, GError **e) {
    MD_CHECK((AtspiAccessible *)a == target && e);
    return duplicate_action ? 2 : 1;
}
static gchar *fake_action_name(AtspiAction *a, gint i, GError **e) {
    MD_CHECK((AtspiAccessible *)a == target && (i == 0 || duplicate_action) && e);
    return g_strdup(action_name);
}
static gboolean fake_do_action(AtspiAction *a, gint i, GError **e) {
    MD_CHECK((AtspiAccessible *)a == target && i == 0 && e);
    if (action_failed) return false;
    ++activations;
    return true;
}
static bool deferred_drained;
static gboolean fake_deferred(gpointer data) { (void)data; deferred_drained = true; return G_SOURCE_REMOVE; }
static int fake_exit(void) {
    MD_CHECK(g_main_context_is_owner(g_main_context_default()));
    MD_CHECK(g_main_depth() > 0);
    MD_CHECK(deferred_drained);
    return 0;
}
#define md_a11y_x11_window_at fake_native
#define md_a11y_x11_gtk_window_at fake_gtk_native
#define atspi_exit fake_exit
#define atspi_get_desktop fake_desktop
#define atspi_accessible_get_child_count fake_count
#define atspi_accessible_get_child_at_index fake_child
#define atspi_accessible_get_process_id fake_pid
#define atspi_accessible_get_parent fake_parent
#define atspi_accessible_clear_cache_single fake_clear
#define atspi_accessible_clear_cache fake_clear
#define atspi_accessible_get_role fake_role
#define atspi_accessible_get_name fake_name
#define atspi_accessible_get_state_set fake_states
#define atspi_accessible_get_component_iface fake_component
#define atspi_component_get_extents fake_extent
#define atspi_component_get_accessible_at_point fake_point
#define atspi_accessible_get_action_iface fake_action
#define atspi_action_get_n_actions fake_action_count
#define atspi_action_get_action_name fake_action_name
#define atspi_action_do_action fake_do_action
#include "../src/core/a11y_atspi.c"

static AtspiAccessible *owned(AtspiApplication *owner, const char *path) {
    AtspiAccessible *acc = g_object_new(ATSPI_TYPE_ACCESSIBLE, NULL);
    ATSPI_OBJECT(acc)->app = g_object_ref(owner);
    ATSPI_OBJECT(acc)->path = g_strdup(path);
    return acc;
}
int main(void) {
    g_setenv("XDG_SESSION_TYPE", "wayland", TRUE);
    AtspiApplication *owner = g_object_new(ATSPI_TYPE_APPLICATION, NULL);
    owner->bus_name = g_strdup(":1.42");
    owner->hash = g_hash_table_new(g_str_hash, g_str_equal);
    desktop = owned(owner, "/desktop");
    app = owned(owner, "/app");
    window = owned(owner, "/window");
    extra_window = owned(owner, "/extra-window");
    container = owned(owner, "/container");
    target = owned(owner, "/target");
    AtspiAccessible *occluder = owned(owner, "/occluder");
    AtspiState state = {0};
    atomic_init(&state.connected, true);
    g_mutex_init(&state.lock);
    state.event_loop = g_main_loop_new(NULL, FALSE);
    state.event_thread = g_thread_new("fixture-atspi", atspi_event_loop_thread, &state);
    MdA11yCtx ctx = { .vtable = &atspi_backend, .backend_data = &state };
    char *id = atspi_element_id(target);
    front = target;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, false) == 0);
    MD_CHECK(activations == 0);
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) == 0);
    MD_CHECK(activations == 1);

    const char *const refusals[] = {
        "non-X11 session", "X11 covered", "off monitor",
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(refusals); ++i) {
        native_refusal = refusals[i];
        MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    }
    native_refusal = NULL;
    front = occluder;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    front = target; pid = 43;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    pid = 42;
    MD_CHECK(md_atspi_resolve_click(&ctx, "atspi::1.42:/stale", 140, 220, true) < 0);
    showing = false;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    showing = true; point_error = true;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    point_error = false; zero_size = true;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    zero_size = false; moved = true;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    moved = false; available = false;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    available = true; action_name = "delete";
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    action_name = "click"; native_changed = true; stack_checks = 0;
    MD_CHECK(md_atspi_resolve_click(&ctx, id, 140, 220, true) < 0);
    MD_CHECK(activations == 1);

    wayland = true;
    enabled = false; /* GTK4 reports SENSITIVE but not ENABLED. */
    unsigned before = stack_checks;
    /* No ACTIVE state is provided. Nothing on this path queries X11. */
    MD_CHECK(md_atspi_wayland_click(&ctx, id, false) == 0);
    MD_CHECK(activations == 1);
    MD_CHECK(md_atspi_wayland_click(&ctx, id, true) == 0);
    MD_CHECK(activations == 2);
    MD_CHECK(md_atspi_wayland_click(&ctx, "atspi::1.666:/target", true) < 0);
    MD_CHECK(md_atspi_wayland_click(&ctx, "atspi::1.42:/stale", true) < 0);
    MD_CHECK(md_atspi_wayland_click(&ctx, "atspi::1.42:/app", true) < 0);
#define WAYLAND_REFUSE(flag, value) do { \
        flag = value; \
        MD_CHECK(md_atspi_wayland_click(&ctx, id, true) < 0); \
        flag = !(value); \
    } while (0)
    WAYLAND_REFUSE(defunct, true);
    WAYLAND_REFUSE(showing, false);
    WAYLAND_REFUSE(visible, false);
    WAYLAND_REFUSE(sensitive, false);
    enabled = true;
    WAYLAND_REFUSE(sensitive, false); /* ENABLED by itself is not positive evidence. */
    WAYLAND_REFUSE(minimised, true);
    WAYLAND_REFUSE(zero_size, true);
    WAYLAND_REFUSE(offscreen, true);
    WAYLAND_REFUSE(missing_window_bounds, true);
    WAYLAND_REFUSE(bad_ancestor_bounds, true);
    WAYLAND_REFUSE(duplicate, true);
    WAYLAND_REFUSE(bad_parent, true);
    WAYLAND_REFUSE(bad_role, true);
    WAYLAND_REFUSE(available, false);
    WAYLAND_REFUSE(duplicate_action, true);
    WAYLAND_REFUSE(action_failed, true);
#undef WAYLAND_REFUSE
    action_name = "delete";
    MD_CHECK(md_atspi_wayland_click(&ctx, id, true) < 0);
    MD_CHECK(activations == 2 && stack_checks == before);

    /* GTK4 X11 uses a window-relative hit and native stacking twice.
     * The actual leaf may be the button's own inert label. */
    gtk4 = true; action_name = "click"; enabled = false; native_changed = false;
    front = occluder; inert_label = true;
    LocalClick local = { .id = id, .activate = true, .budget = 4096 };
    MD_CHECK(gtk4_x11_verify_click(&local, app) == NULL);
    g_clear_object(&local.target); g_clear_object(&local.window);
    MD_CHECK(activations == 3 && stack_checks == before + 2);
    sensitive = false; local.budget = 4096;
    MD_CHECK(gtk4_x11_verify_click(&local, app) != NULL);
    g_clear_object(&local.target); g_clear_object(&local.window);
    sensitive = true; inert_label = false; local.budget = 4096;
    MD_CHECK(gtk4_x11_verify_click(&local, app) != NULL);
    g_clear_object(&local.target); g_clear_object(&local.window);
    inert_label = true; focusable_label = true; local.budget = 4096;
    MD_CHECK(gtk4_x11_verify_click(&local, app) != NULL);
    g_clear_object(&local.target); g_clear_object(&local.window);
    focusable_label = false; native_refusal = "covered"; local.budget = 4096;
    MD_CHECK(gtk4_x11_verify_click(&local, app) != NULL);
    g_clear_object(&local.target); g_clear_object(&local.window);
    native_refusal = NULL; duplicate_window = true; local.budget = 4096;
    MD_CHECK(gtk4_x11_verify_click(&local, app) != NULL);
    g_clear_object(&local.target); g_clear_object(&local.window);
    MD_CHECK(activations == 3);

    atspi_stop_event_thread(&state);
    g_main_loop_unref(state.event_loop); g_mutex_clear(&state.lock);
    GSource *deferred = g_idle_source_new();
    g_source_set_callback(deferred, fake_deferred, NULL, NULL);
    g_source_attach(deferred, g_main_context_default());
    atspi_runtime_initialized = TRUE;
    atspi_runtime_shutdown();
    g_source_destroy(deferred); g_source_unref(deferred);
    MD_CHECK(!atspi_runtime_initialized);
    free(id);
    g_object_unref(occluder); g_object_unref(target); g_object_unref(container);
    g_object_unref(extra_window); g_object_unref(window); g_object_unref(app); g_object_unref(desktop); g_object_unref(owner);
    return md_test_report();
}
