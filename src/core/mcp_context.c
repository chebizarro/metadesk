#include "mcp_context.h"
#include "mcp_resources.h"
#include "md_time.h"

#include <openssl/rand.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define OP_LIMIT 16
#define PRINCIPAL_LIMIT 4
#define BUILD_LIMIT 4
#define MEDIA_LIMIT 2
#define RESOURCE_LIMIT 2
#define TOMBSTONE_LIMIT 32
/* Active operations plus the independent per-service retention budgets. */
#define TABLE_LIMIT (OP_LIMIT + 2 * MEDIA_LIMIT + 2 * TOMBSTONE_LIMIT)
#define MEDIA_RETAIN_MS 30000
#define TERMINAL_RETAIN_MS 60000
#define FILE_IDLE_MS 60000
#define SHELL_IDLE_MS 300000
#define SERVICE_LIFETIME_MS 1800000

struct MdMcpBlob {
    atomic_uint refs;
    char *json;
    size_t len;
    uint64_t screenshot_geometry;
    bool open, complete;
    MdMcpBlob *tombstone, *linked_resource;
    void *delivery_data;
    void (*delivered)(void *, const MdMcpCaller *);
    void (*destroy_delivery)(void *);
};

struct MdMcpLease {
    MdMcpCaller owner;
    uint64_t serial;
    char handle[33];
    int64_t deadline, expires, hard_limit, payload_expires;
    bool running, large, retired, open, closed, reported, one_shot, resource_revoked;
    MdMcpCode error;
    MdMcpBlob *result;
    MdMcpWork work;
    void *data;
    void (*destroy)(void *);
    void (*interrupt)(void *); /* guarded by ctx->mu */
};

typedef struct {
    MdMcpCaller owner;
    MdMcpBlob *blob;
    char handle[33];
    int64_t expires;
    uint64_t order;
} ImageResource;

struct MdMcpContext {
    MdMcpContextConfig config;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t reaper;
    bool stopping;
    unsigned workers, builds;
    uint64_t next, projection, resource_order;
    MdMcpLease ops[TABLE_LIMIT];
    MdMcpCaller dispatch[OP_LIMIT];
    ImageResource resources[RESOURCE_LIMIT];
};

static int64_t now_ms(const MdMcpContext *ctx)
{
    return ctx->config.now_ms ? ctx->config.now_ms(ctx->config.clock_data) : md_now_ms();
}

static void blob_release(MdMcpBlob *blob)
{
    if (blob && atomic_fetch_sub(&blob->refs, 1) == 1) {
        blob_release(blob->tombstone);
        blob_release(blob->linked_resource);
        if (blob->destroy_delivery) blob->destroy_delivery(blob->delivery_data);
        cJSON_free(blob->json);
        free(blob);
    }
}

static bool is_media(uint32_t feature)
{
    return (feature & (MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_RECORD)) != 0;
}

static bool is_file(uint32_t feature)
{
    return (feature & (MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE)) != 0;
}

static int64_t idle_budget(uint32_t feature)
{
    return feature == MD_FEATURE_SHELL ? SHELL_IDLE_MS : FILE_IDLE_MS;
}

static void interrupt_work(MdMcpLease *op)
{
    if (op->interrupt) {
        op->interrupt(op->data);
        op->interrupt = NULL;
    }
}

static void report(MdMcpLease *op, bool started)
{
    if (op->reported == started) return;
    op->reported = started;
    const MdMcpContextConfig *cfg = &op->owner.context->config;
    if (cfg->providers && cfg->providers->operation)
        cfg->providers->operation(cfg->provider_context, op->owner.required_feature,
                                  op->serial, &op->owner, started);
}

static void retire(MdMcpLease *op)
{
    interrupt_work(op);
    report(op, false);
    blob_release(op->result);
    op->result = NULL;
    op->retired = true;
    if (!op->running) op->serial = 0;
}

static bool same_owner(const MdMcpCaller *a, const MdMcpCaller *b)
{
    return a->context == b->context && a->provenance == b->provenance &&
        (a->provenance == MD_MCP_STDIO ? a->connection == b->connection :
         !strcmp(a->pubkey, b->pubkey));
}

static MdMcpCode blob_fence(const MdMcpContext *ctx, const MdMcpBlob *blob);

static void clear_resource(ImageResource *res)
{
    blob_release(res->blob);
    *res = (ImageResource){0};
}

static void publish_resource(MdMcpContext *ctx, const MdMcpLease *op, int64_t now)
{
    MdMcpBlob *blob = op->result->linked_resource;
    if (!blob || op->resource_revoked) return;
    ImageResource *slot = &ctx->resources[0];
    for (size_t i = 0; i < RESOURCE_LIMIT; ++i) {
        ImageResource *res = &ctx->resources[i];
        if (res->blob == blob) return; /* delivery cannot extend retention */
        if (!res->blob || (slot->blob && res->order < slot->order)) slot = res;
    }
    clear_resource(slot);
    atomic_fetch_add(&blob->refs, 1);
    slot->owner = op->owner; /* retained owner key has no transport pointers */
    slot->blob = blob;
    slot->expires = now + MEDIA_RETAIN_MS;
    slot->order = ++ctx->resource_order;
    memcpy(slot->handle, op->handle, sizeof(slot->handle));
    pthread_cond_broadcast(&ctx->cv);
}

static void expire(MdMcpContext *ctx, int64_t now)
{
    for (size_t i = 0; i < RESOURCE_LIMIT; ++i) {
        ImageResource *res = &ctx->resources[i];
        if (res->blob && (now >= res->expires || blob_fence(ctx, res->blob))) clear_resource(res);
    }
    for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *op = &ctx->ops[i];
        if (!op->serial || op->retired) continue;
        if (op->expires && now >= op->expires) retire(op);
        else if (op->payload_expires && now >= op->payload_expires) {
            MdMcpBlob *old = op->result;
            op->result = old->tombstone;
            atomic_fetch_add(&op->result->refs, 1);
            op->payload_expires = 0;
            blob_release(old);
        } else if (op->running && !op->expires && now >= op->deadline) {
            interrupt_work(op);
            op->error = MD_MCP_TIMEOUT;
            op->expires = now + (is_media(op->owner.required_feature) ? MEDIA_RETAIN_MS : TERMINAL_RETAIN_MS);
        }
    }
}

static void *reap(void *data)
{
    MdMcpContext *ctx = data;
    pthread_mutex_lock(&ctx->mu);
    while (!ctx->stopping) {
        int64_t now = now_ms(ctx);
        expire(ctx, now);
        int64_t next = INT64_MAX;
        for (size_t i = 0; i < RESOURCE_LIMIT; ++i)
            if (ctx->resources[i].blob && ctx->resources[i].expires < next)
                next = ctx->resources[i].expires;
        for (size_t i = 0; i < TABLE_LIMIT; ++i) {
            MdMcpLease *op = &ctx->ops[i];
            if (!op->serial || op->retired) continue;
            int64_t when = op->expires ? op->expires : op->deadline;
            if (when < next) next = when;
            if (op->payload_expires && op->payload_expires < next) next = op->payload_expires;
        }
        if (next == INT64_MAX) pthread_cond_wait(&ctx->cv, &ctx->mu);
        else md_cond_timedwait_until(&ctx->cv, &ctx->mu,
            md_monotonic_ns() + (uint64_t)(next - now) * 1000000u);
    }
    pthread_mutex_unlock(&ctx->mu);
    return NULL;
}

