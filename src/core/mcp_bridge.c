/*
 * metadesk — mcp_bridge.c
 * MCP ↔ MdSession lifecycle bridge implementation.
 *
 * Creates and owns: MdSession, MdAgent, MdMcpServer, MdMcpStdio.
 * Registers tools, resources, and a11y change notifications.
 */
#include "mcp_bridge.h"
#define MD_LOG_TAG "mcp-bridge"
#include "log.h"
#include "md_time.h"
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#ifdef _WIN32
#include "md_interrupt.h"
#include <rpc.h>
#else
#include <uuid/uuid.h>
#endif
#include <signal.h>
#include <time.h>

struct MdMcpBridge {
    MdSession          session;
    MdAgent           *agent;
    MdA11ySnapshot    *snapshot;
    MdMcpServer       *server;
    MdMcpStdio        *stdio_ctx;
    MdMcpHttp         *http_ctx;

    /* Contexts for tool/resource handlers (must outlive server) */
    MdMcpToolCtx       tool_ctx;
    MdMcpResourceCtx   resource_ctx;

    /* Borrowed references */
    MdA11yCtx         *a11y;
    MdInput           *input;
    void (*before_supervised_stop)(MdMcpServer *, void *);
    void *supervised_stop_userdata;

    /* True while bridge_a11y_change_cb is registered on a11y with
     * this bridge as userdata; destroy must detach it first. */
    bool               a11y_subscribed;
    /* Serialize notifier installation with hints already arriving after subscribe. */
    pthread_mutex_t    notify_mu;
};

static void bridge_a11y_change_cb(const MdA11yDelta *deltas, int count, void *userdata)
{
    MdMcpBridge *b = userdata;
    pthread_mutex_lock(&b->notify_mu);
    md_mcp_a11y_change_cb(deltas, count, &b->resource_ctx);
    pthread_mutex_unlock(&b->notify_mu);
}

static MdDesktopAccessStatus bridge_http_desktop_status(void *opaque) {
    MdMcpBridge *bridge = opaque;
    return md_mcp_http_desktop_status(bridge->http_ctx);
}

/* ── Lifecycle ───────────────────────────────────────────────── */

