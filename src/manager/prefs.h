#ifndef MD_MANAGER_PREFS_H
#define MD_MANAGER_PREFS_H

#include <gio/gio.h>
#include "managed_launch.h"

/* The manager's FIPS preferences (md-yqcl.11). The manager owns them and
 * passes them to metadesk-client on the launch channel; the client and host
 * never read a preference store themselves.
 *
 * Where they live follows the storage profile (md-yqcl.10):
 *   native (OS packages):    GSettings, schema org.metadesk.Manager
 *   portable (one-click):    the key file <user config dir>/metadesk/manager.ini
 *     [fips]
 *     mode=auto
 *     stun-servers=stun:stun.example:3478;
 *     config=
 * A native build whose schema is not installed (run from a build tree) uses
 * the key file and says so once. */
#define MD_MANAGER_SETTINGS_SCHEMA "org.metadesk.Manager"

typedef struct {
    char *mode;     /* "daemon", "embedded" or "auto" */
    char **stun;    /* NULL-terminated, possibly empty */
    char *config;   /* "" for none */
} MdManagerFipsPrefs;

void md_manager_fips_prefs_clear(MdManagerFipsPrefs *prefs);

/* The stored preferences, from the place the profile names. Missing values
 * are the defaults (daemon, no servers, no file). FALSE with a message for
 * the user when the store is there and cannot be read: *out then holds the
 * defaults (to be cleared), and they are not what the user chose. */
gboolean md_manager_fips_prefs_load(MdManagerFipsPrefs *out, GError **error);

/* The two stores, for md_manager_fips_prefs_load() and for tests. A key file,
 * a [fips] group or a key that does not exist is its default; a file or a
 * value that cannot be read is an error. */
void md_manager_fips_prefs_from_settings(GSettings *settings, MdManagerFipsPrefs *out);
gboolean md_manager_fips_prefs_from_key_file(const char *path, MdManagerFipsPrefs *out, GError **error);
/* native: use GSettings when the schema is installed; else key_file_path. */
gboolean md_manager_fips_prefs_load_from(gboolean native, const char *key_file_path, MdManagerFipsPrefs *out,
                                         GError **error);

/* Validate the combination, then save it to the same store as load. */
gboolean md_manager_fips_prefs_save(const MdManagerFipsPrefs *prefs, GError **error);
gboolean md_manager_fips_prefs_save_to(gboolean native, const char *key_file_path,
                                      const MdManagerFipsPrefs *prefs, GError **error);

/* Launch adapter: bypass storage entirely for direct routes. */
gboolean md_manager_fips_prefs_apply_stored(MdManagedLaunch *launch, GError **error);
gboolean md_manager_fips_prefs_apply_stored_from(gboolean native, const char *key_file_path,
                                                MdManagedLaunch *launch, GError **error);

/* Put the preferences into a launch configuration. A launch with a direct
 * route is plain TCP to an address and takes none of them. FALSE with a
 * message for the user when the stored combination is not one the client
 * accepts: the session is then not started on some other transport instead. */
gboolean md_manager_fips_prefs_apply(const MdManagerFipsPrefs *prefs, MdManagedLaunch *launch, GError **error);

#endif
