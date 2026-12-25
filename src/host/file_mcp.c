#include "file_mcp.h"
#include "host_files.h"
#include <openssl/evp.h>
#include <stdlib.h>

typedef enum { ROOTS, STAT, BEGIN, STATUS, READ, WRITE, FINISH, CANCEL } Action;

typedef struct {
    HostServices *services;
    Action action;
    HostFileSpec spec;
    const char *handle;
    uint64_t offset;
    size_t length;
    uint8_t *bytes;
} Request;

typedef struct {
    HostFileResult result;
    char roots[MD_POLICY_ROOT_MAX][33];
    size_t root_count;
    bool list;
} Reply;

static void free_reply(void *ptr) {
    Reply *r = ptr;
    host_file_result_clear(&r->result);
    free(r);
}

static cJSON *metadata(const void *ptr) {
    const Reply *reply = ptr;
    const HostFileResult *r = &reply->result;
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    if (reply->list) {
        cJSON *roots = cJSON_AddArrayToObject(obj, "roots");
        if (!roots) goto fail;
        for (size_t i = 0; i < reply->root_count; ++i) {
            cJSON *id = cJSON_CreateString(reply->roots[i]);
            if (!id || !cJSON_AddItemToArray(roots, id)) {
                cJSON_Delete(id);
                goto fail;
            }
        }
        return obj;
    }
    if (r->state != HOST_FILE_PENDING &&
        (!cJSON_AddNumberToObject(obj, "size", (double)r->size) ||
         !cJSON_AddNumberToObject(obj, "next_offset", (double)r->next_offset))) goto fail;
    if (r->published && !cJSON_AddTrueToObject(obj, "published")) goto fail;
    if (r->has_receipt) {
        static const char hex[] = "0123456789abcdef";
        char digest[65];
        for (size_t i = 0; i < 32; ++i) {
            digest[2*i] = hex[r->sha256[i] >> 4];
            digest[2*i+1] = hex[r->sha256[i] & 15];
        }
        digest[64] = 0;
        if (!cJSON_AddStringToObject(obj, "sha256", digest)) goto fail;
    }
    if (r->chunk) {
        size_t n;
        const uint8_t *data = host_file_chunk_data(r->chunk, &n);
        char *encoded = malloc(4 * ((n + 2) / 3) + 1);
        if (!encoded) goto fail;
        EVP_EncodeBlock((uint8_t *)encoded, data, (int)n);
        bool ok = cJSON_AddStringToObject(obj, "data", encoded) &&
            cJSON_AddNumberToObject(obj, "offset", (double)r->offset) &&
            cJSON_AddBoolToObject(obj, "eof", r->eof);
        free(encoded);
        if (!ok) goto fail;
    }
    return obj;
fail:
    cJSON_Delete(obj);
    return NULL;
}

/* The ordered MCP provider revoke hook fences these slots directly. There
 * is no borrowed caller, context dereference or context lock on the worker. */
static bool ordered_valid(void *data) { (void)data; return true; }
static void ordered_ref(void *data) { (void)data; }

static MdMcpOutcome commit(const MdMcpCaller *caller, const cJSON *args, void *data) {
    (void)args;
    const Request *q = data;
    HostFiles *f = host_services_files(q->services);
    if (!f || atomic_load(&q->services->fenced) ||
        (atomic_load(&q->services->disarmed) & caller->required_feature))
        return (MdMcpOutcome){.code = MD_MCP_DENIED};
    HostOperationOwner owner = {
        .kind = caller->provenance == MD_MCP_STDIO ? HOST_OWNER_STDIO : HOST_OWNER_HTTP,
        .generation = atomic_load(&q->services->generation),
        .mcp_context = caller->context, .mcp_caps = caller->required_caps | MD_CAP_AGENT,
    };
    if (owner.kind == HOST_OWNER_STDIO) owner.id.stdio_connection = caller->connection;
    else memcpy(owner.id.http_peer, caller->pubkey, sizeof(owner.id.http_peer));
    Reply *reply = calloc(1, sizeof(*reply));
    if (!reply) return (MdMcpOutcome){.code = MD_MCP_BUSY};
    HostFileDirection d = q->spec.direction;
    HostFileResult *r = &reply->result;
    switch (q->action) {
    case ROOTS:
        reply->list = true;
        reply->root_count = host_files_root_ids(f, d, reply->roots);
        r->state = HOST_FILE_COMPLETE;
        break;
    case STAT: case BEGIN: {
        /* Same authenticated caller identity as MCP leases (local status only). */
        HostFeatureOwner status = host_feature_owner_mcp(caller);
        HostFileSpec spec = q->spec;
        spec.status = &status;
        *r = host_files_begin(f, &owner,
            (HostFileLease){NULL, ordered_valid, ordered_ref, ordered_ref}, &spec);
        break;
    }
    case STATUS: *r = host_files_take(f, &owner, d, q->handle); break;
    case READ: *r = host_files_read(f, &owner, q->handle, q->offset, q->length); break;
    case WRITE: *r = host_files_write(f, &owner, q->handle, q->offset, q->bytes, q->length); break;
    case FINISH: *r = host_files_finish(f, &owner, d, q->handle); break;
    case CANCEL: *r = host_files_cancel(f, &owner, d, q->handle); break;
    }
    static const char *const states[] = {"pending", "open", "complete", "closed", "failed"};
    MdMcpOutcome out = {.code = r->code, .state = states[r->state],
        .payload = reply, .metadata = metadata, .free_payload = free_reply};
    memcpy(out.handle, r->handle, sizeof(out.handle));
    return out;
}

