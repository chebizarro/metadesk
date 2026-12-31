/*
 * metadesk — nostr.c
 * Thin bridge to nostrc library for Nostr protocol operations.
 *
 * PROTOCOL MODEL (NIP-01):
 *   Nostr is event-driven pub/sub over persistent WebSocket connections.
 *   Relay connections last the app's lifetime. This bridge:
 *   1. Creates a NostrSimplePool and connects to all configured relays
 *   2. Registers live subscriptions (REQ) that persist until teardown
 *   3. Routes incoming events to metadesk callbacks asynchronously
 *   4. Publishes events (EVENT) for session signaling and transport info
 *
 * SIGNER INTEGRATION:
 *   All signing and encryption is delegated to MdSigner. The signer
 *   may be direct-key (in-process secp256k1), NIP-46 (remote bunker),
 *   NIP-55L (D-Bus daemon), or NIP-5F (Unix socket daemon).
 *
 *   For backward compatibility, sk_hex in MdNostrConfig creates an
 *   internal direct-key signer automatically.
 *
 * All Nostr primitives (events, keys, encryption, relay I/O) are
 * provided by nostrc (github.com/chebizarro/nostrc).
 */
#include "nostr.h"
#include "managed_store.h"
#include "host_presence.h"
#include <nostr-connection.h>
#include <nostr-subscription.h>
#include <error_codes.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <stdint.h>
#include <pthread.h>
#include <json.h>
#include <cjson/cJSON.h>
#include <jansson.h>
#include "platform.h"
#ifndef _WIN32
#include "private_posix.h"
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#else
#include "win_private.h"
#endif
#include <openssl/evp.h>
#include <go.h>
#include <nostr-kinds.h>
#include "log.h"
#include "md_time.h"
#include "perf.h"
#define MD_LOG_TAG "nostr"

/* Forward declaration — defined after DM helpers, used by auth handler */
static NostrEvent *sign_event_via_signer(MdSigner *signer, NostrEvent *ev);
static NostrEvent *sign_event_cancellable(MdSigner *signer, NostrEvent *ev,
                                          const MdSignerCancel *cancel);
static int publish_signed_json(MdNostr *n, const char *json);
static bool list_append_copy(NostrList *list, const char *tag,
                             const char *value, const char *extra);

/* Helper: parse JSON into a new NostrEvent (replaces old nostr_event_from_json) */
static NostrEvent *event_from_json(const char *json) {
    if (!json) return NULL;
    NostrEvent *ev = nostr_event_new();
    if (!ev) return NULL;
    if (nostr_event_deserialize(ev, json) != 0) {
        nostr_event_free(ev);
        return NULL;
    }
    return ev;
}

/* How a relay last ended the subscription, from the CLOSED reason's NIP-01
 * machine-readable prefix (md-ip2k). Reset by EOSE and by every connection
 * change, so it only ever describes the current connection. */
typedef enum {
    MD_RELAY_CLOSED_NONE = 0, /* no CLOSED since the last EOSE/connection change */
    MD_RELAY_CLOSED_RETRY,    /* "rate-limited:": the relay asks for a later retry */
    MD_RELAY_CLOSED_AUTH,     /* "auth-required:": refused only with no AUTH path */
    MD_RELAY_CLOSED_REFUSED,  /* any other or no prefix: restricted:, blocked:, ... */
} MdRelayClosed;

typedef struct {
    MdNostr *bridge;
    size_t index;
    bool history_done, history_ok; /* allowlist_mu */
    MdRelayClosed closed;          /* allowlist_mu */
    char closed_reason[160];       /* allowlist_mu, for operator logs */
    NostrRelayConnectionState connection_state;
    uint64_t connection_generation; /* allowlist_mu */
    NostrPoolCallbackInfo boundary; /* allowlist_mu: last EOSE/CLOSED in wire order */
    NostrPoolCallbackInfo inbox_boundary; /* work_mu, routed client only */
    bool inbox_closed;                    /* work_mu */
} MdRelayState;

/* Failed/conflicting local publications must not become grants via an echo.
 * Bound retained unconfirmed ids; refuse further edits rather than evict a
 * guard. Successful edits release their slot. */
#define MD_ACL_UNCONFIRMED_MAX 256

typedef struct PublishBatch PublishBatch;
typedef struct ClientDmJob {
    MdNostr *bridge;
    char *json;
    char host[65], id[MD_SESSION_REQUEST_ID_LEN + 1];
    uint64_t deadline;
    MdSignerCancel *cancel;
    bool waiting, done;
    int result;
} ClientDmJob;

enum { REPLY_CONNECTION_MAX = 8, REPLY_CACHE_MAX = 64, REPLY_LOOKUP_MAX = 2 };
typedef struct {
    char author[65];
    uint64_t until;
    MdRelayPlan plan;
} ReplyPlan;

enum { ROUTE_IN = 1, ROUTE_OUT = 2, ROUTE_FETCH = 4, ROUTE_STORE = 8,
       ROUTE_RELAY_LIMIT = MD_RELAY_CONNECTION_MAX };

#define PRESENCE_QUEUE_CAPACITY 16

typedef struct RelayDiscovery RelayDiscovery;

struct MdNostr {
    RelayDiscovery *viewer_discovery;
    bool routed;
    unsigned routes[ROUTE_RELAY_LIMIT]; /* immutable after create */
    char route_peer[65];
    NostrPoolSubscription *inbox_sub, *documents_sub;
    bool quality_preferences;
    bool managed_documents;
    bool live_only_dms;
    uint32_t acl_history_timeout_ms;
    char *quality_cipher; /* allowlist_mu; bounded encrypted NIP-78 winner */
    int64_t quality_created;
    char quality_id[65];
    bool quality_saving;
    MdAccountBinding  *owner;
    MdAccountWatch    *owner_watch;
    MdSigner          *signer;       /* signing backend                     */
    MdSignerCancel    *signer_cancel; /* bridge-local, never closes shared signer */
    char              *pk_hex;       /* our public key, hex                 */
    NostrSimplePool   *pool;         /* nostrc relay pool — persistent conns */
    NostrList         *allowlist;    /* cached NIP-51 allowlist             */
    cJSON             *acl_private_unknown; /* inert private items, preserved on edit */
    pthread_mutex_t    allowlist_mu;
    pthread_mutex_t    deny_write_mu; /* Before allowlist_mu; never held across relay I/O. */
    MdManagedStore    *host_settings;
    MdLocalDeny        local_denies; /* allowlist_mu */
    bool               deny_unreadable; /* immutable after startup */
    pthread_cond_t     allowlist_cv;
    MdNostrAclState    acl_state;
    bool               acl_open, acl_editing;
    bool               acl_review_required, acl_decode_failed;
    bool               acl_sub_failed; /* no REQ was ever issued: FAILED for good */
    uint64_t           acl_version;
    uint64_t           acl_local_version;
    int64_t            acl_created_at;
    char               acl_id[65];
    char               acl_unconfirmed[MD_ACL_UNCONFIRMED_MAX][65];
    size_t             acl_unconfirmed_count;
    MdNostrCallbacks   cbs;          /* event callbacks                     */

    /* Cached relay snapshot — avoids direct access to pool struct internals.
     * Populated once in md_nostr_create() after ensure_relay, before start.
     * Replace with nostrc accessor APIs when available. */
    NostrRelay       **relays;       /* borrowed relay pointers (not owned) */
    size_t             relay_count;
    MdRelayState      *relay_states;
    unsigned           auth_signers; /* work_mu: registrations/attempts retaining n */
    char             **relay_urls;   /* owned copies of URL strings         */

    pthread_mutex_t    work_mu;
    pthread_cond_t     work_cv;
    bool               closing;
    unsigned           active_ops;
    CancelContextResult publish_cancel;
    PublishBatch      *publishes;    /* work_mu; holds joinable relay waits */
    ClientDmJob       *client_sender; /* one client signer job, owns an active op */
    char               client_dispatched[MD_SESSION_REQUEST_ID_LEN + 1]; /* work_mu */
    ReplyPlan         *reply_cache[REPLY_CACHE_MAX]; /* work_mu */
    size_t             reply_connections, reply_lookups; /* work_mu */
    /* Separate ingress budget and replay namespace, same envelope validator. */
    NostrPoolSubscription *presence_sub; /* deny_write_mu for host changes */
    NostrSimplePool *presence_in; /* client only: isolate recovery window from documents */
    NostrRelay *presence_relays[MD_RELAY_TARGET_MAX]; /* borrowed from inbound pool(s) */
    size_t presence_relay_count;
    NostrSimplePool *presence_out; /* only the single purpose's send worker uses it */
    MdRelayPlan presence_bootstrap;
    pthread_t presence_thread;
    bool presence_started, presence_enabled, presence_off_unsaved; /* enabled under work_mu */
    uint64_t presence_revision, presence_epoch;
    uint64_t *presence_eose; /* work_mu, indexed by relay snapshot */
    struct { char *json; MdSignerCancel *cancel; } presence_queue[PRESENCE_QUEUE_CAPACITY];
    size_t presence_head, presence_count, presence_wrap_next, presence_rumor_next;
    char presence_wrap_ids[MD_NOSTR_DM_DEDUP_CAPACITY][65];
    char presence_rumor_ids[MD_NOSTR_DM_DEDUP_CAPACITY][65];
    bool presence_wrap_live[MD_NOSTR_DM_DEDUP_CAPACITY], presence_rumor_live[MD_NOSTR_DM_DEDUP_CAPACITY];
    struct { char peer[65]; uint64_t until; } presence_peers[256];
    uint64_t presence_next;
    pthread_t          dm_thread;
    bool               dm_started;
    bool               dm_busy;
    char              *dm_queue[MD_NOSTR_DM_QUEUE_CAPACITY];
    bool               dm_live[MD_NOSTR_DM_QUEUE_CAPACITY];
    size_t             dm_head, dm_count, dm_reserved;
    /* Wrap replay state is shared by history ingress and the DM worker
     * under work_mu. Rumor replay state is worker-only. */
    char               wrap_ids[MD_NOSTR_DM_DEDUP_CAPACITY][65];
    char               rumor_ids[MD_NOSTR_DM_DEDUP_CAPACITY][65];
    /* Whether each id has been delivered live (post-EOSE) yet. */
    bool               wrap_live[MD_NOSTR_DM_DEDUP_CAPACITY];
    bool               rumor_live[MD_NOSTR_DM_DEDUP_CAPACITY];
    size_t             wrap_next, rumor_next;
    void (*test_hook)(MdNostrTestPoint, void *);
    void *test_userdata;
};

void md_nostr_set_test_hook(MdNostr *n,
    void (*hook)(MdNostrTestPoint, void *), void *userdata) {
    if (!n) return;
    pthread_mutex_lock(&n->work_mu);
    n->test_hook = hook;
    n->test_userdata = userdata;
    pthread_mutex_unlock(&n->work_mu);
}

static void test_point(MdNostr *n, MdNostrTestPoint point) {
    pthread_mutex_lock(&n->work_mu);
    void (*hook)(MdNostrTestPoint, void *) = n->test_hook;
    void *userdata = n->test_userdata;
    pthread_mutex_unlock(&n->work_mu);
    if (hook) hook(point, userdata);
}

static bool operation_begin(MdNostr *n) {
    if (!n) return false;
    pthread_mutex_lock(&n->work_mu);
    bool accepted = !n->closing && (!n->owner || md_account_binding_is_current(n->owner));
    if (accepted) n->active_ops++;
    pthread_mutex_unlock(&n->work_mu);
    if (accepted) test_point(n, MD_NOSTR_TEST_ADMITTED);
    return accepted;
}

static bool is_stopped(MdNostr *n) {
    pthread_mutex_lock(&n->work_mu);
    bool stopped = n->closing || (n->owner && !md_account_binding_is_current(n->owner));
    pthread_mutex_unlock(&n->work_mu);
    return stopped;
}

static bool owns_host(MdNostr *n) {
    return n && !n->routed && (!n->owner || md_account_binding_role(n->owner) == MD_ACCOUNT_HOST);
}
static void owner_revoked(void *data) {
    MdNostr *n = data;
    /* The binding is already invalid. Wake its transport owner before
     * waiting for relay publication workers to drain. */
    if (n->cbs.on_owner_revoked) n->cbs.on_owner_revoked(n->cbs.owner_userdata);
    md_nostr_stop(n);
}

static void operation_end(MdNostr *n) {
    pthread_mutex_lock(&n->work_mu);
    n->active_ops--;
    pthread_cond_broadcast(&n->work_cv);
    pthread_mutex_unlock(&n->work_mu);
}

/* ── Parallel relay publishing ──────────────────────────────── */
typedef struct {
    PublishBatch *batch;
    NostrRelay *relay;
    MdRelayTarget target; /* nonempty only for an owned, reply-only connection */
    pthread_t thread;
} PublishArg;

/* Mutable batch state and list membership are protected by work_mu. The
 * event copy outlives the caller and is read-only for all relay workers. */
struct PublishBatch {
    PublishBatch *next;
    MdNostr *bridge;
    NostrEvent *event;
    size_t started, pending;
    bool waiting, accepted, all_rejected, discovering, client;
    char request_id[MD_SESSION_REQUEST_ID_LEN + 1];
    CancelContextResult request_cancel;
    uint64_t deadline;
    char author[65];
    pthread_t discovery;
    PublishArg jobs[];
};

static void *discover_reply_routes(void *arg);
static void presence_receive(MdNostr *, const char *, const char *, int64_t, uint64_t);

static uint64_t publish_ms_left(uint64_t deadline) {
    uint64_t now = md_monotonic_ns();
    return deadline > now ? (deadline - now) / 1000000ULL : 0;
}

/* Called under work_mu; pending keeps the event and worker handles alive. */
static void publish_finished(PublishBatch *batch, bool accepted, bool rejected) {
    MdNostr *n = batch->bridge;
    batch->accepted |= accepted;
    batch->all_rejected &= rejected;
    if (--batch->pending == 0) {
        if (batch->request_id[0] && !n->closing && n->cbs.on_client_request_result &&
            (batch->accepted || batch->all_rejected))
            n->cbs.on_client_request_result(batch->request_id, batch->accepted, n->cbs.dm_userdata);
        nostr_event_free(batch->event);
        batch->event = NULL;
    }
    pthread_cond_broadcast(&n->work_cv);
}

static uint64_t earlier_deadline(uint64_t reply, uint64_t budget_ns) {
    uint64_t local = md_monotonic_ns() + budget_ns;
    return local < reply ? local : reply;
}

static void *publish_one_thread(void *arg) {
    PublishArg *pa = arg;
    PublishBatch *batch = pa->batch;
    MdNostr *n = batch->bridge;
    NostrRelay *relay = pa->relay;
    bool extra = pa->target.url != NULL;
    if (extra && !is_stopped(n) && publish_ms_left(batch->deadline) &&
        md_relay_probe_auth_until(&pa->target, batch->deadline) != MD_RELAY_AUTH_REQUIRED &&
        !is_stopped(n) && publish_ms_left(batch->deadline)) {
        /* Dedicated outbound transport: no filters, pool reconnect, or AUTH signer. */
        relay = md_relay_target_new(&pa->target);
        uint64_t ms;
        if (relay && (!publish_ms_left(batch->deadline) ||
            !nostr_relay_connect_with_context(relay, n->publish_cancel.context, NULL) ||
            !(ms = publish_ms_left(batch->deadline)) ||
            !nostr_relay_wait_established_with_context(relay,
                (uint32_t)ms, n->publish_cancel.context, NULL))) {
            nostr_relay_free(relay);
            relay = NULL;
        }
    }
    uint64_t ms;
    if (batch->client) {
        uint64_t now = md_monotonic_ns();
        ms = batch->deadline > now ? (batch->deadline - now + 999999) / 1000000 : 0;
    } else ms = publish_ms_left(batch->deadline);
    Error *error = NULL;
    GoContext *cancel = batch->request_cancel.context ? batch->request_cancel.context : n->publish_cancel.context;
    bool request = batch->client && batch->request_id[0];
    if (request && relay && ms) MD_PERF_MARK(request_publish);
    bool accepted = relay && (!batch->deadline || ms) &&
        nostr_relay_publish_and_wait_with_context(relay, batch->event, ms, cancel,
                                                  (extra || batch->client) ? &error : NULL);
    if (request && accepted) MD_PERF_MARK(request_ok);
    if (batch->client && !is_stopped(n)) {
        if (accepted) MD_LOG_I("session DM acknowledged by %s", nostr_relay_get_url_const(relay));
        else MD_LOG_W("session DM not acknowledged by %s: %s", nostr_relay_get_url_const(relay),
                      error && error->message ? error->message : "attempt deadline reached");
    }
    if (extra) {
        nostr_relay_free(relay);
        if (!accepted && !is_stopped(n))
            MD_LOG_W("session reply not acknowledged on inbox relay %s: %s", pa->target.url,
                     error && error->message ? error->message : "unavailable or not eligible");
        free(pa->target.url);
    }
    /* A disconnect/write error does not prove the EVENT never reached the
     * host. Only a correlated negative EVENT OK is an explicit refusal. */
    bool rejected = batch->client && error && error->code != ERR_WEBSOCKET_CLOSED &&
        error->message && !strncmp(error->message, "relay rejected event ", 21);
    if (error) free_error(error);
    pthread_mutex_lock(&n->work_mu);
    if (extra) n->reply_connections--;
    publish_finished(batch, accepted, rejected);
    pthread_mutex_unlock(&n->work_mu);
    return NULL;
}

/* Called with work_mu held, on publish entry/exit and during stop. Workers
 * with a recorded completion no longer need the lock, so joining is safe. */
static void publish_reap_locked(MdNostr *n) {
    PublishBatch **link = &n->publishes;
    while (*link) {
        PublishBatch *batch = *link;
        if (batch->waiting || batch->pending) {
            link = &batch->next;
            continue;
        }
        if (batch->discovering) pthread_join(batch->discovery, NULL);
        for (size_t i = 0; i < batch->started; i++)
            pthread_join(batch->jobs[i].thread, NULL);
        *link = batch->next;
        if (batch->request_cancel.context) go_context_unref(batch->request_cancel.context);
        nostr_event_free(batch->event);
        free(batch);
    }
}

/* Fan out to all relays, but wait only until one accepts or all fail.
 * Other relays continue waiting for their own OK under the bridge context. */
/* A nonempty request_id selects async delivery. Cancellation is best effort
 * but waits for a bounded relay result before the client may stop the bridge. */
static int publish_fanout(MdNostr *n, NostrEvent *ev, const char *author, uint64_t deadline,
                          const char *request_id, const MdSignerCancel *signer_cancel) {
    if (!n || !ev || !n->relay_count) return -1;
    unsigned route = nostr_event_get_kind(ev) == NOSTR_KIND_GIFT_WRAP ? ROUTE_OUT : ROUTE_STORE;
    size_t count = 0;
    for (size_t i = 0; i < n->relay_count; ++i)
        if (!n->routed || (n->routes[i] & route)) count++;
    size_t capacity = count + (author ? REPLY_CONNECTION_MAX : 0);
    if (!count || capacity > (SIZE_MAX - sizeof(PublishBatch)) / sizeof(PublishArg)) return -1;
    PublishBatch *batch = calloc(1, sizeof(*batch) + capacity * sizeof(PublishArg));
    if (!batch) return -1;
    batch->event = nostr_event_copy(ev);
    if (!batch->event) {
        free(batch);
        return -1;
    }

    pthread_mutex_lock(&n->work_mu);
    if (n->closing || (n->owner && !md_account_binding_is_current(n->owner)) ||
        (request_id && (md_signer_cancelled(signer_cancel) || !publish_ms_left(deadline)))) {
        pthread_mutex_unlock(&n->work_mu);
        nostr_event_free(batch->event);
        free(batch);
        return -1;
    }
    publish_reap_locked(n);
    if (request_id && *request_id) {
        batch->request_cancel = go_context_with_cancel(n->publish_cancel.context);
        if (!batch->request_cancel.context) {
            pthread_mutex_unlock(&n->work_mu);
            nostr_event_free(batch->event);
            free(batch);
            return -1;
        }
        /* An earlier EVENT may still be awaiting a diagnostic OK after the
         * host answered. Do not accumulate stale relay waits across outages. */
        for (PublishBatch *old = n->publishes; old; old = old->next)
            if (old->request_cancel.context) old->request_cancel.cancel(old->request_cancel.context);
    }
    batch->bridge = n;
    batch->deadline = deadline;
    batch->client = request_id != NULL;
    batch->all_rejected = true;
    if (request_id) strcpy(batch->request_id, request_id);
    batch->waiting = !request_id || !*request_id;
    batch->next = n->publishes;
    n->publishes = batch;
    for (size_t i = 0; i < n->relay_count; i++) {
        if (n->routed && !(n->routes[i] & route)) continue;
        PublishArg *job = &batch->jobs[batch->started];
        job->batch = batch;
        job->relay = n->relays[i];
        if (pthread_create(&job->thread, NULL, publish_one_thread, job) == 0) {
            batch->started++;
            batch->pending++;
        }
    }

    /* Never hold back configured EVENTs while the inbox REQ catches up. */
    if (author && n->relay_count < ROUTE_RELAY_LIMIT && n->reply_lookups < REPLY_LOOKUP_MAX) {
        memcpy(batch->author, author, sizeof(batch->author));
        if (pthread_create(&batch->discovery, NULL, discover_reply_routes, batch) == 0) {
            batch->discovering = true;
            batch->pending++;
            n->reply_lookups++;
        }
    }
    if (!batch->waiting) {
        bool started = batch->pending != 0;
        if (started) strcpy(n->client_dispatched, request_id);
        publish_reap_locked(n);
        pthread_mutex_unlock(&n->work_mu);
        return started ? 0 : -1;
    }
    while (!batch->accepted && batch->pending && !n->closing) {
        if (deadline) {
            if (md_cond_timedwait_until(&n->work_cv, &n->work_mu, deadline)) break;
        } else pthread_cond_wait(&n->work_cv, &n->work_mu);
    }
    bool accepted = batch->accepted;
    bool closing = n->closing;
    batch->waiting = false;
    publish_reap_locked(n);
    pthread_cond_broadcast(&n->work_cv);
    pthread_mutex_unlock(&n->work_mu);

    if (!accepted && !closing)
        MD_LOG_W("publish rejected or unacknowledged (%zu configured/selected targets%s)",
                 count, author ? " plus eligible inbox routes" : "");
    return accepted ? 0 : -1;
}

static int publish_all(MdNostr *n, NostrEvent *ev) {
    return publish_fanout(n, ev, NULL, 0, NULL, NULL);
}

/* Match nostrc's reason-specific recovery: rate-limited/error back off,
 * auth-required waits for AUTH, everything else waits for reconnect. */
static MdRelayClosed classify_closed(const char *reason) {
    if (reason && !strncmp(reason, "auth-required:", 14)) return MD_RELAY_CLOSED_AUTH;
    if (reason && (!strncmp(reason, "rate-limited:", 13) ||
                   !strncmp(reason, "error:", 6))) return MD_RELAY_CLOSED_RETRY;
    return MD_RELAY_CLOSED_REFUSED;
}

/* The library owns challenge/identity/OK correlation. An accepted AUTH is
 * only a path for a CLOSED received before that acceptance. A post-AUTH
 * refusal is terminal until a new challenge (or connection) opens a path. */
static bool auth_path_open(MdNostr *n, MdRelayState *rs) {
    NostrRelayAuthStatus status;
    if (!nostr_relay_get_auth_status(n->relays[rs->index], &status) || is_stopped(n))
        return false;
    if (rs->boundary.recovery == NOSTR_POOL_RECOVERY_AUTH_REFUSED &&
        status.auth_generation == rs->boundary.frame.auth_generation)
        return false;
    /* AWAIT_AUTH may precede the challenge on the wire. With a registered
     * identity it is pending, not a refusal: closing held streams here would
     * race every relay that sends CLOSED before AUTH on reconnect. */
    return status.state == NOSTR_RELAY_AUTH_STATE_NONE ||
           status.state == NOSTR_RELAY_AUTH_STATE_CHALLENGED ||
           status.state == NOSTR_RELAY_AUTH_STATE_SIGNING ||
           status.state == NOSTR_RELAY_AUTH_STATE_SENT ||
           status.state == NOSTR_RELAY_AUTH_STATE_ACCEPTED;
}

/* The relay definitely will not deliver history on this connection: its last
 * boundary was a terminal CLOSED. Disconnected/backoff relays, rate limits
 * and pending AUTH are transient. Caller holds allowlist_mu. */
static bool relay_refused_locked(MdNostr *n, MdRelayState *rs) {
    return rs->history_done && !rs->history_ok &&
        (rs->closed == MD_RELAY_CLOSED_REFUSED ||
         (rs->closed == MD_RELAY_CLOSED_AUTH && !auth_path_open(n, rs)));
}

static bool history_pending_locked(const MdNostr *n) {
    for (size_t i = 0; i < n->relay_count; i++)
        if ((!n->routed || (n->routes[i] & ROUTE_FETCH)) && !n->relay_states[i].history_done) return true;
    return false;
}

/* Caller holds allowlist_mu. A deadline only ends this operation's wait. */
static int wait_acl_history_locked(MdNostr *n) {
    const uint32_t timeout_ms = n->acl_history_timeout_ms;
    const uint64_t deadline = timeout_ms ? md_monotonic_ns() + (uint64_t)timeout_ms * 1000000u : 0;
    int rc = 0;
    while (n->acl_state == MD_NOSTR_ACL_UNKNOWN && history_pending_locked(n) && !is_stopped(n)) {
        if (rc) return rc == ETIMEDOUT ? MD_NOSTR_ACL_HISTORY_TIMEOUT : -1;
        rc = timeout_ms ? md_cond_timedwait_until(&n->allowlist_cv, &n->allowlist_mu, deadline) :
                          pthread_cond_wait(&n->allowlist_cv, &n->allowlist_mu);
    }
    return 0;
}

/* Recompute readiness only at protocol/connection boundaries. A relay that
 * fails supplies no trustworthy empty history. At least one successful EOSE
 * and no pending relays are required to authorize. With no history, the
 * answer is FAILED (definitely denied) only when every relay refused the
 * subscription; while any relay is down, rate-limited or awaiting AUTH it is
 * UNKNOWN, since its reconnect + re-REQ may still deliver history. */
