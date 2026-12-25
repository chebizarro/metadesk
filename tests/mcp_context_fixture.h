/* Test-only contextual tool; never linked into the host. */
#ifndef MD_MCP_CONTEXT_FIXTURE_H
#define MD_MCP_CONTEXT_FIXTURE_H

#include "mcp_server.h"
#include "md_test.h"
#include "md_time.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static inline int context_fixture_discard(const char *json, size_t len, void *data)
{
    (void)json; (void)len; (void)data;
    return 0;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool release;
    unsigned entered;
    atomic_uint freed, invalidated;
} ContextGate;

static inline void context_gate_init(ContextGate *gate)
{
    memset(gate, 0, sizeof(*gate));
    MD_CHECK(pthread_mutex_init(&gate->mu, NULL) == 0);
    MD_CHECK(md_cond_init_monotonic(&gate->cv) == 0);
    atomic_init(&gate->freed, 0);
    atomic_init(&gate->invalidated, 0);
}

static inline void context_gate_wait(ContextGate *gate, unsigned n)
{
    uint64_t deadline = md_monotonic_ns() + UINT64_C(3000000000);
    pthread_mutex_lock(&gate->mu);
    while (gate->entered < n) {
        if (md_cond_timedwait_until(&gate->cv, &gate->mu, deadline) == ETIMEDOUT) abort();
    }
    pthread_mutex_unlock(&gate->mu);
}

static inline void context_gate_release(ContextGate *gate)
{
    pthread_mutex_lock(&gate->mu);
    gate->release = true;
    pthread_cond_broadcast(&gate->cv);
    pthread_mutex_unlock(&gate->mu);
}

static inline void context_gate_destroy(ContextGate *gate)
{
    pthread_cond_destroy(&gate->cv);
    pthread_mutex_destroy(&gate->mu);
}

static inline MdMcpBlob *context_fixture_work(const MdMcpLease *lease, void *data)
{
    ContextGate *gate = data;
    pthread_mutex_lock(&gate->mu);
    ++gate->entered;
    pthread_cond_broadcast(&gate->cv);
    while (!gate->release) pthread_cond_wait(&gate->cv, &gate->mu);
    pthread_mutex_unlock(&gate->mu);
    if (!md_mcp_lease_valid(lease)) atomic_fetch_add(&gate->invalidated, 1);
    /* Intentionally returns a late blob even after cancellation. */
    cJSON *meta = cJSON_CreateObject();
    cJSON_AddStringToObject(meta, "fixture", "worker-built");
    return md_mcp_lease_result(lease, "ready", MD_MCP_OK, meta, NULL, NULL, 0);
}

static inline void context_fixture_free(void *data)
{
    ContextGate *gate = data;
    atomic_fetch_add(&gate->freed, 1);
}

static inline MdMcpOutcome context_fixture_begin(const MdMcpCaller *caller,
                                                 const cJSON *args, void *data)
{
    (void)args;
    return md_mcp_operation_begin(caller, 0, true, context_fixture_work, data, context_fixture_free);
}

static inline MdMcpOutcome context_fixture_take(const MdMcpCaller *caller,
                                                const cJSON *args, void *data)
{
    (void)data;
    return md_mcp_operation_take(caller, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "handle")));
}

static inline MdMcpOutcome context_fixture_cancel(const MdMcpCaller *caller,
                                                  const cJSON *args, void *data)
{
    (void)data;
    return md_mcp_operation_cancel(caller, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "handle")));
}

static inline uint32_t context_fixture_ready(void *data)
{
    (void)data;
    return MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ;
}

static const MdMcpHostProviders context_fixture_providers = { .ready = context_fixture_ready };

static inline void context_fixture_register(MdMcpServer *server, ContextGate *gate)
{
    static const char *const handle[] = { "handle" };
    MdMcpTool tool = { .name = "fixture_begin", .contextual = context_fixture_begin,
        .userdata = gate, .required_feature = MD_FEATURE_SCREENSHOT };
    MD_CHECK(md_mcp_server_register_tool(server, &tool) == 0);
    tool.name = "fixture_take";
    tool.contextual = context_fixture_take;
    tool.argument_keys = handle;
    tool.required_arguments = tool.argument_count = 1;
    MD_CHECK(md_mcp_server_register_tool(server, &tool) == 0);
    tool.name = "fixture_cancel";
    tool.contextual = context_fixture_cancel;
    MD_CHECK(md_mcp_server_register_tool(server, &tool) == 0);
}

#define FIXTURE_BEGIN "{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/call\",\"params\":{\"name\":\"fixture_begin\",\"arguments\":{}}}"
#define FIXTURE_HANDLE_RPC "{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"tools/call\",\"params\":{\"name\":\"fixture_%s\",\"arguments\":{\"handle\":\"%s\"}}}"

static inline cJSON *context_fixture_meta(const cJSON *response)
{
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(response, "result");
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(result, "content");
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(content, 0), "text");
    return cJSON_IsString(text) ? cJSON_Parse(text->valuestring) : NULL;
}

static inline bool context_meta_is(const cJSON *meta, const char *key, const char *value)
{
    const char *actual = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(meta, key));
    return actual && !strcmp(actual, value);
}

#endif
