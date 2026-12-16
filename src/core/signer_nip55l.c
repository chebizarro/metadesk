/*
 * metadesk — signer_nip55l.c
 * NIP-55L signer backend: a client of the session's org.nostr.Signer service
 * (Grotto and compatible daemons).
 *
 * The daemon keeps the key and asks the user. Metadesk must therefore only
 * ever talk to it over D-Bus: nostrc's nostr_nip55l_* functions look like a
 * client but are the daemon's own core, which reads the key from the keyring
 * and signs in this process without any approval.
 *
 * Connection: one private bus connection per signer, so that destroying or
 * cancelling it withdraws a prompt that is still open and nothing is changed
 * on a connection shared with GTK or AT-SPI.
 *
 * Identity: the key is chosen once, when the signer is created, and its npub
 * is sent as the selector of every later call. The service guarantees that an
 * explicit selector never falls back to another key.
 */
#include "signer.h"

#include <gio/gio.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>

#include <stdlib.h>
#include <string.h>
#include "log.h"
#define MD_LOG_TAG "signer"
#include "platform.h"

#define SIGNER_NAME  "org.nostr.Signer"
#define SIGNER_PATH  "/org/nostr/signer"
#define SIGNER_IFACE "org.nostr.Signer"
#define SIGNER_ERROR SIGNER_IFACE ".Error."

/* The service expires an unanswered prompt after 300 s; its own error is more
 * useful than a client-side timeout, so wait slightly longer than that. */
enum { APPROVAL_TIMEOUT_MS = 310 * 1000, LIVENESS_TIMEOUT_MS = 30 * 1000 };

typedef struct {
    GDBusConnection *bus;
    GCancellable    *cancel;
    char            *npub;       /* selector sent with every call */
    char             pk_hex[65];
} Nip55lState;

/* Interrupts creation, when there is no MdSigner to shut down yet. */
static GCancellable *connect_cancellable(void) {
    static gsize once;
    if (g_once_init_enter(&once))
        g_once_init_leave(&once, (gsize)g_cancellable_new());
    return (GCancellable *)once;
}

void md_signer_cancel_connect(void) {
    g_cancellable_cancel(connect_cancellable());
}

static int error_code(const GError *error, int fallback) {
    static const struct { const char *name; int code; } errors[] = {
        {SIGNER_ERROR "ApprovalDenied",   MD_SIGNER_ERR_DENIED},
        {SIGNER_ERROR "ApprovalTimedOut", MD_SIGNER_ERR_TIMEOUT},
        {SIGNER_ERROR "NoApprovalAgent",  MD_SIGNER_ERR_CONNECT},
        {SIGNER_ERROR "IdentityChanged",  MD_SIGNER_ERR_KEY_CHANGED},
        {SIGNER_ERROR "NoKeyConfigured",  MD_SIGNER_ERR_NO_KEY},
        {SIGNER_ERROR "RateLimited",      MD_SIGNER_ERR_DENIED},
        {SIGNER_ERROR "InvalidInput",     MD_SIGNER_ERR_INVALID},
    };
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return MD_SIGNER_ERR_CANCELLED;
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_TIMEOUT))
        return MD_SIGNER_ERR_TIMEOUT;
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT) ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA))
        return MD_SIGNER_ERR_INVALID; /* it answered, but not per contract */
    g_autofree char *remote = g_dbus_error_get_remote_error(error);
    if (!remote || (error->domain == G_DBUS_ERROR &&
                    !g_str_has_prefix(remote, SIGNER_ERROR)))
        return MD_SIGNER_ERR_CONNECT; /* bus or service gone */
    for (size_t i = 0; i < G_N_ELEMENTS(errors); ++i)
        if (!strcmp(remote, errors[i].name)) return errors[i].code;
    return fallback;
}

/* What the user can do about it. Never includes event or message content. */
static void log_failure(const char *method, const GError *error, int code) {
    g_autofree char *remote = g_dbus_error_get_remote_error(error);
    const char *hint = "";
    if (code == MD_SIGNER_ERR_CANCELLED) return;
    if (g_strcmp0(remote, SIGNER_ERROR "NoApprovalAgent") == 0)
        hint = ": open your signer app so that it can ask you, then try again";
    else if (g_strcmp0(remote, SIGNER_ERROR "RateLimited") == 0)
        hint = ": the signer is refusing requests for now, try again shortly";
    else if (code == MD_SIGNER_ERR_DENIED)
        hint = ": refused in the signer app; check its permissions for metadesk";
    else if (code == MD_SIGNER_ERR_TIMEOUT)
        hint = ": the request was not answered in the signer app";
    else if (code == MD_SIGNER_ERR_NO_KEY)
        hint = ": the signer does not have this key";
    MD_LOG_W("NIP-55L %s failed (%s)%s", method,
             remote ? remote : error->message, hint);
}

