/*
 * metadesk — nostr.h
 * Thin bridge to nostrc library (github.com/chebizarro/nostrc).
 *
 * metadesk does NOT implement Nostr primitives. All key management,
 * encryption (NIP-44), DMs (NIP-17), allowlists (NIP-51), relay
 * connections, and event handling use the nostrc C library.
 *
 * PROTOCOL MODEL (NIP-01):
 *   Nostr is event-driven pub/sub over persistent WebSocket connections.
 *   Relay connections are stateful and last for the app's lifetime.
 *   Clients send REQ (subscribe) and EVENT (publish). Relays push
 *   matching events asynchronously, signal EOSE (end of stored events),
 *   and may send CLOSED. The nostrc NostrSimplePool manages connections,
 *   subscriptions, and message routing internally.
 *
 * This header provides a metadesk-specific façade that maps metadesk
 * session concepts to the underlying nostrc event-driven APIs.
 */
#ifndef MD_NOSTR_H
#define MD_NOSTR_H

#include "signer.h"
#include "accounts.h"
#include "session.h"
#include "relay_plan.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* nostrc public headers */
#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr-relay.h>
#include <nostr-simple-pool.h>
#include <nostr/nip44/nip44.h>
#include <nostr/nip51/nip51.h>
#include <nostr/nip17/nip17.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Default signaling relay used by host/client when no
 * --relay option is given. Single definition to keep the binaries
 * in step. */
#define MD_DEFAULT_RELAY "wss://relay.sharegap.net"

/* ── Metadesk Nostr context ──────────────────────────────────
 * Wraps a nostrc relay pool + keypair + live subscriptions
 * for metadesk session operations.
 *
 * The pool maintains persistent WebSocket connections to all
 * configured relays. Subscriptions are registered at startup
 * and remain active for the lifetime of the MdNostr context.
 */
typedef struct MdNostr MdNostr;

typedef enum {
    MD_NOSTR_ACL_UNKNOWN = 0, /* not known yet: history pending, or no history
                               * while a relay is disconnected/backoff,
                               * rate-limited or awaiting NIP-42 AUTH: deny */
    MD_NOSTR_ACL_LOADED,      /* history complete; empty means deny all */
    MD_NOSTR_ACL_FAILED,      /* definitely no history: every relay refused the
                               * REQ with a terminal CLOSED (md-ip2k), or none
                               * was issued: deny */
    MD_NOSTR_ACL_OPEN,        /* explicitly selected by configuration */
} MdNostrAclState;

/* Configuration for the Nostr bridge.
 *
 * Authentication: provide EITHER signer OR sk_hex (not both).
 *   - signer:  MdSigner* from any backend (NIP-46/55L/5F/direct-key).
 *              MdNostr retains a reference; caller retains its own ownership.
 *   - sk_hex:  64-char hex secret key (legacy). MdNostr creates an
 *              internal direct-key signer and takes ownership of it.
 *
 * If both are provided, signer takes precedence and sk_hex is ignored.
 */
typedef struct {
    MdSigner    *signer;          /* pluggable signer (preferred)      */
    const char  *sk_hex;          /* 64-char hex secret key (fallback) */
    const char **relay_urls;      /* NULL-terminated array of relay URLs */
    int          relay_count;
    /* Optional checked owner. Retained until destroy; signer must be NULL or
     * the binding's signer. Revocation stops this bridge, never the signer. */
    MdAccountBinding *owner;
    bool quality_preferences; /* client-only encrypted NIP-78 preferences */
    bool allowlist_open; /* explicit opt-out of ACL enforcement; default false */
    /* Opt in to post-EOSE DM delivery only. History envelopes are validated
     * and remembered without queueing or decrypting; the first live copy
     * remains eligible. Default false also decrypts and delivers history. */
    bool live_only_dms;
    /* Snapshot/edit history wait budget in milliseconds; zero keeps the
     * event-driven wait unbounded. Does not bound signing/publication or
     * change authorization, the subscription, or allowlist_wait_change. */
    uint32_t acl_history_timeout_ms;
    /* Opt-in role-aware client routing. Borrowed only during create. */
    const MdRelayPlan *bootstrap_plan;
    const MdIdentity *session_peer;
    /* Management-only routes: discover our own metadata; no DM or ACL REQ. */
    bool managed_documents;
} MdNostrConfig;

