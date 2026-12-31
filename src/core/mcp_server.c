/*
 * metadesk — mcp_server.c
 * MCP server core — method routing, capability handshake, tool/resource dispatch.
 */
#include "mcp_server.h"
#include "mcp_resources.h"
#include "session.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include "log.h"
#define MD_LOG_TAG "mcp"

/* ── MCP protocol version ────────────────────────────────────── */

#define MCP_PROTOCOL_VERSION "2025-03-26"

/* ── Server struct ───────────────────────────────────────────── */

typedef enum {
    MD_MCP_INIT_STATE_NEW = 0,
    MD_MCP_INIT_STATE_RESPONDED = 1,
    MD_MCP_INIT_STATE_INITIALIZED = 2,
} MdMcpInitState;

struct MdMcpServer {
    /* Config */
    char            *server_name;
    char            *server_version;
    MdMcpWriteFn     write_fn;
    void            *write_userdata;

    /* State */
    _Atomic int      init_state;
    pthread_mutex_t  sub_mu;   /* protects subscriptions only */
    /* Keep the handshake, reply writes and non-opted-in handlers serialized:
     * legacy/provider callbacks without a concurrency contract rely on it.
     * Contextual handle and lease state belongs to MdMcpContext.mu instead. */
    pthread_mutex_t  dispatch_mu;
    pthread_mutex_t  input_mu;    /* ordered input; never acquired under dispatch_mu */
    pthread_mutex_t  sink_mu;     /* default sink and publication fences */
    bool            fenced;      /* protected by sink_mu */
    bool            quiesced;    /* protected by sink_mu */
    atomic_bool     tools_list_changed; /* advertise tools.listChanged */
    MdMcpContext    *context;

    /* Registered tools */
    MdMcpTool        tools[MD_MCP_MAX_TOOLS];
    int              tool_count;

    /* Registered resources */
    MdMcpResource    resources[MD_MCP_MAX_RESOURCES];
    int              resource_count;

    /* Resource subscriptions (URIs the client has subscribed to) */
    char            *subscriptions[MD_MCP_MAX_SUBSCRIPTIONS];
    int              subscription_count;
};

/* Borrowed only on the dispatching thread, never published to workers. */
typedef struct {
    MdMcpServer *server;
    MdMcpWriteFn sink;
    void *userdata;
    uint32_t caps, features;
} RequestBinding;

static _Thread_local const RequestBinding *request_binding;

/* ── Helpers ─────────────────────────────────────────────────── */

static int send_json(MdMcpServer *s, char *json)
{
    if (!json) return -1;
    pthread_mutex_lock(&s->sink_mu);
    const RequestBinding *b = request_binding;
    bool own_sink = b && b->server == s && b->sink;
    MdMcpWriteFn fn = s->fenced ? NULL : (own_sink ? b->sink : s->write_fn);
    void *ud = own_sink ? b->userdata : s->write_userdata;
    pthread_mutex_unlock(&s->sink_mu);
    if (!fn) { free(json); return -1; }  /* no transport wired yet: drop */
    int rc = fn(json, strlen(json), ud);
    free(json);
    return rc;
}

static int send_error(MdMcpServer *s, const MdJsonRpcId *id,
                      int code, const char *message)
{
    return send_json(s, md_jsonrpc_make_error_simple(id, code, message));
}

/* ── Method handlers ─────────────────────────────────────────── */

