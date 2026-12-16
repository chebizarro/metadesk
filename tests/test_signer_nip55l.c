/*
 * test_signer_nip55l.c — the NIP-55L backend against a stand-in signer.
 *
 * A private dbus-daemon without service activation; a thread on it owns
 * org.nostr.Signer and follows the contract of nostrc's org.nostr.Signer.xml.
 * Never the desktop bus, the user's signer or keyring. The stand-in holds two
 * throwaway keys.
 */
#include "signer.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <nostr-keys.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>

#include <stdlib.h>
#include <string.h>
#include "md_test.h"

static const char *const SECRETS[2] = {
    "a665a45920422f9d417e4867efdc4fb8a04a1f3fff1fa07e998e86f7f7a27ae3",
    "b4b147bc522828731f1a016bfa72c073a012fce3c9debc1896eec0da7a5c7d0c",
};

static const char XML[] =
    "<node><interface name='org.nostr.Signer'>"
    "<method name='EnableTypedApprovalErrors'/>"
    "<method name='GetPublicKey'><arg type='s' direction='out'/></method>"
    "<method name='SignEvent'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='NIP44Encrypt'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='NIP44Decrypt'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='RequestPermissions'><arg type='aa{sv}' direction='in'/>"
    "<arg type='a{sv}' direction='in'/><arg type='a{sv}' direction='out'/></method>"
    "</interface></node>";

/* Shared between the test and the service thread, under `mu`. */
static struct {
    GMutex mu;
    GCond changed;
    int active;             /* the signer's default key                     */
    int sign_with;          /* >= 0: misbehave, sign with this key instead  */
    bool legacy;            /* no RequestPermissions                        */
    const char *fail;       /* answer gated calls with this error           */
    bool hold;              /* leave gated calls waiting, as a prompt does  */
    bool malformed;         /* answer SignEvent with the wrong type         */
    GPtrArray *waiting;     /* the calls left waiting                      */
    int disconnected;       /* callers that left while one was waiting      */
    int held, typed, permission_requests;
    char *asked;            /* "type[:kind] ..." of the last request        */
    char *reason;
} fake;

typedef struct {
    char *address;
    GMainLoop *loop;
    GMainContext *context;
    GThread *thread;
    GMutex mu;
    GCond ready;
    bool up, done;
    MdSigner *keys[2];
    char *hex[2], *npub[2];
} Service;

static int identity_index(Service *sv, const char *selector) {
    if (!*selector) return fake.active;
    for (int i = 0; i < 2; ++i)
        if (!strcmp(selector, sv->hex[i]) || !strcmp(selector, sv->npub[i])) return i;
    return -1;
}

static void refuse(GDBusMethodInvocation *call, const char *name) {
    g_autofree char *full = g_strconcat("org.nostr.Signer.Error.", name, NULL);
    g_dbus_method_invocation_return_dbus_error(call, full, "stand-in");
}

static void request_permissions(Service *sv, GVariant *args, GDBusMethodInvocation *call) {
    g_autoptr(GVariant) list = g_variant_get_child_value(args, 0);
    g_autoptr(GVariant) context = g_variant_get_child_value(args, 1);
    GString *asked = g_string_new(NULL);
    for (gsize i = 0; i < g_variant_n_children(list); ++i) {
        g_autoptr(GVariant) entry = g_variant_get_child_value(list, i);
        const char *type = "?";
        guint32 kind;
        g_variant_lookup(entry, "type", "&s", &type);
        g_string_append_printf(asked, "%s%s", asked->len ? " " : "", type);
        if (g_variant_lookup(entry, "kind", "u", &kind))
            g_string_append_printf(asked, ":%u", kind);
    }
    g_free(fake.asked);
    fake.asked = g_string_free(asked, FALSE);
    g_free(fake.reason);
    fake.reason = NULL;
    g_variant_lookup(context, "reason", "s", &fake.reason);
    fake.permission_requests++;
    const char *selector = "";
    g_variant_lookup(context, "identity", "&s", &selector);
    int who = identity_index(sv, selector);
    if (who < 0) { refuse(call, "NoKeyConfigured"); return; }
    GVariantBuilder result;
    g_variant_builder_init(&result, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&result, "{sv}", "identity", g_variant_new_string(sv->npub[who]));
    g_variant_builder_add(&result, "{sv}", "granted", list);
    g_variant_builder_add(&result, "{sv}", "denied",
                          g_variant_new_array(G_VARIANT_TYPE_VARDICT, NULL, 0));
    g_dbus_method_invocation_return_value(call, g_variant_new("(a{sv})", &result));
}

