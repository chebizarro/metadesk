#ifndef MD_HOST_ACCESS_H
#define MD_HOST_ACCESS_H
#include "session.h"
#include "desktop_access.h"
#include "nostr.h"
#include <pthread.h>
#define MD_HOST_ACCESS_LIMIT 16
#define MD_HOST_REMEMBERED_PRINCIPALS 4096
#define MD_HOST_REMEMBERED_IDS 32
#define MD_HOST_ATTENDED_IDS 256
#define MD_HOST_BUSY_PER_SECOND 8

typedef struct MdHostPrincipal MdHostPrincipal;
typedef struct {
    char id[MD_SESSION_REQUEST_ID_LEN + 1];
    int64_t retain_until;
} MdHostReplayId;
typedef enum {
    MD_HOST_ADMISSION_DROP = -1, MD_HOST_ADMISSION_RESERVED = 0, MD_HOST_ADMISSION_BUSY = 1,
    MD_HOST_ADMISSION_HELD = 2,
} MdHostAdmission;
#define MD_HOST_ACCESS_CAPS (MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT | MD_CAP_MONITOR | MD_CAP_CLIPBOARD)
typedef enum { MD_HOST_PENDING, MD_HOST_REMEMBERING, MD_HOST_APPROVED } MdHostRequestState;
typedef enum { MD_HOST_GRANT_NONE, MD_HOST_GRANT_ONCE, MD_HOST_GRANT_REMEMBERED } MdHostGrantSource;
typedef struct {
    char peer[65];
    MdSessionRequest request;
    uint32_t granted, features;
    MdHostGrantSource source;
    MdHostRequestState state;
    uint64_t remember_claim; /* internal; never serialized */
} MdHostRequest;
typedef struct {
    char generation[33];
    uint64_t revision;
    bool managed;
    char lifecycle[24];
    MdDesktopAccessStatus desktop_access;
    size_t count;
    MdHostRequest requests[MD_HOST_ACCESS_LIMIT];
    bool occupied, revoked;
    bool legacy_reduced;
    uint32_t ceiling, feature_ceiling;
    uint32_t supported_features;
    uint64_t applied_acl_version;
    MdHostRequest active;
    char session_id[64];
} MdHostAccessSnapshot;
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t changed;
    MdHostAccessSnapshot view;
    /* Optional host feature projection, installed before management starts. */
    void *feature_data;
    void (*feature_snapshot)(void *, cJSON *);
    const char *(*feature_stop)(void *, uint32_t, uint64_t);
    /* Capability-policy enabled set: the ceiling for newly granted features. */
    uint32_t (*feature_policy)(void *);
    bool stopped, stop_notified;
    bool active_taken;
    int64_t startup_until; /* armed only on a taken, still-fresh reservation */
    MdHostRequest successor;
    bool live_grants, policy_removed;
    uint64_t grant_revision, availability_revision;
    uint64_t acl_version;
    MdHostPrincipal *remembered[MD_HOST_REMEMBERED_PRINCIPALS];
    struct { char peer[65]; MdHostReplayId replay; } attended[MD_HOST_ATTENDED_IDS];
    uint64_t busy_sent_ns[MD_HOST_BUSY_PER_SECOND];
    size_t busy_next, busy_count;
    struct { void (*notify)(void *); void *data; } observers[8];
    /* One bound viewer. Publishes grant reductions under mu at commit. */
    void (*binding_features)(void *, uint32_t, uint32_t);
    void *binding_features_data;
    char binding_features_id[MD_SESSION_REQUEST_ID_LEN + 1];
} MdHostAccess;
/* All times are Unix seconds. The authenticated request window is checked by
 * the caller; local approval has a strict expires_at boundary (no skew grace).
 * Thread safe. No signer, stream, relay or blocking callback work under this
 * lock; observer hooks only signal nonblocking handles. */
int md_host_access_init(MdHostAccess *a);
/* Set once before publishing the access state to transport threads. */
void md_host_access_set_features(MdHostAccess *a, uint32_t features);
uint32_t md_host_access_features(MdHostAccess *a);
void md_host_access_remove_features(MdHostAccess *a, uint32_t features);
void md_host_access_lifecycle(MdHostAccess *a, bool managed, const char *state);
void md_host_access_feature_changed(MdHostAccess *a);
void md_host_access_availability_changed(MdHostAccess *a);
void md_host_access_desktop(MdHostAccess *a, MdDesktopAccessStatus status);
void md_host_access_destroy(MdHostAccess *a);
/* Fence new work without waking watchers; stop completes the wake phase. */
void md_host_access_fence(MdHostAccess *a);
void md_host_access_stop(MdHostAccess *a);
/* Notification hooks ONLY signal nonblocking wake handles. Called under mu;
 * never reenter the state machine or do I/O that can block. Unwatch joins any
 * notification before its handle is closed. */