static int handle_initialize(MdMcpServer *s, const MdJsonRpcId *id,
                             const cJSON *params)
{
    /* Validate client protocolVersion if provided */
    if (params && cJSON_IsObject(params)) {
        cJSON *pv = cJSON_GetObjectItemCaseSensitive(params, "protocolVersion");
        if (cJSON_IsString(pv)) {
            /* MCP spec: server should check compatibility */
            if (strcmp(pv->valuestring, MCP_PROTOCOL_VERSION) != 0) {
                MD_LOG_I("client protocol version '%s' (server supports '%s')", pv->valuestring, MCP_PROTOCOL_VERSION);
                /* Continue anyway — respond with our version per spec */
            }
        }

        /* Log client info */
        cJSON *ci = cJSON_GetObjectItemCaseSensitive(params, "clientInfo");
        if (ci && cJSON_IsObject(ci)) {
            cJSON *name = cJSON_GetObjectItemCaseSensitive(ci, "name");
            cJSON *ver = cJSON_GetObjectItemCaseSensitive(ci, "version");
            MD_LOG_I("client=%s/%s", cJSON_IsString(name) ? name->valuestring : "unknown", cJSON_IsString(ver)  ? ver->valuestring  : "?");
        }
    }

    cJSON *result = cJSON_CreateObject();

    cJSON_AddStringToObject(result, "protocolVersion", MCP_PROTOCOL_VERSION);

    /* Server info */
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "name", s->server_name);
    cJSON_AddStringToObject(info, "version", s->server_version);
    cJSON_AddItemToObject(result, "serverInfo", info);

    /* Capabilities */
    cJSON *caps = cJSON_CreateObject();
    if (s->tool_count > 0) {
        cJSON *tool_caps = cJSON_CreateObject();
        if (atomic_load(&s->tools_list_changed))
            cJSON_AddBoolToObject(tool_caps, "listChanged", true);
        cJSON_AddItemToObject(caps, "tools", tool_caps);
    }
    if (s->resource_count > 0) {
        cJSON *res_caps = cJSON_CreateObject();
        cJSON_AddBoolToObject(res_caps, "subscribe", true);
        cJSON_AddItemToObject(caps, "resources", res_caps);
    }
    cJSON_AddItemToObject(result, "capabilities", caps);

    int rc = send_json(s, md_jsonrpc_make_response(id, result));
    if (rc == 0 && atomic_load(&s->init_state) != MD_MCP_INIT_STATE_INITIALIZED)
        atomic_store(&s->init_state, MD_MCP_INIT_STATE_RESPONDED);
    return rc;
}

static int handle_initialized(MdMcpServer *s)
{
    /* "initialized" is valid only after we have replied to initialize. */
    int state = atomic_load(&s->init_state);
    if (state == MD_MCP_INIT_STATE_RESPONDED ||
        state == MD_MCP_INIT_STATE_INITIALIZED) {
        atomic_store(&s->init_state, MD_MCP_INIT_STATE_INITIALIZED);
        return 0;
    }

    MD_LOG_I("ignoring initialized notification before initialize");
    return -1;
}

static int handle_ping(MdMcpServer *s, const MdJsonRpcId *id)
{
    return send_json(s, md_jsonrpc_make_response(id, cJSON_CreateObject()));
}

static bool tool_eligible(const MdMcpTool *tool, const MdMcpCaller *caller)
{
    return !(tool->required_caps & ~caller->caps) &&
        (!tool->contextual || ((caller->caps & MD_CAP_AGENT) &&
         (caller->provenance == MD_MCP_STDIO || caller->provenance == MD_MCP_LIVE_NIP98) &&
         (caller->features & tool->required_feature)));
}

uint64_t md_mcp_server_visible_tools(const MdMcpServer *s, const MdMcpCaller *caller)
{
    uint64_t mask = 0;
    for (int i = 0; i < s->tool_count; ++i)
        if (tool_eligible(&s->tools[i], caller)) mask |= UINT64_C(1) << i;
    return mask;
}

static int handle_tools_list(MdMcpServer *s, const MdJsonRpcId *id,
                             const MdMcpCaller *caller)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *tools = cJSON_CreateArray();

    for (int i = 0; i < s->tool_count; i++) {
        if (!tool_eligible(&s->tools[i], caller))
            continue;  /* not this principal's tool surface */
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "name", s->tools[i].name);
        if (s->tools[i].description)
            cJSON_AddStringToObject(tool, "description", s->tools[i].description);
        if (s->tools[i].input_schema)
            cJSON_AddItemToObject(tool, "inputSchema",
                                  cJSON_Duplicate(s->tools[i].input_schema, true));
        cJSON_AddItemToArray(tools, tool);
    }
    cJSON_AddItemToObject(result, "tools", tools);

    return send_json(s, md_jsonrpc_make_response(id, result));
}

/* isError result naming each grant the caller lacks. */
static cJSON *missing_grant_result(const char *tool, uint32_t missing)
{
    const char *names[8];
    int n = md_caps_to_strings(missing, names, (int)(sizeof(names) / sizeof(names[0])));
    char grants[64] = "";
    for (int i = 0; i < n; i++) {
        size_t used = strlen(grants);
        snprintf(grants + used, sizeof(grants) - used, "%s'%s'", i ? ", " : "", names[i]);
    }
    char text[256];
    snprintf(text, sizeof(text),
             "Error: tool '%s' requires the %s grant, which this MCP principal lacks",
             tool, n > 0 ? grants : "(unknown)");
    cJSON *result = cJSON_CreateObject();
    cJSON *content = cJSON_AddArrayToObject(result, "content");
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text);
    cJSON_AddItemToArray(content, item);
    cJSON_AddBoolToObject(result, "isError", true);
    return result;
}

