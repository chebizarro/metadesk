#include "managed_store_controller.h"
#include "nostr.h"
#include "host_presence.h"
#include "platform.h"
#include "md_time.h"
#include "log.h"
#define MD_LOG_TAG "managed-store"
#include <jansson.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COORDINATE_LIMIT (MD_STORE_MAX_HOSTS + 3)

typedef struct Document {
    struct Document *next;
    MdStoreController *owner;
    MdNostrDocument *subscription;
    char *coordinate;
    bool dropped;
    uint64_t eose[MD_RELAY_TARGET_MAX];
    MdDocumentHistory histories[MD_RELAY_TARGET_MAX];
} Document;

typedef struct {
    char key[65], nonce[33], fips_node[MD_FIPS_EMBED_NPUB_MAX];
    int64_t issued;
    uint64_t expiry, pending, requested_until;
    unsigned age_minutes;
    bool due;
} PresenceRow;

struct MdStoreController {
    pthread_t presence_thread;
    MdNostr *presence_bridge;
    CancelContextResult presence_cancel;
    MdSignerCancel *presence_signer_cancel;
    bool presence_listening;
    bool presence_started, presence_stopping, presence_busy, presence_visible, presence_refresh, presence_reload;
    uint64_t presence_generation, presence_next;
    PresenceRow presence[MD_PRESENCE_REFRESH_LIMIT];
    size_t presence_count;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    MdAccountBinding *client;
    MdManagedStore *store;
    MdNostr *bridge;
    Document *documents;
    size_t count;
    const char *fetch[MD_RELAY_TARGET_MAX], *write[MD_RELAY_TARGET_MAX];
    size_t nfetch, nwrite;
    struct { const char *coordinate, *relay; char id[65]; } pending[MD_RELAY_TARGET_MAX];
    void (*changed)(void *), (*presence_changed)(void *);
    void *data;
};

static void notify(MdStoreController *c) { if (c->changed) c->changed(c->data); }
static void notify_presence(MdStoreController *c) {
    if (c->presence_changed) c->presence_changed(c->data);
    else notify(c);
}

void md_store_controller_on_presence_changed(MdStoreController *c, void (*changed)(void *)) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->presence_changed = changed;
    pthread_mutex_unlock(&c->mu);
}
typedef struct {
    MdStoreController *c;
    uint64_t generation;
    const PresenceRow *row;
} PresenceAttempt;

static bool presence_current(void *data) {
    PresenceAttempt *a = data;
    MdStoreController *c = a->c;
    pthread_mutex_lock(&c->mu);
    bool current = c->presence_visible && c->presence_bridge && c->presence_generation == a->generation && !c->presence_reload;
    pthread_mutex_unlock(&c->mu);
    return current;
}

static bool presence_wait_reply(void *data, uint64_t deadline) {
    PresenceAttempt *a = data;
    MdStoreController *c = a->c;
    bool replied = false;
    pthread_mutex_lock(&c->mu);
    while (c->presence_visible && c->presence_bridge && c->presence_generation == a->generation &&
           !c->presence_reload) {
        for (size_t i = 0; i < c->presence_count; ++i) {
            PresenceRow *row = &c->presence[i];
            if (!strcmp(row->key, a->row->key) && !strcmp(row->nonce, a->row->nonce) &&
                !row->pending && row->expiry) replied = true;
        }
        if (replied || md_cond_timedwait_until(&c->cv, &c->mu, deadline)) break;
    }
    pthread_mutex_unlock(&c->mu);
    return replied;
}

static bool presence_accepting(void *data) {
    MdStoreController *c = data;
    pthread_mutex_lock(&c->mu);
    bool active = c->presence_visible && c->presence_bridge;
    pthread_mutex_unlock(&c->mu);
    return active;
}

static MdSignerCancel *presence_check_context(void *data) {
    MdStoreController *c = data;
    pthread_mutex_lock(&c->mu);
    MdSignerCancel *cancel = md_signer_cancelled(c->presence_signer_cancel) ? NULL :
        md_signer_cancel_ref(c->presence_signer_cancel);
    pthread_mutex_unlock(&c->mu);
    return cancel;
}

