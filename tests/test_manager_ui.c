#include "window.h"
#include "model.h"
#include "pair-dialog.h"
#include "signer-status.h"
#include "md_test.h"
#include "fips_embed.h"
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

static gboolean expired(gpointer data) { *(gboolean *)data = TRUE; return G_SOURCE_REMOVE; }
/* Only a failure watchdog; completion is always a state transition. */
#define WAIT_UNTIL(condition) do { \
    gboolean deadline = FALSE; \
    guint watchdog = g_timeout_add_seconds(10, expired, &deadline); \
    while (!(condition) && !deadline) g_main_context_iteration(NULL, TRUE); \
    if (!deadline) g_source_remove(watchdog); \
    MD_CHECK(condition); \
} while (0)

typedef struct {
    GDBusConnection *bus;
    guint registration;
    guint reads;
    gboolean locked, paused, enforce, unknown, hold;
    GDBusMethodInvocation *held;
} FakeControl;
static GVariant *status_reply(FakeControl *fake) {
    GVariantBuilder values;
    g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
    if (!fake->unknown) {
        g_variant_builder_add(&values, "{sv}", "key_state", g_variant_new_string(fake->locked ? "locked" : "unlocked"));
        g_variant_builder_add(&values, "{sv}", "key_lock_enforced", g_variant_new_boolean(fake->enforce));
        g_variant_builder_add(&values, "{sv}", "session_lock_available", g_variant_new_boolean(TRUE));
        g_variant_builder_add(&values, "{sv}", "session_locked", g_variant_new_boolean(fake->locked));
        g_variant_builder_add(&values, "{sv}", "paused", g_variant_new_boolean(fake->paused));
        GVariantBuilder caps;
        g_variant_builder_init(&caps, G_VARIANT_TYPE("a{sb}"));
        g_variant_builder_add(&values, "{sv}", "management-capabilities", g_variant_builder_end(&caps));
        g_variant_builder_add(&values, "{sv}", "management-role", g_variant_new_string("manager"));
        g_variant_builder_add(&values, "{sv}", "bunker_state",
                              g_variant_new_string(fake->paused ? "DISABLED" : "LISTENING"));
    }
    return g_variant_new("(a{sv})", &values);
}
static void call(GDBusConnection *bus, const char *sender, const char *path,
    const char *interface, const char *method, GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)args;
    FakeControl *fake = data;
    /* The SDK manager may read public snapshots, but never mutate. */
    if (!strcmp(method, "ListIdentities") || !strcmp(method, "ListClients") ||
        !strcmp(method, "ListActivity")) {
        g_dbus_method_invocation_return_value(inv,
            g_variant_new("(@aa{sv})", g_variant_new_array(G_VARIANT_TYPE("a{sv}"), NULL, 0)));
        return;
    }
    MD_CHECK(!strcmp(method, "GetStatus"));
    ++fake->reads;
    if (fake->hold) { fake->held = g_object_ref(inv); fake->hold = FALSE; }
    else g_dbus_method_invocation_return_value(inv, status_reply(fake));
}
static const GDBusInterfaceVTable vtable = {.method_call = call};
static const char xml[] = "<node><interface name='org.nostr.Grotto.Control1'>"
    "<method name='GetStatus'><arg type='a{sv}' direction='out'/></method>"
    "<method name='ListIdentities'><arg type='aa{sv}' direction='out'/></method>"
    "<method name='ListClients'><arg type='aa{sv}' direction='out'/></method>"
    "<method name='ListActivity'><arg type='t' direction='in'/><arg type='u' direction='in'/>"
    "<arg type='aa{sv}' direction='out'/></method>"
    "<signal name='StatusChanged'><arg type='t'/></signal></interface></node>";
