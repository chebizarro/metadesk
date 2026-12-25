#ifndef PTY_LAUNCHER_H
#define PTY_LAUNCHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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

/* Trusted local launch settings, fixed before registration and borrowed for
 * the service lifetime. shell and cwd come from the local capability policy;
 * NULL selects the account's login shell and home directory. env holds extra
 * NAME=value entries applied over the launcher's own minimal environment.
 * A launcher validates these when it registers and refuses to register if an
 * override is not an absolute existing executable file or directory. It never
 * searches PATH and never inherits the host's environment. */
typedef struct {
    const char *shell, *cwd;
    const char *const *env;
} HostPtyLaunch;

typedef struct {
    /* All methods are nonblocking submissions or bounded nonblocking I/O.
     * No inline notification. Backend reports SPAWNED or SPAWN_FAILED, then
     * EXITED (code and signal, signal=0 for normal exit) and CLEANED separately.
     * Re-arm readable/writable notifications after AGAIN, including the first
     * attempt. Completion events may arrive on any backend-owned thread.
     * Notify without locks acquired by these methods. */
    bool (*spawn)(void *, HostPty *, uint64_t generation, unsigned cols, unsigned rows);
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

HostPtyLaunch host_pty_launch(const HostPty *);
bool host_pty_register(HostPty *, const HostPtyLauncher *, void *);
void host_pty_notify(HostPty *, uint64_t generation, HostPtyEvent,
                     HostPtyChild child, int exit_code, int exit_signal);

#ifdef _WIN32
bool host_pty_register_conpty(HostPty *);
#endif

#ifdef __cplusplus
}
#endif
#endif
