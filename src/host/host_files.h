#ifndef HOST_FILES_H
#define HOST_FILES_H

#include "host_services.h"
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
const uint8_t *host_file_chunk_data(const HostFileChunk *, size_t *size);
void host_file_result_clear(HostFileResult *);
void host_files_mcp_revoke(HostFiles *, MdMcpContext *, const MdMcpCaller *,
                           uint32_t, MdMcpLiveFeatures, void *);
void host_files_revoke(HostFiles *, const HostOperationOwner *, uint32_t feature_mask);
uint32_t host_files_ready(HostFiles *);
size_t host_files_root_ids(HostFiles *, HostFileDirection, char ids[MD_POLICY_ROOT_MAX][33]);
bool host_files_clipboard_root(HostFiles *, char id[33]);

/* Single owning lifecycle thread for create/stop/destroy; fence is nonblocking.
 * Native calls never hold the
 * service mutex. A stuck worker is fenced, never replaced, and owns its
 * resources until it actually exits (or the process exits). */
HostFiles *host_files_create(const MdCapabilityPolicy *, uint64_t generation, const HostInstanceLock *);
void host_files_fence(HostFiles *);
void host_files_stop(HostFiles *);
void host_files_destroy(HostFiles *);
#endif