static void on_caller_left(GDBusConnection *bus, const char *name, gpointer unused) {
    (void)bus; (void)name; (void)unused;
    g_mutex_lock(&fake.mu);
    fake.disconnected++;
    g_cond_broadcast(&fake.changed);
    g_mutex_unlock(&fake.mu);
}

static void on_call(GDBusConnection *bus, const char *sender, const char *path,
                    const char *iface, const char *method, GVariant *args,
                    GDBusMethodInvocation *call, gpointer data) {
    (void)path; (void)iface;
    Service *sv = data;
    g_mutex_lock(&fake.mu);
    if (!strcmp(method, "EnableTypedApprovalErrors")) {
        fake.typed++;
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (fake.legacy && !strcmp(method, "RequestPermissions")) {
        g_dbus_method_invocation_return_dbus_error(call,
            "org.freedesktop.DBus.Error.UnknownMethod", "old signer");
    } else if (fake.hold) {
        fake.held++; /* unanswered, like a prompt nobody looks at */
        g_ptr_array_add(fake.waiting, call);
        g_bus_watch_name_on_connection(bus, sender, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                       NULL, on_caller_left, NULL, NULL);
        g_cond_broadcast(&fake.changed);
    } else if (fake.malformed && !strcmp(method, "SignEvent")) {
        /* Past GDBus's own check of the reply against the interface. */
        GDBusMessage *reply = g_dbus_message_new_method_reply(
            g_dbus_method_invocation_get_message(call));
        g_dbus_message_set_body(reply, g_variant_new("(u)", 7u));
        g_dbus_connection_send_message(bus, reply, G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL);
        g_object_unref(reply);
        g_object_unref(call);
    } else if (fake.fail) {
        refuse(call, fake.fail);
    } else if (!strcmp(method, "RequestPermissions")) {
        request_permissions(sv, args, call);
    } else if (!strcmp(method, "GetPublicKey")) {
        g_dbus_method_invocation_return_value(call,
            g_variant_new("(s)", sv->npub[fake.active]));
    } else {
        const char *a, *b, *c, *selector;
        g_variant_get(args, "(&s&s&s)", &a, &b, &c);
        bool sign = !strcmp(method, "SignEvent");
        selector = sign ? b : c;
        int who = identity_index(sv, selector), rc;
        char *out = NULL;
        if (who < 0) { refuse(call, "NoKeyConfigured"); g_mutex_unlock(&fake.mu); return; }
        if (sign && fake.sign_with >= 0) who = fake.sign_with;
        if (sign) rc = md_signer_sign_event(sv->keys[who], a, &out);
        else if (!strcmp(method, "NIP44Encrypt"))
            rc = md_signer_nip44_encrypt(sv->keys[who], b, a, &out);
        else rc = md_signer_nip44_decrypt(sv->keys[who], b, a, &out);
        if (rc) refuse(call, "Internal");
        else g_dbus_method_invocation_return_value(call, g_variant_new("(s)", out));
        free(out);
    }
    g_mutex_unlock(&fake.mu);
}

static gpointer service_main(gpointer data) {
    Service *sv = data;
    g_main_context_push_thread_default(sv->context);
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(XML, NULL);
    static const GDBusInterfaceVTable vtable = {.method_call = on_call};
    g_autoptr(GDBusConnection) bus = g_dbus_connection_new_for_address_sync(sv->address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    guint32 owner = 0;
    g_autoptr(GVariant) reply = NULL;
    if (bus && node && g_dbus_connection_register_object(bus, "/org/nostr/signer",
            node->interfaces[0], &vtable, sv, NULL, NULL))
        reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.nostr.Signer", 4u), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    if (reply) g_variant_get(reply, "(u)", &owner);
    g_mutex_lock(&sv->mu);
    sv->up = owner == 1;
    g_cond_signal(&sv->ready);
    sv->done = true;
    g_mutex_unlock(&sv->mu);
    if (owner == 1) g_main_loop_run(sv->loop);
    if (bus) g_dbus_connection_close_sync(bus, NULL, NULL);
    g_main_context_pop_thread_default(sv->context);
    return NULL;
}

static bool service_start(Service *sv, const char *address) {
    sv->address = g_strdup(address);
    for (int i = 0; i < 2; ++i) {
        uint8_t pk[32];
        sv->keys[i] = md_signer_create_direct(SECRETS[i]);
        sv->hex[i] = nostr_key_get_public(SECRETS[i]);
        if (!sv->keys[i] || !sv->hex[i] || !nostr_hex2bin(pk, sv->hex[i], 32) ||
            nostr_nip19_encode_npub(pk, &sv->npub[i])) return false;
    }
    sv->context = g_main_context_new();
    sv->loop = g_main_loop_new(sv->context, FALSE);
    g_mutex_lock(&sv->mu);
    sv->thread = g_thread_new("stand-in signer", service_main, sv);
    while (!sv->done) g_cond_wait(&sv->ready, &sv->mu);
    bool up = sv->up;
    g_mutex_unlock(&sv->mu);
    return up;
}

static gboolean quit(gpointer loop) { g_main_loop_quit(loop); return G_SOURCE_REMOVE; }

static void service_stop(Service *sv) {
    g_main_context_invoke(sv->context, quit, sv->loop);
    g_thread_join(sv->thread);
    g_main_loop_unref(sv->loop);
    g_main_context_unref(sv->context);
    for (int i = 0; i < 2; ++i) {
        md_signer_destroy(sv->keys[i]);
        free(sv->hex[i]);
        free(sv->npub[i]);
    }
    g_free(sv->address);
}

#define WITH_FAKE(statement) do { g_mutex_lock(&fake.mu); statement; \
                                  g_mutex_unlock(&fake.mu); } while (0)

static int sign(MdSigner *s, const char *pk, char **out) {
    g_autofree char *event = g_strdup_printf("{\"kind\":1,\"content\":\"nip55l test\","
        "\"tags\":[],\"created_at\":1704067200,\"pubkey\":\"%s\"}", pk);
    return md_signer_sign_event(s, event, out);
}

static bool has_key(MdSigner *s, const char *hex) {
    char *pk = NULL;
    bool same = s && !md_signer_get_pubkey(s, &pk) && !strcmp(pk, hex);
    free(pk);
    return same;
}

static void test_access_request(Service *sv) {
    MdSigner *s = md_signer_create_nip55l();
    MD_CHECK(s != NULL);
    if (!s) return;
    MD_CHECK(md_signer_get_type(s) == MD_SIGNER_NIP55L);
    MD_CHECK(md_signer_is_ready(s));
    MD_CHECK(has_key(s, sv->hex[0]));
    g_mutex_lock(&fake.mu);
    MD_CHECK(fake.permission_requests == 1);
    MD_CHECK(!g_strcmp0(fake.asked, "get_public_key nip44_encrypt nip44_decrypt "
                                    "sign_event:13 sign_event:22242"));
    MD_CHECK(fake.reason && *fake.reason && strlen(fake.reason) <= 160);
    MD_CHECK(fake.typed > 0);
    g_mutex_unlock(&fake.mu);

    char *event = NULL;
    MD_CHECK(sign(s, sv->hex[0], &event) == MD_SIGNER_OK);
    MD_CHECK(event && strstr(event, "\"id\"") && strstr(event, "\"sig\"") &&
             strstr(event, "nip55l test"));
    free(event);

    /* Switching the signer's default account must not move this session. */
    WITH_FAKE(fake.active = 1);
    event = NULL;
    MD_CHECK(sign(s, sv->hex[0], &event) == MD_SIGNER_OK);
    free(event);
    MD_CHECK(md_signer_check_connection(s) == MD_SIGNER_OK);
    MD_CHECK(has_key(s, sv->hex[0]));
    WITH_FAKE(fake.active = 0);
    md_signer_destroy(s);
}

static void test_selected_account(Service *sv) {
    MdSigner *a = md_signer_create_nip55l_for(sv->hex[0]);
    MdSigner *b = md_signer_create_nip55l_for(sv->hex[1]); /* not the default */
    MD_CHECK(has_key(a, sv->hex[0]) && has_key(b, sv->hex[1]));
    static const char unknown[] =
        "0000000000000000000000000000000000000000000000000000000000000001";
    MD_CHECK(md_signer_create_nip55l_for(unknown) == NULL);
    if (a && b) {
        static const char text[] = "gr\xc3\xbc\xc3\x9f\x65 \"quoted\"\n";
        char *cipher = NULL, *plain = NULL;
        MD_CHECK(md_signer_nip44_encrypt(a, sv->hex[1], text, &cipher) == MD_SIGNER_OK);
        MD_CHECK(cipher && strcmp(cipher, text));
        MD_CHECK(cipher && md_signer_nip44_decrypt(b, sv->hex[0], cipher, &plain) == MD_SIGNER_OK);
        MD_CHECK(plain && !strcmp(plain, text));
        free(cipher); free(plain);
        plain = NULL;
        MD_CHECK(md_signer_nip44_decrypt(b, sv->hex[0], "garbage", &plain) == MD_SIGNER_ERR_CRYPTO);
        MD_CHECK(plain == NULL);
        MD_CHECK(md_signer_nip44_encrypt(a, sv->hex[1], "\xff", &plain) == MD_SIGNER_ERR_INVALID);
    }
    md_signer_destroy(a);
    md_signer_destroy(b);
}

static void test_refusals(Service *sv) {
    static const struct { const char *name; int code; } cases[] = {
        {"ApprovalDenied", MD_SIGNER_ERR_DENIED},
        {"ApprovalTimedOut", MD_SIGNER_ERR_TIMEOUT},
        {"NoApprovalAgent", MD_SIGNER_ERR_CONNECT},
        {"NoKeyConfigured", MD_SIGNER_ERR_NO_KEY},
        {"Internal", MD_SIGNER_ERR_INTERNAL},
    };
    MdSigner *s = md_signer_create_nip55l();
    for (size_t i = 0; s && i < G_N_ELEMENTS(cases); ++i) {
        char *event = NULL;
        WITH_FAKE(fake.fail = cases[i].name);
        MD_CHECK_MSG(sign(s, sv->hex[0], &event) == cases[i].code, cases[i].name);
        MD_CHECK(event == NULL);
        MD_CHECK(md_signer_create_nip55l() == NULL);
    }
    WITH_FAKE(fake.fail = NULL);
    /* A refusal is an answer, not a broken signer. */
    char *event = NULL;
    MD_CHECK(s && sign(s, sv->hex[0], &event) == MD_SIGNER_OK);
    free(event);
    event = NULL;
    WITH_FAKE(fake.sign_with = 1);
    MD_CHECK(s && sign(s, sv->hex[0], &event) != MD_SIGNER_OK);
    MD_CHECK(event == NULL);
    WITH_FAKE(fake.sign_with = -1);
    md_signer_destroy(s);
    s = md_signer_create_nip55l();
    WITH_FAKE(fake.malformed = true);
    MD_CHECK(s && sign(s, sv->hex[0], &event) == MD_SIGNER_ERR_INVALID);
    WITH_FAKE(fake.malformed = false);
    md_signer_destroy(s);
}

static void test_older_service(Service *sv) {
    WITH_FAKE(fake.legacy = true);
    MdSigner *s = md_signer_create_nip55l();
    MD_CHECK(has_key(s, sv->hex[0]));
    char *event = NULL;
    MD_CHECK(s && sign(s, sv->hex[0], &event) == MD_SIGNER_OK);
    free(event);
    md_signer_destroy(s);
    MD_CHECK(md_signer_create_nip55l_for(sv->hex[1]) == NULL);
    WITH_FAKE(fake.legacy = false);
}

/* The deadline only turns a lost event into a named failure. */
static void wait_count(int *count, const char *what) {
    gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&fake.mu);
    while (!*count && g_cond_wait_until(&fake.changed, &fake.mu, deadline)) {}
    MD_CHECK_MSG(*count == 1, what);
    *count = 0;
    g_mutex_unlock(&fake.mu);
}

