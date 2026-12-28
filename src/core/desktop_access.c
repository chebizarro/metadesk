#include "desktop_access.h"
#include "session.h"
#define MD_LOG_TAG "desktop-access"
#include "log.h"
#include <string.h>

/* A repeated activation with an unchanged status is not news to operators. */
#define REPEAT_LEVEL(d) ((d)->repeat ? MD_LOG_DEBUG : MD_LOG_INFO)

static bool same_status(MdDesktopAccessStatus a, MdDesktopAccessStatus b) {
    return a.state && b.state && !strcmp(a.state, b.state) && !strcmp(a.reason, b.reason) &&
        a.restart_may_be_needed == b.restart_may_be_needed;
}

cJSON *md_desktop_access_json(MdDesktopAccessStatus status) {
    if (!status.state) return NULL;
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "state", status.state);
    cJSON_AddStringToObject(json, "reason", status.reason);
    cJSON_AddBoolToObject(json, "restart_may_be_needed", status.restart_may_be_needed);
    return json;
}

#ifdef __linux__
#include <gio/gio.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

#define MARKER "desktop-access.restore"
#define KEY "toolkit-accessibility"
#define BUS "org.a11y.Bus"
#define IFACE "org.a11y.Status"
#define TIMEOUT_MS 1500

static GSettings *toolkit_settings(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    if (!source) return NULL;
    GSettingsSchema *schema = g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE);
    if (!schema) return NULL;
    GSettings *settings = g_settings_schema_has_key(schema, KEY) ?
        g_settings_new_full(schema, NULL, NULL) : NULL;
    g_settings_schema_unref(schema);
    return settings;
}

static GVariant *properties(GDBusConnection *bus, const char *method, GVariant *args,
                            const GVariantType *type) {
    g_autoptr(GError) error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, BUS, "/org/a11y/bus",
        "org.freedesktop.DBus.Properties", method, args, type, G_DBUS_CALL_FLAGS_NONE,
        TIMEOUT_MS, NULL, &error);
    if (!reply) MD_LOG_W("desktop accessibility: %s: %s", method, error->message);
    return reply;
}

static bool read_status(GDBusConnection *bus, gboolean *enabled, gboolean *reader) {
    g_autoptr(GVariant) reply = properties(bus, "GetAll", g_variant_new("(s)", IFACE),
                                          G_VARIANT_TYPE("(a{sv})"));
    if (!reply) return false;
    g_autoptr(GVariant) fields = g_variant_get_child_value(reply, 0);
    return g_variant_lookup(fields, "IsEnabled", "b", enabled) &&
           g_variant_lookup(fields, "ScreenReaderEnabled", "b", reader);
}

static bool set_enabled(GDBusConnection *bus, gboolean value) {
    g_autoptr(GVariant) reply = properties(bus, "Set", g_variant_new("(ssv)",
        IFACE, "IsEnabled", g_variant_new_boolean(value)), G_VARIANT_TYPE_UNIT);
    gboolean enabled, reader;
    return reply && read_status(bus, &enabled, &reader) && enabled == value;
}

static char *bus_id(GDBusConnection *bus) {
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetId", NULL,
        G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, TIMEOUT_MS, NULL, NULL);
    char *id = NULL;
    if (reply) g_variant_get(reply, "(s)", &id);
    return id;
}

static GDBusConnection *session_bus(void) {
    /* Never autolaunch an unrelated bus in a headless/user-service context. */
    const char *address = g_getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!address || !*address || strstr(address, "autolaunch:")) return NULL;
    g_autoptr(GError) error = NULL;
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    if (!bus) MD_LOG_W("desktop accessibility: session bus: %s", error->message);
    return bus;
}

static void unlock_state(MdDesktopAccess *d) {
    if (d->lock >= 0) close(d->lock);
    if (d->dir >= 0) close(d->dir);
    d->dir = d->lock = -1;
}

