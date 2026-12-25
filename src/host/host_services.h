#ifndef HOST_SERVICES_H
#define HOST_SERVICES_H

#include "capability_policy.h"
#include "capture_owner.h"
#include "instance_lock.h"

#include <stdatomic.h>
#include <string.h>

typedef struct {
    void *instance;
    void (*invalidate)(void *);
    void (*wake)(void *);
    void (*stop)(void *);
    void (*destroy)(void *);
} HostServiceSlot;

typedef struct HostFiles HostFiles;

/* Host-owned. Adapters borrow it, never attach services to a connection. */
typedef struct {
    const MdCapabilityPolicy *policy;
    HostCaptureOwner *capture;
    HostServiceSlot screenshot, audio, files, pty;
    atomic_uint_fast64_t generation;
    atomic_bool fenced;
} HostServices;

/* Form these keys from authenticated transport state, never tool arguments.
 * A viewer's binding and the stdio connection are instances, not accounts.
 * An HTTP request ID is not part of the HTTP operation owner. */
typedef enum { HOST_OWNER_VIEWER, HOST_OWNER_HTTP, HOST_OWNER_STDIO } HostOwnerKind;
typedef struct {
    HostOwnerKind kind;
    uint64_t generation;
    union {
        struct { char session[64], peer[65]; } viewer;
        char http_peer[65];
        uint64_t stdio_connection;
    } id;
} HostOperationOwner;

static inline bool host_operation_owner_matches(const HostOperationOwner *a,
                                                const HostOperationOwner *b) {
    if (a->kind != b->kind || a->generation != b->generation) return false;
    switch (a->kind) {
    case HOST_OWNER_VIEWER:
        return a->id.viewer.session[0] && a->id.viewer.peer[0] &&
            !strcmp(a->id.viewer.session, b->id.viewer.session) &&
            !strcmp(a->id.viewer.peer, b->id.viewer.peer);
    case HOST_OWNER_HTTP:
        return a->id.http_peer[0] && !strcmp(a->id.http_peer, b->id.http_peer);
    case HOST_OWNER_STDIO:
        return a->id.stdio_connection && a->id.stdio_connection == b->id.stdio_connection;
    }
    return false;
}

bool host_services_init(HostServices *, const MdCapabilityPolicy *);
void host_services_start_files(HostServices *, const HostInstanceLock *);
HostFiles *host_services_files(const HostServices *);
bool host_services_same_owner(const HostServices *, const HostOperationOwner *,
                              const HostOperationOwner *);
bool host_services_pin_source(const HostServices *, bool capture_allowed);
/* Host thread: fence transports and services, invalidate, wake, stop/cancel,
 * drain transports, then destroy. Hooks must not wait for transport I/O. */
void host_services_fence(HostServices *);
void host_services_invalidate(HostServices *);
void host_services_wake(HostServices *);
void host_services_stop(HostServices *);
void host_services_destroy(HostServices *);

#endif
