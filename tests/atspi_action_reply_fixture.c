/* Real libatspi against an isolated Wayland GTK fixture. No input backend. */
#include "agent.h"
#include "atspi.h"
#include "action.h"
#include "input.h"
#include "md_mcp_fixture.h"
#include "mcp_tools.h"
#include "md_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char button[] = "Metadesk reply button";
static const char prefix[] = "Metadesk reply counter ";
static char *mcp_response;
static int capture(const char *json, size_t n, void *ignored) {
    (void)ignored;
    free(mcp_response);
    mcp_response = strndup(json, n);
    return 0;
}
static const char *field(cJSON *j, const char *key) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, key));
    return s ? s : "";
}
static cJSON *named(cJSON *node, const char *label, const char *role) {
    if (!strcmp(field(node, "label"), label) && (!role || !strcmp(field(node, "role"), role))) return node;
    cJSON *child;
    cJSON_ArrayForEach(child, cJSON_GetObjectItemCaseSensitive(node, "children")) {
        cJSON *match = named(child, label, role);
        if (match) return match;
    }
    return NULL;
}
static int changes;
static void changed(const MdA11yDelta *d, int n, void *ignored) {
    (void)d; (void)n; (void)ignored;
    __atomic_fetch_add(&changes, 1, __ATOMIC_RELAXED);
}
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "failed: %s\n", #x); return 1; } } while (0)
int main(int argc, char **argv) {
    REQUIRE(argc == 3 && md_atspi_wayland_session());
    MdA11yCtx *a11y = md_a11y_create();
    REQUIRE(md_a11y_is_connected(a11y));
    REQUIRE(!md_a11y_subscribe_changes(a11y, changed, NULL));
    static const MdInputBackend no_injection = {0};
    MdInput input = {.vtable = &no_injection, .ready = true};
    MdAgentConfig cfg = {.a11y = a11y, .input = &input, .tree_format = MD_TREE_FORMAT_JSON};
    MdAgent *agent = md_agent_create(&cfg);
    REQUIRE(agent);
    /* Seed the old HAL baseline as if a previous native connection had
     * produced a delta. Its tree must not leak into this connection. */
    if (!strcmp(argv[1], "wire")) {
        int count;
        MdA11yDelta *delta = md_a11y_diff(a11y, &count);
        md_a11y_delta_free(delta, count);
        REQUIRE(a11y->last_snapshot);
        free(a11y->last_snapshot->label);
        a11y->last_snapshot->label = strdup("previous connection desktop");
    }
    MdAgentTreeJob *job = md_agent_tree_start(agent);
    /* The worker is joined here, so this receipt is also the only initial
     * tree the client has. A later reply must apply to that exact tree. */
    char *initial = md_agent_tree_finish(job);
    REQUIRE(initial);
    cJSON *walk = cJSON_Parse(initial);
    cJSON *window = named(cJSON_GetObjectItemCaseSensitive(walk, "root"), argv[2], "window");
    cJSON *target = window ? named(window, button, "button") : NULL;
    REQUIRE(target && named(window, "Metadesk reply counter 0", NULL));
    const char *id = field(target, "id");
    REQUIRE(*id && strlen(id) < sizeof(((MdAction *)0)->target_id));
    MdAction action = {.type = MD_ACTION_CLICK};
    strcpy(action.target_id, id);
    char *act = md_action_encode(&action);
    REQUIRE(act);

    char *reply = NULL;
    bool delta = false, guarantee = false;
    int64_t start = md_now_ms(), finished = 0;
    if (!strcmp(argv[1], "wire")) {
        MdStreamServer *server = md_stream_server_create("127.0.0.1", 0);
        REQUIRE(server);
        MdStream *client = md_stream_connect("127.0.0.1", md_stream_server_port(server), 2000);
        MdStream *host = md_stream_server_accept(server, 2000);
        REQUIRE(client && host);
        uint32_t seq = 0;
        REQUIRE(!md_agent_handle_action(agent, host, &seq, (uint8_t *)act, strlen(act)));
        MdPacketHeader h;
        uint8_t *data = NULL;
        REQUIRE(!md_stream_recv(client, &h, &data, 3000));
        REQUIRE(h.type == MD_PKT_UI_TREE_DELTA || h.type == MD_PKT_UI_TREE);
        finished = md_now_ms();
        reply = strndup((char *)data, h.payload_len);
        free(data);
        delta = h.type == MD_PKT_UI_TREE_DELTA;
        cJSON *doc = cJSON_Parse(reply);
        cJSON *item = delta ? cJSON_GetArrayItem(doc, 0) : doc;
        guarantee = !strcmp(field(item, "action_guarantee"), "occlusion-unverified");
        cJSON_Delete(doc);
        md_stream_destroy(host);
        md_stream_destroy(client);
        md_stream_server_destroy(server);
    } else {
        MdMcpServerConfig mcp_cfg = {.server_name = "fixture", .server_version = "1", .write_fn = capture};
        MdMcpServer *server = md_mcp_server_create(&mcp_cfg);
        MdMcpToolCtx tools = {.agent = agent, .input = &input};
        REQUIRE(server && !md_mcp_register_tools(server, &tools));
        md_test_mcp_handshake(server);
        cJSON *call = cJSON_CreateObject();
        cJSON_AddStringToObject(call, "jsonrpc", "2.0");
        cJSON_AddNumberToObject(call, "id", 2);
        cJSON_AddStringToObject(call, "method", "tools/call");
        cJSON *params = cJSON_AddObjectToObject(call, "params");
        cJSON_AddStringToObject(params, "name", "metadesk_click");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(params, "arguments"), "target_id", id);
        char *json = cJSON_PrintUnformatted(call);
        REQUIRE(json && !md_mcp_server_handle_message(server, json, strlen(json)));
        finished = md_now_ms();
        free(json);
        cJSON_Delete(call);
        cJSON *doc = cJSON_Parse(mcp_response);
        cJSON *content = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "result"), "content");
        /* MCP replies are compact (md-t18t): the outcome, method, guarantee
         * and target, never a tree. Read the counter as an agent would,
         * with a fresh read after the reply. */
        cJSON *report = cJSON_Parse(field(cJSON_GetArrayItem(content, 0), "text"));
        guarantee = report && !strcmp(field(report, "outcome"), "ok") &&
                    !strcmp(field(report, "guarantee"), "occlusion-unverified") &&
                    !strcmp(field(report, "method"), "atspi-action-occlusion-unverified") &&
                    !strcmp(field(report, "target_id"), id) &&
                    !cJSON_HasObjectItem(report, "root") && cJSON_GetArraySize(content) == 1;
        cJSON_Delete(report);
        MdA11yNode *now = md_a11y_walk(a11y);
        reply = now ? md_a11y_to_json(now) : strdup("{}");
        md_a11y_node_free(now);
        delta = false;
        cJSON_Delete(doc);
        md_mcp_server_destroy(server);
        md_mcp_tools_cleanup(&tools);
    }
    char *patched = delta ? md_a11y_tree_patch(initial, reply) : strdup(reply);
    cJSON *doc = patched ? cJSON_Parse(patched) : NULL;
    window = named(cJSON_GetObjectItemCaseSensitive(doc, "root"), argv[2], "window");
    char next[64];
    snprintf(next, sizeof(next), "%s1", prefix);
    bool updated = window && named(window, next, NULL);
    printf("%s type=%s guarantee=%s counter=%d events=%d elapsed=%lldms reply@%lld\n", argv[1],
           strcmp(argv[1], "wire") ? "compact" : delta ? "delta" : "full",
           guarantee ? "occlusion-unverified" : "missing", updated ? 1 : 0,
           __atomic_load_n(&changes, __ATOMIC_RELAXED), (long long)(finished - start), (long long)finished);
    free(mcp_response);
    free(patched); cJSON_Delete(doc);
    free(reply); free(act); free(initial); cJSON_Delete(walk);
    md_agent_destroy(agent); md_a11y_destroy(a11y);
    return !(updated && guarantee);
}
