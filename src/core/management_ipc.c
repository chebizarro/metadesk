#include "management_ipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#ifndef _WIN32
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <limits.h>
#else
#include "ipc.h"
#include <sddl.h>
#endif
#include "md_time.h"
#include "identity_resolver.h"
#include "host_presence.h"
#include "managed_store.h"
#ifdef __APPLE__
#include "macos_permissions.h"
#endif
#define PEERS 8
#define REQUEST_MAX_BYTES 8192

#ifdef _WIN32
typedef struct {
    struct MdManagementIpc *server;
    HANDLE pipe, io, discovery_wake;
    pthread_t thread;
    bool used;
} Peer;
#else
typedef struct { struct MdManagementIpc *server; int fd; pthread_t thread; bool used, done; int *discovery_wake; } Peer;
#endif
struct MdManagementIpc {
    MdHostAccess *access;
    MdNostr *nostr;
    MdHostAnnouncement *announcement;
    uint32_t supported;
    void (*wake)(void *);
    void *data;
    pthread_mutex_t mu;
    bool stopping;
    bool editing_access;
#ifdef _WIN32
    HANDLE stop;
#else
    int listener;
    int lock_fd;
    int stop_pipe[2];
    pthread_t thread;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    dev_t dev;
    ino_t ino;
#endif
    Peer peers[PEERS];
};
#ifndef _WIN32
static bool private_dir(const char *path) {
    char resolved[PATH_MAX]; struct stat st;
    return path[0] == '/' && realpath(path, resolved) && !strcmp(path, resolved) &&
        !lstat(path, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0077);
}
static bool private_parent(const char *path) {
    if (!path || path[0] != '/' || strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return false;
    char parent[PATH_MAX]; snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (!slash || !slash[1] || !strcmp(slash+1, ".") || !strcmp(slash+1, "..")) return false;
    *slash = 0; return private_dir(parent);
}
int md_management_path(const char *key, char *out, size_t size) {
    if (!key || strlen(key) != 64 || strspn(key, "0123456789abcdef") != 64) return -1;
    const char *base = getenv("XDG_RUNTIME_DIR");
    char dir[PATH_MAX];
#ifdef __APPLE__
    /* Darwin's per-user temp path plus a full host key exceeds sun_path.
     * Use a checked private user directory under the canonical sticky tmp. */
    if (!base || !base[0]) {
        if (snprintf(dir,sizeof(dir),"/private/tmp/metadesk-%lu",(unsigned long)geteuid()) >= (int)sizeof(dir)) return -1;
    } else
#endif
    {
        if (!base || !private_dir(base)) return -1;
        if (snprintf(dir, sizeof(dir), "%s/metadesk", base) >= (int)sizeof(dir)) return -1;
    }
    if (mkdir(dir, 0700) && errno != EEXIST) return -1;
    if (!private_dir(dir)) return -1;
    int n = snprintf(out, size, "%s/host-%s.sock", dir, key);
    return n < 0 || (size_t)n >= size ? -1 : 0;
}
bool md_management_peer_is_user(int fd, uint64_t uid) {
#ifdef __linux__
    struct ucred cred; socklen_t size = sizeof(cred);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) && size == sizeof(cred) && (uint64_t)cred.uid == uid;
#elif defined(__APPLE__)
    uid_t peer; gid_t group;
    return !getpeereid(fd, &peer, &group) && (uint64_t)peer == uid;
#else
    (void)fd; (void)uid; return false;
#endif
}
static int unix_socket(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, O_NONBLOCK)) { close(fd); return -1; }
#ifdef __APPLE__
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return fd;
}
static bool ready(int fd, short events, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - md_now_ms();
        if (left <= 0) return false;
        struct pollfd p = { .fd = fd, .events = events };
        int rc = poll(&p, 1, (int)left);
        if (rc < 0 && errno == EINTR) continue;
        return rc > 0 && (p.revents & events);
    }
}
static bool send_json(int fd, const cJSON *json) {
    char *text = cJSON_PrintUnformatted(json);
    if (!text) return false;
    size_t len = strlen(text); text[len++] = '\n';
    size_t pos = 0; int64_t deadline = md_now_ms() + 5000;
    while (pos < len && ready(fd, POLLOUT, deadline)) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, text + pos, len-pos, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, text + pos, len-pos, 0);
#endif
        if (n > 0) pos += (size_t)n;
        else if (n == 0 || (errno != EINTR && errno != EAGAIN)) break;
    }
    free(text); return pos == len;
}
typedef struct {
    char bytes[4096];
    size_t pos, end;
} JsonReadBuffer;

/* The limit includes the newline. Preserve any bytes from the next frame. */
static cJSON *read_json(int fd, JsonReadBuffer *input, size_t limit) {
    char line[MD_MANAGEMENT_REPLY_MAX];
    size_t len = 0;
    int64_t deadline = md_now_ms() + 5000;
    while (len < limit) {
        if (input->pos == input->end) {
            if (!ready(fd, POLLIN, deadline)) return NULL;
            ssize_t n = recv(fd, input->bytes, sizeof(input->bytes), 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n <= 0) return NULL;
            input->pos = 0;
            input->end = (size_t)n;
        }
        const char *start = input->bytes + input->pos;
        size_t count = input->end - input->pos;
        if (count > limit - len) count = limit - len;
        const char *newline = memchr(start, '\n', count);
        if (newline) count = (size_t)(newline - start);
        if (memchr(start, '\0', count)) return NULL;
        memcpy(line + len, start, count);
        len += count;
        input->pos += count;
        if (newline) {
            ++input->pos;
            line[len] = '\0';
            return cJSON_ParseWithOpts(line, NULL, true);
        }
    }
    return NULL;
}
#endif /* Unix transport */

static cJSON *item(const cJSON *j, const char *key) { return cJSON_GetObjectItemCaseSensitive(j, key); }
static const char *str(const cJSON *j, const char *key) { cJSON *v = item(j,key); return cJSON_IsString(v) ? v->valuestring : NULL; }
static bool number(const cJSON *j, const char *key, uint64_t *out) {
    cJSON *v = item(j,key);
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < 0 ||
        v->valuedouble > 9007199254740991.0 || floor(v->valuedouble) != v->valuedouble) return false;
    *out = (uint64_t)v->valuedouble; return true;
}
static bool schema(const cJSON *j) {
    if (!cJSON_IsObject(j)) return false;
    const cJSON *a, *b;
    const char *method = str(j,"method");
    bool stop = method && !strcmp(method,"feature.stop");
    cJSON_ArrayForEach(a,j) {
        if (!a->string) return false;
        for (b = a->next; b; b = b->next) if (!strcmp(a->string, b->string)) return false;
        if (stop && (!strcmp(a->string,"feature") || !strcmp(a->string,"operation_id"))) continue;
        if (strcmp(a->string,"v") && strcmp(a->string,"method") && strcmp(a->string,"generation") &&
            strcmp(a->string,"revision") && strcmp(a->string,"request_id") && strcmp(a->string,"session_id") &&
            strcmp(a->string,"decision") && strcmp(a->string,"caps") && strcmp(a->string,"remember") &&
            strcmp(a->string,"features") && strcmp(a->string,"features_v1") &&
            strcmp(a->string,"peer") && strcmp(a->string,"policy_version") &&
            strcmp(a->string,"discovery_revision") && strcmp(a->string,"public_announcement_enabled") && strcmp(a->string,"private_presence_enabled")) return false;
    }
    uint64_t v; return number(j,"v",&v) && v == 1 && str(j,"method");
}
static cJSON *request_json(const MdHostRequest *q) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j,"request_id",q->request.request_id);
    cJSON_AddStringToObject(j,"peer",q->peer);
    cJSON_AddNumberToObject(j,"requested",q->request.capabilities);
    cJSON_AddNumberToObject(j,"granted",q->granted);
    cJSON_AddNumberToObject(j,"requested_features",q->request.features);
    cJSON_AddNumberToObject(j,"features",q->features);
    cJSON_AddNumberToObject(j,"expires_at",(double)q->request.expires_at);
    cJSON_AddStringToObject(j,"state",q->state == MD_HOST_PENDING ? "pending" : q->state == MD_HOST_REMEMBERING ? "remembering" : "approved");
    return j;
}
static void discovery_changed(void *data);