static const char *string(const cJSON *args, const char *key) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool integer(const cJSON *args, const char *key, uint64_t min, uint64_t max, uint64_t *out) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= (double)min && v->valuedouble <= (double)max))
        return false;
    *out = (uint64_t)v->valuedouble;
    return v->valuedouble == (double)*out;
}

static uint32_t roots_feature(const cJSON *args, void *data) {
    (void)data;
    const char *d = string(args, "direction");
    if (!d) return 0;
    if (!strcmp(d, "read")) return MD_FEATURE_FILES_READ;
    if (!strcmp(d, "write")) return MD_FEATURE_FILES_WRITE;
    return 0;
}

static MdMcpOutcome call(const MdMcpCaller *caller, const cJSON *args, void *data, Action action) {
    bool write = caller->required_feature == MD_FEATURE_FILES_WRITE;
    Request q = {.services = data, .action = action,
        .spec = {.direction = write ? HOST_FILE_WRITE : HOST_FILE_READ, .stat_only = action == STAT}};
    MdMcpOutcome invalid = {.code = MD_MCP_INVALID_ARGS};
    if (action == BEGIN || action == STAT) {
        q.spec.root = string(args, "root");
        q.spec.path = string(args, "path");
        if (!q.spec.root || !*q.spec.root || strlen(q.spec.root) > 32 || !q.spec.path)
            return invalid;
        q.spec.path_len = strlen(q.spec.path);
        if (write && !integer(args, "size", 0, MD_MCP_FILE_MAX, &q.spec.size)) return invalid;
    } else if (action != ROOTS) {
        q.handle = string(args, "handle");
        if (!q.handle || strlen(q.handle) != 32 || strspn(q.handle, "0123456789abcdef") != 32)
            return invalid;
    }
    if ((action == READ || action == WRITE) &&
        !integer(args, "offset", 0, MD_MCP_FILE_MAX, &q.offset)) return invalid;
    if (action == READ) {
        uint64_t length;
        if (!integer(args, "max_bytes", 1, MD_MCP_FILE_CHUNK_MAX, &length)) return invalid;
        q.length = (size_t)length;
    } else if (action == WRITE) {
        const char *encoded = string(args, "data");
        if (!encoded) return invalid;
        MdMcpCode code = md_mcp_base64_size(encoded, MD_MCP_FILE_CHUNK_MAX, &q.length);
        if (code) return (MdMcpOutcome){.code = code};
        if (!q.length) return invalid;
        q.bytes = malloc(q.length + 2);
        if (!q.bytes) return (MdMcpOutcome){.code = MD_MCP_BUSY};
        if (EVP_DecodeBlock(q.bytes, (const uint8_t *)encoded, (int)strlen(encoded)) < 0) {
            free(q.bytes);
            return invalid;
        }
    }
    MdMcpOutcome out = md_mcp_caller_commit(caller, args, &q, commit);
    free(q.bytes);
    return out;
}

#define HANDLER(name, action) \
    static MdMcpOutcome name(const MdMcpCaller *c, const cJSON *a, void *d) { return call(c,a,d,action); }
