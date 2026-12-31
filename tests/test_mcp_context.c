#include "mcp_context_fixture.h"
#include "md_mcp_fixture.h"
#include <stdio.h>

static uint32_t features(const char *key, uint32_t required, void *data)
{
    (void)key;
    return (required & ~MD_CAP_AGENT) ? 0 : atomic_load((atomic_uint *)data);
}

static int capture(const char *json, size_t len, void *data)
{
    (void)len;
    *(char **)data = strdup(json);
    return 0;
}

static cJSON *dispatch(MdMcpServer *server, MdMcpCaller caller, const char *rpc)
{
    MdMcpReply reply = {0};
    char *wire = NULL;
    MD_CHECK(md_mcp_server_handle_caller(server, rpc, strlen(rpc), capture, &wire,
                                        caller, &reply) == 0);
    if (reply.prefix) wire = md_mcp_reply_render(&reply, NULL);
    md_mcp_reply_clear(&reply);
    cJSON *json = cJSON_Parse(wire);
    free(wire);
    MD_CHECK(json != NULL);
    return json;
}

static cJSON *meta_call(MdMcpServer *server, MdMcpCaller caller, const char *rpc)
{
    cJSON *response = dispatch(server, caller, rpc);
    cJSON *meta = context_fixture_meta(response);
    cJSON_Delete(response);
    MD_CHECK(meta != NULL);
    return meta;
}

static void get_handle(const cJSON *meta, char handle[33])
{
    const char *h = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(meta, "handle"));
    if (!h || strlen(h) != 32 || strspn(h, "0123456789abcdef") != 32) abort();
    memcpy(handle, h, 33);
}

static void test_dispatch(void)
{
    ContextGate gate;
    context_gate_init(&gate);
    atomic_uint live = MD_FEATURE_SCREENSHOT;
    MdMcpContextConfig context = { .enabled = MD_FEATURE_ALL, .stdio = MD_FEATURE_FILES_READ,
        .providers = &context_fixture_providers, .live_features = features, .live_data = &live };
    MdMcpServer *server = md_mcp_server_create(&(MdMcpServerConfig){
        .contextual = &context, .write_fn = context_fixture_discard });
    if (!server) abort();
    context_fixture_register(server, &gate);
    md_test_mcp_handshake(server);
    MdMcpContext *runtime = md_mcp_server_context(server);
    MdMcpCaller caller = { .caps = MD_MCP_CALLER_ALL_CAPS, .connection = 1 };
    memcpy(caller.pubkey, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 65);
    const char list[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";
    for (unsigned i = MD_MCP_LOOPBACK; i <= MD_MCP_STDIO; ++i) {
        caller.provenance = i;
        cJSON *reply = dispatch(server, caller, list);
        cJSON *tools = cJSON_GetObjectItem(cJSON_GetObjectItem(reply, "result"), "tools");
        MD_CHECK(cJSON_GetArraySize(tools) == (i == MD_MCP_LIVE_NIP98 ? 3 : 0));
        cJSON_Delete(reply);
        if (i != MD_MCP_LIVE_NIP98) {
            cJSON *meta = meta_call(server, caller, FIXTURE_BEGIN);
            MD_CHECK(context_meta_is(meta, "code", "denied"));
            cJSON_Delete(meta);
        }
    }
    caller.provenance = MD_MCP_LIVE_NIP98;
    caller.caps = 0;
    cJSON *meta = meta_call(server, caller, FIXTURE_BEGIN);
    MD_CHECK(context_meta_is(meta, "code", "denied"));
    cJSON_Delete(meta);
    caller.caps = MD_CAP_AGENT;
    const char duplicate[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"fixture_take\",\"arguments\":{\"handle\":\"a\",\"handle\":\"b\"}}}";
    meta = meta_call(server, caller, duplicate);
    MD_CHECK(context_meta_is(meta, "code", "invalid_args"));
    cJSON_Delete(meta);

    meta = meta_call(server, caller, FIXTURE_BEGIN);
    char handle[33], request[256];
    get_handle(meta, handle);
    MD_CHECK(context_meta_is(meta, "state", "pending"));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "retry_after_ms")) == 100);
    cJSON_Delete(meta);
    snprintf(request, sizeof(request), FIXTURE_HANDLE_RPC, "take", handle);
    context_gate_wait(&gate, 1);
    meta = meta_call(server, caller, request);
    MD_CHECK(context_meta_is(meta, "state", "pending"));
    cJSON_Delete(meta);
    MdMcpCaller foreign = caller;
    foreign.pubkey[0] = 'b';
    meta = meta_call(server, foreign, request);
    MD_CHECK(context_meta_is(meta, "code", "not_found"));
    cJSON_Delete(meta);
    context_gate_release(&gate);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    meta = meta_call(server, caller, request);
    MD_CHECK(context_meta_is(meta, "state", "ready"));
    MD_CHECK(context_meta_is(meta, "fixture", "worker-built"));
    cJSON_Delete(meta);

    /* No stale blob at the transport boundary, even when re-granted before
     * the previously collected reply is rendered. */
    MdMcpReply queued = {0};
    MD_CHECK(md_mcp_server_handle_caller(server, request, strlen(request), NULL, NULL,
                                        caller, &queued) == 0 && queued.outcome.blob);
    MD_CHECK(md_mcp_reply_can_deliver(&queued));
    atomic_store(&live, 0);
    md_mcp_context_project(runtime, features, &live);
    MD_CHECK(!md_mcp_reply_can_deliver(&queued));
    meta = meta_call(server, caller, request);
    MD_CHECK(context_meta_is(meta, "code", "denied"));
    cJSON_Delete(meta);
    atomic_store(&live, MD_FEATURE_SCREENSHOT);
    md_mcp_context_project(runtime, features, &live);
    bool guarded = true;
    char *wire = md_mcp_reply_render(&queued, &guarded);
    MD_CHECK(!guarded);
    MD_CHECK(wire && strstr(wire, "not_found") && !strstr(wire, "worker-built"));
    free(wire);
    md_mcp_reply_clear(&queued);

    pthread_mutex_lock(&gate.mu);
    gate.release = false;
    pthread_mutex_unlock(&gate.mu);
    meta = meta_call(server, caller, FIXTURE_BEGIN);
    get_handle(meta, handle);
    cJSON_Delete(meta);
    context_gate_wait(&gate, 2);
    atomic_store(&live, 0);
    md_mcp_context_project(runtime, features, &live);
    atomic_store(&live, MD_FEATURE_SCREENSHOT);
    md_mcp_context_project(runtime, features, &live);
    context_gate_release(&gate);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(atomic_load(&gate.freed) == 2 && atomic_load(&gate.invalidated) == 1);
    snprintf(request, sizeof(request), FIXTURE_HANDLE_RPC, "take", handle);
    meta = meta_call(server, caller, request);
    MD_CHECK(context_meta_is(meta, "code", "not_found"));
    cJSON_Delete(meta);
    md_mcp_server_destroy(server);
    context_gate_destroy(&gate);
}