static cJSON *snapshot(MdManagementIpc *s, const char *error) {
    MdHostAnnouncementState discovery = md_host_announcement_state(s->announcement);
    MdHostAccessSnapshot v; md_host_access_snapshot(s->access, (int64_t)time(NULL), &v);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddBoolToObject(j,"ok",!error);
    if (error) cJSON_AddStringToObject(j,"error",error);
    cJSON_AddStringToObject(j,"generation",v.generation);
    cJSON_AddNumberToObject(j,"revision",(double)v.revision);
    md_features_write(j, MD_FEATURE_ALL);
    cJSON_AddNumberToObject(j,"supported_features",v.supported_features);
    cJSON *host = cJSON_AddObjectToObject(j,"host");
    cJSON_AddBoolToObject(host,"managed",v.managed);
#ifdef _WIN32
    cJSON_AddNumberToObject(host,"pid",(double)GetCurrentProcessId());
#else
    cJSON_AddNumberToObject(host,"pid",(double)getpid());
#endif
    cJSON_AddStringToObject(host,"state",v.lifecycle[0] ? v.lifecycle : "starting");
    cJSON_AddStringToObject(host,"mode","user-session");
    cJSON *desktop = md_desktop_access_json(v.desktop_access);
    if (desktop) cJSON_AddItemToObject(host,"desktop_accessibility",desktop);
    cJSON_AddBoolToObject(host,"public_announcement_enabled",discovery.enabled);
    cJSON_AddStringToObject(host,"public_announcement_status",discovery.status);
    cJSON_AddNumberToObject(host,"discovery_revision",(double)discovery.revision);
    uint64_t presence_revision;
    bool off_unsaved = false;
    bool presence = md_nostr_presence_enabled(s->nostr, &presence_revision, &off_unsaved);
    if (presence_revision) {
        cJSON_AddBoolToObject(host,"private_presence_enabled",presence);
        cJSON_AddBoolToObject(host,"private_presence_off_unsaved",off_unsaved);
        cJSON_AddNumberToObject(host,"private_presence_revision",(double)presence_revision);
    }
    cJSON *qs = cJSON_AddArrayToObject(j,"requests");
    for (size_t i=0; i<v.count; ++i) cJSON_AddItemToArray(qs, request_json(&v.requests[i]));
    if (v.occupied) {
        cJSON *active = request_json(&v.active);
        cJSON_AddStringToObject(active,"session_id",v.session_id);
        cJSON_AddBoolToObject(active,"revoked",v.revoked);
        cJSON_AddItemToObject(j,"session",active);
    } else cJSON_AddNullToObject(j,"session");
    return j;
}
static void add_local_denies(MdManagementIpc *s, cJSON *j) {
    MdLocalDeny denies;
    bool readable = md_nostr_local_deny_snapshot(s->nostr, &denies);
    cJSON_AddBoolToObject(j, "local_deny_unreadable", !readable);
    cJSON *rows = cJSON_AddArrayToObject(j, "locally_denied");
    for (size_t i = 0; i < denies.count; ++i) {
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "peer", denies.entries[i].peer);
        cJSON_AddBoolToObject(row, "removal_unconfirmed", !denies.entries[i].confirmed);
        cJSON_AddItemToArray(rows, row);
    }
}
static cJSON *management_snapshot(MdManagementIpc *s, const char *error) {
    cJSON *j = snapshot(s, error);
    add_local_denies(s, j);
    if (s->access->feature_snapshot) s->access->feature_snapshot(s->access->feature_data,j);
    return j;
}
/* New feature grants stay within the host capability policy. Hosts without
 * a services projection fall back to the features they currently offer. */
static uint32_t grantable_features(MdManagementIpc *s) {
    MdHostAccess *a = s->access;
    return (a->feature_policy ? a->feature_policy(a->feature_data) : md_host_access_features(a)) &
        MD_FEATURE_ALL;
}
static cJSON *policy_snapshot(MdManagementIpc *s, const char *error) {
    cJSON *j = snapshot(s, error);
    cJSON_AddNumberToObject(j, "grantable_features", grantable_features(s));
    MdAllowlistEntry *entries = NULL; size_t count = 0; uint64_t version = 0;
    bool available = s->nostr && md_nostr_allowlist_state(s->nostr) == MD_NOSTR_ACL_LOADED &&
        !md_nostr_allowlist_snapshot_version(s->nostr, &entries, &count, &version);
    cJSON_AddBoolToObject(j, "policy_available", available);
    cJSON_AddNumberToObject(j, "policy_version", (double)version);
    cJSON *clients = cJSON_AddArrayToObject(j, "clients");
    for (size_t i = 0; i < count; ++i) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "peer", entries[i].pubkey_hex);
        cJSON_AddStringToObject(entry, "caps", entries[i].caps);
        cJSON_AddNumberToObject(entry, "features", entries[i].features);
        cJSON_AddBoolToObject(entry, "feature_locked", entries[i].feature_locked);
        cJSON_AddBoolToObject(entry, "review_required", entries[i].review_required);
        cJSON_AddItemToArray(clients, entry);
    }
    free(entries);
    char *encoded = cJSON_PrintUnformatted(j);
    if (!encoded || strlen(encoded) > REQUEST_MAX_BYTES - 64) {
        cJSON_DeleteItemFromObjectCaseSensitive(j,"clients");
        cJSON_AddArrayToObject(j,"clients");
        cJSON_SetBoolValue(item(j,"policy_available"),false);
        cJSON_SetBoolValue(item(j,"ok"),false);
        cJSON_DeleteItemFromObjectCaseSensitive(j,"error");
        cJSON_AddStringToObject(j,"error","policy_too_large");
    }
    free(encoded);
    add_local_denies(s, j);
    return j;
}
bool md_management_caps_text(uint32_t caps, char *out, size_t size) {
    const char *names[32];
    int count = md_caps_to_strings(caps, names, 32);
    if (md_caps_from_strings(names, count) != caps || !size) return false;
    out[0] = 0;
    if (!count) {
        int n = snprintf(out, size, "none");
        return n >= 0 && (size_t)n < size;
    }
    for (int i = 0; i < count; ++i) {
        int n = snprintf(out, size, "%s%s", i ? "," : "", names[i]);
        if (n < 0 || (size_t)n >= size) return false;
        out += n; size -= (size_t)n;
    }
    return true;
}

/* An upgraded peer echoes the complete vocabulary, not just its selection. */
static bool edit_features(const cJSON *j, bool allow_mask, uint32_t *features, bool *vocabulary,
                          int *extra) {
    uint64_t bits = 0;
    uint32_t tokens = 0;
    bool has_mask = item(j,"features") != NULL, has_vocab = item(j,"features_v1") != NULL;
    if (md_features_read(j, &tokens)) return false;
    *vocabulary = tokens == MD_FEATURE_ALL;
    if (allow_mask && has_vocab && *vocabulary && !has_mask) return false;
    if (has_mask && (!allow_mask || !*vocabulary || !number(j,"features",&bits) ||
        (bits & ~(uint64_t)MD_FEATURE_ALL))) return false;
    *features = (uint32_t)bits;
    *extra = has_mask + has_vocab;
    return true;
}
typedef struct {
    MdHostAccess *access;
    const MdHostRequest *claim;
    int result;
} RememberCommit;

static void remember_committed(const MdNostrAclView *policy, void *data) {
    RememberCommit *commit = data;
    const MdHostRequest *q = commit->claim;
    uint32_t grant = policy->grant(policy->policy, q->peer);
    commit->result = md_host_access_remembered(commit->access, q,
        policy->loaded && (grant & q->granted) == q->granted &&
        !(q->features & ~md_nostr_acl_features(policy, q->peer)), (int64_t)time(NULL));
}

typedef struct {
    MdHostAccess *access;
    const char *generation;
    uint64_t revision;
} AccessFence;

static bool access_current(void *data) {
    AccessFence *f = data;
    MdHostAccessSnapshot current;
    md_host_access_snapshot(f->access, (int64_t)time(NULL), &current);
    return !strcmp(f->generation, current.generation) && f->revision == current.revision;
}

static const char *deny_error(MdLocalDenyResult rc, bool reallow) {
    switch (rc) {
    case MD_LOCAL_DENY_OK: return NULL;
    case MD_LOCAL_DENY_CONFLICT: return "conflict";
    case MD_LOCAL_DENY_UNAVAILABLE: return "policy_unavailable";
    case MD_LOCAL_DENY_LIMIT: return "local_deny_limit";
    case MD_LOCAL_DENY_IO: return reallow ? "local_reallow_write_failed" : "removed_here_not_durable";
    case MD_LOCAL_DENY_UNREADABLE: return "local_deny_unreadable";
    }
    return "invalid";
}

/* Retained features may outlive a policy change; additions may not. The
 * version fence in the publish path rejects a policy that moved after this read. */
