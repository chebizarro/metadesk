#include "prefs.h"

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

gboolean md_manager_fips_prefs_from_key_file(const char *path, MdManagerFipsPrefs *out, GError **error) {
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
    g_autofree char *config = g_key_file_get_string(file, "fips", "config", &local);
    if (!config && !absent(&local)) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
    g_auto(GStrv) stun = g_key_file_get_string_list(file, "fips", "stun-servers", NULL, &local);
    if (!stun && !absent(&local)) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
    if (mode) { g_free(out->mode); out->mode = g_strstrip(g_steal_pointer(&mode)); }
    if (config) { g_free(out->config); out->config = g_strstrip(g_steal_pointer(&config)); }
    if (stun) {
        g_strfreev(out->stun);
        out->stun = g_steal_pointer(&stun);
        for (char **s = out->stun; *s; ++s) g_strstrip(*s);
    }
    return TRUE;
}

gboolean md_manager_fips_prefs_load_from(gboolean native, const char *key_file_path, MdManagerFipsPrefs *out,
                                         GError **error) {
    if (native) {
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema = source
            ? g_settings_schema_source_lookup(source, MD_MANAGER_SETTINGS_SCHEMA, TRUE) : NULL;
        if (schema) {
            g_autoptr(GSettings) settings = g_settings_new(MD_MANAGER_SETTINGS_SCHEMA);
            md_manager_fips_prefs_from_settings(settings, out);
            return TRUE;
        }
        static gsize told;
        if (g_once_init_enter(&told)) {
            g_message("settings schema %s is not installed; reading preferences from %s",
                      MD_MANAGER_SETTINGS_SCHEMA, key_file_path);
            g_once_init_leave(&told, 1);
        }
    }
    g_autoptr(GError) local = NULL;
    if (md_manager_fips_prefs_from_key_file(key_file_path, out, &local)) return TRUE;
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "The FIPS preferences in %s cannot be read: %s", key_file_path, local->message);
    return FALSE;
}

gboolean md_manager_fips_prefs_load(MdManagerFipsPrefs *out, GError **error) {
    g_autofree char *path = g_build_filename(g_get_user_config_dir(), "metadesk", "manager.ini", NULL);
#ifdef MD_STORAGE_NATIVE
    return md_manager_fips_prefs_load_from(TRUE, path, out, error);
#else
    return md_manager_fips_prefs_load_from(FALSE, path, out, error);
#endif
}

static void launch_fips_reset(MdManagedLaunch *launch) {
    memset(launch->fips_mode, 0, sizeof(launch->fips_mode));
    memset(launch->fips_stun, 0, sizeof(launch->fips_stun));
    memset(launch->fips_config, 0, sizeof(launch->fips_config));
    launch->fips_stun_count = 0;
}

gboolean md_manager_fips_prefs_apply(const MdManagerFipsPrefs *prefs, MdManagedLaunch *launch, GError **error) {
    launch_fips_reset(launch);
    if (*launch->route) return TRUE;
    const char *why = NULL;
    gboolean daemon = !g_strcmp0(prefs->mode, "daemon");
    gboolean embeds = !g_strcmp0(prefs->mode, "embedded") || !g_strcmp0(prefs->mode, "auto");
    /* The mode first. STUN servers and the file only configure the embedded
     * node: kept for later they are not looked at, so nothing about them can
     * stop a daemon launch. */
    if (!daemon && !embeds) why = "the mode is not daemon, embedded or auto";
    if (embeds) {
        guint servers = prefs->stun ? g_strv_length(prefs->stun) : 0;
        const char *config = prefs->config ? prefs->config : "";
        if (servers > MD_MANAGED_FIPS_STUN_MAX) why = "there are too many STUN servers";
        else if (strlen(config) > MD_MANAGED_FIPS_PATH_MAX) why = "the configuration file path is too long";
        else if (*config && servers) why = "a configuration file and STUN servers cannot both be set";
        else if (*config && config[0] != '/') why = "the configuration file must be an absolute path";
        else if (!*config && !servers && !g_strcmp0(prefs->mode, "embedded"))
            why = "the embedded node needs a STUN server or a configuration file";
        for (guint i = 0; !why && i < servers; ++i) {
            if (strlen(prefs->stun[i]) > MD_MANAGED_FIPS_URL_MAX) why = "a STUN server address is too long";
            else if (!md_managed_fips_stun_valid(prefs->stun[i])) why = "a STUN server is not written as stun:HOST:PORT";
        }
        if (!why) {
            g_strlcpy(launch->fips_config, config, sizeof(launch->fips_config));
            for (guint i = 0; i < servers; ++i)
                g_strlcpy(launch->fips_stun[launch->fips_stun_count++], prefs->stun[i], sizeof(launch->fips_stun[0]));
        }
    }
    if (!why) {
        g_strlcpy(launch->fips_mode, prefs->mode, sizeof(launch->fips_mode));
        if (md_managed_launch_fips_valid(launch)) return TRUE;
        why = "the client would not accept them";
    }
    launch_fips_reset(launch);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "The FIPS preferences cannot be used: %s.", why);
    return FALSE;
}