static void test_bounds(void)
{
    ContextGate gate;
    context_gate_init(&gate);
    MdMcpContextConfig cfg = { .enabled = MD_FEATURE_FILES_READ, .stdio = MD_FEATURE_FILES_READ,
        .providers = &context_fixture_providers };
    MdMcpContext *ctx = md_mcp_context_create(&cfg);
    if (!ctx) abort();
    MdMcpCaller caller = { .context = ctx, .provenance = MD_MCP_STDIO, .connection = 1,
        .caps = MD_CAP_AGENT, .required_caps = MD_CAP_AGENT, .required_feature = MD_FEATURE_FILES_READ };
    md_mcp_caller_refresh(&caller);
    char cancel[33];
    for (unsigned i = 0; i < 16; ++i) {
        caller.connection = 1 + i / 4;
        MdMcpOutcome out = md_mcp_operation_begin(&caller, 0, i < 4,
            context_fixture_work, &gate, context_fixture_free);
        MD_CHECK(out.code == MD_MCP_OK);
        if (!i) memcpy(cancel, out.handle, sizeof(cancel));
        if (i == 3) {
            MD_CHECK(md_mcp_operation_begin(&caller, 0, false, context_fixture_work, &gate, NULL).code == MD_MCP_BUSY);
            caller.connection = 2;
            MD_CHECK(md_mcp_operation_begin(&caller, 0, true, context_fixture_work, &gate, NULL).code == MD_MCP_BUSY);
        }
    }
    caller.connection = 5;
    MD_CHECK(md_mcp_operation_begin(&caller, 0, false, context_fixture_work, &gate, NULL).code == MD_MCP_BUSY);
    MD_CHECK(md_mcp_operation_cancel(&caller, cancel).code == MD_MCP_NOT_FOUND);
    context_gate_wait(&gate, 16);
    caller.connection = 1;
    MdMcpOutcome out = md_mcp_operation_cancel(&caller, cancel);
    MD_CHECK(out.code == MD_MCP_OK && !strcmp(out.state, "closed"));
    out = md_mcp_operation_take(&caller, cancel);
    MD_CHECK(out.code == MD_MCP_OK && out.state && !strcmp(out.state, "closed") && !out.blob);
    MD_CHECK(md_mcp_operation_begin(&caller, 0, false, context_fixture_work, &gate, NULL).code == MD_MCP_BUSY);
    context_gate_release(&gate);
    MD_CHECK(md_mcp_context_wait_idle(ctx, md_now_ms() + 3000));
    MD_CHECK(atomic_load(&gate.freed) == 16);
    out = md_mcp_operation_take(&caller, cancel);
    MD_CHECK(out.code == MD_MCP_OK && out.state && !strcmp(out.state, "closed") && !out.blob);
    md_mcp_context_destroy(ctx);
    context_gate_destroy(&gate);
}

