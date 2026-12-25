#ifndef HOST_PTY_H
#define HOST_PTY_H

#include "feature_wire.h"
#include "host_services.h"
#include "mcp_server.h"
#include "send_queue.h"

#define HOST_PTY_INPUT_MAX MD_FEATURE_BYTE_WINDOW
#define HOST_PTY_OUTPUT_MAX (256u * 1024u)

typedef struct HostPty HostPty;
/* Backend-owned endpoints (fd or HANDLE) and process token. They remain
 * valid until release or discard_io, including after CLEANED, so trailing output can be
 * drained independently of process cleanup. read/write return a byte count, AGAIN or ERROR;
 * read returning zero is PTY EOF (normalize POSIX EIO on hangup here). */
typedef struct { uintptr_t input, output, process; } HostPtyChild;
enum { HOST_PTY_ERROR = -1, HOST_PTY_AGAIN = -2 };
typedef enum { HOST_PTY_SPAWNED, HOST_PTY_SPAWN_FAILED, HOST_PTY_READABLE,
    HOST_PTY_WRITABLE, HOST_PTY_EXITED, HOST_PTY_CLEANED, HOST_PTY_CLEANUP_FAILED,
    HOST_PTY_GROUP_ONLY } HostPtyEvent;

typedef struct {
    /* All methods are nonblocking submissions or bounded nonblocking I/O.
     * No inline notification. Backend reports SPAWNED or SPAWN_FAILED, then
     * EXITED (code and signal, signal=0 for normal exit) and CLEANED separately.
     * Re-arm readable/writable notifications after AGAIN, including the first
     * attempt. Completion events may arrive on any backend-owned thread.
     * Notify without locks acquired by these methods. */
    bool (*spawn)(void *, HostPty *, uint64_t generation, unsigned cols, unsigned rows,
                  const char *const *env, const char *cwd);
    int (*read)(void *, HostPtyChild, uint8_t *, size_t);
    int (*write)(void *, HostPtyChild, const uint8_t *, size_t);
    bool (*resize)(void *, HostPtyChild, unsigned, unsigned);
    /* Return the terminal's current interrupt byte, or -1 if disabled. */
    int (*interrupt_byte)(void *, HostPtyChild);
    /* Must accept cancellation even before SPAWNED. Forced cleanup must
     * notify completion or failure; the service watchdog fails closed. */
    void (*terminate_tree)(void *, uint64_t generation, bool force);
    void (*release)(void *, uint64_t generation, HostPtyChild);
    /* Join notification sources before returning. The supervisor remains
     * responsible for any child whose cleanup it could not confirm. */
    void (*detach)(void *);
    /* Optional: no more terminal I/O will be attempted on this child. */
    void (*discard_io)(void *, HostPtyChild);
} HostPtyLauncher;

typedef struct {
    void (*changed)(void *); /* optional stream writer wake; no service lock held */
    void *data;
    const char *const *env; /* trusted sanitized launch config, borrowed */
    const char *cwd;        /* trusted local policy, borrowed */
    uint64_t (*now_ns)(void *); /* optional clock, tested via host_pty_wake */
} HostPtyConfig;

/* Optional at startup; HostServices owns a successfully attached instance. */
void host_pty_attach(HostServices *, const HostPtyConfig *cfg);
bool host_pty_register(HostPty *, const HostPtyLauncher *, void *);
bool host_pty_ready(const HostPty *);
void host_pty_wake(HostPty *);
void host_pty_notify(HostPty *, uint64_t generation, HostPtyEvent,
                     HostPtyChild child, int exit_code, int exit_signal);

extern const MdMcpHostProviders host_pty_mcp_providers;
int host_pty_register_tools(MdMcpServer *, HostPty *);

/* Caller serializes stream ingress and the output pump with the writer lock.
 * epoch is the binding generation; peer is the authenticated public key. */
typedef bool (*HostPtySend)(void *, const MdFeatureFrame *, MdFeatureSendClass, bool discard_queued);
void host_pty_stream_receive(HostPty *, uint32_t epoch, const char *peer,
    const MdFeatureFrame *, MdFeatureOperation *, const cJSON *, MdFeatureAdmission,
    HostPtySend, void *);
void host_pty_stream_pump(HostPty *, uint32_t epoch, MdFeatureOperations *, HostPtySend, void *);
/* Writer calls once the queued terminal frame is committed for delivery. */
void host_pty_stream_terminal_dequeued(HostPty *, uint32_t epoch, MdFeatureOperations *, uint64_t id);
void host_pty_stream_revoke(HostPty *, uint32_t epoch);

#endif
