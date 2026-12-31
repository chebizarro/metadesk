#include "host_services.h"
#ifdef MD_HAVE_HOST_AUDIO
#include "host_audio.h"
#endif
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#include "host_files.h"

static void files_readiness(void *, uint32_t, bool, unsigned);

static void files_invalidate(void *p) { host_files_fence(p); }
static void files_stop(void *p) { host_files_stop(p); }
static void files_destroy(void *p) { host_files_destroy(p); }
static void files_started(void *s, uint32_t feature, uint64_t id, uint64_t generation,
                          const HostFeatureOwner *owner, HostFeatureTransport transport,
                          HostFeatureDirection direction) {
    host_services_op_started(s, feature, id, generation, owner, transport, direction);
}
static void files_finished(void *s, uint32_t feature, uint64_t id, uint64_t generation) {
    host_services_op_finished(s, feature, id, generation);
}
#endif

static bool files_stop_operation(HostServices *s, uint32_t feature, uint64_t id) {
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
    return (feature & (MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE)) &&
        host_files_stop_operation(s->files.instance, feature, id);
#else
    (void)s; (void)feature; (void)id;
    return false;
#endif
}

#include <openssl/rand.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

bool host_services_init(HostServices *s, const MdCapabilityPolicy *policy) {
    uint64_t generation = 1;
    if (policy->enabled && RAND_bytes((unsigned char *)&generation, sizeof(generation)) != 1)
        return false;
    *s = (HostServices){ .policy = policy };
    atomic_init(&s->generation, generation ? generation : 1);
    atomic_init(&s->fenced, false);
    atomic_init(&s->disarmed, 0);
    if (pthread_mutex_init(&s->status_mu, NULL)) return false;
    if (pthread_mutex_init(&s->stop_mu, NULL)) {
        pthread_mutex_destroy(&s->status_mu);
        return false;
    }
#ifdef MD_HAVE_HOST_AUDIO
    /* Optional, initially not ready; failure must not disable accessibility. */
    host_audio_init_slot(s);
#endif
    return true;
}

void host_services_start_files(HostServices *s, const HostInstanceLock *lock) {
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
    if (s->files.instance || atomic_load(&s->fenced)) return;
    s->files = (HostServiceSlot){
        .instance = host_files_create(s->policy, atomic_load(&s->generation), lock),
        .invalidate = files_invalidate, .stop = files_stop, .destroy = files_destroy,
    };
    /* MCP file handles report to the local status registry (W1.3b). */
    host_files_set_activity(s->files.instance, (HostFileActivity){s, files_started, files_finished, files_readiness});
    uint32_t ready = host_files_ready(s->files.instance);
    for (uint32_t f = MD_FEATURE_FILES_READ; f <= MD_FEATURE_FILES_WRITE; f <<= 1)
        if (s->policy->enabled & f)
            host_services_status_set(s, f, (ready & f) ? HOST_FEATURE_READY : HOST_FEATURE_FAILED);
#else
    (void)s;
    (void)lock;
#endif
}

HostFiles *host_services_files(const HostServices *s) {
    return s->files.instance;
}

bool host_services_same_owner(const HostServices *s, const HostOperationOwner *a,
                              const HostOperationOwner *b) {
    uint64_t generation = atomic_load(&s->generation);
    return !atomic_load(&s->fenced) && a->generation == generation &&
        host_operation_owner_matches(a, b);
}

bool host_services_pin_source(const HostServices *s, bool capture_allowed) {
    return capture_allowed && (s->policy->enabled &
        (MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD));
}

#define SERVICE_PHASE(s, phase) do { \
    HostServiceSlot *slots[] = { &(s)->computer, &(s)->screenshot, &(s)->audio, &(s)->files, &(s)->pty }; \
    for (size_t i = 0; i < sizeof(slots) / sizeof(*slots); ++i) \
        if (slots[i]->instance && slots[i]->phase) slots[i]->phase(slots[i]->instance); \
} while (0)