static void update_acl_readiness(MdNostr *n) {
    bool pending = false, ok = false, refused = n->relay_count > 0;
    for (size_t i = 0; i < n->relay_count; i++) {
        if (n->routed && !(n->routes[i] & ROUTE_FETCH)) continue;
        MdRelayState *rs = &n->relay_states[i];
        pending |= !rs->history_done;
        ok |= rs->history_ok;
        refused = refused && relay_refused_locked(n, rs);
    }
    MdNostrAclState previous = n->acl_state;
    n->acl_state = n->acl_open ? MD_NOSTR_ACL_OPEN :
        n->acl_sub_failed ? MD_NOSTR_ACL_FAILED :
        pending ? MD_NOSTR_ACL_UNKNOWN : ok ? MD_NOSTR_ACL_LOADED :
        refused ? MD_NOSTR_ACL_FAILED : MD_NOSTR_ACL_UNKNOWN;
    if (previous != n->acl_state && n->cbs.on_acl_readiness)
        n->cbs.on_acl_readiness(n->acl_state == MD_NOSTR_ACL_LOADED, n->cbs.acl_userdata);
    /* Also wakes md_nostr_wait_history(), which open ACLs still need. */
    pthread_cond_broadcast(&n->allowlist_cv);
}

/* A relay's AUTH path appeared or failed outside a subscription boundary. */
static void readiness_changed(MdNostr *n) {
    if (is_stopped(n)) return;
    pthread_mutex_lock(&n->allowlist_mu);
    update_acl_readiness(n);
    pthread_mutex_unlock(&n->allowlist_mu);
    test_point(n, MD_NOSTR_TEST_ALLOWLIST_BOUNDARY);
}

static void md_nostr_subscription_handler(NostrRelay *relay, const char *state,
                                         const char *reason, void *data) {
    MdNostr *n = data;
    if (is_stopped(n)) return;
    NostrPoolCallbackInfo info;
    /* Queued boundaries from a lost connection must not settle the new one.
     * The receive stamp, not callback delivery order, defines AUTH refusal. */
    if (!nostr_simple_pool_get_callback_info(n->pool, &info)) return;
    /* The legacy global observer also sees scoped handles; a presence
     * boundary must never make an unread ACL look loaded. */
    const NostrSubscription *sub = nostr_simple_pool_get_callback_subscription(n->pool);
    NostrFilters *filters = nostr_subscription_get_filters(sub);
    if (filters && filters->count == 1) {
        const IntArray *kinds = nostr_filter_get_kinds(&filters->filters[0]);
        if (kinds && kinds->size == 1 && int_array_get(kinds, 0) == MD_PRIVATE_PRESENCE_KIND)
            return;
    }
    test_point(n, MD_NOSTR_TEST_SUBSCRIPTION_QUEUED);
    bool closed = !strcmp(state, "CLOSED"), report = false, refused = false;
    MdRelayClosed kind = closed ? classify_closed(reason) : MD_RELAY_CLOSED_NONE;
    char text[sizeof(((MdRelayState *)0)->closed_reason)];
    snprintf(text, sizeof(text), "%s", !closed ? "" : reason && *reason ? reason : "(no reason)");
    pthread_mutex_lock(&n->allowlist_mu);
    if (info.frame.connection_generation != nostr_relay_get_connection_generation(relay) ||
        nostr_relay_get_connection_state(relay) != NOSTR_RELAY_STATE_CONNECTED) {
        pthread_mutex_unlock(&n->allowlist_mu);
        return;
    }
    for (size_t i = 0; i < n->relay_count; i++) if (n->relays[i] == relay) {
        MdRelayState *rs = &n->relay_states[i];
        if (info.frame.sequence <= rs->boundary.frame.sequence) continue;
        rs->boundary = info;
        rs->connection_generation = info.frame.connection_generation;
        rs->connection_state = NOSTR_RELAY_STATE_CONNECTED;
        rs->history_done = true;
        rs->history_ok = !strcmp(state, "EOSE");
        if (rs->history_ok) MD_PERF_MARK(eose);
        /* Repeated reasons on this connection need only one operator log. */
        report = closed && (rs->closed != kind || strcmp(rs->closed_reason, text));
        rs->closed = kind;
        memcpy(rs->closed_reason, text, sizeof(text));
        refused = relay_refused_locked(n, rs);
    }
    update_acl_readiness(n);
    pthread_mutex_unlock(&n->allowlist_mu);
    if (report)
        MD_LOG_W("subscription CLOSED on %s: %s (%s)", nostr_relay_get_url_const(relay), text,
                 kind == MD_RELAY_CLOSED_RETRY ? "rate-limited: transient, the pool retries" :
                 !refused ? "awaiting NIP-42 AUTH: transient" :
                 kind == MD_RELAY_CLOSED_AUTH ? "auth-required with no usable NIP-42 AUTH: refused" :
                 "refused: no history from this relay until it serves the REQ again");
    test_point(n, MD_NOSTR_TEST_ALLOWLIST_BOUNDARY);
}

static void md_nostr_relay_state_handler(NostrRelay *relay,
    NostrRelayConnectionState old_state, NostrRelayConnectionState state, void *data) {
    (void)old_state; (void)state;
    MdRelayState *rs = data;
    MdNostr *n = rs->bridge;
    if (is_stopped(n)) return;
    pthread_mutex_lock(&n->allowlist_mu);
    /* Read the current state, not a possibly superseded notification. */
    NostrRelayConnectionState current = nostr_relay_get_connection_state(relay);
    if (current == NOSTR_RELAY_STATE_CONNECTED) MD_PERF_MARK(relay_connect);
    uint64_t generation = nostr_relay_get_connection_generation(relay);
    if (current == rs->connection_state && generation == rs->connection_generation) {
        pthread_mutex_unlock(&n->allowlist_mu);
        return;
    }
    rs->connection_state = current;
    rs->connection_generation = generation;
    memset(&rs->boundary, 0, sizeof(rs->boundary));
    rs->history_done = current == NOSTR_RELAY_STATE_DISCONNECTED ||
                       current == NOSTR_RELAY_STATE_BACKOFF;
    rs->history_ok = false;
    /* A refusal belongs to the connection that answered it: loss is transient. */
    rs->closed = MD_RELAY_CLOSED_NONE;
    rs->closed_reason[0] = '\0';
    update_acl_readiness(n);
    pthread_mutex_unlock(&n->allowlist_mu);
    test_point(n, MD_NOSTR_TEST_ALLOWLIST_BOUNDARY);
    if (n->managed_documents && n->cbs.on_document_route)
        n->cbs.on_document_route(n->cbs.document_userdata);
}

/* nostrc runs this on an attempt-owned signer thread, never the reader.
 * The registration retains the bridge until every attempt has returned.
 * Bridge/role cancellation discards non-abortable signer IPC; nostrc also
 * cancels attempts on challenge/connection/identity changes and verifies the
 * signed template (including its nonce) before admission to the writer. */
static void md_nostr_auth_sign(NostrRelayAuthRequest *request, void *data) {
    MdNostr *n = data;
    if (is_stopped(n) || nostr_relay_auth_request_is_cancelled(request)) {
        nostr_relay_auth_request_complete(request, NULL, "host role stopped");
        return;
    }
    char *json = nostr_event_serialize(nostr_relay_auth_request_get_event(request));
    char *signed_json = NULL;
    int result = json ? md_signer_sign_event_cancellable(n->signer, json,
                            &signed_json, n->signer_cancel) : MD_SIGNER_ERR_DENIED;
    free(json);
    nostr_relay_auth_request_complete_json(request,
        result == MD_SIGNER_OK && !is_stopped(n) ? signed_json : NULL,
        "host AUTH signing failed or cancelled");
    free(signed_json);
}

static void md_nostr_auth_signer_release(void *data) {
    MdNostr *n = data;
    pthread_mutex_lock(&n->work_mu);
    n->auth_signers--;
    pthread_cond_broadcast(&n->work_cv);
    pthread_mutex_unlock(&n->work_mu);
}

/* Challenge observation only: signing and recovery belong to nostrc. */
static void md_nostr_auth_handler(NostrRelay *relay, const char *challenge, void *data) {
    (void)relay; (void)challenge;
    readiness_changed(((MdRelayState *)data)->bridge);
}

static void md_nostr_auth_result(NostrRelay *relay,
                                 const NostrRelayAuthResult *result, void *data) {
    MdRelayState *rs = data;
    MdNostr *n = rs->bridge;
    uint64_t identity = n->owner ? md_account_binding_generation(n->owner) : 1;
    NostrRelayAuthStatus status;
    if (is_stopped(n) || result->identity_generation != identity ||
        !nostr_relay_get_auth_status(relay, &status) ||
        result->frame.connection_generation != status.connection_generation ||
        result->frame.auth_generation != status.auth_generation)
        return;
    if (result->state == NOSTR_RELAY_AUTH_STATE_ACCEPTED)
        MD_LOG_I("AUTH accepted by %s", n->relay_urls[rs->index]);
    else
        MD_LOG_W("AUTH %s by %s: %s", nostr_relay_auth_state_name(result->state),
                 n->relay_urls[rs->index], result->reason);
    readiness_changed(n);
    if (n->cbs.on_client_inbox_change && n->routed && (n->routes[rs->index] & ROUTE_IN))
        n->cbs.on_client_inbox_change(false, n->cbs.dm_userdata);
    test_point(n, MD_NOSTR_TEST_AUTH_RESULT);
}

/* ── Relay OK callback ─────────────────────────────────────────
 * Fires on the relay worker thread when a relay sends an OK
 * response (["OK","<event_id>",true/false,"<reason>"]) after we
 * publish an event.  We log rejections and forward to the
 * caller-provided callback if one is registered.
 */
static void md_nostr_ok_handler(const char *event_id, bool ok,
                                const char *reason, void *user_data) {
    MdRelayState *rs = user_data;
    MdNostr *n = rs->bridge;
    if (!n || is_stopped(n)) return;
    if (!ok) {
        MD_LOG_W("relay REJECTED event %.16s%s — %s", event_id ? event_id : "(null)", event_id && strlen(event_id) > 16 ? "..." : "", reason ? reason : "(no reason)");
    }

    if (n->managed_documents && n->cbs.on_document_ok)
        n->cbs.on_document_ok(n->relay_urls[rs->index], event_id, ok, reason, n->cbs.document_userdata);
    if (n->cbs.on_publish_result) {
        n->cbs.on_publish_result(event_id, ok, reason,
                                 n->cbs.publish_result_userdata);
    }
}

/* One worker owns the replay windows; relay threads only enqueue bounded
 * copies. No signer IPC or application callback runs under work_mu. */
const char *md_nostr_dm_result_name(MdNostrDmResult result) {
    static const char *names[] = {
        "ok", "invalid-wrap", "wrong-recipient", "too-large", "decrypt-failed",
        "invalid-seal", "sender-mismatch", "invalid-rumor", "duplicate",
        "queue-full", "stopped", "no-memory"
    };
    return (unsigned)result < sizeof(names) / sizeof(names[0]) ? names[result] : "unknown";
}

static int recent_id(char ids[MD_NOSTR_DM_DEDUP_CAPACITY][65], const char *id) {
    for (size_t i = 0; i < MD_NOSTR_DM_DEDUP_CAPACITY; i++)
        if (strcmp(ids[i], id) == 0) return (int)i;
    return -1;
}

/* md-6ns: an id seen only as history (e.g. one relay's catch-up) is delivered
 * again, once, when its first live copy arrives from any relay; real-time
 * consumers ignore history. Every other repeat is a duplicate. */
static bool seen_before(char ids[MD_NOSTR_DM_DEDUP_CAPACITY][65],
                        const bool delivered_live[MD_NOSTR_DM_DEDUP_CAPACITY],
                        const char *id, bool live, int *slot) {
    *slot = recent_id(ids, id);
    return *slot >= 0 && (delivered_live[*slot] || !live);
}
static void remember_id(char ids[MD_NOSTR_DM_DEDUP_CAPACITY][65],
                        bool delivered_live[MD_NOSTR_DM_DEDUP_CAPACITY],
                        size_t *next, int slot, const char *id, bool live) {
    if (slot < 0) {
        slot = (int)((*next)++ % MD_NOSTR_DM_DEDUP_CAPACITY);
        memcpy(ids[slot], id, 65);
        delivered_live[slot] = false;
    }
    delivered_live[slot] |= live;
}

static bool addressed_to(NostrEvent *ev, const char *pk) {
    NostrTags *tags = nostr_event_get_tags(ev);
    size_t recipients = 0;
    for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (nostr_tag_size(tag) < 1 || strcmp(nostr_tag_get(tag, 0), "p") != 0)
            continue;
        if (nostr_tag_size(tag) < 2 || strcmp(nostr_tag_get(tag, 1), pk) != 0)
            return false; /* metadesk session control is one-to-one */
        recipients++;
    }
    return recipients == 1;
}

static MdNostrDmResult validate_wrap(MdNostr *n, NostrEvent *wrap, char id[65]) {
    if (!nostr_nip17_validate_gift_wrap(wrap) ||
        nostr_event_validate(wrap, id) != NOSTR_EVENT_VALIDATION_OK)
        return MD_NOSTR_DM_INVALID_WRAP;
    return addressed_to(wrap, n->pk_hex) ? MD_NOSTR_DM_OK : MD_NOSTR_DM_WRONG_RECIPIENT;
}

static MdNostrDmResult check_wrap_replay(MdNostr *n, const char *id, bool live) {
    int slot;
    MdNostrDmResult result = MD_NOSTR_DM_OK;
    pthread_mutex_lock(&n->work_mu);
    if (n->closing) result = MD_NOSTR_DM_STOPPED;
    else if (seen_before(n->wrap_ids, n->wrap_live, id, live, &slot))
        result = MD_NOSTR_DM_DUPLICATE;
    else if (n->live_only_dms && !live)
        remember_id(n->wrap_ids, n->wrap_live, &n->wrap_next, slot, id, false);
    pthread_mutex_unlock(&n->work_mu);
    return result;
}

static MdNostrDmResult unwrap_dm(MdNostr *n, NostrEvent *wrap, bool live, uint64_t presence_epoch,
                                const MdSignerCancel *cancel) {
    if (md_signer_cancelled(cancel)) return MD_NOSTR_DM_STOPPED;
    char wrap_id[65], rumor_id[65];
    MdNostrDmResult result;
    int slot;
    if (presence_epoch) {
        if (nostr_event_get_kind(wrap) != MD_PRIVATE_PRESENCE_KIND ||
            nostr_event_validate(wrap, wrap_id) != NOSTR_EVENT_VALIDATION_OK ||
            !addressed_to(wrap, n->pk_hex)) return MD_NOSTR_DM_INVALID_WRAP;
        if (seen_before(n->presence_wrap_ids, n->presence_wrap_live, wrap_id, true, &slot))
            return MD_NOSTR_DM_DUPLICATE;
        remember_id(n->presence_wrap_ids, n->presence_wrap_live, &n->presence_wrap_next, slot, wrap_id, true);
    } else {
        result = validate_wrap(n, wrap, wrap_id);
        if (result != MD_NOSTR_DM_OK) return result;
        result = check_wrap_replay(n, wrap_id, live);
        if (result != MD_NOSTR_DM_OK) return result;
    }
    NostrEvent *seal = NULL, *rumor = NULL;
    char *seal_json = NULL, *rumor_json = NULL;
    int rumor_slot;
    result = MD_NOSTR_DM_DECRYPT_FAILED;
    if (md_signer_nip44_decrypt_cancellable(n->signer, nostr_event_get_pubkey(wrap),
                              nostr_event_get_content(wrap), &seal_json, cancel) != 0)
        goto done;
    result = MD_NOSTR_DM_STOPPED;
    if (is_stopped(n)) goto done;
    result = MD_NOSTR_DM_TOO_LARGE;
    if (strlen(seal_json) > MD_NOSTR_DM_MAX_BYTES) goto done;
    seal = event_from_json(seal_json);
    result = MD_NOSTR_DM_INVALID_SEAL;
    if (!seal || !nostr_nip17_validate_seal(seal, NULL) ||
        nostr_tags_size(nostr_event_get_tags(seal)) != 0) goto done;
    result = MD_NOSTR_DM_DECRYPT_FAILED;
    if (md_signer_nip44_decrypt_cancellable(n->signer, nostr_event_get_pubkey(seal),
                              nostr_event_get_content(seal), &rumor_json, cancel) != 0)
        goto done;
    result = MD_NOSTR_DM_STOPPED;
    if (is_stopped(n)) goto done;
    result = MD_NOSTR_DM_TOO_LARGE;
    if (strlen(rumor_json) > (presence_epoch ? MD_PRESENCE_RUMOR_MAX : MD_NOSTR_DM_MAX_BYTES)) goto done;
    rumor = event_from_json(rumor_json);
    result = MD_NOSTR_DM_INVALID_RUMOR;
    if (!rumor || nostr_event_get_kind(rumor) != NOSTR_KIND_DIRECT_MESSAGE ||
        (rumor->sig && rumor->sig[0]) || !nostr_event_get_content(rumor) ||
        nostr_event_validate_id(rumor, rumor_id) != NOSTR_EVENT_VALIDATION_OK)
        goto done;
    result = MD_NOSTR_DM_SENDER_MISMATCH;
    if (!nostr_nip17_validate_seal(seal, rumor)) goto done;
    result = MD_NOSTR_DM_WRONG_RECIPIENT;
    if (!addressed_to(rumor, n->pk_hex)) goto done;
    result = MD_NOSTR_DM_DUPLICATE;
    if (presence_epoch) {
        if (md_signer_cancelled(cancel)) goto done;
        if (seen_before(n->presence_rumor_ids, n->presence_rumor_live, rumor_id, true, &rumor_slot)) goto done;
        remember_id(n->presence_rumor_ids, n->presence_rumor_live, &n->presence_rumor_next,
                    rumor_slot, rumor_id, true);
        presence_receive(n, nostr_event_get_pubkey(rumor), nostr_event_get_content(rumor),
                         nostr_event_get_created_at(rumor), presence_epoch);
        result = MD_NOSTR_DM_OK;
        goto done;
    }
    if (seen_before(n->rumor_ids, n->rumor_live, rumor_id, live, &rumor_slot)) goto done;
    /* Never use the randomized seal/wrap timestamps for freshness. */
    pthread_mutex_lock(&n->work_mu);
    /* History ingress may have changed the ring while the signer ran. */
    remember_id(n->wrap_ids, n->wrap_live, &n->wrap_next,
                recent_id(n->wrap_ids, wrap_id), wrap_id, live);
    pthread_mutex_unlock(&n->work_mu);
    remember_id(n->rumor_ids, n->rumor_live, &n->rumor_next, rumor_slot, rumor_id, live);
    result = MD_NOSTR_DM_STOPPED;
    if (is_stopped(n)) goto done;
    MdNostrDmInfo info = {
        .rumor_created_at = nostr_event_get_created_at(rumor),
        .live = live,
    };
    if (live && !n->cbs.on_client_request_result) MD_PERF_MARK(host_decrypt);
    n->cbs.on_dm(nostr_event_get_pubkey(rumor), nostr_event_get_content(rumor),
                 &info, n->cbs.dm_userdata);
    result = MD_NOSTR_DM_OK;
done:
    free(seal_json); free(rumor_json);
    if (seal) nostr_event_free(seal);
    if (rumor) nostr_event_free(rumor);
    return result;
}

static void *dm_worker(void *arg) {
    MdNostr *n = arg;
    pthread_mutex_lock(&n->work_mu);
    for (;;) {
        while (!n->closing && n->dm_count == 0)
            pthread_cond_wait(&n->work_cv, &n->work_mu);
        if (n->closing) {
            while (n->dm_count) {
                free(n->dm_queue[n->dm_head]);
                n->dm_head = (n->dm_head + 1) % MD_NOSTR_DM_QUEUE_CAPACITY;
                n->dm_count--;
            }
            pthread_cond_broadcast(&n->work_cv);
            break;
        }
        char *json = n->dm_queue[n->dm_head];
        bool live = n->dm_live[n->dm_head];
        n->dm_head = (n->dm_head + 1) % MD_NOSTR_DM_QUEUE_CAPACITY;
        n->dm_count--;
        n->dm_busy = true;
        pthread_mutex_unlock(&n->work_mu);
        NostrEvent *wrap = event_from_json(json);
        free(json);
        MdNostrDmResult result = wrap ? unwrap_dm(n, wrap, live, 0, n->signer_cancel) : MD_NOSTR_DM_INVALID_WRAP;
        if (wrap) nostr_event_free(wrap);
        if (result != MD_NOSTR_DM_OK && !is_stopped(n)) {
            /* An account's stored mail is mostly not ours to understand, and
             * a second relay's copy of a message is expected. */
            md_log_emit(live && result != MD_NOSTR_DM_DUPLICATE ? MD_LOG_WARN : MD_LOG_DEBUG,
                        MD_LOG_TAG, "DM rejected: %s%s", md_nostr_dm_result_name(result),
                        live ? "" : " (relay history)");
            if (n->cbs.on_dm_error) n->cbs.on_dm_error(result, n->cbs.dm_userdata);
        }
        pthread_mutex_lock(&n->work_mu);
        n->dm_busy = false;
        pthread_cond_broadcast(&n->work_cv);
        if (!n->closing && !n->dm_count && !n->dm_reserved && n->cbs.on_client_inbox_change)
            n->cbs.on_client_inbox_change(false, n->cbs.dm_userdata);
    }
    pthread_mutex_unlock(&n->work_mu);
    return NULL;
}

/* All under work_mu. Live copies must not be lost to, or wait behind, relay
 * history: each queued wrap costs two signer calls. The queue is therefore
 * kept as live entries followed by history entries. */
static size_t dm_slot(const MdNostr *n, size_t i) {
    return (n->dm_head + i) % MD_NOSTR_DM_QUEUE_CAPACITY;
}

/* Free the newest history slot for a live copy; NULL if there is none. The
 * history was never remembered, so a later copy of it remains eligible. */
static char *displace_history(MdNostr *n) {
    if (!n->dm_count || n->dm_live[dm_slot(n, n->dm_count - 1)]) return NULL;
    return n->dm_queue[dm_slot(n, --n->dm_count)];
}

static void enqueue_dm(MdNostr *n, char *json, bool live) {
    size_t at = n->dm_count++;
    for (; live && at > 0 && !n->dm_live[dm_slot(n, at - 1)]; --at) {
        n->dm_queue[dm_slot(n, at)] = n->dm_queue[dm_slot(n, at - 1)];
        n->dm_live[dm_slot(n, at)] = false;
    }
    n->dm_queue[dm_slot(n, at)] = json;
    n->dm_live[dm_slot(n, at)] = live;
}

/* Bound JSON escaping and container overhead without allocating. The copy
 * contains only NIP-01 fields; provider-specific extra data is not forwarded. */
static bool json_string_fits(const char *s, size_t *budget) {
    if (!s) return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        size_t cost = *p < 0x20 ? 6 : (*p == '"' || *p == '\\') ? 2 : 1;
        if (*budget < cost) return false;
        *budget -= cost;
    }
    return true;
}
static bool dm_event_fits(const NostrEvent *ev) {
    size_t budget = MD_NOSTR_DM_MAX_BYTES - 512; /* keys, punctuation, integers */
    if (!json_string_fits(ev->id, &budget) || !json_string_fits(ev->pubkey, &budget) ||
        !json_string_fits(ev->sig, &budget) || !json_string_fits(ev->content, &budget))
        return false;
    for (size_t i = 0; i < nostr_tags_size(ev->tags); i++) {
        if (budget < 3) return false;
        budget -= 3; /* tag array and comma */
        NostrTag *tag = nostr_tags_get(ev->tags, i);
        for (size_t j = 0; j < nostr_tag_size(tag); j++) {
            if (budget < 3) return false;
            budget -= 3; /* quotes and comma */
            if (!json_string_fits(nostr_tag_get(tag, j), &budget)) return false;
        }
    }
    return true;
}

MdNostrDmResult md_nostr_receive_dm(MdNostr *n, NostrEvent *wrap) {
    if (!operation_begin(n)) return MD_NOSTR_DM_STOPPED;
    MdNostrDmResult result = MD_NOSTR_DM_INVALID_WRAP;
    char *json = NULL, *displaced = NULL;
    bool reserved = false;
    if (!wrap || !n->cbs.on_dm) goto done;
    /* Ordered post-EOSE fact for this delivery; zero (history) outside the
     * pool's single-event callback, e.g. for direct test ingress. */
    bool live = nostr_simple_pool_get_callback_live_since(n->pool) > 0;
    pthread_mutex_lock(&n->work_mu);
    bool viewer_before_dispatch = n->cbs.on_client_request_result && !n->client_dispatched[0];
    pthread_mutex_unlock(&n->work_mu);
    if (!live && (n->live_only_dms || viewer_before_dispatch)) {
        /* A reply can be delivered before EOSE, and its outer timestamp is
         * randomized. Only skip history before dispatch (or between attempts),
         * using the same lock as the publish fence. Do not mark the ID live. */
        /* Keep only the validated outer ID, not a copy of the ciphertext.
         * History neither reserves a queue slot nor marks the ID live. */
        char wrap_id[65];
        result = MD_NOSTR_DM_TOO_LARGE;
        if (!dm_event_fits(wrap)) goto done;
        result = validate_wrap(n, wrap, wrap_id);
        if (result == MD_NOSTR_DM_OK) result = check_wrap_replay(n, wrap_id, false);
        goto done;
    }
    pthread_mutex_lock(&n->work_mu);
    if (n->closing) result = MD_NOSTR_DM_STOPPED;
    else if (n->dm_count + n->dm_reserved >= MD_NOSTR_DM_QUEUE_CAPACITY &&
             !(live && (displaced = displace_history(n))))
        result = MD_NOSTR_DM_QUEUE_FULL;
    else { n->dm_reserved++; reserved = true; }
    pthread_mutex_unlock(&n->work_mu);
    if (!reserved) goto done;
    result = MD_NOSTR_DM_TOO_LARGE;
    if (!dm_event_fits(wrap)) goto done;
    NostrEvent copy = *wrap;
    copy.extra = NULL;
    test_point(n, MD_NOSTR_TEST_SERIALIZING);
    json = nostr_event_serialize(&copy);
    result = MD_NOSTR_DM_NO_MEMORY;
    if (!json) goto done;
    result = MD_NOSTR_DM_TOO_LARGE;
    if (strlen(json) > MD_NOSTR_DM_MAX_BYTES) goto done;
    pthread_mutex_lock(&n->work_mu);
    if (n->closing) result = MD_NOSTR_DM_STOPPED;
    else {
        n->dm_reserved--;
        reserved = false;
        if (live && !n->cbs.on_client_request_result) MD_PERF_MARK(host_receive);
        enqueue_dm(n, json, live);
        json = NULL;
        result = MD_NOSTR_DM_OK;
        pthread_cond_broadcast(&n->work_cv);
    }
    pthread_mutex_unlock(&n->work_mu);
done:
    free(json);
    free(displaced);
    if (reserved) {
        pthread_mutex_lock(&n->work_mu);
        n->dm_reserved--;
        pthread_cond_broadcast(&n->work_cv);
        pthread_mutex_unlock(&n->work_mu);
    }
    operation_end(n);
    return result;
}

