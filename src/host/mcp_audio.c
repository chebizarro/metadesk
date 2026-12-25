#include "mcp_audio.h"
#include "host_audio.h"

#include <openssl/evp.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define RECORD MD_FEATURE_AUDIO_RECORD
#define START_TOOL "metadesk_audio_record"
#define GET_TOOL "metadesk_audio_record_get"
#define CANCEL_TOOL "metadesk_capability_cancel"

typedef struct {
    HostAudio *audio;
    HostOperationOwner owner;
    HostAudioClipFormat format;
    unsigned duration_ms;
    pthread_mutex_t mu; /* serialize starting PCM against the lease interrupt */
    uint64_t recording;
    bool interrupted;
} RecordJob;

static void interrupt(void *data) {
    RecordJob *job = data;
    pthread_mutex_lock(&job->mu);
    job->interrupted = true;
    if (job->recording) host_audio_cancel(job->audio, &job->owner, job->recording);
    pthread_mutex_unlock(&job->mu);
}

static void destroy(void *data) {
    RecordJob *job = data;
    interrupt(job);
    pthread_mutex_destroy(&job->mu);
    free(job);
}

static MdMcpCode result_code(HostAudioResult result) {
    switch (result) {
    case HOST_AUDIO_OK: return MD_MCP_OK;
    case HOST_AUDIO_BUSY: return MD_MCP_BUSY;
    case HOST_AUDIO_DENIED: return MD_MCP_CANCELLED;
    case HOST_AUDIO_UNAVAILABLE: return MD_MCP_UNAVAILABLE;
    case HOST_AUDIO_INVALID: return MD_MCP_INVALID_ARGS;
    case HOST_AUDIO_INTERRUPTED: return MD_MCP_SOURCE_LOST;
    default: return MD_MCP_IO_ERROR;
    }
}

static MdMcpBlob *clip_result(const MdMcpLease *lease, const HostAudioClip *clip) {
    if (clip->size >= MD_MCP_CLIP_LIMIT)
        return md_mcp_lease_result(lease, NULL, MD_MCP_TOO_LARGE, NULL, NULL, NULL, 0);
    size_t encoded_size = 4 * ((clip->size + 2) / 3);
    char *encoded = malloc(encoded_size + 1);
    if (!encoded) return NULL;
    bool wav = clip->format == HOST_AUDIO_WAV;
    cJSON *meta = cJSON_CreateObject();
    MdMcpBlob *blob = NULL;
    if (meta && cJSON_AddStringToObject(meta, "format", wav ? "wav" : "ogg-opus") &&
        cJSON_AddNumberToObject(meta, "duration_ms", clip->duration_ms) &&
        cJSON_AddNumberToObject(meta, "sample_rate", HOST_AUDIO_RATE) &&
        cJSON_AddNumberToObject(meta, "channels", 2) &&
        cJSON_AddNumberToObject(meta, "start_ns", (double)clip->start_ns) &&
        cJSON_AddNumberToObject(meta, "bytes", (double)clip->size) &&
        EVP_EncodeBlock((unsigned char *)encoded, clip->bytes, (int)clip->size) == (int)encoded_size) {
        blob = md_mcp_lease_result(lease, "ready", MD_MCP_OK, meta,
                                   wav ? "audio/wav" : "audio/ogg", encoded, clip->size);
        meta = NULL;
    }
    cJSON_Delete(meta);
    free(encoded);
    return blob;
}

static bool before_deadline(const void *lease) {
    return md_mcp_lease_before_deadline(lease);
}

#ifdef MD_AUDIO_TEST
void host_mcp_audio_test_before_begin(void);
void host_mcp_audio_test_after_collect(void);
#endif

static MdMcpBlob *record_work(const MdMcpLease *lease, void *data) {
    RecordJob *job = data;
#ifdef MD_AUDIO_TEST
    host_mcp_audio_test_before_begin();
#endif
    pthread_mutex_lock(&job->mu);
    HostAudioResult result = job->interrupted ? HOST_AUDIO_DENIED :
        host_audio_record_begin_guarded(job->audio, &job->owner, RECORD, job->format,
                                        job->duration_ms, &job->recording, before_deadline, lease);
    pthread_mutex_unlock(&job->mu);
    HostAudioClip clip = {0};
    if (result == HOST_AUDIO_OK)
        result = host_audio_record_wait(job->audio, &job->owner, RECORD, job->recording, &clip);
#ifdef MD_AUDIO_TEST
    if (result == HOST_AUDIO_OK) host_mcp_audio_test_after_collect();
#endif
    MdMcpBlob *blob = NULL;
    if (md_mcp_lease_valid(lease)) {
        blob = result == HOST_AUDIO_OK ? clip_result(lease, &clip) :
            md_mcp_lease_result(lease, NULL, result_code(result), NULL, NULL, NULL, 0);
    }
    free(clip.bytes);
    return blob;
}

