/* XDG Desktop Portal FileChooser: works on Wayland and X11, natively and in
 * Flatpak (where the chosen file arrives as a document-portal path,
 * /run/user/UID/doc/ID/NAME, readable inside the sandbox). There is no
 * GTK or zenity fallback: without a portal the picker reports unavailable
 * and the viewer points at drag-and-drop and the --send-file option. */
#include "file_picker_internal.h"

#include <gio/gio.h>
#include <string.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"
#define REQUEST "org.freedesktop.portal.Request"

typedef struct {
    gboolean done;
    MdFileResult result;
    char *path;
} SaveResponse;

static void response(GDBusConnection *connection, const gchar *sender,
                     const gchar *object, const gchar *interface,
                     const gchar *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)object; (void)interface; (void)signal;
    SaveResponse *reply = data;
    guint32 code;
    GVariant *details;
    g_variant_get(parameters, "(u@a{sv})", &code, &details);
    reply->result = code == 1 ? MD_FILE_CANCELLED : MD_FILE_UNAVAILABLE;
    if (code == 0) {
        const char **uris = NULL;
        reply->result = MD_FILE_IO;
        if (g_variant_lookup(details, "uris", "^a&s", &uris) && uris[0] && !uris[1]) {
            char *host = NULL;
            char *local = g_filename_from_uri(uris[0], &host, NULL);
            if (local && local[0] == '/' && (!host || !g_ascii_strcasecmp(host, "localhost"))) {
                reply->path = strdup(local);
                if (reply->path) reply->result = MD_FILE_OK;
            }
            g_free(local);
            g_free(host);
        }
        g_free(uris);
    }
    g_variant_unref(details);
    reply->done = TRUE;
}

static void owner_changed(GObject *object, GParamSpec *property, gpointer data) {
    (void)object; (void)property;
    SaveResponse *reply = data;
    reply->done = TRUE;
}

MdFileResult md_file_picker_native(MdFilePickMode mode, void *native_window, const char *title,
                                   const char *suggested_name, char **path) {
    (void)native_window;
    bool open = mode == MD_FILE_PICK_OPEN;
    *path = NULL;
    SaveResponse reply = {.result = MD_FILE_UNAVAILABLE};
    GMainContext *context = g_main_context_new();
    g_main_context_push_thread_default(context);
    GDBusProxy *portal = g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SESSION,
        G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES | G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS,
        NULL, PORTAL, DESKTOP, "org.freedesktop.portal.FileChooser", NULL, NULL);
    char *owner = portal ? g_dbus_proxy_get_name_owner(portal) : NULL;
    if (owner) {
        GDBusConnection *bus = g_dbus_proxy_get_connection(portal);
        char *sender = g_strdup(g_dbus_connection_get_unique_name(bus) + 1);
        g_strdelimit(sender, ".", '_');
        static gint serial;
        char *token = g_strdup_printf("metadesk_%u", (guint)g_atomic_int_add(&serial, 1));
        char *request = g_strdup_printf(DESKTOP "/request/%s/%s", sender, token);
        guint sub = g_dbus_connection_signal_subscribe(bus, owner, REQUEST, "Response",
            request, NULL, G_DBUS_SIGNAL_FLAGS_NONE, response, &reply, NULL);
        g_signal_connect(portal, "notify::g-name-owner", G_CALLBACK(owner_changed), &reply);
        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
        if (open) {
            g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
            g_variant_builder_add(&options, "{sv}", "accept_label", g_variant_new_string("_Send"));
        } else {
            g_variant_builder_add(&options, "{sv}", "current_name", g_variant_new_string(suggested_name));
        }
        GVariant *handle = g_dbus_connection_call_sync(bus, owner, DESKTOP,
            "org.freedesktop.portal.FileChooser", open ? "OpenFile" : "SaveFile",
            g_variant_new("(ssa{sv})", "", title, &options), G_VARIANT_TYPE("(o)"),
            G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
        if (handle) {
            const char *actual;
            g_variant_get(handle, "(&o)", &actual);
            if (!strcmp(actual, request)) {
                while (!reply.done) g_main_context_iteration(context, TRUE);
            }
            if (reply.result == MD_FILE_UNAVAILABLE)
                g_dbus_connection_call(bus, owner, actual, REQUEST, "Close", NULL, NULL,
                    G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
            g_variant_unref(handle);
        }
        g_dbus_connection_signal_unsubscribe(bus, sub);
        g_signal_handlers_disconnect_by_data(portal, &reply);
        g_free(request);
        g_free(token);
        g_free(sender);
    }
    g_free(owner);
    g_clear_object(&portal);
    /* GDBus queues subscription teardown on this context: run what is
     * already pending (never blocking) so nothing is stranded with it. */
    while (g_main_context_iteration(context, FALSE)) {}
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    *path = reply.path;
    return reply.result;
}