typedef struct { MdSigner *s; const char *pk; int rc; } Pending;

static gpointer sign_thread(gpointer data) {
    Pending *p = data;
    char *event = NULL;
    p->rc = sign(p->s, p->pk, &event);
    free(event);
    return NULL;
}

static gpointer create_thread(gpointer unused) {
    (void)unused;
    return md_signer_create_nip55l();
}

static void test_shutdown_while_asking(Service *sv) {
    Pending p = {md_signer_create_nip55l(), sv->hex[0], 0};
    MD_CHECK(p.s != NULL);
    if (!p.s) return;
    WITH_FAKE(fake.hold = true);
    GThread *thread = g_thread_new("sign", sign_thread, &p);
    wait_count(&fake.held, "the signing request arrived");
    md_signer_shutdown(p.s);
    wait_count(&fake.disconnected, "shutdown withdrew the prompt before the last reference");
    g_thread_join(thread);
    MD_CHECK(p.rc == MD_SIGNER_ERR_CANCELLED);
    md_signer_destroy(p.s);

    /* Ctrl-C while the first question is still open. Last: it is permanent. */
    thread = g_thread_new("create", create_thread, NULL);
    wait_count(&fake.held, "the access request arrived");
    md_signer_cancel_connect();
    MD_CHECK(g_thread_join(thread) == NULL);
    wait_count(&fake.disconnected, "cancelling withdrew the access request");
}

