#ifndef MD_DESKTOP_ACCESS_H
#define MD_DESKTOP_ACCESS_H
#include <stdbool.h>
#include <pthread.h>
#include <stdint.h>
#include <cjson/cJSON.h>

typedef struct {
    const char *state;
    const char *reason;
    bool restart_may_be_needed;
} MdDesktopAccessStatus;

typedef struct MdDesktopAccessGroup MdDesktopAccessGroup;

/* Default idle grace for request-scoped leases (MCP HTTP POSTs). */
#define MD_DESKTOP_ACCESS_GRACE_MS 60000u

typedef enum {
    MD_DESKTOP_HOLD_SYNC,      /* busy state changed, or the grace may be due */
    MD_DESKTOP_HOLD_ACTIVITY,  /* a request finished: re-arm the idle grace */
    MD_DESKTOP_HOLD_END_GRACE, /* revocation or shutdown: no grace survives */
} MdDesktopHold;

typedef struct {
    bool automatic, active;
    int dir, lock;
    MdDesktopAccessStatus status;
    /* Last activation status logged at INFO. An activation that reports the
     * same status again (each MCP HTTP request activates) logs at DEBUG. */
    MdDesktopAccessStatus reported;
    bool repeat;
    /* Idle grace after the last request-scoped holder (md-3oxu). */
    uint32_t grace_ms;
    int64_t grace_until_ms; /* 0: none pending */
    MdDesktopAccessGroup *group;
} MdDesktopAccess;

/* Independent transport scopes can hold one native settings lease. The
 * group outlives all attached scopes; end those scopes before destruction. */
struct MdDesktopAccessGroup {
    MdDesktopAccess backend;
    pthread_mutex_t mu;
    unsigned users;
};
int md_desktop_access_group_init(MdDesktopAccessGroup *, bool automatic);
void md_desktop_access_group_attach(MdDesktopAccessGroup *, MdDesktopAccess *);
void md_desktop_access_group_destroy(MdDesktopAccessGroup *);

/* One bound session per streaming host. The caller serializes transitions;
 * passing grants without AGENT ends the scope (including revocation/kick).
 * With automatic=false even crash recovery is detect-only. */
void md_desktop_access_init(MdDesktopAccess *desktop, bool automatic);
void md_desktop_access_update(MdDesktopAccess *desktop, uint32_t grants);

/* Request-scoped holders (MCP HTTP POSTs) carry no end-of-session signal, so
 * the lease outlives the last one by grace_ms: a burst enables once and
 * restores once. busy covers holders that do signal their end (in-flight
 * requests, open streams). The owner calls again with SYNC from its own
 * event loop when md_desktop_access_grace_left() reaches 0; nothing here
 * sleeps or polls. Ending the scope with update(…, 0) also ends the grace.
 * now_ms is md_now_ms(). The caller serializes, as for update. */
void md_desktop_access_hold(MdDesktopAccess *desktop, bool busy, MdDesktopHold event,
                            int64_t now_ms);
/* Milliseconds until a pending grace ends (0: due now), or -1 if none. */
int64_t md_desktop_access_grace_left(const MdDesktopAccess *desktop, int64_t now_ms);
cJSON *md_desktop_access_json(MdDesktopAccessStatus status);
#endif
