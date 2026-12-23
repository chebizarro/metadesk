#ifndef MD_DESKTOP_ACCESS_H
#define MD_DESKTOP_ACCESS_H
#include <stdbool.h>
#include <stdint.h>
#include <cjson/cJSON.h>

typedef struct {
    const char *state;
    const char *reason;
    bool restart_may_be_needed;
} MdDesktopAccessStatus;

typedef struct {
    bool automatic, active;
    int dir, lock;
    MdDesktopAccessStatus status;
} MdDesktopAccess;

/* One bound session per streaming host. The caller serializes transitions;
 * passing grants without AGENT ends the scope (including revocation/kick).
 * With automatic=false even crash recovery is detect-only. */
void md_desktop_access_init(MdDesktopAccess *desktop, bool automatic);
void md_desktop_access_update(MdDesktopAccess *desktop, uint32_t grants);
cJSON *md_desktop_access_json(MdDesktopAccessStatus status);
#endif
