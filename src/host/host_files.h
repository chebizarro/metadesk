#ifndef HOST_FILES_H
#define HOST_FILES_H

#include "host_services.h"
#include "clipboard.h"
#include "mcp_context.h"

#define HOST_FILE_STREAM_MAX (64u * 1024 * 1024)
#define HOST_FILE_PATH_MAX 1024u
#define HOST_FILE_DEPTH_MAX 16u

typedef enum { HOST_FILE_READ, HOST_FILE_WRITE } HostFileDirection;

/* Trusted adapter lease, bound to this owner/direction. The service retains
 * it through terminal result retention. Callbacks must be thread-safe,
 * nonblocking and non-reentrant. A retained lease must own every callback
 * dependency, even after transport and HostFiles teardown if I/O is stuck.
 * On revocation the adapter must also call host_files_revoke to wake cleanup.
 * W3.3 must recheck its authorization immediately before delivering bytes. */
typedef struct {
    void *data;
    bool (*valid)(void *);
    void (*retain)(void *);
    void (*release)(void *);
} HostFileLease;

typedef struct {
    HostFileDirection direction;
    const char *root;
    const char *path;
    size_t path_len; /* explicit length: embedded NUL is invalid */
    uint64_t size; /* declared write size */
    bool stat_only; /* read direction: close after obtaining exact-path size */
    /* MCP adapters: authenticated owner for the local status registry. NULL
     * (viewer streams) leaves status reporting to the stream owner. */
    const HostFeatureOwner *status;
} HostFileSpec;

typedef enum {
    HOST_FILE_PENDING, HOST_FILE_OPEN, HOST_FILE_COMPLETE, HOST_FILE_CLOSED, HOST_FILE_FAILED
} HostFileState;

typedef struct HostFileChunk HostFileChunk;
typedef struct {
    MdMcpCode code;
    HostFileState state;
    char handle[33];
    uint64_t size, offset, next_offset;
    bool eof, published;
    uint8_t sha256[32];
    bool has_receipt;
    HostFileChunk *chunk; /* retained; caller must clear result */
} HostFileResult;

/* No filesystem I/O or worker wait. take returns metadata only; read/write
 * repeat the same request to collect or retry the last chunk. The adapter
 * must release any result chunk before advancing the cursor. Direction is
 * part of every lookup, independently of the authenticated owner. */
HostFileResult host_files_begin(HostFiles *, const HostOperationOwner *,
                                HostFileLease, const HostFileSpec *);
HostFileResult host_files_take(HostFiles *, const HostOperationOwner *, HostFileDirection, const char *);
HostFileResult host_files_read(HostFiles *, const HostOperationOwner *, const char *, uint64_t, size_t);
HostFileResult host_files_write(HostFiles *, const HostOperationOwner *, const char *, uint64_t,
                                const void *, size_t);
HostFileResult host_files_finish(HostFiles *, const HostOperationOwner *, HostFileDirection, const char *);
HostFileResult host_files_cancel(HostFiles *, const HostOperationOwner *, HostFileDirection, const char *);
/* Local owner Stop of a bound viewer transfer; preserve its terminal reason. */
HostFileResult host_files_stop_viewer(HostFiles *, const HostOperationOwner *, HostFileDirection, const char *);
const uint8_t *host_file_chunk_data(const HostFileChunk *, size_t *size);
void host_file_result_clear(HostFileResult *);
void host_files_mcp_revoke(HostFiles *, MdMcpContext *, const MdMcpCaller *,
                           uint32_t, MdMcpLiveFeatures, void *);
void host_files_revoke(HostFiles *, const HostOperationOwner *, uint32_t feature_mask);
/* Local status for handles begun with a status owner: started at begin and
 * finished exactly once when the handle leaves the active table (finish,
 * commit, cancel, revoke, expiry or fence). Called under the service lock;
 * must not block or re-enter HostFiles. Set before publishing adapters. */
typedef struct {
    void *data;
    void (*started)(void *, uint32_t feature, uint64_t id, uint64_t generation,
                    const HostFeatureOwner *, HostFeatureTransport, HostFeatureDirection);
    void (*finished)(void *, uint32_t feature, uint64_t id, uint64_t generation);
    /* Lost roots are a bit mask of policy root indices for this feature. */
    void (*readiness)(void *, uint32_t feature, bool ready, unsigned lost);
} HostFileActivity;
void host_files_set_activity(HostFiles *, HostFileActivity);
/* Local Stop of one reported handle by its status ID: revoked as if its
 * grant were lost. False if no active handle has that feature and ID. */
bool host_files_stop_operation(HostFiles *, uint32_t feature, uint64_t id);
uint32_t host_files_ready(HostFiles *);
/* Pinned roots that can still be opened or revalidated. Use for MCP
 * admission; runtime readiness alone would prevent a recovery attempt. */
uint32_t host_files_eligible(HostFiles *);
uint32_t host_files_viewer_ready(HostFiles *, bool clipboard_read);
size_t host_files_root_ids(HostFiles *, HostFileDirection, char ids[MD_POLICY_ROOT_MAX][33]);
bool host_files_clipboard_root(HostFiles *, char id[33]);

/* Clipboard batch IDs are scoped to a viewer binding and direction. Only
 * local clipboard snapshots may provide source paths; upload names are leaves. */
#define HOST_CLIPBOARD_NAME_MAX 255u
typedef enum {
    HOST_CLIPBOARD_PENDING, HOST_CLIPBOARD_READY, HOST_CLIPBOARD_COMPLETE,
    HOST_CLIPBOARD_FAILED
} HostClipboardState;
typedef struct {
    HostClipboardState state;
    MdMcpCode code;
    uint64_t bytes;
    size_t count, published, failed_index;
    char offer[33];
} HostClipboardResult;
MdMcpCode host_clipboard_begin(HostFiles *, const HostOperationOwner *, HostFileLease,
    HostFileDirection, const MdClipboardFiles *local, size_t count, uint64_t bytes);
HostClipboardResult host_clipboard_take(HostFiles *, const HostOperationOwner *, HostFileDirection);
MdMcpCode host_clipboard_open_write(HostFiles *, const HostOperationOwner *, size_t,
    const char *name, uint64_t bytes);
HostFileResult host_clipboard_entry(HostFiles *, const HostOperationOwner *, HostFileDirection,
    size_t index, char name[HOST_CLIPBOARD_NAME_MAX + 1]);
HostFileResult host_clipboard_read(HostFiles *, const HostOperationOwner *, size_t, uint64_t, size_t);
HostFileResult host_clipboard_write(HostFiles *, const HostOperationOwner *, size_t, uint64_t,
    const void *, size_t);
MdMcpCode host_clipboard_commit(HostFiles *, const HostOperationOwner *);
bool host_clipboard_paths(HostFiles *, const HostOperationOwner *, MdClipboardFiles *);
void host_clipboard_cancel(HostFiles *, const HostOperationOwner *, HostFileDirection);

/* Single owning lifecycle thread for create/stop/destroy; fence is nonblocking.
 * Native calls never hold the
 * service mutex. A stuck worker is fenced, never replaced, and owns its
 * resources until it actually exits (or the process exits). */
HostFiles *host_files_create(const MdCapabilityPolicy *, uint64_t generation, const HostInstanceLock *);
void host_files_fence(HostFiles *);
void host_files_stop(HostFiles *);
void host_files_destroy(HostFiles *);
#endif