static void name_call(FakeControl *fake, const char *method) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(fake->bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", method,
        !strcmp(method, "RequestName") ? g_variant_new("(su)", "org.nostr.Signer", 4u) :
                                        g_variant_new("(s)", "org.nostr.Signer"),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    MD_CHECK(reply && !error);
}
static void changed(FakeControl *fake) {
    MD_CHECK(g_dbus_connection_emit_signal(fake->bus, NULL, "/org/nostr/signer/grotto",
        "org.nostr.Grotto.Control1", "StatusChanged", g_variant_new("(t)", (guint64)fake->reads), NULL));
}
static GObject *child(GtkWindow *window, const char *name) {
    GObject *object = gtk_widget_get_template_child(GTK_WIDGET(window), MD_TYPE_MANAGER_WINDOW, name);
    MD_CHECK(object != NULL); return object;
}
static gboolean busy(GtkWindow *window) {
    gboolean value = TRUE; g_object_get(window, "busy", &value, NULL); return value;
}
static gboolean keyboard(const char *keys) {
    g_autofree char *tool = g_find_program_in_path("xdotool");
    if (!tool) { g_print("SKIP native keyboard injection: xdotool is unavailable\n"); return FALSE; }
    g_autofree char *command = g_strdup_printf(
        "%s search --onlyvisible --pid %ld windowfocus key --clearmodifiers %s", tool, (long)getpid(), keys);
    int status = -1;
    g_autoptr(GError) error = NULL;
    MD_CHECK(g_spawn_command_line_sync(command, NULL, NULL, &status, &error));
    MD_CHECK(!error && g_spawn_check_wait_status(status, NULL));
    return !error && status == 0;
}
static gboolean frame_seen(GtkWidget *widget, GdkFrameClock *clock, gpointer data) {
    (void)widget; (void)clock; *(gboolean *)data = TRUE; return G_SOURCE_REMOVE;
}
static void page_shown(AdwNavigationPage *page, gpointer data) {
    (void)page; *(gboolean *)data = TRUE;
}
static int surface_width(GtkWindow *window) {
    return gdk_surface_get_width(gtk_native_get_surface(GTK_NATIVE(window)));
}
static void check_frame_width(GtkWindow *window, GtkWidget *form) {
    gboolean seen = FALSE;
    gtk_widget_add_tick_callback(GTK_WIDGET(window), frame_seen, &seen, NULL);
    WAIT_UNTIL(seen);
    MD_CHECK(surface_width(window) == 360);
    MD_CHECK(gtk_widget_get_width(form) > 0 &&
             gtk_widget_get_width(form) <= gtk_widget_get_width(GTK_WIDGET(window)));
}
static void save_render(GtkWindow *window, const char *filename) {
    const char *directory = g_getenv("MD_MANAGER_SCREENSHOT_DIR");
    if (!directory) return;
    gboolean seen = FALSE;
    gtk_widget_add_tick_callback(GTK_WIDGET(window), frame_seen, &seen, NULL);
    WAIT_UNTIL(seen);
    GtkWidget *widget = GTK_WIDGET(window);
    int width = gtk_widget_get_width(widget), height = gtk_widget_get_height(widget);
    g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new(widget);
    GtkSnapshot *snapshot = gtk_snapshot_new();
    gdk_paintable_snapshot(paintable, GDK_SNAPSHOT(snapshot), width, height);
    g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(snapshot);
    MD_CHECK(node != NULL);
    if (!node) return;
    graphene_rect_t bounds = GRAPHENE_RECT_INIT(0, 0, width, height);
    g_autoptr(GdkTexture) texture = gsk_renderer_render_texture(
        gtk_native_get_renderer(GTK_NATIVE(window)), node, &bounds);
    g_autofree char *path = g_build_filename(directory, filename, NULL);
    MD_CHECK(gdk_texture_save_to_png(texture, path));
}
static GtkWidget *button_with_tooltip(GtkWidget *widget, const char *tooltip) {
    if (GTK_IS_BUTTON(widget) && !g_strcmp0(gtk_widget_get_tooltip_text(widget), tooltip)) return widget;
    for (GtkWidget *c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *match = button_with_tooltip(c, tooltip);
        if (match) return match;
    }
    return NULL;
}

/* A private loopback relay on one port: NIP-11 over HTTP and the WebSocket
 * upgrade. Runs on the service's threads; counts what the check asked for. */