MdMcpBridge *md_mcp_bridge_create(const MdMcpBridgeConfig *config)
{
    /* a11y and input are optional (see mcp_bridge.h) */
    if (!config) return NULL;

    MdMcpBridge *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    if (pthread_mutex_init(&b->notify_mu, NULL) != 0) {
        free(b);
        return NULL;
    }

    MdTreeFormat tree_format = config->tree_format == MD_MCP_TREE_FORMAT_JSON
        ? MD_TREE_FORMAT_JSON : MD_TREE_FORMAT_COMPACT;

    b->a11y = config->a11y;
    b->input = config->input;
    b->before_supervised_stop = config->before_supervised_stop;
    b->supervised_stop_userdata = config->supervised_stop_userdata;
    if (config->a11y && !(b->snapshot = md_a11y_snapshot_create(config->a11y)))
        goto fail;

    /* Pixel input is independent of accessibility when explicitly armed. */
    md_session_init(&b->session);
    b->session.capabilities = MD_CAP_AGENT;
    if ((config->a11y || (config->host_providers && config->host_providers->computer)) &&
        md_input_is_ready(config->input))
        b->session.capabilities |= MD_CAP_INPUT;
    b->session.state = MD_SESSION_NEGOTIATING;

    /* Generate session ID */
#ifdef _WIN32
    UUID uuid;
    RPC_CSTR uuid_text = NULL;
    RPC_STATUS uuid_status = UuidCreate(&uuid);
    if ((uuid_status != RPC_S_OK && uuid_status != RPC_S_UUID_LOCAL_ONLY) ||
        UuidToStringA(&uuid, &uuid_text) != RPC_S_OK) goto fail;
    memcpy(b->session.session_id, uuid_text, sizeof(b->session.session_id));
    RpcStringFreeA(&uuid_text);
#else
    uuid_t uuid;
    uuid_generate(uuid);
    uuid_unparse_lower(uuid, b->session.session_id);
#endif

    /* 2. Create the accessibility action agent */
    MdAgentConfig agent_cfg = {
        .a11y = config->a11y,
        .input = config->input,
        .input_mu = config->input_mu,
        /* Action results are always JSON, including full-tree fallbacks. */
        .tree_format = MD_TREE_FORMAT_JSON,
        .settle_ms = config->settle_ms > 0 ? config->settle_ms
                                            : MD_AGENT_DEFAULT_SETTLE_MS,
    };
    if (config->a11y && !(b->agent = md_agent_create(&agent_cfg)))
        goto fail;

    /* 3. Create MCP server. The notification write_fn is wired once a
     * transport exists (steps 7/8) — the transport needs the server
     * first, so it cannot be supplied here. */
    MdMcpContextConfig contextual = {
        .enabled = config->enabled_features, .stdio = config->stdio_features,
        .providers = config->host_providers, .provider_context = config->host_provider_context,
        .live_features = config->http_live_features, .live_data = config->http_nip98_grant_userdata,
    };
    MdMcpServerConfig srv_cfg = {
        .contextual = contextual.enabled && contextual.providers ? &contextual : NULL,
        .server_name = "metadesk",
        .server_version = MD_MCP_BRIDGE_VERSION,
    };
    b->server = md_mcp_server_create(&srv_cfg);
    if (!b->server)
        goto fail;

    /* 4. Register tools; accessibility tools need the tree. */
    b->tool_ctx.agent = b->agent;
    b->tool_ctx.input = config->input;
    b->tool_ctx.snapshot = b->snapshot;
    b->tool_ctx.desktop_access = config->desktop_access;
    b->tool_ctx.host_providers = config->host_providers;
    b->tool_ctx.host_provider_context = config->host_provider_context;
    if ((config->a11y && md_mcp_register_tools(b->server, &b->tool_ctx) != 0) ||
        md_mcp_register_screenshot_tools(b->server, &b->tool_ctx) != 0 ||
        md_mcp_register_computer(b->server, &b->tool_ctx) != 0)
        goto fail;

    /* 5. Register resources */
    b->resource_ctx.snapshot = b->snapshot;
    b->resource_ctx.server = b->server;
    b->resource_ctx.session = &b->session;
    b->resource_ctx.agent = b->agent;
    b->resource_ctx.tree_format = tree_format;
    if ((config->a11y ? md_mcp_register_resources(b->server, &b->resource_ctx)
                      : md_mcp_register_session_info(b->server, &b->resource_ctx)) != 0)
        goto fail;

    /* 6. Subscribe to a11y changes for ui-tree notifications */
    int subscribed = config->a11y
        ? md_a11y_subscribe_changes(config->a11y, bridge_a11y_change_cb, b) : 0;
    if (subscribed < 0) {
        MD_LOG_W("accessibility change subscription failed; refreshing on every read");
        md_a11y_snapshot_set_caching(b->snapshot, false);
    } else if (config->a11y) {
        b->a11y_subscribed = true;
        if (!config->notify_sync) {
            uint32_t quiet_ms = config->notify_coalesce_ms
                ? config->notify_coalesce_ms : MD_MCP_NOTIFY_COALESCE_MS;
            pthread_mutex_lock(&b->notify_mu);
            b->resource_ctx.notifier = md_mcp_notify_coalescer_create(b->server, quiet_ms);
            pthread_mutex_unlock(&b->notify_mu);
            if (!b->resource_ctx.notifier)
                MD_LOG_W("notification coalescer unavailable; notifying synchronously");
        }
    }

    /* 7. Create stdio transport if requested */
    if (config->stdio_in_fd >= 0) {
        b->stdio_ctx = md_mcp_stdio_create(b->server,
                                            config->stdio_in_fd,
                                            config->stdio_out_fd);
        if (!b->stdio_ctx)
            goto fail;
        /* stdio responses use per-request sinks; the server write_fn is
         * the notification channel writing to this transport. */
        md_mcp_server_set_write_fn(b->server, md_mcp_stdio_write, b->stdio_ctx);
    }

    /* 8. Create HTTP+SSE transport if requested */
    if (config->http_port > 0) {
        MdMcpHttpConfig http_cfg = {
            .desktop = config->http_desktop,
            .server = b->server,
            .bind_addr = config->http_bind_addr,
            .port = config->http_port,
            .token_file = config->http_token_file,
            .public_urls = config->http_public_urls,
            .public_url_count = config->http_public_url_count,
            .allow_npubs = config->http_allow_npubs,
            .allow_npub_count = config->http_allow_npub_count,
            .allow_file = config->http_allow_file,
            .nip98_grant = config->http_nip98_grant,
            .nip98_grant_userdata = config->http_nip98_grant_userdata,
            .nip98_grant_watch = config->http_nip98_grant_watch,
        };
        b->http_ctx = md_mcp_http_create(&http_cfg);
        if (!b->http_ctx)
            goto fail;
        if (config->http_desktop) {
            b->tool_ctx.desktop_status = bridge_http_desktop_status;
            b->tool_ctx.desktop_data = b;
        }
        /* HTTP responses use per-request sinks; the server write_fn is
         * the notification (SSE) channel. */
        md_mcp_server_set_write_fn(b->server, md_mcp_http_write, b->http_ctx);
    }

    /* 9. Activate session */
    md_session_activate(&b->session);

    return b;

fail:
    /* destroy also quiesces a partially constructed server before draining. */
    md_mcp_bridge_destroy(b);
    return NULL;
}