static int64_t fixture_clock(void *data)
{
    return atomic_load((atomic_int_fast64_t *)data);
}

static MdMcpBlob *make_state(const MdMcpLease *lease, void *data)
{
    const char *state = data;
    return md_mcp_lease_result(lease, state, MD_MCP_OK, NULL, NULL, NULL, 0);
}

static void discard_outcome(MdMcpOutcome out)
{
    MdMcpReply reply = { .outcome = out };
    md_mcp_reply_clear(&reply);
}

static void test_expiry(void)
{
    ContextGate gate;
    context_gate_init(&gate);
    atomic_int_fast64_t now = 0;
    MdMcpContextConfig cfg = { .enabled = MD_FEATURE_ALL, .stdio = MD_FEATURE_ALL,
        .providers = &context_fixture_providers, .now_ms = fixture_clock, .clock_data = &now };
    MdMcpContext *ctx = md_mcp_context_create(&cfg);
    if (!ctx) abort();
    MdMcpCaller caller = { .context = ctx, .provenance = MD_MCP_STDIO, .connection = 42,
        .caps = MD_CAP_AGENT, .required_caps = MD_CAP_AGENT, .required_feature = MD_FEATURE_SCREENSHOT };
    md_mcp_caller_refresh(&caller);
    MdMcpOutcome started = md_mcp_operation_begin(&caller, 0, true,
        context_fixture_work, &gate, context_fixture_free);
    MD_CHECK(started.code == MD_MCP_OK);
    context_gate_wait(&gate, 1);
    atomic_store(&now, 1999);
    MD_CHECK(md_mcp_operation_take(&caller, started.handle).code == MD_MCP_OK);
    atomic_store(&now, 2000);
    MD_CHECK(md_mcp_operation_take(&caller, started.handle).code == MD_MCP_TIMEOUT);
    context_gate_release(&gate);
    MD_CHECK(md_mcp_context_wait_idle(ctx, md_now_ms() + 3000));
    atomic_store(&now, 32000);
    MD_CHECK(md_mcp_operation_take(&caller, started.handle).code == MD_MCP_NOT_FOUND);

    caller.required_feature = MD_FEATURE_FILES_READ;
    started = md_mcp_operation_begin(&caller, 0, false, make_state, "open", NULL);
    MD_CHECK(started.code == MD_MCP_OK);
    MD_CHECK(md_mcp_context_wait_idle(ctx, md_now_ms() + 3000));
    atomic_store(&now, 91999);
    MD_CHECK(md_mcp_operation_progress(&caller, started.handle) == MD_MCP_OK);
    atomic_store(&now, 151998);
    MdMcpOutcome open = md_mcp_operation_take(&caller, started.handle);
    MD_CHECK(open.code == MD_MCP_OK && open.blob);
    discard_outcome(open);
    atomic_store(&now, 151999);
    MD_CHECK(md_mcp_operation_take(&caller, started.handle).code == MD_MCP_NOT_FOUND);

    started = md_mcp_operation_begin(&caller, 0, false, make_state, "complete", NULL);
    MD_CHECK(started.code == MD_MCP_OK);
    MD_CHECK(md_mcp_context_wait_idle(ctx, md_now_ms() + 3000));
    MdMcpOutcome complete = md_mcp_operation_cancel(&caller, started.handle);
    MD_CHECK(complete.code == MD_MCP_OK && complete.blob);
    discard_outcome(complete);
    atomic_store(&now, 211999);
    MD_CHECK(md_mcp_operation_take(&caller, started.handle).code == MD_MCP_NOT_FOUND);
    md_mcp_context_destroy(ctx);
    context_gate_destroy(&gate);
}