MdMcpContext *md_mcp_context_create(const MdMcpContextConfig *config)
{
    MdMcpContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->config = *config;
    /* CLI callers can copy IDs independently of the snapshot generation.
     * Don't reuse the same sequence on the next host run. */
    if (config->providers && config->providers->operation) {
        if (RAND_bytes((unsigned char *)&ctx->next, sizeof(ctx->next)) != 1) goto fail;
        ctx->next &= UINT64_C(0x3fffffffffffffff);
    }
    if (pthread_mutex_init(&ctx->mu, NULL)) goto fail;
    if (md_cond_init_monotonic(&ctx->cv)) goto fail_mu;
    if (pthread_create(&ctx->reaper, NULL, reap, ctx)) goto fail_cv;
    return ctx;
fail_cv:
    pthread_cond_destroy(&ctx->cv);
fail_mu:
    pthread_mutex_destroy(&ctx->mu);
fail:
    free(ctx);
    return NULL;
}

static void revoke_provider(MdMcpContext *ctx, const MdMcpCaller *owner,
                            uint32_t features, MdMcpLiveFeatures lookup, void *data)
{
    const MdMcpHostProviders *p = ctx->config.providers;
    if (p && p->revoke) p->revoke(ctx->config.provider_context, ctx, owner, features, lookup, data);
}

void md_mcp_context_stop(MdMcpContext *ctx)
{
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    if (!ctx->stopping) revoke_provider(ctx, NULL, MD_FEATURE_ALL, NULL, NULL);
    ctx->stopping = true;
    for (size_t i = 0; i < RESOURCE_LIMIT; ++i) clear_resource(&ctx->resources[i]);
    for (size_t i = 0; i < TABLE_LIMIT; ++i) retire(&ctx->ops[i]);
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
}

bool md_mcp_context_wait_idle(MdMcpContext *ctx, int64_t deadline_ms)
{
    pthread_mutex_lock(&ctx->mu);
    while (ctx->workers && md_now_ms() < deadline_ms)
        md_cond_timedwait_until(&ctx->cv, &ctx->mu, (uint64_t)deadline_ms * 1000000u);
    bool idle = !ctx->workers;
    pthread_mutex_unlock(&ctx->mu);
    return idle;
}

void md_mcp_context_destroy(MdMcpContext *ctx)
{
    if (!ctx) return;
    md_mcp_context_stop(ctx);
    pthread_mutex_lock(&ctx->mu);
    while (ctx->workers) pthread_cond_wait(&ctx->cv, &ctx->mu);
    pthread_mutex_unlock(&ctx->mu);
    pthread_join(ctx->reaper, NULL);
    pthread_cond_destroy(&ctx->cv);
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
}

static bool connected(const MdMcpCaller *caller)
{
    return !caller->connected || caller->connected(caller->transport);
}

/* Never hold ctx->mu while reading a provider projection. The provider's
 * commit path can hold its own lock when it enters md_mcp_context_project. */
static uint32_t caller_authority(const MdMcpCaller *caller)
{
    if (!caller->context || !(caller->caps & MD_CAP_AGENT) || !connected(caller)) return 0;
    const MdMcpContextConfig *cfg = &caller->context->config;
    uint32_t authority = 0;
    if (caller->provenance == MD_MCP_STDIO && caller->connection)
        authority = cfg->stdio;
    else if (caller->provenance == MD_MCP_LIVE_NIP98 && cfg->live_features)
        authority = cfg->live_features(caller->pubkey, caller->required_caps | MD_CAP_AGENT, cfg->live_data);
    return authority && cfg->providers && cfg->providers->ready ?
        authority & cfg->enabled & MD_FEATURE_ALL & cfg->providers->ready(cfg->provider_context) : 0;
}

void md_mcp_caller_refresh(MdMcpCaller *caller)
{
    MdMcpContext *ctx = caller->context;
    caller->features = 0;
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    caller->projection = ctx->projection;
    pthread_mutex_unlock(&ctx->mu);
    uint32_t authority = caller_authority(caller);
    pthread_mutex_lock(&ctx->mu);
    if (!ctx->stopping && caller->projection == ctx->projection)
        caller->features = authority;
    pthread_mutex_unlock(&ctx->mu);
}

static uint32_t no_live_features(const char *pubkey, uint32_t caps, void *data)
{
    (void)pubkey; (void)caps; (void)data;
    return 0;
}

void md_mcp_context_project(MdMcpContext *ctx, MdMcpLiveFeatures lookup, void *data)
{
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    ++ctx->projection;
    for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *op = &ctx->ops[i];
        if (!op->serial || op->retired || op->owner.provenance != MD_MCP_LIVE_NIP98) continue;
        if (!lookup || !(lookup(op->owner.pubkey, op->owner.required_caps, data) & op->owner.required_feature))
            retire(op);
    }
    for (size_t i = 0; i < RESOURCE_LIMIT; ++i) {
        ImageResource *res = &ctx->resources[i];
        if (res->blob && res->owner.provenance == MD_MCP_LIVE_NIP98 &&
            (!lookup || !(lookup(res->owner.pubkey, res->owner.required_caps, data) & MD_FEATURE_SCREENSHOT)))
            clear_resource(res);
    }
    revoke_provider(ctx, NULL, MD_FEATURE_ALL, lookup ? lookup : no_live_features, data);
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
}

void md_mcp_context_invalidate(MdMcpContext *ctx, uint32_t features)
{
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    ++ctx->projection;
    for (size_t i = 0; i < TABLE_LIMIT; ++i)
        if (ctx->ops[i].serial && (ctx->ops[i].owner.required_feature & features))
            retire(&ctx->ops[i]);
    if (features & MD_FEATURE_SCREENSHOT)
        for (size_t i = 0; i < RESOURCE_LIMIT; ++i) clear_resource(&ctx->resources[i]);
    revoke_provider(ctx, NULL, features, NULL, NULL);
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
}

bool md_mcp_context_invalidate_operation(MdMcpContext *ctx, uint32_t feature, uint64_t id)
{
    if (!ctx || !id) return false;
    bool stopped = false;
    pthread_mutex_lock(&ctx->mu);
    for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *op = &ctx->ops[i];
        if (op->serial != id || op->retired || op->owner.required_feature != feature) continue;
        retire(op);
        stopped = true;
        pthread_cond_broadcast(&ctx->cv);
        break;
    }
    pthread_mutex_unlock(&ctx->mu);
    return stopped;
}