static const char *feature_grant_error(MdManagementIpc *s, const char *peer, uint32_t features,
                                       uint64_t version) {
    MdAllowlistEntry *entries = NULL;
    size_t count = 0;
    uint64_t current_version = 0;
    if (md_nostr_allowlist_snapshot_version(s->nostr, &entries, &count, &current_version))
        return "policy_unavailable";
    uint32_t current = 0;
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(entries[i].pubkey_hex, peer)) current = entries[i].features;
    free(entries);
    if (current_version != version) return "conflict";
    return features & ~(grantable_features(s) | current) ? "feature_not_enabled" : NULL;
}

static const char *edit_access(MdManagementIpc *s, cJSON *j, AccessFence *f) {
    const char *method = str(j,"method"), *peer = str(j,"peer");
    bool remove = !strcmp(method,"access.remove"), offline = !strcmp(method,"access.revoke_local");
    uint64_t version = 0, bits = 0;
    uint32_t features;
    bool vocabulary;
    int extra;
    if (!edit_features(j, !offline && !remove, &features, &vocabulary, &extra) ||
        (offline && extra)) return "invalid";
    if (!peer || strlen(peer) != 64 || strspn(peer,"0123456789abcdef") != 64 ||
        cJSON_GetArraySize(j) != (offline ? 5 : remove ? 6 : 7) + extra ||
        (!offline && !number(j,"policy_version",&version)) ||
        (!offline && !remove && (!number(j,"caps",&bits) || (bits & ~(uint64_t)MD_HOST_ACCESS_CAPS)))) return "invalid";
    if (!offline && !md_nostr_allowlist_feature_editable(s->nostr, peer, vocabulary))
        return md_nostr_allowlist_state(s->nostr) == MD_NOSTR_ACL_LOADED ?
            "feature_vocabulary_required" : "policy_unavailable";
    bool positive = bits || features;
    if (!positive) {
        MdLocalDenyResult rc = md_nostr_local_revoke(s->nostr, peer, offline ? NULL : &version, access_current, f);
        if (rc != MD_LOCAL_DENY_OK || offline) return deny_error(rc, false);
    } else {
        if (!access_current(f)) return "conflict";
        if (!s->nostr || md_nostr_allowlist_state(s->nostr) != MD_NOSTR_ACL_LOADED) return "policy_unavailable";
        const char *error = features ? feature_grant_error(s, peer, features, version) : NULL;
        if (error) return error;
    }
    char caps[64];
    if (!md_management_caps_text((uint32_t)bits, caps, sizeof(caps))) return "invalid";
    int rc = md_nostr_allowlist_set_features(s->nostr, peer, remove ? NULL : caps, features, vocabulary, version);
    if (rc) return !positive ? "removed_here_unconfirmed" : rc == -2 ? "conflict" :
        rc == -3 ? "feature_vocabulary_required" : "publish_failed";
    return positive ? deny_error(md_nostr_local_reallow(s->nostr, peer), true) : NULL;
}

/* IDs are decimal strings to preserve all 64 bits across JSON clients. */
static bool operation_id(const char *p, uint64_t *out) {
    if (!p || *p < '1' || *p > '9') return false;
    uint64_t id = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9' || id > (UINT64_MAX - (*p - '0')) / 10) return false;
        id = id * 10 + (*p - '0');
    }
    *out = id;
    return true;
}

static const char *dispatch(MdManagementIpc *s, cJSON *j) {
    if (!schema(j)) return "invalid";
    const char *method = str(j,"method");
#ifdef __APPLE__
    if (!strcmp(method,"host.permissions"))
        return cJSON_GetArraySize(j) == 2 ? NULL : "invalid";
#endif
    if (!strcmp(method,"management.snapshot") || !strcmp(method,"management.subscribe") ||
        !strcmp(method,"session.list") || !strcmp(method,"requests.list") || !strcmp(method,"access.list"))
        return cJSON_GetArraySize(j) == 2 ? NULL : "invalid";
    const char *g = str(j,"generation"); uint64_t rev;
    if (!strcmp(method,"feature.stop")) {
        const char *feature = str(j,"feature");
        uint32_t bit;
        uint64_t id = 0;
        if (!feature || md_features_from_strings(&feature,1,&bit) ||
            (item(j,"generation") && !g) ||
            (item(j,"operation_id") && (!g || !operation_id(str(j,"operation_id"),&id))) ||
            (item(j,"revision") && !number(j,"revision",&rev)) ||
            cJSON_GetArraySize(j) != 3 + !!g + !!id + !!item(j,"revision"))
            return "invalid";
        MdHostAccessSnapshot current;
        md_host_access_snapshot(s->access,(int64_t)time(NULL),&current);
        if ((g && strcmp(g,current.generation)) ||
            (item(j,"revision") && rev != current.revision)) return "conflict";
        return s->access->feature_stop ?
            s->access->feature_stop(s->access->feature_data,bit,id) : "unsupported";
    }
    if (!g) return "invalid";
    if (!strcmp(method,"host.set_discovery")) {
        uint64_t discovery_revision;
        cJSON *presence = item(j,"private_presence_enabled");
        cJSON *enabled = presence ? presence : item(j,"public_announcement_enabled");
        if (cJSON_GetArraySize(j) != 5 || !cJSON_IsBool(enabled) ||
            !number(j,"discovery_revision",&discovery_revision)) return "invalid";
        MdHostAccessSnapshot current;
        md_host_access_snapshot(s->access,(int64_t)time(NULL),&current);
        /* Generation is immutable per management process; discovery owns
         * its revision independently of admissions and policy activity. */
        if (strcmp(g,current.generation)) return "conflict";
        if (presence) {
            const char *error = md_nostr_presence_set(s->nostr,discovery_revision,cJSON_IsTrue(enabled));
            discovery_changed(s);
            return error;
        }
        return md_host_announcement_set(s->announcement,discovery_revision,cJSON_IsTrue(enabled));
    }
    if (!number(j,"revision",&rev)) return "invalid";
    if (!strcmp(method,"access.set") || !strcmp(method,"access.remove") || !strcmp(method,"access.revoke_local")) {
        /* A delayed successful re-allow must not erase a second owner's local
         * removal. Serialize access edits without holding the server lock over I/O. */
        pthread_mutex_lock(&s->mu);
        bool busy = s->editing_access || s->stopping;
        if (!busy) s->editing_access = true;
        pthread_mutex_unlock(&s->mu);
        if (busy) return "access_busy";
        AccessFence fence = {s->access, g, rev};
        const char *error = edit_access(s, j, &fence);
        pthread_mutex_lock(&s->mu);
        s->editing_access = false;
        pthread_mutex_unlock(&s->mu);
        if (error) return error;
    } else if (!strcmp(method,"session.kick")) {
        const char *id = str(j,"session_id");
        if (!id || cJSON_GetArraySize(j) != 5) return "invalid";
        if (md_host_access_kick(s->access,g,rev,id)) return "conflict";
    } else if (!strcmp(method,"requests.decide")) {
        const char *id = str(j,"request_id"), *decision = str(j,"decision");
        uint64_t bits = 0;
        if (!id || !decision) return "invalid";
        bool approve = !strcmp(decision,"approve");
        if (!approve && strcmp(decision,"deny")) return "invalid";
        uint32_t features;
        bool vocabulary;
        int extra;
        if (!edit_features(j, approve, &features, &vocabulary, &extra) ||
            (!approve && extra) || cJSON_GetArraySize(j) != (approve ? 8 : 6) + extra) return "invalid";
        cJSON *remember = item(j,"remember");
        if (approve && (!cJSON_IsBool(remember) || !number(j,"caps",&bits) || (bits & ~(uint64_t)MD_HOST_ACCESS_CAPS))) return "invalid";
        bool save = approve && cJSON_IsTrue(remember);
        if (save && (!s->nostr || md_nostr_allowlist_state(s->nostr) != MD_NOSTR_ACL_LOADED)) return "policy_unavailable";
        MdHostRequest q;
        if (md_host_access_decide_features(s->access,g,rev,id,approve,save,(uint32_t)bits,s->supported,features,
                                  (int64_t)time(NULL),&q)) return "conflict";
        if (save) {
            char caps[64];
            if (!md_management_caps_text(q.granted, caps, sizeof(caps))) {
                md_host_access_remembered(s->access,&q,false,(int64_t)time(NULL));
                return "invalid";
            }
            RememberCommit commit = { .access = s->access, .claim = &q, .result = -1 };
            int rc = md_nostr_allowlist_remember_features(s->nostr, q.peer, caps, q.features,
                vocabulary, remember_committed, &commit);
            if (rc) {
                md_host_access_remembered(s->access,&q,false,(int64_t)time(NULL));
                return rc == -3 ? "feature_vocabulary_required" : "publish_failed";
            }
            if (commit.result) return "cancelled_or_expired_after_publish";
        }
        if (!approve && s->nostr) {
            MdSessionReject reject = {0};
            strcpy(reject.request_id, q.request.request_id);
            strcpy(reject.reason, "request_refused");
            char *json = md_session_reject_to_json(&reject);
            int rc = json ? md_nostr_send_session_accept(s->nostr,q.peer,json) : -1;
            free(json);
            if (rc) return "deny_delivery_failed";
        }
    } else return "unsupported_method";
    if (s->wake) s->wake(s->data);
    return NULL;
}
static cJSON *dispatch_reply(MdManagementIpc *s, cJSON *j, const char *error) {
    bool policy = j && str(j,"method") && !strncmp(str(j,"method"),"access.",7);
    cJSON *reply = policy ? policy_snapshot(s,error) : management_snapshot(s,error);
#ifdef __APPLE__
    if (!error && j && !strcmp(str(j,"method"),"host.permissions")) {
        cJSON *permissions = cJSON_AddObjectToObject(reply,"permissions");
        cJSON_AddBoolToObject(permissions,"screen_recording",md_macos_screen_recording_allowed());
        cJSON_AddBoolToObject(permissions,"accessibility",md_macos_accessibility_allowed());
    }
#endif
    cJSON_AddNumberToObject(reply,"supported",s->supported);
    return reply;
}
static bool wants_subscription(const cJSON *j, const char *error) {
    return !error && str(j,"method") && !strcmp(str(j,"method"),"management.subscribe");
}
#ifndef _WIN32
static void notify_pipe(void *data) {
    int fd = *(int *)data; char byte = 1;
    ssize_t n;
    do { n = write(fd,&byte,1); } while (n < 0 && errno == EINTR);
    /* EAGAIN already means a wake is pending. */
}
#else
static void notify_event(void *data) { SetEvent((HANDLE)data); }
#endif