static int handle_tools_call(MdMcpServer *s, const MdJsonRpcId *id,
                             const cJSON *params, const MdMcpCaller *caller,
                             MdMcpReply *reply, bool ambiguous_strings)
{
    if (!params) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS, "Missing params");
    }

    cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
    if (!cJSON_IsString(name)) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS,
                          "Missing or invalid 'name' in params");
    }

    /* Find the tool */
    MdMcpTool *tool = NULL;
    for (int i = 0; i < s->tool_count; i++) {
        if (strcmp(s->tools[i].name, name->valuestring) == 0) {
            tool = &s->tools[i];
            break;
        }
    }
    if (!tool) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS,
                          "Unknown tool");
    }

    /* Clients may call tools they were not listed: refuse before the
     * handler runs, as a tool error rather than a protocol error. */
    if (tool->contextual) {
        MdMcpCaller bound = *caller;
        bound.required_caps = tool->required_caps | MD_CAP_AGENT;
        bound.required_feature = tool->required_feature;
        MdMcpOutcome outcome = { .code = MD_MCP_DENIED };
        if (tool_eligible(tool, caller)) {
            static const char *const keys[] = {"name", "arguments", "_meta"};
            const cJSON *arguments = cJSON_GetObjectItemCaseSensitive(params, "arguments");
            if (ambiguous_strings || !md_mcp_args_exact(params, keys, 2, 3) ||
                (tool->parses_arguments ? !cJSON_IsObject(arguments) :
                 !md_mcp_args_exact(arguments, tool->argument_keys,
                                    tool->required_arguments, tool->argument_count)))
                outcome.code = MD_MCP_INVALID_ARGS;
            else if (id->type != MD_JSONRPC_ID_NONE) {
                uint32_t feature = tool->select_feature ? tool->select_feature(arguments, tool->userdata)
                                                        : tool->required_feature;
                if (!feature || (feature & (feature - 1)) || !(feature & tool->required_feature)) {
                    outcome.code = MD_MCP_INVALID_ARGS;
                } else {
                    bound.required_feature = feature;
                    md_mcp_caller_refresh(&bound);
                    if (!tool_eligible(tool, &bound) || !(bound.features & feature)) outcome.code = MD_MCP_DENIED;
                    else {
                        reply->large_build = tool->large_reply;
                        if (!md_mcp_reply_reserve(reply, &bound)) outcome.code = MD_MCP_BUSY;
                        else {
                            if (tool->concurrent) pthread_mutex_unlock(&s->dispatch_mu);
                            outcome = tool->contextual(&bound, arguments, tool->userdata);
                            if (tool->concurrent) pthread_mutex_lock(&s->dispatch_mu);
                        }
                    }
                }
            }
        }
        if (id->type == MD_JSONRPC_ID_NONE) return 0;
        return md_mcp_reply_init(reply, id, outcome, &bound);
    }

    uint32_t missing = tool->required_caps & ~caller->caps;
    if (missing) {
        MD_LOG_I("refusing %s: caller lacks grant 0x%x", tool->name, missing);
        return send_json(s, md_jsonrpc_make_response(
            id, missing_grant_result(tool->name, missing)));
    }

    /* Extract arguments */
    cJSON *arguments = cJSON_GetObjectItemCaseSensitive(params, "arguments");

    /* Input may itself wait for the accessibility backend, so neither
     * waiting for input_mu nor running input may hold dispatch_mu. Tool
     * registration and userdata are immutable while transports serve. */
    bool separate = tool->concurrent || tool->ordered_input;
    if (separate) pthread_mutex_unlock(&s->dispatch_mu);
    if (tool->ordered_input) {
        pthread_mutex_lock(&s->input_mu);
        pthread_mutex_lock(&s->sink_mu);
        bool fenced = s->fenced;
        pthread_mutex_unlock(&s->sink_mu);
        if (fenced) {
            pthread_mutex_unlock(&s->input_mu);
            pthread_mutex_lock(&s->dispatch_mu);
            return -1;
        }
    }
    bool is_error = false;
    char *error_msg = NULL;
    cJSON *result = cJSON_CreateObject();
    cJSON *content = tool->read_handler
        ? tool->read_handler(arguments, &is_error, &error_msg, tool->userdata, result)
        : tool->handler(arguments, &is_error, &error_msg, tool->userdata);
    if (separate) pthread_mutex_lock(&s->dispatch_mu);

    /* Build result */
    if (is_error && error_msg &&
        (!content || !cJSON_IsArray(content) ||
         cJSON_GetArraySize(content) == 0)) {
        /* Surface the handler's error text when it didn't already put a
         * message in content — per MCP, tool errors are isError plus a
         * text content item. */
        cJSON *err_arr = cJSON_IsArray(content) ? content : cJSON_CreateArray();
        if (err_arr != content)
            cJSON_Delete(content);
        cJSON *text = cJSON_CreateObject();
        cJSON_AddStringToObject(text, "type", "text");
        cJSON_AddStringToObject(text, "text", error_msg);
        cJSON_AddItemToArray(err_arr, text);
        cJSON_AddItemToObject(result, "content", err_arr);
    } else if (content) {
        cJSON_AddItemToObject(result, "content", content);
    } else {
        cJSON_AddItemToObject(result, "content", cJSON_CreateArray());
    }

    if (is_error)
        cJSON_AddBoolToObject(result, "isError", true);

    if (tool->result_metadata) tool->result_metadata(result, tool->userdata);
    free(error_msg);
    int rc = send_json(s, md_jsonrpc_make_response(id, result));
    if (tool->ordered_input) pthread_mutex_unlock(&s->input_mu);
    return rc;
}