/* Ordered with publication; a late write ack cannot restore a revoked link. */
static void revoke_resources(const MdMcpCaller *caller)
{
    MdMcpContext *ctx = caller->context;
    for (size_t i = 0; i < RESOURCE_LIMIT; ++i)
        if (ctx->resources[i].blob && same_owner(caller, &ctx->resources[i].owner))
            clear_resource(&ctx->resources[i]);
    for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *op = &ctx->ops[i];
        if (op->serial && op->one_shot && same_owner(caller, &op->owner))
            op->resource_revoked = true;
    }
}

void md_mcp_caller_revoke_resources(const MdMcpCaller *caller)
{
    MdMcpContext *ctx = caller->context;
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    revoke_resources(caller);
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
}

void md_mcp_caller_disconnect(const MdMcpCaller *caller)
{
    MdMcpContext *ctx = caller->context;
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    for (size_t i = 0; i < TABLE_LIMIT; ++i)
        if (ctx->ops[i].serial && same_owner(caller, &ctx->ops[i].owner))
            retire(&ctx->ops[i]);
    revoke_resources(caller);
    revoke_provider(ctx, caller, MD_FEATURE_ALL, NULL, NULL);
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
}

bool md_mcp_args_exact(const cJSON *args, const char *const *keys,
                       size_t required, size_t count)
{
    if (!cJSON_IsObject(args) || required > count || count > 64) return false;
    uint64_t seen = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, args) {
        size_t i = 0;
        while (i < count && strcmp(item->string, keys[i])) ++i;
        if (i == count || (seen & (UINT64_C(1) << i))) return false;
        seen |= UINT64_C(1) << i;
    }
    uint64_t mask = required == 64 ? UINT64_MAX : (UINT64_C(1) << required) - 1;
    return (seen & mask) == mask;
}

static bool authorized(const MdMcpCaller *caller)
{
    uint32_t feature = caller->required_feature;
    return caller->context && connected(caller) && (caller->caps & MD_CAP_AGENT) && feature &&
        !(feature & (feature - 1)) && !(feature & ~caller->features) &&
        (caller->provenance == MD_MCP_STDIO || caller->provenance == MD_MCP_LIVE_NIP98) &&
        !(caller->required_caps & ~caller->caps);
}

MdMcpOutcome md_mcp_caller_commit(const MdMcpCaller *caller, const cJSON *args,
    void *data, MdMcpOutcome (*commit)(const MdMcpCaller *, const cJSON *, void *))
{
    MdMcpOutcome out = {.code = MD_MCP_DENIED};
    if (!authorized(caller)) return out;
    MdMcpContext *ctx = caller->context;
    pthread_mutex_lock(&ctx->mu);
    if (!ctx->stopping && connected(caller) && caller->projection == ctx->projection)
        out = commit(caller, args, data);
    pthread_mutex_unlock(&ctx->mu);
    return out;
}

bool md_mcp_lease_valid(const MdMcpLease *lease)
{
    MdMcpCaller caller = lease->owner;
    caller.features = caller_authority(&caller);
    MdMcpContext *ctx = caller.context;
    pthread_mutex_lock(&ctx->mu);
    /* The lease already exists: ordered retirement, not unrelated epoch
     * changes, fences a grant reduction racing the authority lookup. */
    bool valid = authorized(&caller) && !lease->retired && !lease->closed && !ctx->stopping &&
        now_ms(ctx) < lease->deadline;
    pthread_mutex_unlock(&ctx->mu);
    return valid;
}

bool md_mcp_lease_before_deadline(const MdMcpLease *lease)
{
    return now_ms(lease->owner.context) < lease->deadline;
}

const char *md_mcp_lease_handle(const MdMcpLease *lease)
{
    return lease->handle;
}

static void retain_result(MdMcpContext *ctx, MdMcpLease *op)
{
    uint32_t feature = op->owner.required_feature;
    bool media = is_media(feature);
    unsigned limit = media ? MEDIA_LIMIT : TOMBSTONE_LIMIT;
    unsigned retained = 0;
    MdMcpLease *oldest = NULL;
    for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *other = &ctx->ops[i];
        if (other == op || !other->serial || !other->expires || other->retired || other->open || other->one_shot) continue;
        uint32_t other_feature = other->owner.required_feature;
        if (other_feature != feature && !(is_file(feature) && is_file(other_feature))) continue;
        ++retained;
        if (!oldest || other->expires < oldest->expires) oldest = other;
    }
    if (retained >= limit) retire(oldest);
}

void md_mcp_blob_screenshot_fence(MdMcpBlob *blob, uint64_t geometry)
{
    if (blob) blob->screenshot_geometry = geometry;
}

static MdMcpCode blob_fence(const MdMcpContext *ctx, const MdMcpBlob *blob)
{
    if (!blob || !blob->screenshot_geometry) return MD_MCP_OK;
    const MdMcpHostProviders *providers = ctx->config.providers;
    uint64_t geometry = providers && providers->screenshot_geometry ?
        providers->screenshot_geometry(ctx->config.provider_context) : 0;
    if (!geometry) return MD_MCP_SOURCE_LOST;
    return geometry == blob->screenshot_geometry ? MD_MCP_OK : MD_MCP_STALE_GEOMETRY;
}

static void *run_operation(void *data)
{
    MdMcpLease *op = data;
    MdMcpContext *ctx = op->owner.context;
    MdMcpBlob *blob = md_mcp_lease_valid(op) ? op->work(op, op->data) : NULL;
    pthread_mutex_lock(&ctx->mu);
    op->interrupt = NULL;
    pthread_mutex_unlock(&ctx->mu);
    if (op->destroy) op->destroy(op->data);
    bool valid = md_mcp_lease_valid(op);
    pthread_mutex_lock(&ctx->mu);
    op->running = false;
    if (op->large) --ctx->builds;
    --ctx->workers;
    int64_t now = now_ms(ctx);
    expire(ctx, now);
    const MdMcpHostProviders *providers = ctx->config.providers;
    if (valid && providers && providers->commit_ready)
        valid = (providers->commit_ready(ctx->config.provider_context) & op->owner.required_feature) != 0;
    if (op->retired || (!op->closed && !valid && now < op->deadline)) retire(op);
    else if (!op->closed) {
        uint32_t f = op->owner.required_feature;
        if (now >= op->deadline) op->error = MD_MCP_TIMEOUT;
        else if (!blob) op->error = MD_MCP_IO_ERROR;
        else if ((op->error = blob_fence(ctx, blob)) == MD_MCP_OK) {
            op->result = blob;
            op->open = blob->open;
            if (blob->tombstone) op->payload_expires = now + MEDIA_RETAIN_MS;
            blob = NULL;
        }
        if (op->open) {
            op->expires = now + idle_budget(f);
            if (op->expires > op->hard_limit) op->expires = op->hard_limit;
        } else {
            if (!op->one_shot) retain_result(ctx, op);
            if (!op->expires) op->expires = now + (is_media(f) ? MEDIA_RETAIN_MS : TERMINAL_RETAIN_MS);
        }
    }
    if (!op->open || op->retired) report(op, false);
    blob_release(blob);
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
    return NULL;
}

