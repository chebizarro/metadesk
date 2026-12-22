#include "launch.h"
#include "session.h"
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static const char host[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static const char signer[] = "1000000000000000100000000000000010000000000000001000000000000000";

static int fixture(int argc, char **argv) {
    g_assert_cmpint(argc, ==, 3);
    g_assert_cmpstr(argv[1], ==, "--managed-session-fd");
    g_assert_cmpstr(argv[2], ==, "3");
    g_assert_cmpint(fcntl(17, F_GETFD), ==, -1);
    MdManagedLaunch config;
    g_assert_true(md_managed_launch_read(3, &config));
    g_assert_cmpstr(config.address, ==, host);
    g_assert_cmpstr(config.pin, ==, host);
    g_assert_cmpstr(config.signer, ==, signer);
    g_assert_cmpstr(config.route, ==, "::1");
    g_assert_cmpint(config.port, >=, 7700);
    g_assert_cmpint(config.port, <=, 7710);
    g_assert_cmpint(config.capabilities, ==, MD_CAP_VIDEO);
    g_assert_cmpuint(config.relay_count, ==, 1);
    g_assert_cmpstr(config.relays[0], ==, "ws://127.0.0.1:9999");
    if (config.port == 7703) {
        const unsigned char old[] = {4, MD_LAUNCH_CONNECTED};
        g_assert_cmpint(write(3, old, sizeof(old)), ==, sizeof(old));
        return 0;
    }
    if (config.port >= 7704) {
        g_assert_true(md_managed_launch_message_write(3, MD_LAUNCH_SIGNER));
        g_assert_true(md_managed_launch_message_write(3, MD_LAUNCH_SIGNER_RELAY_START + config.port - 7704));
        return 0;
    }
    if (config.port != 7700) {
        const MdLaunchMessage progress[] = {MD_LAUNCH_CONNECTED, MD_LAUNCH_CONNECTED,
            MD_LAUNCH_RETRYING, MD_LAUNCH_RETRYING, MD_LAUNCH_APPROVAL, MD_LAUNCH_FAILED,
            MD_LAUNCH_CONNECTED, MD_LAUNCH_RETRYING};
        for (unsigned i = 0; i < G_N_ELEMENTS(progress); ++i)
            g_assert_true(md_managed_launch_message_write(3, progress[i]));
        if (config.port == 7702) {
            MdLaunchMessage command;
            g_assert_cmpint(md_managed_launch_message_read(3, &command, false), ==, 1);
            g_assert_cmpint(command, ==, MD_LAUNCH_DISCONNECT);
            return 0; /* EOF must end the retrying handoff. */
        }
        g_assert_true(md_managed_launch_message_write(3, MD_LAUNCH_REVOKED));
        return 0;
    }
    for (unsigned i = 0; i < 40; ++i)
        g_assert_true(md_managed_launch_message_write(3, MD_LAUNCH_RELAY_REJECTED));
    g_assert_true(md_managed_launch_message_write(3, MD_LAUNCH_RESOLVE));
    MdLaunchMessage msg;
    g_assert_cmpint(md_managed_launch_message_read(3, &msg, false), ==, 1);
    g_assert_cmpint(msg, ==, MD_LAUNCH_CANCEL);
    g_assert_true(md_managed_launch_message_write(3, MD_LAUNCH_CANCELLED));
    return 0;
}

typedef struct { GMainLoop *loop; MdManagerLaunch *launch; unsigned count, scenario; } Check;
static void status(MdLaunchMessage msg, gpointer data) {
    Check *check = data;
    ++check->count;
    if (check->scenario == 3) {
        g_assert_cmpint(msg, ==, MD_LAUNCH_VERSION_MISMATCH);
        g_main_loop_quit(check->loop);
        return;
    }
    if (check->scenario >= 4) {
        g_assert_cmpuint(check->count, <=, 2);
        g_assert_cmpint(msg, ==, check->count == 1 ? MD_LAUNCH_SIGNER :
            MD_LAUNCH_SIGNER_RELAY_START + check->scenario - 4);
        if (check->count == 2) g_main_loop_quit(check->loop);
        return;
    }
    if (check->scenario) {
        const MdLaunchMessage expected[] = {MD_LAUNCH_CONNECTED, MD_LAUNCH_RETRYING,
            MD_LAUNCH_CONNECTED, MD_LAUNCH_RETRYING,
            check->scenario == 1 ? MD_LAUNCH_REVOKED : MD_LAUNCH_ENDED};
        g_assert_cmpuint(check->count, <=, G_N_ELEMENTS(expected));
        g_assert_cmpint(msg, ==, expected[check->count - 1]);
        if (check->scenario == 2 && check->count == 4)
            g_assert_true(md_manager_launch_disconnect(check->launch));
        if (check->count == G_N_ELEMENTS(expected)) g_main_loop_quit(check->loop);
        return;
    }
    if (check->count <= 40) {
        g_assert_cmpint(msg, ==, MD_LAUNCH_RELAY_REJECTED);
    } else if (check->count == 41) {
        g_assert_cmpint(msg, ==, MD_LAUNCH_RESOLVE);
        g_assert_true(md_manager_launch_cancel(check->launch));
    } else {
        g_assert_cmpuint(check->count, ==, 42);
        g_assert_cmpint(msg, ==, MD_LAUNCH_CANCELLED);
        g_main_loop_quit(check->loop);
    }
}

int main(int argc, char **argv) {
    if (argc > 1) return fixture(argc, argv);
    MdManagedLaunch config = {.route = "::1", .port = 7700, .relay_count = 1, .capabilities = MD_CAP_VIDEO,
                              .relays = {"ws://127.0.0.1:9999"}};
    memcpy(config.address, host, sizeof(host));
    memcpy(config.pin, host, sizeof(host));
    memcpy(config.signer, signer, sizeof(signer));
    int dummy = open("/dev/null", O_RDONLY | O_CLOEXEC);
    g_assert_cmpint(dummy, >=, 0);
    g_assert_cmpint(dup2(dummy, 17), ==, 17);
    g_autoptr(GError) error = NULL;
    Check check = {.loop = g_main_loop_new(NULL, FALSE)};
    for (check.scenario = 0; check.scenario < 11; ++check.scenario) {
        check.count = 0;
        config.port = 7700 + check.scenario;
        check.launch = md_manager_launch_start(argv[0], &config, status, &check, &error);
        g_assert_no_error(error);
        g_assert_nonnull(check.launch);
        g_main_loop_run(check.loop);
        g_assert_cmpuint(check.count, ==, check.scenario == 0 ? 42 : check.scenario == 3 ? 1 : check.scenario >= 4 ? 2 : 5);
        md_manager_launch_free(check.launch);
    }
    close(17);
    if (dummy != 17) close(dummy);
    g_main_loop_unref(check.loop);
    return 0;
}
