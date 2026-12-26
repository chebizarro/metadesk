/*
 * metadesk — mcp_bridge.h
 * MCP ↔ MdSession lifecycle bridge.
 *
 * Ties MCP server initialization to MdSession creation, and wires up
 * all the MCP tools, resources, and a11y change notifications.
 * This is the main integration point for hosting an MCP agent session.
 */
#ifndef MD_MCP_BRIDGE_H
#define MD_MCP_BRIDGE_H

#include "desktop_access.h"
#include "mcp_server.h"
#include "mcp_tools.h"
#include "mcp_resources.h"
#include "mcp_stdio.h"
#include "mcp_http.h"
#include "agent.h"
#include "a11y.h"
#include "input.h"
#include "session.h"
#include <stdbool.h>

/* Version string — set by meson via -DMD_MCP_BRIDGE_VERSION=... */
#ifndef MD_MCP_BRIDGE_VERSION
#define MD_MCP_BRIDGE_VERSION "0.1.0"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MD_MCP_NOTIFY_COALESCE_MS
#define MD_MCP_NOTIFY_COALESCE_MS 50
#endif

/* Opaque bridge context */
typedef struct MdMcpBridge MdMcpBridge;

/* MCP defaults to compact without changing binary-session format values. */
typedef enum {
    MD_MCP_TREE_FORMAT_DEFAULT,
    MD_MCP_TREE_FORMAT_COMPACT,
    MD_MCP_TREE_FORMAT_JSON,
} MdMcpTreeFormat;

/* Configuration for creating an MCP bridge */
typedef struct {
    MdDesktopAccess *http_desktop; /* borrowed through bridge destruction */
    const MdMcpHostProviders *host_providers; /* borrowed */
    void *host_provider_context;
    uint32_t enabled_features, stdio_features; /* resolved startup policy */
    MdMcpLiveFeatures http_live_features;
    MdDesktopAccessStatus desktop_access; /* optional startup accessibility status */
    /* Shared a11y context, or NULL when the backend is unavailable: the
     * accessibility read/action tools and metadesk://ui-tree are then not
     * registered (absent from tools/list, "Unknown tool" on call), as for
     * action tools without input, and nothing supervises desktop liveness. */
    MdA11yCtx    *a11y;
    MdInput      *input;          /* shared input context (optional)    */
    MdMcpTreeFormat tree_format;  /* resource only; DEFAULT=compact, actions=JSON */
    /* 0 = MD_MCP_NOTIFY_COALESCE_MS; nonzero windows capped at 200 ms. */
    uint32_t      notify_coalesce_ms;
    bool          notify_sync;    /* explicit opt-out: deliver hints synchronously */
    uint32_t      settle_ms;      /* settle time after actions (0=default) */

    /* Transport: use one of these */
    int           stdio_in_fd;    /* stdio transport: read fd (-1 to skip) */
    int           stdio_out_fd;   /* stdio transport: write fd             */
    uint16_t      http_port;      /* HTTP+SSE transport (0 to skip)        */
    const char   *http_bind_addr; /* NULL for localhost only               */
    const char   *http_token_file;
    const char *const *http_public_urls;
    size_t        http_public_url_count;
    const char *const *http_allow_npubs;
    size_t        http_allow_npub_count;
    const char   *http_allow_file;
    /* Live NIP-98 grant source; see MdMcpHttpConfig.nip98_grant. */
    uint32_t    (*http_nip98_grant)(const char *pubkey_hex, void *userdata);
    void         *http_nip98_grant_userdata;
    /* Its change feed; see MdMcpHttpConfig.nip98_grant_watch. */
    int         (*http_nip98_grant_watch)(void *userdata, void (*on_change)(void *),
                                          void *on_change_ud);
    pthread_mutex_t *input_mu; /* optional, serializes shared native input */
    /* Optional supervised-stop hook, before waking the transport. It can
     * run on either supervisor thread; caller must serialize/idempotently
     * fence its services. Not invoked by destroy or on ordinary EOF. */
    void (*before_supervised_stop)(MdMcpServer *, void *);
    void *supervised_stop_userdata;
} MdMcpBridgeConfig;

/* Create the full MCP bridge: MdSession + MdMcpServer + tools + resources,
 * plus MdAgent and the a11y change subscription when a11y is set.
 *
 * This is the one-call setup for hosting an MCP agent connection.
 * Returns NULL on failure. */
MdMcpBridge *md_mcp_bridge_create(const MdMcpBridgeConfig *config);

/* Run the MCP bridge event loop (blocking).
 * Returns when the transport closes (EOF) or an error occurs.
 * Returns 0 on clean shutdown, -1 on error. */
int md_mcp_bridge_run(MdMcpBridge *bridge);

/* Host lifecycle: run with a dedicated SIGINT/SIGTERM sigwait thread and,
 * with an a11y context, accessibility-liveness supervision. Returns -1 on
 * desktop loss/error.
 * Caller MUST block SIGINT/SIGTERM before creating any threads (including
 * backend/bridge creation). All supervisor threads are joined before return;
 * caller still owns bridge destruction and borrowed a11y/input contexts. */
int md_mcp_bridge_run_supervised(MdMcpBridge *bridge);

/* Terminal admission/publication fence, without interrupting transport I/O. */
void md_mcp_bridge_fence(MdMcpBridge *bridge);

/* Signal the bridge to shut down (thread-safe). */
void md_mcp_bridge_shutdown(MdMcpBridge *bridge);

/* Get the session state. */
MdSessionState md_mcp_bridge_get_state(const MdMcpBridge *bridge);

/* Get the underlying MCP server (for sending notifications). */
MdMcpServer *md_mcp_bridge_get_server(const MdMcpBridge *bridge);
/* After ordered backend invalidation, notify HTTP observers off its lock. */
void md_mcp_bridge_refresh_tools(MdMcpBridge *bridge);

/* Destroy the bridge and all owned resources. */
void md_mcp_bridge_destroy(MdMcpBridge *bridge);

#ifdef __cplusplus
}
#endif

#endif /* MD_MCP_BRIDGE_H */