void host_services_fence(HostServices *s) {
    pthread_mutex_lock(&s->stop_mu);
    atomic_store(&s->fenced, true);
    pthread_mutex_unlock(&s->stop_mu);
    if (s->files.instance && s->files.invalidate) s->files.invalidate(s->files.instance);
}

void host_services_invalidate(HostServices *s) {
    pthread_mutex_lock(&s->status_mu);
    uint64_t generation = atomic_fetch_add(&s->generation, 1) + 1;
    /* A generation fence ends every reported operation, including ones whose
     * finish will be reported against the new generation or never (stuck I/O). */
    bool changed = false;
    for (size_t i = 0; i < HOST_FEATURE_ACTIVITY_LIMIT; ++i)
        if (s->operations[i].id && s->operations[i].generation != generation) {
            s->operations[i] = (HostFeatureActivity){0};
            changed = true;
        }
    if (changed) md_host_access_feature_changed(s->access);
    pthread_mutex_unlock(&s->status_mu);
    host_capture_owner_fence(s->capture);
    SERVICE_PHASE(s, invalidate);
}

void host_services_wake(HostServices *s) {
    SERVICE_PHASE(s, wake);
}

void host_services_stop(HostServices *s) {
    SERVICE_PHASE(s, stop);
}

void host_services_destroy(HostServices *s) {
    /* Native capture callbacks can still reference the audio slot. */
    host_capture_owner_stop(s->capture);
    SERVICE_PHASE(s, destroy);
    s->files = (HostServiceSlot){0};
    host_capture_owner_destroy(s->capture);
    s->capture = NULL;
    pthread_mutex_destroy(&s->stop_mu);
    pthread_mutex_destroy(&s->status_mu);
}

#define CAPTURE_FEATURES (MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD)

static void set_status(HostServices *s, unsigned i, HostFeatureState state, bool armed) {
    uint32_t bit = 1u << i;
    if (atomic_load(&s->disarmed) & bit) { state = HOST_FEATURE_DISABLED; armed = false; }
    if (s->status[i] == state && !!(s->armed & bit) == armed) return;
    s->status[i] = state;
    if (armed) s->armed |= bit;
    else s->armed &= ~bit;
    md_host_access_availability_changed(s->access);
}

void host_services_availability(HostServices *s, uint32_t grants,
                                uint8_t wire[MD_FEATURE_AVAILABILITY_V1_SIZE]) {
    memset(wire, 0, MD_FEATURE_AVAILABILITY_V1_SIZE);
    wire[0] = 1;
    if (!s) return;
    pthread_mutex_lock(&s->status_mu);
    uint32_t disarmed = atomic_load(&s->disarmed);
    for (unsigned f = 1; f < MD_FEATURE_AVAILABILITY_V1_SIZE; ++f) {
        uint32_t bit = md_feature_grant((MdWireFeature)f);
        if (!(grants & bit)) continue;
        if (disarmed & bit) { wire[f] = MD_FEATURE_DISARMED; continue; }
        for (unsigned i = 0; i < MD_FEATURE_COUNT; ++i) if (bit == (1u << i)) {
            switch (s->status[i]) {
            case HOST_FEATURE_DEGRADED: wire[f] = MD_FEATURE_DEGRADED; break;
            case HOST_FEATURE_FAILED: case HOST_FEATURE_NEEDS_INTERACTION:
                wire[f] = MD_FEATURE_UNAVAILABLE; break;
            default: break;
            }
        }
    }
    pthread_mutex_unlock(&s->status_mu);
}

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
static void files_readiness(void *data, uint32_t feature, bool ready, unsigned lost) {
    HostServices *s = data;
    pthread_mutex_lock(&s->status_mu);
    unsigned *old_lost = &s->files_lost[feature == MD_FEATURE_FILES_WRITE];
    bool changed = *old_lost != lost;
    *old_lost = lost;
    for (unsigned i = 0; i < MD_FEATURE_COUNT; ++i) {
        if (feature != (1u << i)) continue;
        HostFeatureState old_state = s->status[i];
        uint32_t old_armed = s->armed;
        HostFeatureState state = !ready ? HOST_FEATURE_FAILED :
                                 lost ? HOST_FEATURE_DEGRADED : HOST_FEATURE_READY;
        set_status(s, i, state, ready && (s->files_stream_armed & feature));
        if (changed && old_state == s->status[i] && old_armed == s->armed)
            md_host_access_feature_changed(s->access);
    }
    pthread_mutex_unlock(&s->status_mu);
}
#endif

