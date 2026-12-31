/*
 * metadesk — mcp_server.h
 * MCP (Model Context Protocol) server core.
 *
 * Transport-agnostic: the server reads/writes JSON strings via callbacks.
 * Handles initialize handshake, method dispatch, tool/resource registration.
 */
#ifndef MD_MCP_SERVER_H
#define MD_MCP_SERVER_H

#include "jsonrpc.h"
#include "mcp_context.h"
#include <cjson/cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Forward declarations ────────────────────────────────────── */

typedef struct MdMcpServer MdMcpServer;

/* ── Transport write callback ────────────────────────────────── */

/* Called by the server to send a JSON string to the client.
 * `json` is a null-terminated string. `len` is its byte length.
 * Returns 0 on success, -1 on error. */
typedef int (*MdMcpWriteFn)(const char *json, size_t len, void *userdata);

/* ── Tool definition ─────────────────────────────────────────── */

/* Callback invoked when tools/call is received for this tool.
 * `arguments` is the parsed params.arguments object (may be NULL).
 * Must return a cJSON object representing the tool result content array,
 * or NULL on error (sets *is_error = true and *error_msg).
 * The returned cJSON is consumed by the server. */
typedef cJSON *(*MdMcpToolHandlerFn)(const cJSON *arguments,
                                     bool *is_error,
                                     char **error_msg,
                                     void *userdata);

typedef struct {
    const char         *name;         /* tool name, e.g. "metadesk_click" */
    const char         *description;  /* human/LLM-readable description   */
    cJSON              *input_schema; /* JSON Schema for arguments (owned) */
    MdMcpToolHandlerFn  handler;
    void               *userdata;
    /* MD_CAP_* bits (session.h) the caller must hold; 0 = none. A caller
     * lacking any of them does not see the tool in tools/list, and
     * tools/call returns isError naming the missing grant. */
    uint32_t            required_caps;
    void (*result_metadata)(cJSON *result, void *userdata);
    /* Optional alternative to handler, with request-local result metadata. */
    cJSON *(*read_handler)(const cJSON *, bool *, char **, void *, cJSON *);
    /* Opt in only if the handler synchronizes its own shared state. */
    bool concurrent;
    bool ordered_input; /* serialize input without holding dispatch_mu */
    /* Opt-in, exactly one known feature, and exactly one handler variant.
     * Argument keys are borrowed and ordered required-first. */
    uint32_t required_feature;
    const char *const *argument_keys;
    size_t required_arguments, argument_count;
    bool large_reply; /* reserves a shared off-dispatch serialization slot */
    bool parses_arguments; /* contextual handler strictly validates its own argument object */
    MdMcpOutcome (*contextual)(const MdMcpCaller *, const cJSON *, void *);
    /* Optional selector for a shared tool: required_feature is then a mask.
     * Return one supported feature, or zero for invalid arguments. */
    uint32_t (*select_feature)(const cJSON *, void *);
} MdMcpTool;

/* ── Caller capabilities ─────────────────────────────────────── */

/* Effective MD_CAP_* grant of the principal a message is dispatched for.
 * Host-local and operator-configured callers (stdio, bearer token, static
 * npub allowlist, unauthenticated loopback) hold every bit: only host
 * policy (--no-input, input readiness) restricts them. */
#define MD_MCP_CALLER_ALL_CAPS UINT32_MAX

/* ── Resource definition ─────────────────────────────────────── */

/* Callback invoked when resources/read is received for this resource.
 * Must return a cJSON array of content objects [{type, text/data, ...}].
 * The returned cJSON is consumed by the server. */
typedef cJSON *(*MdMcpResourceReadFn)(void *userdata);

typedef struct {
    const char          *uri;          /* e.g. "metadesk://ui-tree"      */
    const char          *name;         /* display name                    */
    const char          *description;  /* human-readable description      */
    const char          *mime_type;    /* e.g. "application/json"         */
    MdMcpResourceReadFn  read_handler;
    bool concurrent; /* resource handler synchronizes its own state */
    void                *userdata;
} MdMcpResource;

/* ── Server configuration ────────────────────────────────────── */

typedef struct {
    const char   *server_name;     /* e.g. "metadesk"              */
    const char   *server_version;  /* e.g. "0.1.0"                 */
    MdMcpWriteFn  write_fn;        /* transport write callback      */
    void         *write_userdata;
    const MdMcpContextConfig *contextual; /* copied configuration */
} MdMcpServerConfig;

/* ── Capacity limits ───────────────────────────────────────── */

#define MD_MCP_MAX_TOOLS       64
#define MD_MCP_MAX_RESOURCES   16
#define MD_MCP_MAX_SUBSCRIPTIONS 16

/* Maximum size of a single JSON-RPC message, a property of the
 * protocol — enforced by every transport (stdio aborts oversized
 * lines, HTTP answers 413). */
#define MD_MCP_MAX_MESSAGE_SIZE (1024 * 1024)

/* ── Server lifecycle ────────────────────────────────────────── */