/* One persistent scoped REQ for a client-owned addressable document. It uses
 * every admitted FETCH route; EOSE is scoped by relay and connection. */
typedef struct MdNostrDocument MdNostrDocument;
typedef void (*MdDocumentEvent)(const char *relay, const char *event, void *data);
typedef enum { MD_DOCUMENT_EOSE, MD_DOCUMENT_AUTH_PENDING, MD_DOCUMENT_AUTH_REFUSED,
    MD_DOCUMENT_RECOVERING, MD_DOCUMENT_REFUSED, MD_DOCUMENT_INCOMPLETE } MdDocumentHistory;
typedef void (*MdDocumentBoundary)(const char *relay, uint64_t generation,
    MdDocumentHistory status, void *data);
MdNostrDocument *md_nostr_document_open(MdNostr *, const char *filter,
    MdDocumentEvent, MdDocumentBoundary, void *data);
/* Free subscriptions before bridge destruction, never from a callback. */
void md_nostr_document_close(MdNostrDocument *);
size_t md_nostr_document_routes(MdNostr *, bool write, const char *out[MD_RELAY_TARGET_MAX]);
/* Zero if the route is absent, offline or stopped. */
uint64_t md_nostr_document_generation(MdNostr *, const char *relay);
/* Target a single admitted STORE route and wait for correlated OK. */
typedef enum { MD_DOCUMENT_ACKNOWLEDGED, MD_DOCUMENT_NOT_SENT,
    MD_DOCUMENT_UNKNOWN } MdDocumentSendResult;
MdDocumentSendResult md_nostr_document_send(MdNostr *, const char *relay, const char *signed_event);

/* Snapshot/edit stopped waiting while ACL history was still pending. */
#define MD_NOSTR_ACL_HISTORY_TIMEOUT (-3)

/* Preferences carry no authority. Load waits for EOSE; save requires positive OK.
 * One encrypted document preserves other hosts and unknown fields. */
int md_nostr_quality_load(MdNostr *n, const char *host_hex, MdQuality *out);
int md_nostr_quality_save(MdNostr *n, const char *host_hex, const MdQuality *quality);

/* ── Event callbacks ──────────────────────────────────────────
 * Nostr is event-driven. These callbacks are invoked asynchronously
 * when matching events arrive on live subscriptions.
 */

/* Called when a session-related DM (NIP-17 gift-wrap) is received and decrypted */
/* Runs synchronously on the control thread revoking the role, after bridge
 * admission/cancellable operations stop. Must not destroy the bridge here. */
typedef void (*MdNostrOwnerRevokedCallback)(void *userdata);

/* Delivery facts for one validated DM. NIP-59 randomizes the seal and
 * gift-wrap timestamps, never the rumor's: rumor_created_at is the sender's
 * authenticated send time. `live` is true only when the gift wrap arrived
 * after its relay subscription's EOSE, in that subscription's ordered
 * delivery (catch-up -> live boundary); stored history and post-reconnect
 * catch-up are not live. Real-time commands such as session requests must
 * not be answered from history. */
typedef struct {
    int64_t rumor_created_at;
    bool    live;
} MdNostrDmInfo;

typedef void (*MdNostrDmCallback)(const char *sender_pubkey_hex,
                                  const char *content,
                                  const MdNostrDmInfo *info,
                                  void *userdata);


/* Called when a relay responds to an event we published (OK frame).
 * `ok` is true on acceptance, false on rejection.
 * `reason` may be NULL; common values include "blocked:", "duplicate:",
 * "pow:", "rate-limited:", "invalid:", "error:" (NIP-20 machine-readable). */
typedef void (*MdNostrPublishResultCallback)(const char *event_id,
                                             bool ok,
                                             const char *reason,
                                             void *userdata);

/* Bounded inbound DM pipeline. These limits cover serialized gift-wraps,
 * queued wraps (one worker), and the recent wrap/rumor replay windows. */
#define MD_NOSTR_DM_MAX_BYTES 131072
#define MD_NOSTR_DM_QUEUE_CAPACITY 32
#define MD_NOSTR_DM_DEDUP_CAPACITY 256

