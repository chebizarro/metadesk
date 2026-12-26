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

typedef struct {
    bool automatic, active;
    int dir, lock;
    MdDesktopAccessStatus status;
    /* Last activation status logged at INFO. An activation that reports the
     * same status again (each MCP HTTP request activates) logs at DEBUG. */
    MdDesktopAccessStatus reported;
    bool repeat;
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
cJSON *md_desktop_access_json(MdDesktopAccessStatus status);
#endif
