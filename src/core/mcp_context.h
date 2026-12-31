#ifndef MD_MCP_CONTEXT_H
#define MD_MCP_CONTEXT_H

#include "jsonrpc.h"
#include "session.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdMcpContext MdMcpContext;
typedef struct MdMcpLease MdMcpLease;
typedef struct MdMcpBlob MdMcpBlob;
struct MdComputerArgs;
struct MdA11ySnapshot;

typedef enum {
    MD_MCP_LOOPBACK, MD_MCP_BEARER, MD_MCP_STATIC_NPUB,
    MD_MCP_LIVE_NIP98, MD_MCP_STDIO,
} MdMcpProvenance;

typedef struct {
    MdMcpContext *context; /* factory and host generation; never a sink */
    MdMcpProvenance provenance;
    uint64_t connection;   /* stdio instance; not used for HTTP */
    /* Optional nonblocking transport fence. Borrowed only by dispatch and
     * its reply, explicitly not copied into worker leases. */
    bool (*connected)(void *transport);
    void *transport;
    char pubkey[65];
    uint32_t caps, features;
    uint64_t projection;
    uint32_t required_caps, required_feature; /* bound by contextual dispatch */
} MdMcpCaller;

typedef struct MdMcpOutcome MdMcpOutcome;
typedef uint32_t (*MdMcpLiveFeatures)(const char *pubkey, uint32_t required_caps, void *data);

/* Borrowed by the bridge. Never wait on a backend from these callbacks.
 * Readiness reads a projection; publish reductions in order via project(). */
typedef struct {
    uint32_t (*ready)(void *host);
    /* Ordered with contextual commits. A NULL owner selects the whole
     * context; a non-NULL lookup selects live owners whose grant was lost.
     * Mirrors partial revocations for service-owned handles after lease
     * retirement. Whole-host shutdown is owned by the host lifecycle.
     * Called with the context lock held: do not re-enter it. */
    void (*revoke)(void *host, MdMcpContext *ctx, const MdMcpCaller *owner,
                   uint32_t features, MdMcpLiveFeatures lookup, void *data);
    /* Optional final publication fence, called under the context lock. It
     * must not re-enter MCP or take a lock held by a context publisher. */
    uint32_t (*commit_ready)(void *host);
    /* Serialized under the context lock; do not reenter the context. The
     * owner is the authenticated lease caller (borrowed for the call only). */
    void (*operation)(void *host, uint32_t feature, uint64_t id,
                      const MdMcpCaller *owner, bool started);
    /* Atomic/nonblocking generation projection, including under runtime lock. */
    uint64_t (*screenshot_geometry)(void *host);
    /* Nonblocking admission, then use the contextual operation worker. */
    MdMcpOutcome (*screenshot_start)(void *host, const MdMcpCaller *caller,
                                    const uint32_t region[4], uint64_t geometry);
    /* Optional opt-in synchronous-completion tool, called without registry locks. */
    MdMcpOutcome (*computer)(void *host, const MdMcpCaller *caller,
                            const struct MdComputerArgs *args, struct MdA11ySnapshot *snapshot);
} MdMcpHostProviders;

typedef struct {
    uint32_t enabled, stdio; /* resolved by policy loader (absent stdio = enabled) */
    const MdMcpHostProviders *providers;
    void *provider_context;
    MdMcpLiveFeatures live_features; /* must return zero without agent or readiness */
    void *live_data;
    /* Optional injected monotonic milliseconds (tests); NULL uses host time. */
    int64_t (*now_ms)(void *clock_data);
    void *clock_data;
} MdMcpContextConfig;

typedef enum {
    MD_MCP_OK, MD_MCP_DENIED, MD_MCP_UNAVAILABLE, MD_MCP_BUSY,
    MD_MCP_INVALID_ARGS, MD_MCP_NOT_FOUND, MD_MCP_STALE_GEOMETRY,
    MD_MCP_TOO_LARGE, MD_MCP_OFFSET_CONFLICT, MD_MCP_TIMEOUT,
    MD_MCP_CANCELLED, MD_MCP_SOURCE_LOST, MD_MCP_IO_ERROR,
    MD_MCP_NAME_EXISTS, MD_MCP_PROCESS_FAILED,
    MD_MCP_ROOT_NOT_WRITABLE, MD_MCP_STOPPED_BY_OWNER, MD_MCP_STALE_TARGET,
    MD_MCP_HUMAN_ACTIVE, MD_MCP_INPUT_RELEASE_FAILED, MD_MCP_INPUT_RECOVERED,
} MdMcpCode;