MdMcpServer *md_mcp_server_create(const MdMcpServerConfig *config);
void         md_mcp_server_destroy(MdMcpServer *server);

/* ── Registration ────────────────────────────────────────────── */

/* Register a tool. The server copies the MdMcpTool struct but takes
 * ownership of input_schema. Returns 0 on success. */
int md_mcp_server_register_tool(MdMcpServer *server, const MdMcpTool *tool);

/* Unregister a tool by name. Deletes the owned input_schema for that tool.
 * Returns 0 if removed, -1 if not found or invalid. */
int md_mcp_server_unregister_tool(MdMcpServer *server, const char *name);

/* Register a resource. Returns 0 on success. */
int md_mcp_server_register_resource(MdMcpServer *server, const MdMcpResource *res);

/* ── Message handling ────────────────────────────────────────── */

/* Handle an incoming JSON message from the transport.
 * Parses, dispatches, and sends the response via the server's write_fn
 * (the out-of-band notification channel).
 * Returns 0 on success, -1 on error. */
int md_mcp_server_handle_message(MdMcpServer *server,
                                 const char *json, size_t len);

/* Handle an incoming JSON message with a per-request response sink.
 * Responses produced by this dispatch go to `sink` instead of the
 * server's write_fn; server-initiated notifications continue to use
 * write_fn. This is the correct channel for request/response transports
 * (HTTP). Binding is local to the calling thread and request.
 * Dispatch is serialized except for explicitly concurrent handlers. Nested dispatch on the
 * same server is unsupported (the dispatch mutex is non-recursive).
 * Returns 0 on success, -1 on error. */
int md_mcp_server_handle_message_with_sink(MdMcpServer *server,
                                           const char *json, size_t len,
                                           MdMcpWriteFn sink, void *sink_ud);

/* As md_mcp_server_handle_message_with_sink() (which dispatches with
 * MD_MCP_CALLER_ALL_CAPS), on behalf of a caller holding `caller_caps`.
 * Network transports pass each request's freshly authenticated grant, so
 * a grant change applies to the next request. */
int md_mcp_server_handle_message_as(MdMcpServer *server,
                                    const char *json, size_t len,
                                    MdMcpWriteFn sink, void *sink_ud,
                                    uint32_t caller_caps);

/* For handlers: the current request's caller_caps when called from the
 * thread dispatching it; 0 (no caller) otherwise. */
uint32_t md_mcp_server_caller_caps(MdMcpServer *server);
uint32_t md_mcp_server_caller_features(MdMcpServer *server);
MdMcpContext *md_mcp_server_context(MdMcpServer *server);
bool md_mcp_server_has_contextual(const MdMcpServer *server);
/* Registered tools, before any per-caller visibility filtering. */
int md_mcp_server_tool_count(const MdMcpServer *server);
uint64_t md_mcp_server_visible_tools(const MdMcpServer *server, const MdMcpCaller *caller);
int md_mcp_server_handle_caller(MdMcpServer *server, const char *json, size_t len,
                                MdMcpWriteFn sink, void *sink_ud,
                                MdMcpCaller caller, MdMcpReply *reply);

/* True when callers holding grants a and b see the same tools/list (each
 * registered tool's required_caps is satisfied by both or by neither). */
bool md_mcp_server_same_tools(const MdMcpServer *server, uint32_t a, uint32_t b);

/* ── Notifications ───────────────────────────────────────────── */

/* Send a resource-updated notification to the client.
 * Only sent if the client has subscribed to this URI. */
int md_mcp_server_notify_resource_updated(MdMcpServer *server,
                                          const char *uri);

/* Advertise capabilities.tools.listChanged in initialize (md-ht7). Set by a
 * transport, before serving, when it will send
 * notifications/tools/list_changed as a caller's grant changes. */
void md_mcp_server_set_tools_list_changed(MdMcpServer *server, bool enabled);

/* The notifications/tools/list_changed message (static; no allocation), for
 * a transport to deliver to exactly the callers whose tool set changed (it is
 * never broadcast via write_fn). NULL before initialized or once quiesced. */
const char *md_mcp_server_tools_list_changed(MdMcpServer *server);

/* Permanently reject new notifications; does not drain an already copied
 * sink. Drain callback producers before destroying their transport. */
void md_mcp_server_quiesce(MdMcpServer *server);
/* Terminal admission/publication fence; does not wait for in-flight dispatch
 * or a sink already copied by a producer. The transport owner drains those. */
void md_mcp_server_fence(MdMcpServer *server);

/* ── State query ─────────────────────────────────────────────── */

bool md_mcp_server_is_initialized(const MdMcpServer *server);

/* Update the server transport write callback. Intended for transports that
 * must be created after the server/bridge exists (for example HTTP).
 * NULL detaches the sink; like quiesce, this does not drain copied sinks. */
int md_mcp_server_set_write_fn(MdMcpServer *server,
                               MdMcpWriteFn write_fn,
                               void *write_userdata);

#ifdef __cplusplus
}
#endif

#endif /* MD_MCP_SERVER_H */