void host_services_status_set(HostServices *s, uint32_t feature, HostFeatureState state) {
    pthread_mutex_lock(&s->status_mu);
    if (feature == MD_FEATURE_SHELL && state == HOST_FEATURE_FAILED && s->access)
        md_host_access_remove_features(s->access, feature);
    for (unsigned i = 0; i < MD_FEATURE_COUNT; ++i)
        if (feature == (1u << i))
            set_status(s, i, state, state == HOST_FEATURE_DEGRADED && (s->armed & feature));
    pthread_mutex_unlock(&s->status_mu);
}

void host_services_status_arm(HostServices *s, uint32_t feature) {
    pthread_mutex_lock(&s->status_mu);
    s->files_stream_armed |= feature & (MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE);
    for (unsigned i = 0; i < MD_FEATURE_COUNT; ++i)
        if (feature == (1u << i)) set_status(s,i,HOST_FEATURE_READY,true);
    pthread_mutex_unlock(&s->status_mu);
}

HostFeatureOwner host_feature_owner_mcp(const MdMcpCaller *caller) {
    static const char *classes[] = {"loopback","bearer","static_npub","live_nip98","local"};
    HostFeatureOwner owner = {.kind = classes[caller->provenance]};
    if (caller->provenance == MD_MCP_STDIO) owner.connection = caller->connection;
    else snprintf(owner.peer, sizeof(owner.peer), "%s", caller->pubkey);
    return owner;
}

HostFeatureOwner host_feature_owner_viewer(const char *peer) {
    HostFeatureOwner owner = {.kind = "viewer"};
    snprintf(owner.peer, sizeof(owner.peer), "%s", peer ? peer : "");
    return owner;
}

void host_services_op_started(HostServices *s, uint32_t feature, uint64_t id, uint64_t generation,
                              const HostFeatureOwner *owner, HostFeatureTransport transport,
                              HostFeatureDirection direction) {
    pthread_mutex_lock(&s->status_mu);
    if (generation == atomic_load(&s->generation) && !atomic_load(&s->fenced)) {
        for (size_t i = 0; i < HOST_FEATURE_ACTIVITY_LIMIT; ++i) if (!s->operations[i].id) {
            s->operations[i] = (HostFeatureActivity){feature,id,generation,transport,*owner,direction};
            md_host_access_feature_changed(s->access);
            break;
        }
    }
    pthread_mutex_unlock(&s->status_mu);
}

void host_services_op_finished(HostServices *s, uint32_t feature, uint64_t id, uint64_t generation) {
    pthread_mutex_lock(&s->status_mu);
    for (size_t i = 0; i < HOST_FEATURE_ACTIVITY_LIMIT; ++i) {
        HostFeatureActivity *op = &s->operations[i];
        if (op->feature == feature && op->id == id && op->generation == generation) {
            *op = (HostFeatureActivity){0};
            md_host_access_feature_changed(s->access);
            break;
        }
    }
    pthread_mutex_unlock(&s->status_mu);
}

