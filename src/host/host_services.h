#ifndef HOST_SERVICES_H
#define HOST_SERVICES_H

#include "capability_policy.h"
#include "capture_owner.h"
#include "instance_lock.h"
#include "host_access.h"
#include "feature_wire.h"
#include "mcp_context.h"

#include <stdatomic.h>
#include <string.h>

typedef struct {
    void *instance;
    void (*invalidate)(void *);
    void (*wake)(void *);
    void (*stop)(void *);
    void (*destroy)(void *);
    /* Optional service-owned status ID. Return the viewer wire ID, or zero. */
    bool (*stop_operation)(void *, uint64_t, uint64_t *wire_id);
} HostServiceSlot;

typedef struct HostFiles HostFiles;
typedef enum {
    HOST_FEATURE_DISABLED, HOST_FEATURE_NEEDS_INTERACTION,
    HOST_FEATURE_READY, HOST_FEATURE_FAILED, HOST_FEATURE_DEGRADED
} HostFeatureState;
typedef enum { HOST_FEATURE_STREAM, HOST_FEATURE_HTTP, HOST_FEATURE_STDIO } HostFeatureTransport;
typedef enum { HOST_FEATURE_OUT, HOST_FEATURE_IN, HOST_FEATURE_DUPLEX } HostFeatureDirection;
enum { HOST_PTY_SESSION_LIMIT = 2, HOST_FEATURE_ACTIVITY_LIMIT = 32 + HOST_PTY_SESSION_LIMIT };
/* Authenticated operation owner for the trusted local status snapshot only.
 * Never log it: audit records stay metadata-only. */
typedef struct {
    const char *kind;     /* static class: viewer, local, live_nip98, ... */
    char peer[65];        /* viewer or HTTP principal pubkey (hex), else empty */
    uint64_t connection;  /* stdio connection instance, else zero */
} HostFeatureOwner;

/* 16 contextual leases + 16 stream operations + independent PTY slots. */
typedef struct {
    uint32_t feature;
    uint64_t id, generation;
    HostFeatureTransport transport;
    HostFeatureOwner owner;
    HostFeatureDirection direction;
} HostFeatureActivity;

/* Host-owned. Adapters borrow it, never attach services to a connection. */
typedef struct {
    const MdCapabilityPolicy *policy;
    HostCaptureOwner *capture;
    HostServiceSlot computer, screenshot, audio, files, pty;
    bool computer_opt_in;
    struct LocalComputerPlatform *local_computer; /* borrowed; standalone stdio only */
    atomic_uint_fast64_t generation;
    atomic_bool fenced;
    atomic_uint disarmed;
    pthread_mutex_t status_mu, stop_mu;
    HostFeatureState status[MD_FEATURE_COUNT];
    uint32_t armed, files_stream_armed;
    unsigned files_lost[2]; /* read/write masks of policy root indices */
    bool shell_group_only;
    HostFeatureActivity operations[HOST_FEATURE_ACTIVITY_LIMIT];
    MdHostAccess *access;
    MdMcpContext *mcp;
    MdMcpHostProviders mcp_providers;
    void *stream_data;
    /* Whole-shell Stop also publishes disarm under the viewer writer lock. */
    bool (*stream_stop)(void *, uint32_t, uint64_t);
    void *capture_stop_data;
    void (*capture_stop)(void *);
} HostServices;

/* Form these keys from authenticated transport state, never tool arguments.
 * A viewer's binding and the stdio connection are instances, not accounts.
 * An HTTP request ID is not part of the HTTP operation owner. */
typedef enum { HOST_OWNER_VIEWER, HOST_OWNER_HTTP, HOST_OWNER_STDIO } HostOwnerKind;
typedef struct {
    HostOwnerKind kind;
    uint64_t generation;
    MdMcpContext *mcp_context; /* identity only; never dereferenced */
    uint32_t mcp_caps;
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
void host_services_shell_group_only(HostServices *);
void host_services_bind_status(HostServices *, MdHostAccess *);
void host_services_set_mcp(HostServices *, MdMcpContext *);
void host_services_status_set(HostServices *, uint32_t feature, HostFeatureState);
void host_services_status_arm(HostServices *, uint32_t feature);
void host_services_availability(HostServices *, uint32_t grants,
                                uint8_t wire[MD_FEATURE_AVAILABILITY_V1_SIZE]);
void host_services_op_started(HostServices *, uint32_t feature, uint64_t id, uint64_t generation,
                              const HostFeatureOwner *, HostFeatureTransport, HostFeatureDirection);
void host_services_op_finished(HostServices *, uint32_t feature, uint64_t id, uint64_t generation);
/* Owner from an authenticated MCP caller: class plus pubkey or stdio connection. */
HostFeatureOwner host_feature_owner_mcp(const MdMcpCaller *);
HostFeatureOwner host_feature_owner_viewer(const char *peer);
void host_services_mcp_operation(void *, uint32_t, uint64_t, const MdMcpCaller *, bool);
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