static MdMcpOutcome status(const MdMcpLease *op, const char *state, MdMcpCode code)
{
    MdMcpOutcome out = { .state = state, .code = code };
    if (op) {
        memcpy(out.handle, op->handle, sizeof(out.handle));
        out.operation = op->serial;
    }
    return out;
}

MdMcpOutcome md_mcp_operation_begin(const MdMcpCaller *caller, unsigned duration_ms,
                                    bool large, MdMcpWork work, void *data,
                                    void (*destroy)(void *))
{
    return md_mcp_operation_begin_notify(caller, duration_ms, large, work, data, destroy, NULL);
}

static MdMcpOutcome operation_begin(const MdMcpCaller *caller, unsigned duration_ms,
                                           unsigned one_shot_ms, bool large, MdMcpWork work, void *data,
                                           void (*destroy)(void *), void (*interrupt)(void *))
{
    if (!authorized(caller)) return status(NULL, NULL, MD_MCP_DENIED);
    uint32_t f = caller->required_feature;
    if (!work || (one_shot_ms && (f != MD_FEATURE_SCREENSHOT || one_shot_ms > 13000)) || (!is_media(f) && !is_file(f) && f != MD_FEATURE_SHELL) ||
        (f == MD_FEATURE_AUDIO_RECORD && (duration_ms < 100 || duration_ms > 10000)) ||
        (f != MD_FEATURE_AUDIO_RECORD && duration_ms))
        return status(NULL, NULL, MD_MCP_INVALID_ARGS);
    /* One-call replies already hold a large dispatch slot through transport
     * delivery. Do not double-charge its worker or release the budget early. */
    large = !one_shot_ms && (large || is_media(f));
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return status(NULL, NULL, MD_MCP_UNAVAILABLE);
    char handle[33] = {0};
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        handle[2*i] = "0123456789abcdef"[bytes[i] >> 4];
        handle[2*i+1] = "0123456789abcdef"[bytes[i] & 15];
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return status(NULL, NULL, MD_MCP_UNAVAILABLE);
    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED)) {
        pthread_attr_destroy(&attr);
        return status(NULL, NULL, MD_MCP_UNAVAILABLE);
    }
    MdMcpContext *ctx = caller->context;
    pthread_mutex_lock(&ctx->mu);
    int64_t now = now_ms(ctx);
    expire(ctx, now);
    MdMcpLease *slot = NULL;
    unsigned principal = 0, active = 0;
    for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *op = &ctx->ops[i];
        if (!op->serial) { if (!slot) slot = op; continue; }
        if (op->running || op->open) {
            ++active;
            if (same_owner(caller, &op->owner)) ++principal;
        }
        if (!strcmp(handle, op->handle)) { slot = NULL; break; }
    }
    MdMcpOutcome out = status(NULL, NULL, MD_MCP_BUSY);
    if (ctx->stopping || !connected(caller) || caller->projection != ctx->projection)
        out.code = MD_MCP_DENIED;
    else if (slot && active < OP_LIMIT && principal < PRINCIPAL_LIMIT &&
             (!large || ctx->builds < BUILD_LIMIT) &&
             ctx->next < INT64_MAX) {
        int64_t budget = one_shot_ms ? one_shot_ms : (is_media(f) ? 2000 + duration_ms : idle_budget(f));
        *slot = (MdMcpLease){ .owner = *caller, .serial = ++ctx->next,
            .deadline = now + budget, .hard_limit = now + SERVICE_LIFETIME_MS, .running = true, .large = large,
            .work = work, .data = data, .destroy = destroy, .interrupt = interrupt, .one_shot = one_shot_ms != 0 };
        slot->owner.connected = NULL;
        slot->owner.transport = NULL;
        memcpy(slot->handle, handle, sizeof(handle));
        pthread_t thread;
        if (!pthread_create(&thread, &attr, run_operation, slot)) {
            report(slot, true);
            ++ctx->workers;
            if (large) ++ctx->builds;
            out = status(slot, "pending", MD_MCP_OK);
            pthread_cond_broadcast(&ctx->cv);
        } else {
            *slot = (MdMcpLease){0};
            out.code = MD_MCP_UNAVAILABLE;
        }
    }
    pthread_mutex_unlock(&ctx->mu);
    pthread_attr_destroy(&attr);
    return out;
}

MdMcpOutcome md_mcp_operation_begin_notify(const MdMcpCaller *caller, unsigned duration_ms,
    bool large, MdMcpWork work, void *data, void (*destroy)(void *), void (*interrupt)(void *))
{
    return operation_begin(caller, duration_ms, 0, large, work, data, destroy, interrupt);
}

MdMcpOutcome md_mcp_operation_one_shot(const MdMcpCaller *caller, unsigned budget_ms,
    MdMcpWork work, void *data, void (*destroy)(void *), void (*interrupt)(void *))
{
    MdMcpOutcome out = budget_ms ? operation_begin(caller, 0, budget_ms, false, work, data, destroy, interrupt)
                                : status(NULL, NULL, MD_MCP_INVALID_ARGS);
    if (out.code) {
        if (destroy) destroy(data);
        return out;
    }
    out.deferred = true;
    out.handle[0] = '\0';
    return out;
}

void md_mcp_reply_complete(MdMcpReply *reply)
{
    if (!reply->outcome.deferred) return;
    const MdMcpCaller *caller = &reply->caller;
    MdMcpContext *ctx = caller->context;
    uint64_t serial = reply->outcome.operation;
    MdMcpOutcome out = status(NULL, NULL, MD_MCP_CANCELLED);
    pthread_mutex_lock(&ctx->mu);
    for (size_t i = 0; i < TABLE_LIMIT; i++) {
        MdMcpLease *op = &ctx->ops[i];
        if (op->serial != serial) continue;
        while (op->serial == serial && !op->retired && op->running && connected(caller)) {
            int64_t remaining = op->deadline - now_ms(ctx);
            if (remaining <= 0) break;
            md_cond_timedwait_until(&ctx->cv, &ctx->mu, md_monotonic_ns() + (uint64_t)remaining * 1000000u);
        }
        if (op->serial != serial || op->retired) break;
        if (!connected(caller) || op->running) {
            out.code = connected(caller) ? MD_MCP_TIMEOUT : MD_MCP_CANCELLED;
            retire(op);
        } else {
            out = status(op, NULL, op->error);
            out.handle[0] = '\0';
            if (op->result) {
                out.blob = op->result;
                atomic_fetch_add(&out.blob->refs, 1);
            }
        }
        break;
    }
    pthread_mutex_unlock(&ctx->mu);
    reply->outcome = out;
}

typedef enum { TAKE, CANCEL, PROGRESS } LookupAction;