typedef struct { GSubprocess *daemon; char *dir, *config, *address; } Bus;

static bool bus_start(Bus *bus) {
    bus->dir = g_dir_make_tmp("md-signer-XXXXXX", NULL);
    if (!bus->dir) return false;
    bus->config = g_build_filename(bus->dir, "bus.conf", NULL);
    g_autofree char *config = g_strdup_printf(
        "<busconfig><type>session</type><listen>unix:dir=%s</listen>"
        "<policy context='default'><allow send_destination='*' eavesdrop='true'/>"
        "<allow eavesdrop='true'/><allow own='*'/></policy></busconfig>", bus->dir);
    g_autofree char *option = g_strconcat("--config-file=", bus->config, NULL);
    if (!g_file_set_contents(bus->config, config, -1, NULL)) return false;
    bus->daemon = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL, "dbus-daemon",
                                   option, "--nofork", "--print-address=1", NULL);
    if (!bus->daemon) return false;
    g_autoptr(GDataInputStream) out =
        g_data_input_stream_new(g_subprocess_get_stdout_pipe(bus->daemon));
    bus->address = g_data_input_stream_read_line(out, NULL, NULL, NULL);
    return bus->address && g_setenv("DBUS_SESSION_BUS_ADDRESS", bus->address, TRUE);
}

