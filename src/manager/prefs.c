#include "prefs.h"

#include <errno.h>
#include <string.h>

void md_manager_fips_prefs_clear(MdManagerFipsPrefs *prefs) {
    if (!prefs) return;
    g_free(prefs->mode);
    g_strfreev(prefs->stun);
    g_free(prefs->config);
    *prefs = (MdManagerFipsPrefs){0};
}

static void defaults(MdManagerFipsPrefs *out) {
    *out = (MdManagerFipsPrefs){ .mode = g_strdup("daemon"), .stun = g_new0(char *, 1), .config = g_strdup("") };
}

void md_manager_fips_prefs_from_settings(GSettings *settings, MdManagerFipsPrefs *out) {
    *out = (MdManagerFipsPrefs){
        .mode = g_settings_get_string(settings, "fips-mode"),
        .stun = g_settings_get_strv(settings, "fips-stun-servers"),
        .config = g_settings_get_string(settings, "fips-config"),
    };
}

/* A key that is not there is its default. Anything else wrong with it (not
 * text, a broken escape) is an error: a preference the user wrote and that
 * cannot be read must not turn silently into "daemon". */
static gboolean absent(GError **local) {
    if (!*local) return FALSE;
    gboolean gone = g_error_matches(*local, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_KEY_NOT_FOUND) ||
                    g_error_matches(*local, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_GROUP_NOT_FOUND);
    if (gone) g_clear_error(local);
    return gone;
}

static gboolean read_key_file(const char *path, gboolean for_launch, MdManagerFipsPrefs *out, GError **error) {
    defaults(out);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_autoptr(GError) local = NULL;
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &local)) {
        if (g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT)) return TRUE;
        g_propagate_error(error, g_steal_pointer(&local));
        return FALSE;
    }
    g_autofree char *mode = g_key_file_get_string(file, "fips", "mode", &local);
    if (!mode && !absent(&local)) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
    if (mode) g_strstrip(mode);
    /* A launch on the daemon does not even decode the embedded fields.
     * The preferences editor reads them so it can show any storage errors. */
    if (for_launch && (!mode || !strcmp(mode, "daemon"))) return TRUE;
    g_autofree char *config = g_key_file_get_string(file, "fips", "config", &local);
    if (!config && !absent(&local)) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
    g_auto(GStrv) stun = g_key_file_get_string_list(file, "fips", "stun-servers", NULL, &local);
    if (!stun && !absent(&local)) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
    if (mode) { g_free(out->mode); out->mode = g_steal_pointer(&mode); }
    if (config) { g_free(out->config); out->config = g_steal_pointer(&config); }
    if (stun) {
        g_strfreev(out->stun);
        out->stun = g_steal_pointer(&stun);
        for (char **s = out->stun; *s; ++s) g_strstrip(*s);
    }
    return TRUE;
}

gboolean md_manager_fips_prefs_from_key_file(const char *path, MdManagerFipsPrefs *out, GError **error) {
    return read_key_file(path, FALSE, out, error);
}

static GSettings *open_settings(gboolean native) {
    if (!native) return NULL;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source
        ? g_settings_schema_source_lookup(source, MD_MANAGER_SETTINGS_SCHEMA, TRUE) : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

static gboolean load_from(gboolean native, const char *key_file_path, gboolean for_launch,
                          MdManagerFipsPrefs *out, GError **error) {
    g_autoptr(GSettings) settings = open_settings(native);
    if (settings) {
        md_manager_fips_prefs_from_settings(settings, out);
        return TRUE;
    }
    if (native) {
        static gsize told;
        if (g_once_init_enter(&told)) {
            g_message("settings schema %s is not installed; reading preferences from %s",
                      MD_MANAGER_SETTINGS_SCHEMA, key_file_path);
            g_once_init_leave(&told, 1);
        }
    }
    g_autoptr(GError) local = NULL;
    if (read_key_file(key_file_path, for_launch, out, &local)) return TRUE;
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "The FIPS preferences in %s cannot be read: %s", key_file_path, local->message);
    return FALSE;
}

