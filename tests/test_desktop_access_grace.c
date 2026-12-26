/* md-3oxu: each authorised MCP HTTP request held the desktop lease only for
 * its dispatch, so a burst toggled accessibility on and off per request. The
 * lease now outlives the last request by an idle grace. The clock is
 * injected: no test here sleeps, and none reaches a real desktop. */
#include "desktop_access.h"
#include "session.h"
#define MD_LOG_TAG "test"
#include "log.h"
#include "md_test.h"

#include <stdlib.h>
#include <string.h>

#define GRACE 1000
#define BURST 8

static unsigned starts;  /* backend activations: one status line each */
static unsigned enables, restores;

static void sink(MdLogLevel level, const char *tag, const char *message, void *data) {
    (void)level; (void)data;
    const char *prefix = "desktop accessibility: ";
    if (strcmp(tag, "desktop-access") || strncmp(message, prefix, strlen(prefix))) return;
    if (strstr(message + strlen(prefix), ": ")) ++starts; /* "<state>: <reason>" */
}

static void reset(void) {
    starts = enables = restores = 0;
}

/* Count transitions of the lease that owns the desktop setting. */
static void hold(MdDesktopAccess *scope, MdDesktopAccess *lease, bool busy,
                 MdDesktopHold event, int64_t now) {
    bool was = lease->active;
    md_desktop_access_hold(scope, busy, event, now);
    enables += !was && lease->active;
    restores += was && !lease->active;
}

/* One POST as the HTTP transport sees it: busy for the dispatch, then idle
 * with the grace re-armed. */
static void request(MdDesktopAccess *scope, MdDesktopAccess *lease, int64_t now) {
    hold(scope, lease, true, MD_DESKTOP_HOLD_SYNC, now);
    MD_CHECK(lease->active);
    hold(scope, lease, false, MD_DESKTOP_HOLD_ACTIVITY, now + 5);
}

static void burst(void) {
    md_test_name = "burst";
    reset();
    MdDesktopAccess d;
    md_desktop_access_init(&d, false);
    MD_CHECK(d.grace_ms == MD_DESKTOP_ACCESS_GRACE_MS);
    d.grace_ms = GRACE;
    int64_t t = 1000;
    for (int i = 0; i < BURST; ++i, t += GRACE / 2) {
        request(&d, &d, t);
        MD_CHECK(d.active && strcmp(d.status.state, "idle") != 0);
        MD_CHECK(md_desktop_access_grace_left(&d, t + 5) == GRACE);
    }
    int64_t last = t - GRACE / 2 + 5;
    /* The owner's loop wakes early (its own cap) and on time. */
    hold(&d, &d, false, MD_DESKTOP_HOLD_SYNC, last + GRACE - 1);
    MD_CHECK(d.active && md_desktop_access_grace_left(&d, last + GRACE - 1) == 1);
    MD_CHECK(md_desktop_access_grace_left(&d, last + GRACE) == 0);
    hold(&d, &d, false, MD_DESKTOP_HOLD_SYNC, last + GRACE);
    MD_CHECK(!d.active && !strcmp(d.status.state, "idle"));
    MD_CHECK(md_desktop_access_grace_left(&d, last + GRACE) == -1);
    MD_CHECK(starts == 1 && enables == 1 && restores == 1);

    /* A request after the grace is a new lease. */
    request(&d, &d, last + 2 * GRACE);
    MD_CHECK(d.active && starts == 2 && enables == 2 && restores == 1);
    hold(&d, &d, false, MD_DESKTOP_HOLD_SYNC, last + 4 * GRACE);
    MD_CHECK(!d.active && restores == 2);
    fprintf(stderr, "  %d requests: one enable, one restore; a later request re-enables\n", BURST);
}

/* A stream or in-flight request outlasting the grace keeps the lease; the
 * grace does not cut it short, and expiry with nothing busy releases. */