static int handle_resources_list(MdMcpServer *s, const MdJsonRpcId *id)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *resources = cJSON_CreateArray();

    for (int i = 0; i < s->resource_count; i++) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddStringToObject(res, "uri", s->resources[i].uri);
        cJSON_AddStringToObject(res, "name", s->resources[i].name);
        if (s->resources[i].description)
            cJSON_AddStringToObject(res, "description",
                                    s->resources[i].description);
        if (s->resources[i].mime_type)
            cJSON_AddStringToObject(res, "mimeType",
                                    s->resources[i].mime_type);
        cJSON_AddItemToArray(resources, res);
    }
    cJSON_AddItemToObject(result, "resources", resources);

    return send_json(s, md_jsonrpc_make_response(id, result));
}

static int handle_resources_read(MdMcpServer *s, const MdJsonRpcId *id,
                                 const cJSON *params, const MdMcpCaller *caller,
                                 MdMcpReply *reply, bool nul)
{
    if (!params) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS, "Missing params");
    }

    cJSON *uri = cJSON_GetObjectItemCaseSensitive(params, "uri");
    if (!cJSON_IsString(uri)) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS,
                          "Missing or invalid 'uri' in params");
    }

    if (!strncmp(uri->valuestring, MD_MCP_URI_COMPUTER_IMAGE, sizeof(MD_MCP_URI_COMPUTER_IMAGE) - 1)) {
        static const char *const keys[] = {"uri", "_meta"};
        if (id->type == MD_JSONRPC_ID_NONE) return 0;
        if (!reply || nul || !md_mcp_args_exact(params, keys, 1, 2))
            return send_error(s, id, MD_MCP_RESOURCE_NOT_FOUND, "Resource not found");
        pthread_mutex_unlock(&s->dispatch_mu);
        int rc = md_mcp_read_computer_image(reply, id, caller, uri->valuestring);
        pthread_mutex_lock(&s->dispatch_mu);
        return rc;
    }

    /* Find the resource */
    MdMcpResource *res = NULL;
    for (int i = 0; i < s->resource_count; i++) {
        if (strcmp(s->resources[i].uri, uri->valuestring) == 0) {
            res = &s->resources[i];
            break;
        }
    }
    if (!res) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS,
                          "Unknown resource URI");
    }

    if (res->concurrent) pthread_mutex_unlock(&s->dispatch_mu);
    cJSON *contents = res->read_handler(res->userdata);
    if (res->concurrent) pthread_mutex_lock(&s->dispatch_mu);

    cJSON *result = cJSON_CreateObject();
    if (contents)
        cJSON_AddItemToObject(result, "contents", contents);
    else
        cJSON_AddItemToObject(result, "contents", cJSON_CreateArray());

    return send_json(s, md_jsonrpc_make_response(id, result));
}