static void discovery_changed(void *data) {
    MdManagementIpc *s = data;
    pthread_mutex_lock(&s->mu);
    for (size_t i = 0; i < PEERS; ++i) {
        if (!s->peers[i].discovery_wake) continue;
#ifdef _WIN32
        notify_event(s->peers[i].discovery_wake);
#else
        notify_pipe(s->peers[i].discovery_wake);
#endif
    }
    pthread_mutex_unlock(&s->mu);
}
static uint64_t discovery_revision(const cJSON *reply) {
    const cJSON *host = item(reply,"host");
    uint64_t announcement = 0, presence = 0;
    (void)number(host,"discovery_revision",&announcement);
    (void)number(host,"private_presence_revision",&presence);
    return announcement + presence;
}

#ifndef _WIN32
static void *serve_peer(void *data) {
    Peer *p = data; MdManagementIpc *s = p->server;
    JsonReadBuffer input = {0};
    cJSON *j = read_json(p->fd, &input, REQUEST_MAX_BYTES);
    const char *error = j ? dispatch(s,j) : "invalid";
    bool subscribe = wants_subscription(j,error);
    int wake[2] = {-1,-1}; bool watched = false;
    if (subscribe) {
        if (!pipe(wake)) {
            bool flags = true;
            for (int i=0; i<2; ++i) if (fcntl(wake[i],F_SETFD,FD_CLOEXEC) || fcntl(wake[i],F_SETFL,O_NONBLOCK)) flags=false;
            watched = flags && md_host_access_watch(s->access,notify_pipe,&wake[1]) == 0;
        }
        if (!watched) { subscribe=false; error="subscription_unavailable"; }
        else {
            pthread_mutex_lock(&s->mu);
            p->discovery_wake = &wake[1];
            pthread_mutex_unlock(&s->mu);
        }
    }
    cJSON *reply = dispatch_reply(s,j,error);
    uint64_t sent_revision = 0, sent_discovery = 0;
    bool first = true;
    const char *end_reason = "could not build snapshot";
    while (reply) {
        if (!item(reply,"supported")) cJSON_AddNumberToObject(reply,"supported",s->supported);
        uint64_t revision = (uint64_t)item(reply,"revision")->valuedouble;
        uint64_t discovery = discovery_revision(reply);
        bool sent = (!first && revision == sent_revision && discovery == sent_discovery) || send_json(p->fd,reply);
        first = false;
        sent_discovery = discovery;
        cJSON_Delete(reply); reply = NULL;
        sent_revision = revision;
        if (!sent) { end_reason = "snapshot send failed or timed out"; break; }
        if (!subscribe) break;
        if (input.pos != input.end) { end_reason = "unexpected subscriber input"; break; }
        MdHostAccessSnapshot v;
        md_host_access_snapshot(s->access,(int64_t)time(NULL),&v);
        if (v.revision != sent_revision) { reply=management_snapshot(s,NULL); continue; }
        int timeout = -1;
        for (size_t i=0; i<v.count; ++i) {
            int64_t left = (v.requests[i].request.expires_at - (int64_t)time(NULL))*1000;
            int ms = left < 0 ? 0 : (int)left;
            if (timeout < 0 || ms < timeout) timeout=ms;
        }
        struct pollfd fds[2] = {{.fd=p->fd,.events=POLLIN},{.fd=wake[0],.events=POLLIN}};
        int rc;
        do { rc=poll(fds,2,timeout); } while (rc < 0 && errno == EINTR);
        /* EOF or extra client input ends a server-output-only subscription. */
        if (rc < 0) { end_reason = "socket poll failed"; break; }
        if (fds[0].revents) {
            char extra;
            ssize_t n = recv(p->fd,&extra,1,MSG_PEEK);
            end_reason = n > 0 ? "unexpected subscriber input" :
                n == 0 ? "subscriber closed its stream" : "subscriber socket error";
            break;
        }
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            end_reason = "subscription wake pipe failed"; break;
        }
        char bytes[128]; while (read(wake[0],bytes,sizeof(bytes)) > 0) {}
        pthread_mutex_lock(&s->mu); bool stop=s->stopping; pthread_mutex_unlock(&s->mu);
        if (stop) { end_reason = "host stopping"; break; }
        reply=management_snapshot(s,NULL);
    }
    pthread_mutex_lock(&s->mu);
    p->discovery_wake = NULL;
    if (s->stopping) end_reason = "host stopping";
    pthread_mutex_unlock(&s->mu);
    if (watched) fprintf(stderr,"host: management subscription ended: %s\n",end_reason);
    if (watched) md_host_access_unwatch(s->access,&wake[1]);
    for (int i=0;i<2;++i) if (wake[i]>=0) close(wake[i]);
    cJSON_Delete(j);
    pthread_mutex_lock(&s->mu);
    close(p->fd); p->fd = -1; p->done = true;
    pthread_mutex_unlock(&s->mu);
    return NULL;
}
static void *accept_peers(void *data) {
    MdManagementIpc *s = data;
    for (;;) {
        struct pollfd pollfds[2] = {
            { .fd = s->listener, .events = POLLIN },
            { .fd = s->stop_pipe[0], .events = POLLIN },
        };
        int rc = poll(pollfds,2,-1);
        if (rc < 0 && errno == EINTR) continue;
        pthread_mutex_lock(&s->mu);
        bool stop = s->stopping;
        pthread_mutex_unlock(&s->mu);
        if (stop || rc < 0) break;
        int fd = accept(s->listener,NULL,NULL);
        if (fd < 0) continue;
        fcntl(fd,F_SETFD,FD_CLOEXEC); fcntl(fd,F_SETFL,O_NONBLOCK);
#ifdef __APPLE__
        int one = 1; setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof(one));
#endif
        if (!md_management_peer_is_user(fd,(uint64_t)geteuid())) { close(fd); continue; }
        Peer *slot = NULL;
        for (size_t i=0; i<PEERS; ++i) {
            Peer *p = &s->peers[i];
            pthread_mutex_lock(&s->mu); bool done = p->used && p->done; pthread_mutex_unlock(&s->mu);
            if (done) { pthread_join(p->thread,NULL); p->used = false; }
            if (!p->used && !slot) slot = p;
        }
        if (!slot) { close(fd); continue; }
        pthread_mutex_lock(&s->mu);
        *slot = (Peer){ .server=s, .fd=fd, .used=true };
        pthread_mutex_unlock(&s->mu);
        if (pthread_create(&slot->thread,NULL,serve_peer,slot)) { close(fd); slot->used=false; }
    }
    return NULL;
}
static const char *claim_endpoint(MdManagementIpc *s) {
    char path[PATH_MAX];
    snprintf(path,sizeof(path),"%s.lock",s->path);
    s->lock_fd=open(path,O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
    struct stat lock, named;
    if (s->lock_fd<0 || fstat(s->lock_fd,&lock) || !S_ISREG(lock.st_mode) ||
        lock.st_uid!=geteuid() || (lock.st_mode&0777)!=0600 || lock.st_nlink!=1)
        return "management lock unavailable (expected a regular, same-user mode 0600 file)";
    if (flock(s->lock_fd,LOCK_EX|LOCK_NB))
        return errno == EWOULDBLOCK ? "management lock held by another host (live or starting)" : strerror(errno);
    if (lstat(path,&named) || named.st_dev!=lock.st_dev || named.st_ino!=lock.st_ino)
        return "management lock changed while claiming endpoint";
    struct stat stale, current;
    if (lstat(s->path,&stale)) return errno==ENOENT ? NULL : strerror(errno);
    if (!S_ISSOCK(stale.st_mode)) return "existing endpoint is not a socket";
    if (stale.st_uid!=geteuid()) return "existing socket has the wrong owner";
    if ((stale.st_mode&0777)!=0600) return "existing socket has the wrong mode (expected 0600)";
    int fd=unix_socket(); if (fd<0) return strerror(errno);
    struct sockaddr_un addr={.sun_family=AF_UNIX};strcpy(addr.sun_path,s->path);
    int rc=connect(fd,(struct sockaddr *)&addr,sizeof(addr)), error=errno;
    close(fd);
    if (!rc) return "existing socket has a live listener";
    if (error!=ECONNREFUSED) return "existing socket could not be confirmed stale";
    if (lstat(s->path,&current) || current.st_dev!=stale.st_dev || current.st_ino!=stale.st_ino ||
        current.st_mode!=stale.st_mode || current.st_uid!=stale.st_uid)
        return "stale socket changed while claiming endpoint";
    if (unlink(s->path)) return "stale socket could not be removed";
    fprintf(stderr,"host: reclaimed stale management socket: %s\n",s->path);
    return NULL;
}
static MdManagementIpc *management_start(MdHostAccess *a, MdNostr *n, const char *key,
    const char *path, uint32_t supported, void (*wake)(void *), void *data,
    MdAccountBinding *owner, bool configured_relays) {
    MdManagementIpc *s = calloc(1,sizeof(*s)); if (!s) { perror("host: management endpoint allocation"); return NULL; }
    s->lock_fd = -1;
    s->listener = -1; s->stop_pipe[0] = s->stop_pipe[1] = -1; s->access=a; s->nostr=n; s->supported=supported; s->wake=wake; s->data=data;
    const char *reason = "invalid management socket path";
    if (path) { if (strlen(path) >= sizeof(s->path)) goto fail; strcpy(s->path,path); }
    else if (md_management_path(key,s->path,sizeof(s->path))) goto fail;
    reason = "non-private or non-canonical parent (expected a same-user mode 0700 directory)";
    if (!private_parent(s->path)) goto fail;
    struct stat st;
    reason = claim_endpoint(s);
    if (reason) goto fail;
    s->listener = unix_socket(); if (s->listener < 0) { reason = strerror(errno); goto fail; }
    struct sockaddr_un addr = { .sun_family=AF_UNIX }; strcpy(addr.sun_path,s->path);
    if (bind(s->listener,(struct sockaddr *)&addr,sizeof(addr))) { reason = strerror(errno); goto fail; }
    if (lstat(s->path,&st)) { reason = strerror(errno); goto bound_fail; }
    s->dev=st.st_dev; s->ino=st.st_ino;
    if (chmod(s->path,0600) || listen(s->listener,PEERS)) { reason = strerror(errno); goto bound_fail; }
    if (pipe(s->stop_pipe)) { reason = strerror(errno); goto bound_fail; }
    for (int i=0; i<2; ++i) {
        if (fcntl(s->stop_pipe[i],F_SETFD,FD_CLOEXEC) ||
            fcntl(s->stop_pipe[i],F_SETFL,O_NONBLOCK)) { reason = strerror(errno); goto bound_fail; }
    }
    int err = pthread_mutex_init(&s->mu,NULL);
    if (err) { reason = strerror(err); goto bound_fail; }
    s->announcement = md_host_announcement_start(n, owner, configured_relays, discovery_changed, s);
    if ((err = pthread_create(&s->thread,NULL,accept_peers,s))) {
        md_host_announcement_stop(s->announcement);
        pthread_mutex_destroy(&s->mu); reason = strerror(err); goto bound_fail;
    }
    return s;
bound_fail:
    if (!lstat(s->path,&st) && st.st_dev==s->dev && st.st_ino==s->ino) unlink(s->path);
fail:
    fprintf(stderr,"host: management endpoint %s: %s\n", s->path[0] ? s->path : "(unset)", reason);
    for (int i=0; i<2; ++i) if (s->stop_pipe[i] >= 0) close(s->stop_pipe[i]);
    if (s->listener >= 0) close(s->listener);
    if (s->lock_fd >= 0) close(s->lock_fd);
    free(s); return NULL;
}
MdManagementIpc *md_management_start(MdHostAccess *a, MdNostr *n, const char *key,
    const char *path, uint32_t caps, void (*wake)(void *), void *data) {
    return management_start(a,n,key,path,caps,wake,data,NULL,false);
}
MdManagementIpc *md_management_start_managed(MdHostAccess *a, MdNostr *n, const char *key,
    const char *path, uint32_t caps, void (*wake)(void *), void *data) {
    return management_start(a,n,key,path,caps,wake,data,NULL,false);
}
MdManagementIpc *md_management_start_host(MdHostAccess *a, MdNostr *n, const char *key,
    const char *path, uint32_t caps, void (*wake)(void *), void *data, bool managed,
    MdAccountBinding *owner, bool configured_relays) {
    (void)managed;
    return management_start(a,n,key,path,caps,wake,data,owner,configured_relays);
}
void md_management_stop(MdManagementIpc *s) {
    if (!s) return;
    md_host_announcement_shutdown(s->announcement);
    md_host_access_stop(s->access);
    pthread_mutex_lock(&s->mu); s->stopping = true; pthread_mutex_unlock(&s->mu);
    char stop = 1;
    (void)write(s->stop_pipe[1],&stop,1);
    pthread_join(s->thread,NULL);
    for (size_t i=0; i<PEERS; ++i) if (s->peers[i].used) {
        pthread_mutex_lock(&s->mu);
        if (s->peers[i].fd >= 0) shutdown(s->peers[i].fd,SHUT_RDWR);
        pthread_mutex_unlock(&s->mu);
        pthread_join(s->peers[i].thread,NULL);
    }
    md_host_announcement_stop(s->announcement);
    close(s->listener);
    close(s->stop_pipe[0]); close(s->stop_pipe[1]);
    struct stat st;
    if (!lstat(s->path,&st) && st.st_dev == s->dev && st.st_ino == s->ino) unlink(s->path);
    if (s->lock_fd >= 0) close(s->lock_fd);
    pthread_mutex_destroy(&s->mu); free(s);
}
int md_management_connect(const char *path) {
    struct stat st;
    if (!private_parent(path) || lstat(path,&st) || !S_ISSOCK(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077)) return -1;
    int fd = unix_socket(); if (fd < 0) return -1;
    struct sockaddr_un addr = { .sun_family=AF_UNIX }; strcpy(addr.sun_path,path);
    int rc = connect(fd,(struct sockaddr *)&addr,sizeof(addr));
    if (rc && errno == EINPROGRESS) {
        int error = 0; socklen_t size = sizeof(error);
        rc = !ready(fd,POLLOUT,md_now_ms()+5000) || getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&size) || error;
    }
    if (!rc && md_management_peer_is_user(fd,(uint64_t)geteuid())) return fd;
    close(fd); return -1;
}
cJSON *md_management_call(const char *path, const cJSON *j) {
    int fd = md_management_connect(path);
    if (fd < 0) return NULL;
    JsonReadBuffer input = {0};
    cJSON *reply = send_json(fd,j) ? read_json(fd, &input, MD_MANAGEMENT_REPLY_MAX) : NULL;
    close(fd); return reply;
}
#else
int md_management_path(const char *key, char *out, size_t size) {
    if (!key || strlen(key) != 64 || strspn(key,"0123456789abcdef") != 64) return -1;
    PTOKEN_USER user = md_ipc_process_user(GetCurrentProcess());
    if (!user) return -1;
    LPSTR sid = NULL;
    int n = -1;
    if (ConvertSidToStringSidA(user->User.Sid, &sid)) {
        n = snprintf(out,size,MD_IPC_LOCAL_PIPE_PREFIX "metadesk-host-%s-%s",sid,key);
        LocalFree(sid);
    }
    free(user);
    return n < 0 || (size_t)n >= size || n >= MD_IPC_LOCAL_PIPE_PATH_MAX ? -1 : 0;
}