HANDLER(list_roots, ROOTS)
HANDLER(stat_path, STAT)
HANDLER(begin, BEGIN)
HANDLER(status, STATUS)
HANDLER(read_chunk, READ)
HANDLER(write_chunk, WRITE)
HANDLER(finish, FINISH)
HANDLER(cancel, CANCEL)
#undef HANDLER

#define ROOT "\"root\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":32}"
#define PATH "\"path\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":1024}"
#define HANDLE "\"handle\":{\"type\":\"string\",\"pattern\":\"^[0-9a-f]{32}$\"}"
#define OFFSET "\"offset\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":16777216}"
#define R MD_FEATURE_FILES_READ
#define W MD_FEATURE_FILES_WRITE
#define TOOL(name, desc, feature, fn, keys, props, required) \
    {"metadesk_files_" #name, desc, feature, fn, keys, sizeof(keys)/sizeof(*(keys)), \
     "{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{" props \
     "},\"required\":[" required "]}"}
#define HANDLE_TOOL(name, desc, feature, fn) TOOL(name,desc,feature,fn,handle_keys,HANDLE,"\"handle\"")

int host_files_register_tools(MdMcpServer *server, HostServices *services) {
    uint32_t ready = host_files_ready(host_services_files(services));
    static const char *const roots_keys[] = {"direction"}, *const handle_keys[] = {"handle"};
    static const char *const path_keys[] = {"root","path"}, *const open_write_keys[] = {"root","path","size"};
    static const char *const read_keys[] = {"handle","offset","max_bytes"}, *const write_keys[] = {"handle","offset","data"};
    static const struct {
        const char *name, *description;
        uint32_t feature;
        MdMcpOutcome (*call)(const MdMcpCaller *, const cJSON *, void *);
        const char *const *keys;
        size_t count;
        const char *schema;
    } tools[] = {
        TOOL(list_roots,"List configured root IDs in the granted direction",0,list_roots,roots_keys,
             "\"direction\":{\"enum\":[\"read\",\"write\"]}","\"direction\""),
        TOOL(stat,"Stat an exact export path; collect with read_status",R,stat_path,path_keys,
             ROOT "," PATH,"\"root\",\"path\""),
        TOOL(open_read,"Open an exact export path",R,begin,path_keys,ROOT "," PATH,"\"root\",\"path\""),
        TOOL(open_write,"Begin a staged upload",W,begin,open_write_keys,
             ROOT "," PATH ",\"size\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":16777216}",
             "\"root\",\"path\",\"size\""),
        HANDLE_TOOL(read_status,"Collect read or exact-path stat status",R,status),
        HANDLE_TOOL(write_status,"Collect upload status",W,status),
        TOOL(read,"Read or replay one chunk (canonical padded base64)",R,read_chunk,read_keys,
             HANDLE "," OFFSET ",\"max_bytes\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":262144}",
             "\"handle\",\"offset\",\"max_bytes\""),
        TOOL(write,"Stage or replay one chunk (canonical padded base64)",W,write_chunk,write_keys,
             HANDLE "," OFFSET ",\"data\":{\"type\":\"string\",\"minLength\":4,\"maxLength\":349528}",
             "\"handle\",\"offset\",\"data\""),
        HANDLE_TOOL(finish_read,"Close an export handle",R,finish),
        HANDLE_TOOL(commit_write,"Publish a complete staged upload without replacement",W,finish),
        HANDLE_TOOL(cancel_read,"Cancel a read",R,cancel),
        HANDLE_TOOL(cancel_write,"Cancel an upload",W,cancel),
    };
    if (!ready) return 0;
    for (size_t i = 0; i < sizeof(tools)/sizeof(*tools); ++i) {
        uint32_t feature = tools[i].feature;
        if (feature && !(ready & feature)) continue;
        MdMcpTool tool = {.name = tools[i].name, .description = tools[i].description,
            .input_schema = cJSON_Parse(tools[i].schema), .userdata = services, .required_caps = MD_CAP_AGENT,
            .argument_keys = tools[i].keys, .argument_count = tools[i].count, .required_arguments = tools[i].count,
            .required_feature = feature ? feature : ready,
            .select_feature = feature ? NULL : roots_feature, .contextual = tools[i].call,
            .large_reply = tools[i].call == read_chunk};
        if (!tool.input_schema || md_mcp_server_register_tool(server, &tool)) {
            cJSON_Delete(tool.input_schema);
            return -1; /* caller destroys unpublished bridge */
        }
    }
    return 0;
}