static int handle_resources_subscribe(MdMcpServer *s, const MdJsonRpcId *id,
                                      const cJSON *params)
{
    if (!params) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS, "Missing params");
    }

    cJSON *uri = cJSON_GetObjectItemCaseSensitive(params, "uri");
    if (!cJSON_IsString(uri)) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS,
                          "Missing or invalid 'uri'");
    }

    if (!strncmp(uri->valuestring, MD_MCP_URI_COMPUTER_IMAGE, sizeof(MD_MCP_URI_COMPUTER_IMAGE) - 1))
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS, "Not a subscribable resource");

    /* Check if already subscribed */
    for (int i = 0; i < s->subscription_count; i++) {
        if (strcmp(s->subscriptions[i], uri->valuestring) == 0) {
            return send_json(s, md_jsonrpc_make_response(id, cJSON_CreateObject()));
        }
    }

    if (s->subscription_count >= MD_MCP_MAX_SUBSCRIPTIONS) {
        return send_error(s, id, MD_JSONRPC_INTERNAL_ERROR,
                          "Too many subscriptions");
    }

    s->subscriptions[s->subscription_count++] = strdup(uri->valuestring);
    return send_json(s, md_jsonrpc_make_response(id, cJSON_CreateObject()));
}

static int handle_resources_unsubscribe(MdMcpServer *s, const MdJsonRpcId *id,
                                        const cJSON *params)
{
    if (!params) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS, "Missing params");
    }

    cJSON *uri = cJSON_GetObjectItemCaseSensitive(params, "uri");
    if (!cJSON_IsString(uri)) {
        return send_error(s, id, MD_JSONRPC_INVALID_PARAMS,
                          "Missing or invalid 'uri'");
    }

    for (int i = 0; i < s->subscription_count; i++) {
        if (strcmp(s->subscriptions[i], uri->valuestring) == 0) {
            free(s->subscriptions[i]);
            /* Shift remaining entries */
            for (int j = i; j < s->subscription_count - 1; j++)
                s->subscriptions[j] = s->subscriptions[j + 1];
            s->subscription_count--;
            break;
        }
    }

    return send_json(s, md_jsonrpc_make_response(id, cJSON_CreateObject()));
}

/* ── Main dispatch ───────────────────────────────────────────── */

static int dispatch_message(MdMcpServer *server,
                            const char *json, size_t len,
                            const MdMcpCaller *caller, MdMcpReply *reply);

int md_mcp_server_handle_caller(MdMcpServer *server, const char *json, size_t len,
                                MdMcpWriteFn sink, void *sink_ud,
                                MdMcpCaller caller, MdMcpReply *reply)
{
    if (!server || !json || len == 0 || !reply)
        return -1;

    pthread_mutex_lock(&server->dispatch_mu);
    pthread_mutex_lock(&server->sink_mu);
    if (server->fenced) {
        pthread_mutex_unlock(&server->sink_mu);
        pthread_mutex_unlock(&server->dispatch_mu);
        return -1;
    }
    pthread_mutex_unlock(&server->sink_mu);
    caller.context = server->context;
    md_mcp_caller_refresh(&caller);
    pthread_mutex_lock(&server->sink_mu);
    if (server->fenced) {
        pthread_mutex_unlock(&server->sink_mu);
        pthread_mutex_unlock(&server->dispatch_mu);
        return -1;
    }
    pthread_mutex_unlock(&server->sink_mu);
    RequestBinding binding = { server, sink, sink_ud, caller.caps, caller.features };
    const RequestBinding *previous = request_binding;
    request_binding = &binding;
    int rc = dispatch_message(server, json, len, &caller, reply);
    request_binding = previous;
    pthread_mutex_unlock(&server->dispatch_mu);
    return rc;
}

int md_mcp_server_handle_message_as(MdMcpServer *server, const char *json, size_t len,
                                    MdMcpWriteFn sink, void *sink_ud, uint32_t caller_caps)
{
    MdMcpReply reply = {0};
    MdMcpCaller caller = { .caps = caller_caps };
    int rc = md_mcp_server_handle_caller(server, json, len, sink, sink_ud, caller, &reply);
    if (reply.prefix) {
        char *body = md_mcp_reply_render(&reply, NULL);
        rc = body ? (sink ? sink(body, strlen(body), sink_ud) : send_json(server, body)) : -1;
        if (sink) free(body);
        md_mcp_reply_clear(&reply);
    }
    return rc;
}