static bool pipe_send_json(HANDLE pipe, HANDLE io, HANDLE stop, const cJSON *json, size_t limit) {
    char *text = cJSON_PrintUnformatted(json);
    if (!text) return false;
    size_t len = strlen(text);
    if (len >= limit) { free(text); return false; }
    text[len++] = '\n';
    uint64_t deadline = GetTickCount64() + 5000;
    size_t pos = 0;
    while (pos < len) {
        int n = md_ipc_pipe_write(pipe,io,stop,deadline,text+pos,(DWORD)(len-pos));
        if (n <= 0) break;
        pos += (size_t)n;
    }
    free(text);
    return pos == len;
}

/* Reading one byte at a time preserves the first extra byte for the
 * subscription's input/EOF watch. No parsing before the SID check. */
static bool pipe_read_line(HANDLE pipe, HANDLE io, HANDLE stop, char *buf, size_t limit, bool idle) {
    uint64_t deadline = GetTickCount64() + 5000;
    for (size_t pos=0; pos<limit; ++pos) {
        char c;
        if (md_ipc_pipe_read(pipe,io,stop,NULL,idle && !pos ? UINT64_MAX : deadline,&c,1) != 1 || !c)
            return false;
        if (!pos && idle) deadline = GetTickCount64() + 5000;
        if (c == '\n') { buf[pos] = 0; return true; }
        buf[pos] = c;
    }
    return false;
}

