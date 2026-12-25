#ifndef HOST_SERVICES_H
#define HOST_SERVICES_H

#include "capability_policy.h"
#include "capture_owner.h"

#include <stdatomic.h>

typedef struct {
    void *instance;
    void (*invalidate)(void *);
    void (*wake)(void *);
    void (*stop)(void *);
    void (*destroy)(void *);
} HostServiceSlot;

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

bool host_services_init(HostServices *, const MdCapabilityPolicy *);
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
