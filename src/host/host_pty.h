#ifndef HOST_PTY_H
#define HOST_PTY_H

#include "feature_wire.h"
#include "host_services.h"
#include "mcp_server.h"
#include "send_queue.h"

#define HOST_PTY_INPUT_MAX MD_FEATURE_BYTE_WINDOW
#define HOST_PTY_OUTPUT_MAX (256u * 1024u)

#include "pty_launcher.h"

typedef struct {
    void (*changed)(void *); /* optional stream writer wake; no service lock held */
    void *data;
    /* Extra trusted NAME=value launch entries, borrowed; see HostPtyLaunch.
     * Shell executable and directory overrides come from the local policy. */
    const char *const *env;
    uint64_t (*now_ns)(void *); /* optional clock, tested via host_pty_wake */
} HostPtyConfig;

/* The host's locale settings (LANG and LC_*), validated, for HostPtyConfig.env.
 * Static and NULL-terminated; falls back to a UTF-8 LANG on POSIX. */
const char *const *host_pty_locale_env(void);

/* Optional at startup; HostServices owns a successfully attached instance. */
void host_pty_attach(HostServices *, const HostPtyConfig *cfg);
bool host_pty_ready(const HostPty *);
void host_pty_wake(HostPty *);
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
