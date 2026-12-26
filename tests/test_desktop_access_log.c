/* md-j65y: every authorised MCP HTTP request moves the desktop agent state
 * from inactive to active. A status that does not change must be reported at
 * INFO once, with the repeats demoted to DEBUG rather than dropped. */
#include "desktop_access.h"
#include "session.h"
#define MD_LOG_TAG "test"
#include "log.h"
#include "md_test.h"

#include <stdlib.h>
#include <string.h>

#define CYCLES 5

static unsigned info_lines, debug_lines;
static char first[256];

static void sink(MdLogLevel level, const char *tag, const char *message, void *data) {
    (void)data;
    if (strcmp(tag, "desktop-access") || strncmp(message, "desktop accessibility: ", 23)) return;
    if (level == MD_LOG_INFO && !info_lines++) snprintf(first, sizeof(first), "%s", message);
    else if (level == MD_LOG_DEBUG) ++debug_lines;
}

static void reset(void) {
    info_lines = debug_lines = 0;
    first[0] = 0;
}

static void single_scope(void) {
    md_test_name = "single scope";
    reset();
    MdDesktopAccess desktop;
    md_desktop_access_init(&desktop, false);
    for (int i = 0; i < CYCLES; ++i) {
        md_desktop_access_update(&desktop, MD_CAP_AGENT);
        MD_CHECK(desktop.active && strcmp(desktop.status.state, "idle") != 0);
        md_desktop_access_update(&desktop, 0);
        MD_CHECK(!strcmp(desktop.status.state, "idle"));
    }
    MD_CHECK(info_lines == 1);
    MD_CHECK(debug_lines == CYCLES - 1);
    /* The one INFO line is the full status, not a bare state. */
    MD_CHECK(strstr(first, ": ") && strlen(first) > strlen("desktop accessibility: x: y"));
    fprintf(stderr, "  logged once: %s\n", first);
}

/* The streaming host and MCP HTTP share one backend; alternating scopes
 * activate it repeatedly. */
static void shared_group(void) {
    md_test_name = "shared group";
    reset();
    MdDesktopAccessGroup group;
    MD_CHECK(md_desktop_access_group_init(&group, false) == 0);
    MdDesktopAccess stream, mcp;
    md_desktop_access_group_attach(&group, &stream);
    md_desktop_access_group_attach(&group, &mcp);
    for (int i = 0; i < CYCLES; ++i) {
        MdDesktopAccess *scope = i % 2 ? &stream : &mcp;
        md_desktop_access_update(scope, MD_CAP_AGENT);
        MD_CHECK(!strcmp(scope->status.state, group.backend.status.state));
        md_desktop_access_update(scope, 0);
    }
    md_desktop_access_group_destroy(&group);
    MD_CHECK(info_lines == 1);
    MD_CHECK(debug_lines == CYCLES - 1);
}

int main(void) {
#ifdef __linux__
    /* Never reach the real desktop session bus: no address reports a fixed
     * "unavailable" status without autolaunching or touching AT-SPI. */
    unsetenv("DBUS_SESSION_BUS_ADDRESS");
#endif
    md_log_set_level(MD_LOG_DEBUG);
    md_log_set_sink(sink, NULL);
    single_scope();
    shared_group();
    md_log_set_sink(NULL, NULL);
    return md_test_report();
}