static MdMcpOutcome record_begin(const MdMcpCaller *caller, const cJSON *args, void *data) {
    HostServices *services = data;
    const cJSON *ms = cJSON_GetObjectItemCaseSensitive(args, "duration_ms");
    const cJSON *format_arg = cJSON_GetObjectItemCaseSensitive(args, "format");
    if (!cJSON_IsNumber(ms) || !(ms->valuedouble >= 100 && ms->valuedouble <= 10000) ||
        (unsigned)ms->valuedouble != ms->valuedouble)
        return (MdMcpOutcome){ .code = MD_MCP_INVALID_ARGS };
    HostAudioClipFormat format = HOST_AUDIO_WAV;
    if (format_arg) {
        const char *name = cJSON_GetStringValue(format_arg);
        if (name && !strcmp(name, "ogg-opus")) format = HOST_AUDIO_OGG_OPUS;
        else if (!name || strcmp(name, "wav")) return (MdMcpOutcome){ .code = MD_MCP_INVALID_ARGS };
    }
    if (!(host_audio_ready(services) & RECORD)) return (MdMcpOutcome){ .code = MD_MCP_UNAVAILABLE };
    RecordJob *job = calloc(1, sizeof(*job));
    if (!job || pthread_mutex_init(&job->mu, NULL)) {
        free(job);
        return (MdMcpOutcome){ .code = MD_MCP_UNAVAILABLE };
    }
    job->audio = services->audio.instance;
    job->owner.generation = atomic_load(&services->generation);
    if (caller->provenance == MD_MCP_STDIO) {
        job->owner.kind = HOST_OWNER_STDIO;
        job->owner.id.stdio_connection = caller->connection;
    } else {
        job->owner.kind = HOST_OWNER_HTTP;
        memcpy(job->owner.id.http_peer, caller->pubkey, sizeof(job->owner.id.http_peer));
    }
    job->format = format;
    job->duration_ms = (unsigned)ms->valuedouble;
    MdMcpOutcome out = md_mcp_operation_begin_notify(caller, job->duration_ms, true,
                                                      record_work, job, destroy, interrupt);
    if (out.code != MD_MCP_OK) destroy(job);
    return out;
}

static MdMcpOutcome record_get(const MdMcpCaller *caller, const cJSON *args, void *unused) {
    (void)unused;
    return md_mcp_operation_take(caller, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "handle")));
}

static MdMcpOutcome record_cancel(const MdMcpCaller *caller, const cJSON *args, void *unused) {
    (void)unused;
    const char *feature = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "feature"));
    if (!feature || strcmp(feature, "audio-record")) return (MdMcpOutcome){ .code = MD_MCP_INVALID_ARGS };
    return md_mcp_operation_cancel(caller, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "handle")));
}

int host_mcp_audio_register(MdMcpServer *server, HostServices *services) {
    if (!services->audio.instance || !(services->policy->enabled & RECORD)) return 0;
    static const char *const start_keys[] = {"duration_ms", "format"};
    static const char *const get_keys[] = {"handle"};
    static const char *const cancel_keys[] = {"feature", "handle"};
    static const struct {
        const char *name, *description, *schema;
        const char *const *keys;
        size_t required, count;
        MdMcpOutcome (*handler)(const MdMcpCaller *, const cJSON *, void *);
    } tools[] = {
        { START_TOOL, "Record the locally selected system audio endpoint once. Do not retry a lost start reply.",
          "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"duration_ms\"],\"properties\":{"
          "\"duration_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":10000},"
          "\"format\":{\"enum\":[\"wav\",\"ogg-opus\"],\"default\":\"wav\"}}}", start_keys, 1, 2, record_begin },
        { GET_TOOL, "Collect a pending or finished system audio recording.",
          "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"handle\"],\"properties\":{"
          "\"handle\":{\"type\":\"string\",\"pattern\":\"^[0-9a-f]{32}$\"}}}", get_keys, 1, 1, record_get },
        { CANCEL_TOOL, "Cancel an audio recording and discard its result.",
          "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"feature\",\"handle\"],\"properties\":{"
          "\"feature\":{\"enum\":[\"audio-record\"]},\"handle\":{\"type\":\"string\",\"pattern\":\"^[0-9a-f]{32}$\"}}}",
          cancel_keys, 2, 2, record_cancel },
    };
    for (size_t i = 0; i < sizeof(tools) / sizeof(*tools); ++i) {
        MdMcpTool tool = { .name = tools[i].name, .description = tools[i].description,
            .input_schema = cJSON_Parse(tools[i].schema), .userdata = services,
            .required_caps = MD_CAP_AGENT, .required_feature = RECORD, .argument_keys = tools[i].keys,
            .required_arguments = tools[i].required, .argument_count = tools[i].count, .contextual = tools[i].handler };
        if (!tool.input_schema || md_mcp_server_register_tool(server, &tool)) {
            cJSON_Delete(tool.input_schema);
            while (i) md_mcp_server_unregister_tool(server, tools[--i].name);
            return -1;
        }
    }
    host_audio_attach_mcp(services->audio.instance, md_mcp_server_context(server));
    return 0;
}
