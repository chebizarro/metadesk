#ifndef HOST_INSTANCE_LOCK_H
#define HOST_INSTANCE_LOCK_H

#include <stdbool.h>

typedef struct {
#ifdef _WIN32
    void *handle;
#else
    int fd;
    int dir_fd; /* pinned private per-user lock directory */
#endif
} HostInstanceLock;

/* Initialize and, if enabled, acquire the desktop-session lock. Failure is
 * fail-closed and diagnosed on stderr. Never unlink the file at release. */
bool host_instance_lock(HostInstanceLock *, bool enabled);
void host_instance_unlock(HostInstanceLock *);
#ifdef _WIN32
/* Exclusive per-user recovery lease, shared across desktop sessions. */
void *host_instance_lock_files(void);
#endif

#endif