static void presence_cancel_locked(MdStoreController *c) {
    md_signer_cancel(c->presence_signer_cancel);
    if (c->presence_cancel.context) c->presence_cancel.cancel(c->presence_cancel.context);
}

static void presence_saved_hosts_changed_locked(MdStoreController *c, const char *coordinate) {
    if (c->presence_visible && !strcmp(coordinate, MD_STORE_HOSTS)) {
        c->presence_reload = true;
        presence_cancel_locked(c);
        pthread_cond_broadcast(&c->cv);
    }
}

static void presence_boundary(bool refresh, void *data) {
    MdStoreController *c = data;
    pthread_mutex_lock(&c->mu);
    if (refresh && c->presence_visible && md_store_controller_presence_eligible(c)) c->presence_refresh = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static void presence_reply(const char *peer, const char *nonce, int64_t issued,
                           const char *fips_node, void *data) {
    MdStoreController *c = data;
    bool changed = false;
    pthread_mutex_lock(&c->mu);
    uint64_t now = md_monotonic_ns();
    int64_t left = MD_PRESENCE_REPLY_TTL - (time(NULL) - issued);
    for (size_t i = 0; c->presence_visible && c->presence_bridge && left > 0 && i < c->presence_count; ++i) {
        PresenceRow *row = &c->presence[i];
        if (!strcmp(peer, row->key) && row->pending > now && !strcmp(nonce, row->nonce) &&
            !md_signer_cancelled(c->presence_signer_cancel)) {
            row->pending = 0;
            row->due = false;
            md_signer_cancel(c->presence_signer_cancel);
            row->issued = issued;
            memcpy(row->fips_node, fips_node, sizeof(row->fips_node));
            row->age_minutes = (unsigned)(MD_PRESENCE_REPLY_TTL - left) / 60;
            row->expiry = now + left * UINT64_C(1000000000);
            changed = true;
            break;
        }
    }
    pthread_cond_broadcast(&c->cv);
    if (changed) notify_presence(c);
    pthread_mutex_unlock(&c->mu);
}

/* Read only the saved-host winner. The eligible signer is in-process, and
 * the document and its projection change under the same controller lock. */
static void presence_reload(MdStoreController *c, bool all) {
    char revision[65], *plain = NULL;
    md_managed_store_read(c->store, MD_STORE_HOSTS, revision, &plain, NULL);
    json_t *winner = plain ? json_loads(plain, 0, NULL) : NULL;
    if (plain) { md_secure_zero(plain, strlen(plain)); free(plain); }
    PresenceRow next[MD_PRESENCE_REFRESH_LIMIT] = {0};
    size_t count = 0, i;
    json_t *entry;
    json_array_foreach(winner, i, entry) {
        if (count == MD_PRESENCE_REFRESH_LIMIT) break;
        const char *tag = json_string_value(json_array_get(entry, 0));
        const char *key = json_string_value(json_array_get(entry, 1));
        if (!tag || strcmp(tag, "p") || !key || strlen(key) != 64 || strspn(key, "0123456789abcdef") != 64)
            continue;
        memcpy(next[count].key, key, 65);
        next[count].due = true;
        for (size_t j = 0; j < c->presence_count; ++j)
            if (!strcmp(c->presence[j].key, key)) {
                next[count] = c->presence[j];
                if (all) next[count].due = true;
                break;
            }
        ++count;
    }
    md_managed_store_discard_plaintext(winner);
    memcpy(c->presence, next, sizeof(next));
    c->presence_count = count;
    c->presence_refresh = c->presence_reload = false;
}

static void *presence_schedule(void *data) {
    MdStoreController *c = data;
    const bool automatic = md_store_controller_presence_eligible(c);
    pthread_mutex_lock(&c->mu);
    while (!c->presence_stopping) {
        if (!c->presence_visible || !c->presence_bridge) {
            pthread_cond_wait(&c->cv, &c->mu);
            continue;
        }
        if (automatic && (c->presence_refresh || c->presence_reload)) presence_reload(c, c->presence_refresh);
        else if (c->presence_reload) {
            memset(c->presence, 0, sizeof(c->presence));
            c->presence_count = 0;
            c->presence_reload = false;
            notify_presence(c);
        }
        uint64_t now = md_monotonic_ns(), wake = UINT64_MAX;
        bool changed = false;
        PresenceRow *send = NULL;
        for (size_t i = 0; i < c->presence_count; ++i) {
            PresenceRow *row = &c->presence[i];
            if (row->expiry && row->expiry <= now) {
                row->expiry = 0; row->issued = 0; row->due = automatic;
                memset(row->fips_node, 0, sizeof(row->fips_node));
                changed = true;
            }
            if (row->pending && row->pending <= now) row->pending = 0;
            if (row->expiry) {
                uint64_t elapsed = MD_PRESENCE_REPLY_TTL * UINT64_C(1000000000) - (row->expiry - now);
                unsigned minutes = (unsigned)(elapsed / UINT64_C(60000000000));
                if (minutes != row->age_minutes) { row->age_minutes = minutes; changed = true; }
                uint64_t display = now + UINT64_C(60000000000) - elapsed % UINT64_C(60000000000);
                if (display < wake) wake = display;
                if (row->expiry < wake) wake = row->expiry;
            }
            if (row->pending && row->pending < wake) wake = row->pending;
            if (row->requested_until && row->requested_until <= now) row->requested_until = 0;
            if (row->requested_until && row->requested_until < wake) wake = row->requested_until;
            if ((row->due || row->requested_until) && !row->pending && !send) send = row;
        }
        if (changed) notify_presence(c);
        if (send && !automatic && !c->presence_listening) {
            /* Only registers and starts the previously idle async pool.
             * Serialize admission with hide/stop; no wait for relay I/O. */
            c->presence_listening = md_nostr_presence_listen(c->presence_bridge);
            if (!c->presence_listening)
                for (size_t i = 0; i < c->presence_count; ++i) c->presence[i].requested_until = 0;
            continue;
        }
        if (send && md_nostr_presence_ready(c->presence_bridge)) {
            if (now >= c->presence_next) {
                send->due = false;
                send->requested_until = 0;
                if (!md_presence_nonce(send->nonce)) continue;
                uint64_t deadline = now + MD_PRESENCE_QUERY_TTL * UINT64_C(1000000000);
                if (!automatic && !(c->presence_signer_cancel = md_signer_cancel_new_until(deadline))) continue;
                send->pending = deadline;
                PresenceRow attempt = *send;
                PresenceAttempt a = {c, c->presence_generation, &attempt};
                MdNostr *bridge = c->presence_bridge;
                c->presence_cancel = md_nostr_publish_context(bridge);
                GoContext *cancel = c->presence_cancel.context;
                MdSignerCancel *signer_cancel = c->presence_signer_cancel;
                c->presence_busy = true;
                pthread_mutex_unlock(&c->mu);
                bool ack = md_nostr_presence_query(bridge, attempt.key, attempt.nonce, cancel, signer_cancel,
                                                   presence_current, presence_wait_reply, &a);
                if (!automatic) presence_wait_reply(&a, attempt.pending);
                if (!ack && presence_current(&a))
                    MD_LOG_D("private presence query not acknowledged");
                pthread_mutex_lock(&c->mu);
                presence_cancel_locked(c);
                if (cancel) go_context_unref(cancel);
                c->presence_cancel.context = NULL;
                md_signer_cancel_free(c->presence_signer_cancel);
                c->presence_signer_cancel = NULL;
                c->presence_busy = false;
                c->presence_next = md_monotonic_ns() + UINT64_C(125000000);
                pthread_cond_broadcast(&c->cv);
                continue;
            }
            if (c->presence_next < wake) wake = c->presence_next;
        }
        if (wake == UINT64_MAX) pthread_cond_wait(&c->cv, &c->mu);
        else md_cond_timedwait_until(&c->cv, &c->mu, wake);
    }
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

bool md_store_controller_presence_eligible(MdStoreController *c) {
    /* External backends have no guaranteed noninteractive contract. */
    return c && md_signer_get_type(md_account_binding_signer(c->client)) == MD_SIGNER_DIRECT_KEY;
}

void md_store_controller_presence_visible(MdStoreController *c, bool visible) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    bool changed = c->presence_visible != visible;
    if (changed) {
        ++c->presence_generation;
        c->presence_visible = visible;
        c->presence_refresh = visible && md_store_controller_presence_eligible(c);
        if (!visible) {
            memset(c->presence, 0, sizeof(c->presence));
            c->presence_count = 0;
            c->presence_reload = false;
            presence_cancel_locked(c);
        }
        pthread_cond_broadcast(&c->cv);
    }
    if (changed && (md_store_controller_presence_eligible(c) || !visible)) notify_presence(c);
    pthread_mutex_unlock(&c->mu);
}

void md_store_controller_presence_refresh(MdStoreController *c) {
    if (!md_store_controller_presence_eligible(c)) return;
    pthread_mutex_lock(&c->mu);
    if (c->presence_visible) {
        md_nostr_presence_reconnect_now(c->presence_bridge);
        c->presence_refresh = true;
        pthread_cond_broadcast(&c->cv);
    }
    pthread_mutex_unlock(&c->mu);
}

bool md_store_controller_presence_check(MdStoreController *c, const char *key) {
    if (!c || md_store_controller_presence_eligible(c) || !key || strlen(key) != 64 ||
        strspn(key, "0123456789abcdef") != 64) return false;
    pthread_mutex_lock(&c->mu);
    bool accepted = false;
    if (c->presence_visible && c->presence_bridge && !c->presence_reload) {
        PresenceRow *row = NULL, *vacant = NULL;
        uint64_t now = md_monotonic_ns();
        for (size_t i = 0; i < c->presence_count; ++i) {
            PresenceRow *p = &c->presence[i];
            if (!strcmp(p->key, key)) { row = p; break; }
            if (p->pending <= now && p->requested_until <= now && (!vacant || p->expiry < vacant->expiry))
                vacant = p;
        }
        if (!row) {
            if (c->presence_count < MD_PRESENCE_REFRESH_LIMIT) vacant = &c->presence[c->presence_count++];
            row = vacant;
            if (row) {
                bool evicted = row->expiry > now;
                *row = (PresenceRow){0};
                memcpy(row->key, key, sizeof(row->key));
                if (evicted) notify_presence(c);
            }
        }
        if (row && row->pending <= now && row->requested_until <= now) {
            row->requested_until = now + MD_PRESENCE_QUERY_TTL * UINT64_C(1000000000);
            md_nostr_presence_reconnect_now(c->presence_bridge);
            accepted = true;
            pthread_cond_broadcast(&c->cv);
        }
    }
    pthread_mutex_unlock(&c->mu);
    return accepted;
}

size_t md_store_controller_presence_snapshot(MdStoreController *c, MdPresenceObservation *out) {
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    uint64_t now = md_monotonic_ns();
    size_t count = 0;
    for (size_t i = 0; c->presence_visible && !c->presence_reload && i < c->presence_count; ++i)
        if (c->presence[i].expiry > now) {
            memcpy(out[count].key, c->presence[i].key, 65);
            memcpy(out[count].fips_node, c->presence[i].fips_node, sizeof(out[count].fips_node));
            out[count].expires_ns = c->presence[i].expiry;
            out[count++].issued = c->presence[i].issued;
        }
    pthread_mutex_unlock(&c->mu);
    return count;
}

bool md_presence_seen_on_lan(const MdPresenceObservation *observation, uint64_t now_ns,
                             const MdFipsLanSnapshot *lan) {
    if (!observation || !observation->fips_node[0] || observation->expires_ns <= now_ns || !lan) return false;
    for (size_t i = 0; i < lan->count; ++i)
        if (lan->nodes[i].count && !strcmp(lan->nodes[i].npub, observation->fips_node)) return true;
    return false;
}

static void route_changed(void *data) {
    MdStoreController *c = data;
    pthread_mutex_lock(&c->mu);
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    notify(c);
}

static Document *find(MdStoreController *c, const char *coordinate) {
    for (Document *p = c->documents; p; p = p->next)
        if (!strcmp(p->coordinate, coordinate)) return p;
    return NULL;
}

static MdStoreSync sync_locked(MdStoreController *c, Document *p, bool connected_only) {
    if (!p || !c->nfetch || !md_account_binding_is_current(c->client)) return MD_SYNC_OFFLINE;
    if (p->dropped) return MD_SYNC_REPLAY_NEEDED;
    if (!p->subscription) return MD_SYNC_OFFLINE;
    MdStoreSync state = MD_SYNC_READY;
    bool connected = false;
    for (size_t i = 0; i < c->nfetch; ++i) {
        uint64_t generation = md_nostr_document_generation(c->bridge, c->fetch[i]);
        if (!generation) {
            if (!connected_only) state = MD_SYNC_OFFLINE;
            continue;
        }
        connected = true;
        if (generation != p->eose[i]) {
            if (state == MD_SYNC_READY) state = MD_SYNC_CATCHUP;
            continue;
        }
        switch (p->histories[i]) {
        case MD_DOCUMENT_EOSE: break;
        case MD_DOCUMENT_AUTH_PENDING: return MD_SYNC_AUTH_PENDING;
        case MD_DOCUMENT_AUTH_REFUSED: return MD_SYNC_AUTH_REFUSED;
        case MD_DOCUMENT_INCOMPLETE: return MD_SYNC_REPLAY_NEEDED;
        case MD_DOCUMENT_REFUSED: return MD_SYNC_REFUSED;
        case MD_DOCUMENT_RECOVERING: if (state == MD_SYNC_READY) state = MD_SYNC_CATCHUP; break;
        }
    }
    return connected ? state : MD_SYNC_OFFLINE;
}

static void receive_event(const char *relay, const char *event, void *data) {
    Document *p = data;
    MdStoreController *c = p->owner;
    pthread_mutex_lock(&c->mu);
    MdStoreResult r = event ? md_managed_store_receive(c->store, p->coordinate, event, time(NULL)) : MD_STORE_IO;
    if (r == MD_STORE_OK) presence_saved_hosts_changed_locked(c, p->coordinate);
    /* A relay's reconnect cursor advanced before local admission. Do not
     * let a later EOSE unlock edits when the missing event may be skipped. */
    if (r == MD_STORE_IO || r == MD_STORE_SIGNER) {
        p->dropped = true;
        pthread_cond_broadcast(&c->cv);
    }
    pthread_mutex_unlock(&c->mu);
    if (r == MD_STORE_INVALID || r == MD_STORE_LIMIT || r == MD_STORE_CLOCK) {
        MD_LOG_W("ignored management event from %s (%s)", relay,
            r == MD_STORE_CLOCK ? "future timestamp" : r == MD_STORE_LIMIT ? "size limit" : "invalid event");
        return;
    }
    if (r != MD_STORE_UNCHANGED) notify(c);
}

static void boundary(const char *relay, uint64_t generation, MdDocumentHistory status, void *data) {
    Document *p = data;
    MdStoreController *c = p->owner;
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0; i < c->nfetch; ++i) {
        if (strcmp(c->fetch[i], relay)) continue;
        p->eose[i] = generation;
        p->histories[i] = status;
        if (status == MD_DOCUMENT_INCOMPLETE) p->dropped = true;
        pthread_cond_broadcast(&c->cv);
        break;
    }
    pthread_mutex_unlock(&c->mu);
    notify(c);
}