typedef enum {
    MD_NOSTR_DM_OK = 0,
    MD_NOSTR_DM_INVALID_WRAP,
    MD_NOSTR_DM_WRONG_RECIPIENT,
    MD_NOSTR_DM_TOO_LARGE,
    MD_NOSTR_DM_DECRYPT_FAILED,
    MD_NOSTR_DM_INVALID_SEAL,
    MD_NOSTR_DM_SENDER_MISMATCH,
    MD_NOSTR_DM_INVALID_RUMOR,
    MD_NOSTR_DM_DUPLICATE,
    MD_NOSTR_DM_QUEUE_FULL,
    MD_NOSTR_DM_STOPPED,
    MD_NOSTR_DM_NO_MEMORY,
} MdNostrDmResult;

const char *md_nostr_dm_result_name(MdNostrDmResult result);

/* Borrowed only during an ACL transaction. grant reads the exact winner,
 * independent of transport readiness. Callbacks may acquire an access lock;
 * they must not call bridge APIs or perform I/O. */
typedef struct {
    uint64_t version;
    bool loaded;
    bool local_change; /* Reproject the overlay without changing the remote version. */
    uint32_t (*grant)(const void *policy, const char *peer);
    const void *policy;
    uint32_t (*feature_grant)(const void *policy, const char *peer);
} MdNostrAclView;
static inline uint32_t md_nostr_acl_features(const MdNostrAclView *view, const char *peer) {
    return view->feature_grant ? view->feature_grant(view->policy, peer) : 0;
}
typedef void (*MdNostrAclVisit)(const MdNostrAclView *, void *);

int md_nostr_with_host_acl(MdNostr *n, MdNostrAclVisit visit, void *data);

/* A missing/incompatible vocabulary cannot replace a feature-bearing record. */
bool md_nostr_allowlist_feature_editable(MdNostr *, const char *peer, bool vocabulary);
int md_nostr_allowlist_set_features(MdNostr *, const char *peer, const char *caps,
    uint32_t features, bool vocabulary, uint64_t version);
int md_nostr_allowlist_remember_features(MdNostr *, const char *peer, const char *caps,
    uint32_t features, bool vocabulary, MdNostrAclVisit commit, void *data);

typedef struct MdLocalDeny MdLocalDeny;
typedef enum {
    MD_LOCAL_DENY_OK, MD_LOCAL_DENY_CONFLICT, MD_LOCAL_DENY_UNAVAILABLE,
    MD_LOCAL_DENY_LIMIT, MD_LOCAL_DENY_IO, MD_LOCAL_DENY_UNREADABLE
} MdLocalDenyResult;
/* The fence runs under allowlist_mu and may only check the access revision. */
MdLocalDenyResult md_nostr_local_revoke(MdNostr *, const char *peer, const uint64_t *version,
                                      bool (*fence)(void *), void *);
/* Call only after a successful explicit nonzero access.set. */
MdLocalDenyResult md_nostr_local_reallow(MdNostr *, const char *peer);
bool md_nostr_local_deny_snapshot(MdNostr *, MdLocalDeny *);
int md_nostr_allowlist_add_committed(MdNostr *n, const char *peer, const char *caps,
                                     MdNostrAclVisit commit, void *data);