static MdMcpOutcome lookup(const MdMcpCaller *caller, const char *handle, LookupAction action)
{
    if (!authorized(caller)) return status(NULL, NULL, MD_MCP_DENIED);
    if (!handle || strlen(handle) != 32 || strspn(handle, "0123456789abcdef") != 32)
        return status(NULL, NULL, MD_MCP_INVALID_ARGS);
    MdMcpContext *ctx = caller->context;
    pthread_mutex_lock(&ctx->mu);
    expire(ctx, now_ms(ctx));
    MdMcpOutcome out = status(NULL, NULL, MD_MCP_NOT_FOUND);
    if (ctx->stopping || !connected(caller) || caller->projection != ctx->projection) out.code = MD_MCP_DENIED;
    else for (size_t i = 0; i < TABLE_LIMIT; ++i) {
        MdMcpLease *op = &ctx->ops[i];
        if (!op->serial || op->retired || op->one_shot || op->owner.required_feature != caller->required_feature ||
            !same_owner(caller, &op->owner) || strcmp(handle, op->handle)) continue;
        if (action == PROGRESS) {
            if (!op->open) break;
            int64_t until = now_ms(ctx) + idle_budget(op->owner.required_feature);
            op->expires = until < op->hard_limit ? until : op->hard_limit;
            pthread_cond_broadcast(&ctx->cv);
            out.code = MD_MCP_OK;
            break;
        }
        MdMcpCode fence = action == TAKE ? blob_fence(ctx, op->result) : MD_MCP_OK;
        if (fence) {
            op->error = fence;
            blob_release(op->result);
            op->result = NULL;
        }
        out = status(op, op->closed ? "closed" : "pending", op->error);
        if (action == CANCEL && !(op->result && op->result->complete)) {
            out = status(op, "closed", MD_MCP_OK);
            if (is_media(op->owner.required_feature)) {
                retire(op);
                out.operation = 0;
            } else if (!op->closed) {
                interrupt_work(op);
                retain_result(ctx, op);
                report(op, false);
                op->open = false;
                op->closed = true;
                op->error = MD_MCP_OK;
                op->expires = now_ms(ctx) + TERMINAL_RETAIN_MS;
                op->payload_expires = 0;
                blob_release(op->result);
                op->result = NULL;
                pthread_cond_broadcast(&ctx->cv);
            }
        } else if (op->result) {
            out.blob = op->result;
            atomic_fetch_add(&out.blob->refs, 1);
        }
        break;
    }
    pthread_mutex_unlock(&ctx->mu);
    return out;
}

MdMcpOutcome md_mcp_operation_take(const MdMcpCaller *caller, const char *handle)
{
    return lookup(caller, handle, TAKE);
}

MdMcpOutcome md_mcp_operation_cancel(const MdMcpCaller *caller, const char *handle)
{
    return lookup(caller, handle, CANCEL);
}

MdMcpCode md_mcp_operation_progress(const MdMcpCaller *caller, const char *handle)
{
    return lookup(caller, handle, PROGRESS).code;
}

static const struct { const char *code, *message; } errors[] = {
    [MD_MCP_DENIED] = {"denied", "Feature permission denied"},
    [MD_MCP_UNAVAILABLE] = {"unavailable", "Feature unavailable"},
    [MD_MCP_BUSY] = {"busy", "Operation capacity exhausted"},
    [MD_MCP_INVALID_ARGS] = {"invalid_args", "Invalid operation arguments"},
    [MD_MCP_NOT_FOUND] = {"not_found", "Operation not found"},
    [MD_MCP_STALE_GEOMETRY] = {"stale_geometry", "Source geometry changed"},
    [MD_MCP_TOO_LARGE] = {"too_large", "Result exceeds the size limit"},
    [MD_MCP_OFFSET_CONFLICT] = {"offset_conflict", "Unexpected offset"},
    [MD_MCP_TIMEOUT] = {"timeout", "Operation timed out"},
    [MD_MCP_CANCELLED] = {"cancelled", "Operation cancelled"},
    [MD_MCP_SOURCE_LOST] = {"source_lost", "Source lost"},
    [MD_MCP_IO_ERROR] = {"io_error", "Operation failed"},
    [MD_MCP_NAME_EXISTS] = {"name_exists", "Name already exists"},
    [MD_MCP_PROCESS_FAILED] = {"process_failed", "Process failed"},
    [MD_MCP_ROOT_NOT_WRITABLE] = {"root_not_writable", "The host root is not writable"},
    [MD_MCP_STOPPED_BY_OWNER] = {"stopped_by_owner", "File transfer stopped by the host owner"},
    [MD_MCP_STALE_TARGET] = {"stale_target", "Target is absent, moved, or no longer verifiable; observe again"},
    [MD_MCP_HUMAN_ACTIVE] = {"human_active", "Agent input is paused while the viewer is active"},
    [MD_MCP_INPUT_RELEASE_FAILED] = {"input_release_failed", "Agent input is blocked until held input can be released"},
    [MD_MCP_INPUT_RECOVERED] = {"input_recovered", "Held input was released; this request did not inject"},
};

const char *md_mcp_code_name(MdMcpCode code)
{
    return code > MD_MCP_OK && (unsigned)code < sizeof(errors)/sizeof(errors[0]) ?
        errors[code].code : errors[MD_MCP_IO_ERROR].code;
}

const char *md_mcp_code_message(MdMcpCode code)
{
    return code > MD_MCP_OK && (unsigned)code < sizeof(errors)/sizeof(errors[0]) ?
        errors[code].message : errors[MD_MCP_IO_ERROR].message;
}

static char *result_json(const MdMcpOutcome *out, cJSON *meta,
                         const char *type, const char *mime, const char *encoded)
{
    MdMcpCode code = out->code;
    if ((unsigned)code >= sizeof(errors)/sizeof(errors[0])) code = MD_MCP_IO_ERROR;
    if (!cJSON_IsObject(meta)) { cJSON_Delete(meta); meta = cJSON_CreateObject(); }
    if (!meta) return NULL;
    const char *state = code ? "failed" : out->state;
    const char *reserved[] = { "state", "handle", "code", "message", "retry_after_ms" };
    for (size_t i = 0; i < sizeof(reserved)/sizeof(reserved[0]); ++i)
        cJSON_DeleteItemFromObjectCaseSensitive(meta, reserved[i]);
    bool ok = cJSON_AddStringToObject(meta, "state", state ? state : "ready") &&
        (!out->handle[0] || cJSON_AddStringToObject(meta, "handle", out->handle));
    if (code) ok = ok && cJSON_AddStringToObject(meta, "code", errors[code].code) &&
        cJSON_AddStringToObject(meta, "message", errors[code].message);
    else if (state && !strcmp(state, "pending"))
        ok = ok && cJSON_AddNumberToObject(meta, "retry_after_ms", 100);
    char *text = ok ? cJSON_PrintUnformatted(meta) : NULL;
    cJSON_Delete(meta);
    cJSON *result = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(result, "content");
    cJSON *item = arr ? cJSON_CreateObject() : NULL;
    if (item) cJSON_AddItemToArray(arr, item);
    ok = text && item && cJSON_AddStringToObject(item, "type", "text") &&
        cJSON_AddStringToObject(item, "text", text);
    if (code) ok = ok && cJSON_AddBoolToObject(result, "isError", true);
    else if (ok && type) {
        cJSON *media = cJSON_CreateObject();
        if (media) cJSON_AddItemToArray(arr, media);
        ok = media && cJSON_AddStringToObject(media, "type", type) &&
            cJSON_AddStringToObject(media, "mimeType", mime);
        if (ok && !strcmp(type, "resource_link"))
            ok = cJSON_AddStringToObject(media, "uri", encoded) &&
                cJSON_AddStringToObject(media, "name", "Metadesk screenshot");
        else if (ok) ok = cJSON_AddStringToObject(media, "data", encoded);
    }
    char *json = ok ? cJSON_PrintUnformatted(result) : NULL;
    cJSON_free(text);
    cJSON_Delete(result);
    return json;
}