gboolean md_manager_fips_prefs_load_from(gboolean native, const char *path, MdManagerFipsPrefs *out, GError **error) {
    return load_from(native, path, FALSE, out, error);
}

#ifdef MD_STORAGE_NATIVE
#define NATIVE_PREFS TRUE
#else
#define NATIVE_PREFS FALSE
#endif

static char *prefs_path(void) {
    return g_build_filename(g_get_user_config_dir(), "metadesk", "manager.ini", NULL);
}

gboolean md_manager_fips_prefs_load(MdManagerFipsPrefs *out, GError **error) {
    g_autofree char *path = prefs_path();
    return load_from(NATIVE_PREFS, path, FALSE, out, error);
}

gboolean md_manager_fips_prefs_apply_stored_from(gboolean native, const char *path, MdManagedLaunch *launch,
                                                GError **error) {
    MdManagerFipsPrefs prefs = {0};
    gboolean ok = (*launch->route || load_from(native, path, TRUE, &prefs, error)) &&
        md_manager_fips_prefs_apply(&prefs, launch, error);
    md_manager_fips_prefs_clear(&prefs);
    return ok;
}

gboolean md_manager_fips_prefs_apply_stored(MdManagedLaunch *launch, GError **error) {
    g_autofree char *path = prefs_path();
    return md_manager_fips_prefs_apply_stored_from(NATIVE_PREFS, path, launch, error);
}

gboolean md_manager_fips_prefs_save_to(gboolean native, const char *path, const MdManagerFipsPrefs *prefs,
                                      GError **error) {
    MdManagedLaunch launch = {0};
    if (!md_manager_fips_prefs_apply(prefs, &launch, error)) return FALSE;
    const char *config = prefs->config ? prefs->config : "";
    const char *const empty[] = {NULL};
    const char *const *stun = prefs->stun ? (const char *const *)prefs->stun : empty;
    g_autoptr(GSettings) settings = open_settings(native);
    if (settings) {
        g_settings_delay(settings);
        if (g_settings_set_string(settings, "fips-mode", prefs->mode) &&
            g_settings_set_strv(settings, "fips-stun-servers", stun) &&
            g_settings_set_string(settings, "fips-config", config)) {
            g_settings_apply(settings);
            return TRUE;
        }
        g_settings_revert(settings);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "The FIPS preferences are not writable.");
        return FALSE;
    }

    g_autoptr(GKeyFile) file = g_key_file_new();
    g_autoptr(GError) local = NULL;
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS, &local) &&
        !g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                    "The FIPS preferences in %s cannot be read: %s", path, local->message);
        return FALSE;
    }
    g_autofree char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        int saved = errno;
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                    "Could not create %s: %s", dir, g_strerror(saved));
        return FALSE;
    }
    g_key_file_set_string(file, "fips", "mode", prefs->mode);
    g_key_file_set_string_list(file, "fips", "stun-servers", stun, prefs->stun ? g_strv_length(prefs->stun) : 0);
    g_key_file_set_string(file, "fips", "config", config);
    return g_key_file_save_to_file(file, path, error);
}

gboolean md_manager_fips_prefs_save(const MdManagerFipsPrefs *prefs, GError **error) {
    g_autofree char *path = prefs_path();
    return md_manager_fips_prefs_save_to(NATIVE_PREFS, path, prefs, error);
}

gboolean md_manager_fips_prefs_apply(const MdManagerFipsPrefs *prefs, MdManagedLaunch *launch, GError **error) {
    const char *why = md_managed_launch_apply_fips(launch, prefs->mode,
        (const char *const *)prefs->stun, prefs->config);
    if (!why) return TRUE;
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "The FIPS preferences cannot be used: %s.", why);
    return FALSE;
}