/* Callback table registered at creation time */
typedef struct {
    MdNostrDmCallback              on_dm;              /* incoming session DMs     */
    void                          *dm_userdata;
    MdNostrPublishResultCallback   on_publish_result;  /* relay OK/rejection       */
    void                          *publish_result_userdata;
    /* Worker validation failures, never plaintext/key material. */
    void (*on_dm_error)(MdNostrDmResult result, void *userdata);
    MdNostrOwnerRevokedCallback on_owner_revoked;
    void *owner_userdata;
    /* Host only; once for each applied winner, before releasing allowlist_mu. */
    MdNostrAclVisit on_acl_winner;
    void *acl_userdata;
    /* Ordered readiness boundary under allowlist_mu; no I/O or reentry. */
    void (*on_acl_readiness)(bool loaded, void *acl_userdata);
    /* Terminal DM inbox refusal; URL and reason are borrowed for this call. */
    void (*on_dm_relay_unavailable)(const char *url, const char *reason, void *userdata);
    /* Optional signaling diagnostics for every CLOSED, including AUTH recovery. */
    void (*on_dm_relay_closed)(const char *reason, void *userdata);
    /* Routed client inbox changed/drained; recovered means EOSE after a fault.
     * This notification must not call bridge APIs. */
    void (*on_client_inbox_change)(bool recovered, void *userdata);
    /* After every started EVENT route settles. This callback must not call
     * bridge APIs: the publish batch is still held under the work lock. */
    void (*on_client_request_result)(const char *request_id, bool ok, void *userdata);
    /* Management-only connection changes and wire OK diagnostics. */
    void (*on_document_route)(void *userdata);
    void (*on_document_ok)(const char *relay, const char *id, bool ok, const char *reason, void *userdata);
    void *document_userdata;
    /* Presence has its own subscription and worker. The host predicate
     * returns its supported mask, or zero (e.g. wrong pinned client). */
    uint32_t (*presence_host_caps)(const char *peer, void *);
    const char *(*presence_host_node)(void *); /* borrowed, immutable own node npub or NULL */
    void (*presence_reply)(const char *peer, const char *nonce, int64_t issued,
                           const char *fips_node, void *);
    void (*presence_boundary)(bool refresh, void *);
    bool (*presence_accepting)(void *);
    /* Manual client only: defer listening, and return a retained signer
     * context only while an explicit check can still receive its reply. */
    MdSignerCancel *(*presence_check_context)(void *);
    void *presence_userdata;
} MdNostrCallbacks;

/* Open the manual client subscription once, from the controller worker. */
bool md_nostr_presence_listen(MdNostr *);
/* Explicit refresh/check only. Never called from automatic presence work. */
void md_nostr_presence_reconnect_now(MdNostr *);
bool md_nostr_presence_ready(MdNostr *);
CancelContextResult md_nostr_publish_context(MdNostr *);
bool md_nostr_presence_query(MdNostr *, const char *peer, const char *nonce, GoContext *,
    const MdSignerCancel *,
    bool (*current)(void *), bool (*wait_reply)(void *, uint64_t deadline_ns), void *);
bool md_nostr_presence_enabled(MdNostr *, uint64_t *revision, bool *off_unsaved);
const char *md_nostr_presence_set(MdNostr *, uint64_t revision, bool enabled);

/* ── Lifecycle ────────────────────────────────────────────────
 * Create sets up the relay pool, connects to all relays, and
 * if an on_dm callback is provided, subscribes to kind:1059
 * NIP-17 gift-wraps addressed to our pubkey.
 *
 * Additional subscriptions are started on demand:
 *   - kind:30000 via md_nostr_refresh_allowlist()
 *
 * All subscriptions persist until md_nostr_destroy().
 */

/* Create a Nostr bridge: obtain the signer's pubkey, connect to relays,
 * and subscribe to kind:1059 gift-wraps if on_dm is set. */
MdNostr *md_nostr_create(const MdNostrConfig *cfg, const MdNostrCallbacks *cbs);

/* Get the local pubkey hex string (owned by MdNostr, do not free). */
const char *md_nostr_get_npub(const MdNostr *n);

/* Get the signer used by this Nostr bridge (borrowed reference). */
MdSigner *md_nostr_get_signer(MdNostr *n);

/* Stop external producers before destroy; no new calls may start afterward.
 * Invalidates pending DM results and joins accepted operations before
 * freeing callbacks/state. An already-admitted callback may finish.
 * Never call destroy from a bridge callback (it joins the callback worker).
 * A shared signer is retained, not shut down, by the bridge. */
void md_nostr_destroy(MdNostr *n);

/* Terminal process-wide shutdown. First destroy every bridge and signer; call
 * from the executable before returning from main, never a callback or DLL
 * destructor. Joins the shared network runtime while its threads still exist.
 * Idempotent, but no subsequent Nostr network use is permitted. */
void md_nostr_shutdown(void);

/* Invalidate inbound/outbound admission immediately without freeing state.
 * Pending DM results are discarded; destroy joins any non-abortable signer
 * call. Does not shut down a signer shared with another bridge/role. */