void host_services_mcp_operation(void *data, uint32_t f, uint64_t id, const MdMcpCaller *caller,
                                 bool started) {
    HostServices *s = data;
    uint64_t generation = atomic_load(&s->generation);
    HostFeatureOwner owner = host_feature_owner_mcp(caller);
    if (!started) host_services_op_finished(s,f,id,generation);
    else host_services_op_started(s,f,id,generation,&owner,
        caller->provenance == MD_MCP_STDIO ? HOST_FEATURE_STDIO : HOST_FEATURE_HTTP,
        f == MD_FEATURE_SHELL ? HOST_FEATURE_DUPLEX :
        f == MD_FEATURE_FILES_WRITE ? HOST_FEATURE_IN : HOST_FEATURE_OUT);
}

void host_services_shell_group_only(HostServices *s) {
    pthread_mutex_lock(&s->status_mu);
    bool changed = !s->shell_group_only;
    s->shell_group_only = true;
    if (changed) md_host_access_feature_changed(s->access);
    pthread_mutex_unlock(&s->status_mu);
}

static void feature_snapshot(void *data, cJSON *snapshot) {
    static const char *states[] = {"disabled","needs_interaction","ready","failed","degraded"};
    static const char *transports[] = {"stream","http","stdio"};
    static const char *directions[] = {"outbound","inbound","bidirectional"};
    HostServices *s = data;
    const char *tokens[MD_FEATURE_COUNT];
    md_features_to_strings(MD_FEATURE_ALL,tokens,MD_FEATURE_COUNT);
    cJSON *rows = cJSON_AddArrayToObject(snapshot,"feature_status");
    pthread_mutex_lock(&s->status_mu);
    for (unsigned i = 0; i < MD_FEATURE_COUNT; ++i) {
        uint32_t bit = 1u << i;
        cJSON *row = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(rows,row)) { cJSON_Delete(row); break; }
        cJSON_AddStringToObject(row,"feature",tokens[i]);
        cJSON_AddBoolToObject(row,"armed",!!(s->armed & bit));
        if (bit == MD_FEATURE_SHELL && s->shell_group_only)
            cJSON_AddStringToObject(row,"cleanup","process_group");
        if (bit == MD_FEATURE_FILES_READ || bit == MD_FEATURE_FILES_WRITE) {
            bool write = bit == MD_FEATURE_FILES_WRITE;
            unsigned lost = s->files_lost[write];
            if (lost) {
                cJSON *roots = cJSON_AddArrayToObject(row,"unavailable_roots");
                const MdCapabilityRoot *configured = write ? s->policy->write_roots : s->policy->read_roots;
                for (unsigned j = 0; j < MD_POLICY_ROOT_MAX; ++j)
                    if (lost & (1u << j)) cJSON_AddItemToArray(roots, cJSON_CreateString(configured[j].id));
            }
        }
        cJSON *ops = cJSON_AddArrayToObject(row,"operations");
        for (size_t k = 0; k < HOST_FEATURE_ACTIVITY_LIMIT; ++k) {
            const HostFeatureActivity *op = &s->operations[k];
            if (op->feature != bit || op->generation != atomic_load(&s->generation)) continue;
            cJSON *entry = cJSON_CreateObject();
            if (!cJSON_AddItemToArray(ops,entry)) { cJSON_Delete(entry); break; }
            char id[21];
            snprintf(id,sizeof(id),"%" PRIu64,op->id);
            cJSON_AddStringToObject(entry,"operation_id",id);
            cJSON_AddStringToObject(entry,"owner_class",op->owner.kind);
            /* Trusted owner-only IPC: identify the principal, never payload. */
            if (op->owner.peer[0]) cJSON_AddStringToObject(entry,"owner_pubkey",op->owner.peer);
            else if (op->owner.connection) {
                char connection[21];
                snprintf(connection,sizeof(connection),"%" PRIu64,op->owner.connection);
                cJSON_AddStringToObject(entry,"owner_connection",connection);
            }
            cJSON_AddStringToObject(entry,"transport",transports[op->transport]);
            cJSON_AddStringToObject(entry,"direction",directions[op->direction]);
        }
        cJSON_AddStringToObject(row,"state",cJSON_GetArraySize(ops) ? "active" : states[s->status[i]]);
    }
    pthread_mutex_unlock(&s->status_mu);
}