static char *state_path(void) {
    const char *base = g_get_user_state_dir();
    return g_path_is_absolute(base) ? g_build_filename(base, "metadesk", NULL) : NULL;
}

static bool lock_state(MdDesktopAccess *d, const char *path, bool create) {
    if (!path || (create && g_mkdir_with_parents(path, 0700))) return false;
    d->dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (d->dir >= 0 && !fstat(d->dir, &st) && st.st_uid == geteuid() && !(st.st_mode & 077)) {
        d->lock = openat(d->dir, "desktop-access.lock",
                         O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        if (d->lock >= 0 && !fstat(d->lock, &st) && S_ISREG(st.st_mode) &&
            st.st_uid == geteuid() && (st.st_mode & 0777) == 0600 && st.st_nlink == 1 &&
            !flock(d->lock, LOCK_EX | LOCK_NB)) {
            struct stat named;
            if (!fstatat(d->dir, "desktop-access.lock", &named, AT_SYMLINK_NOFOLLOW) &&
                named.st_dev == st.st_dev && named.st_ino == st.st_ino) return true;
        }
    }
    unlock_state(d);
    return false;
}

/* Durable, owner-only write-ahead marker. The directory lock is held through
 * the whole lease. A launcher without the GNOME schema affects only this bus;
 * never apply that lease to a different login's bus. */
static bool restore(MdDesktopAccess *d, GDBusConnection *bus, GSettings *settings) {
    char token[64] = {0};
    struct stat st;
    int fd = openat(d->dir, MARKER, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT;
    bool safe = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        (st.st_mode & 0777) == 0600 && st.st_nlink == 1;
    ssize_t n = safe ? read(fd, token, sizeof(token) - 1) : -1;
    close(fd);
    if (n < 1 || n >= (ssize_t)sizeof(token) - 1 ||
        memchr(token, 0, (size_t)n) || !bus) return false;

    bool persistent = !strcmp(token, "unset") || !strcmp(token, "false");
    bool same_bus = true;
    if (!persistent) {
        if (!g_str_has_prefix(token, "bus:") || strlen(token + 4) != 32) return false;
        g_autofree char *id = bus_id(bus);
        if (!id) return false;
        same_bus = !strcmp(token + 4, id);
    }
    if (same_bus) {
        gboolean enabled, reader;
        if (!read_status(bus, &enabled, &reader)) return false;
        if (reader) {
            md_log_emit(REPEAT_LEVEL(d), MD_LOG_TAG, "desktop accessibility: left enabled for the active screen reader");
        } else {
            if (persistent && (!settings || !g_settings_is_writable(settings, KEY))) return false;
            if (enabled && !set_enabled(bus, FALSE)) return false;
            if (persistent) {
                if (!strcmp(token, "unset")) g_settings_reset(settings, KEY);
                else if (!g_settings_set_boolean(settings, KEY, FALSE)) return false;
                g_settings_sync();
                if (g_settings_get_boolean(settings, KEY)) return false;
            }
            md_log_emit(REPEAT_LEVEL(d), MD_LOG_TAG, "desktop accessibility: restored previous off state");
        }
    }
    return !unlinkat(d->dir, MARKER, 0) && !fsync(d->dir);
}

static bool recovery_pending(MdDesktopAccess *d);

static MdDesktopAccessStatus start(MdDesktopAccess *d) {
    g_autoptr(GDBusConnection) bus = session_bus();
    gboolean enabled, reader;
    if (!bus || !read_status(bus, &enabled, &reader))
        return (MdDesktopAccessStatus){"unavailable", "Cannot read org.a11y.Status on the desktop session bus", false};
    if (enabled || reader) {
        if (d->automatic && recovery_pending(d))
            return (MdDesktopAccessStatus){"unavailable", "Accessibility is on, but its recovery marker is pending or owned by another host", false};
        /* A failed startup reconciliation may have succeeded this time. */
        if (!read_status(bus, &enabled, &reader))
            return (MdDesktopAccessStatus){"unavailable", "Cannot verify desktop accessibility state", false};
        if (enabled || reader)
            return (MdDesktopAccessStatus){"already_enabled", "Desktop accessibility was already enabled", false};
    }
    if (!d->automatic)
        return (MdDesktopAccessStatus){"disabled", "Desktop accessibility is off; automatic enablement is disabled", false};

    g_autofree char *path = state_path();
    if (!lock_state(d, path, true))
        return (MdDesktopAccessStatus){"unavailable", "Cannot acquire private accessibility recovery state (another host may own it)", false};
    g_autoptr(GSettings) settings = toolkit_settings();
    if (!restore(d, bus, settings) || !read_status(bus, &enabled, &reader)) {
        unlock_state(d);
        return (MdDesktopAccessStatus){"unavailable", "Could not reconcile prior accessibility state", false};
    }
    if (enabled || reader) {
        unlock_state(d);
        return (MdDesktopAccessStatus){"already_enabled", "Desktop accessibility was already enabled", false};
    }
    g_autofree char *token = NULL;
    if (settings) {
        if (g_settings_is_writable(settings, KEY) && !g_settings_get_boolean(settings, KEY)) {
            g_autoptr(GVariant) user = g_settings_get_user_value(settings, KEY);
            token = g_strdup(user ? "false" : "unset");
        }
    } else {
        g_autofree char *id = bus_id(bus);
        if (id) token = g_strdup_printf("bus:%s", id);
    }
    g_autofree char *marker = g_build_filename(path, MARKER, NULL);
    if (!token || !g_file_set_contents_full(marker, token, -1,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL)) {
        unlock_state(d);
        return (MdDesktopAccessStatus){"unavailable", "Cannot record restorable desktop accessibility state (settings may be locked)", false};
    }
    if (!set_enabled(bus, TRUE)) {
        if (!restore(d, bus, settings))
            MD_LOG_W("desktop accessibility: enablement could not be confirmed; recovery marker retained");
        unlock_state(d);
        return (MdDesktopAccessStatus){"unavailable", "AT-SPI launcher did not confirm enablement", false};
    }
    return (MdDesktopAccessStatus){"enabled_by_host", "Desktop accessibility enabled by host", true};
}

static bool recovery_pending(MdDesktopAccess *d) {
    g_autofree char *path = state_path();
    if (!path) return false;
    g_autofree char *marker = g_build_filename(path, MARKER, NULL);
    if (!g_file_test(marker, G_FILE_TEST_EXISTS | G_FILE_TEST_IS_SYMLINK)) return false;
    if (!lock_state(d, path, false)) return true;
    g_autoptr(GDBusConnection) bus = session_bus();
    g_autoptr(GSettings) settings = toolkit_settings();
    bool ok = restore(d, bus, settings);
    unlock_state(d);
    return !ok;
}

#elif defined(__APPLE__)
#include "macos_permissions.h"
static MdDesktopAccessStatus start(MdDesktopAccess *d) {
    (void)d;
    if (md_macos_accessibility_allowed())
        return (MdDesktopAccessStatus){"already_enabled", "macOS Accessibility permission granted", false};
    /* macOS 27 names the list Device Control and Data Access. */
    return md_macos_major_version() >= 27 ?
        (MdDesktopAccessStatus){"unavailable", "Grant Accessibility permission in System Settings > "
            "Privacy & Security > Device Control and Data Access; the host cannot grant it", false} :
        (MdDesktopAccessStatus){"unavailable", "Grant Accessibility permission in System Settings > "
            "Privacy & Security > Accessibility; the host cannot grant it", false};
}
#else
static MdDesktopAccessStatus start(MdDesktopAccess *d) {
    (void)d;
    return (MdDesktopAccessStatus){"not_required", "Windows UI Automation does not require an accessibility switch", false};
}
#endif

void md_desktop_access_init(MdDesktopAccess *d, bool automatic) {
    *d = (MdDesktopAccess){.automatic = automatic, .dir = -1, .lock = -1,
        .grace_ms = MD_DESKTOP_ACCESS_GRACE_MS, .status = {"idle", "No active agent session", false}};
#ifdef __linux__
    if (automatic && recovery_pending(d)) {
        d->status = (MdDesktopAccessStatus){"unavailable", "Accessibility recovery pending or owned by another host", false};
        MD_LOG_W("desktop accessibility: %s", d->status.reason);
    }
#endif
}

int md_desktop_access_group_init(MdDesktopAccessGroup *group, bool automatic) {
    if (pthread_mutex_init(&group->mu, NULL) != 0) return -1;
    group->users = 0;
    md_desktop_access_init(&group->backend, automatic);
    return 0;
}

void md_desktop_access_group_attach(MdDesktopAccessGroup *group, MdDesktopAccess *scope) {
    *scope = (MdDesktopAccess){ .group = group, .status = group->backend.status,
                                .grace_ms = MD_DESKTOP_ACCESS_GRACE_MS };
}

void md_desktop_access_group_destroy(MdDesktopAccessGroup *group) {
    md_desktop_access_update(&group->backend, 0);
    pthread_mutex_destroy(&group->mu);
}

void md_desktop_access_update(MdDesktopAccess *d, uint32_t grants) {
    bool agent = (grants & MD_CAP_AGENT) != 0;
    if (!agent) d->grace_until_ms = 0;
    if (agent == d->active) return;
    d->active = agent;
    if (d->group) {
        MdDesktopAccessGroup *group = d->group;
        pthread_mutex_lock(&group->mu);
        if (agent) group->users++;
        else group->users--;
        md_desktop_access_update(&group->backend, group->users ? MD_CAP_AGENT : 0);
        d->status = agent || !group->users ? group->backend.status :
            (MdDesktopAccessStatus){"idle", "No active agent session", false};
        pthread_mutex_unlock(&group->mu);
        return;
    }
    if (agent) {
        d->repeat = false; /* reconciliation inside start() is always reported */
        d->status = start(d);
        d->repeat = same_status(d->status, d->reported);
        d->reported = d->status;
        md_log_emit(REPEAT_LEVEL(d), MD_LOG_TAG, "desktop accessibility: %s: %s%s", d->status.state,
                    d->status.reason,
                    d->status.restart_may_be_needed ? "; apps started earlier may need a restart" : "");
        return;
    }
    d->status = (MdDesktopAccessStatus){"idle", "No active agent session", false};
#ifdef __linux__
    if (d->lock >= 0) {
        g_autoptr(GDBusConnection) bus = session_bus();
        g_autoptr(GSettings) settings = toolkit_settings();
        if (!restore(d, bus, settings)) {
            d->status = d->reported = (MdDesktopAccessStatus){"unavailable", "Could not restore desktop accessibility; recovery marker retained", false};
            MD_LOG_W("desktop accessibility: %s", d->status.reason);
        }
        unlock_state(d);
    }
#endif
}

void md_desktop_access_hold(MdDesktopAccess *d, bool busy, MdDesktopHold event, int64_t now_ms) {
    if (event == MD_DESKTOP_HOLD_ACTIVITY && d->grace_ms)
        d->grace_until_ms = now_ms + d->grace_ms;
    if (event == MD_DESKTOP_HOLD_END_GRACE || now_ms >= d->grace_until_ms)
        d->grace_until_ms = 0;
    md_desktop_access_update(d, busy || d->grace_until_ms ? MD_CAP_AGENT : 0);
}

int64_t md_desktop_access_grace_left(const MdDesktopAccess *d, int64_t now_ms) {
    if (!d->grace_until_ms) return -1;
    return d->grace_until_ms > now_ms ? d->grace_until_ms - now_ms : 0;
}