int md_mcp_server_handle_message_with_sink(MdMcpServer *server,
                                           const char *json, size_t len,
                                           MdMcpWriteFn sink, void *sink_ud)
{
    return md_mcp_server_handle_message_as(server, json, len, sink, sink_ud,
                                           MD_MCP_CALLER_ALL_CAPS);
}

uint32_t md_mcp_server_caller_caps(MdMcpServer *server)
{
    if (!server) return 0;
    const RequestBinding *b = request_binding;
    return b && b->server == server ? b->caps : 0;
}

uint32_t md_mcp_server_caller_features(MdMcpServer *server)
{
    if (!server) return 0;
    const RequestBinding *b = request_binding;
    return b && b->server == server ? b->features : 0;
}

MdMcpContext *md_mcp_server_context(MdMcpServer *server)
{
    return server ? server->context : NULL;
}

int md_mcp_server_tool_count(const MdMcpServer *server)
{
    return server ? server->tool_count : 0;
}

bool md_mcp_server_has_contextual(const MdMcpServer *server)
{
    for (int i = 0; i < server->tool_count; ++i)
        if (server->tools[i].contextual) return true;
    return false;
}

bool md_mcp_server_same_tools(const MdMcpServer *server, uint32_t a, uint32_t b)
{
    if (!server) return true;
    for (int i = 0; i < server->tool_count; i++) {
        if (server->tools[i].contextual) continue;
        uint32_t need = server->tools[i].required_caps;
        if (!(need & ~a) != !(need & ~b))
            return false;
    }
    return true;
}

int md_mcp_server_handle_message(MdMcpServer *server,
                                 const char *json, size_t len)
{
    return md_mcp_server_handle_message_with_sink(server, json, len,
                                                  NULL, NULL);
}

/* cJSON cannot represent embedded NULs; reject aliases of private identifiers. */
static bool has_escaped_nul(const char *json, size_t len)
{
    for (size_t i = 0; i + 6 <= len; ++i) {
        if (json[i] != '\\') continue;
        if (!memcmp(json + i, "\\u0000", 6)) return true;
        ++i;
    }
    return false;
}

/* Shared dispatch body — caller holds dispatch_mu and has set any
 * per-request sink. */
static int dispatch_message(MdMcpServer *server,
                            const char *json, size_t len,
                            const MdMcpCaller *caller, MdMcpReply *reply)
{
    MdJsonRpcRequest req;
    MdJsonRpcParseResult prc = md_jsonrpc_parse_request(&req, json, len);
    if (prc != MD_JSONRPC_OK) {
        /* Not JSON → -32700; valid JSON that isn't JSON-RPC 2.0 →
         * -32600, per the spec. */
        MdJsonRpcId null_id = { .type = MD_JSONRPC_ID_NULL };
        send_error(server, &null_id,
                   prc == MD_JSONRPC_ERR_PARSE
                       ? MD_JSONRPC_PARSE_ERROR
                       : MD_JSONRPC_INVALID_REQUEST,
                   prc == MD_JSONRPC_ERR_PARSE
                       ? "Parse error" : "Invalid Request");
        return -1;
    }

    int rc = 0;

    /* "initialized" notification — accepted only after initialize response. */
    if (strcmp(req.method, "notifications/initialized") == 0 ||
        strcmp(req.method, "initialized") == 0) {
        rc = handle_initialized(server);
        md_jsonrpc_request_free(&req);
        return rc;
    }

    /* "initialize" starts the MCP handshake and is allowed before ready. */
    if (strcmp(req.method, "initialize") == 0) {
        rc = handle_initialize(server, &req.id, req.params);
        md_jsonrpc_request_free(&req);
        return rc;
    }

    /* All other methods require the full initialize → initialized handshake. */
    if (atomic_load(&server->init_state) != MD_MCP_INIT_STATE_INITIALIZED) {
        if (!md_jsonrpc_is_notification(&req)) {
            rc = send_error(server, &req.id, MD_JSONRPC_INVALID_REQUEST,
                            "Server not initialized");
        }
        md_jsonrpc_request_free(&req);
        return rc;
    }

    /* Dispatch by method name.
     * Tool/resource arrays are immutable after create, so most handlers
     * need no lock. Only subscription mutations require sub_mu. */
    if (strcmp(req.method, "ping") == 0) {
        rc = handle_ping(server, &req.id);
    } else if (strcmp(req.method, "tools/list") == 0) {
        rc = handle_tools_list(server, &req.id, caller);
    } else if (strcmp(req.method, "tools/call") == 0) {
        rc = handle_tools_call(server, &req.id, req.params, caller, reply, has_escaped_nul(json, len));
    } else if (strcmp(req.method, "resources/list") == 0) {
        rc = handle_resources_list(server, &req.id);
    } else if (strcmp(req.method, "resources/read") == 0) {
        rc = handle_resources_read(server, &req.id, req.params, caller, reply,
                                   has_escaped_nul(json, len));
    } else if (strcmp(req.method, "resources/subscribe") == 0) {
        pthread_mutex_lock(&server->sub_mu);
        rc = handle_resources_subscribe(server, &req.id, req.params);
        pthread_mutex_unlock(&server->sub_mu);
    } else if (strcmp(req.method, "resources/unsubscribe") == 0) {
        pthread_mutex_lock(&server->sub_mu);
        rc = handle_resources_unsubscribe(server, &req.id, req.params);
        pthread_mutex_unlock(&server->sub_mu);
    } else {
        /* Unknown method */
        if (!md_jsonrpc_is_notification(&req)) {
            rc = send_error(server, &req.id, MD_JSONRPC_METHOD_NOT_FOUND,
                            "Method not found");
        }
    }

    md_jsonrpc_request_free(&req);
    return rc;
}