static uint64_t next_expiry(const MdHostAccessSnapshot *v) {
    int64_t now = (int64_t)time(NULL);
    uint64_t deadline = UINT64_MAX, tick = GetTickCount64();
    for (size_t i=0; i<v->count; ++i) {
        int64_t left = v->requests[i].request.expires_at - now;
        uint64_t due = tick + (left > 0 ? (uint64_t)left * 1000 : 0);
        if (due < deadline) deadline = due;
    }
    return deadline;
}

static void serve_pipe(Peer *p) {
    MdManagementIpc *s = p->server;
    char line[REQUEST_MAX_BYTES];
    if (!pipe_read_line(p->pipe,p->io,s->stop,line,sizeof(line),false) ||
        !md_ipc_pipe_client_is_owner(p->pipe)) return;
    cJSON *j = cJSON_ParseWithOpts(line,NULL,true);
    /* Command admission linearizes here against quiesce. Do not hold mu
     * across dispatch: an admitted publication may need bridge stop to wake. */
    pthread_mutex_lock(&s->mu);
    bool stopping = s->stopping;
    pthread_mutex_unlock(&s->mu);
    if (stopping) { cJSON_Delete(j); return; }
    const char *error = j ? dispatch(s,j) : "invalid";
    HANDLE wake = NULL;
    bool watched = false;
    if (wants_subscription(j,error)) {
        wake = CreateEventA(NULL,FALSE,FALSE,NULL);
        watched = wake && md_host_access_watch(s->access,notify_event,wake) == 0;
        if (!watched) error = "subscription_unavailable";
        else {
            pthread_mutex_lock(&s->mu);
            p->discovery_wake = wake;
            pthread_mutex_unlock(&s->mu);
        }
    }
    cJSON *reply = dispatch_reply(s,j,error);
    cJSON_Delete(j);
    uint64_t sent_revision = 0, sent_discovery = 0;
    bool first = true;
    for (;;) {
        cJSON *rev = item(reply,"revision");
        uint64_t revision = rev ? (uint64_t)rev->valuedouble : 0;
        uint64_t discovery = discovery_revision(reply);
        bool sent = rev && ((!first && sent_revision == revision && sent_discovery == discovery) ||
            pipe_send_json(p->pipe,p->io,s->stop,reply,MD_MANAGEMENT_REPLY_MAX));
        cJSON_Delete(reply);
        if (!sent) break;
        char extra;
        if (!watched) {
            /* DisconnectNamedPipe discards unread data. The caller closes
             * after the reply; bound the wait without FlushFileBuffers. */
            md_ipc_pipe_read(p->pipe,p->io,s->stop,NULL,GetTickCount64()+5000,&extra,1);
            break;
        }
        first = false;
        sent_revision = revision;
        sent_discovery = discovery;
        MdHostAccessSnapshot v;
        md_host_access_snapshot(s->access,(int64_t)time(NULL),&v);
        if (v.revision == sent_revision &&
            md_ipc_pipe_read(p->pipe,p->io,s->stop,wake,next_expiry(&v),&extra,1) != 0) break;
        reply = dispatch_reply(s,NULL,NULL);
    }
    pthread_mutex_lock(&s->mu);
    p->discovery_wake = NULL;
    pthread_mutex_unlock(&s->mu);
    if (watched) md_host_access_unwatch(s->access,wake);
    if (wake) CloseHandle(wake);
}

static void *accept_pipe(void *data) {
    Peer *p = data;
    while (WaitForSingleObject(p->server->stop,0) == WAIT_TIMEOUT) {
        int accepted = md_ipc_pipe_accept(p->pipe,p->io,p->server->stop);
        if (accepted < 0) break;
        if (accepted) serve_pipe(p);
        DisconnectNamedPipe(p->pipe);
    }
    return NULL;
}