static void negative_ok(const char *relay, const char *id, bool ok, const char *reason, void *data) {
    if (ok || !id) return; /* A correlated positive result commits in the waiting publisher. */
    MdStoreController *c = data;
    bool applied = false;
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0; i < c->nwrite; ++i) {
        if (!c->pending[i].coordinate || strcmp(relay, c->pending[i].relay) || strcmp(id, c->pending[i].id)) continue;
        MdStoreRelayResult outcome = reason && !strncmp(reason, "auth-required:", 14) ?
            MD_STORE_RELAY_AUTH_REQUIRED : MD_STORE_RELAY_REJECTED;
        md_managed_store_record_result(c->store, c->pending[i].coordinate, relay, id, outcome);
        applied = true;
        break;
    }
    pthread_mutex_unlock(&c->mu);
    if (applied) notify(c);
}

static bool subscribe(Document *p) {
    MdStoreController *c = p->owner;
    if (!c->bridge) return true;
    pthread_mutex_lock(&c->mu);
    char *filter = md_managed_store_filter(c->store, p->coordinate);
    pthread_mutex_unlock(&c->mu);
    p->subscription = md_nostr_document_open(c->bridge, filter, receive_event, boundary, p);
    free(filter);
    return p->subscription != NULL;
}

bool md_store_controller_watch(MdStoreController *c, const char *coordinate) {
    if (!c || !coordinate) return false;
    Document *p = find(c, coordinate);
    if (p) return p->subscription || !c->bridge || subscribe(p);
    if (c->count >= COORDINATE_LIMIT) return false;
    pthread_mutex_lock(&c->mu);
    char *filter = md_managed_store_filter(c->store, coordinate);
    pthread_mutex_unlock(&c->mu);
    if (!filter) return false;
    free(filter);
    p = calloc(1, sizeof(*p));
    if (!p) return false;
    p->coordinate = strdup(coordinate);
    if (!p->coordinate) { free(p); return false; }
    p->owner = c;
    p->next = c->documents;
    c->documents = p;
    ++c->count;
    return subscribe(p);
}

