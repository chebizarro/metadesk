/* The real Linux picker adapter (file_picker_linux.c) against a fake
 * org.freedesktop.portal.Desktop FileChooser on a private test bus
 * (GTestDBus). The live session bus is never contacted and no dialog opens.
 * Every step is causal: the fake answers the method and then emits the
 * Request.Response signal the adapter subscribed to beforehand. */
#undef NDEBUG
#include "file_picker_internal.h"

#include <assert.h>
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"

typedef enum { ANSWER_URIS, ANSWER_CANCEL, ANSWER_OTHER, ANSWER_VANISH } Answer;

typedef struct {
    GMutex mu;
    GCond cond;
    bool ready;
    GMainContext *context;
    GMainLoop *loop;
    GDBusConnection *bus;
    const char *address;
    guint object;
    /* scenario, set by the test thread between calls */
    Answer answer;
    const char *uris[3];
    /* recorded by the portal thread */
    char method[16], title[64], token[64], accept[16], current_name[64];
    bool has_multiple, multiple, has_handle;
    unsigned calls;
} FakePortal;

static const char introspection[] =
    "<node><interface name='org.freedesktop.portal.FileChooser'>"
    "<method name='OpenFile'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "<method name='SaveFile'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "</interface></node>";

static void copy_option(GVariant *options, const char *key, char *out, size_t size) {
    const char *value = NULL;
    out[0] = 0;
    if (g_variant_lookup(options, key, "&s", &value)) snprintf(out, size, "%s", value);
}

static bool own_name(GDBusConnection *bus, const char *method) {
    GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", method,
        !strcmp(method, "RequestName") ? g_variant_new("(su)", PORTAL, 4u /* DO_NOT_QUEUE */)
                                       : g_variant_new("(s)", PORTAL),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    guint32 code = 0;
    if (reply) g_variant_get(reply, "(u)", &code);
    if (reply) g_variant_unref(reply);
    return code == 1;
}

static void method_call(GDBusConnection *bus, const gchar *sender, const gchar *path,
                        const gchar *interface, const gchar *method, GVariant *parameters,
                        GDBusMethodInvocation *invocation, gpointer data) {
    (void)path; (void)interface;
    FakePortal *f = data;
    const char *parent, *title;
    GVariant *options;
    g_variant_get(parameters, "(&s&s@a{sv})", &parent, &title, &options);
    g_mutex_lock(&f->mu);
    ++f->calls;
    snprintf(f->method, sizeof(f->method), "%s", method);
    snprintf(f->title, sizeof(f->title), "%s", title);
    copy_option(options, "handle_token", f->token, sizeof(f->token));
    copy_option(options, "accept_label", f->accept, sizeof(f->accept));
    copy_option(options, "current_name", f->current_name, sizeof(f->current_name));
    gboolean multiple = FALSE;
    f->has_multiple = g_variant_lookup(options, "multiple", "b", &multiple);
    f->multiple = multiple;
    Answer answer = f->answer;
    const char *uris[3] = {f->uris[0], f->uris[1], NULL};
    g_mutex_unlock(&f->mu);
    g_variant_unref(options);

    char *who = g_strdup(sender + 1);
    g_strdelimit(who, ".", '_');
    char token[64];
    g_mutex_lock(&f->mu);
    snprintf(token, sizeof(token), "%s", f->token);
    g_mutex_unlock(&f->mu);
    char *request = g_strdup_printf(DESKTOP "/request/%s/%s", who, token);
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", request));
    if (answer == ANSWER_VANISH) {
        assert(own_name(bus, "ReleaseName"));
    } else {
        GVariantBuilder details;
        g_variant_builder_init(&details, G_VARIANT_TYPE_VARDICT);
        if (answer == ANSWER_URIS)
            g_variant_builder_add(&details, "{sv}", "uris", g_variant_new_strv(uris, -1));
        guint32 code = answer == ANSWER_URIS ? 0 : answer == ANSWER_CANCEL ? 1 : 2;
        assert(g_dbus_connection_emit_signal(bus, sender, request, "org.freedesktop.portal.Request",
            "Response", g_variant_new("(ua{sv})", code, &details), NULL));
    }
    g_free(request);
    g_free(who);
}

static const GDBusInterfaceVTable vtable = {method_call, NULL, NULL, {0}};

static gpointer portal_thread(gpointer data) {
    FakePortal *f = data;
    g_main_context_push_thread_default(f->context);
    f->bus = g_dbus_connection_new_for_address_sync(f->address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, NULL);
    assert(f->bus);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(introspection, NULL);
    f->object = g_dbus_connection_register_object(f->bus, DESKTOP, node->interfaces[0], &vtable, f,
                                                  NULL, NULL);
    g_dbus_node_info_unref(node);
    assert(f->object && own_name(f->bus, "RequestName"));
    g_mutex_lock(&f->mu);
    f->ready = true;
    g_cond_signal(&f->cond);
    g_mutex_unlock(&f->mu);
    g_main_loop_run(f->loop);
    g_dbus_connection_unregister_object(f->bus, f->object);
    g_dbus_connection_close_sync(f->bus, NULL, NULL);
    g_object_unref(f->bus);
    g_main_context_pop_thread_default(f->context);
    return NULL;
}

