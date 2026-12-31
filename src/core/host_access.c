#include "host_access.h"
#include "md_time.h"
#include <openssl/rand.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>

struct MdHostPrincipal {
    char peer[65];
    MdHostReplayId ids[MD_HOST_REMEMBERED_IDS];
    int64_t retain_until;
    uint64_t last_busy_ns;
    bool sent_busy;
};

/* All replay state shares the access lock, so an attended tombstone and
 * inbox insertion are committed together. Never prune based on ACL changes. */
static MdHostPrincipal *principal(MdHostAccess *a, const char *peer,
                                  int64_t now, bool create) {
    MdHostPrincipal **free_slot = NULL, **expired_slot = NULL;
    for (size_t i = 0; i < MD_HOST_REMEMBERED_PRINCIPALS; ++i) {
        MdHostPrincipal **slot = &a->remembered[i];
        if (!*slot) {
            if (!free_slot) free_slot = slot;
            break; /* Allocations are dense; expired slots are reused in place. */
        }
        if (!strcmp((*slot)->peer, peer)) return *slot;
        if (!expired_slot && now > (*slot)->retain_until) expired_slot = slot;
    }
    if (!create) return NULL;
    if (expired_slot) {
        memset(*expired_slot, 0, sizeof(**expired_slot));
        free_slot = expired_slot;
    } else if (free_slot) {
        *free_slot = calloc(1, sizeof(**free_slot));
    }
    if (!free_slot || !*free_slot) return NULL;
    memcpy((*free_slot)->peer, peer, 65);
    return *free_slot;
}

static bool replay_live(const MdHostReplayId *id, int64_t now) {
    return id->id[0] && now <= id->retain_until;
}

static void record(MdHostReplayId *id, const MdSessionRequest *r) {
    memcpy(id->id, r->request_id, sizeof(id->id));
    id->retain_until = r->expires_at + MD_SESSION_CLOCK_SKEW_S;
}

static bool remembered_seen(const MdHostPrincipal *p, const char *id, int64_t now) {
    if (p && now <= p->retain_until)
        for (size_t i = 0; i < MD_HOST_REMEMBERED_IDS; ++i)
            if (replay_live(&p->ids[i], now) && !strcmp(p->ids[i].id, id)) return true;
    return false;
}

/* Look up a replay and optionally find a reusable slot in the same scan. */
static bool attended_seen(MdHostAccess *a, const char *peer, const char *id,
                          int64_t now, size_t *available) {
    if (available) *available = MD_HOST_ATTENDED_IDS;
    for (size_t i = 0; i < MD_HOST_ATTENDED_IDS; ++i) {
        if (replay_live(&a->attended[i].replay, now)) {
            if (!strcmp(a->attended[i].peer, peer) && !strcmp(a->attended[i].replay.id, id)) return true;
        } else if (available && *available == MD_HOST_ATTENDED_IDS) {
            *available = i;
        }
    }
    return false;
}

static bool slot_valid(MdHostAccess *, const char *);

static void project_binding_features(MdHostAccess *a) {
    if (a->binding_features) {
        bool valid = slot_valid(a, a->binding_features_id);
        a->binding_features(a->binding_features_data, valid ? a->view.active.features : 0,
                            valid ? a->view.active.granted : 0);
    }
}

static void changed(MdHostAccess *a) {
    project_binding_features(a);
    ++a->view.revision;
    pthread_cond_broadcast(&a->changed);
    for (size_t i=0; i<8; ++i) if (a->observers[i].notify)
        a->observers[i].notify(a->observers[i].data);
}
bool md_host_access_watch_binding_features(MdHostAccess *a, const char *id,
                                            void (*project)(void *, uint32_t, uint32_t), void *data) {
    pthread_mutex_lock(&a->mu);
    bool ok = !a->binding_features && a->view.session_id[0] && slot_valid(a,id);
    if (ok) {
        a->binding_features = project;
        a->binding_features_data = data;
        snprintf(a->binding_features_id,sizeof(a->binding_features_id),"%s",id);
        project_binding_features(a);
    }
    pthread_mutex_unlock(&a->mu);
    return ok;
}