struct MdMcpOutcome {
    MdMcpCode code;
    const char *state; /* static string */
    char handle[33];
    MdMcpBlob *blob; /* held reference, released by the reply */
    uint64_t operation;
    bool deferred; /* private one-call operation; transport completes it off dispatch */
    /* Optional bounded snapshot, encoded by the transport outside dispatch. */
    void *payload;
    cJSON *(*metadata)(const void *payload);
    /* Optional nonblocking service-generation fence. When present, delivery
     * rechecks current authority and this fence, not the original projection.
     * The service must invalidate it at the ordered revocation boundary. */
    bool (*payload_valid)(const void *payload);
    void (*free_payload)(void *payload);
};

typedef struct {
    char *prefix;
    char *resource_error; /* JSON-RPC error for a contextual resources/read */
    MdMcpOutcome outcome;
    MdMcpCaller caller;
    unsigned dispatch_slot;
    bool large_build; /* set before reserve for deferred large results */
} MdMcpReply;

#define MD_MCP_REPLY_MAX (8u * 1024 * 1024)
#define MD_MCP_PNG_MAX (5u * 1024 * 1024)
#define MD_MCP_CLIP_LIMIT (2u * 1024 * 1024) /* exclusive */
#define MD_MCP_FILE_MAX (16u * 1024 * 1024)
#define MD_MCP_FILE_CHUNK_MAX (256u * 1024)
#define MD_MCP_PTY_CHUNK_MAX (16u * 1024)

MdMcpContext *md_mcp_context_create(const MdMcpContextConfig *config);
void md_mcp_context_stop(MdMcpContext *ctx);
void md_mcp_context_destroy(MdMcpContext *ctx);
/* Drain admitted workers (never call under dispatch). */
bool md_mcp_context_wait_idle(MdMcpContext *ctx, int64_t deadline_ms);
void md_mcp_caller_refresh(MdMcpCaller *caller);
void md_mcp_caller_disconnect(const MdMcpCaller *caller);
/* Logical HTTP SSE disconnect; does not retire unrelated tool operations. */
void md_mcp_caller_revoke_resources(const MdMcpCaller *caller);
/* Called at the source's ordered commit boundary. lookup is synchronous and
 * must read the supplied committed view, not re-enter its source lock.
 * NULL lookup invalidates all live HTTP leases (e.g. unknown readiness). */
void md_mcp_context_project(MdMcpContext *ctx, MdMcpLiveFeatures lookup, void *data);
/* Backend reductions and local stops. Re-arming affects new leases only. */
void md_mcp_context_invalidate(MdMcpContext *ctx, uint32_t features);
/* Commit a bounded service mutation against an already refreshed caller.
 * Callback must not wait for backend events or re-enter this context. */
MdMcpOutcome md_mcp_caller_commit(const MdMcpCaller *caller, const cJSON *args,
    void *data, MdMcpOutcome (*commit)(const MdMcpCaller *, const cJSON *, void *));
MdMcpCode md_mcp_base64_size(const char *text, size_t limit, size_t *raw);
const char *md_mcp_code_name(MdMcpCode code);
const char *md_mcp_code_message(MdMcpCode code);
bool md_mcp_context_invalidate_operation(MdMcpContext *ctx, uint32_t feature, uint64_t id);

/* Exact object validation. Optional keys may be absent. Types and operation-
 * specific constraints remain the adapter's responsibility. */
bool md_mcp_args_exact(const cJSON *args, const char *const *keys,
                       size_t required, size_t count);

/* Worker owns data after successful begin; destroy is always called off
 * dispatch, including cancellation before work. Long-running backends must
 * check the lease cooperatively, including before publication/handoffs. */