static void scenario(FakePortal *f, Answer answer, const char *uri0, const char *uri1) {
    g_mutex_lock(&f->mu);
    f->answer = answer;
    f->uris[0] = uri0;
    f->uris[1] = uri1;
    f->method[0] = 0;
    g_mutex_unlock(&f->mu);
}

static MdFileResult pick(MdFilePickMode mode, char **path) {
    return md_file_picker_native(mode, NULL, mode == MD_FILE_PICK_OPEN ? "Send file to host" :
                                 "Save received file", mode == MD_FILE_PICK_OPEN ? NULL : "report.bin", path);
}

int main(void) {
    char *daemon = g_find_program_in_path("dbus-daemon");
    if (!daemon) {
        puts("SKIP: dbus-daemon is required for a private test bus");
        return 77;
    }
    g_free(daemon);
    g_test_dbus_unset(); /* never inherit the desktop session bus */
    GTestDBus *test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    char *path = NULL;

    /* No portal service on the bus: unavailable, never a fallback dialog. */
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_UNAVAILABLE && !path);

    FakePortal f = {.address = g_test_dbus_get_bus_address(test_bus)};
    g_mutex_init(&f.mu);
    g_cond_init(&f.cond);
    f.context = g_main_context_new();
    f.loop = g_main_loop_new(f.context, FALSE);
    GThread *thread = g_thread_new("fake portal", portal_thread, &f);
    g_mutex_lock(&f.mu);
    while (!f.ready) g_cond_wait(&f.cond, &f.mu);
    g_mutex_unlock(&f.mu);

    /* Send file… in Flatpak: OpenFile returns a document-portal URI. */
    scenario(&f, ANSWER_URIS, "file:///run/user/1000/doc/ab12cd/Quarterly%20r%C3%A9port.pdf", NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_OK);
    assert(path && !strcmp(path, "/run/user/1000/doc/ab12cd/Quarterly r\xc3\xa9port.pdf"));
    free(path);
    g_mutex_lock(&f.mu);
    assert(!strcmp(f.method, "OpenFile") && !strcmp(f.title, "Send file to host"));
    assert(f.has_multiple && !f.multiple && !strcmp(f.accept, "_Send") && !f.current_name[0]);
    assert(!strncmp(f.token, "metadesk_", 9));
    g_mutex_unlock(&f.mu);

    /* Native (unsandboxed) result: a plain host path. */
    scenario(&f, ANSWER_URIS, "file:///home/fixture/upload.bin", NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_OK && path && !strcmp(path, "/home/fixture/upload.bin"));
    free(path);

    /* Receive file…: SaveFile with the suggested name and no open options. */
    scenario(&f, ANSWER_URIS, "file:///run/user/1000/doc/ef34/report%20(1).bin", NULL);
    assert(pick(MD_FILE_PICK_SAVE, &path) == MD_FILE_OK);
    assert(path && !strcmp(path, "/run/user/1000/doc/ef34/report (1).bin"));
    free(path);
    g_mutex_lock(&f.mu);
    assert(!strcmp(f.method, "SaveFile") && !strcmp(f.current_name, "report.bin") && !f.has_multiple &&
           !f.accept[0]);
    g_mutex_unlock(&f.mu);

    scenario(&f, ANSWER_CANCEL, NULL, NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_CANCELLED && !path);
    scenario(&f, ANSWER_OTHER, NULL, NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_UNAVAILABLE && !path);
    /* Only one local file is accepted. */
    scenario(&f, ANSWER_URIS, "file:///home/fixture/a", "file:///home/fixture/b");
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_IO && !path);
    scenario(&f, ANSWER_URIS, "sftp://fixture.invalid/home/a", NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_IO && !path);
    scenario(&f, ANSWER_URIS, "file://fixture.invalid/home/a", NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_IO && !path);
    /* The portal leaves the bus mid-request: the owner watch ends the wait. */
    scenario(&f, ANSWER_VANISH, NULL, NULL);
    assert(pick(MD_FILE_PICK_OPEN, &path) == MD_FILE_UNAVAILABLE && !path);
    g_mutex_lock(&f.mu);
    assert(f.calls == 9);
    g_mutex_unlock(&f.mu);

    g_main_loop_quit(f.loop);
    g_thread_join(thread);
    g_main_loop_unref(f.loop);
    g_main_context_unref(f.context);
    g_mutex_clear(&f.mu);
    g_cond_clear(&f.cond);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
    puts("file picker (portal adapter): OK");
    return 0;
}