static gint relay_info_requests, relay_upgrades, relay_frames, relay_hangups;
static gboolean relay_request(GThreadedSocketService *service, GSocketConnection *connection,
                              GObject *source, gpointer data) {
    (void)service; (void)source; (void)data;
    /* A deadlock safety bound for the fixture, not a completion timer. */
    g_socket_set_timeout(g_socket_connection_get_socket(connection), 20);
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
    g_autoptr(GDataInputStream) lines = g_data_input_stream_new(in);
    g_data_input_stream_set_newline_type(lines, G_DATA_STREAM_NEWLINE_TYPE_CR_LF);
    g_autofree char *request = g_data_input_stream_read_line(lines, NULL, NULL, NULL);
    g_autofree char *key = NULL;
    gboolean accept = FALSE;
    for (unsigned i = 0; i < 32; ++i) {
        g_autofree char *line = g_data_input_stream_read_line(lines, NULL, NULL, NULL);
        if (!line || !*line) break;
        accept |= !g_ascii_strcasecmp(line, "Accept: application/nostr+json");
        if (!g_ascii_strncasecmp(line, "Sec-WebSocket-Key:", 18)) key = g_strstrip(g_strdup(line + 18));
    }
    if (!request || !g_str_has_prefix(request, "GET /probe HTTP/")) return TRUE;
    if (key) {
        g_autofree char *seed = g_strconcat(key, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", NULL);
        guint8 digest[20];
        gsize length = sizeof(digest);
        g_autoptr(GChecksum) sha1 = g_checksum_new(G_CHECKSUM_SHA1);
        g_checksum_update(sha1, (const guchar *)seed, -1);
        g_checksum_get_digest(sha1, digest, &length);
        g_autofree char *accepted = g_base64_encode(digest, length);
        g_autofree char *reply = g_strdup_printf("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accepted);
        g_output_stream_write_all(out, reply, strlen(reply), NULL, NULL, NULL);
        g_atomic_int_inc(&relay_upgrades);
        /* Until the check hangs up; any text frame would be a REQ, EVENT or AUTH. */
        guint8 head[2];
        gsize got;
        while (g_input_stream_read_all(G_INPUT_STREAM(lines), head, 2, &got, NULL, NULL) && got == 2) {
            if ((head[0] & 15) == 1) g_atomic_int_inc(&relay_frames);
            if ((head[0] & 15) == 8) break;
            gsize skip = (head[1] & 127) + ((head[1] & 128) ? 4 : 0);
            guint8 body[256];
            if ((head[1] & 127) > 125 || !g_input_stream_read_all(G_INPUT_STREAM(lines), body, skip, &got, NULL, NULL)) break;
        }
        g_atomic_int_inc(&relay_hangups);
        g_main_context_wakeup(NULL);
    } else if (accept) {
        g_atomic_int_inc(&relay_info_requests);
        const char *json = "{\"supported_nips\":[1,11,40],\"limitation\":{\"auth_required\":true}}";
        g_autofree char *reply = g_strdup_printf("HTTP/1.1 200 OK\r\nContent-Type: application/nostr+json\r\n"
            "Connection: close\r\nContent-Length: %zu\r\n\r\n%s", strlen(json), json);
        g_output_stream_write_all(out, reply, strlen(reply), NULL, NULL, NULL);
    }
    g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
    return TRUE;
}

static void activate_button(GtkWindow *window, const char *name) {
    g_signal_emit_by_name(child(window, name), "clicked");
    WAIT_UNTIL(!busy(window));
}
static void cleanup(const char *directory) {
    GDir *dir = g_dir_open(directory, 0, NULL);
    if (dir) {
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            g_autofree char *path = g_build_filename(directory, name, NULL); MD_CHECK(!g_remove(path));
        }
        g_dir_close(dir);
    }
    MD_CHECK(!g_rmdir(directory));
}
/* Stands in for the remote signer and the keyring. A code waits until the test
 * scans it, or until the pairing is cancelled. */
#define USER "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5"
#define REMOTE "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
#define LINK "bunker://" REMOTE "?relay=wss%3A%2F%2Ffixture.invalid&secret=one-time"
#define CODE "nostrconnect://" REMOTE "?relay=wss%3A%2F%2Ffixture.invalid&secret=one-time"
static MdCredentialStore *keyring;
static gint pair_answer, pair_relays, pair_calls;
static GAsyncQueue *scans;
static int get_pair(void *p, const char *key, char **out) {
    (void)p;
    MdNip46Credentials *c = NULL;
    int rc = md_credential_store_get(keyring, key, &c);
    if (!rc) rc = md_nip46_credentials_encode(c, out);
    md_nip46_credentials_free(c);
    return rc;
}
static int put_pair(void *p, const char *key, const char *payload) {
    (void)p; (void)key;
    MdNip46Credentials *c = NULL;
    int rc = md_nip46_credentials_parse(payload, &c);
    if (!rc) rc = md_credential_store_put(keyring, c);
    md_nip46_credentials_free(c);
    return rc;
}
static int remove_pair(void *p, const char *key) { (void)p; return md_credential_store_remove(keyring, key); }
static MdCredentialStore *open_keyring(void) {
    static const MdCredentialStoreOps ops = {.get = get_pair, .put = put_pair, .remove = remove_pair};
    return md_credential_store_custom(&ops, NULL);
}
static int fake_pair(MdNip46Pairing *p, const char *link, const char *const *relays, size_t count,
    MdNip46ShowCode show, void *data, MdNip46Credentials **out) {
    (void)relays;
    g_atomic_int_inc(&pair_calls);
    g_atomic_int_set(&pair_relays, (gint)count);
    MD_CHECK(!link || !strcmp(link, LINK));
    if (!link) { show(CODE, data); g_async_queue_pop(scans); }
    if (md_nip46_pairing_cancelled(p)) return MD_SIGNER_ERR_CANCELLED;
    int rc = g_atomic_int_get(&pair_answer);
    return rc ? rc : md_nip46_credentials_parse("{\"version\":1,\"user_pubkey\":\"" USER "\",\"remote_pubkey\":\"" REMOTE
        "\",\"client_secret\":\"0000000000000000000000000000000000000000000000000000000000000001\",\"relays\":[\"wss://fixture.invalid/\"]}", out);
}
static GtkWidget *labeled_button(GtkWidget *root, const char *label) {
    if (GTK_IS_BUTTON(root) && !g_strcmp0(gtk_button_get_label(GTK_BUTTON(root)), label)) return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c; c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *found = labeled_button(c, label);
        if (found) return found;
    }
    return NULL;
}
static GtkWidget *named(GtkWidget *root, const char *name) {
    if (!strcmp(gtk_widget_get_name(root), name)) return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c; c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *hit = named(c, name);
        if (hit) return hit;
    }
    return NULL;
}
static gboolean on_screen(GtkWidget *widget, GtkWindow *window) {
    graphene_rect_t r;
    return widget && gtk_widget_get_mapped(widget) && gtk_widget_compute_bounds(widget, GTK_WIDGET(window), &r) &&
           r.size.height > 0 && r.origin.y >= 0 && r.origin.y + r.size.height <= gtk_widget_get_height(GTK_WIDGET(window));
}
static AdwDialog *open_pairing(GtkWindow *window) {
    g_signal_emit_by_name(child(window, "pair_signer"), "clicked");
    AdwDialog *d = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
    MD_CHECK(d != NULL);
    /* libadwaita ignores a close before the dialog has slid into view. */
    if (d) WAIT_UNTIL(on_screen(named(GTK_WIDGET(d), "pair-cancel"), window));
    return d;
}
static const char *pair_text(AdwDialog *d, const char *name) { return gtk_label_get_text(GTK_LABEL(named(GTK_WIDGET(d), name))); }
static gboolean fits(GtkWidget *widget) {
    int width = 0;
    gtk_widget_measure(widget, GTK_ORIENTATION_HORIZONTAL, -1, &width, NULL, NULL, NULL);
    return width <= 350;
}
/* Pairing by link and by code, from the Identity page. */
static void check_pairing(GtkWindow *window, const char *directory) {
    static const MdManagerPairBackend fake = {fake_pair, open_keyring};
    if (!md_nip46_pair_supported()) { MD_CHECK(!gtk_widget_get_visible(GTK_WIDGET(child(window, "remote_signer")))); return; }
    md_manager_pair_set_backend(&fake);
    keyring = md_credential_store_memory(); scans = g_async_queue_new();
    AdwDialog *d = open_pairing(window);
    if (!d) return;
    GtkWidget *root = GTK_WIDGET(d), *pair = named(root, "pair-start");
    GtkEditable *link = GTK_EDITABLE(named(root, "pair-link")), *label = GTK_EDITABLE(named(root, "pair-label"));
    MD_CHECK(!gtk_widget_get_sensitive(pair));
    gtk_editable_set_text(link, "bunker://" REMOTE); /* names no relay */
    MD_CHECK(!gtk_widget_get_sensitive(pair));
    MD_CHECK(fits(root));
    save_render(window, "fixture-pair-link.png");
    /* A code needs one of the user's relays; none is made up. */
    g_signal_emit_by_name(named(root, "pair-show"), "clicked");
    MD_CHECK(strstr(pair_text(d, "pair-error"), "Add one in Relays") && !pair_calls);
    /* A label that can't be saved does not cost the one-time link. */
    gtk_editable_set_text(link, LINK);
    MD_CHECK(gtk_widget_get_sensitive(pair));
    g_autofree char *longer = g_strnfill(129, 'x');
    gtk_editable_set_text(label, longer);
    g_signal_emit_by_name(pair, "clicked");
    MD_CHECK(strstr(pair_text(d, "pair-error"), "short public label") && !pair_calls);
    gtk_editable_set_text(label, LINK);
    g_signal_emit_by_name(pair, "clicked");
    MD_CHECK(strstr(pair_text(d, "pair-error"), "not a link") && !pair_calls);
    gtk_editable_set_text(label, "Phone");
    /* Refused: says so, forgets the used link, saves nothing. */
    pair_answer = MD_SIGNER_ERR_DENIED;
    g_signal_emit_by_name(pair, "clicked");
    WAIT_UNTIL(strstr(pair_text(d, "pair-error"), "did not accept"));
    MD_CHECK(!*gtk_editable_get_text(link) && !strcmp(gtk_editable_get_text(label), "Phone"));
    /* Unreachable: the link is still good. */
    pair_answer = MD_SIGNER_ERR_CONNECT;
    gtk_editable_set_text(link, LINK);
    g_signal_emit_by_name(pair, "clicked");
    WAIT_UNTIL(strstr(pair_text(d, "pair-error"), "Could not reach"));
    MD_CHECK(!strcmp(gtk_editable_get_text(link), LINK));
    pair_answer = 0;
    g_signal_emit_by_name(pair, "clicked");
    WAIT_UNTIL(!adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) && !busy(window));
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) saved = md_manager_accounts_load(directory, &error);
    gboolean found = FALSE;
    for (guint i = 0; saved && i < saved->len; ++i) {
        MdManagerAccount *a = g_ptr_array_index(saved, i);
        found |= a->account.backend == MD_SIGNER_NIP46 && !strcmp(a->account.pubkey, USER) && !strcmp(a->account.label, "Phone") &&
                 !a->roles[MD_ACCOUNT_CLIENT] && !a->roles[MD_ACCOUNT_HOST];
    }
    MD_CHECK(found);
    MdNip46Credentials *c = NULL;
    MD_CHECK(!md_credential_store_get(keyring, USER, &c) && c);
    md_nip46_credentials_free(c);
}
/* With relays saved, a code is shown; closing the dialog gives up. */
static void check_pairing_code(GtkWindow *window) {
    if (!md_nip46_pair_supported()) return;
    md_credential_store_remove(keyring, USER);
    AdwDialog *d = open_pairing(window);
    if (!d) return;
    GtkWidget *copy = named(GTK_WIDGET(d), "pair-copy");
    g_signal_emit_by_name(named(GTK_WIDGET(d), "pair-show"), "clicked");
    WAIT_UNTIL(gtk_widget_get_visible(copy));
    MD_CHECK(g_atomic_int_get(&pair_relays) == 1);
#ifdef MD_HAVE_MANAGER_QR
    WAIT_UNTIL(on_screen(named(GTK_WIDGET(d), "pair-code"), window));
#endif
    MD_CHECK(fits(GTK_WIDGET(d)));
    save_render(window, "fixture-pair-code.png");
    g_object_add_weak_pointer(G_OBJECT(d), (gpointer *)&d);
    g_signal_emit_by_name(named(GTK_WIDGET(d), "pair-cancel"), "clicked");
    g_async_queue_push(scans, scans);
    WAIT_UNTIL(d == NULL); /* the worker has let go of it */
    MdNip46Credentials *c = NULL;
    MD_CHECK(md_credential_store_get(keyring, USER, &c) == MD_CREDENTIAL_NOT_FOUND);
    /* Scanned: the dialog closes by itself. */
    d = open_pairing(window);
    copy = named(GTK_WIDGET(d), "pair-copy");
    g_signal_emit_by_name(named(GTK_WIDGET(d), "pair-show"), "clicked");
    WAIT_UNTIL(gtk_widget_get_visible(copy));
    g_async_queue_push(scans, scans);
    WAIT_UNTIL(!adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) && !busy(window));
    MD_CHECK(!md_credential_store_get(keyring, USER, &c) && c);
    md_nip46_credentials_free(c);
}
int main(void) {
    adw_init();
    /* Dialogs open and close at once; the tests do not wait for animations. */
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(AdwApplication) app = adw_application_new("org.metadesk.Manager.Test", G_APPLICATION_NON_UNIQUE);
    MD_CHECK(g_application_register(G_APPLICATION(app), NULL, &error));
    g_autofree char *directory = g_dir_make_tmp("md-w11-ui-XXXXXX", &error);
    MD_CHECK(directory && !error);
    if (!directory) return md_test_report();
    g_autoptr(MdSignerStatus) status = md_signer_status_new();
    WAIT_UNTIL(g_str_has_prefix(md_signer_status_connection(status), "Grotto is unavailable"));

    FakeControl fake = {.locked = TRUE, .paused = TRUE, .enforce = TRUE};
    fake.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(xml, &error);
    fake.registration = g_dbus_connection_register_object(fake.bus, "/org/nostr/signer/grotto",
        info->interfaces[0], &vtable, &fake, NULL, &error);
    MD_CHECK(fake.registration && !error);
    name_call(&fake, "RequestName");
    WAIT_UNTIL(!strcmp(md_signer_status_key(status), "Locked"));
    MD_CHECK(!strcmp(md_signer_status_session(status), "Locked"));
    MD_CHECK(!strcmp(md_signer_status_signing(status), "Paused"));
#ifdef MD_HAVE_GROTTO_CONTROL
    WAIT_UNTIL(!g_strcmp0(md_signer_status_remote(status), "Disabled"));
#else
    MD_CHECK(!md_signer_status_remote(status));
#endif
    fake.locked = FALSE; fake.paused = FALSE; changed(&fake);
    WAIT_UNTIL(!strcmp(md_signer_status_key(status), "Unlocked"));
    MD_CHECK(!strcmp(md_signer_status_session(status), "Unlocked"));
    MD_CHECK(!strcmp(md_signer_status_signing(status), "Not paused"));
#ifdef MD_HAVE_GROTTO_CONTROL
    WAIT_UNTIL(!g_strcmp0(md_signer_status_remote(status), "Listening"));
#endif
    fake.enforce = FALSE; changed(&fake);
    WAIT_UNTIL(g_str_has_prefix(md_signer_status_key(status), "Unknown"));
    fake.unknown = TRUE; changed(&fake);
    WAIT_UNTIL(!strcmp(md_signer_status_session(status), "Unknown"));
    MD_CHECK(!strcmp(md_signer_status_signing(status), "Unknown"));
    WAIT_UNTIL(!md_signer_status_remote(status));

    /* A superseded response cannot resurrect stale lock state. */
    fake.unknown = FALSE; fake.enforce = TRUE; fake.hold = TRUE;
    md_signer_status_refresh(status);
    WAIT_UNTIL(fake.held != NULL);
    fake.locked = TRUE; md_signer_status_refresh(status);
    WAIT_UNTIL(!strcmp(md_signer_status_key(status), "Locked"));
    fake.locked = FALSE;
    g_dbus_method_invocation_return_value(fake.held, status_reply(&fake));
    g_clear_object(&fake.held);
    /* This read is a bus-order barrier, not a guessed elapsed delay. */
    guint reads = fake.reads; md_signer_status_refresh(status);
    WAIT_UNTIL(fake.reads > reads && !strcmp(md_signer_status_key(status), "Unlocked"));

    GtkWindow *window = md_manager_window_new(GTK_APPLICATION(app), directory);
    g_object_ref(window);
    gboolean content_shown = FALSE;
    g_signal_connect(child(window, "content_page"), "shown", G_CALLBACK(page_shown), &content_shown);
    gtk_window_set_default_size(window, 360, 600);
    gtk_window_present(window);
    WAIT_UNTIL(!busy(window) && gtk_widget_get_width(GTK_WIDGET(window)) > 0);
    AdwNavigationSplitView *split = ADW_NAVIGATION_SPLIT_VIEW(child(window, "split"));
    WAIT_UNTIL(adw_navigation_split_view_get_collapsed(split));
    g_print("Narrow layout: window=%d, split=%d, surface=%d\n",
        gtk_widget_get_width(GTK_WIDGET(window)), gtk_widget_get_width(GTK_WIDGET(split)),
        gdk_surface_get_width(gtk_native_get_surface(GTK_NATIVE(window))));
    MD_CHECK(surface_width(window) == 360);
    GtkListBox *navigation = GTK_LIST_BOX(child(window, "navigation"));
    GtkStack *pages = GTK_STACK(child(window, "pages"));
    GtkWidget *lan = named(gtk_stack_get_child_by_name(pages, "Hosts"), "lan_discovery_unavailable");
    MD_CHECK(GTK_IS_LABEL(lan));
    if (GTK_IS_LABEL(lan)) {
        MD_CHECK(!strcmp(gtk_label_get_text(GTK_LABEL(lan)), MD_FIPS_LAN_UNAVAILABLE));
        MD_CHECK(gtk_widget_get_visible(lan) == !md_fips_embed_lan_supported());
    }
    /* md-n44v: with no client account, Import and Export are off and say why. */
    GtkWidget *hosts_page = gtk_stack_get_child_by_name(pages, "Hosts");
    for (guint i = 0; i < 2; ++i) {
        GtkWidget *command = labeled_button(hosts_page, i ? "_Export Hosts…" : "_Import Hosts…");
        MD_CHECK(command && !gtk_widget_get_sensitive(command));
        if (command) MD_CHECK(!g_strcmp0(gtk_widget_get_tooltip_text(command), "Add a client account in Identity first"));
    }
    GtkWidget *computer = gtk_stack_get_child_by_name(pages, "This Computer");
    MD_CHECK(ADW_IS_STATUS_PAGE(computer));
    if (ADW_IS_STATUS_PAGE(computer)) {
        GtkWidget *qr = adw_status_page_get_child(ADW_STATUS_PAGE(computer));
#ifdef MD_HAVE_MANAGER_QR
        MD_CHECK(GTK_IS_BUTTON(qr) && !strcmp(gtk_button_get_label(GTK_BUTTON(qr)), "Show Host _QR Code…"));
#else
        MD_CHECK(qr == NULL);
#endif
    }
    MD_CHECK(gtk_widget_grab_focus(GTK_WIDGET(gtk_list_box_get_row_at_index(navigation, 0))));
    if (keyboard("Down Down Down Return")) {
        WAIT_UNTIL(!strcmp(gtk_stack_get_visible_child_name(pages), "Identity"));
        MD_CHECK(adw_navigation_split_view_get_show_content(split));
        WAIT_UNTIL(content_shown);
    }
    const char *names[] = {"Hosts", "This Computer", "Access", "Identity", "Relays", "Activity"};
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i) {
        GtkListBoxRow *row = gtk_list_box_get_row_at_index(navigation, i);
        MD_CHECK(row != NULL);
        g_signal_emit_by_name(navigation, "row-activated", row);
        MD_CHECK(!strcmp(gtk_stack_get_visible_child_name(pages), names[i]));
        MD_CHECK(adw_navigation_split_view_get_show_content(split));
        MD_CHECK(surface_width(window) == 360);
    }
    MD_CHECK(!gtk_list_box_get_row_at_index(navigation, 6));
    g_signal_emit_by_name(navigation, "row-activated", gtk_list_box_get_row_at_index(navigation, 3));
    WAIT_UNTIL(content_shown);
    AdwActionRow *remote_row = ADW_ACTION_ROW(child(window, "remote_status"));