/* Takes ownership of a floating `args`. */
static GVariant *call(GDBusConnection *bus, GCancellable *cancel,
                      const char *method, GVariant *args,
                      const GVariantType *type, GError **error) {
    /* Distinguishes "no signer app" and "not answered" from a refusal. It is
     * per connection on the service side, so repeat it: the service may have
     * restarted. Older ones do not know it, which is fine (no reply wanted). */
    g_dbus_connection_call(bus, SIGNER_NAME, SIGNER_PATH, SIGNER_IFACE,
        "EnableTypedApprovalErrors", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1,
        NULL, NULL, NULL);
    return g_dbus_connection_call_sync(bus, SIGNER_NAME, SIGNER_PATH,
        SIGNER_IFACE, method, args, type, G_DBUS_CALL_FLAGS_NONE,
        APPROVAL_TIMEOUT_MS, cancel, error);
}

static int string_call(MdSigner *s, const char *method, GVariant *args,
                       int fallback, char **out) {
    Nip55lState *state = s->backend;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = call(state->bus, state->cancel, method, args,
                                     G_VARIANT_TYPE("(s)"), &error);
    if (!reply) {
        int code = error_code(error, fallback);
        log_failure(method, error, code);
        return code;
    }
    const char *value = NULL;
    g_variant_get(reply, "(&s)", &value);
    *out = strdup(value);
    return *out ? MD_SIGNER_OK : MD_SIGNER_ERR_INTERNAL;
}

/* D-Bus strings must be UTF-8; GLib would abort the message otherwise. */
static bool text_ok(const char *text) {
    return text && g_utf8_validate(text, -1, NULL);
}

static int nip55l_get_pubkey(MdSigner *s, char **out) {
    Nip55lState *state = s->backend;
    /* The key is fixed; only the service can go away. GetPublicKey is the
     * wrong check: it needs approval and reports the *default* identity. */
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(state->bus,
        SIGNER_NAME, SIGNER_PATH, "org.freedesktop.DBus.Peer", "Ping", NULL,
        NULL, G_DBUS_CALL_FLAGS_NONE, LIVENESS_TIMEOUT_MS, state->cancel, &error);
    if (!reply) {
        int code = error_code(error, MD_SIGNER_ERR_CONNECT);
        log_failure("Ping", error, code);
        return code;
    }
    *out = strdup(state->pk_hex);
    return *out ? MD_SIGNER_OK : MD_SIGNER_ERR_INTERNAL;
}

static int nip55l_sign_event(MdSigner *s, const char *event_json, char **out) {
    if (!text_ok(event_json)) return MD_SIGNER_ERR_INVALID;
    Nip55lState *state = s->backend;
    return string_call(s, "SignEvent",
        g_variant_new("(sss)", event_json, state->npub, "metadesk"),
        MD_SIGNER_ERR_INTERNAL, out);
}

static int nip55l_nip44(MdSigner *s, const char *method, const char *peer,
                        const char *text, char **out) {
    if (!text_ok(peer) || !text_ok(text)) return MD_SIGNER_ERR_INVALID;
    Nip55lState *state = s->backend;
    return string_call(s, method, g_variant_new("(sss)", text, peer, state->npub),
                       MD_SIGNER_ERR_CRYPTO, out);
}

static int nip55l_encrypt(MdSigner *s, const char *peer, const char *text, char **out) {
    return nip55l_nip44(s, "NIP44Encrypt", peer, text, out);
}

static int nip55l_decrypt(MdSigner *s, const char *peer, const char *text, char **out) {
    return nip55l_nip44(s, "NIP44Decrypt", peer, text, out);
}

static void nip55l_cancel(MdSigner *s) {
    Nip55lState *state = s->backend;
    g_cancellable_cancel(state->cancel);
    /* Cancelling only stops our wait. Closing withdraws the open prompt, even
     * while other references keep this signer alive. */
    g_dbus_connection_close(state->bus, NULL, NULL, NULL);
}

static void state_free(Nip55lState *state) {
    if (!state) return;
    if (state->bus) g_dbus_connection_close_sync(state->bus, NULL, NULL);
    g_clear_object(&state->bus);
    g_clear_object(&state->cancel);
    g_free(state->npub);
    g_free(state);
}

static void nip55l_destroy(MdSigner *s) {
    state_free(s->backend);
    s->backend = NULL;
}

static const MdSignerOps nip55l_ops = {
    .get_pubkey    = nip55l_get_pubkey,
    .sign_event    = nip55l_sign_event,
    .nip44_encrypt = nip55l_encrypt,
    .nip44_decrypt = nip55l_decrypt,
    .destroy       = nip55l_destroy,
    .cancel        = nip55l_cancel,
};