static void stop(MdStoreController *c) {
    if (!c->bridge) return;
    pthread_mutex_lock(&c->mu);
    c->presence_bridge = NULL;
    c->presence_listening = false;
    c->presence_reload = false;
    presence_cancel_locked(c);
    memset(c->presence, 0, sizeof(c->presence));
    c->presence_count = 0;
    ++c->presence_generation;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    md_nostr_stop(c->bridge);
    pthread_mutex_lock(&c->mu);
    while (c->presence_busy) pthread_cond_wait(&c->cv, &c->mu);
    pthread_mutex_unlock(&c->mu);
    for (Document *p = c->documents; p; p = p->next) {
        md_nostr_document_close(p->subscription);
        p->subscription = NULL;
        memset(p->eose, 0, sizeof(p->eose));
        memset(p->histories, 0, sizeof(p->histories));
        p->dropped = false;
    }
    md_nostr_destroy(c->bridge);
    c->bridge = NULL;
    c->nfetch = c->nwrite = 0;
    memset(c->pending, 0, sizeof(c->pending));
}

bool md_store_controller_replay(MdStoreController *c, const char *coordinate) {
    Document *p = c && coordinate ? find(c, coordinate) : NULL;
    if (!p || !c->bridge) return false;
    md_nostr_document_close(p->subscription);
    p->subscription = NULL;
    memset(p->eose, 0, sizeof(p->eose));
    memset(p->histories, 0, sizeof(p->histories));
    p->dropped = false;
    bool ok = subscribe(p);
    notify(c);
    return ok;
}