#ifdef MD_HAVE_GROTTO_CONTROL
    WAIT_UNTIL(gtk_widget_get_visible(GTK_WIDGET(remote_row)));
    MD_CHECK(!g_strcmp0(adw_action_row_get_subtitle(remote_row), "Listening"));
#else
    MD_CHECK(!gtk_widget_get_visible(GTK_WIDGET(remote_row)));
#endif
    gtk_editable_set_text(GTK_EDITABLE(child(window, "public_key")), "not a key");
    activate_button(window, "add_account");
    MD_CHECK(*gtk_label_get_text(GTK_LABEL(child(window, "account_error"))));
    const char *key = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    gtk_editable_set_text(GTK_EDITABLE(child(window, "public_key")), key);
    gtk_editable_set_text(GTK_EDITABLE(child(window, "account_label")), "Smoke Account");
    activate_button(window, "add_account");
    MD_CHECK(!*gtk_label_get_text(GTK_LABEL(child(window, "account_error"))));
    AdwComboRow *role = ADW_COMBO_ROW(child(window, "client_role"));
    MD_CHECK(g_list_model_get_n_items(adw_combo_row_get_model(role)) == 2);
    MD_CHECK(adw_combo_row_get_selected(role) == 0); /* Adding never implicitly binds. */
    adw_combo_row_set_selected(role, 1);
    activate_button(window, "save_client");
    MD_CHECK(*gtk_label_get_text(GTK_LABEL(child(window, "account_error"))));
    g_autoptr(GPtrArray) unbound = md_manager_accounts_load(directory, &error);
    MD_CHECK(unbound && unbound->len == 1 &&
        !((MdManagerAccount *)g_ptr_array_index(unbound, 0))->roles[MD_ACCOUNT_CLIENT]);
    adw_combo_row_set_selected(role, 0);
    activate_button(window, "save_client"); /* Explicit no-role selection persists. */
    check_pairing(window, directory);
    MD_CHECK(adw_combo_row_get_selected(role) == 0); /* Pairing never implicitly binds. */
    check_frame_width(window, GTK_WIDGET(child(window, "identity_form")));
    save_render(window, "fixture-identity-360.png");
    g_signal_emit_by_name(navigation, "row-activated", gtk_list_box_get_row_at_index(navigation, 4));
    gtk_editable_set_text(GTK_EDITABLE(child(window, "relay_url")), "https://invalid.example");
    activate_button(window, "add_relay");
    MD_CHECK(*gtk_label_get_text(GTK_LABEL(child(window, "relay_error"))));
    gtk_editable_set_text(GTK_EDITABLE(child(window, "relay_url")), "wss://Operator.Example:443");
    activate_button(window, "add_relay");
    MD_CHECK(!*gtk_label_get_text(GTK_LABEL(child(window, "relay_error"))));
    g_auto(GStrv) saved = md_manager_relays_load(directory, &error);
    MD_CHECK(saved && saved[0] && !strcmp(saved[0], "wss://operator.example/"));
    GtkListBox *relay_list = GTK_LIST_BOX(child(window, "relay_list"));
    AdwActionRow *relay = ADW_ACTION_ROW(gtk_list_box_get_row_at_index(relay_list, 0));
    MD_CHECK(!strcmp(adw_action_row_get_subtitle(relay), "Not checked"));
    check_pairing_code(window);
    check_frame_width(window, GTK_WIDGET(child(window, "relay_form")));
    save_render(window, "fixture-relays-360.png");
    if (g_getenv("MD_MANAGER_SCREENSHOT_DIR")) {
        gtk_window_set_default_size(window, 1000, 900);
        WAIT_UNTIL(surface_width(window) == 1000 && !adw_navigation_split_view_get_collapsed(split));
        g_signal_emit_by_name(navigation, "row-activated", gtk_list_box_get_row_at_index(navigation, 3));
        save_render(window, "fixture-identity-wide.png");
        g_signal_emit_by_name(navigation, "row-activated", gtk_list_box_get_row_at_index(navigation, 4));
    }

    /* Check Relay dials the selected relay's WebSocket and reads its NIP-11
     * document; it never sends a frame. Only a private loopback relay is used. */
    g_autoptr(GSocketService) service = g_threaded_socket_service_new(4);
    g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) bind_addr = g_inet_socket_address_new(loopback, 0);
    g_autoptr(GSocketAddress) effective = NULL;
    MD_CHECK(g_socket_listener_add_address(G_SOCKET_LISTENER(service), bind_addr,
                 G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &effective, NULL));
    if (effective) {
        g_signal_connect(service, "run", G_CALLBACK(relay_request), NULL);
        g_autofree char *url = g_strdup_printf("ws://127.0.0.1:%u/probe",
            g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(effective)));
        gtk_editable_set_text(GTK_EDITABLE(child(window, "relay_url")), url);
        activate_button(window, "add_relay");
        GtkListBoxRow *row = gtk_list_box_get_row_at_index(relay_list, 1);
        GtkWidget *button = row ? button_with_tooltip(GTK_WIDGET(row), "Check Relay") : NULL;
        MD_CHECK(button);
        if (button) {
            MD_CHECK(!strcmp(adw_action_row_get_subtitle(ADW_ACTION_ROW(row)), "Not checked · Unencrypted"));
            g_signal_emit_by_name(button, "clicked");
            MD_CHECK(!strcmp(adw_action_row_get_subtitle(ADW_ACTION_ROW(row)), "Checking… · Unencrypted"));
            WAIT_UNTIL(!busy(window));
            MD_CHECK(g_atomic_int_get(&relay_info_requests) == 1 && g_atomic_int_get(&relay_upgrades) == 1);
            MD_CHECK(!strcmp(adw_action_row_get_subtitle(ADW_ACTION_ROW(row)),
                             "Reachable · Sign-in required · Unencrypted"));
            /* The result stays with the relay when the list is rebuilt. */
            gtk_editable_set_text(GTK_EDITABLE(child(window, "relay_url")), "wss://second.example");
            activate_button(window, "add_relay");
            row = gtk_list_box_get_row_at_index(relay_list, 1);
            MD_CHECK(row && !strcmp(adw_action_row_get_subtitle(ADW_ACTION_ROW(row)),
                                    "Reachable · Sign-in required · Unencrypted"));
            save_render(window, "fixture-relays-checked-360.png");
        }
        /* Every upgraded connection has been read to its end before counting frames. */
        WAIT_UNTIL(g_atomic_int_get(&relay_hangups) == g_atomic_int_get(&relay_upgrades));
        g_socket_service_stop(service);
        MD_CHECK(g_atomic_int_get(&relay_frames) == 0);
    }

    /* Traverse with the same GTK focus-navigation path used by Tab/Shift+Tab. */
    MD_CHECK(gtk_widget_grab_focus(GTK_WIDGET(child(window, "relay_url"))));
    GtkWidget *before = gtk_window_get_focus(window);
    MD_CHECK(gtk_widget_child_focus(GTK_WIDGET(window), GTK_DIR_TAB_FORWARD));
    MD_CHECK(gtk_window_get_focus(window) != before);
    MD_CHECK(gtk_widget_child_focus(GTK_WIDGET(window), GTK_DIR_TAB_BACKWARD));
    before = gtk_window_get_focus(window);
    if (keyboard("Tab")) {
        WAIT_UNTIL(gtk_window_get_focus(window) != before);
        if (keyboard("shift+Tab")) WAIT_UNTIL(gtk_window_get_focus(window) == before);
    }
    name_call(&fake, "ReleaseName");
    WAIT_UNTIL(!gtk_widget_get_visible(GTK_WIDGET(remote_row)));
    WAIT_UNTIL(g_str_has_prefix(md_signer_status_connection(status), "Grotto is unavailable"));
    WAIT_UNTIL(g_str_has_prefix(adw_action_row_get_subtitle(ADW_ACTION_ROW(child(window, "key_status"))), "Unknown"));

    gtk_window_close(window); g_object_unref(window);
    /* Close while a job is in flight: completion must not access disposed UI. */
    window = md_manager_window_new(GTK_APPLICATION(app), directory);
    g_object_add_weak_pointer(G_OBJECT(window), (gpointer *)&window);
    gtk_window_present(window);
    gtk_window_close(window);
    WAIT_UNTIL(window == NULL);
    if (md_nip46_pair_supported()) {
        /* Closing the window while a pairing waits first closes the dialog, which
         * gives up, and then the window. */
        window = md_manager_window_new(GTK_APPLICATION(app), directory);
        gtk_window_set_default_size(window, 360, 600);
        gtk_window_present(window);
        WAIT_UNTIL(!busy(window) && gtk_widget_get_width(GTK_WIDGET(window)) > 0);
        AdwDialog *d = open_pairing(window);
        g_signal_emit_by_name(named(GTK_WIDGET(d), "pair-show"), "clicked");
        WAIT_UNTIL(gtk_widget_get_visible(named(GTK_WIDGET(d), "pair-copy")));
        int calls = g_atomic_int_get(&pair_calls);
        g_object_add_weak_pointer(G_OBJECT(d), (gpointer *)&d);
        md_credential_store_remove(keyring, USER);
        gtk_window_close(window);
        g_async_queue_push(scans, scans);
        WAIT_UNTIL(d == NULL);
        g_object_add_weak_pointer(G_OBJECT(window), (gpointer *)&window);
        gtk_window_close(window);
        WAIT_UNTIL(window == NULL);
        MdNip46Credentials *c = NULL;
        MD_CHECK(md_credential_store_get(keyring, USER, &c) == MD_CREDENTIAL_NOT_FOUND);
        MD_CHECK(g_atomic_int_get(&pair_calls) == calls);
        md_manager_pair_set_backend(NULL);
        md_credential_store_destroy(keyring); g_async_queue_unref(scans);
    }
    g_dbus_connection_unregister_object(fake.bus, fake.registration);
    g_object_unref(fake.bus);
    cleanup(directory);
    return md_test_report();
}