/* Bounded check of RFC 4648 alphabet, padding and zero pad bits. */
MdMcpCode md_mcp_base64_size(const char *text, size_t limit, size_t *raw)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = strnlen(text, 4 * ((limit + 2) / 3) + 1);
    if (n > 4 * ((limit + 2) / 3)) return MD_MCP_TOO_LARGE;
    if (n % 4) return MD_MCP_INVALID_ARGS;
    size_t pad = 0, last = 0;
    if (n && text[n-1] == '=') {
        ++pad;
        if (text[n-2] == '=') ++pad;
    }
    for (size_t i = 0; i < n - pad; ++i) {
        const char *at = strchr(alphabet, text[i]);
        if (!at) return MD_MCP_INVALID_ARGS;
        last = (size_t)(at - alphabet);
    }
    if ((pad == 1 && (last & 3)) || (pad == 2 && (last & 15))) return MD_MCP_INVALID_ARGS;
    *raw = (n / 4) * 3 - pad;
    return *raw <= limit ? MD_MCP_OK : MD_MCP_TOO_LARGE;
}

static MdMcpBlob *new_blob(char *json)
{
    MdMcpBlob *blob = json ? calloc(1, sizeof(*blob)) : NULL;
    if (!blob) { cJSON_free(json); return NULL; }
    atomic_init(&blob->refs, 1);
    blob->json = json;
    blob->len = strlen(json);
    return blob;
}

MdMcpBlob *md_mcp_lease_result(const MdMcpLease *lease, const char *state,
                              MdMcpCode code, cJSON *metadata,
                              const char *mime, const char *base64, size_t raw_size)
{
    const char *type = NULL;
    uint32_t f = lease->owner.required_feature;
    if (!code && (!state || (strcmp(state, "ready") && strcmp(state, "open") &&
        strcmp(state, "complete") && strcmp(state, "closed")))) code = MD_MCP_INVALID_ARGS;
    if (!code && ((is_media(f) && strcmp(state, "ready")) ||
        (!is_media(f) && !strcmp(state, "ready")) ||
        (!is_file(f) && !strcmp(state, "complete")))) code = MD_MCP_INVALID_ARGS;
    if (!code && mime) {
        if (f == MD_FEATURE_SCREENSHOT && !strcmp(mime, "image/png")) {
            type = "image";
            if (raw_size > MD_MCP_PNG_MAX) code = MD_MCP_TOO_LARGE;
        } else if (f == MD_FEATURE_AUDIO_RECORD &&
                   (!strcmp(mime, "audio/wav") || !strcmp(mime, "audio/ogg"))) {
            type = "audio";
            if (raw_size >= MD_MCP_CLIP_LIMIT) code = MD_MCP_TOO_LARGE;
        } else code = MD_MCP_INVALID_ARGS;
        if (!code) {
            size_t decoded;
            code = base64 ? md_mcp_base64_size(base64, raw_size, &decoded) : MD_MCP_INVALID_ARGS;
            if (!code && decoded != raw_size) code = MD_MCP_INVALID_ARGS;
        }
    }
    if (!code && is_file(f)) {
        cJSON *size = cJSON_GetObjectItemCaseSensitive(metadata, "size");
        if (size && (!cJSON_IsNumber(size) || !isfinite(size->valuedouble) ||
            size->valuedouble < 0 || floor(size->valuedouble) != size->valuedouble))
            code = MD_MCP_INVALID_ARGS;
        else if (size && size->valuedouble > MD_MCP_FILE_MAX) code = MD_MCP_TOO_LARGE;
        if (!code && strcmp(state, "open")) {
            /* File terminal outcomes carry metadata only, never upload or
             * download bytes (not even under a different key). */
            cJSON *terminal = cJSON_CreateObject();
            if (size && terminal) cJSON_AddNumberToObject(terminal, "size", size->valuedouble);
            cJSON_Delete(metadata);
            metadata = terminal;
        }
    }
    cJSON *chunk = cJSON_GetObjectItemCaseSensitive(metadata, "data");
    if (!code && chunk) {
        size_t raw;
        if (!cJSON_IsString(chunk) || (!is_file(f) && f != MD_FEATURE_SHELL) ||
            (is_file(f) && strcmp(state, "open"))) code = MD_MCP_INVALID_ARGS;
        else code = md_mcp_base64_size(chunk->valuestring,
            is_file(f) ? MD_MCP_FILE_CHUNK_MAX : MD_MCP_PTY_CHUNK_MAX, &raw);
    }
    /* Only screenshot size failures carry trusted frame geometry. Other
     * errors must not publish worker metadata (paths, bytes, etc.). */
    if (code && !lease->one_shot) {
        cJSON *geometry = NULL;
        if (code == MD_MCP_TOO_LARGE && f == MD_FEATURE_SCREENSHOT) {
            const cJSON *w = cJSON_GetObjectItemCaseSensitive(metadata, "width");
            const cJSON *h = cJSON_GetObjectItemCaseSensitive(metadata, "height");
            const char *g = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(metadata, "geometry"));
            if (cJSON_IsNumber(w) && cJSON_IsNumber(h) && g && *g &&
                strlen(g) <= 20 && g[strspn(g, "0123456789")] == '\0') {
                geometry = cJSON_CreateObject();
                if (!cJSON_AddNumberToObject(geometry, "width", w->valuedouble) ||
                    !cJSON_AddNumberToObject(geometry, "height", h->valuedouble) ||
                    !cJSON_AddStringToObject(geometry, "geometry", g)) {
                    cJSON_Delete(geometry);
                    geometry = NULL;
                }
            }
        }
        cJSON_Delete(metadata);
        metadata = geometry;
    }
    MdMcpOutcome out = status(lease, state, code);
    if (lease->one_shot) out.handle[0] = '\0';
    MdMcpBlob *tombstone = NULL;
    if (!code && f == MD_FEATURE_SHELL && !strcmp(state, "closed")) {
        /* A closed shell may hand off its final output for 30 s. Only its
         * exit status survives in the remaining metadata-only tombstone. */
        cJSON *exit = cJSON_CreateObject();
        const char *keys[] = { "exit_code", "exit_signal" };
        for (size_t i = 0; i < sizeof(keys)/sizeof(keys[0]); ++i) {
            const cJSON *value = cJSON_GetObjectItemCaseSensitive(metadata, keys[i]);
            if (cJSON_IsNumber(value) || cJSON_IsNull(value))
                cJSON_AddItemToObject(exit, keys[i], cJSON_Duplicate(value, false));
        }
        tombstone = new_blob(result_json(&out, exit, NULL, NULL, NULL));
        if (!tombstone) out.code = MD_MCP_IO_ERROR;
    }
    MdMcpBlob *blob = new_blob(result_json(&out, metadata, type, mime, base64));
    if (blob && blob->len > MD_MCP_REPLY_MAX - 1024) {
        blob_release(blob);
        out.code = MD_MCP_TOO_LARGE;
        blob = new_blob(result_json(&out, NULL, NULL, NULL, NULL));
    }
    if (!blob || out.code) blob_release(tombstone);
    if (!blob) return NULL;
    blob->open = !out.code && !strcmp(state, "open");
    blob->complete = !out.code && !strcmp(state, "complete");
    if (!out.code) blob->tombstone = tombstone;
    return blob;
}