MdStoreController *md_store_controller_open(MdAccountBinding *client, const char *directory,
    void (*changed)(void *), void *data) {
    MdManagedStore *store = md_managed_store_open(client, directory);
    if (!store) return NULL;
    MdStoreController *c = calloc(1, sizeof(*c));
    if (!c || pthread_mutex_init(&c->mu, NULL)) { free(c); md_managed_store_close(store); return NULL; }
    if (md_cond_init_monotonic(&c->cv)) {
        pthread_mutex_destroy(&c->mu); free(c); md_managed_store_close(store); return NULL;
    }
    c->client = md_account_binding_ref(client);
    c->store = store;
    c->changed = changed;
    c->data = data;
    if (pthread_create(&c->presence_thread, NULL, presence_schedule, c)) {
        md_store_controller_close(c);
        return NULL;
    }
    c->presence_started = true;
    if (!md_store_controller_watch(c, MD_STORE_HOSTS) || !md_store_controller_watch(c, MD_STORE_FAVORITES) ||
        !md_store_controller_watch(c, MD_STORE_MANAGEMENT)) { md_store_controller_close(c); return NULL; }
    return c;
}

void md_store_controller_close(MdStoreController *c) {
    if (!c) return;
    stop(c);
    if (c->presence_started) {
        pthread_mutex_lock(&c->mu);
        c->presence_stopping = true;
        pthread_cond_broadcast(&c->cv);
        pthread_mutex_unlock(&c->mu);
        pthread_join(c->presence_thread, NULL);
    }
    while (c->documents) {
        Document *p = c->documents;
        c->documents = p->next;
        free(p->coordinate);
        free(p);
    }
    md_managed_store_close(c->store);
    md_account_binding_release(c->client);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

bool md_store_controller_start(MdStoreController *c, const MdRelayPlan *bootstrap) {
    if (!c) return false;
    stop(c);
    if (!bootstrap || !bootstrap->count) { notify(c); return true; }
    if (bootstrap->count > MD_RELAY_TARGET_MAX) return false;
    MdIdentity own = {0};
    char *pk = NULL;
    if (md_signer_get_pubkey(md_account_binding_signer(c->client), &pk) != MD_SIGNER_OK || !pk || strlen(pk) != 64) {
        free(pk);
        return false;
    }
    memcpy(own.pubkey, pk, sizeof(own.pubkey));
    free(pk);
    const char *urls[MD_RELAY_TARGET_MAX];
    for (size_t i = 0; i < bootstrap->count; ++i) urls[i] = bootstrap->target[i].url;
    MdNostrConfig cfg = {.owner = c->client, .relay_urls = urls, .relay_count = (int)bootstrap->count,
        .bootstrap_plan = bootstrap, .session_peer = &own, .managed_documents = true};
    MdNostrCallbacks callbacks = {.on_owner_revoked = route_changed, .owner_userdata = c,
                                  .on_document_route = route_changed, .on_document_ok = negative_ok,
                                  .document_userdata = c};
    if (c->presence_started) {
        callbacks.presence_reply = presence_reply;
        callbacks.presence_boundary = presence_boundary;
        callbacks.presence_accepting = presence_accepting;
        if (!md_store_controller_presence_eligible(c)) callbacks.presence_check_context = presence_check_context;
        callbacks.presence_userdata = c;
    }
    c->bridge = md_nostr_create(&cfg, &callbacks);
    bool good = c->bridge != NULL;
    if (good) {
        pthread_mutex_lock(&c->mu);
        if (c->presence_started) {
            c->presence_bridge = c->bridge;
            c->presence_refresh = c->presence_visible && md_store_controller_presence_eligible(c);
            pthread_cond_broadcast(&c->cv);
        }
        c->nfetch = md_nostr_document_routes(c->bridge, false, c->fetch);
        c->nwrite = md_nostr_document_routes(c->bridge, true, c->write);
        pthread_mutex_unlock(&c->mu);
        for (Document *p = c->documents; p; p = p->next) if (!subscribe(p)) good = false;
    }
    notify(c);
    return good;
}

MdStoreSync md_store_controller_sync(MdStoreController *c, const char *d) {
    if (!c || !d) return MD_SYNC_OFFLINE;
    pthread_mutex_lock(&c->mu);
    MdStoreSync sync = sync_locked(c, find(c, d), false);
    pthread_mutex_unlock(&c->mu);
    return sync;
}

bool md_store_controller_review_ready(MdStoreController *c, const char *d) {
    if (!c || !d) return false;
    pthread_mutex_lock(&c->mu);
    bool ready = sync_locked(c, find(c, d), true) == MD_SYNC_READY;
    pthread_mutex_unlock(&c->mu);
    return ready;
}

MdStoreSync md_store_controller_wait(MdStoreController *c, const char *d, uint64_t deadline) {
    if (!c || !d) return MD_SYNC_OFFLINE;
    pthread_mutex_lock(&c->mu);
    Document *p = find(c, d);
    MdStoreSync state;
    while ((state = sync_locked(c, p, false)) == MD_SYNC_CATCHUP || state == MD_SYNC_AUTH_PENDING)
        if (md_cond_timedwait_until(&c->cv, &c->mu, deadline) != 0) break;
    pthread_mutex_unlock(&c->mu);
    return state;
}

MdStoreResult md_store_controller_read(MdStoreController *c, const char *d,
    char revision[65], char **winner, char **draft) {
    if (!c) return MD_STORE_INVALID;
    pthread_mutex_lock(&c->mu);
    MdStoreResult r = md_managed_store_read(c->store, d, revision, winner, draft);
    pthread_mutex_unlock(&c->mu);
    return r;
}

static MdStoreResult refresh_barrier(MdStoreController *c, Document *p) {
    if (!p) return MD_STORE_INVALID;
    bool ready = sync_locked(c, p, false) == MD_SYNC_READY;
    MdStoreResult r = md_managed_store_backfill(c->store, p->coordinate, ready);
    return r != MD_STORE_OK ? r : ready ? MD_STORE_OK : MD_STORE_NOT_READY;
}

MdStoreResult md_store_controller_edit(MdStoreController *c, const char *d,
    MdStoreEdit edit, const char *revision, const char *text) {
    if (!c || !d) return MD_STORE_INVALID;
    pthread_mutex_lock(&c->mu);
    MdStoreResult r = refresh_barrier(c, find(c, d));
    if (r == MD_STORE_OK) {
        int64_t now = time(NULL);
        switch (edit) {
        case MD_EDIT_STAGE: r = md_managed_store_stage(c->store, d, revision, text, c->write, c->nwrite, now); break;
        case MD_EDIT_KEEP_REMOTE: r = md_managed_store_keep_remote(c->store, d, revision, now); break;
        case MD_EDIT_REAPPLY: r = md_managed_store_reapply(c->store, d, revision, text, c->write, c->nwrite, now); break;
        case MD_EDIT_REPLACE_INVALID: r = md_managed_store_replace_invalid(c->store, d, revision, text, c->write, c->nwrite, now); break;
        default: r = MD_STORE_INVALID;
        }
    }
    pthread_mutex_unlock(&c->mu);
    notify(c);
    return r;
}

MdStoreResult md_store_controller_flush(MdStoreController *c, const char *d) {
    if (!c || !d) return MD_STORE_INVALID;
    for (size_t i = 0; i < c->nwrite; ++i) {
        pthread_mutex_lock(&c->mu);
        MdStoreResult r = refresh_barrier(c, find(c, d));
        char *wire = NULL;
        if (r == MD_STORE_OK) r = md_managed_store_outgoing(c->store, d, c->write[i], &wire);
        if (wire) {
            json_t *j = json_loads(wire, 0, NULL);
            const char *id = json_string_value(json_object_get(j, "id"));
            if (id && strlen(id) == 64) {
                memcpy(c->pending[i].id, id, 65);
                c->pending[i].coordinate = find(c, d)->coordinate;
                c->pending[i].relay = c->write[i];
            } else { free(wire); wire = NULL; r = MD_STORE_INVALID; }
            json_decref(j);
        }
        pthread_mutex_unlock(&c->mu);
        if (!wire && r != MD_STORE_OK && r != MD_STORE_UNCHANGED && r != MD_STORE_INVALID &&
            r != MD_STORE_PENDING && r != MD_STORE_PARTIAL) return r;
        if (!wire) continue;
        MdDocumentSendResult result = md_nostr_document_send(c->bridge, c->write[i], wire);
        free(wire);
        if (result == MD_DOCUMENT_ACKNOWLEDGED) {
            pthread_mutex_lock(&c->mu);
            r = md_managed_store_record_result(c->store, d, c->write[i], c->pending[i].id,
                                               MD_STORE_RELAY_ACKNOWLEDGED);
            if (r == MD_STORE_OK) presence_saved_hosts_changed_locked(c, d);
            pthread_mutex_unlock(&c->mu);
            if (r == MD_STORE_IO || r == MD_STORE_REVOKED) { notify(c); return r; }
        }
    }
    char revision[65];
    MdStoreResult r = md_store_controller_read(c, d, revision, NULL, NULL);
    notify(c);
    return r;
}

char *md_store_controller_recents(MdStoreController *c) {
    if (!c) return NULL;
    pthread_mutex_lock(&c->mu);
    char *s = md_managed_store_recents(c->store);
    pthread_mutex_unlock(&c->mu);
    return s;
}

MdStoreResult md_store_controller_record(MdStoreController *c, const char *key, MdRecentOutcome outcome) {
    if (!c) return MD_STORE_INVALID;
    pthread_mutex_lock(&c->mu);
    MdStoreResult r = md_managed_store_record(c->store, key, time(NULL), outcome);
    pthread_mutex_unlock(&c->mu);
    notify(c);
    return r;
}