static void add_permission(GVariantBuilder *list, const char *type, int kind) {
    g_variant_builder_open(list, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(list, "{sv}", "type", g_variant_new_string(type));
    if (kind >= 0)
        g_variant_builder_add(list, "{sv}", "kind", g_variant_new_uint32((guint32)kind));
    g_variant_builder_close(list);
}

/* One question covering what every session needs, instead of one per message:
 * sealed DMs in both directions and relay authentication. Anything else
 * metadesk signs (access lists, saved settings) asks when it happens. */
static char *request_identity(GDBusConnection *bus, GCancellable *cancel,
                              const char *selector, GError **error) {
    GVariantBuilder permissions, context;
    g_variant_builder_init(&permissions, G_VARIANT_TYPE("aa{sv}"));
    add_permission(&permissions, "get_public_key", -1);
    add_permission(&permissions, "nip44_encrypt", -1);
    add_permission(&permissions, "nip44_decrypt", -1);
    add_permission(&permissions, "sign_event", 13);    /* NIP-59 seal  */
    add_permission(&permissions, "sign_event", 22242); /* NIP-42 AUTH  */
    g_variant_builder_init(&context, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&context, "{sv}", "identity", g_variant_new_string(selector));
    g_variant_builder_add(&context, "{sv}", "app_id", g_variant_new_string("metadesk"));
    g_variant_builder_add(&context, "{sv}", "reason",
        g_variant_new_string("Start and accept remote desktop sessions"));

    char *identity = NULL;
    g_autoptr(GVariant) reply = call(bus, cancel, "RequestPermissions",
        g_variant_new("(aa{sv}a{sv})", &permissions, &context),
        G_VARIANT_TYPE("(a{sv})"), error);
    if (reply) {
        g_autoptr(GVariant) result = g_variant_get_child_value(reply, 0);
        g_autoptr(GVariant) denied = g_variant_lookup_value(result, "denied", NULL);
        if (denied && g_variant_is_container(denied) && g_variant_n_children(denied))
            MD_LOG_W("NIP-55L: the signer app blocks some of metadesk's permissions");
        if (!g_variant_lookup(result, "identity", "s", &identity))
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                "the signer did not name a key");
        return identity;
    }
    if (!g_error_matches(*error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
        return NULL;

    /* Service older than RequestPermissions: it asks per request instead. */
    g_clear_error(error);
    reply = call(bus, cancel, "GetPublicKey", NULL, G_VARIANT_TYPE("(s)"), error);
    if (reply) g_variant_get(reply, "(s)", &identity);
    return identity;
}

MdSigner *md_signer_create_nip55l_for(const char *pubkey_hex) {
    GCancellable *cancel = connect_cancellable();
    g_autoptr(GError) error = NULL;
    g_autofree char *address =
        g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancel, &error);
    g_autoptr(GDBusConnection) bus = address ?
        g_dbus_connection_new_for_address_sync(address,
            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, cancel, &error) : NULL;
    if (!bus) {
        MD_LOG_I("NIP-55L D-Bus signer not available: no session bus (%s)", error->message);
        return NULL;
    }
    Nip55lState *state = g_new0(Nip55lState, 1);
    state->bus = g_steal_pointer(&bus);
    state->cancel = g_object_ref(cancel); /* until creation is complete */

    MD_LOG_I("NIP-55L: asking the signer app for access; approve metadesk there if it asks");
    state->npub = request_identity(state->bus, cancel, pubkey_hex ? pubkey_hex : "", &error);
    if (!state->npub) {
        if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
            g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
            MD_LOG_I("NIP-55L D-Bus signer not available: no signer app is installed");
        else if (!pubkey_hex && error_code(error, 0) == MD_SIGNER_ERR_NO_KEY)
            MD_LOG_W("NIP-55L: your signer app has no default account. Choose one there, or "
                     "bind one with: metadesk-host account add nip55l PUBKEY, then "
                     "metadesk-host account bind-role client nip55l PUBKEY (and no signer option)");
        else
            log_failure("access request", error, error_code(error, MD_SIGNER_ERR_INTERNAL));
        state_free(state);
        return NULL;
    }
    uint8_t pk[32];
    char *hex = nostr_nip19_decode_npub(state->npub, pk) == 0 ?
                nostr_bin2hex(pk, sizeof(pk)) : NULL;
    bool usable = hex && strlen(hex) == 64 && (!pubkey_hex || !strcmp(pubkey_hex, hex));
    if (usable) g_strlcpy(state->pk_hex, hex, sizeof(state->pk_hex));
    else MD_LOG_W("NIP-55L: the signer answered with %s",
                  hex ? "a different key than the selected account" : "an invalid key");
    free(hex);
    MdSigner *s = usable ? md_signer_create_custom(MD_SIGNER_NIP55L, &nip55l_ops, state) : NULL;
    if (!s) { state_free(state); return NULL; }
    if (md_signer_check_connection(s) != MD_SIGNER_OK || /* pins the key */
        g_cancellable_is_cancelled(cancel)) {
        md_signer_destroy(s);
        return NULL;
    }
    g_object_unref(state->cancel);
    state->cancel = g_cancellable_new();
    MD_LOG_I("NIP-55L D-Bus backend ready (pk=%.8s...)", state->pk_hex);
    return s;
}