void md_host_access_unwatch_binding_features(MdHostAccess *a, void *data) {
    pthread_mutex_lock(&a->mu);
    if (a->binding_features && a->binding_features_data == data) {
        a->binding_features(data,0,0);
        a->binding_features = NULL;
        a->binding_features_data = NULL;
    }
    pthread_mutex_unlock(&a->mu);
}

void md_host_access_feature_changed(MdHostAccess *a) {
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    if (!a->stopped) changed(a);
    pthread_mutex_unlock(&a->mu);
}
void md_host_access_availability_changed(MdHostAccess *a) {
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    if (!a->stopped) {
        a->availability_revision++;
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
}
static void remove_at(MdHostAccess *a, size_t i) {
    memmove(&a->view.requests[i], &a->view.requests[i+1],
            (--a->view.count - i) * sizeof(a->view.requests[0]));
    memset(&a->view.requests[a->view.count], 0, sizeof(a->view.requests[0]));
    changed(a);
}
static void expire(MdHostAccess *a, int64_t now) {
    for (size_t i = 0; i < a->view.count;) {
        if (now >= a->view.requests[i].request.expires_at) remove_at(a, i);
        else ++i;
    }
}
static int find(MdHostAccess *a, const char *id) {
    for (size_t i = 0; i < a->view.count; ++i)
        if (!strcmp(id, a->view.requests[i].request.request_id)) return (int)i;
    return -1;
}
static bool busy(MdHostAccess *a) {
    if (a->view.occupied || a->successor.peer[0]) return true;
    for (size_t i = 0; i < a->view.count; ++i)
        if (a->view.requests[i].state != MD_HOST_PENDING) return true;
    return false;
}
static bool fence(MdHostAccess *a, const char *g, uint64_t rev) {
    return !a->stopped && g && !strcmp(g, a->view.generation) && rev == a->view.revision;
}
int md_host_access_init(MdHostAccess *a) {
    memset(a, 0, sizeof(*a));
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return -1;
    for (size_t i = 0; i < sizeof(bytes); ++i)
        snprintf(a->view.generation + i*2, 3, "%02x", bytes[i]);
    a->view.revision = 1;
    if (pthread_mutex_init(&a->mu, NULL)) return -1;
    if (pthread_cond_init(&a->changed, NULL)) { pthread_mutex_destroy(&a->mu); return -1; }
    return 0;
}
void md_host_access_lifecycle(MdHostAccess *a, bool managed, const char *state) {
    pthread_mutex_lock(&a->mu);
    if (a->view.managed != managed || strcmp(a->view.lifecycle, state)) {
        a->view.managed = managed;
        snprintf(a->view.lifecycle, sizeof(a->view.lifecycle), "%s", state);
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
}
void md_host_access_desktop(MdHostAccess *a, MdDesktopAccessStatus status) {
    pthread_mutex_lock(&a->mu);
    a->view.desktop_access = status;
    changed(a);
    pthread_mutex_unlock(&a->mu);
}
void md_host_access_destroy(MdHostAccess *a) {
    for (size_t i = 0; i < MD_HOST_REMEMBERED_PRINCIPALS && a->remembered[i]; ++i)
        free(a->remembered[i]);
    pthread_cond_destroy(&a->changed);
    pthread_mutex_destroy(&a->mu);
}
static void fence_locked(MdHostAccess *a) {
    if (a->stopped) return;
    a->stopped = true;
    a->successor = (MdHostRequest){0};
    a->view.count = 0;
    a->view.revoked = true;
    a->view.active.granted = a->view.active.features = 0;
    project_binding_features(a);
}
void md_host_access_fence(MdHostAccess *a) {
    pthread_mutex_lock(&a->mu);
    fence_locked(a);
    pthread_mutex_unlock(&a->mu);
}
void md_host_access_stop(MdHostAccess *a) {
    pthread_mutex_lock(&a->mu);
    fence_locked(a);
    if (!a->stop_notified) {
        a->stop_notified = true;
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
}
static bool request_ok(const char *peer, const MdSessionRequest *r, int64_t now) {
    return peer && strlen(peer) == 64 && r && strlen(r->request_id) == 32 &&
        now < r->expires_at && r->expires_at - now <= MD_SESSION_REQUEST_MAX_LIFETIME_S + MD_SESSION_CLOCK_SKEW_S;
}
int md_host_access_enqueue(MdHostAccess *a, const char *peer, const MdSessionRequest *r, int64_t now) {
    if (!request_ok(peer, r, now)) return -1;
    pthread_mutex_lock(&a->mu);
    expire(a, now);
    int rc = -1;
    if (a->stopped || a->view.occupied || a->successor.peer[0] ||
        a->view.count == MD_HOST_ACCESS_LIMIT) goto done;
    for (size_t i = 0; i < a->view.count; ++i)
        if (!strcmp(peer, a->view.requests[i].peer) ||
            !strcmp(r->request_id, a->view.requests[i].request.request_id)) goto done;
    /* Management decisions still address pending rows by ID alone. The
     * in-flight inbox check above keeps that namespace unambiguous. */
    size_t slot;
    if (attended_seen(a, peer, r->request_id, now, &slot) || slot == MD_HOST_ATTENDED_IDS ||
        remembered_seen(principal(a, peer, now, false), r->request_id, now)) goto done;
    memcpy(a->attended[slot].peer, peer, 65);
    record(&a->attended[slot].replay, r);
    MdHostRequest *q = &a->view.requests[a->view.count++];
    *q = (MdHostRequest){ .request = *r };
    memcpy(q->peer, peer, 65);
    changed(a); rc = 0;
done:
    pthread_mutex_unlock(&a->mu); return rc;
}
void md_host_access_snapshot(MdHostAccess *a, int64_t now, MdHostAccessSnapshot *out) {
    pthread_mutex_lock(&a->mu);
    expire(a, now); *out = a->view;
    pthread_mutex_unlock(&a->mu);
}
bool md_host_access_wait(MdHostAccess *a, uint64_t rev) {
    pthread_mutex_lock(&a->mu);
    while (!a->stopped && rev == a->view.revision) {
        int64_t now = (int64_t)time(NULL), next = INT64_MAX;
        expire(a, now);
        if (rev != a->view.revision) break;
        for (size_t i = 0; i < a->view.count; ++i)
            if (a->view.requests[i].request.expires_at < next) next = a->view.requests[i].request.expires_at;
        if (next == INT64_MAX) pthread_cond_wait(&a->changed, &a->mu);
        else { struct timespec deadline = { .tv_sec = (time_t)next };
            pthread_cond_timedwait(&a->changed, &a->mu, &deadline); }
    }
    bool live = !a->stopped;
    pthread_mutex_unlock(&a->mu); return live;
}
void md_host_access_set_features(MdHostAccess *a, uint32_t features) {
    pthread_mutex_lock(&a->mu);
    a->view.supported_features = features & MD_FEATURE_ALL;
    pthread_mutex_unlock(&a->mu);
}

uint32_t md_host_access_features(MdHostAccess *a) {
    pthread_mutex_lock(&a->mu);
    uint32_t features = a->view.supported_features;
    pthread_mutex_unlock(&a->mu);
    return features;
}

void md_host_access_remove_features(MdHostAccess *a, uint32_t features) {
    pthread_mutex_lock(&a->mu);
    if (a->view.supported_features & features) {
        a->view.supported_features &= ~features;
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
}

int md_host_access_decide(MdHostAccess *a, const char *g, uint64_t rev,
    const char *id, bool approve, bool remember, uint32_t caps, uint32_t supported,
    int64_t now, MdHostRequest *selected) {
    return md_host_access_decide_features(a, g, rev, id, approve, remember, caps, supported,
                                          0, now, selected);
}
int md_host_access_decide_features(MdHostAccess *a, const char *g, uint64_t rev,
    const char *id, bool approve, bool remember, uint32_t caps, uint32_t supported,
    uint32_t features, int64_t now, MdHostRequest *selected) {
    pthread_mutex_lock(&a->mu);
    expire(a, now);
    int i = find(a, id), rc = -1;
    if (!fence(a, g, rev) || i < 0 || a->view.requests[i].state != MD_HOST_PENDING) goto done;
    MdHostRequest *q = &a->view.requests[i];
    if (!approve) { if (selected) *selected = *q; remove_at(a, (size_t)i); rc = 0; goto done; }
    if (busy(a) || !caps || (caps & ~(q->request.capabilities & supported & MD_HOST_ACCESS_CAPS))) goto done;
    if (features && (!q->request.live_grants ||
        (features & ~(q->request.features & a->view.supported_features)))) goto done;
    q->granted = caps;
    q->features = features;
    q->source = remember ? MD_HOST_GRANT_NONE : MD_HOST_GRANT_ONCE;
    q->state = remember ? MD_HOST_REMEMBERING : MD_HOST_APPROVED;
    q->remember_claim = remember ? a->view.revision + 1 : 0;
    if (selected) *selected = *q;
    changed(a); rc = 0;
done:
    pthread_mutex_unlock(&a->mu); return rc;
}
int md_host_access_remembered(MdHostAccess *a, const MdHostRequest *claim,
                              bool published, int64_t now) {
    if (!claim || !claim->remember_claim) return -1;
    pthread_mutex_lock(&a->mu);
    expire(a, now);
    int i = find(a, claim->request.request_id), rc = -1;
    if (!a->stopped && i >= 0 && a->view.requests[i].state == MD_HOST_REMEMBERING &&
        a->view.requests[i].remember_claim == claim->remember_claim) {
        a->view.requests[i].remember_claim = 0;
        a->view.requests[i].state = published ? MD_HOST_APPROVED : MD_HOST_PENDING;
        a->view.requests[i].source = published ? MD_HOST_GRANT_REMEMBERED : MD_HOST_GRANT_NONE;
        if (!published) a->view.requests[i].granted = a->view.requests[i].features = 0;
        changed(a); if (published) rc = 0;
    }
    pthread_mutex_unlock(&a->mu); return rc;
}
static void reserve(MdHostAccess *a, const MdHostRequest *q) {
    a->view.active = *q;
    a->view.occupied = true;
    a->view.applied_acl_version = q->source == MD_HOST_GRANT_REMEMBERED ? a->acl_version : 0;
}

static void clear_active(MdHostAccess *a) {
    a->active_taken = false;
    a->startup_until = 0;
    a->view.occupied = a->view.revoked = a->view.legacy_reduced = false;
    a->view.ceiling = a->view.feature_ceiling = 0;
    a->view.applied_acl_version = a->grant_revision = 0;
    a->live_grants = a->policy_removed = false;
    a->view.active = (MdHostRequest){0};
    a->view.session_id[0] = 0;
    changed(a);
}

MdHostAdmission md_host_access_auto(MdHostAccess *a, const char *peer, const MdSessionRequest *r,
                                   uint32_t caps, int64_t now) {
    return md_host_access_auto_features(a, peer, r, caps, 0, now);
}
MdHostAdmission md_host_access_auto_features(MdHostAccess *a, const char *peer,
    const MdSessionRequest *r, uint32_t caps, uint32_t features, int64_t now) {
    if (!request_ok(peer, r, now) || !caps || (caps & ~(r->capabilities & MD_HOST_ACCESS_CAPS)) ||
        (features && (!r->live_grants || (features & ~(r->features & a->view.supported_features)))))
        return MD_HOST_ADMISSION_DROP;
    pthread_mutex_lock(&a->mu);
    MdHostAdmission rc = MD_HOST_ADMISSION_DROP;
    if (a->stopped || attended_seen(a, peer, r->request_id, now, NULL)) goto done;
    MdHostPrincipal *p = principal(a, peer, now, true);
    if (!p || remembered_seen(p, r->request_id, now)) goto done;
    MdHostReplayId *slot = NULL;
    for (size_t i = 0; i < MD_HOST_REMEMBERED_IDS; ++i)
        if (!replay_live(&p->ids[i], now)) { slot = &p->ids[i]; break; }
    if (!slot) goto done;
    record(slot, r);
    if (p->retain_until < slot->retain_until) p->retain_until = slot->retain_until;

    expire(a, now);
    MdHostRequest q = { .request = *r, .granted = caps, .features = features,
        .state = MD_HOST_APPROVED, .source = MD_HOST_GRANT_REMEMBERED };
    memcpy(q.peer, peer, 65);
    if (busy(a)) {
        rc = MD_HOST_ADMISSION_BUSY;
        if (!a->successor.peer[0] && a->view.session_id[0] && !a->view.revoked &&
            !a->view.legacy_reduced && a->view.active.source == MD_HOST_GRANT_REMEMBERED &&
            !strcmp(a->view.active.peer, peer)) {
            a->successor = q;
            changed(a);
            rc = MD_HOST_ADMISSION_HELD;
        }
        goto done;
    }
    reserve(a, &q);
    changed(a);
    rc = MD_HOST_ADMISSION_RESERVED;
done:
    pthread_mutex_unlock(&a->mu);
    return rc;
}

bool md_host_access_allow_busy_reply(MdHostAccess *a, const char *peer, uint64_t now_ns) {
    pthread_mutex_lock(&a->mu);
    MdHostPrincipal *p = principal(a, peer, 0, false);
    bool ok = !a->stopped && p &&
        (!p->sent_busy || now_ns - p->last_busy_ns >= UINT64_C(2000000000)) &&
        (a->busy_count < MD_HOST_BUSY_PER_SECOND ||
         now_ns - a->busy_sent_ns[a->busy_next] >= UINT64_C(1000000000));
    if (ok) {
        p->sent_busy = true;
        p->last_busy_ns = now_ns;
        a->busy_sent_ns[a->busy_next] = now_ns;
        a->busy_next = (a->busy_next + 1) % MD_HOST_BUSY_PER_SECOND;
        if (a->busy_count < MD_HOST_BUSY_PER_SECOND) ++a->busy_count;
    }
    pthread_mutex_unlock(&a->mu);
    return ok;
}
bool md_host_access_expire_successor(MdHostAccess *a, int64_t now, MdHostRequest *out) {
    pthread_mutex_lock(&a->mu);
    bool expired = a->successor.peer[0] && now >= a->successor.request.expires_at;
    if (expired) {
        *out = a->successor;
        a->successor = (MdHostRequest){0};
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
    return expired;
}

static bool covered(const MdNostrAclView *policy, const MdHostRequest *q) {
    return !(q->granted & ~policy->grant(policy->policy, q->peer)) &&
           !(q->features & ~md_nostr_acl_features(policy, q->peer));
}

bool md_host_access_take(MdHostAccess *a, int64_t now, const MdNostrAclView *policy,
                         MdHostRequest *out) {
    pthread_mutex_lock(&a->mu);
    expire(a, now);
    if (a->view.occupied && !a->active_taken && !a->view.session_id[0] &&
        (a->view.revoked || now >= a->view.active.request.expires_at)) clear_active(a);
    if (!a->view.occupied && !a->stopped && a->successor.peer[0] && policy &&
        now < a->successor.request.expires_at) {
        MdHostRequest q = a->successor;
        a->successor = (MdHostRequest){0};
        if (policy->loaded && covered(policy, &q) &&
            md_session_request_freshness(&q.request, now, q.request.issued_at) == MD_SESSION_REQUEST_FRESH)
            reserve(a, &q);
        changed(a);
    }
    if (!a->view.occupied && !a->stopped && !a->successor.peer[0])
        for (size_t i = 0; i < a->view.count; ++i)
            if (a->view.requests[i].state == MD_HOST_APPROVED) {
                reserve(a, &a->view.requests[i]);
                remove_at(a, i); break;
            }
    bool ok = !a->stopped && a->view.occupied && !a->active_taken && !a->view.revoked &&
        now < a->view.active.request.expires_at;
    if (ok) { *out = a->view.active; a->active_taken = true; }
    pthread_mutex_unlock(&a->mu); return ok;
}
static bool slot_valid(MdHostAccess *a, const char *id) {
    return !a->stopped && a->view.occupied && !a->view.revoked && !a->view.legacy_reduced &&
        !strcmp(a->view.active.request.request_id, id);
}

static void revoke(MdHostAccess *a) {
    a->view.revoked = true;
    a->view.active.granted = a->view.active.features = 0;
    changed(a);
}

void md_host_access_project(const MdNostrAclView *policy, void *access) {
    MdHostAccess *a = access;
    pthread_mutex_lock(&a->mu);
    if (a->stopped || policy->version < a->acl_version ||
        (policy->version == a->acl_version && !policy->local_change)) goto done;
    a->acl_version = policy->version;
    if (policy->local_change) changed(a);
    for (size_t i = 0; i < a->view.count;) {
        MdHostRequest *q = &a->view.requests[i];
        if (q->source == MD_HOST_GRANT_REMEMBERED &&
            !covered(policy, q))
            remove_at(a, i);
        else ++i;
    }
    if (a->successor.peer[0] &&
        !covered(policy, &a->successor)) {
        a->successor = (MdHostRequest){0};
        changed(a);
    }
    MdHostRequest *q = &a->view.active;
    if (a->view.occupied && q->source == MD_HOST_GRANT_REMEMBERED) {
        a->view.applied_acl_version = policy->version;
        uint32_t reduced = q->granted & policy->grant(policy->policy, q->peer);
        uint32_t features = q->features & md_nostr_acl_features(policy, q->peer);
        if (!a->view.revoked && (reduced != q->granted || features != q->features)) {
            if (!reduced || !a->view.session_id[0]) {
                a->policy_removed = !reduced;
                revoke(a);
            } else {
                q->granted = reduced;
                q->features = features;
                if (a->live_grants) a->grant_revision++;
                else a->view.legacy_reduced = true;
                changed(a);
            }
        }
    }
done:
    pthread_mutex_unlock(&a->mu);
}

bool md_host_access_permit(MdHostAccess *a, const char *id, uint32_t required) {
    pthread_mutex_lock(&a->mu);
    bool ok = slot_valid(a, id) && (a->view.active.granted & required) == required;
    pthread_mutex_unlock(&a->mu);
    return ok;
}

bool md_host_access_valid(MdHostAccess *a, const char *id) {
    return md_host_access_permit(a, id, 0);
}

bool md_host_access_extend_startup(MdHostAccess *a, const char *id, int64_t now, int64_t until) {
    pthread_mutex_lock(&a->mu);
    const MdSessionRequest *req = &a->view.active.request;
    bool ok = slot_valid(a, id) && a->active_taken && !a->view.session_id[0] &&
        !a->startup_until && req->startup_wait && now < req->expires_at &&
        until > req->expires_at && until - req->issued_at <= MD_SESSION_STARTUP_MAX_S;
    if (ok) a->startup_until = until;
    pthread_mutex_unlock(&a->mu);
    return ok;
}

static bool negotiating(MdHostAccess *a, const char *id, bool loaded, int64_t now) {
    return slot_valid(a, id) && !a->view.session_id[0] &&
        now < (a->startup_until ? a->startup_until : a->view.active.request.expires_at) &&
        (a->view.active.source == MD_HOST_GRANT_ONCE || loaded);
}

bool md_host_access_prepare(MdHostAccess *a, const char *id, MdSession *session,
                            MdSessionAccept *accept, bool loaded) {
    pthread_mutex_lock(&a->mu);
    int64_t now = (int64_t)time(NULL);
    uint64_t now_ms = (uint64_t)md_now_ms();
    uint32_t caps = session->capabilities;
    bool ok = negotiating(a, id, loaded, now) && !a->view.ceiling && caps &&
        (a->view.active.granted & caps) == caps &&
        session->features == a->view.active.features &&
        md_session_prepare_binding(session, accept, now_ms) == 0;
    if (ok) {
        accept->live_grants = a->live_grants = a->view.active.request.live_grants;
        a->view.ceiling = a->view.active.granted = caps;
        a->view.feature_ceiling = session->features;
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
    return ok;
}

bool md_host_access_bound(MdHostAccess *a, const char *id, MdSession *session,
                          const uint8_t *proof, size_t len, bool loaded, uint64_t deadline_ms) {
    pthread_mutex_lock(&a->mu);
    int64_t now = (int64_t)time(NULL);
    uint64_t now_ms = (uint64_t)md_now_ms();
    bool ok = now_ms < deadline_ms && negotiating(a, id, loaded, now) && a->view.ceiling &&
        a->view.active.granted == a->view.ceiling && session->capabilities == a->view.ceiling &&
        a->view.active.features == a->view.feature_ceiling && session->features == a->view.feature_ceiling &&
        md_session_consume_binding(session, proof, len, now_ms) == 0;
    if (ok) {
        snprintf(a->view.session_id, sizeof(a->view.session_id), "%s", session->session_id);
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
    return ok;
}

static MdHostGrantUpdate grant_update(MdHostAccess *a, const char *id) {
    MdHostGrantUpdate update = {0};
    if (slot_valid(a, id)) {
        update.grants = (MdSessionGrants){.revision = a->grant_revision,
            .granted = a->view.active.granted, .features = a->view.active.features};
    } else {
        update.send_end = !a->stopped && a->view.occupied && a->view.session_id[0] &&
            a->live_grants && a->policy_removed && !strcmp(a->view.active.request.request_id, id);
    }
    return update;
}

MdHostGrantUpdate md_host_access_grant_update(MdHostAccess *a, const char *id) {
    pthread_mutex_lock(&a->mu);
    MdHostGrantUpdate update = grant_update(a, id);
    pthread_mutex_unlock(&a->mu);
    return update;
}

bool md_host_access_wait_grants(MdHostAccess *a, const char *id, uint64_t revision,
                               uint64_t *availability_revision, const bool *done,
                               MdHostGrantUpdate *update) {
    pthread_mutex_lock(&a->mu);
    while (!*done && slot_valid(a, id) && revision == a->grant_revision &&
           (!availability_revision || *availability_revision == a->availability_revision))
        pthread_cond_wait(&a->changed, &a->mu);
    bool changed_state = !*done;
    if (changed_state) {
        *update = grant_update(a, id);
        if (availability_revision) *availability_revision = a->availability_revision;
    }
    pthread_mutex_unlock(&a->mu);
    return changed_state;
}

void md_host_access_cancel_wait(MdHostAccess *a, bool *done) {
    pthread_mutex_lock(&a->mu);
    *done = true;
    pthread_cond_broadcast(&a->changed);
    pthread_mutex_unlock(&a->mu);
}

void md_host_access_release(MdHostAccess *a, const char *id) {
    pthread_mutex_lock(&a->mu);
    if (a->view.occupied && !strcmp(a->view.active.request.request_id, id)) clear_active(a);
    pthread_mutex_unlock(&a->mu);
}
void md_host_access_cancel(MdHostAccess *a, const char *peer, const char *id) {
    pthread_mutex_lock(&a->mu);
    int i = find(a, id);
    if (i >= 0 && !strcmp(a->view.requests[i].peer, peer)) remove_at(a, (size_t)i);
    if (!strcmp(a->successor.peer, peer) && !strcmp(a->successor.request.request_id, id)) {
        a->successor = (MdHostRequest){0};
        changed(a);
    }
    if (a->view.occupied && !strcmp(a->view.active.peer, peer) &&
        !strcmp(a->view.active.request.request_id, id) && !a->view.revoked) {
        revoke(a);
    }
    pthread_mutex_unlock(&a->mu);
}
void md_host_access_revoke_peer(MdHostAccess *a, const char *peer) {
    pthread_mutex_lock(&a->mu);
    if (!strcmp(a->successor.peer, peer)) {
        a->successor = (MdHostRequest){0};
        changed(a);
    }
    for (size_t i = 0; i < a->view.count;)
        if (!strcmp(a->view.requests[i].peer, peer)) remove_at(a, i);
        else ++i;
    if (a->view.occupied && !strcmp(a->view.active.peer, peer) && !a->view.revoked) {
        revoke(a);
    }
    pthread_mutex_unlock(&a->mu);
}
int md_host_access_kick(MdHostAccess *a, const char *g, uint64_t rev, const char *id) {
    pthread_mutex_lock(&a->mu);
    int rc = -1;
    if (fence(a, g, rev) && a->view.occupied && !a->view.revoked &&
        a->view.session_id[0] && !strcmp(id, a->view.session_id)) {
        a->successor = (MdHostRequest){0};
        revoke(a); rc = 0;
    }
    pthread_mutex_unlock(&a->mu); return rc;
}

int md_host_access_watch(MdHostAccess *a, void (*notify)(void *), void *data) {
    pthread_mutex_lock(&a->mu);
    int rc = -1;
    for (size_t i=0; i<8; ++i) if (!a->observers[i].notify) {
        a->observers[i].notify=notify; a->observers[i].data=data; rc=0; break;
    }
    pthread_mutex_unlock(&a->mu); return rc;
}
void md_host_access_unwatch(MdHostAccess *a, void *data) {
    pthread_mutex_lock(&a->mu);
    for (size_t i=0; i<8; ++i) if (a->observers[i].data == data) {
        a->observers[i].notify=NULL; a->observers[i].data=NULL;
    }
    pthread_mutex_unlock(&a->mu);
}