MdMcpBlob *md_mcp_lease_screenshot_link(const MdMcpLease *lease, cJSON *metadata,
    const char *base64, size_t raw_size, uint64_t geometry)
{
    size_t decoded;
    if (!geometry || !lease->one_shot || lease->owner.required_feature != MD_FEATURE_SCREENSHOT ||
        !base64 || !raw_size || raw_size > MD_MCP_PNG_MAX ||
        md_mcp_base64_size(base64, raw_size, &decoded) || decoded != raw_size) {
        cJSON_Delete(metadata);
        return NULL;
    }
    char uri[sizeof(MD_MCP_URI_COMPUTER_IMAGE) + 32] = MD_MCP_URI_COMPUTER_IMAGE;
    memcpy(uri + sizeof(MD_MCP_URI_COMPUTER_IMAGE) - 1, lease->handle, sizeof(lease->handle));
    MdMcpBlob *resource = new_blob(md_mcp_computer_image_contents(uri, base64));
    if (!resource || resource->len > MD_MCP_REPLY_MAX - 1024) {
        blob_release(resource);
        cJSON_Delete(metadata);
        return NULL;
    }
    MdMcpOutcome out = {.state = "ready"};
    MdMcpBlob *link = new_blob(result_json(&out, metadata, "resource_link", "image/png", uri));
    if (!link) { blob_release(resource); return NULL; }
    link->linked_resource = resource;
    link->screenshot_geometry = resource->screenshot_geometry = geometry;
    return link;
}

bool md_mcp_reply_reserve(MdMcpReply *reply, const MdMcpCaller *caller)
{
    MdMcpContext *ctx = caller->context;
    pthread_mutex_lock(&ctx->mu);
    unsigned free_slot = OP_LIMIT, principal = 0;
    for (unsigned i = 0; i < OP_LIMIT; ++i) {
        if (!ctx->dispatch[i].context) free_slot = i;
        else if (same_owner(caller, &ctx->dispatch[i])) ++principal;
    }
    bool ok = !ctx->stopping && connected(caller) &&
        free_slot < OP_LIMIT && principal < PRINCIPAL_LIMIT &&
        (!reply->large_build || ctx->builds < BUILD_LIMIT);
    if (ok) {
        if (reply->large_build) ++ctx->builds;
        ctx->dispatch[free_slot] = *caller;
        reply->dispatch_slot = free_slot + 1;
        reply->caller = *caller;
    }
    pthread_mutex_unlock(&ctx->mu);
    return ok;
}

int md_mcp_reply_init(MdMcpReply *reply, const MdJsonRpcId *id,
                      MdMcpOutcome outcome, const MdMcpCaller *caller)
{
    reply->outcome = outcome;
    if (caller) reply->caller = *caller;
    reply->prefix = md_jsonrpc_make_response(id, cJSON_CreateNull());
    if (!reply->prefix) { md_mcp_reply_clear(reply); return -1; }
    size_t n = strlen(reply->prefix);
    if (n < 5 || strcmp(reply->prefix + n - 5, "null}")) {
        md_mcp_reply_clear(reply);
        return -1;
    }
    reply->prefix[n - 5] = '\0';
    return 0;
}

int md_mcp_resource_reply(MdMcpReply *reply, const MdJsonRpcId *id,
    const MdMcpCaller *caller, const char *handle)
{
    MdMcpCaller bound = *caller;
    bound.required_caps = MD_CAP_AGENT | MD_CAP_INPUT;
    bound.required_feature = MD_FEATURE_SCREENSHOT;
    md_mcp_caller_refresh(&bound);
    MdMcpOutcome out = {.code = MD_MCP_NOT_FOUND};
    if (handle && authorized(&bound)) {
        reply->large_build = true;
        MdMcpContext *ctx = bound.context;
        if (md_mcp_reply_reserve(reply, &bound)) {
            pthread_mutex_lock(&ctx->mu);
            while (!ctx->stopping && connected(&bound) && bound.projection == ctx->projection) {
                int64_t now = now_ms(ctx);
                expire(ctx, now);
                for (size_t i = 0; i < RESOURCE_LIMIT; ++i) {
                    const ImageResource *res = &ctx->resources[i];
                    if (res->blob && same_owner(&bound, &res->owner) && !strcmp(res->handle, handle)) {
                        out = (MdMcpOutcome){.blob = res->blob};
                        atomic_fetch_add(&out.blob->refs, 1);
                        break;
                    }
                }
                if (out.blob) break;
                /* A POST may race the transport's write acknowledgement.
                 * Wait only for this owner's matching, completed link. */
                int64_t deadline = 0;
                for (size_t i = 0; i < TABLE_LIMIT; ++i) {
                    const MdMcpLease *op = &ctx->ops[i];
                    if (op->serial && !op->retired && !op->resource_revoked && op->result &&
                        op->result->linked_resource && same_owner(&bound, &op->owner) &&
                        !strcmp(op->handle, handle)) { deadline = op->expires; break; }
                }
                if (deadline <= now) break;
                if (md_cond_timedwait_until(&ctx->cv, &ctx->mu,
                    md_monotonic_ns() + (uint64_t)(deadline - now) * 1000000u) != 0) break;
            }
            pthread_mutex_unlock(&ctx->mu);
        }
    }
    if (md_mcp_reply_init(reply, id, out, &bound) != 0) return -1;
    reply->resource_error = md_jsonrpc_make_error_simple(id, MD_MCP_RESOURCE_NOT_FOUND, "Resource not found");
    if (reply->resource_error) return 0;
    md_mcp_reply_clear(reply);
    return -1;
}