/* ── Notifications ───────────────────────────────────────────── */

int md_mcp_server_notify_resource_updated(MdMcpServer *server,
                                          const char *uri)
{
    if (!server || !uri ||
        atomic_load(&server->init_state) != MD_MCP_INIT_STATE_INITIALIZED)
        return -1;

    pthread_mutex_lock(&server->sink_mu);
    if (server->quiesced) {
        pthread_mutex_unlock(&server->sink_mu);
        return -1;
    }
    const RequestBinding *b = request_binding;
    bool own_sink = b && b->server == server && b->sink;
    MdMcpWriteFn fn = own_sink ? b->sink : server->write_fn;
    void *ud = own_sink ? b->userdata : server->write_userdata;
    pthread_mutex_unlock(&server->sink_mu);

    /* Check if subscribed (protected by sub_mu) */
    pthread_mutex_lock(&server->sub_mu);
    bool subscribed = false;
    for (int i = 0; i < server->subscription_count; i++) {
        if (strcmp(server->subscriptions[i], uri) == 0) {
            subscribed = true;
            break;
        }
    }
    pthread_mutex_unlock(&server->sub_mu);
    if (!subscribed) return 0;
    if (!fn) return -1;

    /* A copied sink may run after quiesce. Transport writes must be bounded,
     * and callers must drain notifications before freeing the transport.
     * Only the dispatch thread uses the request sink, so its lifetime is local to
     * that request. No event thread waits for dispatch_mu. */
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "uri", uri);

    char *json = md_jsonrpc_make_notification(
        "notifications/resources/updated", params);
    if (!json) return -1;
    int rc = fn(json, strlen(json), ud);
    free(json);
    return rc;
}

void md_mcp_server_set_tools_list_changed(MdMcpServer *server, bool enabled)
{
    if (server) atomic_store(&server->tools_list_changed, enabled);
}

const char *md_mcp_server_tools_list_changed(MdMcpServer *server)
{
    if (!server ||
        atomic_load(&server->init_state) != MD_MCP_INIT_STATE_INITIALIZED)
        return NULL;
    pthread_mutex_lock(&server->sink_mu);
    bool quiesced = server->quiesced;
    pthread_mutex_unlock(&server->sink_mu);
    return quiesced ? NULL
        : "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}";
}

void md_mcp_server_quiesce(MdMcpServer *server)
{
    if (!server) return;
    pthread_mutex_lock(&server->sink_mu);
    server->quiesced = true;
    pthread_mutex_unlock(&server->sink_mu);
}

void md_mcp_server_fence(MdMcpServer *server)
{
    if (!server) return;
    pthread_mutex_lock(&server->sink_mu);
    server->fenced = server->quiesced = true;
    pthread_mutex_unlock(&server->sink_mu);
}

/* ── Lifecycle ───────────────────────────────────────────────── */