void md_nostr_drain_dm(MdNostr *n) {
    if (!operation_begin(n)) return;
    pthread_mutex_lock(&n->work_mu);
    while (n->dm_count || n->dm_busy || n->dm_reserved)
        pthread_cond_wait(&n->work_cv, &n->work_mu);
    pthread_mutex_unlock(&n->work_mu);
    operation_end(n);
}

int md_nostr_wait_history(MdNostr *n, uint32_t timeout_ms) {
    if (!operation_begin(n)) return -1;
    /* md-l4f4: a wall-clock step must neither extend nor cut short the wait. */
    const uint64_t deadline = md_monotonic_ns() + (uint64_t)timeout_ms * 1000000u;
    pthread_mutex_lock(&n->allowlist_mu);
    bool pending = true, ok = false, expired = false;
    while (!is_stopped(n)) {
        pending = ok = false;
        for (size_t i = 0; i < n->relay_count; i++) {
            if (n->routed && !(n->routes[i] & ROUTE_FETCH)) continue;
            pending |= !n->relay_states[i].history_done;
            ok |= n->relay_states[i].history_ok;
        }
        if (!pending || expired) break;
        /* EOSE/CLOSED/connection-state callbacks broadcast; no polling.
         * Fired with allowlist_mu held: any boundary the test causes next
         * needs the lock, so it lands while this thread is in the wait. */
        test_point(n, MD_NOSTR_TEST_HISTORY_WAITING);
        expired = md_cond_timedwait_until(&n->allowlist_cv, &n->allowlist_mu,
                                          deadline) != 0;
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    int ret = !pending && ok && !is_stopped(n) ? 0 : -1;
    operation_end(n);
    return ret;
}

char *md_nostr_pending_history_relays(MdNostr *n) {
    if (!operation_begin(n)) return NULL;
    char *urls = NULL;
    pthread_mutex_lock(&n->allowlist_mu);
    size_t len = 1;
    for (size_t i = 0; i < n->relay_count; i++) {
        if (n->relay_states[i].history_done) continue;
        size_t url_len = strlen(n->relay_urls[i]);
        size_t separator = len > 1 ? 2 : 0;
        if (separator > SIZE_MAX - len || url_len > SIZE_MAX - len - separator) goto done;
        len += url_len + separator;
    }
    if (len > 1 && (urls = malloc(len))) {
        size_t used = 0;
        for (size_t i = 0; i < n->relay_count; i++) {
            if (n->relay_states[i].history_done) continue;
            used += (size_t)snprintf(urls + used, len - used, "%s%s", used ? ", " : "", n->relay_urls[i]);
        }
    }
done:
    pthread_mutex_unlock(&n->allowlist_mu);
    operation_end(n);
    return urls;
}

/* ── Allowlist decoding ───────────────────────────────────────── */

/* Append a copy, leaving the list intact on failure. Deliberately not
 * nostr_nip51_list_add_entry(): its failure contract differs by nostrc version
 * (legacy keeps the list and leaks the entry; >= 5d1283a7c frees the entry
 * and empties the list), so no caller can clean up correctly for both. The
 * NostrList layout and its free() ownership are identical in both. */
static bool list_append_copy(NostrList *list, const char *tag,
                             const char *value, const char *extra) {
    if (!list || (!list->entries && list->capacity)) return false;
    if (list->count >= list->capacity) {
        size_t cap = list->capacity ? list->capacity * 2 : 8;
        if (cap > SIZE_MAX / sizeof(*list->entries)) return false;
        NostrListEntry **next = realloc(list->entries, cap * sizeof(*next));
        if (!next) return false;
        list->entries = next;
        list->capacity = cap;
    }
    NostrListEntry *entry = nostr_nip51_entry_new(tag, value, extra, false);
    if (!entry) return false;
    list->entries[list->count++] = entry;
    return true;
}

/* Both public tags and decrypted NIP-51 items use the md-jqnz raw-tag
 * policy. Wrong-arity grants stay invalid across unrelated edits. */
#define ACL_WRITER_TAG "metadesk-acl"
#define ACL_WRITER_FEATURES "features-v1"
#define FEATURE_TAG "metadesk-features"
#define FEATURE_WIRE_MAX 128
static bool allowlist_item(NostrList *list, const char *name, const char *value,
                           const char *third, size_t arity) {
    if (!name || !value) return true;
    if (!strcmp(name, "p")) return list_append_copy(list, name, value, third);
    if (!strcmp(name, "metadesk-caps"))
        return list_append_copy(list, name, value, arity == 3 && third ? third : "");
    return true;
}

static const char *acl_string(const json_t *value) {
    const char *s = json_string_value(value);
    return s && strlen(s) == json_string_length(value) ? s : NULL;
}

/* A private feature record with a recognizable principal can fail closed
 * independently of legacy policy, including on wrong type, arity or NUL.
 * Keep an invalid sentinel so an unrelated edit cannot repair the record. */
static bool private_acl_item(NostrList *list, cJSON *unknown, json_t *item, bool marked,
                             bool *dropped) {
    if (!json_is_array(item)) return false;
    size_t arity = json_array_size(item);
    const char *name = acl_string(json_array_get(item, 0));
    const char *value = acl_string(json_array_get(item, 1));
    const char *third = acl_string(json_array_get(item, 2));
    if (name && !strcmp(name, FEATURE_TAG)) {
        if (!marked) { *dropped = true; return true; }
        return !value || list_append_copy(list, name, value, arity == 3 && third ? third : "");
    }

    size_t i;
    json_t *field;
    json_array_foreach(item, i, field) if (!acl_string(field)) return false;
    if (name && (!strcmp(name, "p") || !strcmp(name, "metadesk-caps")))
        return allowlist_item(list, name, value, third, arity);
    cJSON *copy = cJSON_CreateArray();
    if (!copy) return false;
    json_array_foreach(item, i, field) {
        cJSON *text = cJSON_CreateString(json_string_value(field));
        if (!text || !cJSON_AddItemToArray(copy, text)) {
            cJSON_Delete(text); cJSON_Delete(copy); return false;
        }
    }
    if (cJSON_AddItemToArray(unknown, copy)) return true;
    cJSON_Delete(copy);
    return false;
}

/* cJSON exposes NUL-terminated values, so a JSON U+0000 escape could turn
 * "v1:video\\u0000junk" into a valid grant. Skip escaped backslashes correctly;
 * reject U+0000 before any JSON field crosses into a C-string policy API. */
static bool allowlist_json_strings_safe(const char *json) {
    for (const char *p = json; *p; p++) {
        if (*p != '\\') continue;
        if (!*++p) break;
        if (*p == 'u' && !strncmp(p + 1, "0000", 4)) return false;
    }
    return true;
}

#define MD_ALLOWLIST_MAX_CONTENT 131072

/* Envelope author/id/signature are checked before this function. A valid newer
 * envelope with unreadable content replaces old authority with denial, not a
 * fallback to its public tags or an older grant. Only a foreign address is ignored. */
static bool allowlist_from_event(MdNostr *n, NostrEvent *ev, NostrList **out,
                                 bool *review, bool *failed, cJSON **unknown_out,
                                 bool *dropped_features) {
    *out = NULL;
    *unknown_out = NULL;
    bool marked = false;
    *review = *failed = *dropped_features = false;
    NostrTags *tags = nostr_event_get_tags(ev);
    size_t count = tags ? nostr_tags_size(tags) : 0;
    const char *identifier = NULL;
    for (size_t i = 0; i < count; i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        const char *name = tag && nostr_tag_size(tag) >= 2 ? nostr_tag_get(tag, 0) : NULL;
        if (name && !strcmp(name, "d")) { identifier = nostr_tag_get(tag, 1); break; }
    }
    if (!identifier || strcmp(identifier, "metadesk-allowlist")) return false;
    NostrList *list = nostr_nip51_list_new();
    bool ok = list != NULL;
    if (ok) {
        nostr_nip51_list_set_identifier(list, identifier);
        ok = list->identifier != NULL;
    }
    for (size_t i = 0; ok && i < count; i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        size_t arity = tag ? nostr_tag_size(tag) : 0;
        const char *name = arity >= 2 ? nostr_tag_get(tag, 0) : NULL;
        const char *value = name ? nostr_tag_get(tag, 1) : NULL;
        const char *third = arity >= 3 ? nostr_tag_get(tag, 2) : NULL;
        if (name && (!strcmp(name, "p") || !strcmp(name, "metadesk-caps")))
            *review = true; /* Mixed lists are review-only as a whole. */
        if (arity == 2 && name && value && !strcmp(name, ACL_WRITER_TAG) &&
            !strcmp(value, ACL_WRITER_FEATURES))
            marked = true;
        ok = allowlist_item(list, name, value, third, arity);
    }
    const char *content = nostr_event_get_content(ev);
    char *plain = NULL;
    json_t *items = NULL;
    cJSON *unknown = NULL;
    if (ok && content && *content) {
        ok = strlen(content) <= MD_ALLOWLIST_MAX_CONTENT &&
            md_signer_nip44_decrypt_cancellable(n->signer, n->pk_hex, content,
                                               &plain, n->signer_cancel) == 0 && plain;
        if (ok) {
            if (strlen(plain) <= MD_ALLOWLIST_MAX_CONTENT)
                items = json_loads(plain, JSON_ALLOW_NUL, NULL);
            unknown = cJSON_CreateArray();
            ok = json_is_array(items) && unknown;
        }
        size_t i;
        json_t *item;
        json_array_foreach(items, i, item) {
            if (!ok) break;
            ok = private_acl_item(list, unknown, item, marked, dropped_features);
        }
    }
    if (plain) { md_secure_zero(plain, strlen(plain)); free(plain); }
    json_decref(items);
    if (!ok) {
        MD_LOG_W("allowlist private content unavailable/invalid; denying access");
        nostr_nip51_list_free(list);
        list = NULL;
        *failed = true;
        cJSON_Delete(unknown); unknown = NULL;
    }
    *unknown_out = unknown;
    *out = list;
    return true;
}

static uint32_t entry_grant(const NostrList *list, const char *pk);
static uint32_t projected_features(const void *policy, const char *peer);

static size_t deny_index(const MdLocalDeny *denies, const char *peer) {
    size_t i = 0;
    while (i < denies->count && strcmp(denies->entries[i].peer, peer)) ++i;
    return i;
}

static bool locally_denied(const MdNostr *n, const char *peer) {
    return n->deny_unreadable || deny_index(&n->local_denies, peer) < n->local_denies.count;
}

static uint32_t projected_grant(const void *policy, const char *peer) {
    const MdNostr *n = policy;
    if (locally_denied(n, peer) || n->acl_decode_failed || n->acl_review_required) return 0;
    return entry_grant(n->allowlist, peer);
}

/* Caller holds allowlist_mu. Readiness must never masquerade as a winner. */
static MdNostrAclView acl_view(MdNostr *n) {
    return (MdNostrAclView){ .version = n->acl_version,
        .loaded = n->acl_state == MD_NOSTR_ACL_LOADED,
        .grant = projected_grant, .feature_grant = projected_features,
        .policy = n };
}

static bool acl_newer(MdNostr *n, int64_t created, const char *id) {
    return !n->acl_id[0] || created > n->acl_created_at ||
        (created == n->acl_created_at && strcmp(id, n->acl_id) < 0);
}

static void project_local_change(MdNostr *n) {
    if (n->cbs.on_acl_winner) {
        MdNostrAclView view = acl_view(n);
        view.local_change = true;
        n->cbs.on_acl_winner(&view, n->cbs.acl_userdata);
    }
    ++n->acl_local_version;
    pthread_cond_broadcast(&n->allowlist_cv);
}

/* Compare signed winner coordinates, not a process-local version: the same
 * historical winner (or an older one) must not clear a deny after restart. */
static void confirm_local_removals(MdNostr *n) {
    if (n->acl_decode_failed || n->acl_review_required) return;
    for (size_t i = 0; i < n->local_denies.count; ++i) {
        MdLocalDenyEntry *d = &n->local_denies.entries[i];
        if (d->confirmed || n->acl_created_at < d->after_time ||
            (n->acl_created_at == d->after_time &&
             (!d->after_id[0] || strcmp(n->acl_id, d->after_id) >= 0))) continue;
        bool listed = false;
        for (size_t j = 0; n->allowlist && j < n->allowlist->count; ++j) {
            NostrListEntry *e = n->allowlist->entries[j];
            if (e && e->tag_name && e->value && !strcmp(e->tag_name, "p") && !strcmp(e->value, d->peer)) {
                listed = true; break;
            }
        }
        d->confirmed = !listed;
    }
}

/* Caller holds deny_write_mu. A missing record is read-only at startup.
 * If another process created a deny before we took the writer lock, don't
 * overwrite it with our process's older empty baseline. */
static bool ensure_host_settings(MdNostr *n) {
    if (!n->host_settings) {
        MdManagedStore *store = md_host_settings_open(n->owner, n->pk_hex, true, NULL);
        MdLocalDeny disk;
        if (!md_host_settings_read_denies(store, &disk) || disk.count) {
            md_managed_store_close(store);
            return false;
        }
        n->host_settings = store;
    }
    return true;
}

static bool write_local_denies(MdNostr *n, const MdLocalDeny *denies) {
    return ensure_host_settings(n) && md_host_settings_write_denies(n->host_settings, denies);
}

/* Clear only after a successful atomic replacement. A winner arriving during
 * the write may mark more rows; those rows remain for the next flush. */
static bool flush_local_denies(MdNostr *n, const char *reallow) {
    MdLocalDeny next = {0};
    bool keep[MD_LOCAL_DENY_MAX];
    pthread_mutex_lock(&n->deny_write_mu);
    pthread_mutex_lock(&n->allowlist_mu);
    for (size_t i = 0; i < n->local_denies.count; ++i) {
        MdLocalDenyEntry *d = &n->local_denies.entries[i];
        keep[i] = !d->confirmed && (!reallow || strcmp(reallow, d->peer));
        if (keep[i]) next.entries[next.count++] = *d;
    }
    bool write = next.count != n->local_denies.count;
    pthread_mutex_unlock(&n->allowlist_mu);
    bool ok = !write || write_local_denies(n, &next);
    if (write && ok) {
        pthread_mutex_lock(&n->allowlist_mu);
        for (size_t i = 0, j = 0; i < n->local_denies.count; ++i)
            if (keep[i]) n->local_denies.entries[j++] = n->local_denies.entries[i];
        n->local_denies.count = next.count;
        project_local_change(n);
        pthread_mutex_unlock(&n->allowlist_mu);
    }
    pthread_mutex_unlock(&n->deny_write_mu);
    if (!ok) MD_LOG_W("local deny clearance could not be saved; keeping local deny");
    return ok;
}

static void acl_apply(MdNostr *n, NostrList *list, cJSON *unknown, bool review, bool failed,
                      int64_t created, const char *id, MdNostrAclVisit commit, void *data) {
    nostr_nip51_list_free(n->allowlist);
    cJSON_Delete(n->acl_private_unknown);
    n->allowlist = list;
    n->acl_private_unknown = unknown;
    n->acl_review_required = review;
    n->acl_decode_failed = failed;
    n->acl_created_at = created;
    memcpy(n->acl_id, id, sizeof(n->acl_id));
    n->acl_version++;
    confirm_local_removals(n);
    MdNostrAclView view = acl_view(n);
    if (n->cbs.on_acl_winner) n->cbs.on_acl_winner(&view, n->cbs.acl_userdata);
    if (commit) commit(&view, data);
    pthread_cond_broadcast(&n->allowlist_cv);
}

int md_nostr_with_host_acl(MdNostr *n, MdNostrAclVisit visit, void *data) {
    if (!visit || !owns_host(n) || !operation_begin(n)) return -1;
    pthread_mutex_lock(&n->allowlist_mu);
    int rc = -1;
    if (!is_stopped(n)) {
        MdNostrAclView view = acl_view(n);
        visit(&view, data);
        rc = 0;
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    operation_end(n);
    return rc;
}

MdLocalDenyResult md_nostr_local_revoke(MdNostr *n, const char *peer, const uint64_t *version,
                                      bool (*fence)(void *), void *data) {
    if (!owns_host(n) || !n->cbs.on_acl_winner || !peer || strlen(peer) != 64 ||
        strspn(peer, "0123456789abcdef") != 64 || !operation_begin(n)) return MD_LOCAL_DENY_UNAVAILABLE;
    pthread_mutex_lock(&n->deny_write_mu);
    pthread_mutex_lock(&n->allowlist_mu);
    MdLocalDenyResult rc = MD_LOCAL_DENY_OK;
    size_t i = deny_index(&n->local_denies, peer);
    if (is_stopped(n)) rc = MD_LOCAL_DENY_UNAVAILABLE;
    else if ((version && *version != n->acl_version) || (fence && !fence(data))) rc = MD_LOCAL_DENY_CONFLICT;
    else if (version && n->acl_state != MD_NOSTR_ACL_LOADED) rc = MD_LOCAL_DENY_UNAVAILABLE;
    else if (n->deny_unreadable) rc = MD_LOCAL_DENY_UNREADABLE;
    else if (i == MD_LOCAL_DENY_MAX) rc = MD_LOCAL_DENY_LIMIT;
    MdLocalDeny snapshot;
    if (rc == MD_LOCAL_DENY_OK) {
        MdLocalDenyEntry *d = &n->local_denies.entries[i];
        if (i == n->local_denies.count) ++n->local_denies.count;
        *d = (MdLocalDenyEntry){ .after_time = n->acl_created_at };
        memcpy(d->peer, peer, 65);
        memcpy(d->after_id, n->acl_id, 65);
        /* Without loaded policy, pre-removal history is not confirmation. */
        int64_t now = (int64_t)time(NULL);
        if ((!d->after_id[0] || n->acl_state != MD_NOSTR_ACL_LOADED) && now >= d->after_time) {
            d->after_time = now;
            d->after_id[0] = 0;
        }
        project_local_change(n);
        snapshot = n->local_denies;
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    if (rc == MD_LOCAL_DENY_OK && !write_local_denies(n, &snapshot))
        rc = MD_LOCAL_DENY_IO;
    pthread_mutex_unlock(&n->deny_write_mu);
    operation_end(n);
    return rc;
}

MdLocalDenyResult md_nostr_local_reallow(MdNostr *n, const char *peer) {
    if (!owns_host(n) || !peer || !operation_begin(n)) return MD_LOCAL_DENY_UNAVAILABLE;
    MdLocalDenyResult rc = n->deny_unreadable ? MD_LOCAL_DENY_UNREADABLE :
        flush_local_denies(n, peer) ? MD_LOCAL_DENY_OK : MD_LOCAL_DENY_IO;
    operation_end(n);
    return rc;
}

bool md_nostr_local_deny_snapshot(MdNostr *n, MdLocalDeny *out) {
    out->count = 0;
    if (!n) return true;
    pthread_mutex_lock(&n->allowlist_mu);
    *out = n->local_denies;
    bool readable = !n->deny_unreadable;
    pthread_mutex_unlock(&n->allowlist_mu);
    return readable;
}

/* ── Event middleware ─────────────────────────────────────────
 * nostrc's NostrSimplePool invokes the event_middleware callback
 * for every incoming event across all subscriptions. We route
 * events to the appropriate metadesk callback based on kind.
 *
 * This runs on the pool's worker thread — callbacks must be
 * thread-safe or dispatch to the main thread.
 */
static void handle_incoming_event(NostrIncomingEvent *incoming,
                                  void *user_data) {
    if (!incoming || !incoming->event)
        return;

    MdNostr *n = user_data;
    if (!n || is_stopped(n))
        return;
    NostrEvent *ev = incoming->event;

    int kind = nostr_event_get_kind(ev);

    if (kind == NOSTR_KIND_APPLICATION_SPECIFIC_DATA && n->quality_preferences) {
        const char *author = nostr_event_get_pubkey(ev), *content = nostr_event_get_content(ev);
        char id[65];
        if (!author || strcmp(author, n->pk_hex) || !content || strlen(content) > 65536 ||
            nostr_event_validate(ev, id) != NOSTR_EVENT_VALIDATION_OK ||
            nostr_event_get_created_at(ev) > (int64_t)time(NULL) + 30) return;
        NostrTags *tags = nostr_event_get_tags(ev);
        unsigned matches = 0, ds = 0;
        for (size_t i=0; tags && i<nostr_tags_size(tags); i++) {
            NostrTag *tag = nostr_tags_get(tags, i);
            const char *k = tag && nostr_tag_size(tag) >= 2 ? nostr_tag_get(tag, 0) : NULL;
            if (k && !strcmp(k, "d")) {
                ds++; const char *v = nostr_tag_get(tag, 1);
                if (v && !strcmp(v, "metadesk-session-preferences")) matches++;
            }
        }
        if (ds != 1 || matches != 1) return;
        pthread_mutex_lock(&n->allowlist_mu);
        int64_t created = nostr_event_get_created_at(ev);
        if (created > n->quality_created || (created == n->quality_created &&
            (!n->quality_id[0] || strcmp(id, n->quality_id) < 0))) {
            char *copy = strdup(content);
            if (copy) {
                free(n->quality_cipher); n->quality_cipher = copy;
                n->quality_created = created; strcpy(n->quality_id, id);
            }
        }
        pthread_mutex_unlock(&n->allowlist_mu);
    } else if (kind == NOSTR_KIND_GIFT_WRAP && n->cbs.on_dm && n->signer) {
        MdNostrDmResult result = md_nostr_receive_dm(n, ev);
        const bool live = nostr_simple_pool_get_callback_live_since(n->pool) > 0;
        if (result != MD_NOSTR_DM_OK)
            md_log_emit(live && result != MD_NOSTR_DM_DUPLICATE ? MD_LOG_WARN : MD_LOG_DEBUG,
                        MD_LOG_TAG, "DM ingress rejected: %s%s", md_nostr_dm_result_name(result),
                        live ? "" : " (relay history)");
    } else if (kind == NOSTR_KIND_CATEGORIZED_PEOPLE_LIST) {
        if (!owns_host(n)) return;
        /* NIP-51 categorized people list — check if it's our allowlist.
         * The list is access control: only accept it from our own key
         * with a valid signature. The REQ filter is enforced by the
         * relay, which is not an authorization boundary. */
        const char *author = nostr_event_get_pubkey(ev);
        if (!author || !n->pk_hex || strcmp(author, n->pk_hex) != 0)
            return;
        char canon[65];
        if (nostr_event_validate(ev, canon) != NOSTR_EVENT_VALIDATION_OK) {
            MD_LOG_W("rejected allowlist event with invalid id/sig");
            return;
        }

        if (nostr_event_get_created_at(ev) > (int64_t)time(NULL) + 300) return;
        NostrList *list = NULL;
        bool review = false, failed = false, dropped_features = false;
        cJSON *unknown = NULL;
        if (allowlist_from_event(n, ev, &list, &review, &failed, &unknown, &dropped_features)) {
            test_point(n, MD_NOSTR_TEST_ALLOWLIST_PROCESSING);
            pthread_mutex_lock(&n->allowlist_mu);
            bool pending = false;
            for (size_t i = 0; i < n->acl_unconfirmed_count; i++)
                if (!strcmp(n->acl_unconfirmed[i], canon)) pending = true;
            int64_t created = nostr_event_get_created_at(ev);
            bool applied = !pending && acl_newer(n, created, canon) && !is_stopped(n);
            if (applied) {
                acl_apply(n, list, unknown, review, failed, created, canon, NULL, NULL);
                list = NULL; unknown = NULL;
            }
            pthread_mutex_unlock(&n->allowlist_mu);
            if (applied) {
                if (dropped_features)
                    MD_LOG_W("feature grants suspended: allowlist last written by a host without feature support");
                flush_local_denies(n, NULL);
            }
            nostr_nip51_list_free(list);
            cJSON_Delete(unknown);
            test_point(n, MD_NOSTR_TEST_ALLOWLIST_RECEIVED);
        } else {
            test_point(n, MD_NOSTR_TEST_ALLOWLIST_IGNORED);
        }
    }
}

/* Pool middleware owns the event even on rejection/stopped paths. DM ingress
 * serializes its bounded copy; NIP-51 parsing copies entries, not the event. */
static void md_nostr_event_handler(NostrIncomingEvent *incoming, void *user_data) {
    if (!incoming) return;
    handle_incoming_event(incoming, user_data);
    nostr_event_free(incoming->event);
}

/* ── Lifecycle ────────────────────────────────────────────── */

static bool register_auth(MdNostr *n, NostrRelay *relay) {
    pthread_mutex_lock(&n->work_mu);
    n->auth_signers++;
    pthread_mutex_unlock(&n->work_mu);
    return nostr_relay_set_auth_signer_full(relay, NOSTR_RELAY_AUTH_ON_CHALLENGE,
        n->owner ? md_account_binding_generation(n->owner) : 1,
        n->pk_hex, md_nostr_auth_sign, n, md_nostr_auth_signer_release);
}

struct RelayDiscovery {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    const char *own, *peer;
    MdRelayMetadata local, remote;
    const char *urls[MD_RELAY_TARGET_MAX];
    NostrRelay *relays[MD_RELAY_TARGET_MAX];
    bool finished[MD_RELAY_TARGET_MAX];
    size_t count, pending, bootstrap_count, bootstrap_pending, observers;
    bool foreground_routes;
    bool inbox_only;
    NostrSimplePool *pool;
    NostrPoolSubscription *base, *hints;
#ifdef _WIN32
    MdWinDirectory *cache_dir;
#else
    int cache_fd;
#endif
    char cache_name[65];
};

#define RELAY_CACHE_MAX (256u * 1024u)

#ifndef _WIN32
static bool cache_private_file(int fd) {
    struct stat st;
    return fd >= 0 && !fstat(fd, &st) && md_private_regular_file(&st, geteuid());
}

static int cache_directory(void) {
    char *base = md_managed_store_default_directory();
    if (!base) return -1;
    char *path = NULL;
    if (asprintf(&path, "%s/relay-discovery", base) < 0) path = NULL;
    free(base);
    if (!path) return -1;
    int fd = -1;
    for (char *p = path + 1;; ++p) {
        if (*p && *p != '/') continue;
        char saved = *p;
        *p = 0;
        int rc = mkdir(path, 0700);
        *p = saved;
        if (rc && errno != EEXIST) goto done;
        if (!saved) break;
    }
    fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0700)) {
        close(fd);
        fd = -1;
    }
done:
    free(path);
    return fd;
}

#endif

static bool cache_open(RelayDiscovery *d) {
#ifdef _WIN32
    char *path = md_win_default_directory("/metadesk/relay-discovery");
    d->cache_dir = path ? md_win_directory(path, true) : NULL;
    free(path);
    return d->cache_dir != NULL;
#else
    d->cache_fd = cache_directory();
    return d->cache_fd >= 0;
#endif
}

static void cache_close(RelayDiscovery *d) {
#ifdef _WIN32
    if (d->cache_dir) md_win_directory_close(d->cache_dir);
#else
    if (d->cache_fd >= 0) close(d->cache_fd);
#endif
}

static bool cache_context(RelayDiscovery *d, const MdRelayPlan *bootstrap, const MdIdentity *peer) {
    json_t *scope = json_pack("[sss]", "relay-discovery-v1", d->own, d->peer);
    if (!scope) return false;
    for (size_t i = 0; i < bootstrap->count; ++i)
        if (json_array_append_new(scope, json_string(bootstrap->target[i].url))) goto fail;
    /* Delimit configured trust from hints, which can only supply peer lists. */
    if (json_array_append_new(scope, json_integer(peer->hint_source))) goto fail;
    for (size_t i = 0; i < peer->hint_count; ++i)
        if (json_array_append_new(scope, json_string(peer->hints[i]))) goto fail;
    unsigned char digest[32];
    unsigned int size = 0;
    char *text = json_dumps(scope, JSON_COMPACT);
    bool ok = text && EVP_Digest(text, strlen(text), digest, &size, EVP_sha256(), NULL) &&
        size == sizeof(digest);
    free(text);
    json_decref(scope);
    if (ok) for (size_t i = 0; i < sizeof(digest); ++i)
        snprintf(d->cache_name + 2 * i, 3, "%02x", (unsigned)digest[i]);
    return ok;
fail:
    json_decref(scope);
    return false;
}

static void cache_read(RelayDiscovery *d, MdRelayMetadata *local, MdRelayMetadata *remote) {
#ifdef _WIN32
    HANDLE file = md_win_file(d->cache_dir, d->cache_name, GENERIC_READ, OPEN_EXISTING,
                              FILE_SHARE_READ | FILE_SHARE_DELETE);
    if (file == INVALID_HANDLE_VALUE) return;
    unsigned char *data = NULL;
    size_t size = 0;
    bool ok = md_win_read(file, &data, &size, RELAY_CACHE_MAX);
    CloseHandle(file);
    json_t *cache = ok ? json_loadb((const char *)data, size, JSON_REJECT_DUPLICATES, NULL) : NULL;
    free(data);
#else
    int fd = openat(d->cache_fd, d->cache_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (!cache_private_file(fd) || fstat(fd, &st) || st.st_size > RELAY_CACHE_MAX) {
        if (fd >= 0) close(fd);
        return;
    }
    json_t *cache = json_loadfd(fd, JSON_REJECT_DUPLICATES, NULL);
    close(fd);
#endif
    for (size_t i = 0; i < 4; ++i) {
        NostrEvent *event = event_from_json(json_string_value(json_array_get(cache, i)));
        if (event && nostr_event_get_created_at(event) <= (int64_t)time(NULL) + 30)
            md_relay_metadata_offer(i < 2 ? local : remote, i < 2 ? d->own : d->peer, event);
        nostr_event_free(event);
    }
    json_decref(cache);
}

static void cache_save(RelayDiscovery *d) {
    /* Re-read under the writer lock so two viewers cannot downgrade the file.
     * Readers see a complete old or new snapshot and need no lock. */
#ifdef _WIN32
    HANDLE lock = md_win_file(d->cache_dir, "write.lock", GENERIC_READ | GENERIC_WRITE,
                              OPEN_ALWAYS, FILE_SHARE_READ | FILE_SHARE_WRITE);
    OVERLAPPED region = {0};
    const bool locked = lock != INVALID_HANDLE_VALUE && LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK,
                                                                   0, 1, 0, &region);
    bool ok = locked;
#else
    int lock = openat(d->cache_fd, "write.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    bool ok = cache_private_file(lock) && flock(lock, LOCK_EX) == 0;
#endif
    MdRelayMetadata local = {0}, remote = {0};
    if (ok) {
        cache_read(d, &local, &remote);
        md_relay_metadata_offer(&local, d->own, d->local.nip65);
        md_relay_metadata_offer(&local, d->own, d->local.dm);
        md_relay_metadata_offer(&remote, d->peer, d->remote.nip65);
        md_relay_metadata_offer(&remote, d->peer, d->remote.dm);
        const NostrEvent *events[] = {local.nip65, local.dm, remote.nip65, remote.dm};
        json_t *cache = json_array();
        ok = cache != NULL;
        for (size_t i = 0; ok && i < 4; ++i) {
            char *text = events[i] ? nostr_event_serialize_compact(events[i]) : NULL;
            ok = (!events[i] || text) &&
                !json_array_append_new(cache, text ? json_string(text) : json_null());
            free(text);
        }
        char *text = ok ? json_dumps(cache, JSON_COMPACT) : NULL;
        json_decref(cache);
#ifdef _WIN32
        ok = text && strlen(text) <= RELAY_CACHE_MAX &&
            md_win_replace_snapshot(d->cache_dir, d->cache_name, text, strlen(text));
#else
        unlinkat(d->cache_fd, "pending", 0);

        int fd = text && strlen(text) <= RELAY_CACHE_MAX ? openat(d->cache_fd, "pending",
            O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
        ok = false;
        if (fd >= 0) {
            size_t len = strlen(text);
            ok = write(fd, text, len) == (ssize_t)len && !fsync(fd) &&
                !renameat(d->cache_fd, "pending", d->cache_fd, d->cache_name);
            close(fd);
            if (!ok) unlinkat(d->cache_fd, "pending", 0);
        }
#endif
        free(text);
    }
    if (!ok) MD_LOG_W("could not persist relay discovery metadata");
#ifdef _WIN32
    if (lock != INVALID_HANDLE_VALUE) {
        if (locked) UnlockFileEx(lock, 0, 1, 0, &region);
        CloseHandle(lock);
    }
#else
    if (lock >= 0) close(lock);
#endif
    md_relay_metadata_clear(&local);
    md_relay_metadata_clear(&remote);
}

static void discovery_event(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *data) {
    (void)sub;
    RelayDiscovery *d = data;
    const char *author = in->event ? nostr_event_get_pubkey(in->event) : NULL;
    if (author && (!d->inbox_only || nostr_event_get_kind(in->event) == NOSTR_KIND_DM_RELAY_LIST) &&
        nostr_event_get_created_at(in->event) <= (int64_t)time(NULL) + 30) {
        pthread_mutex_lock(&d->mu);
        bool changed = false;
        for (size_t i = 0; !strcmp(author, d->own) && i < d->bootstrap_count; ++i)
            if (in->relay == d->relays[i]) {
                changed = md_relay_metadata_offer(&d->local, d->own, in->event);
                break;
            }
        for (size_t i = 0; !strcmp(author, d->peer) && i < d->count; ++i)
            if (in->relay == d->relays[i]) {
                changed |= md_relay_metadata_offer(&d->remote, d->peer, in->event);
                break;
            }
        if (changed && d->pool) cache_save(d);
        pthread_mutex_unlock(&d->mu);
    }
    nostr_event_free(in->event);
}

static void discovery_finish(RelayDiscovery *d, NostrRelay *relay) {
    pthread_mutex_lock(&d->mu);
    for (size_t i = 0; i < d->count; ++i) {
        if (!d->finished[i] && d->relays[i] == relay) {
            d->finished[i] = true;
            d->pending--;
            if (i < d->bootstrap_count) d->bootstrap_pending--;
            pthread_cond_signal(&d->cv);
            break;
        }
    }
    pthread_mutex_unlock(&d->mu);
}

static void discovery_connection(NostrRelay *relay, NostrRelayConnectionState old,
    NostrRelayConnectionState state, void *data) {
    if (state == NOSTR_RELAY_STATE_CONNECTED) MD_PERF_MARK(relay_connect);
    if (state == NOSTR_RELAY_STATE_BACKOFF ||
        (state == NOSTR_RELAY_STATE_DISCONNECTED && old != NOSTR_RELAY_STATE_DISCONNECTED))
        discovery_finish(data, relay);
}

static void discovery_observer_release(void *data) {
    RelayDiscovery *d = data;
    pthread_mutex_lock(&d->mu);
    d->observers--;
    pthread_cond_signal(&d->cv);
    pthread_mutex_unlock(&d->mu);
}

static void discovery_state(NostrPoolSubscription *sub, NostrRelay *relay, const char *state,
    const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub;
    if (info->frame.connection_generation != nostr_relay_get_connection_generation(relay)) return;
    const char *url = nostr_relay_get_url_const(relay);
    if (!strcmp(state, "CLOSED")) {
        MD_LOG_W("relay-list discovery CLOSED on %s: %s", url, reason ? reason : "(no reason)");
        RelayDiscovery *d = data;
        /* Foreground viewer discovery can fall back after CLOSED; the pool
         * still handles AUTH and reconnect for the operational subscriptions. */
        if (!d->foreground_routes || d->pool) {
            if (info->recovery == NOSTR_POOL_RECOVERY_BACKOFF) return;
            if (info->recovery == NOSTR_POOL_RECOVERY_AWAIT_AUTH)
                for (size_t i = 0; i < d->bootstrap_count; ++i)
                    if (d->relays[i] == relay) return;
        }
    } else if (strcmp(state, "EOSE")) return;
    else MD_PERF_MARK(eose);
    discovery_finish(data, relay);
}

static NostrRelay *route_relay(MdNostr *n, const MdRelayTarget *target, unsigned roles) {
    if (is_stopped(n)) return NULL;
    NostrRelay *relay = NULL;
    size_t index = 0;
    pthread_mutex_lock(&n->pool->pool_mutex);
    for (; index < n->pool->relay_count; ++index) {
        NostrRelay *candidate = n->pool->relays[index];
        if (!strcmp(nostr_relay_get_url_const(candidate), target->url)) { relay = candidate; break; }
    }
    pthread_mutex_unlock(&n->pool->pool_mutex);
    bool existing = relay != NULL;
    if (!relay) {
        if (index >= ROUTE_RELAY_LIMIT) return NULL;
        relay = md_relay_session_register(n->pool, target);
        if (!relay) return NULL;
    }
    /* Bootstrap relays are operator-approved. A peer's hint alone may not
     * solicit a signature; grant AUTH there only for an operational route. */
    if ((!existing && (roles || target->source == MD_RELAY_CONFIGURED)) ||
        (existing && roles && !n->routes[index] && target->source != MD_RELAY_CONFIGURED))
        if (!register_auth(n, relay)) return NULL;
    n->routes[index] |= roles;
    if (!existing) nostr_simple_pool_ensure_relay_async(n->pool, nostr_relay_get_url_const(relay));
    MD_LOG_I("relay %s (%s), roles=0x%x", target->url, md_relay_source_name(target->source), roles);
    return relay;
}

static NostrPoolSubscription *discover_subscribe(NostrSimplePool *pool, RelayDiscovery *d,
    size_t offset, size_t count, bool include_own) {
    if (!count) return NULL;
    NostrFilters *filters = nostr_filters_new();
    /* Separate limit:1 filters per replaceable coordinate. A limit across
     * both kinds/authors can starve a less recently updated list. */
    const char *authors[] = {d->peer, d->own};
    const int kinds[] = {NOSTR_KIND_RELAY_LIST_METADATA, NOSTR_KIND_DM_RELAY_LIST};
    for (size_t a = 0; filters && a < (include_own ? 2u : 1u); ++a) {
        if (a && !strcmp(d->own, d->peer)) break;
        for (size_t k = d->inbox_only ? 1 : 0; k < 2; ++k) {
            NostrFilter *f = nostr_filter_builder_build(nostr_filter_builder_limit(
                nostr_filter_builder_authors(nostr_filter_builder_kinds(
                    nostr_filter_builder_new(), kinds[k], -1), authors[a], NULL), 1));
            if (f) { nostr_filters_add(filters, f); nostr_filter_free(f); }
        }
    }
    if (filters) MD_PERF_MARK(req_registered);
    NostrPoolSubscription *sub = filters ? nostr_simple_pool_subscription_open(
        pool, d->urls + offset, count, filters, true, discovery_event, discovery_state, d) : NULL;
    nostr_filters_free(filters);
    if (!sub) for (size_t i = offset; i < offset + count; ++i) discovery_finish(d, d->relays[i]);
    return sub;
}

static void discovery_cleanup(RelayDiscovery *d) {
    nostr_pool_subscription_free(d->hints);
    nostr_pool_subscription_free(d->base);
    for (size_t i = 0; i < d->count; ++i)
        nostr_relay_set_state_callback_full(d->relays[i], NULL, NULL, NULL);
    if (d->pool) nostr_simple_pool_free(d->pool);
    pthread_mutex_lock(&d->mu);
    while (d->observers) pthread_cond_wait(&d->cv, &d->mu);
    pthread_mutex_unlock(&d->mu);
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    md_relay_metadata_clear(&d->local);
    md_relay_metadata_clear(&d->remote);
    if (d->pool) cache_close(d);
}

static bool discover_routes(MdNostr *n, const MdRelayPlan *bootstrap, const MdIdentity *peer) {
    const uint64_t discovery_dns = md_monotonic_ns() + 10000000000ULL;
    RelayDiscovery stack = {.own = n->pk_hex, .peer = n->route_peer,
                        .foreground_routes = n->cbs.on_client_request_result != NULL};
    MdRelayPlan discovery = {.deadline_ns = discovery_dns};
    md_relay_plan_build(&discovery, MD_RELAY_DISCOVERY, bootstrap, peer, NULL);
    RelayDiscovery *d = &stack;
    bool warm = false;
    if (stack.foreground_routes) {
        RelayDiscovery *live = calloc(1, sizeof(*live));
        if (live) {
            *live = stack;
            bool cache_ready = cache_context(live, bootstrap, peer) && cache_open(live);
            if (cache_ready) live->pool = nostr_simple_pool_new();
            if (live->pool) {
                d = n->viewer_discovery = live;
                nostr_simple_pool_set_auto_unsub_on_eose(d->pool, false);
                cache_read(d, &d->local, &d->remote);
                warm = d->local.dm || d->local.nip65 || d->remote.dm || d->remote.nip65;
            } else {
                if (cache_ready) cache_close(live);
                free(live);
            }
        }
    }
    NostrSimplePool *pool = d->pool ? d->pool : n->pool;
    /* The pool is new and empty. Suspend its background dial until every
     * scoped filter, AUTH decision and failure observer is installed. */
    nostr_simple_pool_disconnect_all(pool);
    pthread_mutex_init(&d->mu, NULL);
    md_cond_init_monotonic(&d->cv);
    for (size_t i = 0; i < discovery.count; ++i) {
        MdRelayTarget *target = &discovery.target[i];
        /* Self-connect must not put our own key on untrusted hint relays. */
        if (target->source != MD_RELAY_CONFIGURED && !strcmp(d->own, d->peer)) continue;
        NostrRelay *relay = d->pool ? md_relay_session_register(pool, target) : route_relay(n, target, 0);
        if (relay && d->pool && target->source == MD_RELAY_CONFIGURED && !register_auth(n, relay))
            continue;
        if (!relay) continue;
        d->relays[d->count] = relay;
        d->urls[d->count++] = d->pool ? nostr_relay_get_url_const(relay) : target->url;
        if (target->source == MD_RELAY_CONFIGURED) d->bootstrap_count++;
    }
    d->pending = d->observers = d->count;
    d->bootstrap_pending = d->bootstrap_count;
    for (size_t i = 0; i < d->count; ++i)
        nostr_relay_set_state_callback_full(d->relays[i], discovery_connection, d, discovery_observer_release);
    d->base = discover_subscribe(pool, d, 0, d->bootstrap_count, true);
    d->hints = discover_subscribe(pool, d, d->bootstrap_count,
        d->count - d->bootstrap_count, false);
    if (!warm) nostr_simple_pool_start(pool);
    const uint64_t history_deadline = md_monotonic_ns() + 10000000000ULL;
    pthread_mutex_lock(&d->mu);
    while (!warm && (d->foreground_routes ? d->bootstrap_pending : d->pending) &&
           !md_cond_timedwait_until(&d->cv, &d->mu, history_deadline)) {}
    if (!warm && d->foreground_routes && !d->bootstrap_pending && d->pending) {
        /* Optional hints get a bounded grace after the bootstrap boundaries;
         * their absence must not hold up the session request. */
        uint64_t grace = md_monotonic_ns() + 150000000ULL;
        if (grace > history_deadline) grace = history_deadline;
        while (d->pending && !md_cond_timedwait_until(&d->cv, &d->mu, grace)) {}
    }
    if (!warm && d->pending) MD_LOG_W("relay-list discovery incomplete: %zu relays did not finish", d->pending);
    /* Operational routes are immutable on this bridge. Refreshes update the
     * cache for future bridges, not an inbox or publish already in use. */
    MdRelayMetadata local = {
        d->local.nip65 ? nostr_event_copy(d->local.nip65) : NULL,
        d->local.dm ? nostr_event_copy(d->local.dm) : NULL,
    };
    MdRelayMetadata remote = {
        d->remote.nip65 ? nostr_event_copy(d->remote.nip65) : NULL,
        d->remote.dm ? nostr_event_copy(d->remote.dm) : NULL,
    };
    pthread_mutex_unlock(&d->mu);
    if (warm) nostr_simple_pool_start(pool);
    if (!d->pool) discovery_cleanup(d);

    const MdRelayRole purposes[] = {MD_RELAY_DM_IN, MD_RELAY_DM_OUT, MD_RELAY_FETCH, MD_RELAY_STORE};
    const unsigned roles[] = {ROUTE_IN, ROUTE_OUT, ROUTE_FETCH, ROUTE_STORE};
    MdRelayPlan plans[4] = {0};
    /* A silent relay may exhaust history time, but may not make already
     * received metadata unusable or force all subsequent DNS checks to fail. */
    const uint64_t planning_deadline = md_monotonic_ns() + 10000000000ULL;
    for (size_t p = 0; p < 4; ++p) {
        if (n->managed_documents && (roles[p] == ROUTE_OUT || (roles[p] == ROUTE_IN && !n->cbs.presence_reply))) continue;
        if (roles[p] == ROUTE_FETCH && !n->managed_documents && !n->quality_preferences && !owns_host(n)) continue;
        plans[p].deadline_ns = planning_deadline;
        bool outgoing = roles[p] == ROUTE_OUT;
        md_relay_plan_build(&plans[p], purposes[p], bootstrap, outgoing ? peer : NULL,
                            outgoing ? &remote : &local);
    }
    if ((!n->managed_documents || n->cbs.presence_reply) && !plans[0].count) {
        MD_LOG_W("%s; receiving on configured bootstrap relays",
            local.dm ? "local DM relay list has no usable targets" : "no local DM relay list");
        md_relay_plan_build(&plans[0], MD_RELAY_BOOTSTRAP, bootstrap, NULL, NULL);
    }
    MdRelayUse targets[ROUTE_RELAY_LIMIT];
    size_t selected = md_relay_plan_union(plans, roles, 4, targets);
    for (size_t i = 0; !d->pool && i < d->count; ++i) {
        size_t j = 0;
        while (j < selected && strcmp(targets[j].target->url, d->urls[i])) j++;
        if (j == selected) nostr_simple_pool_remove_relay(n->pool, d->urls[i]);
    }
    unsigned admitted = 0;
    for (size_t j = 0; j < selected; ++j)
        if (route_relay(n, targets[j].target, targets[j].mask)) admitted |= targets[j].mask;
    /* Drop discovery-only connections before taking the immutable relay
     * snapshot; compact role bits as well. */
    for (size_t i = n->pool->relay_count; i > 0; --i) {
        size_t index = i - 1;
        if (n->routes[index]) continue;
        char url[MD_RELAY_URL_MAX + 1];
        snprintf(url, sizeof(url), "%s", nostr_relay_get_url_const(n->pool->relays[index]));
        if (nostr_simple_pool_remove_relay(n->pool, url)) {
            memmove(&n->routes[index], &n->routes[index + 1],
                    (n->pool->relay_count - index) * sizeof(n->routes[0]));
            n->routes[n->pool->relay_count] = 0;
        }
    }
    if ((!n->managed_documents || n->cbs.presence_reply) && !(admitted & ROUTE_IN)) {
        MD_LOG_W("DM inbox targets failed admission; receiving on configured bootstrap relays");
        for (size_t i = 0; i < bootstrap->count; ++i)
            if (route_relay(n, &bootstrap->target[i], ROUTE_IN)) admitted |= ROUTE_IN;
    }
    /* Keep listening on outgoing routes for older hosts and the configured
     * compatibility copy from upgraded hosts. */
    for (size_t i = 0; i < n->pool->relay_count; ++i)
        if (n->routes[i] & ROUTE_OUT) n->routes[i] |= ROUTE_IN;
    for (size_t p = 0; p < 4; ++p) md_relay_plan_clear(&plans[p]);
    md_relay_plan_clear(&discovery);
    md_relay_metadata_clear(&local);
    md_relay_metadata_clear(&remote);
    return n->managed_documents ? (admitted & ROUTE_FETCH) != 0 :
        (admitted & (ROUTE_IN | ROUTE_OUT)) == (ROUTE_IN | ROUTE_OUT);
}

/* Shared kind-10050 routing. Presence uses an anonymous discovery pool;
 * session replies retain the configured host pool and its AUTH behavior. */
static bool lookup_inbox_plan(MdNostr *n, NostrSimplePool *pool, const char *peer,
    const MdRelayPlan *configured, uint64_t send_deadline, GoContext *cancel, MdRelayPlan *plan) {
    if (is_stopped(n) || !publish_ms_left(send_deadline) || go_context_is_canceled(cancel)) return false;
    uint64_t deadline = earlier_deadline(send_deadline, UINT64_C(2000000000));
    RelayDiscovery d = {.own = n->pk_hex, .peer = peer, .inbox_only = true};
    pthread_mutex_lock(&pool->pool_mutex);
    for (size_t i = 0; i < pool->relay_count && i < MD_RELAY_TARGET_MAX; ++i) {
        d.relays[d.count] = pool->relays[i];
        d.urls[d.count++] = nostr_relay_get_url_const(pool->relays[i]);
    }
    pthread_mutex_unlock(&pool->pool_mutex);
    pthread_mutex_init(&d.mu, NULL);
    md_cond_init_monotonic(&d.cv);
    d.pending = d.count;
    d.bootstrap_count = pool == n->pool ? d.count : 0;
    d.bootstrap_pending = d.bootstrap_count;
    NostrPoolSubscription *sub = discover_subscribe(pool, &d, 0, d.count, false);
    pthread_mutex_lock(&d.mu);
    while (d.pending && !is_stopped(n) && !go_context_is_canceled(cancel) &&
           !md_cond_timedwait_until(&d.cv, &d.mu, deadline)) {}
    bool complete = sub && !d.pending;
    pthread_mutex_unlock(&d.mu);
    nostr_pool_subscription_free(sub);
    pthread_cond_destroy(&d.cv);
    pthread_mutex_destroy(&d.mu);
    if (d.remote.dm && !is_stopped(n) && publish_ms_left(send_deadline) && !go_context_is_canceled(cancel)) {
        plan->deadline_ns = earlier_deadline(send_deadline, UINT64_C(2000000000));
        md_relay_plan_build(plan, MD_RELAY_DM_IN, configured, NULL, &d.remote);
    }
    md_relay_metadata_clear(&d.local);
    md_relay_metadata_clear(&d.remote);
    return complete;
}

static bool lookup_reply_plan(PublishBatch *batch, MdRelayPlan *plan) {
    MdNostr *n = batch->bridge;
    MdRelayPlan configured = {0};
    for (size_t i = 0; i < n->relay_count; ++i)
        md_relay_plan_add(&configured, n->relay_urls[i], MD_RELAY_CONFIGURED);
    bool complete = lookup_inbox_plan(n, n->pool, batch->author, &configured,
        batch->deadline, n->publish_cancel.context, plan);
    md_relay_plan_clear(&configured);
    return complete;
}

/* Called with work_mu held. Configured routes are already publishing; use
 * only the remaining union capacity, never removing an inbox or ACL relay. */
static void publish_inbox_locked(PublishBatch *batch, const MdRelayPlan *plan) {
    MdNostr *n = batch->bridge;
    for (size_t i = 0; i < plan->count && !n->closing && publish_ms_left(batch->deadline) &&
         n->reply_connections < REPLY_CONNECTION_MAX &&
         n->relay_count + n->reply_connections < ROUTE_RELAY_LIMIT; ++i) {
        const MdRelayTarget *target = &plan->target[i];
        if (target->source == MD_RELAY_CONFIGURED) continue;
        bool duplicate = false;
        for (size_t j = 0; j < n->relay_count; ++j)
            if (!strcmp(n->relay_urls[j], target->url)) { duplicate = true; break; }
        if (duplicate) continue;
        PublishArg *job = &batch->jobs[batch->started];
        *job = (PublishArg){.batch = batch, .target = {strdup(target->url), target->source}};
        if (!job->target.url) continue;
        if (pthread_create(&job->thread, NULL, publish_one_thread, job) == 0) {
            batch->started++;
            batch->pending++;
            n->reply_connections++;
        } else free(job->target.url);
    }
}

static void *discover_reply_routes(void *arg) {
    PublishBatch *batch = arg;
    MdNostr *n = batch->bridge;
    pthread_mutex_lock(&n->work_mu);
    uint64_t now = md_monotonic_ns();
    if (n->closing || !publish_ms_left(batch->deadline)) goto done;
    for (size_t i = 0; i < REPLY_CACHE_MAX; ++i) {
        ReplyPlan *cached = n->reply_cache[i];
        if (cached && cached->until > now && !strcmp(cached->author, batch->author)) {
            publish_inbox_locked(batch, &cached->plan);
            goto done;
        }
    }
    pthread_mutex_unlock(&n->work_mu);
    MdRelayPlan plan = {0};
    bool complete = lookup_reply_plan(batch, &plan);
    pthread_mutex_lock(&n->work_mu);
    publish_inbox_locked(batch, &plan);
    if (complete && plan.count && !n->closing) {
        size_t slot = 0;
        for (size_t i = 0; i < REPLY_CACHE_MAX; ++i) {
            if (n->reply_cache[i] && !strcmp(n->reply_cache[i]->author, batch->author)) {
                slot = i;
                break;
            }
            if (!n->reply_cache[i] || (n->reply_cache[slot] &&
                n->reply_cache[i]->until < n->reply_cache[slot]->until)) slot = i;
        }
        ReplyPlan *cached = n->reply_cache[slot];
        if (cached) md_relay_plan_clear(&cached->plan);
        else cached = n->reply_cache[slot] = malloc(sizeof(*cached));
        if (cached) {
            memcpy(cached->author, batch->author, sizeof(cached->author));
            cached->until = md_monotonic_ns() + 300000000000ULL;
            cached->plan = plan;
            memset(&plan, 0, sizeof(plan));
        }
    }
    md_relay_plan_clear(&plan);
done:
    n->reply_lookups--;
    publish_finished(batch, false, false);
    pthread_mutex_unlock(&n->work_mu);
    return NULL;
}

static void scoped_event(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *data) {
    (void)sub;
    md_nostr_event_handler(in, data);
}

static void scoped_documents_state(NostrPoolSubscription *sub, NostrRelay *relay,
    const char *state, const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub; (void)info;
    md_nostr_subscription_handler(relay, state, reason, data);
}

static void scoped_inbox_state(NostrPoolSubscription *sub, NostrRelay *relay,
    const char *state, const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub;
    MdNostr *n = data;
    bool closed = !strcmp(state, "CLOSED");
    if (is_stopped(n) || (!closed && strcmp(state, "EOSE")) ||
        info->frame.connection_generation != nostr_relay_get_connection_generation(relay)) return;
    if (n->cbs.on_client_inbox_change) {
        bool changed = false, recovered = false;
        pthread_mutex_lock(&n->work_mu);
        for (size_t i = 0; i < n->relay_count; ++i) {
            if (n->relays[i] != relay) continue;
            MdRelayState *rs = &n->relay_states[i];
            const NostrRelayFrameInfo *old = &rs->inbox_boundary.frame;
            if (old->connection_generation < info->frame.connection_generation ||
                (old->connection_generation == info->frame.connection_generation &&
                 old->sequence < info->frame.sequence)) {
                recovered = !closed && old->connection_generation &&
                    (rs->inbox_closed || old->connection_generation != info->frame.connection_generation);
                rs->inbox_boundary = *info;
                rs->inbox_closed = closed;
                changed = true;
            }
            break;
        }
        pthread_mutex_unlock(&n->work_mu);
        if (changed) n->cbs.on_client_inbox_change(recovered, n->cbs.dm_userdata);
    }
    if (!closed) return;
    const char *url = nostr_relay_get_url_const(relay);
    MD_LOG_W("DM inbox CLOSED on %s: %s", url, reason ? reason : "(no reason)");
    if (n->cbs.on_dm_relay_closed) n->cbs.on_dm_relay_closed(reason, n->cbs.dm_userdata);
    if (info->recovery != NOSTR_POOL_RECOVERY_AWAIT_AUTH &&
        info->recovery != NOSTR_POOL_RECOVERY_BACKOFF && n->cbs.on_dm_relay_unavailable)
        n->cbs.on_dm_relay_unavailable(url, reason, n->cbs.dm_userdata);
}

bool md_nostr_client_routes_failed(MdNostr *n, bool publish_rejected) {
    if (!n) return false;
    bool any = false, all = true;
    pthread_mutex_lock(&n->work_mu);
    /* EVENT may precede CLOSED on the wire. Finish already delivered DMs
     * before reporting that there are no routes left for a host answer. */
    if (n->dm_busy || n->dm_count || n->dm_reserved || publish_rejected || !n->routed) {
        bool failed = !n->dm_busy && !n->dm_count && !n->dm_reserved && publish_rejected;
        pthread_mutex_unlock(&n->work_mu);
        return failed;
    }
    for (size_t i = 0; i < n->relay_count; ++i) {
        if (!(n->routes[i] & ROUTE_IN)) continue;
        any = true;
        const MdRelayState *rs = &n->relay_states[i];
        const NostrPoolCallbackInfo *b = &rs->inbox_boundary;
        if (!rs->inbox_closed || b->frame.connection_generation !=
                nostr_relay_get_connection_generation(n->relays[i])) { all = false; break; }
        if (b->recovery == NOSTR_POOL_RECOVERY_BACKOFF) { all = false; break; }
        if (b->recovery == NOSTR_POOL_RECOVERY_AWAIT_AUTH) {
            NostrRelayAuthStatus auth;
            if (!nostr_relay_get_auth_status(n->relays[i], &auth) ||
                auth.connection_generation != b->frame.connection_generation ||
                auth.auth_generation != b->frame.auth_generation ||
                (auth.state != NOSTR_RELAY_AUTH_STATE_REJECTED &&
                 auth.state != NOSTR_RELAY_AUTH_STATE_FAILED)) { all = false; break; }
        }
    }
    pthread_mutex_unlock(&n->work_mu);
    return any && all;
}

static NostrPoolSubscription *subscribe_route(MdNostr *n, unsigned role, NostrFilters *filters,
                                               NostrPoolStateFunc on_state) {
    const char *urls[ROUTE_RELAY_LIMIT];
    size_t count = 0;
    for (size_t i = 0; i < n->relay_count && count < ROUTE_RELAY_LIMIT; ++i)
        if (n->routes[i] & role) urls[count++] = n->relay_urls[i];
    return count ? nostr_simple_pool_subscription_open(n->pool, urls, count, filters,
        false, scoped_event, on_state, n) : NULL;
}

struct MdNostrDocument {
    MdNostr *bridge;
    NostrPoolSubscription *sub;
    MdDocumentEvent event;
    MdDocumentBoundary boundary;
    void *data;
};

size_t md_nostr_document_routes(MdNostr *n, bool write, const char *out[MD_RELAY_TARGET_MAX]) {
    if (!n || !n->managed_documents || !out || is_stopped(n)) return 0;
    size_t count = 0;
    unsigned role = write ? ROUTE_STORE : ROUTE_FETCH;
    for (size_t i = 0; i < n->relay_count && count < MD_RELAY_TARGET_MAX; ++i)
        if (n->routes[i] & role) out[count++] = n->relay_urls[i];
    return count;
}

uint64_t md_nostr_document_generation(MdNostr *n, const char *url) {
    if (!n || !n->managed_documents || !url || is_stopped(n)) return 0;
    for (size_t i = 0; i < n->relay_count; ++i)
        if ((n->routes[i] & ROUTE_FETCH) && !strcmp(n->relay_urls[i], url) &&
            nostr_relay_get_connection_state(n->relays[i]) == NOSTR_RELAY_STATE_CONNECTED)
            return nostr_relay_get_connection_generation(n->relays[i]);
    return 0;
}

static void managed_document_event(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *data) {
    (void)sub;
    MdNostrDocument *doc = data;
    if (!is_stopped(doc->bridge)) {
        const char *url = nostr_relay_get_url_const(in->relay);
        char *json = nostr_event_serialize_compact(in->event);
        doc->event(url, json, doc->data); /* NULL is a local admission failure. */
        free(json);
    }
    nostr_event_free(in->event);
}

static void managed_document_state(NostrPoolSubscription *sub, NostrRelay *relay,
    const char *state, const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub;
    MdNostrDocument *doc = data;
    MdNostr *n = doc->bridge;
    if (is_stopped(n) || info->frame.connection_generation != nostr_relay_get_connection_generation(relay)) return;
    const NostrSubscription *active = nostr_simple_pool_get_callback_subscription(n->pool);
    MdDocumentHistory status;
    if (!strcmp(state, "EOSE"))
        status = active && !nostr_subscription_events_dropped(active) ? MD_DOCUMENT_EOSE : MD_DOCUMENT_INCOMPLETE;
    else if (!strcmp(state, "CLOSED")) {
        MD_LOG_W("management document REQ closed on %s: %s", nostr_relay_get_url_const(relay), reason ? reason : "no reason");
        switch (info->recovery) {
        case NOSTR_POOL_RECOVERY_AWAIT_AUTH: status = MD_DOCUMENT_AUTH_PENDING; break;
        case NOSTR_POOL_RECOVERY_AUTH_REFUSED: status = MD_DOCUMENT_AUTH_REFUSED; break;
        case NOSTR_POOL_RECOVERY_BACKOFF: status = MD_DOCUMENT_RECOVERING; break;
        /* RECONNECT will retry in a future generation. This REQ was refused
         * for the current connection and must not look like ongoing EOSE. */
        default: status = MD_DOCUMENT_REFUSED; break;
        }
    } else return;
    doc->boundary(nostr_relay_get_url_const(relay), info->frame.connection_generation, status, doc->data);
}

MdNostrDocument *md_nostr_document_open(MdNostr *n, const char *filter,
    MdDocumentEvent event, MdDocumentBoundary boundary, void *data) {
    if (!n || !n->managed_documents || !filter || !event || !boundary || !operation_begin(n)) return NULL;
    const char *urls[MD_RELAY_TARGET_MAX];
    size_t count = md_nostr_document_routes(n, false, urls);
    MdNostrDocument *doc = count ? calloc(1, sizeof(*doc)) : NULL;
    NostrFilters *fs = doc ? nostr_filters_new() : NULL;
    NostrFilter *f = fs ? nostr_filter_new() : NULL;
    if (f && !nostr_filter_deserialize(f, filter) && nostr_filters_add(fs, f)) {
        doc->bridge = n;
        doc->event = event;
        doc->boundary = boundary;
        doc->data = data;
        /* Replays must be delivered if previous local admission failed. The
         * durable document winner is the idempotency boundary, not the pool. */
        doc->sub = nostr_simple_pool_subscription_open(n->pool, urls, count, fs, false,
            managed_document_event, managed_document_state, doc);
    }
    nostr_filter_free(f);
    nostr_filters_free(fs);
    if (doc && !doc->sub) { free(doc); doc = NULL; }
    operation_end(n);
    return doc;
}

void md_nostr_document_close(MdNostrDocument *doc) {
    if (!doc) return;
    nostr_pool_subscription_free(doc->sub);
    free(doc);
}

MdDocumentSendResult md_nostr_document_send(MdNostr *n, const char *url, const char *wire) {
    if (!n || !n->managed_documents || !url || !operation_begin(n)) return MD_DOCUMENT_NOT_SENT;
    MdDocumentSendResult r = MD_DOCUMENT_NOT_SENT;
    NostrEvent *event = event_from_json(wire);
    for (size_t i = 0; event && i < n->relay_count; ++i) {
        if (!(n->routes[i] & ROUTE_STORE) || strcmp(url, n->relay_urls[i])) continue;
        Error *err = NULL;
        bool ok = nostr_relay_publish_and_wait_with_context(n->relays[i], event, 0, n->publish_cancel.context, &err);
        r = ok ? MD_DOCUMENT_ACKNOWLEDGED : MD_DOCUMENT_UNKNOWN;
        /* The pinned API reports OK(false) through the ordinary OK callback;
         * no transport error can be mistaken for positive acknowledgment. */
        if (err) free_error(err);
        break;
    }
    nostr_event_free(event);
    operation_end(n);
    return r;
}

/* Legacy hosts subscribe once with the full merged filter set: live NIP-17 DM
 * subscription plus our own NIP-51 allowlist (kind:30000). nostrc
 * replaces the pool's shared filter set on every subscribe call while
 * subscriptions borrow it, so all filters must go out in a single REQ
 * batch — see md_nostr_refresh_allowlist(). */
static int md_nostr_subscribe(MdNostr *n) {
    MD_PERF_MARK(req_registered);
    NostrFilters *filters = nostr_filters_new();
    if (!filters) return -1;

    size_t added = 0;

    /* kind:1059 gift-wraps addressed to us.
     * NIP-59 randomizes timestamps up to two days into the past. Include
     * that full window plus reconnect slack, and bound relay backfill. */
    if (n->cbs.on_dm) {
        NostrFilter *f = nostr_filter_builder_build(
            nostr_filter_builder_limit(nostr_filter_builder_since(
                nostr_filter_builder_tag(
                    nostr_filter_builder_kinds(
                        nostr_filter_builder_new(),
                        NOSTR_KIND_GIFT_WRAP, -1),
                    "p", n->pk_hex),
                (int64_t)time(NULL) - (2 * 86400 + 300)),
                MD_NOSTR_DM_DEDUP_CAPACITY));
        if (f && n->routed) {
            if (nostr_filters_add(filters, f))
                n->inbox_sub = subscribe_route(n, ROUTE_IN, filters, scoped_inbox_state);
            nostr_filter_free(f);
            nostr_filters_free(filters);
            filters = nostr_filters_new();
            if (!n->inbox_sub || !filters) { nostr_filters_free(filters); return -1; }
        } else if (f) {
            nostr_filters_add(filters, f);
            nostr_filter_free(f);
            added++;
        }
    }

    /* kind:30000, authors:[our_pk], #d:["metadesk-allowlist"].
     * limit:1 — addressable event (NIP-33), only the latest exists;
     * the subscription stays open for live replacements. */
    if (owns_host(n)) {
        NostrFilter *f = nostr_filter_builder_build(
            nostr_filter_builder_limit(
                nostr_filter_builder_tag(
                    nostr_filter_builder_authors(
                        nostr_filter_builder_kinds(
                            nostr_filter_builder_new(),
                            NOSTR_KIND_CATEGORIZED_PEOPLE_LIST, -1),
                        n->pk_hex, NULL),
                    "d", "metadesk-allowlist"),
                1));
        if (f) {
            nostr_filters_add(filters, f);
            nostr_filter_free(f);
            added++;
        }
    }

    if (n->quality_preferences) {
        NostrFilter *f = nostr_filter_builder_build(nostr_filter_builder_limit(
            nostr_filter_builder_tag(nostr_filter_builder_authors(nostr_filter_builder_kinds(
                nostr_filter_builder_new(), NOSTR_KIND_APPLICATION_SPECIFIC_DATA, -1), n->pk_hex, NULL),
                "d", "metadesk-session-preferences"), 1));
        if (f) { nostr_filters_add(filters, f); nostr_filter_free(f); added++; }
    }
    if (n->routed) {
        if (added) n->documents_sub = subscribe_route(n, ROUTE_FETCH, filters, scoped_documents_state);
        nostr_filters_free(filters);
        return !added || n->documents_sub ? 0 : -1;
    }
    if (added > 0)
        nostr_simple_pool_subscribe(n->pool, (const char **)n->relay_urls,
                                    n->relay_count, *filters, false);
    nostr_filters_free(filters);
    return added > 0 ? 0 : -1;
}

/* ── Private availability: neither session admission nor public discovery ── */

#define PRESENCE_PACE_NS UINT64_C(125000000)

bool md_nostr_presence_ready(MdNostr *n) {
    if (!n || !n->presence_eose || is_stopped(n)) return false;
    pthread_mutex_lock(&n->work_mu);
    bool ready = false;
    for (size_t i = 0; i < n->presence_relay_count && !ready; ++i)
        ready = n->presence_eose[i] && nostr_relay_is_connected(n->presence_relays[i]) &&
            n->presence_eose[i] == nostr_relay_get_connection_generation(n->presence_relays[i]);
    pthread_mutex_unlock(&n->work_mu);
    return ready;
}

/* Caller holds work_mu. */
static void presence_discard_oldest(MdNostr *n) {
    free(n->presence_queue[n->presence_head].json);
    md_signer_cancel_free(n->presence_queue[n->presence_head].cancel);
    n->presence_head = (n->presence_head + 1) % PRESENCE_QUEUE_CAPACITY;
    --n->presence_count;
}

static void presence_event(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *data) {
    (void)sub;
    MdNostr *n = data;
    NostrEvent *ev = in->event;
    NostrTag *tag = ev && nostr_tags_size(ev->tags) == 1 ? nostr_tags_get(ev->tags, 0) : NULL;
    if ((!n->cbs.presence_accepting || n->cbs.presence_accepting(n->cbs.presence_userdata)) &&
        ev && ev->kind == MD_PRIVATE_PRESENCE_KIND && ev->content &&
        strnlen(ev->content, 4097) <= 4096 && tag && nostr_tag_size(tag) == 2 &&
        ev->pubkey && strlen(ev->pubkey) == 64 && ev->id && strlen(ev->id) == 64 &&
        ev->sig && strlen(ev->sig) == 128 && addressed_to(ev, n->pk_hex) && nostr_simple_pool_get_callback_live_since(n->presence_in ? n->presence_in : n->pool) > 0) {
        MdSignerCancel *cancel = n->cbs.presence_check_context ?
            n->cbs.presence_check_context(n->cbs.presence_userdata) : NULL;
        pthread_mutex_lock(&n->work_mu);
        if (!n->closing && n->presence_enabled &&
            (!n->cbs.presence_check_context || (cancel && !md_signer_cancelled(cancel)))) {
            char *json = nostr_event_serialize_compact(ev);
            if (json) {
                /* No authenticated sender or message type yet. Keep the
                 * freshest work, without adding signer backlog. */
                if (n->presence_count == PRESENCE_QUEUE_CAPACITY)
                    presence_discard_oldest(n);
                size_t slot = (n->presence_head + n->presence_count++) % PRESENCE_QUEUE_CAPACITY;
                n->presence_queue[slot].json = json;
                n->presence_queue[slot].cancel = cancel;
                cancel = NULL;
                pthread_cond_broadcast(&n->work_cv);
            }
        }
        pthread_mutex_unlock(&n->work_mu);
        md_signer_cancel_free(cancel);
    }
    nostr_event_free(ev);
}

static void presence_state(NostrPoolSubscription *sub, NostrRelay *relay, const char *state,
    const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub; (void)reason;
    MdNostr *n = data;
    uint64_t gen = info->frame.connection_generation;
    if (is_stopped(n) || gen != nostr_relay_get_connection_generation(relay)) return;
    bool eose = !strcmp(state, "EOSE");
    if (!eose && strcmp(state, "CLOSED")) return;
    bool changed = false;
    pthread_mutex_lock(&n->work_mu);
    for (size_t i = 0; i < n->presence_relay_count; ++i) if (n->presence_relays[i] == relay) {
        changed = n->presence_eose[i] != (eose ? gen : 0);
        n->presence_eose[i] = eose ? gen : 0;
        break;
    }
    pthread_mutex_unlock(&n->work_mu);
    if (changed && n->cbs.presence_boundary)
        n->cbs.presence_boundary(eose, n->cbs.presence_userdata);
}

static NostrPoolSubscription *presence_open(MdNostr *n) {
    const char *urls[MD_RELAY_TARGET_MAX];
    size_t count = n->presence_relay_count;
    for (size_t i = 0; i < count; ++i) urls[i] = nostr_relay_get_url_const(n->presence_relays[i]);
    NostrFilters *filters = nostr_filters_new();
    /* Host presence is live-only. Preserve the filter across recovery;
     * only the signed rumor's timestamp determines application freshness. */
    NostrFilter *f = nostr_filter_builder_build(nostr_filter_builder_tag(nostr_filter_builder_kinds(
        nostr_filter_builder_new(), MD_PRIVATE_PRESENCE_KIND, -1), "p", n->pk_hex));
    NostrPoolSubscription *sub = count && filters && f && nostr_filters_add(filters, f) ?
        nostr_simple_pool_subscription_open_full(n->presence_in ? n->presence_in : n->pool,
            urls, count, filters, false, n->cbs.presence_host_caps != NULL,
            presence_event, presence_state, n) : NULL;
    nostr_filter_free(f);
    nostr_filters_free(filters);
    return sub;
}

static bool presence_host_allowed(MdNostr *n, const char *peer, uint64_t epoch) {
    if (is_stopped(n)) return false;
    pthread_mutex_lock(&n->allowlist_mu);
    pthread_mutex_lock(&n->work_mu);
    bool enabled = n->presence_enabled && epoch == n->presence_epoch && !n->closing;
    pthread_mutex_unlock(&n->work_mu);
    bool allowed = enabled && n->acl_state == MD_NOSTR_ACL_LOADED &&
        (projected_grant(n, peer) & n->cbs.presence_host_caps(peer, n->cbs.presence_userdata));
    pthread_mutex_unlock(&n->allowlist_mu);
    return allowed;
}

static NostrEvent *presence_make_event(MdNostr *n, const char *peer, const MdPresenceMessage *message,
                                      const MdSignerCancel *cancel) {
    char *content = md_presence_encode(message);
    if (!content) return NULL;
    NostrEvent *rumor = nostr_nip17_create_rumor(n->pk_hex, peer, content, 0);
    free(content);
    char id[65];
    char *plain = NULL, *encrypted = NULL;
    NostrEvent *seal = NULL, *signed_seal = NULL, *result = NULL;
    int64_t timestamp;
    if (!rumor || nostr_event_compute_id(rumor, id) != NOSTR_EVENT_VALIDATION_OK ||
        !(rumor->id = strdup(id)) || !(plain = nostr_event_serialize_compact(rumor)) ||
        strlen(plain) > MD_PRESENCE_RUMOR_MAX || !md_presence_randomize_time(&timestamp) ||
        md_signer_nip44_encrypt_cancellable(n->signer, peer, plain, &encrypted, cancel) ||
        !(seal = nostr_event_new()) || is_stopped(n)) goto done;
    nostr_event_set_kind(seal, NOSTR_KIND_SEAL);
    nostr_event_set_content(seal, encrypted);
    nostr_event_set_pubkey(seal, n->pk_hex);
    nostr_event_set_created_at(seal, timestamp);
    signed_seal = sign_event_cancellable(n->signer, seal, cancel);
    if (signed_seal && !is_stopped(n)) result = md_presence_wrap(signed_seal, peer);
done:
    if (plain) { md_secure_zero(plain, strlen(plain)); free(plain); }
    free(encrypted);
    nostr_event_free(rumor);
    nostr_event_free(seal);
    nostr_event_free(signed_seal);
    return result;
}

static bool presence_egress(MdNostr *n) {
    if (n->presence_out) return true;
    NostrSimplePool *pool = nostr_simple_pool_new();
    if (!pool) return false;
    nostr_simple_pool_set_auto_unsub_on_eose(pool, false);
    for (size_t i = 0; i < n->presence_bootstrap.count; ++i)
        if (!md_relay_session_register(pool, &n->presence_bootstrap.target[i])) {
            nostr_simple_pool_free(pool);
            return false;
        }
    n->presence_out = pool;
    nostr_simple_pool_start(pool);
    return true;
}

typedef struct {
    MdNostr *n;
    const char *peer;
    bool (*current)(void *);
    bool (*wait_reply)(void *, uint64_t deadline);
    void *data;
    uint64_t epoch, deadline;
    GoContext *cancel;
    const MdSignerCancel *signer_cancel;
} PresenceSend;

static bool presence_can_send(PresenceSend *s) {
    return publish_ms_left(s->deadline) && !go_context_is_canceled(s->cancel) &&
        !md_signer_cancelled(s->signer_cancel) && !is_stopped(s->n) &&
        (s->current ? s->current(s->data) && md_nostr_presence_ready(s->n) :
                      presence_host_allowed(s->n, s->peer, s->epoch));
}

typedef struct {
    const char *urls[2 * MD_RELAY_TARGET_MAX]; /* borrowed until both plans are cleared */
    size_t count;
} PresenceTargets;

static bool presence_publish(PresenceSend *s, NostrEvent *wrap, const MdRelayPlan *route, PresenceTargets *attempted, size_t limit) {
    MdNostr *n = s->n;
    bool acknowledged = false;
    for (size_t i = 0; wrap && i < route->count && i < limit && presence_can_send(s); ++i) {
        const MdRelayTarget *target = &route->target[i];
        bool tried = false;
        for (size_t j = 0; j < attempted->count; ++j)
            if (!strcmp(target->url, attempted->urls[j])) tried = true;
        if (tried) continue;
        NostrRelay *relay = NULL;
        pthread_mutex_lock(&n->presence_out->pool_mutex);
        for (size_t j = 0; j < n->presence_out->relay_count; ++j)
            if (!strcmp(nostr_relay_get_url_const(n->presence_out->relays[j]), target->url)) {
                relay = n->presence_out->relays[j]; break;
            }
        pthread_mutex_unlock(&n->presence_out->pool_mutex);
        bool extra = !relay;
        if (extra) {
            relay = md_relay_target_new(target);
            if (relay && (!nostr_relay_connect_with_context(relay, s->cancel, NULL) ||
                !nostr_relay_wait_established_with_context(relay, 1000, s->cancel, NULL))) {
                nostr_relay_free(relay);
                relay = NULL;
            }
        }
        /* Last check before enqueue: visibility/generation on the client,
         * current ACL, local deny and switch on the host. No lock over I/O. */
        if (relay && !extra && !nostr_relay_is_connected(relay))
            (void)nostr_relay_wait_established_with_context(relay, 750, s->cancel, NULL);
        if (relay && presence_can_send(s)) {
            attempted->urls[attempted->count++] = target->url;
            uint64_t remaining = publish_ms_left(s->deadline);
            bool ok = remaining && nostr_relay_publish_and_wait_with_context(relay, wrap,
                remaining < 750 ? remaining : 750, s->cancel, NULL);
            acknowledged |= ok;
        }
        if (extra && relay) nostr_relay_free(relay);
    }
    return acknowledged;
}

static bool presence_send(PresenceSend *s, const MdPresenceMessage *message) {
    MdNostr *n = s->n;
    if (!presence_can_send(s) || !presence_egress(n)) return false;
    MdRelayPlan inbox = {0};
    /* Replies start with the configured compatibility path, then send the
     * same wrap ID to the client's inbox. A query prefers the host inbox. */
    if (!message->reply)
        lookup_inbox_plan(n, n->presence_out, s->peer, &n->presence_bootstrap, s->deadline, s->cancel, &inbox);
    NostrEvent *wrap = presence_can_send(s) ? presence_make_event(n, s->peer, message,
        s->signer_cancel ? s->signer_cancel : n->signer_cancel) : NULL;
    bool ack = false;
    PresenceTargets attempted = {0};
    if (wrap && message->reply) {
        MdRelayPlan first = n->presence_bootstrap; /* borrowed, not cleared */
        if (first.count > 1) first.count = 1;
        ack = presence_publish(s, wrap, &first, &attempted, 1);
        if (presence_can_send(s))
            lookup_inbox_plan(n, n->presence_out, s->peer, &n->presence_bootstrap, s->deadline, s->cancel, &inbox);
        ack |= presence_publish(s, wrap, &inbox, &attempted, MD_RELAY_TARGET_MAX);
        ack |= presence_publish(s, wrap, &n->presence_bootstrap, &attempted, MD_RELAY_TARGET_MAX);
    } else if (wrap) {
        /* A positive OK proves relay acceptance, not delivery to the host.
         * Reserve time for configured fallback and cancel it on the exact
         * reply, not on the relay's OK. Reuse the wrap and nonce. */
        uint64_t deadline = s->deadline;
        s->deadline = earlier_deadline(deadline, UINT64_C(2000000000));
        ack = presence_publish(s, wrap, &inbox, &attempted, MD_RELAY_TARGET_MAX);
        s->deadline = deadline;
        bool replied = ack && s->wait_reply(s->data, earlier_deadline(deadline, UINT64_C(1500000000)));
        if (!replied) ack |= presence_publish(s, wrap, &n->presence_bootstrap, &attempted, MD_RELAY_TARGET_MAX);
    }
    md_relay_plan_clear(&inbox);
    nostr_event_free(wrap);
    return ack;
}

bool md_nostr_presence_query(MdNostr *n, const char *peer, const char *nonce, GoContext *cancel,
    const MdSignerCancel *signer_cancel, bool (*current)(void *), bool (*wait_reply)(void *, uint64_t), void *data) {
    if (!n || !n->cbs.presence_reply || !cancel || !current || !wait_reply || !peer || strlen(peer) != 64 ||
        strspn(peer, "0123456789abcdef") != 64 || !nonce || strlen(nonce) != 32 ||
        (n->cbs.presence_check_context ? !signer_cancel : md_signer_get_type(n->signer) != MD_SIGNER_DIRECT_KEY) ||
        !operation_begin(n)) return false;
    MdPresenceMessage m = {0};
    memcpy(m.nonce, nonce, sizeof(m.nonce));
    PresenceSend s = {.n=n, .peer=peer, .current=current, .wait_reply=wait_reply, .data=data, .cancel=cancel,
        .signer_cancel=signer_cancel,
        .deadline=md_monotonic_ns() + MD_PRESENCE_QUERY_TTL * UINT64_C(1000000000)};
    bool ok = presence_send(&s, &m);
    operation_end(n);
    return ok;
}

static void presence_receive(MdNostr *n, const char *peer, const char *content, int64_t issued, uint64_t epoch) {
    MdPresenceMessage m;
    int64_t now = time(NULL);
    if (!md_presence_decode(content, issued, now, &m)) return;
    if (m.reply) {
        if (n->cbs.presence_reply)
            n->cbs.presence_reply(peer, m.nonce, issued, m.fips_node, n->cbs.presence_userdata);
        return;
    }
    if (!n->cbs.presence_host_caps || !presence_host_allowed(n, peer, epoch)) return;
    uint64_t mono = md_monotonic_ns();
    if (mono < n->presence_next) return;
    size_t slot = sizeof(n->presence_peers) / sizeof(n->presence_peers[0]);
    for (size_t i = 0; i < sizeof(n->presence_peers) / sizeof(n->presence_peers[0]); ++i) {
        if (n->presence_peers[i].until <= mono) slot = i;
        else if (!strcmp(n->presence_peers[i].peer, peer)) return;
    }
    if (slot == sizeof(n->presence_peers) / sizeof(n->presence_peers[0])) return;
    memcpy(n->presence_peers[slot].peer, peer, 65);
    n->presence_peers[slot].until = mono + UINT64_C(30000000000);
    m.reply = true;
    const char *node = n->cbs.presence_host_node ? n->cbs.presence_host_node(n->cbs.presence_userdata) : NULL;
    if (node && strlen(node) < sizeof(m.fips_node)) memcpy(m.fips_node, node, strlen(node) + 1);
    PresenceSend s = {.n=n, .peer=peer, .epoch=epoch, .cancel=n->publish_cancel.context,
        .deadline=mono + (issued + MD_PRESENCE_QUERY_TTL - now) * UINT64_C(1000000000)};
    if (!presence_send(&s, &m))
        MD_LOG_D("private presence reply not acknowledged");
    n->presence_next = md_monotonic_ns() + PRESENCE_PACE_NS;
}

static void presence_clear_queue(MdNostr *n) {
    while (n->presence_count) presence_discard_oldest(n);
}

static void *presence_worker(void *data) {
    MdNostr *n = data;
    pthread_mutex_lock(&n->work_mu);
    uint64_t next_unwrap = 0;
    while (!n->closing) {
        if (!n->presence_count) { pthread_cond_wait(&n->work_cv, &n->work_mu); continue; }
        uint64_t now = md_monotonic_ns();
        if (now < next_unwrap) {
            md_cond_timedwait_until(&n->work_cv, &n->work_mu, next_unwrap);
            continue;
        }
        /* At most eight unwrap attempts/s even when a fast signer drains
         * the bounded queue. Leave work queued until a slot opens. */
        next_unwrap = now + PRESENCE_PACE_NS;
        char *json = n->presence_queue[n->presence_head].json;
        MdSignerCancel *cancel = n->presence_queue[n->presence_head].cancel;
        n->presence_head = (n->presence_head + 1) % PRESENCE_QUEUE_CAPACITY;
        --n->presence_count;
        uint64_t epoch = n->presence_epoch;
        pthread_mutex_unlock(&n->work_mu);
        NostrEvent *ev = event_from_json(json);
        free(json);
        if (ev && (!n->cbs.presence_accepting || n->cbs.presence_accepting(n->cbs.presence_userdata)))
            unwrap_dm(n, ev, true, epoch, cancel ? cancel : n->signer_cancel);
        md_signer_cancel_free(cancel);
        nostr_event_free(ev);
        pthread_mutex_lock(&n->work_mu);
    }
    presence_clear_queue(n);
    pthread_mutex_unlock(&n->work_mu);
    return NULL;
}

static bool presence_start(MdNostr *n, const MdNostrConfig *cfg) {
    if (!n->cbs.presence_host_caps && !n->cbs.presence_reply) return true;
    for (int i = 0; i < cfg->relay_count; ++i)
        if (n->presence_bootstrap.count < MD_RELAY_TARGET_MAX)
            md_relay_plan_add(&n->presence_bootstrap, cfg->relay_urls[i], MD_RELAY_CONFIGURED);
    if (n->cbs.presence_reply) {
        /* Still owned by this bridge. The pin's recovery policy is per pool;
         * applying the wrap window to managed-document REQs would hide older
         * address-book winners on a reconnect or AUTH recovery. */
        n->presence_in = nostr_simple_pool_new();
        if (!n->presence_in || !nostr_simple_pool_set_recovery_window(n->presence_in, 2 * 86400 + 300))
            return false;
        nostr_simple_pool_set_auto_unsub_on_eose(n->presence_in, false);
    }
    for (size_t i = 0; i < n->relay_count && n->presence_relay_count < MD_RELAY_TARGET_MAX; ++i) {
        if (!n->presence_in) n->presence_relays[n->presence_relay_count++] = n->relays[i];
        else {
            bool configured = false;
            for (size_t j = 0; j < n->presence_bootstrap.count; ++j)
                if (!strcmp(n->presence_bootstrap.target[j].url, n->relay_urls[i])) configured = true;
            if (!(n->routes[i] & ROUTE_IN) && !configured) continue;
            MdRelayTarget target = {n->relay_urls[i], configured ? MD_RELAY_CONFIGURED : MD_RELAY_DM_LIST};
            NostrRelay *relay = md_relay_session_register(n->presence_in, &target);
            if (!relay) return false;
            n->presence_relays[n->presence_relay_count++] = relay;
            /* A background relay challenge is not a user-authorized check. */
            if (!n->cbs.presence_check_context && !register_auth(n, relay)) return false;
        }
    }
    n->presence_eose = calloc(n->presence_relay_count, sizeof(*n->presence_eose));
    if (!n->presence_eose || !n->presence_relay_count) return false;
    n->presence_epoch = 1;
    n->presence_revision = 1;
    n->presence_enabled = n->cbs.presence_reply || md_host_settings_private_presence(n->host_settings);
    if (pthread_create(&n->presence_thread, NULL, presence_worker, n)) return false;
    n->presence_started = true;
    if (n->cbs.presence_check_context) return true;
    if (n->presence_enabled) n->presence_sub = presence_open(n);
    if (n->presence_in) nostr_simple_pool_start(n->presence_in);
    return !n->presence_enabled || n->presence_sub != NULL;
}

void md_nostr_presence_reconnect_now(MdNostr *n) {
    if (!operation_begin(n)) return;
    /* Only explicit user actions call this. The SDK coalesces each relay's
     * wake and keeps AUTH and server CLOSED recovery on their own clocks. */
    for (size_t i = 0; i < n->presence_relay_count; ++i)
        nostr_relay_reconnect_now(n->presence_relays[i]);
    operation_end(n);
}

bool md_nostr_presence_listen(MdNostr *n) {
    if (!n || !n->cbs.presence_check_context || is_stopped(n)) return false;
    if (!n->presence_sub) {
        n->presence_sub = presence_open(n);
        if (!n->presence_sub) return false;
        nostr_simple_pool_start(n->presence_in);
    }
    return true;
}

bool md_nostr_presence_enabled(MdNostr *n, uint64_t *revision, bool *off_unsaved) {
    if (revision) *revision = 0;
    if (off_unsaved) *off_unsaved = false;
    if (!n || !n->cbs.presence_host_caps) return false;
    pthread_mutex_lock(&n->work_mu);
    bool enabled = n->presence_enabled && !n->closing;
    if (revision) *revision = n->presence_revision;
    if (off_unsaved) *off_unsaved = n->presence_off_unsaved;
    pthread_mutex_unlock(&n->work_mu);
    return enabled;
}

const char *md_nostr_presence_set(MdNostr *n, uint64_t revision, bool enabled) {
    if (!n || !n->cbs.presence_host_caps || !operation_begin(n)) return "unavailable";
    pthread_mutex_lock(&n->deny_write_mu);
    const char *error = NULL;
    if (is_stopped(n)) error = "unavailable";
    else if (revision != n->presence_revision) error = "conflict";
    else {
        if (!enabled) {
            pthread_mutex_lock(&n->work_mu);
            n->presence_enabled = false;
            ++n->presence_epoch;
            presence_clear_queue(n);
            pthread_mutex_unlock(&n->work_mu);
            nostr_pool_subscription_free(n->presence_sub);
            n->presence_sub = NULL;
        } else if (!n->presence_sub) {
            n->presence_sub = presence_open(n);
            if (!n->presence_sub) error = "unavailable";
        }
        if (!error && (!ensure_host_settings(n) || !md_host_settings_set_private_presence(n->host_settings, enabled))) {
            error = "settings_write_failed";
            if (enabled && !md_nostr_presence_enabled(n, NULL, NULL)) {
                nostr_pool_subscription_free(n->presence_sub);
                n->presence_sub = NULL;
            }
        }
        pthread_mutex_lock(&n->work_mu);
        if (!error) { n->presence_enabled = enabled; n->presence_off_unsaved = false; }
        else if (!enabled) n->presence_off_unsaved = true;
        ++n->presence_revision;
        pthread_mutex_unlock(&n->work_mu);
    }
    pthread_mutex_unlock(&n->deny_write_mu);
    operation_end(n);
    return error;
}

MdNostr *md_nostr_create(const MdNostrConfig *cfg, const MdNostrCallbacks *cbs) {
    if (!cfg || !cfg->relay_urls || cfg->relay_count <= 0)
        return NULL;

    /* Must have either signer or sk_hex */
    if (!cfg->signer && !cfg->sk_hex && !cfg->owner)
        return NULL;
    if (cfg->owner && (!md_account_binding_is_current(cfg->owner) ||
        (cfg->signer && cfg->signer != md_account_binding_signer(cfg->owner))))
        return NULL;

    MdNostr *n = calloc(1, sizeof(MdNostr));
    if (!n) return NULL;

    pthread_mutex_init(&n->allowlist_mu, NULL);
    pthread_mutex_init(&n->deny_write_mu, NULL);
    /* md-l4f4: monotonic, for md_nostr_wait_history's bounded wait; every
     * other wait on it is untimed. */
    md_cond_init_monotonic(&n->allowlist_cv);
    pthread_mutex_init(&n->work_mu, NULL);
    md_cond_init_monotonic(&n->work_cv);
    n->routed = cfg->bootstrap_plan && cfg->session_peer;
    if (n->routed) memcpy(n->route_peer, cfg->session_peer->pubkey, sizeof(n->route_peer));
    n->quality_preferences = cfg->quality_preferences;
    n->managed_documents = cfg->managed_documents;
    if (n->managed_documents && (!n->routed || !cfg->owner ||
        md_account_binding_role(cfg->owner) != MD_ACCOUNT_CLIENT || cfg->quality_preferences ||
        (cbs && cbs->on_dm))) { md_nostr_destroy(n); return NULL; }
    n->live_only_dms = cfg->live_only_dms;
    n->acl_history_timeout_ms = cfg->acl_history_timeout_ms;
    n->acl_open = cfg->allowlist_open;
    n->acl_state = cfg->allowlist_open ? MD_NOSTR_ACL_OPEN : MD_NOSTR_ACL_UNKNOWN;
    n->signer_cancel = md_signer_cancel_new();
    if (!n->signer_cancel) { md_nostr_destroy(n); return NULL; }
    n->publish_cancel = go_context_with_cancel(NULL);
    if (!n->publish_cancel.context) { md_nostr_destroy(n); return NULL; }

    /* Set up signer: use provided signer, or create direct-key from sk_hex */
    n->owner = md_account_binding_ref(cfg->owner);
    if (cfg->owner || cfg->signer) {
        n->signer = md_signer_ref(cfg->owner ? md_account_binding_signer(cfg->owner) : cfg->signer);
    } else {
        n->signer = md_signer_create_direct(cfg->sk_hex);
        if (!n->signer) {
            MD_LOG_E("failed to create signer from sk_hex");
            md_nostr_destroy(n);
            return NULL;
        }
    }

    /* Get pubkey from signer */
    char *pk = NULL;
    if (md_signer_get_pubkey(n->signer, &pk) != MD_SIGNER_OK || !pk) {
        MD_LOG_E("failed to get pubkey from signer");
        md_nostr_destroy(n);
        return NULL;
    }
    MD_PERF_MARK(signer_pubkey);
    n->pk_hex = pk;
    if (n->managed_documents && strcmp(pk, n->route_peer)) { md_nostr_destroy(n); return NULL; }

    /* Store callbacks */
    if (cbs)
        n->cbs = *cbs;

    if (owns_host(n) && n->cbs.on_acl_winner) {
        bool missing;
        n->host_settings = md_host_settings_open(n->owner, n->pk_hex, false, &missing);
        n->deny_unreadable = !missing && !md_host_settings_read_denies(n->host_settings, &n->local_denies);
        if (n->deny_unreadable) MD_LOG_W("host local deny record unavailable; remembered access disabled");
    }

    /* Create relay pool — persistent WebSocket connections */
    n->pool = nostr_simple_pool_new();
    if (!n->pool) {
        md_nostr_destroy(n);
        return NULL;
    }

    /* Reconnect catch-up must include NIP-59's randomized timestamp range,
     * not a cursor derived from untrusted received timestamps. */
    if (!n->managed_documents && !nostr_simple_pool_set_recovery_window(n->pool, 2 * 86400 + 300)) {
        MD_LOG_E("pool recovery-window configuration failed");
        md_nostr_destroy(n);
        return NULL;
    }

    nostr_simple_pool_set_auto_unsub_on_eose(n->pool, false);
    if (!n->routed)
        nostr_simple_pool_set_subscription_callback(n->pool, md_nostr_subscription_handler, n);

    /* Register event middleware for incoming event routing.
     * The _ex variant carries our MdNostr as user_data. */
    nostr_simple_pool_set_event_middleware_ex(n->pool,
                                              md_nostr_event_handler, n);

    /* Add all relay URLs — pool manages reconnection with backoff */
    if (n->routed) {
        if (!discover_routes(n, cfg->bootstrap_plan, cfg->session_peer)) {
            MD_LOG_E("no usable DM route");
            md_nostr_destroy(n);
            return NULL;
        }
    } else for (int i = 0; i < cfg->relay_count; i++) {
        MdRelayTarget target = {(char *)cfg->relay_urls[i], MD_RELAY_CONFIGURED};
        NostrRelay *relay = md_relay_session_register(n->pool, &target);
        if (relay) nostr_simple_pool_ensure_relay(n->pool, nostr_relay_get_url_const(relay));
    }

    /* Snapshot relay pointers and URLs from pool.
     * This is the ONLY place we access pool struct internals.
     * TODO: Replace with nostr_simple_pool_get_relays() when nostrc
     * provides an accessor API. */
    size_t relay_capacity = n->routed ? ROUTE_RELAY_LIMIT : (size_t)cfg->relay_count;
    n->relays = calloc(relay_capacity, sizeof(NostrRelay *));
    n->relay_urls = calloc(relay_capacity, sizeof(char *));
    if (n->relays && n->relay_urls) {
        pthread_mutex_lock(&n->pool->pool_mutex);
        for (size_t i = 0; i < relay_capacity && i < n->pool->relay_count; i++) {
            const char *url = nostr_relay_get_url_const(n->pool->relays[i]);
            char *url_copy = strdup(url ? url : "");
            if (!url_copy)
                continue;
            if (n->routed) n->routes[n->relay_count] = n->routes[i];
            n->relays[n->relay_count] = n->pool->relays[i];
            n->relay_urls[n->relay_count] = url_copy;
            n->relay_count++;
        }
        pthread_mutex_unlock(&n->pool->pool_mutex);

        n->relay_states = calloc(n->relay_count, sizeof(*n->relay_states));
        if (!n->relay_states) { md_nostr_destroy(n); return NULL; }
        /* Register per-relay callbacks.  Both have a user_data parameter
         * (unlike event_middleware), so we pass MdNostr directly. */
        /* All callback data exists before the first callback can run. */
        for (size_t i = 0; i < n->relay_count; i++) {
            n->relay_states[i].bridge = n;
            n->relay_states[i].index = i;
        }
        pthread_mutex_lock(&n->allowlist_mu);
        for (size_t i = 0; i < n->relay_count; i++) {
            nostr_relay_set_state_callback(n->relays[i], md_nostr_relay_state_handler,
                                          &n->relay_states[i]);
            NostrRelayConnectionState state = nostr_relay_get_connection_state(n->relays[i]);
            if (state == NOSTR_RELAY_STATE_CONNECTED) MD_PERF_MARK(relay_connect);
            n->relay_states[i].connection_state = state;
            n->relay_states[i].history_done = state == NOSTR_RELAY_STATE_DISCONNECTED ||
                                            state == NOSTR_RELAY_STATE_BACKOFF;
            nostr_relay_set_ok_callback(n->relays[i],
                                        md_nostr_ok_handler, &n->relay_states[i]);
            nostr_relay_set_auth_result_callback_full(n->relays[i],
                md_nostr_auth_result, &n->relay_states[i], NULL);
            n->relay_states[i].connection_generation =
                nostr_relay_get_connection_generation(n->relays[i]);
            nostr_relay_set_auth_callback(n->relays[i],
                                          md_nostr_auth_handler, &n->relay_states[i]);
        }
        update_acl_readiness(n);
        pthread_mutex_unlock(&n->allowlist_mu);
    }

    if (n->relay_count == 0) {
        /* A bridge with no usable relays cannot perform any operation */
        MD_LOG_E("no usable relays — bridge creation failed");
        md_nostr_destroy(n);
        return NULL;
    }

    if (n->cbs.on_dm) {
        if (pthread_create(&n->dm_thread, NULL, dm_worker, n) != 0) {
            md_nostr_destroy(n);
            return NULL;
        }
        n->dm_started = true;
    }

    for (size_t i = 0; !n->routed && i < n->relay_count; i++) {
        if (!register_auth(n, n->relays[i])) {
            md_nostr_destroy(n);
            return NULL;
        }
    }

    /* Start pool worker threads */
    nostr_simple_pool_start(n->pool);

    /* One subscription with the full merged filter set. nostrc frees the
     * pool's shared filter set on each subscribe call, while live
     * subscriptions borrow it — so a second independent subscribe would
     * leave the first subscription matching against freed memory. */
    if (md_nostr_subscribe(n) != 0) {
        if (n->routed) { md_nostr_destroy(n); return NULL; }
        pthread_mutex_lock(&n->allowlist_mu);
        n->acl_sub_failed = true; /* no REQ: no boundary will ever arrive */
        update_acl_readiness(n);
        pthread_mutex_unlock(&n->allowlist_mu);
    }

    if (!presence_start(n, cfg)) {
        md_nostr_destroy(n);
        return NULL;
    }

    /* Publish the revocation watch only after the immutable relay snapshot
     * and every AUTH registration exist. A role revoked during construction
     * calls back synchronously here and we unwind; stop can never race the
     * snapshot or be followed by installing another AUTH signer. */
    if (n->owner) {
        n->owner_watch = md_account_binding_watch(n->owner, owner_revoked, n);
        if (!n->owner_watch || is_stopped(n)) { md_nostr_destroy(n); return NULL; }
    }

    MD_LOG_I("bridge ready (signer=%s, pk=%.*s..., relays=%zu)", md_signer_type_name(md_signer_get_type(n->signer)), 8, n->pk_hex, n->relay_count);

    return n;
}

const char *md_nostr_get_npub(const MdNostr *n) {
    return n ? n->pk_hex : NULL;
}

MdSigner *md_nostr_get_signer(MdNostr *n) {
    return n ? n->signer : NULL;
}

void md_nostr_stop(MdNostr *n) {
    if (!n) return;
    pthread_mutex_lock(&n->work_mu);
    n->closing = true;
    md_signer_cancel(n->signer_cancel);
    if (n->client_sender) md_signer_cancel(n->client_sender->cancel);
    if (n->publish_cancel.context) n->publish_cancel.cancel(n->publish_cancel.context);
    pthread_cond_broadcast(&n->work_cv);
    while (n->publishes) {
        publish_reap_locked(n);
        if (n->publishes) pthread_cond_wait(&n->work_cv, &n->work_mu);
    }
    pthread_mutex_unlock(&n->work_mu);
    for (size_t i = 0; i < n->relay_count; i++)
        nostr_relay_set_auth_signer_full(n->relays[i], NOSTR_RELAY_AUTH_ON_CHALLENGE,
                                        0, NULL, NULL, NULL, NULL);
    if (n->presence_in) for (size_t i = 0; i < n->presence_relay_count; ++i)
        nostr_relay_set_auth_signer_full(n->presence_relays[i], NOSTR_RELAY_AUTH_ON_CHALLENGE,
                                        0, NULL, NULL, NULL, NULL);
    pthread_mutex_lock(&n->allowlist_mu);
    pthread_cond_broadcast(&n->allowlist_cv);
    pthread_mutex_unlock(&n->allowlist_mu);
}

void md_nostr_destroy(MdNostr *n) {
    if (!n) return;
    md_account_binding_unwatch(n->owner_watch);
    md_nostr_stop(n);

    /* Stop relay producers before draining consumers. Keep the pool,
     * allowlist and callbacks alive while accepted work still uses them. */
    if (n->viewer_discovery) {
        RelayDiscovery *d = n->viewer_discovery;
        for (size_t i = 0; i < d->count; ++i)
            nostr_relay_set_auth_signer_full(d->relays[i], NOSTR_RELAY_AUTH_ON_CHALLENGE,
                                            0, NULL, NULL, NULL, NULL);
        discovery_cleanup(d);
        free(d);
    }
    nostr_pool_subscription_free(n->presence_sub);
    nostr_pool_subscription_free(n->inbox_sub);
    nostr_pool_subscription_free(n->documents_sub);
    if (n->pool) nostr_simple_pool_stop(n->pool);
    if (n->presence_in) nostr_simple_pool_stop(n->presence_in);
    /* Routing can fail before the normal relay snapshot is allocated. */
    if (n->routed && n->pool) for (size_t i = 0; i < n->pool->relay_count; ++i)
        nostr_relay_set_auth_signer_full(n->pool->relays[i], NOSTR_RELAY_AUTH_ON_CHALLENGE,
                                        0, NULL, NULL, NULL, NULL);
    test_point(n, MD_NOSTR_TEST_DRAINING);

    if (n->presence_started) pthread_join(n->presence_thread, NULL);
    if (n->dm_started) pthread_join(n->dm_thread, NULL);
    pthread_mutex_lock(&n->work_mu);
    while (n->active_ops || n->auth_signers) pthread_cond_wait(&n->work_cv, &n->work_mu);
    pthread_mutex_unlock(&n->work_mu);
    if (n->pool) nostr_simple_pool_free(n->pool);
    if (n->presence_out) nostr_simple_pool_free(n->presence_out);
    if (n->presence_in) nostr_simple_pool_free(n->presence_in);
    md_relay_plan_clear(&n->presence_bootstrap);
    free(n->presence_eose);
    if (n->allowlist)
        nostr_nip51_list_free(n->allowlist);
    cJSON_Delete(n->acl_private_unknown);

    for (size_t i = 0; i < REPLY_CACHE_MAX; ++i) if (n->reply_cache[i]) {
        md_relay_plan_clear(&n->reply_cache[i]->plan);
        free(n->reply_cache[i]);
    }

    /* Free cached relay snapshot */
    if (n->relay_urls) {
        for (size_t i = 0; i < n->relay_count; i++)
            free(n->relay_urls[i]);
        free(n->relay_urls);
    }
    free(n->relays);
    free(n->relay_states);

    pthread_cond_destroy(&n->allowlist_cv);
    md_managed_store_close(n->host_settings);
    pthread_mutex_destroy(&n->deny_write_mu);
    pthread_mutex_destroy(&n->allowlist_mu);

    pthread_cond_destroy(&n->work_cv);
    pthread_mutex_destroy(&n->work_mu);
    md_signer_destroy(n->signer);
    md_account_binding_release(n->owner);
    md_signer_cancel_free(n->signer_cancel);
    go_context_unref(n->publish_cancel.context);

    free(n->quality_cipher);
    free(n->pk_hex);
    free(n);
}

void md_nostr_shutdown(void) {
    /* Run in the module that owns nostrc's statically linked runtime. */
    nostr_connection_shutdown();
}

/* ── Key utilities ────────────────────────────────────────── */

int md_nostr_generate_keypair(char **sk_hex_out, char **pk_hex_out) {
    if (!sk_hex_out || !pk_hex_out)
        return -1;

    char *sk = nostr_key_generate_private();
    if (!sk) return -1;

    char *pk = nostr_key_get_public(sk);
    if (!pk) {
        memset(sk, 0, strlen(sk));
        free(sk);
        return -1;
    }

    *sk_hex_out = sk;
    *pk_hex_out = pk;
    return 0;
}

char *md_nostr_get_pubkey(const char *sk_hex) {
    if (!sk_hex) return NULL;
    return nostr_key_get_public(sk_hex);
}

/* ── Internal: sign and serialize an event via signer ─────────
 *
 * Builds an unsigned event JSON, passes it to the signer for signing,
 * and returns a NostrEvent from the signed JSON.
 *
 * This is the universal signing path that works with all backends.
 * For remote signers (NIP-46/55L/5F), the JSON round-trips through
 * the signer protocol. For direct-key, it stays in-process.
 */
static NostrEvent *sign_event_via_signer(MdSigner *signer, NostrEvent *ev) {
    return sign_event_cancellable(signer, ev, NULL);
}

static NostrEvent *sign_event_cancellable(MdSigner *signer, NostrEvent *ev,
                                          const MdSignerCancel *cancel) {
    if (!signer || !ev) return NULL;

    /* Serialize unsigned event to JSON */
    char *unsigned_json = nostr_event_serialize(ev);
    if (!unsigned_json) return NULL;

    /* Sign through the signer abstraction */
    char *signed_json = NULL;
    int ret = md_signer_sign_event_cancellable(signer, unsigned_json, &signed_json, cancel);
    free(unsigned_json);

    if (ret != MD_SIGNER_OK || !signed_json)
        return NULL;

    /* Parse signed JSON back to NostrEvent */
    NostrEvent *signed_ev = event_from_json(signed_json);
    free(signed_json);

    return signed_ev;
}

/* ── Public host announcement (configured host bridge only) ─── */

bool md_nostr_announcement_enabled(MdNostr *n) {
    pthread_mutex_lock(&n->deny_write_mu);
    /* Hosts with an ACL projection already opened the store at startup.
     * A bridge without that projection can still read its prior opt-in, but
     * must not install a deny writer without first checking the deny record. */
    MdManagedStore *temporary = NULL;
    if (!n->host_settings && !n->cbs.on_acl_winner && n->owner && owns_host(n))
        temporary = md_host_settings_open(n->owner, n->pk_hex, false, NULL);
    bool enabled = md_host_settings_public_announcement(n->host_settings ? n->host_settings : temporary);
    md_managed_store_close(temporary);
    pthread_mutex_unlock(&n->deny_write_mu);
    return enabled;
}

bool md_nostr_set_announcement_enabled(MdNostr *n, bool enabled) {
    pthread_mutex_lock(&n->deny_write_mu);
    bool ok = ensure_host_settings(n) && md_host_settings_set_public_announcement(n->host_settings, enabled);
    pthread_mutex_unlock(&n->deny_write_mu);
    return ok;
}

CancelContextResult md_nostr_publish_context(MdNostr *n) {
    return go_context_with_cancel(n->publish_cancel.context);
}

void md_nostr_announcement_wake(MdNostr *n) {
    pthread_mutex_lock(&n->allowlist_mu);
    pthread_cond_broadcast(&n->allowlist_cv);
    pthread_mutex_unlock(&n->allowlist_mu);
}

static bool announcement_cancelled(void *context) { return go_context_is_canceled(context); }

static bool announcement_auth_ready(MdNostr *n, NostrRelay *relay, uint64_t generation,
    uint64_t deadline, GoContext *cancel, const uint64_t *after, uint64_t *observed) {
    bool ready = false;
    pthread_mutex_lock(&n->allowlist_mu);
    while (!is_stopped(n) && !go_context_is_canceled(cancel)) {
        NostrRelayAuthStatus auth;
        if (!nostr_relay_get_auth_status(relay, &auth) || auth.connection_generation != generation) break;
        if ((!after && auth.state == NOSTR_RELAY_AUTH_STATE_NONE) ||
            (auth.state == NOSTR_RELAY_AUTH_STATE_ACCEPTED && (!after || auth.auth_generation > *after))) {
            if (observed) *observed = auth.auth_generation;
            ready = true; break;
        }
        if (auth.state == NOSTR_RELAY_AUTH_STATE_REJECTED || auth.state == NOSTR_RELAY_AUTH_STATE_FAILED ||
            md_cond_timedwait_until(&n->allowlist_cv, &n->allowlist_mu, deadline)) break;
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    return ready;
}

static bool announcement_ready_locked(MdNostr *n) {
    for (size_t i = 0; i < n->relay_count; ++i)
        if (n->relay_states[i].history_ok &&
            n->relay_states[i].connection_generation == nostr_relay_get_connection_generation(n->relays[i]) &&
            nostr_relay_get_connection_state(n->relays[i]) == NOSTR_RELAY_STATE_CONNECTED) return true;
    return false;
}

bool md_nostr_publish_host_announcement(MdNostr *n, GoContext *cancel,
    const MdSignerCancel *signer_cancel, size_t *cursor) {
    if (!owns_host(n) || !n->owner || !n->live_only_dms || !cancel || !signer_cancel || !cursor ||
        go_context_is_canceled(cancel) || !operation_begin(n))
        return false;
    bool accepted = false;
    uint64_t deadline = md_monotonic_ns() + 15000000000ULL;
    /* EOSE/reconnect callbacks wake this initial wait. The timeout is a
     * failed publish opportunity, not evidence of live readiness. */
    pthread_mutex_lock(&n->allowlist_mu);
    while (!announcement_ready_locked(n) && !is_stopped(n) && !go_context_is_canceled(cancel))
        if (md_cond_timedwait_until(&n->allowlist_cv, &n->allowlist_mu, deadline)) break;
    bool ready = announcement_ready_locked(n);
    pthread_mutex_unlock(&n->allowlist_mu);
    NostrEvent *signed_ev = NULL;
    if (!ready) goto done;

    for (size_t visited = 0; visited < n->relay_count; ++visited) {
        if (is_stopped(n) || go_context_is_canceled(cancel) || !publish_ms_left(deadline)) break;
        /* Continue with the first unvisited relay next refresh if the
         * overall budget runs out on an earlier relay. */
        size_t i = *cursor;
        *cursor = (i + 1) % n->relay_count;
        NostrRelay *relay = n->relays[i];
        if (nostr_relay_get_connection_state(relay) != NOSTR_RELAY_STATE_CONNECTED) continue;
        uint64_t generation = nostr_relay_get_connection_generation(relay);
        MdRelayTarget target = {.url = n->relay_urls[i], .source = MD_RELAY_CONFIGURED};
        uint64_t auth_generation;
        if (!md_relay_advertises_expiration(&target, deadline, announcement_cancelled, cancel) ||
            !announcement_auth_ready(n, relay, generation, earlier_deadline(deadline, 3000000000ULL),
                cancel, NULL, &auth_generation) || go_context_is_canceled(cancel) || is_stopped(n)) continue;
        if (!signed_ev) {
            int64_t now = (int64_t)time(NULL);
            NostrEvent *ev = md_host_announcement_event(n->pk_hex, now);
            signed_ev = sign_event_cancellable(n->signer, ev, signer_cancel);
            nostr_event_free(ev);
            if (!md_host_announcement_valid(signed_ev, now) ||
                nostr_event_get_created_at(signed_ev) != now ||
                strcmp(nostr_event_get_pubkey(signed_ev), n->pk_hex)) break;
        }
        pthread_mutex_lock(&n->allowlist_mu);
        ready = announcement_ready_locked(n);
        pthread_mutex_unlock(&n->allowlist_mu);
        if (!ready || is_stopped(n) || go_context_is_canceled(cancel)) break;
        uint64_t relay_deadline = earlier_deadline(deadline, 5000000000ULL);
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            uint64_t ms = publish_ms_left(relay_deadline);
            if (!ms || go_context_is_canceled(cancel) ||
                nostr_relay_get_connection_generation(relay) != generation ||
                nostr_relay_get_connection_state(relay) != NOSTR_RELAY_STATE_CONNECTED) break;
            Error *error = NULL;
            bool ok = nostr_relay_publish_and_wait_with_context(relay, signed_ev, ms, cancel, &error);
            accepted |= ok;
            const char *message = error && error->message ? error->message : "no positive OK";
            /* The SDK renders a rejected EVENT as `relay rejected event <id>: <reason>`.
             * An AUTH ACK never counts as an EVENT ACK. Retry the same event
             * at most once, only after a new AUTH on this connection. */
            const char *reason = !strncmp(message, "relay rejected event ", 21) ? strstr(message, ": ") : NULL;
            bool auth_required = reason && !strncmp(reason + 2, "auth-required:", 14);
            if (!ok && !go_context_is_canceled(cancel))
                MD_LOG_W("public announcement not accepted on %s: %s", target.url, message);
            if (error) free_error(error);
            if (ok || attempt || !auth_required || !announcement_auth_ready(n, relay, generation,
                relay_deadline, cancel, &auth_generation, NULL)) break;
            pthread_mutex_lock(&n->allowlist_mu);
            ready = announcement_ready_locked(n);
            pthread_mutex_unlock(&n->allowlist_mu);
            if (!ready) break;
        }
    }
done:
    nostr_event_free(signed_ev);
    operation_end(n);
    return accepted;
}

/* ── Session signaling (NIP-17 gift-wrapped DMs) ────────────── */

int md_nostr_sign_event_json(MdSigner *signer, NostrEvent *ev,
                             char **out_json) {
    if (!signer || !ev || !out_json)
        return -1;

    NostrEvent *signed_ev = sign_event_via_signer(signer, ev);
    if (!signed_ev)
        return -1;

    *out_json = nostr_event_serialize(signed_ev);
    nostr_event_free(signed_ev);
    return *out_json ? 0 : -1;
}

/*
 * NIP-17 three-layer encryption:
 *   1. Rumor (kind:14) — unsigned message with session JSON
 *   2. Seal (kind:13) — NIP-44 encrypted rumor, signed by sender
 *   3. Gift-wrap (kind:1059) — NIP-44 encrypted seal, signed by ephemeral key
 *
 * The sender's key (via signer) is used for:
 *   - NIP-44 encrypt the rumor content into the seal
 *   - Sign the seal (kind:13)
 *
 * An ephemeral key (generated locally) is used for:
 *   - NIP-44 encrypt the seal into the gift-wrap
 *   - Sign the gift-wrap (kind:1059)
 */

static int md_nostr_send_dm(MdNostr *n, const char *recipient_pubkey_hex,
                            const char *content, uint64_t deadline, const char *request_id,
                            const MdSignerCancel *cancel) {
    if (!n || !n->signer || !recipient_pubkey_hex || !content ||
        (n->routed && strcmp(n->route_peer, recipient_pubkey_hex)))
        return -1;

    if (!cancel) cancel = n->signer_cancel;
    if (md_signer_cancelled(cancel) || (deadline && !publish_ms_left(deadline))) return -1;

    /* Step 1: Rumor (kind:14, unsigned, p-tagged) via nostrc's NIP-17
     * builder — the p tag is what our own #p subscription filter and
     * compliant relays match on. */
    NostrEvent *rumor = nostr_nip17_create_rumor(n->pk_hex,
                                                 recipient_pubkey_hex,
                                                 content, 0);
    if (!rumor) return -1;

    char rumor_id[65];
    if (nostr_event_compute_id(rumor, rumor_id) != NOSTR_EVENT_VALIDATION_OK) {
        nostr_event_free(rumor);
        return -1;
    }
    rumor->id = strdup(rumor_id);
    if (!rumor->id) { nostr_event_free(rumor); return -1; }
    char *rumor_json = nostr_event_serialize(rumor);
    nostr_event_free(rumor);
    if (!rumor_json) return -1;

    /* Step 2: NIP-44 encrypt rumor → seal content (via signer) */
    char *encrypted_rumor = NULL;
    int ret = md_signer_nip44_encrypt_cancellable(n->signer, recipient_pubkey_hex,
                                      rumor_json, &encrypted_rumor, cancel);
    free(rumor_json);
    if (ret != MD_SIGNER_OK || !encrypted_rumor)
        return MD_SESSION_REPLY_SIGNING;
    if (is_stopped(n) || md_signer_cancelled(cancel) || (deadline && !publish_ms_left(deadline))) {
        free(encrypted_rumor);
        return -1;
    }

    /* Step 3: Seal (kind:13) signed via the signer abstraction. This step
     * stays local: nostrc's create_seal needs the raw secret key, which
     * remote signers (NIP-46/55L/5F) do not expose. */
    NostrEvent *seal = nostr_event_new();
    if (!seal) { free(encrypted_rumor); return -1; }

    nostr_event_set_kind(seal, NOSTR_KIND_SEAL);
    nostr_event_set_content(seal, encrypted_rumor);
    nostr_event_set_pubkey(seal, n->pk_hex);
    nostr_event_set_created_at(seal, (int64_t)time(NULL));
    free(encrypted_rumor);

    NostrEvent *signed_seal = sign_event_cancellable(n->signer, seal, cancel);
    nostr_event_free(seal);
    if (!signed_seal) return MD_SESSION_REPLY_SIGNING;
    if (is_stopped(n)) { nostr_event_free(signed_seal); return -1; }

    /* Step 4: Gift-wrap (kind:1059) via nostrc — adds the recipient p tag
     * and a randomized timestamp per NIP-59, signed by an ephemeral key
     * it generates internally. */
    NostrEvent *gift_wrap = nostr_nip17_create_gift_wrap(signed_seal,
                                                         recipient_pubkey_hex);
    nostr_event_free(signed_seal);
    if (!gift_wrap) return -1;

    /* Sign once: the same wrap ID reaches compatibility and inbox routes. */
    if (md_perf_enabled && deadline && !request_id) {
        cJSON *reply = cJSON_Parse(content);
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(reply, "type");
        if (cJSON_IsString(type) && !strcmp(type->valuestring, "session_accept"))
            MD_PERF_MARK(accept_publish);
        cJSON_Delete(reply);
    }
    ret = md_signer_cancelled(cancel) ? -1 : publish_fanout(n, gift_wrap,
        deadline && !request_id ? recipient_pubkey_hex : NULL, deadline, request_id, cancel);
    nostr_event_free(gift_wrap);

    return ret < 0 ? MD_SESSION_REPLY_RELAY : 0;
}

static bool valid_request_id(const char *id) {
    return id && strlen(id) == MD_SESSION_REQUEST_ID_LEN &&
        strspn(id, "0123456789abcdef") == MD_SESSION_REQUEST_ID_LEN;
}

static void client_dm_free(ClientDmJob *job) {
    md_signer_cancel_free(job->cancel);
    free(job->json);
    free(job);
}

static void *client_dm_sender(void *data) {
    ClientDmJob *job = data;
    MdNostr *n = job->bridge;
    int rc = md_nostr_send_dm(n, job->host, job->json, job->deadline, job->id, job->cancel);
    pthread_mutex_lock(&n->work_mu);
    if (rc && job->id[0] && !n->closing && !md_signer_cancelled(job->cancel) &&
        n->cbs.on_client_request_result)
        n->cbs.on_client_request_result(job->id, false, n->cbs.dm_userdata);
    job->result = rc;
    job->done = true;
    n->client_sender = NULL;
    bool waiting = job->waiting;
    n->active_ops--;
    pthread_cond_broadcast(&n->work_cv);
    pthread_mutex_unlock(&n->work_mu);
    if (!waiting) client_dm_free(job);
    return NULL;
}

/* The bridge owns and drains the signer job, not the attempt. A signer RPC
 * already in progress may be non-interruptible. Its result cannot dispatch
 * after the attempt finishes, and only one signing job can be in flight. */
static ClientDmJob *start_client_dm_locked(MdNostr *n, const char *host, const char *json,
                                           const char *id, uint64_t deadline) {
    if (n->closing || n->client_sender || !publish_ms_left(deadline) ||
        (n->owner && (md_account_binding_role(n->owner) != MD_ACCOUNT_CLIENT ||
                      !md_account_binding_is_current(n->owner)))) return NULL;
    ClientDmJob *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    job->bridge = n;
    job->deadline = deadline;
    job->waiting = !*id; /* best-effort cancel, not the request */
    snprintf(job->host, sizeof(job->host), "%s", host);
    strcpy(job->id, id);
    job->json = strdup(json);
    job->cancel = md_signer_cancel_new();
    pthread_t thread;
    if (!job->json || !job->cancel || pthread_create(&thread, NULL, client_dm_sender, job)) {
        client_dm_free(job);
        return NULL;
    }
    pthread_detach(thread);
    n->client_sender = job;
    n->active_ops++;
    return job;
}

int md_nostr_start_client_request(MdNostr *n, const char *host, const char *json,
    const char *request_id, uint64_t deadline) {
    if (!n || !host || strlen(host) >= 65 || !json || !valid_request_id(request_id)) return -1;
    pthread_mutex_lock(&n->work_mu);
    bool started = start_client_dm_locked(n, host, json, request_id, deadline) != NULL;
    pthread_mutex_unlock(&n->work_mu);
    return started ? 0 : -1;
}

bool md_nostr_finish_client_request(MdNostr *n, const char *request_id) {
    if (!n || !valid_request_id(request_id)) return false;
    pthread_mutex_lock(&n->work_mu);
    if (n->client_sender && !strcmp(n->client_sender->id, request_id))
        md_signer_cancel(n->client_sender->cancel);
    /* Same lock as dispatch: either it started, and needs an exact cancel
     * on failure, or no EVENT can start after this fence. */
    bool dispatched = !strcmp(n->client_dispatched, request_id);
    if (dispatched) n->client_dispatched[0] = '\0';
    pthread_mutex_unlock(&n->work_mu);
    return dispatched;
}

int md_nostr_send_client_cancel_until(MdNostr *n, const char *host, const char *request_id,
    uint64_t deadline) {
    if (!n || !host || strlen(host) >= 65 || !valid_request_id(request_id)) return -1;
    char json[MD_SESSION_REQUEST_ID_LEN + 64];
    snprintf(json, sizeof(json), "{\"type\":\"session_cancel\",\"v\":1,\"request_id\":\"%s\"}", request_id);
    pthread_mutex_lock(&n->work_mu);
    while (n->client_sender && !n->closing)
        if (md_cond_timedwait_until(&n->work_cv, &n->work_mu, deadline)) break;
    ClientDmJob *job = start_client_dm_locked(n, host, json, "", deadline);
    int rc = -1;
    if (job) {
        while (!job->done && !n->closing)
            if (md_cond_timedwait_until(&n->work_cv, &n->work_mu, deadline)) break;
        if (job->done) {
            rc = job->result;
            client_dm_free(job);
        } else {
            md_signer_cancel(job->cancel);
            job->waiting = false; /* worker now frees it */
        }
    }
    pthread_mutex_unlock(&n->work_mu);
    return rc;
}

int md_nostr_send_session_request(MdNostr *n, const char *host_pubkey_hex,
                                  const char *json_payload) {
    if (!n || (n->owner && md_account_binding_role(n->owner) != MD_ACCOUNT_CLIENT) ||
        !operation_begin(n)) return -1;
    int ret = md_nostr_send_dm(n, host_pubkey_hex, json_payload, 0, NULL, NULL);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

int md_nostr_send_session_cancel(MdNostr *n, const char *host_pubkey_hex, const char *request_id) {
    if (!valid_request_id(request_id)) return -1;
    char json[MD_SESSION_REQUEST_ID_LEN + 64];
    snprintf(json, sizeof(json), "{\"type\":\"session_cancel\",\"v\":1,\"request_id\":\"%s\"}", request_id);
    return md_nostr_send_session_request(n, host_pubkey_hex, json);
}

int md_nostr_send_session_accept(MdNostr *n, const char *client_pubkey_hex,
                                 const char *json_payload) {
    if (!owns_host(n) || !operation_begin(n)) return -1;
    int ret = md_nostr_send_dm(n, client_pubkey_hex, json_payload, 0, NULL, NULL);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

int md_nostr_send_session_reply(MdNostr *n, const char *peer, const char *json,
                                int64_t expires_at) {
    struct timespec wall;
    if (!owns_host(n) || !peer || strlen(peer) != 64 ||
        strspn(peer, "0123456789abcdef") != 64 || timespec_get(&wall, TIME_UTC) != TIME_UTC ||
        expires_at - wall.tv_sec > MD_SESSION_STARTUP_MAX_S + MD_SESSION_CLOCK_SKEW_S)
        return MD_SESSION_REPLY_UNAVAILABLE;
    if (expires_at <= wall.tv_sec) return MD_SESSION_REPLY_EXPIRED;
    if (!operation_begin(n)) return MD_SESSION_REPLY_UNAVAILABLE;
    uint64_t remaining = (uint64_t)(expires_at - wall.tv_sec) * 1000000000ULL - wall.tv_nsec;
    if (remaining > 30000000000ULL) remaining = 30000000000ULL;
    int ret = md_nostr_send_dm(n, peer, json, md_monotonic_ns() + remaining, NULL, NULL);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

/* ── Access control (NIP-51 allowlists) ─────────────────────── */

/* Exact canonical spellings make unknown/duplicate/out-of-order tokens fail
 * closed; the wire version is deliberately outside the CLI vocabulary. */
static const char *const cap_names[] = {
    "none",
    "video",
    "agent",
    "video,agent",
    "input",
    "video,input",
    "agent,input",
    "video,agent,input",
    "monitor",
    "video,monitor",
    "agent,monitor",
    "video,agent,monitor",
    "input,monitor",
    "video,input,monitor",
    "agent,input,monitor",
    "video,agent,input,monitor",
    "clipboard",
    "video,clipboard",
    "agent,clipboard",
    "video,agent,clipboard",
    "input,clipboard",
    "video,input,clipboard",
    "agent,input,clipboard",
    "video,agent,input,clipboard",
    "monitor,clipboard",
    "video,monitor,clipboard",
    "agent,monitor,clipboard",
    "video,agent,monitor,clipboard",
    "input,monitor,clipboard",
    "video,input,monitor,clipboard",
    "agent,input,monitor,clipboard",
    "video,agent,input,monitor,clipboard"
};

int md_nostr_parse_caps(const char *text, uint32_t *out) {
    if (!out) return -1;
    *out = 0;
    if (text) for (uint32_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
        if (!strcmp(text, cap_names[i])) { *out = i; return 0; }
    }
    return -1;
}

/* Caller holds allowlist_mu. Membership and scope are read atomically from
 * the same winning event. Never infer policy from a p tag's extra field. */
static uint32_t entry_grant_checked(const NostrList *list, const char *pk, bool *valid) {
    *valid = false;
    if (!pk || strlen(pk) != 64 || strspn(pk, "0123456789abcdef") != 64) return 0;
    unsigned members = 0, grants = 0;
    uint32_t caps = 0;
    if (list && pk) for (size_t i = 0; i < list->count; i++) {
        NostrListEntry *e = list->entries[i];
        if (!e || !e->tag_name || !e->value || strcmp(e->value, pk)) continue;
        if (!strcmp(e->tag_name, "p")) members++;
        if (!strcmp(e->tag_name, "metadesk-caps")) {
            grants++;
            if (!e->extra || strncmp(e->extra, "v1:", 3) ||
                md_nostr_parse_caps(e->extra + 3, &caps)) return 0;
        }
    }
    *valid = members == 1 && grants == 1;
    return *valid ? caps : 0;
}

static uint32_t entry_grant(const NostrList *list, const char *pk) {
    bool valid;
    return entry_grant_checked(list, pk, &valid);
}

static bool feature_scope_parse(const char *wire, uint32_t *features) {
    char text[FEATURE_WIRE_MAX];
    if (!wire || strncmp(wire, "v1:", 3) || strlen(wire) >= sizeof(text)) return false;
    strcpy(text, wire + 3);
    const char *names[MD_FEATURE_COUNT];
    size_t count = 0;
    for (char *token = text; token;) {
        if (count == MD_FEATURE_COUNT) return false;
        char *comma = strchr(token, ',');
        if (comma) *comma = '\0';
        names[count++] = token;
        token = comma ? comma + 1 : NULL;
    }
    return md_features_from_strings(names, count, features) == 0;
}

static bool feature_scope_format(uint32_t features, char wire[FEATURE_WIRE_MAX]) {
    const char *names[MD_FEATURE_COUNT];
    int count = md_features_to_strings(features, names, MD_FEATURE_COUNT);
    if (count <= 0) return false;
    memcpy(wire, "v1:", 4);
    size_t used = 3;
    for (int i = 0; i < count; ++i) {
        int len = snprintf(wire + used, FEATURE_WIRE_MAX - used, "%s%s", i ? "," : "", names[i]);
        if (len < 0 || (size_t)len >= FEATURE_WIRE_MAX - used) return false;
        used += (size_t)len;
    }
    return true;
}

/* Old allowlist readers ignore this separate tag and continue checking
 * membership and the arity-3 base scope exactly as before. */
static uint32_t entry_features(const NostrList *list, const char *pk, bool *present, bool *known) {
    *present = false;
    *known = true;
    uint32_t features = 0;
    if (!list) return 0;
    unsigned members = 0;
    for (size_t i = 0; i < list->count; ++i) {
        NostrListEntry *e = list->entries[i];
        if (!e || !e->tag_name || !e->value || strcmp(e->value, pk)) continue;
        if (!strcmp(e->tag_name, "p")) ++members;
        if (strcmp(e->tag_name, FEATURE_TAG)) continue;
        if (*present || !feature_scope_parse(e->extra, &features)) {
            *present = true; *known = false; return 0;
        }
        *present = true;
    }
    /* Orphaned records confer no rights; a known-vocabulary editor may
     * explicitly remove or replace one without inheriting its old mask. */
    if (!members) return 0;
    if (*present && members != 1) { *known = false; return 0; }
    return features;
}

static uint32_t projected_features(const void *policy, const char *peer) {
    const MdNostr *n = policy;
    if (locally_denied(n, peer) || n->acl_decode_failed || n->acl_review_required) return 0;
    bool valid, present, known;
    entry_grant_checked(n->allowlist, peer, &valid);
    return valid ? entry_features(n->allowlist, peer, &present, &known) : 0;
}

static bool feature_editable(const NostrList *list, const char *pk, bool vocabulary) {
    bool present, known;
    entry_features(list, pk, &present, &known);
    return !present || (known && vocabulary);
}

bool md_nostr_allowlist_feature_editable(MdNostr *n, const char *pk, bool vocabulary) {
    if (!pk || !owns_host(n) || !operation_begin(n)) return false;
    pthread_mutex_lock(&n->allowlist_mu);
    bool ok = n->acl_state == MD_NOSTR_ACL_LOADED && feature_editable(n->allowlist, pk, vocabulary);
    pthread_mutex_unlock(&n->allowlist_mu);
    operation_end(n);
    return ok;
}

uint32_t md_nostr_granted_capabilities_known(MdNostr *n, const char *pk,
                                            uint32_t requested, bool *known) {
    bool settled = true;
    uint32_t grant = 0;
    if (pk && strlen(pk) == 64 && strspn(pk, "0123456789abcdef") == 64 &&
        owns_host(n) && operation_begin(n)) {
        pthread_mutex_lock(&n->allowlist_mu);
        /* FAILED is definite (every relay refused): deny, not "unknown". */
        settled = n->acl_state != MD_NOSTR_ACL_UNKNOWN;
        if (n->acl_state == MD_NOSTR_ACL_OPEN && !locally_denied(n, pk))
            grant = MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT;
        else if (n->acl_state == MD_NOSTR_ACL_LOADED)
            grant = projected_grant(n, pk);
        pthread_mutex_unlock(&n->allowlist_mu);
        if (is_stopped(n)) { grant = 0; settled = true; }
        operation_end(n);
    }
    if (known) *known = settled;
    return requested & grant;
}

uint32_t md_nostr_granted_capabilities(MdNostr *n, const char *pk, uint32_t requested) {
    return md_nostr_granted_capabilities_known(n, pk, requested, NULL);
}


static bool is_allowed(MdNostr *n, const char *pubkey_hex) {
    if (!n || !pubkey_hex)
        return false;

    pthread_mutex_lock(&n->allowlist_mu);
    bool allowed = n->acl_state == MD_NOSTR_ACL_OPEN;
    if (n->acl_state == MD_NOSTR_ACL_LOADED && !n->acl_review_required &&
        !n->acl_decode_failed && n->allowlist) {
        for (size_t i = 0; i < n->allowlist->count; i++) {
            NostrListEntry *entry = n->allowlist->entries[i];
            if (entry && entry->tag_name && strcmp(entry->tag_name, "p") == 0
                && entry->value && strcmp(entry->value, pubkey_hex) == 0) {
                allowed = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    return allowed;
}

static bool has_allowlist(const MdNostr *n) {
    if (!n)
        return false;

    pthread_mutex_lock((pthread_mutex_t *)&n->allowlist_mu);
    bool has = n->acl_state == MD_NOSTR_ACL_LOADED;
    pthread_mutex_unlock((pthread_mutex_t *)&n->allowlist_mu);
    return has;
}

static int refresh_allowlist(MdNostr *n) {
    if (!n || !n->pool || !n->pk_hex) return -1;

    /* Already subscribed at create; do not replace borrowed pool filters.
     * EOSE/CLOSED callbacks, not a refresh call or timer, drive readiness. */
    return 0;
}

/* No signer calls under allowlist_mu: external signers may block. The edit
 * reservation serializes local edits; the version fence is checked before publish. */
static NostrEvent *build_allowlist_event(MdNostr *n, const NostrList *list,
                                        int64_t created, cJSON *items) {
    bool ok = items != NULL;
    if (list) for (size_t i = 0; ok && i < list->count; i++) {
        NostrListEntry *e = list->entries[i];
        if (!e || !e->tag_name || !e->value) continue;
        const char *fields[] = {e->tag_name, e->value, e->extra};
        cJSON *item = cJSON_CreateStringArray(fields, e->extra ? 3 : 2);
        if (!item || !cJSON_AddItemToArray(items, item)) {
            cJSON_Delete(item); ok = false;
        }
    }
    char *plain = ok ? cJSON_PrintUnformatted(items) : NULL;
    NostrEvent *ev = plain && strlen(plain) <= MD_ALLOWLIST_MAX_CONTENT ?
        md_private_document_build(n->signer, n->signer_cancel, n->pk_hex,
            NOSTR_KIND_CATEGORIZED_PEOPLE_LIST, "metadesk-allowlist", plain, created) : NULL;
    if (plain) { md_secure_zero(plain, strlen(plain)); free(plain); }
    cJSON_Delete(items);
    if (ev) {
        NostrTags *tags = nostr_event_get_tags(ev);
        size_t count = nostr_tags_size(tags);
        NostrTag *marker = nostr_tag_new(ACL_WRITER_TAG, ACL_WRITER_FEATURES, NULL);
        if (marker) nostr_tags_append(tags, marker);
        if (!marker || nostr_tags_size(tags) != count + 1) {
            nostr_tag_free(marker);
            nostr_event_free(ev);
            return NULL;
        }
    }
    return ev;
}

static int allowlist_edit(MdNostr *n, const char *pk, const char *caps, bool add,
                           uint32_t features, bool vocabulary, const MdAllowlistEntry *confirmed, size_t count, bool migrate, const uint64_t *expected,
                           MdNostrAclVisit commit, void *data) {
    if (!n || !n->signer || (!migrate && (!pk || strlen(pk) != 64 ||
        strspn(pk, "0123456789abcdef") != 64))) return -1;

    uint32_t parsed = MD_CAP_VIDEO;
    if (add && caps && md_nostr_parse_caps(caps, &parsed)) return -1;
    char wire[64];
    snprintf(wire, sizeof(wire), "v1:%s", cap_names[parsed]);
    char feature_wire[FEATURE_WIRE_MAX];
    if (features && (!vocabulary || !feature_scope_format(features, feature_wire))) return -1;
    int ret = -1;
    NostrList *candidate = NULL;
    cJSON *private_items = NULL;
    NostrEvent *ev = NULL, *signed_ev = NULL;
    pthread_mutex_lock(&n->allowlist_mu);
    /* Existing callers may edit immediately after create. Wait for an actual
     * history/failure boundary, never build from a partially received list.
     * UNKNOWN with no relay pending (all down/awaiting AUTH) fails at once. */
    int wait = wait_acl_history_locked(n);
    if (wait) {
        pthread_mutex_unlock(&n->allowlist_mu);
        return wait;
    }
    if (expected && *expected != n->acl_version) {
        pthread_mutex_unlock(&n->allowlist_mu); return -2;
    }
    if (is_stopped(n) || n->acl_state != MD_NOSTR_ACL_LOADED || n->acl_editing ||
        n->acl_unconfirmed_count == MD_ACL_UNCONFIRMED_MAX || n->acl_decode_failed ||
        (!migrate && n->acl_review_required)) {
        pthread_mutex_unlock(&n->allowlist_mu);
        return -1;
    }
    if (!migrate && !feature_editable(n->allowlist, pk, vocabulary)) {
        pthread_mutex_unlock(&n->allowlist_mu);
        return -3;
    }
    /* Migration confirms the complete membership, not a partial union. Duplicate
     * source records normalize only through this explicit per-principal review. */
    if (migrate) {
        bool valid = count == 0 || confirmed;
        for (size_t i = 0; valid && i < count; i++) {
            const char *key = confirmed[i].pubkey_hex;
            uint32_t mask;
            valid = strlen(key) == 64 && strspn(key, "0123456789abcdef") == 64 &&
                !md_nostr_parse_caps(confirmed[i].caps, &mask);
            for (size_t j = 0; j < i; j++)
                if (!strcmp(key, confirmed[j].pubkey_hex)) valid = false;
            bool found = false;
            if (n->allowlist) for (size_t j = 0; j < n->allowlist->count; j++) {
                NostrListEntry *e = n->allowlist->entries[j];
                if (e && e->tag_name && e->value && !strcmp(e->tag_name, "p") &&
                    !strcmp(e->value, key)) found = true;
            }
            if (!found) valid = false;
        }
        if (n->allowlist) for (size_t i = 0; valid && i < n->allowlist->count; i++) {
            NostrListEntry *e = n->allowlist->entries[i];
            if (!e || !e->tag_name || !e->value || strcmp(e->tag_name, "p")) continue;
            if (!feature_editable(n->allowlist, e->value, false)) { valid = false; break; }
            bool found = false;
            for (size_t j = 0; j < count; j++)
                if (!strcmp(e->value, confirmed[j].pubkey_hex)) found = true;
            if (!found) valid = false;
        }
        if (!valid) { pthread_mutex_unlock(&n->allowlist_mu); return -1; }
    }
    unsigned members = 0, scopes = 0;
    bool present = false, known = true;
    uint32_t old_features = migrate ? 0 : entry_features(n->allowlist, pk, &present, &known);
    bool same = false;
    if (!migrate && n->allowlist) for (size_t i = 0; i < n->allowlist->count; i++) {
        NostrListEntry *e = n->allowlist->entries[i];
        if (!e || !e->tag_name || !e->value || strcmp(e->value, pk)) continue;
        if (!strcmp(e->tag_name, "p")) members++;
        if (!strcmp(e->tag_name, "metadesk-caps")) {
            scopes++;
            same = e->extra && !strcmp(e->extra, wire);
        }
    }
    if (!migrate && ((!add && !members && !scopes && !present) || (add && members &&
        (!caps || (members == 1 && scopes == 1 && same && old_features == features))))) {
        /* No EVENT is needed, but a Remember claim still completes against
         * this exact already-winning policy. */
        if (commit) {
            MdNostrAclView view = acl_view(n);
            commit(&view, data);
        }
        pthread_mutex_unlock(&n->allowlist_mu);
        return 0;
    }
    candidate = nostr_nip51_list_new();
    bool built = candidate != NULL;
    if (built) {
        nostr_nip51_list_set_identifier(candidate, "metadesk-allowlist");
        built = candidate->identifier != NULL;
    }
    if (built && !migrate && n->allowlist) for (size_t i = 0; i < n->allowlist->count; i++) {
        NostrListEntry *e = n->allowlist->entries[i];
        if (!e || !e->tag_name || !e->value) continue;
        if ((!strcmp(e->tag_name, "p") || !strcmp(e->tag_name, "metadesk-caps") ||
             !strcmp(e->tag_name, FEATURE_TAG)) && !strcmp(e->value, pk)) continue;
        if (!list_append_copy(candidate, e->tag_name, e->value, e->extra)) {
            built = false; break;
        }
    }
    /* Migration refuses members with feature records above. Preserve any
     * orphaned records without adding membership or discarding their locks. */
    if (built && migrate && n->allowlist) for (size_t i = 0; i < n->allowlist->count; ++i) {
        NostrListEntry *e = n->allowlist->entries[i];
        if (e && e->tag_name && e->value && !strcmp(e->tag_name, FEATURE_TAG) &&
            !list_append_copy(candidate, e->tag_name, e->value, e->extra)) {
            built = false; break;
        }
    }
    if (migrate) for (size_t i = 0; built && i < count; i++) {
        snprintf(wire, sizeof(wire), "v1:%s", confirmed[i].caps);
        built = list_append_copy(candidate, "p", confirmed[i].pubkey_hex, NULL) &&
                list_append_copy(candidate, "metadesk-caps", confirmed[i].pubkey_hex, wire);
    }
    if (built && !migrate && add) built = list_append_copy(candidate, "p", pk, NULL) &&
                             list_append_copy(candidate, "metadesk-caps", pk, wire) &&
                             (!features || list_append_copy(candidate, FEATURE_TAG, pk, feature_wire));
    uint64_t version = n->acl_version;
    int64_t created = (int64_t)time(NULL);
    /* Successive local edits within a second must actually replace the base,
     * independent of the random lexical order of their signed ids. */
    if (n->acl_id[0] && created <= n->acl_created_at) {
        if (n->acl_created_at == INT64_MAX) built = false;
        else created = n->acl_created_at + 1;
    }
    if (created > (int64_t)time(NULL) + 300) built = false;
    if (built) {
        private_items = n->acl_private_unknown ? cJSON_Duplicate(n->acl_private_unknown, true) : cJSON_CreateArray();
        built = private_items != NULL;
    }
    if (built) n->acl_editing = true;
    pthread_mutex_unlock(&n->allowlist_mu);
    if (built)
        ev = build_allowlist_event(n, candidate, created, cJSON_Duplicate(private_items, true));
    if (!ev) {
        cJSON_Delete(private_items);
        nostr_nip51_list_free(candidate);
        if (built) {
            pthread_mutex_lock(&n->allowlist_mu);
            n->acl_editing = false;
            pthread_mutex_unlock(&n->allowlist_mu);
        }
        return -1;
    }

    signed_ev = sign_event_cancellable(n->signer, ev, n->signer_cancel);
    nostr_event_free(ev);
    char id[65];
    if (signed_ev && nostr_event_compute_id(signed_ev, id) == NOSTR_EVENT_VALIDATION_OK) {
        pthread_mutex_lock(&n->allowlist_mu);
        bool current = version == n->acl_version && n->acl_state == MD_NOSTR_ACL_LOADED && !is_stopped(n);
        size_t slot = n->acl_unconfirmed_count;
        if (current) {
            memcpy(n->acl_unconfirmed[slot], id, 65);
            n->acl_unconfirmed_count++;
        }
        pthread_mutex_unlock(&n->allowlist_mu);
        if (current) {
            test_point(n, MD_NOSTR_TEST_ALLOWLIST_SIGNED);
            ret = publish_all(n, signed_ev);
            pthread_mutex_lock(&n->allowlist_mu);
            if (ret == 0) {
                /* A positive OK releases the reflection quarantine. After
                 * publish an intervening EVENT cannot undo the write; use the
                 * same replaceable ordering as incoming events. */
                n->acl_unconfirmed_count--;
                created = nostr_event_get_created_at(signed_ev);
                if (is_stopped(n)) ret = -1;
                else if (acl_newer(n, created, id)) {
                    acl_apply(n, candidate, private_items, false, false, created, id, commit, data);
                    candidate = NULL; private_items = NULL;
                } else ret = expected ? -2 : -1;
            }
            pthread_mutex_unlock(&n->allowlist_mu);
        }
    }
    nostr_event_free(signed_ev);
    cJSON_Delete(private_items);
    nostr_nip51_list_free(candidate);
    pthread_mutex_lock(&n->allowlist_mu);
    n->acl_editing = false;
    pthread_mutex_unlock(&n->allowlist_mu);
    if (ret == 0) flush_local_denies(n, NULL);
    return ret;
}

static int allowlist_remove(MdNostr *n, const char *pk) {
    return allowlist_edit(n, pk, NULL, false, 0, false, NULL, 0, false, NULL, NULL, NULL);
}

static int allowlist_count(const MdNostr *n) {
    if (!n) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&n->allowlist_mu);
    int count = 0;
    if (n->allowlist) for (size_t i = 0; i < n->allowlist->count; i++) {
        NostrListEntry *e = n->allowlist->entries[i];
        if (e && e->tag_name && !strcmp(e->tag_name, "p")) count++;
    }
    pthread_mutex_unlock((pthread_mutex_t *)&n->allowlist_mu);
    return count;
}

static int allowlist_get_entry(const MdNostr *n, int index,
                                 MdAllowlistEntry *out) {
    if (!n || !out || index < 0)
        return -1;

    pthread_mutex_lock((pthread_mutex_t *)&n->allowlist_mu);
    int ret = -1;
    if (n->allowlist) for (size_t i = 0; i < n->allowlist->count; i++) {
        NostrListEntry *entry = n->allowlist->entries[i];
        if (!entry || !entry->tag_name || strcmp(entry->tag_name, "p")) continue;
        if (index-- == 0) {
            /* Copy into caller storage — interior pointers into the list
             * would dangle as soon as a refresh replaces it. */
            snprintf(out->pubkey_hex, sizeof(out->pubkey_hex), "%s",
                     entry->value ? entry->value : "");
            snprintf(out->caps, sizeof(out->caps), "%s",
                     cap_names[n->acl_review_required ? 0 : entry_grant(n->allowlist, entry->value)]);
            bool present, known;
            out->features = entry_features(n->allowlist, entry->value, &present, &known);
            out->feature_locked = !known;
            out->review_required = n->acl_review_required;
            ret = 0;
            break;
        }
    }
    pthread_mutex_unlock((pthread_mutex_t *)&n->allowlist_mu);
    return ret;
}

int md_nostr_allowlist_migrate(MdNostr *n, const MdAllowlistEntry *confirmed, size_t count) {
    if (!owns_host(n) || !operation_begin(n)) return -1;
    int ret = allowlist_edit(n, NULL, NULL, false, 0, false, confirmed, count, true, NULL, NULL, NULL);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

int md_nostr_allowlist_snapshot_version(MdNostr *n, MdAllowlistEntry **entries, size_t *count, uint64_t *version) {
    if (!entries || !count) return -1;
    *entries = NULL;
    *count = 0;
    if (!owns_host(n) || !operation_begin(n)) return -1;
    MdAllowlistEntry *copy = NULL;
    size_t used = 0;
    pthread_mutex_lock(&n->allowlist_mu);
    int wait = wait_acl_history_locked(n);
    int ret = wait ? wait : -1;
    if (!wait && n->acl_state == MD_NOSTR_ACL_LOADED && !n->acl_decode_failed && !is_stopped(n)) {
        size_t capacity = n->allowlist ? n->allowlist->count : 0;
        copy = capacity ? calloc(capacity, sizeof(*copy)) : NULL;
        if (!capacity || copy) {
            for (size_t i = 0; i < capacity; ++i) {
                NostrListEntry *e = n->allowlist->entries[i];
                if (!e || !e->tag_name || strcmp(e->tag_name, "p") || !e->value) continue;
                snprintf(copy[used].pubkey_hex, sizeof(copy[used].pubkey_hex), "%s", e->value);
                snprintf(copy[used].caps, sizeof(copy[used].caps), "%s",
                         cap_names[n->acl_review_required ? 0 : entry_grant(n->allowlist, e->value)]);
                bool present, known;
                copy[used].features = entry_features(n->allowlist, e->value, &present, &known);
                copy[used].feature_locked = !known;
                copy[used].review_required = n->acl_review_required;
                ++used;
            }
            if (version) *version = n->acl_version;
            ret = 0;
        }
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    if (ret) free(copy);
    else { *entries = copy; *count = used; }
    return ret;
}

int md_nostr_allowlist_snapshot(MdNostr *n, MdAllowlistEntry **entries, size_t *count) {
    return md_nostr_allowlist_snapshot_version(n, entries, count, NULL);
}
int md_nostr_allowlist_edit_version(MdNostr *n, const char *pk, const char *caps, uint64_t version) {
    return md_nostr_allowlist_set_features(n, pk, caps, 0, false, version);
}
int md_nostr_allowlist_set_features(MdNostr *n, const char *pk, const char *caps,
    uint32_t features, bool vocabulary, uint64_t version) {
    if (!owns_host(n) || !operation_begin(n)) return -1;
    int ret = allowlist_edit(n, pk, caps, caps != NULL, features, vocabulary, NULL, 0, false, &version, NULL, NULL);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

int md_nostr_allowlist_wait_projection(MdNostr *n, MdNostrAclState *state,
                                       uint64_t *version, uint64_t *local_version) {
    if (!state || !version || !owns_host(n) || !operation_begin(n)) return -1;
    pthread_mutex_lock(&n->allowlist_mu);
    while (n->acl_state == *state && n->acl_version == *version &&
           (!local_version || n->acl_local_version == *local_version) && !is_stopped(n))
        pthread_cond_wait(&n->allowlist_cv, &n->allowlist_mu);
    *state = n->acl_state;
    *version = n->acl_version;
    if (local_version) *local_version = n->acl_local_version;
    pthread_mutex_unlock(&n->allowlist_mu);
    int ret = is_stopped(n) ? -1 : 0;
    operation_end(n);
    return ret;
}

int md_nostr_allowlist_wait_change(MdNostr *n, MdNostrAclState *state,
                                   uint64_t *version) {
    return md_nostr_allowlist_wait_projection(n, state, version, NULL);
}

size_t md_nostr_allowlist_refusals(MdNostr *n, char *buf, size_t len) {
    if (buf && len) buf[0] = '\0';
    if (!owns_host(n) || !operation_begin(n)) return 0;
    size_t count = 0, used = 0;
    pthread_mutex_lock(&n->allowlist_mu);
    for (size_t i = 0; i < n->relay_count; i++) {
        MdRelayState *rs = &n->relay_states[i];
        if (!relay_refused_locked(n, rs)) continue;
        if (buf && used < len) {
            int w = snprintf(buf + used, len - used, "%s%s: %s", count ? "; " : "",
                             n->relay_urls[i], rs->closed_reason);
            if (w > 0) used += (size_t)w;
        }
        count++;
    }
    pthread_mutex_unlock(&n->allowlist_mu);
    operation_end(n);
    return count;
}

MdNostrAclState md_nostr_allowlist_state(MdNostr *n) {
    if (!owns_host(n) || !operation_begin(n)) return MD_NOSTR_ACL_FAILED;
    pthread_mutex_lock(&n->allowlist_mu);
    MdNostrAclState state = n->acl_state;
    pthread_mutex_unlock(&n->allowlist_mu);
    if (is_stopped(n)) state = MD_NOSTR_ACL_FAILED;
    operation_end(n);
    return state;
}

bool md_nostr_is_allowed(MdNostr *n, const char *pk) {
    if (!owns_host(n) || !operation_begin(n)) return false;
    bool ret = is_allowed(n, pk);
    if (is_stopped(n)) ret = false;
    operation_end(n);
    return ret;
}
bool md_nostr_has_allowlist(const MdNostr *n) {
    if (!owns_host((MdNostr *)n) || !operation_begin((MdNostr *)n)) return false;
    bool ret = has_allowlist(n);
    if (is_stopped((MdNostr *)n)) ret = false;
    operation_end((MdNostr *)n);
    return ret;
}
int md_nostr_refresh_allowlist(MdNostr *n) {
    if (!owns_host(n) || !operation_begin(n)) return -1;
    int ret = refresh_allowlist(n);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}
int md_nostr_allowlist_count(const MdNostr *n) {
    if (!owns_host((MdNostr *)n) || !operation_begin((MdNostr *)n)) return 0;
    int ret = allowlist_count(n);
    if (is_stopped((MdNostr *)n)) ret = 0;
    operation_end((MdNostr *)n);
    return ret;
}
int md_nostr_allowlist_get_entry(const MdNostr *n, int index, MdAllowlistEntry *out) {
    if (!owns_host((MdNostr *)n) || !operation_begin((MdNostr *)n)) return -1;
    int ret = allowlist_get_entry(n, index, out);
    if (is_stopped((MdNostr *)n)) {
        if (out) memset(out, 0, sizeof(*out));
        ret = -1;
    }
    operation_end((MdNostr *)n);
    return ret;
}

int md_nostr_publish_signed_json(MdNostr *n, const char *json) {
    if (!operation_begin(n)) return -1;
    int ret = publish_signed_json(n, json);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

/* ── Generic event publishing ────────────────────────────────── */

int md_nostr_allowlist_add_committed(MdNostr *n, const char *pk, const char *caps,
                                     MdNostrAclVisit commit, void *data) {
    return md_nostr_allowlist_remember_features(n, pk, caps, 0, false, commit, data);
}
int md_nostr_allowlist_remember_features(MdNostr *n, const char *pk, const char *caps,
    uint32_t features, bool vocabulary, MdNostrAclVisit commit, void *data) {
    if (!owns_host(n) || !operation_begin(n)) return -1;
    int ret = allowlist_edit(n, pk, caps, true, features, vocabulary, NULL, 0, false, NULL, commit, data);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

int md_nostr_allowlist_add(MdNostr *n, const char *pk, const char *caps) {
    return md_nostr_allowlist_add_committed(n, pk, caps, NULL, NULL);
}

int md_nostr_allowlist_remove(MdNostr *n, const char *pk) {
    if (!owns_host(n) || !operation_begin(n)) return -1;
    int ret = allowlist_remove(n, pk);
    if (is_stopped(n)) ret = -1;
    operation_end(n);
    return ret;
}

static int publish_signed_json(MdNostr *n, const char *signed_event_json) {
    if (!n || !signed_event_json || n->relay_count == 0)
        return -1;

    /* Parse the JSON into a NostrEvent for publish_all */
    NostrEvent *ev = event_from_json(signed_event_json);
    if (!ev) {
        MD_LOG_I("publish_signed_json: failed to parse event");
        return -1;
    }

    if (n->owner) {
        const char *author = nostr_event_get_pubkey(ev);
        char canonical[65];
        if (!author || strcmp(author, n->pk_hex) ||
            nostr_event_validate(ev, canonical) != NOSTR_EVENT_VALIDATION_OK) {
            nostr_event_free(ev);
            return -1;
        }
    }
    int ret = publish_all(n, ev);
    nostr_event_free(ev);

    if (ret == 0) {
        MD_LOG_I("published signed event");
    }

    return ret;
}


static bool quality_host_key(const char *s) {
    return s && strlen(s)==64 && strspn(s,"0123456789abcdef")==64;
}
static cJSON *quality_document(MdNostr *n) {
    pthread_mutex_lock(&n->allowlist_mu);
    bool exists = n->quality_cipher != NULL;
    char *cipher = exists ? strdup(n->quality_cipher) : NULL;
    pthread_mutex_unlock(&n->allowlist_mu);
    if (!exists) {
        cJSON *doc = cJSON_CreateObject();
        if (doc && (!cJSON_AddNumberToObject(doc,"v",1) || !cJSON_AddObjectToObject(doc,"hosts"))) { cJSON_Delete(doc); doc=NULL; }
        return doc;
    }
    char *plain = NULL;
    int rc = cipher ? md_signer_nip44_decrypt_cancellable(n->signer,n->pk_hex,cipher,&plain,n->signer_cancel) : -1;
    free(cipher);
    cJSON *doc = !rc && plain && strlen(plain)<=32768 && allowlist_json_strings_safe(plain)
        ? cJSON_ParseWithOpts(plain,NULL,true) : NULL;
    if (plain) { md_secure_zero(plain,strlen(plain)); free(plain); }
    cJSON *v = cJSON_GetObjectItemCaseSensitive(doc,"v"), *hosts = cJSON_GetObjectItemCaseSensitive(doc,"hosts");
    if (!cJSON_IsObject(doc) || !cJSON_IsNumber(v) || v->valuedouble!=1 || !cJSON_IsObject(hosts)) {
        cJSON_Delete(doc); return NULL;
    }
    return doc;
}
int md_nostr_quality_load(MdNostr *n,const char *host,MdQuality *out) {
    if (!n || !n->quality_preferences || !out || !quality_host_key(host) ||
        md_nostr_wait_history(n,5000) || !operation_begin(n)) return -1;
    cJSON *doc=quality_document(n); bool present=false;
    cJSON *entry=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc,"hosts"),host);
    int rc=doc ? (!entry ? 1 : md_quality_read(entry,out,&present) || !present ? -1 : 0) : -1;
    cJSON_Delete(doc); if (is_stopped(n)) rc=-1; operation_end(n); return rc;
}
int md_nostr_quality_save(MdNostr *n,const char *host,const MdQuality *q) {
    if (!n || !n->quality_preferences || !quality_host_key(host) || !md_quality_valid(q) ||
        md_nostr_wait_history(n,5000) || !operation_begin(n)) return -1;
    pthread_mutex_lock(&n->allowlist_mu);
    bool busy=n->quality_saving; n->quality_saving=true;
    int64_t created=n->quality_created; char base[65]; strcpy(base,n->quality_id);
    pthread_mutex_unlock(&n->allowlist_mu);
    if (busy) { operation_end(n); return -1; }
    int rc=-1; cJSON *doc=quality_document(n); char *plain=NULL;
    NostrEvent *ev=NULL,*signed_ev=NULL;
    if (!doc) goto done;
    cJSON *hosts=cJSON_GetObjectItemCaseSensitive(doc,"hosts");
    cJSON *entry=cJSON_GetObjectItemCaseSensitive(hosts,host);
    if (!entry) entry=cJSON_AddObjectToObject(hosts,host);
    if (!cJSON_IsObject(entry)) goto done;
    cJSON_DeleteItemFromObjectCaseSensitive(entry,"quality");
    if (md_quality_write(entry,q)) goto done;
    plain=cJSON_PrintUnformatted(doc);
    if (!plain || strlen(plain)>32768) goto done;
    int64_t now=(int64_t)time(NULL); if (created>=now) now=created+1;
    if (now>(int64_t)time(NULL)+30) goto done;
    ev=md_private_document_build(n->signer,n->signer_cancel,n->pk_hex,
        NOSTR_KIND_APPLICATION_SPECIFIC_DATA,"metadesk-session-preferences",plain,now);
    if (!ev) goto done;
    signed_ev=sign_event_cancellable(n->signer,ev,n->signer_cancel);
    pthread_mutex_lock(&n->allowlist_mu);
    bool current=!strcmp(base,n->quality_id);
    pthread_mutex_unlock(&n->allowlist_mu);
    if (signed_ev && current && !is_stopped(n)) rc=publish_all(n,signed_ev);
 done:
    if (plain) { md_secure_zero(plain,strlen(plain)); free(plain); }
    cJSON_Delete(doc); nostr_event_free(signed_ev); nostr_event_free(ev);
    pthread_mutex_lock(&n->allowlist_mu); n->quality_saving=false; pthread_mutex_unlock(&n->allowlist_mu);
    if (is_stopped(n)) rc=-1; operation_end(n); return rc;
}