int md_mcp_bridge_run(MdMcpBridge *bridge)
{
    if (!bridge) return -1;

    if (bridge->stdio_ctx)
        return md_mcp_stdio_run(bridge->stdio_ctx);
    if (bridge->http_ctx)
        return md_mcp_http_run(bridge->http_ctx);

    /* No transport configured */
    return -1;
}

typedef struct {
    MdMcpBridge *bridge;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    bool desktop_lost;
#ifdef _WIN32
    HANDLE stopped, interrupt;
#endif
} McpLifecycle;

static void bridge_supervised_stop(MdMcpBridge *bridge) {
    if (bridge->before_supervised_stop) {
        md_mcp_bridge_fence(bridge);
        bridge->before_supervised_stop(bridge->server, bridge->supervised_stop_userdata);
    }
    md_mcp_bridge_shutdown(bridge);
}

static void *bridge_signal_wait(void *userdata)
{
    McpLifecycle *life = userdata;
#ifdef _WIN32
    HANDLE events[] = {life->stopped, life->interrupt};
    if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
        bridge_supervised_stop(life->bridge);
#else
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGHUP);
    int sig;
    if (sigwait(&signals, &sig) == 0)
        bridge_supervised_stop(life->bridge);
#endif
    return NULL;
}

static void *bridge_watch_desktop(void *userdata)
{
    McpLifecycle *life = userdata;
    pthread_mutex_lock(&life->mu);
    while (!life->done) {
        if (!md_a11y_is_connected(life->bridge->a11y)) {
            life->desktop_lost = true;
            pthread_mutex_unlock(&life->mu);
            MD_LOG_E("accessibility backend disconnected");
            bridge_supervised_stop(life->bridge);
            return NULL;
        }
        md_cond_timedwait_until(&life->cv, &life->mu,
                                md_monotonic_ns() + 100 * 1000000ULL);
    }
    pthread_mutex_unlock(&life->mu);
    return NULL;
}

int md_mcp_bridge_run_supervised(MdMcpBridge *bridge)
{
    if (!bridge) return -1;
    McpLifecycle life = { .bridge = bridge };
    if (pthread_mutex_init(&life.mu, NULL) != 0) return -1;
    if (md_cond_init_monotonic(&life.cv) != 0) {
        pthread_mutex_destroy(&life.mu);
        return -1;
    }
#ifdef _WIN32
    life.interrupt = md_win_interrupt_event();
    life.stopped = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!life.interrupt || !life.stopped) {
        if (life.stopped) CloseHandle(life.stopped);
        pthread_cond_destroy(&life.cv);
        pthread_mutex_destroy(&life.mu);
        return -1;
    }