static void busy_outlasts_grace(void) {
    md_test_name = "busy outlasts grace";
    reset();
    MdDesktopAccess d;
    md_desktop_access_init(&d, false);
    d.grace_ms = GRACE;
    request(&d, &d, 0);
    hold(&d, &d, true, MD_DESKTOP_HOLD_SYNC, 100);          /* stream opens */
    hold(&d, &d, true, MD_DESKTOP_HOLD_SYNC, 10 * GRACE);   /* grace due */
    MD_CHECK(d.active && md_desktop_access_grace_left(&d, 10 * GRACE) == -1);
    hold(&d, &d, false, MD_DESKTOP_HOLD_SYNC, 10 * GRACE + 1); /* stream EOF */
    MD_CHECK(!d.active && enables == 1 && restores == 1);
}

/* Revocation, listener shutdown and host stop all restore at once. */
static void end_during_grace(void) {
    md_test_name = "end during grace";
    reset();
    MdDesktopAccess d;
    md_desktop_access_init(&d, false);
    d.grace_ms = GRACE;
    request(&d, &d, 0);
    hold(&d, &d, false, MD_DESKTOP_HOLD_END_GRACE, 10);      /* grant change */
    MD_CHECK(!d.active && md_desktop_access_grace_left(&d, 10) == -1);
    request(&d, &d, 20);
    hold(&d, &d, true, MD_DESKTOP_HOLD_END_GRACE, 30);       /* still busy */
    MD_CHECK(d.active);
    hold(&d, &d, false, MD_DESKTOP_HOLD_SYNC, 40);
    MD_CHECK(!d.active);
    request(&d, &d, 50);
    bool was = d.active;
    md_desktop_access_update(&d, 0);                         /* host stop */
    restores += was && !d.active;
    MD_CHECK(!d.active && md_desktop_access_grace_left(&d, 60) == -1);
    MD_CHECK(enables == 3 && restores == 3);
}

/* grace_ms = 0 keeps the per-request lease. */
static void no_grace(void) {
    md_test_name = "no grace";
    reset();
    MdDesktopAccess d;
    md_desktop_access_init(&d, false);
    d.grace_ms = 0;
    for (int i = 0; i < 3; ++i) {
        request(&d, &d, i * 10);
        MD_CHECK(!d.active && md_desktop_access_grace_left(&d, i * 10 + 5) == -1);
    }
    MD_CHECK(enables == 3 && restores == 3);
}

/* Co-host: the viewer and MCP HTTP share one native lease. A viewer that
 * leaves during the MCP grace does not release it; grace expiry does, and
 * group destruction (host stop) restores during a grace. */
static void shared_group(void) {
    md_test_name = "shared group";
    reset();
    MdDesktopAccessGroup group;
    MD_CHECK(md_desktop_access_group_init(&group, false) == 0);
    MdDesktopAccess stream, mcp;
    md_desktop_access_group_attach(&group, &stream);
    md_desktop_access_group_attach(&group, &mcp);
    MD_CHECK(mcp.grace_ms == MD_DESKTOP_ACCESS_GRACE_MS);
    mcp.grace_ms = GRACE;
    MdDesktopAccess *lease = &group.backend;
    md_desktop_access_update(&stream, MD_CAP_AGENT);
    enables += lease->active;
    for (int i = 0; i < BURST; ++i) request(&mcp, lease, i * 10);
    md_desktop_access_update(&stream, 0);
    MD_CHECK(lease->active && group.users == 1);
    hold(&mcp, lease, false, MD_DESKTOP_HOLD_SYNC, BURST * 10 + GRACE);
    MD_CHECK(!lease->active && group.users == 0);
    MD_CHECK(starts == 1 && enables == 1 && restores == 1);

    request(&mcp, lease, 10 * GRACE);
    MD_CHECK(lease->active && enables == 2);
    md_desktop_access_group_destroy(&group);                /* host stop */
    MD_CHECK(!lease->active);
}

int main(void) {
#ifdef __linux__
    /* Never reach the real desktop session bus. */
    unsetenv("DBUS_SESSION_BUS_ADDRESS");
#endif
    md_log_set_level(MD_LOG_DEBUG);
    md_log_set_sink(sink, NULL);
    burst();
    busy_outlasts_grace();
    end_during_grace();
    no_grace();
    shared_group();
    md_log_set_sink(NULL, NULL);
    return md_test_report();
}
