/* Line-oriented subprocess for the private session bus fixture. */
#include "desktop_access.h"
#include "session.h"
#include "a11y.h"
#include "md_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    (void)argv;
    MdDesktopAccess desktop;
    MdA11yCtx *a11y = NULL;
    md_desktop_access_init(&desktop, argc == 1);
    puts(desktop.status.state);
    fflush(stdout);
    char line[64];
    while (fgets(line, sizeof(line), stdin)) {
        if (!strcmp(line, "walk\n")) {
            if (!a11y) a11y = md_a11y_create();
            MdA11yNode *root = md_a11y_walk(a11y);
            char *json = root ? md_a11y_to_json(root) : NULL;
            puts(json ? json : "null");
            free(json);
            md_a11y_node_free(root);
        } else {
            /* MCP HTTP: one request, then the idle grace; "expire" is the
             * owner's loop waking when that grace is due. */
            if (!strcmp(line, "request\n")) {
                md_desktop_access_hold(&desktop, true, MD_DESKTOP_HOLD_SYNC, md_now_ms());
                md_desktop_access_hold(&desktop, false, MD_DESKTOP_HOLD_ACTIVITY, md_now_ms());
            } else if (!strcmp(line, "expire\n")) {
                int64_t now = md_now_ms(), left = md_desktop_access_grace_left(&desktop, now);
                md_desktop_access_hold(&desktop, false, MD_DESKTOP_HOLD_SYNC, now + (left > 0 ? left : 0));
            } else if (!strcmp(line, "revoke\n")) {
                md_desktop_access_hold(&desktop, false, MD_DESKTOP_HOLD_END_GRACE, md_now_ms());
            }
            else if (!strcmp(line, "agent\n")) md_desktop_access_update(&desktop, MD_CAP_VIDEO | MD_CAP_AGENT);
            else if (!strcmp(line, "video\n")) md_desktop_access_update(&desktop, MD_CAP_VIDEO);
            else if (!strcmp(line, "end\n")) md_desktop_access_update(&desktop, 0);
            else return 2;
            puts(desktop.status.state);
        }
        fflush(stdout);
    }
    md_desktop_access_update(&desktop, 0);
    md_a11y_destroy(a11y);
    return 0;
}