static void bus_stop(Bus *bus) {
    if (bus->daemon) {
        g_subprocess_force_exit(bus->daemon);
        g_subprocess_wait(bus->daemon, NULL, NULL);
        g_object_unref(bus->daemon);
    }
    if (bus->dir) {
        g_autoptr(GDir) dir = g_dir_open(bus->dir, 0, NULL);
        const char *name;
        while (dir && (name = g_dir_read_name(dir))) {
            g_autofree char *path = g_build_filename(bus->dir, name, NULL);
            g_remove(path);
        }
        g_rmdir(bus->dir);
    }
    g_free(bus->config);
    g_free(bus->address);
    g_free(bus->dir);
}

int main(void) {
    /* A key in the environment is the daemon's business. Signing with it here
     * is how this backend used to bypass the user's signer. */
    g_setenv("NOSTR_SIGNER_SECKEY_HEX", SECRETS[0], TRUE);
    fake.sign_with = -1;
    fake.waiting = g_ptr_array_new_with_free_func(g_object_unref);
    MD_CHECK(!strcmp(md_signer_type_name(MD_SIGNER_NIP55L), "NIP-55L (D-Bus)"));
    md_signer_destroy(NULL);

    Bus bus = {0};
    if (!bus_start(&bus)) {
        MD_CHECK_MSG(false, "cannot start a private dbus-daemon");
        bus_stop(&bus);
        return md_test_report();
    }
    MD_CHECK(md_signer_create_nip55l() == NULL); /* no signer on the bus */

    Service sv = {0};
    bool up = service_start(&sv, bus.address);
    MD_CHECK(up);
    if (up) {
        test_access_request(&sv);
        test_selected_account(&sv);
        test_refusals(&sv);
        test_older_service(&sv);
        MdSigner *s = md_signer_create_nip55l();
        MD_CHECK(s != NULL);
        test_shutdown_while_asking(&sv);
        service_stop(&sv);
        MD_CHECK(s && md_signer_check_connection(s) == MD_SIGNER_ERR_CONNECT);
        md_signer_destroy(s);
    }
    g_ptr_array_unref(fake.waiting);
    g_free(fake.asked);
    g_free(fake.reason);
    bus_stop(&bus);
    return md_test_report();
}