static void test_dispatch_limits(void)
{
    MdMcpContext *ctx = md_mcp_context_create(&(MdMcpContextConfig){0});
    if (!ctx) abort();
    MdMcpReply slots[16] = {0}, extra = {0};
    MdMcpCaller caller = { .context = ctx, .provenance = MD_MCP_STDIO };
    for (unsigned i = 0; i < 16; ++i) {
        caller.connection = 1 + i / 4;
        MD_CHECK(md_mcp_reply_reserve(&slots[i], &caller));
        if (i == 3) MD_CHECK(!md_mcp_reply_reserve(&extra, &caller));
    }
    caller.connection = 5;
    MD_CHECK(!md_mcp_reply_reserve(&extra, &caller));
    md_mcp_reply_clear(&slots[0]);
    MD_CHECK(md_mcp_reply_reserve(&extra, &caller));
    md_mcp_reply_clear(&extra);
    for (size_t i = 1; i < 16; ++i) md_mcp_reply_clear(&slots[i]);
    for (unsigned i = 0; i < 4; ++i) {
        caller.connection = i + 1;
        slots[i].large_build = true;
        MD_CHECK(md_mcp_reply_reserve(&slots[i], &caller));
    }
    caller.connection = 5;
    extra.large_build = true;
    MD_CHECK(!md_mcp_reply_reserve(&extra, &caller));
    extra.large_build = false;
    MD_CHECK(md_mcp_reply_reserve(&extra, &caller));
    md_mcp_reply_clear(&extra);
    md_mcp_reply_clear(&slots[0]);
    extra.large_build = true;
    MD_CHECK(md_mcp_reply_reserve(&extra, &caller));
    md_mcp_reply_clear(&extra);
    for (unsigned i = 1; i < 4; ++i) md_mcp_reply_clear(&slots[i]);
    md_mcp_context_destroy(ctx);
}

static void test_private_one_call(void)
{
    ContextGate gate;
    context_gate_init(&gate);
    MdMcpContextConfig cfg = { .enabled = MD_FEATURE_SCREENSHOT, .stdio = MD_FEATURE_SCREENSHOT,
        .providers = &context_fixture_providers };
    MdMcpContext *ctx = md_mcp_context_create(&cfg);
    if (!ctx) abort();
    MdMcpCaller caller = { .context = ctx, .provenance = MD_MCP_STDIO, .connection = 1,
        .caps = MD_CAP_AGENT | MD_CAP_INPUT, .required_caps = MD_CAP_AGENT | MD_CAP_INPUT,
        .required_feature = MD_FEATURE_SCREENSHOT };
    md_mcp_caller_refresh(&caller);
    MdMcpReply reply = {.large_build = true};
    MD_CHECK(md_mcp_reply_reserve(&reply, &caller));
    MdMcpOutcome out = md_mcp_operation_one_shot(&caller, 2000,
        context_fixture_work, &gate, context_fixture_free, NULL);
    MD_CHECK(out.deferred && !out.handle[0] && out.operation);
    MdJsonRpcId id = {.type = MD_JSONRPC_ID_NUMBER, .value.num = 32};
    MD_CHECK(md_mcp_reply_init(&reply, &id, out, &caller) == 0);
    context_gate_wait(&gate, 1);
    context_gate_release(&gate);
    bool guarded = false;
    char *wire = md_mcp_reply_render(&reply, &guarded);
    MD_CHECK(guarded && wire && strstr(wire, "worker-built") && !strstr(wire, "handle"));
    free(wire);
    md_mcp_context_invalidate(ctx, MD_FEATURE_SCREENSHOT);
    MD_CHECK(!md_mcp_reply_can_deliver(&reply));
    wire = md_mcp_reply_render(&reply, &guarded);
    MD_CHECK(!guarded && wire && !strstr(wire, "worker-built"));
    free(wire);
    md_mcp_reply_clear(&reply);
    MD_CHECK(atomic_load(&gate.freed) == 1);
    md_mcp_context_destroy(ctx);
    context_gate_destroy(&gate);
}

int main(void)
{
    test_private_one_call();
    test_dispatch();
    test_bounds();
    test_expiry();
    test_dispatch_limits();
    return md_test_report();
}