static void destroy_pipes(MdManagementIpc *s) {
    if (s->stop) SetEvent(s->stop);
    for (size_t i=0; i<PEERS; ++i) {
        Peer *p = &s->peers[i];
        if (p->used) pthread_join(p->thread,NULL);
    }
    for (size_t i=0; i<PEERS; ++i) {
        Peer *p = &s->peers[i];
        if (p->pipe && p->pipe != INVALID_HANDLE_VALUE) CloseHandle(p->pipe);
        if (p->io) CloseHandle(p->io);
    }
    md_host_announcement_stop(s->announcement);
    if (s->stop) CloseHandle(s->stop);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

static MdManagementIpc *management_start(MdHostAccess *a,MdNostr *n,const char *key,const char *path,
    uint32_t caps,void (*wake)(void *),void *data,bool managed,
    MdAccountBinding *owner,bool configured_relays) {
    (void)managed; /* Named pipes have no stale filesystem endpoint to reclaim. */
    char name[MD_IPC_LOCAL_PIPE_PATH_MAX];
    if (!path) {
        if (md_management_path(key,name,sizeof(name))) return NULL;
        path = name;
    }
    MdManagementIpc *s = calloc(1,sizeof(*s));
    if (!s) return NULL;
    if (pthread_mutex_init(&s->mu,NULL)) { free(s); return NULL; }
    s->access=a; s->nostr=n; s->supported=caps; s->wake=wake; s->data=data;
    s->stopping = true; /* Don't dispatch until every worker exists. */
    s->stop = CreateEventA(NULL,TRUE,FALSE,NULL);
    if (!s->stop) goto fail;
    for (size_t i=0; i<PEERS; ++i) {
        Peer *p = &s->peers[i];
        p->server = s;
        p->pipe = md_ipc_owner_pipe(path,PEERS,i==0);
        if (p->pipe == INVALID_HANDLE_VALUE) goto fail;
        p->io = CreateEventA(NULL,TRUE,FALSE,NULL);
        if (!p->io) goto fail;
    }
    s->announcement = md_host_announcement_start(n,owner,configured_relays,discovery_changed,s);
    pthread_mutex_lock(&s->mu);
    for (size_t i=0; i<PEERS; ++i) {
        Peer *p = &s->peers[i];
        if (pthread_create(&p->thread,NULL,accept_pipe,p)) {
            pthread_mutex_unlock(&s->mu);
            goto fail;
        }
        p->used = true;
    }
    s->stopping = false;
    pthread_mutex_unlock(&s->mu);
    return s;
fail:
    destroy_pipes(s);
    return NULL;
}

MdManagementIpc *md_management_start_managed(MdHostAccess *a,MdNostr *n,const char *key,const char *path,
    uint32_t caps,void (*wake)(void *),void *data) {
    return management_start(a,n,key,path,caps,wake,data,true,NULL,false);
}
MdManagementIpc *md_management_start(MdHostAccess *a,MdNostr *n,const char *key,const char *path,
    uint32_t caps,void (*wake)(void *),void *data) {
    return management_start(a,n,key,path,caps,wake,data,false,NULL,false);
}
MdManagementIpc *md_management_start_host(MdHostAccess *a,MdNostr *n,const char *key,const char *path,
    uint32_t caps,void (*wake)(void *),void *data,bool managed,MdAccountBinding *owner,bool configured_relays) {
    return management_start(a,n,key,path,caps,wake,data,managed,owner,configured_relays);
}
void md_management_quiesce(MdManagementIpc *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->stopping = true;
    pthread_mutex_unlock(&s->mu);
    SetEvent(s->stop);
    md_host_announcement_shutdown(s->announcement);
    md_host_access_stop(s->access);
}
void md_management_stop(MdManagementIpc *s) {
    if (!s) return;
    md_management_quiesce(s);
    destroy_pipes(s);
}
cJSON *md_management_call(const char *path,const cJSON *j) {
    HANDLE pipe = md_ipc_open_owner_pipe(path,GetTickCount64()+5000);
    if (pipe == INVALID_HANDLE_VALUE) return NULL;
    HANDLE io = CreateEventA(NULL,TRUE,FALSE,NULL);
    char line[MD_MANAGEMENT_REPLY_MAX];
    cJSON *reply = io && pipe_send_json(pipe,io,NULL,j,REQUEST_MAX_BYTES) &&
        pipe_read_line(pipe,io,NULL,line,sizeof(line),false) ? cJSON_ParseWithOpts(line,NULL,true) : NULL;
    if (io) CloseHandle(io);
    CloseHandle(pipe);
    return reply;
}
#endif

struct MdManagementSubscription {
#ifdef _WIN32
    HANDLE pipe, io;
#else
    int fd;
    JsonReadBuffer input;
#endif
    bool terminal;
};

void md_management_subscription_close(MdManagementSubscription *sub) {
    if (!sub) return;
#ifdef _WIN32
    if (sub->pipe != INVALID_HANDLE_VALUE) CloseHandle(sub->pipe);
    if (sub->io) CloseHandle(sub->io);
#else
    if (sub->fd >= 0) close(sub->fd);
#endif
    free(sub);
}

MdManagementSubscription *md_management_subscribe(const char *path) {
    MdManagementSubscription *sub = calloc(1,sizeof(*sub));
    if (!sub) return NULL;
    cJSON *j = cJSON_Parse("{\"v\":1,\"method\":\"management.subscribe\"}");
#ifdef _WIN32
    sub->pipe = md_ipc_open_owner_pipe(path,GetTickCount64()+5000);
    sub->io = CreateEventA(NULL,TRUE,FALSE,NULL);
    bool sent = j && sub->pipe != INVALID_HANDLE_VALUE && sub->io &&
        pipe_send_json(sub->pipe,sub->io,NULL,j,REQUEST_MAX_BYTES);
#else
    sub->fd = md_management_connect(path);
    bool sent = j && sub->fd >= 0 && send_json(sub->fd,j);
#endif
    cJSON_Delete(j);
    if (sent) return sub;
    md_management_subscription_close(sub);
    return NULL;
}

cJSON *md_management_subscription_next(MdManagementSubscription *sub) {
    if (!sub || sub->terminal) return NULL;
    cJSON *reply = NULL;
#ifdef _WIN32
    char line[MD_MANAGEMENT_REPLY_MAX];
    if (pipe_read_line(sub->pipe,sub->io,NULL,line,sizeof(line),true))
        reply = cJSON_ParseWithOpts(line,NULL,true);
#else
    if (sub->input.pos != sub->input.end) {
        reply = read_json(sub->fd, &sub->input, MD_MANAGEMENT_REPLY_MAX);
    } else {
        struct pollfd p = {.fd=sub->fd,.events=POLLIN};
        int rc;
        do { rc = poll(&p,1,-1); } while (rc < 0 && errno == EINTR);
        if (rc > 0 && (p.revents & POLLIN))
            reply = read_json(sub->fd, &sub->input, MD_MANAGEMENT_REPLY_MAX);
    }
#endif
    sub->terminal = !reply;
    return reply;
}

static int usage(void) {
    fprintf(stderr,"Usage: metadesk-host session|requests [--socket ABSOLUTE_PATH | --host-key HEX] list\n"
        "       metadesk-host session [endpoint] kick SESSION_ID GENERATION REVISION\n"
        "       metadesk-host requests [endpoint] approve REQUEST_ID GENERATION REVISION CAPS [--remember]\n"
        "       metadesk-host requests [endpoint] deny REQUEST_ID GENERATION REVISION\n"
        "Use exact generation/revision from list JSON; caps: canonical video,agent,input,monitor,clipboard subset.\n");
    return 2;
}
int md_host_management_cli(const char *area, int argc, char **argv) {
#ifdef _WIN32
    char path[MD_IPC_LOCAL_PIPE_PATH_MAX];
#else
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
#endif
    if (argc < 3) return usage();
    if (!strcmp(argv[0],"--socket")) {
        if (strlen(argv[1]) >= sizeof(path)) return usage(); strcpy(path,argv[1]);
    } else if (!strcmp(argv[0],"--host-key")) {
        if (md_management_path(argv[1],path,sizeof(path))) return usage();
    } else return usage();
    argc -= 2; argv += 2;
    bool list = !strcmp(argv[0],"list"), requests = !strcmp(area,"requests");
    bool approve = requests && !strcmp(argv[0],"approve");
    bool deny = requests && !strcmp(argv[0],"deny");
    bool kick = !requests && !strcmp(argv[0],"kick");
    bool remember = approve && argc == 6 && !strcmp(argv[5],"--remember");
    if ((!list && !approve && !deny && !kick) || (list && argc != 1) ||
        ((deny || kick) && argc != 4) || (approve && argc != 5 && !remember)) return usage();
    cJSON *j = cJSON_CreateObject(); cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method",list ? (requests ? "requests.list" : "session.list") : kick ? "session.kick" : "requests.decide");
    if (!list) {
        char *end; if (!argv[3][0] || strspn(argv[3],"0123456789") != strlen(argv[3])) { cJSON_Delete(j); return usage(); }
        double rev = strtod(argv[3],&end);
        if (*end || rev < 1 || rev > 9007199254740991.0 || floor(rev) != rev) { cJSON_Delete(j); return usage(); }
        cJSON_AddStringToObject(j,kick ? "session_id" : "request_id",argv[1]);
        cJSON_AddStringToObject(j,"generation",argv[2]); cJSON_AddNumberToObject(j,"revision",rev);
        if (!kick) cJSON_AddStringToObject(j,"decision",approve ? "approve" : "deny");
        if (approve) {
            uint32_t caps;
            if (md_nostr_parse_caps(argv[4],&caps) || !caps) { cJSON_Delete(j); return usage(); }
            cJSON_AddNumberToObject(j,"caps",caps); cJSON_AddBoolToObject(j,"remember",remember);
        }
    }
    cJSON *reply = md_management_call(path,j); cJSON_Delete(j);
    if (!reply) { fprintf(stderr,"management: endpoint unavailable, unsafe, wrong owner, or response deadline exceeded\n"); return 1; }
    char *text = cJSON_PrintUnformatted(reply);
    if (text) { puts(text); free(text); }
    int rc = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply,"ok")) ? 0 : 1;
    cJSON_Delete(reply); return rc;
}

/* Render peer owners with the same fingerprint/npub helpers as access lists. */
static void features_cli_owner_names(cJSON *status) {
    cJSON *row, *op;
    cJSON_ArrayForEach(row,status) {
        cJSON_ArrayForEach(op,item(row,"operations")) {
            MdIdentity owner = {0};
            const char *peer = str(op,"owner_pubkey");
            char fingerprint[MD_KEY_FINGERPRINT_SIZE];
            if (!peer || !md_key_fingerprint(peer,fingerprint)) continue;
            snprintf(owner.pubkey,sizeof(owner.pubkey),"%s",peer);
            char *npub = md_identity_npub(&owner);
            cJSON_AddStringToObject(op,"owner_fingerprint",fingerprint);
            if (npub) cJSON_AddStringToObject(op,"owner_npub",npub);
            free(npub);
        }
    }
}