int md_host_access_watch(MdHostAccess *a, void (*notify)(void *), void *data);
void md_host_access_unwatch(MdHostAccess *a, void *data);
/* Hook may only narrow a nonblocking projection; no access reentry.
 * Detach with the same data before releasing the binding reference. */
bool md_host_access_watch_binding_features(MdHostAccess *, const char *request_id,
                                           void (*project)(void *, uint32_t, uint32_t), void *);
void md_host_access_unwatch_binding_features(MdHostAccess *, void *);
int md_host_access_enqueue(MdHostAccess *a, const char *peer, const MdSessionRequest *r, int64_t now);
void md_host_access_snapshot(MdHostAccess *a, int64_t now, MdHostAccessSnapshot *out);
/* Wait for a revision change or nearest request deadline, not relay polling.
 * false means service shutdown. */
bool md_host_access_wait(MdHostAccess *a, uint64_t revision);
/* Stale generation/revision always conflict. Exact nonzero known caps must be
 * within requested & supported; no implicit input/agent grant. Remember is
 * two phase: claim -> publish outside lock -> finish. Cancel/expiry can win. */
int md_host_access_decide(MdHostAccess *a, const char *generation, uint64_t revision,
    const char *id, bool approve, bool remember, uint32_t caps, uint32_t supported,
    int64_t now, MdHostRequest *selected);
int md_host_access_decide_features(MdHostAccess *a, const char *generation, uint64_t revision,
    const char *id, bool approve, bool remember, uint32_t caps, uint32_t supported,
    uint32_t features, int64_t now, MdHostRequest *selected);
int md_host_access_remembered(MdHostAccess *a, const MdHostRequest *claim,
                              bool published, int64_t now);
/* Only call with a positive effective remembered grant. Fresh eligible IDs
 * are recorded even if the single active slot is busy. */
MdHostAdmission md_host_access_auto(MdHostAccess *a, const char *peer, const MdSessionRequest *r,
                                   uint32_t caps, int64_t now);
MdHostAdmission md_host_access_auto_features(MdHostAccess *a, const char *peer,
    const MdSessionRequest *r, uint32_t caps, uint32_t features, int64_t now);
/* Call only for a newly recorded BUSY and with a reserved work slot. */
bool md_host_access_allow_busy_reply(MdHostAccess *a, const char *peer, uint64_t now_ns);
/* policy is borrowed under allowlist_mu; NULL cannot promote a successor. */
bool md_host_access_take(MdHostAccess *a, int64_t now, const MdNostrAclView *policy,
                         MdHostRequest *out);
bool md_host_access_expire_successor(MdHostAccess *a, int64_t now, MdHostRequest *out);
bool md_host_access_extend_startup(MdHostAccess *a, const char *id, int64_t now, int64_t until);
bool md_host_access_valid(MdHostAccess *a, const char *request_id);
/* Production remembered admission/commit callers hold allowlist_mu. */
void md_host_access_project(const MdNostrAclView *policy, void *access);
bool md_host_access_prepare(MdHostAccess *a, const char *id, MdSession *session,
                            MdSessionAccept *accept, bool loaded);
bool md_host_access_bound(MdHostAccess *a, const char *id, MdSession *session,
                          const uint8_t *proof, size_t len, bool loaded, uint64_t deadline_ms);
bool md_host_access_permit(MdHostAccess *a, const char *id, uint32_t required);
void md_host_access_release(MdHostAccess *a, const char *id);
/* Joined connection watcher; done is initialized before launch and thereafter
 * read/written only under the access mutex. No I/O in the wake path. */
typedef struct {
    MdSessionGrants grants; /* zero mask means invalid for dispatch */
    bool send_end;          /* an opted-in, bound policy removal */
} MdHostGrantUpdate;
MdHostGrantUpdate md_host_access_grant_update(MdHostAccess *a, const char *id);
bool md_host_access_wait_grants(MdHostAccess *a, const char *id, uint64_t revision,
                               uint64_t *availability_revision, const bool *done, MdHostGrantUpdate *update);
void md_host_access_cancel_wait(MdHostAccess *a, bool *done);
void md_host_access_cancel(MdHostAccess *a, const char *peer, const char *id);
void md_host_access_revoke_peer(MdHostAccess *a, const char *peer);
int md_host_access_kick(MdHostAccess *a, const char *generation, uint64_t revision, const char *session_id);
#endif