void md_nostr_stop(MdNostr *n);

/* Bounded ingress used by relay middleware; copies accepted events for the
 * worker, except for live-only history, which is validated in place.
 * Duplicate delivery is suppressed within bounded recent-ID windows, including
 * rewrapping the same rumor. Queue-full is explicit backpressure, not a retry
 * timer. Callers may use drain to await accepted work, not relay history. */
MdNostrDmResult md_nostr_receive_dm(MdNostr *n, NostrEvent *gift_wrap);
void md_nostr_drain_dm(MdNostr *n);

/* Wait until every relay's subscription has reached its catch-up -> live
 * boundary (EOSE) or a terminal state. Returns 0 if at least one relay
 * delivered EOSE, -1 on timeout, all-failed or stop. A readiness bound only:
 * subscriptions stay open either way. */
int md_nostr_wait_history(MdNostr *n, uint32_t timeout_ms);

/* Point-in-time, comma-separated URLs whose history is still pending.
 * Free the returned string; NULL means none pending or unavailable. */
char *md_nostr_pending_history_relays(MdNostr *n);

/* Deterministic lifecycle diagnostics for tests. Configure only while idle;
 * hooks run outside bridge locks and must not re-enter bridge APIs. NULL is
 * the production default. ADMITTED may block to hold an in-flight reader.
 * HISTORY_WAITING is the exception to "outside locks": it fires with the
 * allowlist lock held, just before md_nostr_wait_history() blocks, so its
 * hook may only record that it ran. */
typedef enum {
    MD_NOSTR_TEST_ADMITTED, MD_NOSTR_TEST_SERIALIZING, MD_NOSTR_TEST_DRAINING,
    MD_NOSTR_TEST_ALLOWLIST_RECEIVED, MD_NOSTR_TEST_ALLOWLIST_BOUNDARY,
    MD_NOSTR_TEST_ALLOWLIST_SIGNED, MD_NOSTR_TEST_AUTH_RESULT,
    MD_NOSTR_TEST_ALLOWLIST_PROCESSING, MD_NOSTR_TEST_HISTORY_WAITING,
    MD_NOSTR_TEST_SUBSCRIPTION_QUEUED, MD_NOSTR_TEST_ALLOWLIST_IGNORED
} MdNostrTestPoint;
void md_nostr_set_test_hook(MdNostr *n,
    void (*hook)(MdNostrTestPoint, void *), void *userdata);

/* ── Session signaling (NIP-17 gift-wrapped DMs) ──────────────
 * Session messages are sent as NIP-17 gift-wrapped DMs:
 *   rumor (kind:14) → seal (kind:13) → gift-wrap (kind:1059)
 * The recipient's live kind:1059 subscription picks them up
 * asynchronously; the on_dm callback fires with decrypted content.
 */

/* Send a session request to host_pubkey_hex. Returns 0 on publish success. */
/* Client-only: schedule signing and independently checked EVENT fan-out.
 * Zero means queued, not published. The bridge owns the signer job. */
int md_nostr_start_client_request(MdNostr *n, const char *host_pubkey_hex,
    const char *json, const char *request_id, uint64_t deadline_ns);
/* Fence subsequent EVENT dispatch. True means it may have reached the host. */
bool md_nostr_finish_client_request(MdNostr *n, const char *request_id);
/* Best-effort cancel: check publication within the separate cleanup budget. */
int md_nostr_send_client_cancel_until(MdNostr *n, const char *host_pubkey_hex,
    const char *request_id, uint64_t deadline_ns);
bool md_nostr_client_routes_failed(MdNostr *n, bool publish_rejected);

int md_nostr_send_session_request(MdNostr *n, const char *host_pubkey_hex,
                                  const char *json_payload);

/* Best-effort cancellation of an exact pending session-v1 request. */
int md_nostr_send_session_cancel(MdNostr *, const char *host_pubkey_hex, const char *request_id);

/* Configured-only response (e.g. an explicit attended Deny, which does not
 * authorize discovering or dialing the sender's inbox). */
int md_nostr_send_session_accept(MdNostr *n, const char *client_pubkey_hex,
                                 const char *json_payload);