#endif
    int rc = -1;
    pthread_t signal_thread, desktop_thread;
    bool signal_started = pthread_create(&signal_thread, NULL, bridge_signal_wait, &life) == 0;
    /* Without accessibility there is no desktop liveness to supervise. */
    bool supervise_desktop = bridge->a11y != NULL;
    bool desktop_started = signal_started && supervise_desktop &&
        pthread_create(&desktop_thread, NULL, bridge_watch_desktop, &life) == 0;
    if (signal_started && (desktop_started || !supervise_desktop)) {
        rc = md_mcp_bridge_run(bridge);
    } else {
        MD_LOG_E("failed to start lifecycle threads");
        bridge_supervised_stop(bridge);
    }
    pthread_mutex_lock(&life.mu);
    life.done = true;
    pthread_cond_signal(&life.cv);
    pthread_mutex_unlock(&life.mu);
    if (desktop_started)
        pthread_join(desktop_thread, NULL);
    /* Also catch a disconnect coincident with transport EOF. */
    if (life.desktop_lost || (supervise_desktop && !md_a11y_is_connected(bridge->a11y)))
        rc = -1;
    if (signal_started) {
        /* Wake a still-waiting sigwait on normal EOF. Bridge stays alive
         * until both lifecycle threads are joined. */
#ifdef _WIN32
        SetEvent(life.stopped);
#else
        pthread_kill(signal_thread, SIGTERM);
#endif
        pthread_join(signal_thread, NULL);
    }
#ifdef _WIN32
    CloseHandle(life.stopped);
#endif
    pthread_cond_destroy(&life.cv);
    pthread_mutex_destroy(&life.mu);
    return rc;
}

void md_mcp_bridge_fence(MdMcpBridge *bridge)
{
    if (!bridge) return;
    md_mcp_server_fence(bridge->server);
    md_mcp_stdio_fence(bridge->stdio_ctx);
    md_mcp_http_fence(bridge->http_ctx);
}

void md_mcp_bridge_shutdown(MdMcpBridge *bridge)
{
    if (!bridge) return;
    md_mcp_context_stop(md_mcp_server_context(bridge->server));
    if (bridge->stdio_ctx)
        md_mcp_stdio_shutdown(bridge->stdio_ctx);
    if (bridge->http_ctx)
        md_mcp_http_shutdown(bridge->http_ctx);
}

void md_mcp_bridge_refresh_tools(MdMcpBridge *bridge)
{
    if (bridge) md_mcp_http_refresh_tools(bridge->http_ctx);
}

MdSessionState md_mcp_bridge_get_state(const MdMcpBridge *bridge)
{
    return bridge ? bridge->session.state : MD_SESSION_IDLE;
}

MdMcpServer *md_mcp_bridge_get_server(const MdMcpBridge *bridge)
{
    return bridge ? bridge->server : NULL;
}

void md_mcp_bridge_destroy(MdMcpBridge *bridge)
{
    if (!bridge) return;

    /* Stop new notifications before draining the callback. Transport work
     * is bounded by one write timeout (the entire SSE broadcast), plus any
     * in-flight dispatch using the serialized output. This does not impose
     * a deadline on tool execution itself. Keep callback dependencies alive. */
    md_mcp_server_quiesce(bridge->server);
    if (bridge->a11y_subscribed) {
        md_a11y_unsubscribe_changes(bridge->a11y);
        bridge->a11y_subscribed = false;
    }

    md_mcp_notify_coalescer_destroy(bridge->resource_ctx.notifier);
    bridge->resource_ctx.notifier = NULL;

    md_session_disconnect(&bridge->session);

    if (bridge->stdio_ctx)
        md_mcp_stdio_destroy(bridge->stdio_ctx);
    if (bridge->http_ctx)
        md_mcp_http_destroy(bridge->http_ctx);

    /* Join contextual workers before releasing borrowed tool dependencies. */
    md_mcp_server_destroy(bridge->server);
    md_mcp_tools_cleanup(&bridge->tool_ctx);
    if (bridge->agent)
        md_agent_destroy(bridge->agent);
    md_a11y_snapshot_destroy(bridge->snapshot);

    pthread_mutex_destroy(&bridge->notify_mu);
    free(bridge);
}
