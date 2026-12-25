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

/* Borrowed by the bridge. These callbacks must only read a projection,
 * never wait on a backend. Publish reductions in order via project(). */
typedef struct MdMcpOutcome MdMcpOutcome;

typedef struct {
    uint32_t (*ready)(void *host);
    /* Optional final publication fence, called under the context lock. It
     * must not re-enter MCP or take a lock held by a context publisher. */
    uint32_t (*commit_ready)(void *host);
    /* Serialized under the context lock; do not reenter the context. */
    void (*operation)(void *host, uint32_t feature, uint64_t id,
                      MdMcpProvenance owner, bool started);
    /* Atomic/nonblocking generation projection, including under runtime lock. */
    uint64_t (*screenshot_geometry)(void *host);
    /* Nonblocking admission, then use the contextual operation worker. */
    MdMcpOutcome (*screenshot_start)(void *host, const MdMcpCaller *caller,
                                    const uint32_t region[4], uint64_t geometry);
} MdMcpHostProviders;
typedef uint32_t (*MdMcpLiveFeatures)(const char *pubkey, uint32_t required_caps, void *data);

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
} MdMcpCode;

struct MdMcpOutcome {
    MdMcpCode code;
    const char *state; /* static string */
    char handle[33];
    MdMcpBlob *blob; /* held reference, released by the reply */
    uint64_t operation;
};

typedef struct {
    char *prefix;
    MdMcpOutcome outcome;
    MdMcpCaller caller;
    unsigned dispatch_slot;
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
/* Called at the source's ordered commit boundary. lookup is synchronous and
 * must read the supplied committed view, not re-enter its source lock.
 * NULL lookup invalidates all live HTTP leases (e.g. unknown readiness). */
void md_mcp_context_project(MdMcpContext *ctx, MdMcpLiveFeatures lookup, void *data);
/* Backend reductions and local stops. Re-arming affects new leases only. */
void md_mcp_context_invalidate(MdMcpContext *ctx, uint32_t features);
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

/* Worker-only, before publishing: fence a screenshot blob to the selected
 * capture generation, through collection and final transport delivery. */
void md_mcp_blob_screenshot_fence(MdMcpBlob *blob, uint64_t geometry);

/* Transport-only. Join the JSON-RPC envelope to the result outside dispatch;
 * recheck authorization after assembling, just before handing off bytes. */
bool md_mcp_reply_reserve(MdMcpReply *reply, const MdMcpCaller *caller);
int md_mcp_reply_init(MdMcpReply *reply, const MdJsonRpcId *id,
                      MdMcpOutcome outcome, const MdMcpCaller *caller);
char *md_mcp_reply_render(const MdMcpReply *reply, bool *guarded);
bool md_mcp_reply_can_deliver(const MdMcpReply *reply);
void md_mcp_reply_clear(MdMcpReply *reply);

#ifdef __cplusplus
}
#endif
#endif