/* Reply to an admitted request, or a policy-eligible, rate-limited busy
 * request. Caller owns admission; never call on receipt of an unvetted DM.
 * One positive relay OK is success; other routes continue independently
 * within the request's Unix-second correlation window. */
enum { MD_SESSION_REPLY_UNAVAILABLE = -1, MD_SESSION_REPLY_SIGNING = -2,
       MD_SESSION_REPLY_RELAY = -3, MD_SESSION_REPLY_EXPIRED = -4 };
int md_nostr_send_session_reply(MdNostr *n, const char *peer, const char *json,
                                int64_t expires_at);

/* ── Access control (NIP-51 allowlists) ───────────────────────
 * The host maintains a kind:30000 addressable event (NIP-51 list)
 * with d-tag "metadesk-allowlist" containing authorised client pubkeys.
 * This is a replaceable event — only the latest version matters.
 */

/* Membership only, NOT capability authorization. */
bool md_nostr_is_allowed(MdNostr *n, const char *pubkey_hex);

/* Atomic requested & entry grant from the loaded policy. Missing/legacy/
 * malformed/duplicate scopes deny; UNKNOWN/FAILED deny. Explicit OPEN permits
 * known bits only. Recheck at session acceptance; zero means refuse. */
uint32_t md_nostr_granted_capabilities(MdNostr *n, const char *pubkey_hex,
                                      uint32_t requested);

/* The same grant, plus whether it is the policy's answer: *known (if
 * non-NULL) is set, under the same lock, to false while readiness is UNKNOWN
 * (the zero means "not known yet", not "denied") and to true for
 * LOADED/OPEN/FAILED, an invalid key or non-host bridge, and once stopped or
 * revoked (every grant then denies for good). FAILED is known: every relay
 * refused the subscription, so no history is coming until one serves it. */
uint32_t md_nostr_granted_capabilities_known(MdNostr *n, const char *pubkey_hex,
                                            uint32_t requested, bool *known);

/* Strict CLI vocabulary: none or a canonical subset of video,agent,input.
 * Returns -1 for unknown/duplicate/out-of-order/empty tokens; clears *out. */
int md_nostr_parse_caps(const char *text, uint32_t *out);

/* History readiness is independent of membership. UNKNOWN/FAILED deny, and
 * LOADED with zero entries denies all. OPEN is only selected by config.
 * Authorize with md_nostr_granted_capabilities(), never has_allowlist(). */
MdNostrAclState md_nostr_allowlist_state(MdNostr *n);

/* Operator detail for relays that refused the allowlist subscription on
 * their current connection (terminal CLOSED; FAILED once that is all of
 * them): "<relay url>: <CLOSED reason>" each, "; "-joined, truncated to len.
 * Returns how many relays refused; buf is "" when none. */
size_t md_nostr_allowlist_refusals(MdNostr *n, char *buf, size_t len);

/* Block until the readiness state or the accepted-list version differs from
 * the caller's state and version (start from UNKNOWN and 0), then store the
 * current pair.
 * Wakes on EOSE/CLOSED/connection boundaries and on each accepted newer
 * replaceable list; never a timer. Returns -1 once stopped/revoked.
 * Observability only: authorize with md_nostr_granted_capabilities(). */
int md_nostr_allowlist_wait_projection(MdNostr *n, MdNostrAclState *state,
                                       uint64_t *version, uint64_t *local_version);
int md_nostr_allowlist_wait_change(MdNostr *n, MdNostrAclState *state,
                                   uint64_t *version);

/* True when history has loaded (including an empty list); not an auth check. */
bool md_nostr_has_allowlist(const MdNostr *n);

/* Subscribe to allowlist updates from relays (limit:1 for latest). */
int md_nostr_refresh_allowlist(MdNostr *n);

/* Stage an idempotent membership edit, sign and wait for at least one OK=true,
 * then commit only if the base ACL version is unchanged. Pending history waits
 * for EOSE/failure or stop/revocation. Returns -1 on failed history, signer/
 * publish failure, a busy edit, or concurrent replacement.
 * A conflict can already have reached a relay; refresh/reconcile before retry.
 * NULL caps preserves an existing member or adds a new video-only member.
 * Explicit canonical caps upserts membership and a v1 grant (none revokes all).
 * Removal drops every matching membership and grant. Identical edits no-op. */