MdMcpServer *md_mcp_server_create(const MdMcpServerConfig *config)
{
    /* write_fn is optional at create time: it is the notification sink and
     * is wired by the transport (which needs the server to exist first).
     * Per-request responses use the bound sink when supplied. */
    if (!config)
        return NULL;

    MdMcpServer *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->server_name = strdup(config->server_name ? config->server_name : "metadesk");
    s->server_version = strdup(config->server_version ? config->server_version : "0.1.0");
    s->write_fn = config->write_fn;
    s->write_userdata = config->write_userdata;
    atomic_store(&s->init_state, MD_MCP_INIT_STATE_NEW);
    atomic_init(&s->tools_list_changed, false);
    pthread_mutex_init(&s->sub_mu, NULL);
    /* Nested request dispatch remains unsupported (non-recursive). */
    pthread_mutex_init(&s->dispatch_mu, NULL);
    pthread_mutex_init(&s->input_mu, NULL);
    pthread_mutex_init(&s->sink_mu, NULL);
    if (config->contextual && !(s->context = md_mcp_context_create(config->contextual))) {
        md_mcp_server_destroy(s);
        return NULL;
    }

    return s;
}

void md_mcp_server_destroy(MdMcpServer *server)
{
    if (!server) return;

    md_mcp_context_destroy(server->context);

    /* Free tool input schemas */
    for (int i = 0; i < server->tool_count; i++) {
        if (server->tools[i].input_schema)
            cJSON_Delete(server->tools[i].input_schema);
    }

    /* Free subscriptions */
    for (int i = 0; i < server->subscription_count; i++)
        free(server->subscriptions[i]);

    pthread_mutex_destroy(&server->sub_mu);
    pthread_mutex_destroy(&server->dispatch_mu);
    pthread_mutex_destroy(&server->input_mu);
    pthread_mutex_destroy(&server->sink_mu);
    free(server->server_name);
    free(server->server_version);
    free(server);
}

/* ── Registration ────────────────────────────────────────────── */

int md_mcp_server_register_tool(MdMcpServer *server, const MdMcpTool *tool)
{
    if (!server || !tool || !tool->name ||
        (!!tool->handler + !!tool->read_handler + !!tool->contextual != 1))
        return -1;
    if (tool->contextual && (!server->context || !tool->required_feature ||
        (tool->required_feature & ~MD_FEATURE_ALL) ||
        (!tool->select_feature && (tool->required_feature & (tool->required_feature - 1))) ||
        tool->required_arguments > tool->argument_count || tool->argument_count > 64 ||
        (tool->argument_count && !tool->argument_keys))) return -1;
    if (server->tool_count >= MD_MCP_MAX_TOOLS)
        return -1;

    MdMcpTool *slot = &server->tools[server->tool_count];
    *slot = *tool; /* takes ownership of input_schema */
    server->tool_count++;

    return 0;
}

int md_mcp_server_unregister_tool(MdMcpServer *server, const char *name)
{
    if (!server || !name)
        return -1;

    for (int i = 0; i < server->tool_count; i++) {
        if (strcmp(server->tools[i].name, name) == 0) {
            if (server->tools[i].input_schema)
                cJSON_Delete(server->tools[i].input_schema);

            for (int j = i; j < server->tool_count - 1; j++)
                server->tools[j] = server->tools[j + 1];

            server->tool_count--;
            memset(&server->tools[server->tool_count], 0,
                   sizeof(server->tools[server->tool_count]));
            return 0;
        }
    }

    return -1;
}

int md_mcp_server_register_resource(MdMcpServer *server,
                                    const MdMcpResource *res)
{
    if (!server || !res || !res->uri || !res->read_handler)
        return -1;
    if (server->resource_count >= MD_MCP_MAX_RESOURCES)
        return -1;

    MdMcpResource *slot = &server->resources[server->resource_count];
    slot->uri = res->uri;
    slot->name = res->name;
    slot->description = res->description;
    slot->mime_type = res->mime_type;
    slot->read_handler = res->read_handler;
    slot->userdata = res->userdata;
    slot->concurrent = res->concurrent;
    server->resource_count++;

    return 0;
}

/* ── State ───────────────────────────────────────────────────── */

bool md_mcp_server_is_initialized(const MdMcpServer *server)
{
    return server &&
           atomic_load(&server->init_state) == MD_MCP_INIT_STATE_INITIALIZED;
}

int md_mcp_server_set_write_fn(MdMcpServer *server,
                               MdMcpWriteFn write_fn,
                               void *write_userdata)
{
    if (!server)
        return -1;

    pthread_mutex_lock(&server->sink_mu);
    server->write_fn = write_fn;
    server->write_userdata = write_userdata;
    pthread_mutex_unlock(&server->sink_mu);
    return 0;
}