static MdMcpCode delivery_code(const MdMcpReply *reply)
{
    if (!reply->caller.context || (reply->outcome.code && !reply->outcome.operation))
        return reply->outcome.code;
    MdMcpCaller caller = reply->caller;
    if (reply->outcome.operation) caller.features = caller_authority(&caller);
    else md_mcp_caller_refresh(&caller);
    MdMcpContext *ctx = caller.context;
    pthread_mutex_lock(&ctx->mu);
    expire(ctx, now_ms(ctx));
    MdMcpCode code = MD_MCP_OK;
    if (!authorized(&caller) || ctx->stopping ||
        (!reply->outcome.operation && caller.projection != ctx->projection))
        code = MD_MCP_DENIED;
    else if (reply->resource_error) {
        code = MD_MCP_NOT_FOUND;
        for (size_t i = 0; i < RESOURCE_LIMIT; ++i) {
            const ImageResource *res = &ctx->resources[i];
            if (res->blob && res->blob == reply->outcome.blob && same_owner(&caller, &res->owner)) {
                code = MD_MCP_OK; /* expire() already checked time and geometry */
                break;
            }
        }
    } else if (reply->outcome.operation) {
        code = MD_MCP_NOT_FOUND;
        for (size_t i = 0; i < TABLE_LIMIT; ++i)
            if (!ctx->ops[i].retired && ctx->ops[i].serial == reply->outcome.operation) {
                const MdMcpLease *op = &ctx->ops[i];
                MdMcpCode fence = blob_fence(ctx, reply->outcome.blob);
                if (fence) { code = fence; break; }
                if (reply->outcome.blob && op->result != reply->outcome.blob) break;
                if (op->resource_revoked && op->result && op->result->linked_resource) break;
                code = op->error == reply->outcome.code ? MD_MCP_OK : op->error;
                if (op->closed && (!reply->outcome.state || strcmp(reply->outcome.state, "closed")))
                    code = MD_MCP_CANCELLED;
                break;
            }
    } else if (!reply->outcome.payload_valid && caller.projection != reply->caller.projection)
        code = MD_MCP_DENIED;
    if (!code && reply->outcome.payload_valid && !reply->outcome.payload_valid(reply->outcome.payload))
        code = MD_MCP_CANCELLED;
    pthread_mutex_unlock(&ctx->mu);
    return code;
}

static char *join_reply(const char *prefix, const char *result, size_t len)
{
    size_t n = strlen(prefix);
    if (n > MD_MCP_REPLY_MAX || len + 1 > MD_MCP_REPLY_MAX - n) return NULL;
    char *body = malloc(n + len + 2);
    if (!body) return NULL;
    memcpy(body, prefix, n);
    memcpy(body + n, result, len);
    memcpy(body + n + len, "}", 2);
    return body;
}

bool md_mcp_reply_can_deliver(const MdMcpReply *reply)
{
    return delivery_code(reply) == MD_MCP_OK;
}

char *md_mcp_reply_render(MdMcpReply *reply, bool *guarded)
{
    if (guarded) *guarded = false;
    if (!reply->prefix) return NULL;
    md_mcp_reply_complete(reply);
    MdMcpCode code = delivery_code(reply);
    char *body = NULL;
    if (!code && reply->outcome.blob)
        body = join_reply(reply->prefix, reply->outcome.blob->json, reply->outcome.blob->len);
    else if (!code) {
        cJSON *metadata = reply->outcome.metadata ? reply->outcome.metadata(reply->outcome.payload) : NULL;
        MdMcpOutcome out = reply->outcome;
        if (out.metadata && !metadata) out.code = MD_MCP_IO_ERROR;
        char *result = result_json(&out, metadata, NULL, NULL, NULL);
        if (result) body = join_reply(reply->prefix, result, strlen(result));
        cJSON_free(result);
    }
    if (body) {
        code = delivery_code(reply);
        if (!code) {
            if (guarded) *guarded = reply->caller.context != NULL;
            return body;
        }
        free(body);
    }
    if (reply->resource_error) return strdup(reply->resource_error);
    MdMcpOutcome out = { .code = code ? code : MD_MCP_TOO_LARGE };
    char *result = result_json(&out, NULL, NULL, NULL, NULL);
    body = result ? join_reply(reply->prefix, result, strlen(result)) : NULL;
    cJSON_free(result);
    return body;
}

void md_mcp_blob_on_delivery(MdMcpBlob *blob, void *payload,
    void (*delivered)(void *, const MdMcpCaller *), void (*destroy)(void *))
{
    if (!blob) { if (destroy) destroy(payload); return; }
    blob->delivery_data = payload;
    blob->delivered = delivered;
    blob->destroy_delivery = destroy;
}

void md_mcp_reply_delivered(const MdMcpReply *reply)
{
    if (!reply || !reply->outcome.blob ||
        (!reply->outcome.blob->delivered && !reply->outcome.blob->linked_resource)) return;
    MdMcpCaller caller = reply->caller;
    caller.features = caller_authority(&caller);
    MdMcpContext *ctx = caller.context;
    pthread_mutex_lock(&ctx->mu);
    expire(ctx, now_ms(ctx));
    if (authorized(&caller) && !ctx->stopping && !blob_fence(ctx, reply->outcome.blob)) {
        for (size_t i = 0; i < TABLE_LIMIT; i++) {
            MdMcpLease *op = &ctx->ops[i];
            if (op->serial == reply->outcome.operation && !op->retired &&
                op->result == reply->outcome.blob && !op->error &&
                !(op->resource_revoked && op->result->linked_resource)) {
                publish_resource(ctx, op, now_ms(ctx));
                if (op->result->delivered) op->result->delivered(op->result->delivery_data, &caller);
                break;
            }
        }
    }
    pthread_mutex_unlock(&ctx->mu);
}

void md_mcp_reply_clear(MdMcpReply *reply)
{
    if (reply->dispatch_slot) {
        MdMcpContext *ctx = reply->caller.context;
        pthread_mutex_lock(&ctx->mu);
        if (reply->outcome.operation) for (size_t i = 0; i < TABLE_LIMIT; i++) {
            MdMcpLease *op = &ctx->ops[i];
            if (op->serial == reply->outcome.operation && op->one_shot) { retire(op); break; }
        }
        ctx->dispatch[reply->dispatch_slot - 1] = (MdMcpCaller){0};
        if (reply->large_build) --ctx->builds;
        pthread_cond_broadcast(&ctx->cv);
        pthread_mutex_unlock(&ctx->mu);
    }
    free(reply->prefix);
    free(reply->resource_error);
    blob_release(reply->outcome.blob);
    if (reply->outcome.free_payload) reply->outcome.free_payload(reply->outcome.payload);
    *reply = (MdMcpReply){0};
}