typedef MdMcpBlob *(*MdMcpWork)(const MdMcpLease *lease, void *data);
MdMcpOutcome md_mcp_operation_begin(const MdMcpCaller *caller, unsigned duration_ms,
                                    bool large, MdMcpWork work, void *data,
                                    void (*destroy)(void *));
/* Like begin, with an optional one-shot interruption hook. It runs under
 * the context lock on cancellation, revocation, or deadline; it must only
 * fence/wake local work and must not call back into MCP or perform I/O.
 * The hook is detached before destroy() runs. */
MdMcpOutcome md_mcp_operation_begin_notify(const MdMcpCaller *caller, unsigned duration_ms,
                                           bool large, MdMcpWork work, void *data,
                                           void (*destroy)(void *), void (*interrupt)(void *));
/* The transport waits off dispatch before rendering. No public handle. On successful
 * admission work owns data; otherwise destroy is called before returning. */
MdMcpOutcome md_mcp_operation_one_shot(const MdMcpCaller *caller, unsigned budget_ms,
    MdMcpWork work, void *data, void (*destroy)(void *), void (*interrupt)(void *));
MdMcpOutcome md_mcp_operation_take(const MdMcpCaller *caller, const char *handle);
MdMcpOutcome md_mcp_operation_cancel(const MdMcpCaller *caller, const char *handle);
/* Record successful file progress or authorized shell owner interaction.
 * Merely collecting file status does not extend its lease. */
MdMcpCode md_mcp_operation_progress(const MdMcpCaller *caller, const char *handle);
bool md_mcp_lease_valid(const MdMcpLease *lease);
/* Clock-only admission check; no context lock or authority lookup. Use
 * together with ordered interruption, not as an authorization check. */
bool md_mcp_lease_before_deadline(const MdMcpLease *lease);
const char *md_mcp_lease_handle(const MdMcpLease *lease);

/* Builds the complete MCP result off-lock. Takes metadata (or NULL).
 * Media, when supplied, is already encoded by the adapter; raw_size is
 * checked before attaching it. Returns a bounded immutable result. */
MdMcpBlob *md_mcp_lease_result(const MdMcpLease *lease, const char *state,
                              MdMcpCode code, cJSON *metadata,
                              const char *mime, const char *base64, size_t raw_size);

/* Computer screenshot link. Takes metadata; builds both replies off-lock.
 * The PNG is retained only once the tool result has been delivered. */
MdMcpBlob *md_mcp_lease_screenshot_link(const MdMcpLease *lease, cJSON *metadata,
    const char *base64, size_t raw_size, uint64_t geometry);
/* Transport-bound resource lookup, performed off dispatch. */
int md_mcp_resource_reply(MdMcpReply *reply, const MdJsonRpcId *id,
    const MdMcpCaller *caller, const char *handle);

/* Worker-only, before publishing: fence a screenshot blob to the selected
 * capture generation, through collection and final transport delivery. */
void md_mcp_blob_screenshot_fence(MdMcpBlob *blob, uint64_t geometry);
/* Called only after a successful guarded transport write; payload is owned by
 * the blob. Callback runs under the context lock and must not reenter MCP. */
void md_mcp_blob_on_delivery(MdMcpBlob *blob, void *payload,
    void (*delivered)(void *, const MdMcpCaller *), void (*destroy)(void *));
void md_mcp_reply_delivered(const MdMcpReply *reply);

/* Transport-only. Join the JSON-RPC envelope to the result outside dispatch;
 * recheck authorization after assembling, just before handing off bytes. */
bool md_mcp_reply_reserve(MdMcpReply *reply, const MdMcpCaller *caller);
int md_mcp_reply_init(MdMcpReply *reply, const MdJsonRpcId *id,
                      MdMcpOutcome outcome, const MdMcpCaller *caller);
void md_mcp_reply_complete(MdMcpReply *reply);
char *md_mcp_reply_render(MdMcpReply *reply, bool *guarded);
bool md_mcp_reply_can_deliver(const MdMcpReply *reply);
void md_mcp_reply_clear(MdMcpReply *reply);

#ifdef __cplusplus
}
#endif
#endif
