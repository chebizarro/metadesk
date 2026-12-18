/* The manager's FIPS preferences (md-yqcl.11): both stores, and what reaches
 * the launch configuration. Run with GSETTINGS_BACKEND=memory and
 * GSETTINGS_SCHEMA_DIR pointing at the build's compiled schema: no user
 * preference is read or written. */
#include "prefs.h"
#include "session.h"
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void expect(const MdManagerFipsPrefs *p, const char *mode, guint servers, const char *config) {
    g_assert_cmpstr(p->mode, ==, mode);
    g_assert_cmpuint(g_strv_length(p->stun), ==, servers);
    g_assert_cmpstr(p->config, ==, config);
}

static void test_key_file(void) {
    g_autofree char *dir = g_dir_make_tmp("md-prefs-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "manager.ini", NULL);
    g_autoptr(GError) error = NULL;
    MdManagerFipsPrefs p;

    g_assert_true(md_manager_fips_prefs_from_key_file(path, &p, &error)); /* no file: defaults */
    g_assert_no_error(error);
    expect(&p, "daemon", 0, "");
    md_manager_fips_prefs_clear(&p);

    g_assert_true(g_file_set_contents(path,
        "[fips]\nmode = auto \nstun-servers=stun:a.example:3478; stun:b.example:3478;\nconfig=\n", -1, NULL));
    g_assert_true(md_manager_fips_prefs_from_key_file(path, &p, &error));
    expect(&p, "auto", 2, "");
    g_assert_cmpstr(p.stun[1], ==, "stun:b.example:3478");
    md_manager_fips_prefs_clear(&p);

    g_assert_true(g_file_set_contents(path, "[other]\nx=1\n", -1, NULL)); /* no [fips]: defaults */
    g_assert_true(md_manager_fips_prefs_from_key_file(path, &p, &error));
    expect(&p, "daemon", 0, "");
    md_manager_fips_prefs_clear(&p);

    g_assert_true(g_file_set_contents(path, "not a key file", -1, NULL));
    g_assert_false(md_manager_fips_prefs_from_key_file(path, &p, &error));
    g_assert_nonnull(error);
    expect(&p, "daemon", 0, "");
    md_manager_fips_prefs_clear(&p);

    g_clear_error(&error);

    /* A value that is there and cannot be read is an error too, not a default:
     * the user asked for something and would get the daemon instead. */
    g_assert_true(g_file_set_contents(path, "[fips]\nmode=auto\nstun-servers=stun:a.example:3478\\q;\n", -1, NULL));
    g_assert_false(md_manager_fips_prefs_from_key_file(path, &p, &error));
    g_assert_error(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_INVALID_VALUE);
    md_manager_fips_prefs_clear(&p);
    g_clear_error(&error);
    g_assert_false(md_manager_fips_prefs_load_from(FALSE, path, &p, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_assert_nonnull(strstr(error->message, path)); /* says which file */
    md_manager_fips_prefs_clear(&p);
    g_clear_error(&error);

    /* So is a file that exists and cannot be opened as one. */
    g_assert_false(md_manager_fips_prefs_load_from(FALSE, dir, &p, &error));
    g_assert_nonnull(error);
    md_manager_fips_prefs_clear(&p);
    g_clear_error(&error);

    /* The portable profile reads the file even when the schema exists. */
    g_assert_true(g_file_set_contents(path, "[fips]\nmode=embedded\nconfig=/etc/fips.yaml\n", -1, NULL));
    g_assert_true(md_manager_fips_prefs_load_from(FALSE, path, &p, &error));
    g_assert_no_error(error);
    expect(&p, "embedded", 0, "/etc/fips.yaml");
    md_manager_fips_prefs_clear(&p);
    g_unlink(path);
    g_rmdir(dir);
}

static void test_settings(void) {
    g_autoptr(GSettings) settings = g_settings_new(MD_MANAGER_SETTINGS_SCHEMA);
    MdManagerFipsPrefs p;
    md_manager_fips_prefs_from_settings(settings, &p);
    expect(&p, "daemon", 0, "");
    md_manager_fips_prefs_clear(&p);

    const char *servers[] = { "stun:stun.example:3478", NULL };
    g_assert_true(g_settings_set_string(settings, "fips-mode", "auto"));
    g_assert_true(g_settings_set_strv(settings, "fips-stun-servers", servers));
    /* The schema itself admits only the three modes. */
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(settings, "settings-schema", &schema, NULL);
    g_autoptr(GSettingsSchemaKey) key = g_settings_schema_get_key(schema, "fips-mode");
    g_autoptr(GVariant) bad = g_variant_ref_sink(g_variant_new_string("sideways"));
    g_autoptr(GVariant) good = g_variant_ref_sink(g_variant_new_string("embedded"));
    g_assert_false(g_settings_schema_key_range_check(key, bad));
    g_assert_true(g_settings_schema_key_range_check(key, good));
    /* The native profile reads the store, not the file. */
    g_assert_true(md_manager_fips_prefs_load_from(TRUE, "/nonexistent/manager.ini", &p, NULL));
    expect(&p, "auto", 1, "");
    g_assert_cmpstr(p.stun[0], ==, "stun:stun.example:3478");
    md_manager_fips_prefs_clear(&p);
    g_settings_reset(settings, "fips-mode");
    g_settings_reset(settings, "fips-stun-servers");
}

static MdManagerFipsPrefs make(const char *mode, const char *stun, const char *config) {
    MdManagerFipsPrefs p = { .mode = g_strdup(mode), .stun = g_new0(char *, 2), .config = g_strdup(config) };
    if (stun) p.stun[0] = g_strdup(stun);
    return p;
}

static void test_apply(void) {
    struct { const char *mode, *stun, *config, *route; gboolean ok; const char *sent_mode; guint sent_stun; const char *error; } cases[] = {
        { "daemon", NULL, "", "", TRUE, "daemon", 0, NULL },
        /* Servers kept for later do not disturb the daemon mode. */
        { "daemon", "stun:s:1", "", "", TRUE, "daemon", 0, NULL },
        { "auto", "stun:s:1", "", "", TRUE, "auto", 1, NULL },
        { "auto", NULL, "", "", TRUE, "auto", 0, NULL },
        { "embedded", "stun:s:1", "", "", TRUE, "embedded", 1, NULL },
        { "embedded", NULL, "/etc/fips.yaml", "", TRUE, "embedded", 0, NULL },
        { "embedded", NULL, "", "", FALSE, "", 0, "needs a STUN server or a configuration file" },
        { "embedded", "stun:s:1", "/etc/fips.yaml", "", FALSE, "", 0, "cannot both be set" },
        { "embedded", NULL, "fips.yaml", "", FALSE, "", 0, "absolute path" },
        { "embedded", "turn:s:1", "", "", FALSE, "", 0, "stun:HOST:PORT" },
        { "embedded", "stun:s", "", "", FALSE, "", 0, "stun:HOST:PORT" },
        { "auto", "stun:s:0", "", "", FALSE, "", 0, "stun:HOST:PORT" },
        { "auto", NULL, "fips.yaml", "", FALSE, "", 0, "absolute path" },
        { "embedded", "stun:[2001:db8::1]:3478", "", "", TRUE, "embedded", 1, NULL },
        { "sideways", NULL, "", "", FALSE, "", 0, "not daemon, embedded or auto" },
        { "", NULL, "", "", FALSE, "", 0, "not daemon, embedded or auto" },
        { NULL, NULL, "", "", FALSE, "", 0, "not daemon, embedded or auto" },
        /* What the daemon mode does not use cannot stop it, whatever it is. */
        { "daemon", "not a server", "relative.yaml", "", TRUE, "daemon", 0, NULL },
        /* A direct route takes no FIPS preference at all, usable or not. */
        { "embedded", "stun:s:1", "", "::1", TRUE, "", 0, NULL },
        { "embedded", NULL, "", "192.0.2.1", TRUE, "", 0, NULL },
    };
    for (gsize i = 0; i < G_N_ELEMENTS(cases); ++i) {
        MdManagerFipsPrefs p = make(cases[i].mode, cases[i].stun, cases[i].config);
        MdManagedLaunch launch = { .fips_stun_count = 5 };
        memset(launch.fips_mode, 'x', sizeof(launch.fips_mode) - 1); /* stale values must not survive */
        g_strlcpy(launch.route, cases[i].route, sizeof(launch.route));
        g_autoptr(GError) error = NULL;
        g_assert_true(md_manager_fips_prefs_apply(&p, &launch, &error) == cases[i].ok);
        g_assert_cmpstr(launch.fips_mode, ==, cases[i].sent_mode);
        g_assert_cmpuint(launch.fips_stun_count, ==, cases[i].sent_stun);
        if (cases[i].ok) {
            g_assert_no_error(error);
            g_assert_true(md_managed_launch_fips_valid(&launch));
            if (cases[i].sent_stun) g_assert_cmpstr(launch.fips_stun[0], ==, cases[i].stun);
            if (!*cases[i].route && strcmp(cases[i].mode, "daemon")) g_assert_cmpstr(launch.fips_config, ==, cases[i].config);
        } else {
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
            g_assert_nonnull(strstr(error->message, cases[i].error));
            g_assert_cmpstr(launch.fips_config, ==, "");
        }
        md_manager_fips_prefs_clear(&p);
    }
}

/* Limits belong to the modes that use the values. */
static void test_apply_limits(void) {
    MdManagerFipsPrefs p = { .mode = g_strdup("daemon"), .stun = g_new0(char *, MD_MANAGED_FIPS_STUN_MAX + 2),
                             .config = g_strnfill(MD_MANAGED_FIPS_PATH_MAX + 1, '/') };
    for (guint i = 0; i <= MD_MANAGED_FIPS_STUN_MAX; ++i) p.stun[i] = g_strdup("stun:s:1");
    MdManagedLaunch launch = {0};
    g_autoptr(GError) error = NULL;
    g_assert_true(md_manager_fips_prefs_apply(&p, &launch, &error));
    g_assert_cmpstr(launch.fips_mode, ==, "daemon");
    g_assert_cmpuint(launch.fips_stun_count, ==, 0);

    g_free(p.mode); p.mode = g_strdup("auto");
    g_free(p.config); p.config = g_strdup("");
    g_assert_false(md_manager_fips_prefs_apply(&p, &launch, &error));
    g_assert_nonnull(strstr(error->message, "too many STUN servers"));
    g_clear_error(&error);

    /* The most and the longest the channel carries are accepted. */
    g_clear_pointer(&p.stun[MD_MANAGED_FIPS_STUN_MAX], g_free);
    for (guint i = 0; i < MD_MANAGED_FIPS_STUN_MAX; ++i) {
        g_free(p.stun[i]);
        g_autofree char *host = g_strnfill(MD_MANAGED_FIPS_URL_MAX - strlen("stun:") - strlen(":3478"), 'a');
        p.stun[i] = g_strdup_printf("stun:%s:3478", host);
        g_assert_cmpuint(strlen(p.stun[i]), ==, MD_MANAGED_FIPS_URL_MAX);
    }
    g_assert_true(md_manager_fips_prefs_apply(&p, &launch, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(launch.fips_stun_count, ==, MD_MANAGED_FIPS_STUN_MAX);
    g_assert_cmpstr(launch.fips_stun[MD_MANAGED_FIPS_STUN_MAX - 1], ==, p.stun[MD_MANAGED_FIPS_STUN_MAX - 1]);

    g_autofree char *longer = g_strdup_printf("stun:a%s", p.stun[0] + 5);
    g_free(p.stun[0]); p.stun[0] = g_steal_pointer(&longer);
    g_assert_false(md_manager_fips_prefs_apply(&p, &launch, &error));
    g_assert_nonnull(strstr(error->message, "too long"));
    g_clear_error(&error);

    g_strfreev(p.stun); p.stun = g_new0(char *, 1);
    g_free(p.config); p.config = g_strnfill(MD_MANAGED_FIPS_PATH_MAX + 1, '/');
    g_assert_false(md_manager_fips_prefs_apply(&p, &launch, &error));
    g_assert_nonnull(strstr(error->message, "path is too long"));
    md_manager_fips_prefs_clear(&p);
}

static void test_round_trip(gconstpointer data) {
    gboolean native = GPOINTER_TO_INT(data);
    g_autofree char *dir = g_dir_make_tmp("md-fips-round-trip-XXXXXX", NULL);
    g_assert_nonnull(dir);
    g_autofree char *path = g_build_filename(dir, "manager.ini", NULL);
    g_assert_true(g_file_set_contents(path, "[other]\nx=1\n", -1, NULL));
    struct { const char *mode, *stun, *config; } cases[] = {
        {"daemon", NULL, ""},
        {"embedded", "stun:[::1]:3478", ""},
        {"auto", NULL, "/path/to/fips.yaml "},
    };
    g_autoptr(GError) error = NULL;
    /* This also fails if the native run accidentally falls back to the key file. */
    g_autoptr(GSettings) settings = native ? g_settings_new(MD_MANAGER_SETTINGS_SCHEMA) : NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(cases); ++i) {
        MdManagerFipsPrefs p = make(cases[i].mode, cases[i].stun, cases[i].config);
        g_assert_true(md_manager_fips_prefs_save_to(native, path, &p, &error));
        md_manager_fips_prefs_clear(&p);
        if (native) {
            g_autofree char *stored = g_settings_get_string(settings, "fips-mode");
            g_assert_cmpstr(stored, ==, cases[i].mode);
            g_autofree char *ini = NULL;
            g_assert_true(g_file_get_contents(path, &ini, NULL, &error));
            g_assert_cmpstr(ini, ==, "[other]\nx=1\n");
        }
        MdManagedLaunch launch = {
            .address = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798",
            .pin = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798",
            .signer = "f9308a019258c31049344f85f89d5229b531c845836f99b08601f113bce036f9",
            .relays = {"ws://127.0.0.1:3000/"}, .relay_count = 1, .port = 12345, .capabilities = MD_CAP_VIDEO,
        }, received;
        for (guint direct = 0; direct <= 1; ++direct) {
            if (direct) g_strlcpy(launch.route, "::1", sizeof(launch.route));
            g_assert_true(md_manager_fips_prefs_apply_stored_from(native, path, &launch, &error));
            g_assert_no_error(error);
            int fd[2];
#ifdef __APPLE__
            g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fd), ==, 0);
#else
            g_assert_cmpint(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fd), ==, 0);
#endif
            g_assert_true(md_managed_launch_write(fd[0], &launch));
            g_assert_true(md_managed_launch_read(fd[1], &received));
            close(fd[0]);
            close(fd[1]);
            g_assert_cmpstr(received.route, ==, launch.route);
            g_assert_cmpstr(received.fips_mode, ==, direct ? "" : cases[i].mode);
            g_assert_cmpstr(received.fips_config, ==, direct ? "" : cases[i].config);
            g_assert_cmpuint(received.fips_stun_count, ==, !direct && cases[i].stun ? 1 : 0);
            if (received.fips_stun_count) g_assert_cmpstr(received.fips_stun[0], ==, cases[i].stun);
        }
    }
    MdManagerFipsPrefs bad = make("embedded", NULL, "relative.yaml");
    g_assert_false(md_manager_fips_prefs_save_to(native, path, &bad, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    md_manager_fips_prefs_clear(&bad);
    g_clear_error(&error);
    MdManagerFipsPrefs after;
    g_assert_true(md_manager_fips_prefs_load_from(native, path, &after, &error));
    expect(&after, "auto", 0, "/path/to/fips.yaml ");
    md_manager_fips_prefs_clear(&after);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &error));
    g_assert_cmpint(g_key_file_get_integer(file, "other", "x", &error), ==, 1);
    g_assert_no_error(error);
    if (!native) {
        MdManagedLaunch launch = {0};
        g_assert_true(g_file_set_contents(path, "[fips]\nmode=daemon\nconfig=bad\\q\n", -1, &error));
        g_assert_true(md_manager_fips_prefs_apply_stored_from(FALSE, path, &launch, &error));
        g_assert_cmpstr(launch.fips_mode, ==, "daemon");
        g_assert_false(md_manager_fips_prefs_load_from(FALSE, path, &after, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
        md_manager_fips_prefs_clear(&after);
        g_clear_error(&error);
        g_assert_true(g_file_set_contents(path, "not a key file", -1, &error));
        g_assert_false(md_manager_fips_prefs_apply_stored_from(FALSE, path, &launch, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
        g_clear_error(&error);
        g_strlcpy(launch.route, "::1", sizeof(launch.route));
        g_assert_true(md_manager_fips_prefs_apply_stored_from(FALSE, path, &launch, &error));
        g_assert_cmpstr(launch.fips_mode, ==, "");
        g_assert_no_error(error);
    }
    g_assert_cmpint(g_unlink(path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_assert_cmpstr(g_getenv("GSETTINGS_BACKEND"), ==, "memory"); /* never the user's settings */
    g_test_add_func("/manager/prefs/key-file", test_key_file);
    g_test_add_func("/manager/prefs/settings", test_settings);
    g_test_add_func("/manager/prefs/apply", test_apply);
    g_test_add_func("/manager/prefs/apply-limits", test_apply_limits);
    g_test_add_data_func("/manager/prefs/key-file-round-trip", GINT_TO_POINTER(FALSE), test_round_trip);
    g_test_add_data_func("/manager/prefs/settings-round-trip", GINT_TO_POINTER(TRUE), test_round_trip);
    return g_test_run();
}