static uint32_t feature_policy(void *data) {
    const HostServices *s = data;
    return s->policy ? s->policy->enabled & MD_FEATURE_ALL : 0;
}

static const char *feature_stop(void *data, uint32_t feature, uint64_t id) {
    HostServices *s = data;
    const char *error = NULL;
    pthread_mutex_lock(&s->stop_mu);
    if (atomic_load(&s->fenced)) { error = "conflict"; goto done; }

    pthread_mutex_lock(&s->status_mu);
    bool found = !id;
    for (size_t i = 0; id && i < HOST_FEATURE_ACTIVITY_LIMIT; ++i)
        if (s->operations[i].feature == feature && s->operations[i].id == id &&
            s->operations[i].generation == atomic_load(&s->generation)) { found = true; break; }
    bool was_armed = !!(s->armed & feature);
    bool shell = feature == MD_FEATURE_SHELL;
    /* An audio-record or shell ID cancels only that operation. */
    bool disarm = found && (s->policy->enabled & feature) &&
        (shell ? !id : (feature & CAPTURE_FEATURES) && (!id || feature != MD_FEATURE_AUDIO_RECORD));
    bool stream_shell_stop = shell && !id && s->stream_stop;
    if (disarm && !stream_shell_stop) {
        if (!(atomic_fetch_or(&s->disarmed,feature) & feature))
            md_host_access_availability_changed(s->access);
        for (unsigned i = 0; i < MD_FEATURE_COUNT; ++i)
            if (feature == (1u << i)) set_status(s,i,HOST_FEATURE_DISABLED,false);
    }
    pthread_mutex_unlock(&s->status_mu);
    if (!found) { error = "not_found"; goto done; }
    if (shell && id) {
        /* Stream hosts linearize targeted PTY Stop against writer dequeue. */
        bool stopped = s->stream_stop ? s->stream_stop(s->stream_data,feature,id) :
            s->pty.instance && s->pty.stop_operation && s->pty.stop_operation(s->pty.instance,id,NULL);
        if (!stopped) error = "not_found";
    } else if (!id || disarm) {
        /* Publish shell disarm and replace queued EOFs under the same lock
         * that commits viewer DATA and terminal packets for transmission. */
        if (stream_shell_stop) {
            s->stream_stop(s->stream_data,feature,0);
            if (disarm) host_services_status_set(s,feature,HOST_FEATURE_DISABLED);
        }
        if (shell && s->pty.instance && s->pty.stop) s->pty.stop(s->pty.instance);
        if (disarm && was_armed && s->capture_stop && feature == MD_FEATURE_SCREENSHOT) {
            host_capture_owner_fence(s->capture);
            s->capture_stop(s->capture_stop_data);
        }
        md_mcp_context_invalidate(s->mcp,feature);
        if (s->stream_stop && !stream_shell_stop) s->stream_stop(s->stream_data,feature,0);
    } else if (id <= INT64_MAX) {
        /* Service-owned file handle IDs, then contextual MCP leases. */
        if (!files_stop_operation(s,feature,id) &&
            !md_mcp_context_invalidate_operation(s->mcp,feature,id)) error = "not_found";
    } else if (!s->stream_stop || !s->stream_stop(s->stream_data,feature,id)) error = "not_found";
done:
    pthread_mutex_unlock(&s->stop_mu);
    return error;
}

void host_services_bind_status(HostServices *s, MdHostAccess *access) {
    s->access = access;
    access->feature_data = s;
    access->feature_snapshot = feature_snapshot;
    access->feature_stop = feature_stop;
    access->feature_policy = feature_policy;
}

void host_services_set_mcp(HostServices *s, MdMcpContext *mcp) {
    pthread_mutex_lock(&s->stop_mu);
    s->mcp = mcp;
    pthread_mutex_unlock(&s->stop_mu);
}