int md_nostr_allowlist_add(MdNostr *n, const char *pubkey_hex, const char *caps);

/* Remove pubkey_hex from allowlist, publish updated list. */
int md_nostr_allowlist_remove(MdNostr *n, const char *pubkey_hex);

/* Allowlist entry snapshot (copied out under the allowlist lock) */
typedef struct {
    char pubkey_hex[65];  /* NUL-terminated npub hex (64 chars)  */
    bool review_required; /* legacy public or mixed: never active authority */
    uint32_t features;
    bool feature_locked; /* unrecognized private feature record */
    char caps[64];        /* effective canonical caps, or "none" */
} MdAllowlistEntry;

/* Explicit complete membership/scope review. Every unique source member must
 * appear exactly once with canonical caps; no additions or omissions. Replaces
 * legacy/mixed policy with private-only items after positive OK and version fence.
 * Unreadable private content refuses migration. Historical public copies remain. */
int md_nostr_allowlist_migrate(MdNostr *n, const MdAllowlistEntry *confirmed, size_t count);

/* Wait for EOSE/CLOSED/connection failure (or stop/revocation), then copy a
 * coherent membership snapshot. Returns -1 unless history loaded successfully.
 * Empty history succeeds with *entries=NULL and *count=0. Caller frees entries.
 * No deadline is interpreted as successful history completion. */
int md_nostr_allowlist_snapshot(MdNostr *n, MdAllowlistEntry **entries, size_t *count);
/* Management compare-and-edit: -2 means the base was stale before publish
 * or the acknowledged event was superseded. NULL caps removes; non-NULL
 * canonical caps replaces exactly. Same private writer and OK gate as the CLI. */
int md_nostr_allowlist_snapshot_version(MdNostr *n, MdAllowlistEntry **entries,
                                      size_t *count, uint64_t *version);
int md_nostr_allowlist_edit_version(MdNostr *n, const char *pk, const char *caps,
                                  uint64_t version);

/* Return number of entries on the current allowlist (0 if none). */
int md_nostr_allowlist_count(const MdNostr *n);

/*
 * Copy entry at index into *out. Returns 0 on success, -1 if out of range.
 * The copy remains valid independent of later allowlist mutations.
 */
int md_nostr_allowlist_get_entry(const MdNostr *n, int index,
                                 MdAllowlistEntry *out);


/* ── Generic event publishing ─────────────────────────────── */

/*
 * Sign an event through the signer abstraction and return the signed
 * event JSON. Universal signing path shared by all event builders
 * (DM seals, allowlists, session log entries).
 * Returns 0 on success (caller frees *out_json), -1 on error.
 */
int md_nostr_sign_event_json(MdSigner *signer, NostrEvent *ev,
                             char **out_json);

/*
 * Publish an already-signed event (JSON string) to all connected relays.
 * The JSON must contain a valid signed Nostr event with id, pubkey, sig.
 * Returns 0 on success, -1 on error.
 *
 * Use this to publish arbitrary signed events (e.g. session log entries)
 * without going through the kind-specific helpers above.
 */
int md_nostr_publish_signed_json(MdNostr *n, const char *signed_event_json);

/* Host bridge with explicitly configured URLs only. True requires positive OK.
 * Child cancellation is scoped to one announcement without stopping the bridge. */
bool md_nostr_announcement_enabled(MdNostr *n);
bool md_nostr_set_announcement_enabled(MdNostr *n, bool enabled);
void md_nostr_announcement_wake(MdNostr *n);
bool md_nostr_publish_host_announcement(MdNostr *n, GoContext *cancel,
    const MdSignerCancel *signer_cancel, size_t *cursor);

/* ── Key utilities (delegates to nostrc) ──────────────────── */

/* Generate a new random Nostr keypair. Caller frees both strings. */
int md_nostr_generate_keypair(char **sk_hex_out, char **pk_hex_out);

/* Get public key hex from secret key hex. Caller frees.
 * Note: prefer md_signer_get_pubkey() for signer-based auth. */
char *md_nostr_get_pubkey(const char *sk_hex);

#ifdef __cplusplus
}
#endif

#endif /* MD_NOSTR_H */