int md_management_features_cli(const char *path, int argc, char **argv) {
    bool stop = argc >= 2 && argc <= 3 && !strcmp(argv[0],"stop");
    if (!stop && (argc != 1 || strcmp(argv[0],"features"))) return 2;
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method","management.snapshot");
    cJSON *reply = md_management_call(path,j);
    const char *generation = str(reply,"generation");
    if (stop && generation) {
        cJSON_SetValuestring(item(j,"method"),"feature.stop");
        cJSON_AddStringToObject(j,"generation",generation);
        cJSON_AddStringToObject(j,"feature",argv[1]);
        if (argc == 3) cJSON_AddStringToObject(j,"operation_id",argv[2]);
        cJSON_Delete(reply);
        reply = md_management_call(path,j);
    }
    cJSON_Delete(j);
    if (!reply) {
        fprintf(stderr,"access: management endpoint unavailable\n");
        return 1;
    }
    cJSON *status = cJSON_GetObjectItemCaseSensitive(reply,"feature_status");
    int rc = !cJSON_IsTrue(item(reply,"ok")) || !cJSON_IsArray(status);
    if (rc) fprintf(stderr,"access: %s\n",str(reply,"error") ? str(reply,"error") : "feature status unavailable");
    else {
        features_cli_owner_names(status);
        char *text = cJSON_PrintUnformatted(status);
        if (text) { puts(text); free(text); } else rc = 1;
    }
    cJSON_Delete(reply);
    return rc;
}

static void feature_text(uint32_t features, char *out, size_t size) {
    const char *names[MD_FEATURE_COUNT];
    int n = md_features_to_strings(features & MD_FEATURE_ALL, names, MD_FEATURE_COUNT);
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < n && used < size; ++i) {
        int w = snprintf(out + used, size - used, "%s%s", i ? "," : "", names[i]);
        if (w < 0) break;
        used += (size_t)w;
    }
    if (n <= 0) snprintf(out, size, "none");
}

static const cJSON *grant_client(const cJSON *reply, const char *peer) {
    const cJSON *client;
    cJSON_ArrayForEach(client, item(reply,"clients"))
        if (str(client,"peer") && !strcmp(str(client,"peer"), peer)) return client;
    return NULL;
}

static bool grant_features(const cJSON *client, uint32_t *out) {
    uint64_t bits;
    if (!number(client,"features",&bits) || (bits & ~(uint64_t)MD_FEATURE_ALL)) return false;
    *out = (uint32_t)bits;
    return true;
}

/* Canonical row: hex, caps, granted features, and the policy ceiling. */
static void grant_row(const cJSON *client, uint32_t features, uint32_t grantable) {
    char granted[96], enabled[96];
    feature_text(features, granted, sizeof(granted));
    feature_text(grantable, enabled, sizeof(enabled));
    const char *caps = str(client,"caps");
    printf("%s\t%s\tfeatures_v1:%s\tenabled:%s\n", str(client,"peer"), caps ? caps : "",
           granted, enabled);
}

static const char *grant_error_text(const char *error) {
    static const struct { const char *code, *text; } map[] = {
        {"conflict", "the host policy or access state changed concurrently; reread and retry"},
        {"access_busy", "another access edit is in progress; retry"},
        {"policy_unavailable", "the host allowlist is not loaded from relay history yet"},
        {"feature_vocabulary_required", "this principal's feature record was written by a writer "
            "this host cannot edit safely (older or newer vocabulary); use access remove, or "
            "edit it from a Manager that recognizes it"},
        {"feature_not_enabled", "the host capability policy does not enable a requested feature"},
        {"publish_failed", "no relay acknowledged the updated allowlist (OK false, CLOSED, "
            "AUTH or signer failure); the grant did not change"},
        {"invalid", "the host refused the request as malformed"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(*map); ++i)
        if (!strcmp(map[i].code, error)) return map[i].text;
    return error;
}

int md_management_grants_cli(const char *path, MdGrantsOp op, const char *peer,
                             uint32_t features, bool confirm_shell) {
    if (!peer || strlen(peer) != 64 || strspn(peer,"0123456789abcdef") != 64 ||
        (features & ~(uint32_t)MD_FEATURE_ALL) || op < MD_GRANTS_SHOW || op > MD_GRANTS_SET) return 2;
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method","access.list");
    cJSON *reply = md_management_call(path,j);
    cJSON_Delete(j);
    if (!reply) {
        fprintf(stderr,"access: management endpoint unavailable\n");
        return 1;
    }
    int rc = 1;
    uint32_t vocabulary = 0, current = 0, caps = 0;
    uint64_t grantable = 0, policy_version = 0, revision = 0;
    const cJSON *client = grant_client(reply, peer);
    const char *generation = str(reply,"generation");
    /* An older host has no feature vocabulary or policy ceiling to check against. */
    if (md_features_read(reply,&vocabulary) || vocabulary != MD_FEATURE_ALL ||
        !number(reply,"grantable_features",&grantable) || (grantable & ~(uint64_t)MD_FEATURE_ALL)) {
        fprintf(stderr,"access: this host does not support feature grants over management IPC; upgrade the host\n");
        goto done;
    }
    if (!cJSON_IsTrue(item(reply,"policy_available")) || !generation ||
        !number(reply,"policy_version",&policy_version) || !number(reply,"revision",&revision)) {
        fprintf(stderr,"access: %s\n", grant_error_text("policy_unavailable"));
        goto done;
    }
    if (!client) {
        fprintf(stderr,"access: %s is not in the host allowlist; add it first with `access add`\n", peer);
        goto done;
    }
    if (cJSON_IsTrue(item(client,"review_required"))) {
        fprintf(stderr,"access: %s needs legacy public review; run `access migrate` first\n", peer);
        goto done;
    }
    if (cJSON_IsTrue(item(client,"feature_locked")) || !grant_features(client,&current)) {
        fprintf(stderr,"access: %s carries an unknown feature vocabulary; this CLI cannot edit it "
                "(use access remove to revoke it entirely)\n", peer);
        goto done;
    }
    if (!str(client,"caps") || md_nostr_parse_caps(str(client,"caps"),&caps)) {
        fprintf(stderr,"access: %s has non-canonical caps; run `access migrate` first\n", peer);
        goto done;
    }
    if (op == MD_GRANTS_SHOW) {
        grant_row(client, current, (uint32_t)grantable);
        rc = fflush(stdout) ? 1 : 0;
        goto done;
    }
    uint32_t next = op == MD_GRANTS_GRANT ? current | features :
                    op == MD_GRANTS_REVOKE ? current & ~features : features;
    uint32_t added = next & ~current, refused = added & ~(uint32_t)grantable;
    if (refused) {
        char names[96], enabled[96];
        feature_text(refused, names, sizeof(names));
        feature_text((uint32_t)grantable, enabled, sizeof(enabled));
        fprintf(stderr,"access: not enabled by the host capability policy: %s (enabled: %s)\n",
                names, enabled);
        goto done;
    }
    if ((added & MD_FEATURE_SHELL) && !confirm_shell) {
        fprintf(stderr,"access: granting shell requires --i-understand-shell-runs-commands. "
                "This grant runs arbitrary commands as you.\n");
        rc = 2;
        goto done;
    }
    if (!caps && !next) {
        fprintf(stderr,"access: %s would keep no caps and no features; use `access remove` to revoke it\n",
                peer);
        goto done;
    }
    if (next == current) {
        grant_row(client, current, (uint32_t)grantable);
        rc = fflush(stdout) ? 1 : 0;
        goto done;
    }
    if (added & MD_FEATURE_SHELL)
        fprintf(stderr,"access: warning: This grant runs arbitrary commands as you. Cleanup is not "
                "isolation; deliberately detached processes can outlive the terminal.\n");
    j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method","access.set");
    cJSON_AddStringToObject(j,"generation",generation);
    cJSON_AddNumberToObject(j,"revision",(double)revision);
    cJSON_AddStringToObject(j,"peer",peer);
    cJSON_AddNumberToObject(j,"policy_version",(double)policy_version);
    cJSON_AddNumberToObject(j,"caps",caps);
    cJSON_AddNumberToObject(j,"features",next);
    cJSON *edited = md_features_write(j,MD_FEATURE_ALL) ? NULL : md_management_call(path,j);
    cJSON_Delete(j);
    cJSON_Delete(reply);
    reply = edited;
    if (!reply) {
        fprintf(stderr,"access: management endpoint unavailable; reread the grant before retrying\n");
        return 1;
    }
    if (!cJSON_IsTrue(item(reply,"ok"))) {
        const char *error = str(reply,"error") ? str(reply,"error") : "invalid";
        fprintf(stderr,"access: %s (%s)\n", grant_error_text(error), error);
        goto done;
    }
    client = grant_client(reply, peer);
    if (!client || !grant_features(client,&current) || current != next) {
        fprintf(stderr,"access: the host accepted the edit but its policy does not show it; reread\n");
        goto done;
    }
    grant_row(client, current, (uint32_t)grantable);
    rc = fflush(stdout) ? 1 : 0;
done:
    cJSON_Delete(reply);
    return rc;
}
