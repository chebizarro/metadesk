/*
 * metadesk — session.c
 * Session state machine + signaling JSON payloads. See spec §4.
 */
#include "session.h"
#include "packet.h"
#include "fips_addr.h"
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <cjson/cJSON.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>

void md_session_init(MdSession *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->state = MD_SESSION_IDLE;
    s->keepalive_ms = MD_SESSION_KEEPALIVE_DEFAULT_MS;
}

int md_session_request(MdSession *s, const char *peer_npub, uint32_t caps,
                       MdTreeFormat tree_fmt) {
    if (!s || s->state != MD_SESSION_IDLE)
        return -1;

    s->state = MD_SESSION_REQUESTING;
    s->capabilities = caps;
    s->tree_format = tree_fmt;
    if (peer_npub) {
        strncpy(s->peer_npub, peer_npub, sizeof(s->peer_npub) - 1);
        s->peer_npub[sizeof(s->peer_npub) - 1] = '\0';
    }

    return 0;
}

int md_session_accept(MdSession *s, const char *session_id, uint32_t granted_caps) {
    if (!s || (s->state != MD_SESSION_REQUESTING && s->state != MD_SESSION_IDLE))
        return -1;

    s->state = MD_SESSION_NEGOTIATING;
    s->capabilities = granted_caps;
    if (session_id) {
        strncpy(s->session_id, session_id, sizeof(s->session_id) - 1);
        s->session_id[sizeof(s->session_id) - 1] = '\0';
    }

    return 0;
}

int md_session_activate(MdSession *s) {
    if (!s || s->state != MD_SESSION_NEGOTIATING)
        return -1;

    s->state = MD_SESSION_ACTIVE;
    return 0;
}

int md_session_disconnect(MdSession *s) {
    if (!s || s->state == MD_SESSION_IDLE)
        return -1;

    OPENSSL_cleanse(s->stream_token, sizeof(s->stream_token));
    s->stream_deadline_ms = 0;
    s->state = MD_SESSION_DISCONNECTING;
    return 0;
}

void md_session_reset(MdSession *s) {
    md_session_init(s);
}

bool md_session_on_ping(MdSession *s, uint64_t timestamp_ms) {
    if (!s || s->state != MD_SESSION_ACTIVE)
        return false;

    s->last_ping_ms = timestamp_ms;
    return true; /* caller should send pong */
}

void md_session_on_pong(MdSession *s, uint64_t timestamp_ms) {
    if (!s) return;
    s->last_pong_ms = timestamp_ms;
}

bool md_session_is_timed_out(const MdSession *s, uint64_t now_ms) {
    if (!s || s->state != MD_SESSION_ACTIVE)
        return false;

    if (s->last_pong_ms == 0)
        return false; /* no pongs yet, haven't started keepalive */

    if (now_ms <= s->last_pong_ms)
        return false; /* clock rollback or same timestamp */

    return (now_ms - s->last_pong_ms) >= ((uint64_t)s->keepalive_ms * MD_SESSION_KEEPALIVE_TIMEOUT_MULT);
}

static const struct { const char *token; MdFeature bit; } feature_tokens[] = {
    {"screenshot", MD_FEATURE_SCREENSHOT}, {"audio-live", MD_FEATURE_AUDIO_LIVE},
    {"audio-record", MD_FEATURE_AUDIO_RECORD}, {"files-read", MD_FEATURE_FILES_READ},
    {"files-write", MD_FEATURE_FILES_WRITE}, {"shell", MD_FEATURE_SHELL},
};
_Static_assert(sizeof(feature_tokens) / sizeof(*feature_tokens) == MD_FEATURE_COUNT, "feature count");

int md_features_to_strings(uint32_t features, const char **out, size_t capacity) {
    if (features & ~MD_FEATURE_ALL) return -1;
    size_t count = 0;
    for (size_t i = 0; i < MD_FEATURE_COUNT; ++i)
        if (features & feature_tokens[i].bit) ++count;
    if (count > capacity || (count && !out)) return -1;
    size_t j = 0;
    for (size_t i = 0; i < MD_FEATURE_COUNT; ++i)
        if (features & feature_tokens[i].bit) out[j++] = feature_tokens[i].token;
    return (int)count;
}

int md_features_from_strings(const char *const *tokens, size_t count, uint32_t *out) {
    if (!out || count > MD_FEATURE_COUNT || (count && !tokens)) return -1;
    uint32_t bits = 0;
    size_t next = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!tokens[i]) return -1;
        while (next < MD_FEATURE_COUNT && strcmp(tokens[i], feature_tokens[next].token)) ++next;
        if (next == MD_FEATURE_COUNT) return -1;
        bits |= feature_tokens[next++].bit;
    }
    *out = bits;
    return 0;
}

int md_features_read(const cJSON *root, uint32_t *out) {
    if (!cJSON_IsObject(root) || !out) return -1;
    const cJSON *array = NULL, *item;
    cJSON_ArrayForEach(item, root) {
        if (!item->string || strcmp(item->string, "features_v1")) continue;
        if (array) return -1;
        array = item;
    }
    if (!array) { *out = 0; return 0; }
    const char *tokens[MD_FEATURE_COUNT];
    size_t count = 0;
    if (!cJSON_IsArray(array)) return -1;
    cJSON_ArrayForEach(item, array) {
        if (count == MD_FEATURE_COUNT || !cJSON_IsString(item)) return -1;
        tokens[count++] = item->valuestring;
    }
    return count ? md_features_from_strings(tokens, count, out) : -1;
}

int md_features_write(cJSON *root, uint32_t features) {
    if (!features) return 0;
    const char *tokens[MD_FEATURE_COUNT];
    int count = md_features_to_strings(features, tokens, MD_FEATURE_COUNT);
    cJSON *array = count > 0 ? cJSON_CreateStringArray(tokens, count) : NULL;
    if (array && cJSON_AddItemToObject(root, "features_v1", array)) return 0;
    cJSON_Delete(array);
    return -1;
}

/* ── One-use stream binding ─────────────────────────────────── */

int md_session_prepare_binding(MdSession *s, MdSessionAccept *acc, uint64_t now_ms) {
    if (!s || !acc || s->state != MD_SESSION_NEGOTIATING ||
        !s->session_id[0] || s->stream_token[0] ||
        (s->features && (!s->capabilities || (s->features & ~MD_FEATURE_ALL))) ||
        now_ms > UINT64_MAX - MD_SESSION_TOKEN_LIFETIME_MS)
        return -1;
    uint8_t random[32];
    if (RAND_bytes(random, sizeof(random)) != 1)
        return -1; /* Never authorize with predictable fallback entropy. */
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(random); i++) {
        s->stream_token[i * 2] = hex[random[i] >> 4];
        s->stream_token[i * 2 + 1] = hex[random[i] & 15];
    }
    OPENSSL_cleanse(random, sizeof(random));
    s->stream_token[64] = '\0';
    s->stream_deadline_ms = now_ms + MD_SESSION_TOKEN_LIFETIME_MS;
    memset(acc, 0, sizeof(*acc));
    memcpy(acc->session_id, s->session_id, sizeof(acc->session_id));
    memcpy(acc->stream_token, s->stream_token, sizeof(acc->stream_token));
    acc->granted = s->capabilities;
    acc->features = s->features;
    acc->tree_format = s->tree_format;
    return 0;
}

char *md_session_bind_to_json(const MdSessionAccept *acc) {
    if (!acc || !acc->session_id[0] || strlen(acc->stream_token) != 64)
        return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    char *json = NULL;
    if (cJSON_AddStringToObject(root, "type", "session_bind") &&
        cJSON_AddNumberToObject(root, "v", 1) &&
        cJSON_AddStringToObject(root, "session_id", acc->session_id) &&
        cJSON_AddStringToObject(root, "stream_token", acc->stream_token) &&
        !md_features_write(root, acc->features))
        json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

int md_session_consume_binding(MdSession *s, const uint8_t *payload, size_t len,
                               uint64_t now_ms) {
    if (!s || s->state != MD_SESSION_NEGOTIATING || !s->stream_token[0] ||
        !payload || len == 0 || len > MD_SESSION_JSON_MAX ||
        memchr(payload, '\0', len))
        return -1;
    if (now_ms >= s->stream_deadline_ms) {
        OPENSSL_cleanse(s->stream_token, sizeof(s->stream_token));
        return -1;
    }
    char json[MD_SESSION_JSON_MAX + 1];
    memcpy(json, payload, len);
    json[len] = '\0';
    cJSON *root = md_session_json_strings_safe(json) ? cJSON_ParseWithOpts(json, NULL, true) : NULL;
    OPENSSL_cleanse(json, len);
    if (!root) return -1;
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON *sid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "stream_token");
    uint32_t features;
    /* The proof echoes the authenticated reservation, not a new grant. */
    bool valid = cJSON_IsObject(root) &&
        cJSON_GetArraySize(root) == (s->features ? 5 : 4) &&
        !md_features_read(root, &features) && features == s->features &&
        cJSON_IsString(type) && strcmp(type->valuestring, "session_bind") == 0 &&
        cJSON_IsNumber(v) && v->valuedouble == 1 &&
        cJSON_IsString(sid) && strcmp(sid->valuestring, s->session_id) == 0 &&
        cJSON_IsString(token) && strlen(token->valuestring) == 64 &&
        CRYPTO_memcmp(token->valuestring, s->stream_token, 64) == 0;
    if (cJSON_IsString(token))
        OPENSSL_cleanse(token->valuestring, strlen(token->valuestring));
    cJSON_Delete(root);
    if (!valid) return -1;
    OPENSSL_cleanse(s->stream_token, sizeof(s->stream_token));
    s->stream_deadline_ms = 0;
    return md_session_activate(s);
}

/* ── Capability helpers ──────────────────────────────────────── */

static const struct { const char *name; MdCapability bit; } cap_table[] = {
    { "video", MD_CAP_VIDEO },
    { "agent", MD_CAP_AGENT },
    { "input", MD_CAP_INPUT },
    { "monitor", MD_CAP_MONITOR },
    { "clipboard", MD_CAP_CLIPBOARD },
};
#define CAP_TABLE_LEN (sizeof(cap_table) / sizeof(cap_table[0]))

static bool cap_string_to_bit(const char *name, MdCapability *bit_out) {
    if (!name || !bit_out)
        return false;

    for (size_t j = 0; j < CAP_TABLE_LEN; j++) {
        if (strcmp(name, cap_table[j].name) == 0) {
            *bit_out = cap_table[j].bit;
            return true;
        }
    }
    return false;
}

uint32_t md_caps_from_strings(const char **strs, int count) {
    uint32_t caps = 0;
    for (int i = 0; i < count; i++) {
        MdCapability bit;
        if (cap_string_to_bit(strs[i], &bit))
            caps |= bit;
    }
    return caps;
}

static int parse_capability_array(cJSON *caps, uint32_t *out_caps) {
    if (!out_caps)
        return -1;

    *out_caps = 0;
    if (!caps)
        return 0;
    if (!cJSON_IsArray(caps))
        return -1;

    int count = cJSON_GetArraySize(caps);
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(caps, i);
        if (!cJSON_IsString(item))
            return -1;

        MdCapability bit;
        if (!cap_string_to_bit(item->valuestring, &bit))
            return -1;
        *out_caps |= bit;
    }
    return 0;
}

int md_caps_to_strings(uint32_t caps, const char **out, int max_out) {
    int n = 0;
    for (size_t j = 0; j < CAP_TABLE_LEN && n < max_out; j++) {
        if (caps & cap_table[j].bit)
            out[n++] = cap_table[j].name;
    }
    return n;
}

/* ── Request correlation fields (md-6ns) ─────────────────────── */

static bool is_request_id(const char *s) {
    if (!s || strlen(s) != MD_SESSION_REQUEST_ID_LEN) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
    return true;
}

/* Absent: 0. Present and valid: 1. Present and invalid: -1. */
static int parse_request_id(cJSON *root, char out[MD_SESSION_REQUEST_ID_LEN + 1]) {
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "request_id");
    if (!id) return 0;
    if (!cJSON_IsString(id) || !is_request_id(id->valuestring)) return -1;
    memcpy(out, id->valuestring, MD_SESSION_REQUEST_ID_LEN + 1);
    return 1;
}

bool md_session_fips_node_valid(const char *npub) {
    char hex[65];
    return npub && strlen(npub) < MD_SESSION_FIPS_NODE_MAX &&
           md_fips_npub_to_pubkey_hex(npub, hex, sizeof(hex)) == 0;
}

/* Absent: 0. Present and a valid npub: 1. Present and invalid: -1. */
static int parse_fips_node(cJSON *root, char out[MD_SESSION_FIPS_NODE_MAX]) {
    cJSON *node = cJSON_GetObjectItemCaseSensitive(root, "fips_node");
    if (!node) return 0;
    if (!cJSON_IsString(node) || !md_session_fips_node_valid(node->valuestring)) return -1;
    snprintf(out, MD_SESSION_FIPS_NODE_MAX, "%s", node->valuestring);
    return 1;
}

/* Integral unix seconds within the exactly representable JSON range. */
static int parse_unix_time(const cJSON *root, const char *key, int64_t *out) {
    cJSON *t = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!t) return 0;
    if (!cJSON_IsNumber(t) || t->valuedouble < 1 ||
        t->valuedouble > 9007199254740991.0 ||
        t->valuedouble != (double)(int64_t)t->valuedouble)
        return -1;
    *out = (int64_t)t->valuedouble;
    return 1;
}

int md_session_request_prepare(MdSessionRequest *req, int64_t now_unix,
                               uint32_t lifetime_s) {
    if (!req || now_unix <= 0) return -1;
    req->request_id[0] = '\0';
    req->issued_at = req->expires_at = 0;
    if (lifetime_s < 1) lifetime_s = 1;
    if (lifetime_s > MD_SESSION_REQUEST_MAX_LIFETIME_S)
        lifetime_s = MD_SESSION_REQUEST_MAX_LIFETIME_S;
    uint8_t random[MD_SESSION_REQUEST_ID_LEN / 2];
    if (RAND_bytes(random, sizeof(random)) != 1)
        return -1; /* No predictable fallback: a guessable id is not a nonce. */
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(random); i++) {
        req->request_id[i * 2] = hex[random[i] >> 4];
        req->request_id[i * 2 + 1] = hex[random[i] & 15];
    }
    req->request_id[MD_SESSION_REQUEST_ID_LEN] = '\0';
    req->stream_tls = true;
    req->issued_at = now_unix;
    req->expires_at = now_unix + (int64_t)lifetime_s;
    return 0;
}

const char *md_session_request_freshness_name(MdSessionRequestFreshness f) {
    switch (f) {
    case MD_SESSION_REQUEST_FRESH: return "fresh";
    case MD_SESSION_REQUEST_UNCORRELATED: return "uncorrelated";
    case MD_SESSION_REQUEST_BAD_WINDOW: return "bad_window";
    case MD_SESSION_REQUEST_FUTURE: return "future";
    case MD_SESSION_REQUEST_EXPIRED: return "expired";
    case MD_SESSION_REQUEST_RUMOR_SKEW: return "rumor_skew";
    }
    return "unknown";
}

MdSessionRequestFreshness md_session_request_freshness(const MdSessionRequest *req,
                                                       int64_t now_unix,
                                                       int64_t rumor_created_at) {
    if (!req || !is_request_id(req->request_id) ||
        req->issued_at <= 0 || req->expires_at <= 0)
        return MD_SESSION_REQUEST_UNCORRELATED;
    if (req->expires_at <= req->issued_at ||
        req->expires_at - req->issued_at > MD_SESSION_REQUEST_MAX_LIFETIME_S)
        return MD_SESSION_REQUEST_BAD_WINDOW;
    if (req->issued_at > now_unix + MD_SESSION_CLOCK_SKEW_S)
        return MD_SESSION_REQUEST_FUTURE;
    if (now_unix > req->expires_at + MD_SESSION_CLOCK_SKEW_S)
        return MD_SESSION_REQUEST_EXPIRED;
    if (rumor_created_at < req->issued_at - MD_SESSION_CLOCK_SKEW_S ||
        rumor_created_at > req->issued_at + MD_SESSION_CLOCK_SKEW_S)
        return MD_SESSION_REQUEST_RUMOR_SKEW;
    return MD_SESSION_REQUEST_FRESH;
}

bool md_session_accept_matches_request(const MdSessionAccept *acc,
                                       const MdSessionRequest *req,
                                       int64_t rumor_created_at) {
    return acc && req && is_request_id(req->request_id) &&
        strcmp(acc->request_id, req->request_id) == 0 &&
        acc->session_id[0] && strlen(acc->stream_token) == 64 &&
        (!acc->live_grants || req->live_grants) &&
        !(acc->features & ~req->features) &&
        (!acc->features || (req->live_grants && acc->live_grants)) &&
        (!acc->input_edges || (req->input_edges && (acc->granted & MD_CAP_INPUT))) &&
        (!acc->video_chunks || (req->video_chunks && (acc->granted & MD_CAP_VIDEO))) &&
        acc->granted != 0 && (acc->granted & ~req->capabilities) == 0 &&
        (!acc->quality_present || md_quality_accepts(&req->quality,&acc->quality)) &&
        (acc->clipboard_directions & ~req->clipboard_directions)==0 &&
        ((acc->granted & MD_CAP_CLIPBOARD) ? acc->clipboard_directions!=0 : acc->clipboard_directions==0) &&
        req->issued_at > 0 &&
        rumor_created_at >= req->issued_at - MD_SESSION_CLOCK_SKEW_S;
}

bool md_session_json_strings_safe(const char *json) {
    if (!json) return false;
    for (const char *p=json;*p;p++) {
        if (*p!='\\') continue;
        if (!*++p) break;
        if (*p=='u' && !strncmp(p+1,"0000",4)) return false;
    }
    return true;
}
static int clipboard_read(const cJSON *root,uint8_t *out) {
    *out=0; const cJSON *p=NULL,*item;
    cJSON_ArrayForEach(item,root) if (item->string && !strcmp(item->string,"clipboard")) {
        if (p) return -1; p=item;
    }
    if (!p) return 0;
    int d=cJSON_IsString(p) ? md_clipboard_directions_parse(p->valuestring) : -1;
    if (d<0) return -1; *out=(uint8_t)d; return 0;
}
static int read_optional_flag(const cJSON *root, const char *name, bool *out) {
    const cJSON *value = NULL, *item;
    cJSON_ArrayForEach(item, root) {
        if (!item->string || strcmp(item->string, name)) continue;
        if (value || !cJSON_IsBool(item)) return -1;
        value = item;
    }
    *out = cJSON_IsTrue(value);
    return 0;
}

/* ── Session request JSON ────────────────────────────────────── */

char *md_session_request_to_json(const MdSessionRequest *req) {
    if (!req) return NULL;

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    cJSON *caps_arr = NULL;
    char *json = NULL;
    if (req->startup_wait && !cJSON_AddBoolToObject(root, "startup_wait", true)) goto fail;
    if (req->input_edges && !cJSON_AddBoolToObject(root, "input_edges", true)) goto fail;
    if (req->video_chunks && !cJSON_AddBoolToObject(root, MD_VIDEO_CHUNKS_TOKEN, true)) goto fail;
    if (req->live_grants && !cJSON_AddBoolToObject(root, "live_grants", true)) goto fail;
    if (req->audio_credit_window && !cJSON_AddBoolToObject(root, "audio_credit_window", true)) goto fail;
    if (req->file_credit_window && !cJSON_AddBoolToObject(root, "file_credit_window", true)) goto fail;
    if ((req->features && (!req->live_grants || !req->capabilities)) ||
        md_features_write(root, req->features)) goto fail;
    if (req->stream_tls && !cJSON_AddStringToObject(root, "stream_tls", "tls13-sha256"))
        goto fail;

    if (!cJSON_AddStringToObject(root, "type", "session_request") ||
        !cJSON_AddNumberToObject(root, "v", 1))
        goto fail;
    if (req->request_id[0] &&
        (!is_request_id(req->request_id) ||
         !cJSON_AddStringToObject(root, "request_id", req->request_id) ||
         !cJSON_AddNumberToObject(root, "issued_at", (double)req->issued_at) ||
         !cJSON_AddNumberToObject(root, "expires_at", (double)req->expires_at)))
        goto fail;

    if (req->clipboard_directions && (req->clipboard_directions>3 ||
        !cJSON_AddStringToObject(root,"clipboard",md_clipboard_directions_name(req->clipboard_directions)))) goto fail;
    if (req->output[0] && (!md_capture_output_id_valid(req->output) ||
        !cJSON_AddStringToObject(root,"output",req->output))) goto fail;
    if (req->quality_present && md_quality_write(root, &req->quality)) goto fail;

    /* capabilities array */
    caps_arr = cJSON_CreateArray();
    if (!caps_arr)
        goto fail;
    const char *cap_strs[8];
    int cap_count = md_caps_to_strings(req->capabilities, cap_strs, 8);
    for (int i = 0; i < cap_count; i++) {
        cJSON *cap = cJSON_CreateString(cap_strs[i]);
        if (!cap || !cJSON_AddItemToArray(caps_arr, cap)) {
            cJSON_Delete(cap);
            goto fail;
        }
    }
    if (!cJSON_AddItemToObject(root, "capabilities", caps_arr))
        goto fail;
    caps_arr = NULL;

    /* tree_format */
    if (!cJSON_AddStringToObject(root, "tree_format",
        req->tree_format == MD_TREE_FORMAT_COMPACT ? "compact" : "json"))
        goto fail;

    /* fips_addr */
    if (req->fips_addr[0] &&
        !cJSON_AddStringToObject(root, "fips_addr", req->fips_addr))
        goto fail;

    if (req->fips_node[0] &&
        (!md_session_fips_node_valid(req->fips_node) ||
         !cJSON_AddStringToObject(root, "fips_node", req->fips_node)))
        goto fail;

    json = cJSON_PrintUnformatted(root);

fail:
    cJSON_Delete(caps_arr);
    cJSON_Delete(root);
    return json;
}

int md_session_request_from_json(const char *json, MdSessionRequest *out) {
    if (!out || !md_session_json_strings_safe(json)) return -1;
    memset(out, 0, sizeof(*out));

    cJSON *root = cJSON_ParseWithOpts(json,NULL,true);
    if (!root) return -1;

    /* Verify type */
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "session_request") != 0) {
        cJSON_Delete(root);
        return -1;
    }

    if (read_optional_flag(root, "startup_wait", &out->startup_wait) ||
        read_optional_flag(root, "live_grants", &out->live_grants) ||
        read_optional_flag(root, "audio_credit_window", &out->audio_credit_window) ||
        read_optional_flag(root, "file_credit_window", &out->file_credit_window) ||
        read_optional_flag(root, MD_VIDEO_CHUNKS_TOKEN, &out->video_chunks) ||
        read_optional_flag(root, "input_edges", &out->input_edges) || clipboard_read(root,&out->clipboard_directions)) { cJSON_Delete(root); return -1; }
    if (md_quality_read(root, &out->quality, &out->quality_present)) {
        cJSON_Delete(root); return -1;
    }

    cJSON *output=cJSON_GetObjectItemCaseSensitive(root,"output");
    if (output) {
        if (!cJSON_IsString(output) || strlen(output->valuestring)>=sizeof(out->output) ||
            !md_capture_output_id_valid(output->valuestring) || strstr(json,"\\u0000")) {
            cJSON_Delete(root); return -1;
        }
        strcpy(out->output,output->valuestring);
    }
    /* Correlation fields are optional on the wire (so a legacy request
     * parses and can be reported) but strictly typed when present. */
    if (parse_request_id(root, out->request_id) < 0 ||
        parse_unix_time(root, "issued_at", &out->issued_at) < 0 ||
        parse_unix_time(root, "expires_at", &out->expires_at) < 0) {
        cJSON_Delete(root);
        memset(out, 0, sizeof(*out));
        return -1;
    }

    cJSON *tls = cJSON_GetObjectItemCaseSensitive(root, "stream_tls");
    if (tls && (!cJSON_IsString(tls) || strcmp(tls->valuestring, "tls13-sha256"))) {
        cJSON_Delete(root);
        return -1;
    }
    out->stream_tls = tls != NULL;

    /* capabilities */
    cJSON *caps = cJSON_GetObjectItem(root, "capabilities");
    if (parse_capability_array(caps, &out->capabilities) < 0 ||
        md_features_read(root, &out->features) ||
        (out->features && (!out->live_grants || !out->capabilities))) {
        cJSON_Delete(root);
        return -1;
    }

    /* tree_format */
    cJSON *tf = cJSON_GetObjectItem(root, "tree_format");
    if (cJSON_IsString(tf) && strcmp(tf->valuestring, "compact") == 0)
        out->tree_format = MD_TREE_FORMAT_COMPACT;
    else
        out->tree_format = MD_TREE_FORMAT_JSON;

    /* fips_addr */
    cJSON *addr = cJSON_GetObjectItem(root, "fips_addr");
    if (cJSON_IsString(addr)) {
        strncpy(out->fips_addr, addr->valuestring, sizeof(out->fips_addr) - 1);
        out->fips_addr[sizeof(out->fips_addr) - 1] = '\0';
    }

    if (parse_fips_node(root, out->fips_node) < 0) {
        cJSON_Delete(root);
        memset(out, 0, sizeof(*out));
        return -1;
    }

    cJSON_Delete(root);
    return 0;
}

/* ── Session accept JSON ─────────────────────────────────────── */

char *md_session_accept_to_json(const MdSessionAccept *acc) {
    if (!acc) return NULL;

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    cJSON *granted_arr = NULL;
    char *json = NULL;

    if (!cJSON_AddStringToObject(root, "type", "session_accept") ||
        !cJSON_AddNumberToObject(root, "v", 1) ||
        !cJSON_AddStringToObject(root, "session_id", acc->session_id))
        goto fail;

    if (acc->startup_until && !cJSON_AddNumberToObject(root, "startup_until", (double)acc->startup_until)) goto fail;
    if (acc->input_edges && !cJSON_AddBoolToObject(root, "input_edges", true)) goto fail;
    if (acc->video_chunks && !cJSON_AddBoolToObject(root, MD_VIDEO_CHUNKS_TOKEN, true)) goto fail;
    if (acc->live_grants && !cJSON_AddBoolToObject(root, "live_grants", true)) goto fail;
    if ((acc->features && (!acc->live_grants || !acc->granted)) ||
        md_features_write(root, acc->features)) goto fail;

    if (acc->request_id[0] &&
        (!is_request_id(acc->request_id) ||
         !cJSON_AddStringToObject(root, "request_id", acc->request_id)))
        goto fail;

    if (acc->stream_token[0] &&
        !cJSON_AddStringToObject(root, "stream_token", acc->stream_token))
        goto fail;

    if (acc->tls_cert_sha256[0] &&
        !cJSON_AddStringToObject(root, "tls_cert_sha256", acc->tls_cert_sha256))
        goto fail;

    if (acc->fips_node[0] &&
        (!md_session_fips_node_valid(acc->fips_node) ||
         !cJSON_AddStringToObject(root, "fips_node", acc->fips_node)))
        goto fail;

    if (acc->clipboard_directions && (acc->clipboard_directions>3 ||
        !cJSON_AddStringToObject(root,"clipboard",md_clipboard_directions_name(acc->clipboard_directions)))) goto fail;
    if (acc->outputs_present && md_session_outputs_write(root,&acc->outputs)) goto fail;
    if (acc->quality_present && md_quality_write(root, &acc->quality)) goto fail;

    /* granted array */
    granted_arr = cJSON_CreateArray();
    if (!granted_arr)
        goto fail;
    const char *cap_strs[8];
    int cap_count = md_caps_to_strings(acc->granted, cap_strs, 8);
    for (int i = 0; i < cap_count; i++) {
        cJSON *cap = cJSON_CreateString(cap_strs[i]);
        if (!cap || !cJSON_AddItemToArray(granted_arr, cap)) {
            cJSON_Delete(cap);
            goto fail;
        }
    }
    if (!cJSON_AddItemToObject(root, "granted", granted_arr))
        goto fail;
    granted_arr = NULL;

    /* tree_format — confirms which format the host will use */
    if (!cJSON_AddStringToObject(root, "tree_format",
        acc->tree_format == MD_TREE_FORMAT_COMPACT ? "compact" : "json"))
        goto fail;

    json = cJSON_PrintUnformatted(root);

fail:
    cJSON_Delete(granted_arr);
    cJSON_Delete(root);
    return json;
}

int md_session_accept_from_json(const char *json, MdSessionAccept *out) {
    if (!out || !md_session_json_strings_safe(json)) return -1;
    memset(out, 0, sizeof(*out));

    cJSON *root = cJSON_ParseWithOpts(json,NULL,true);
    if (!root) return -1;

    /* Verify type */
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "session_accept") != 0) {
        cJSON_Delete(root);
        return -1;
    }

    if (md_quality_read(root, &out->quality, &out->quality_present)) {
        cJSON_Delete(root); return -1;
    }

    if (md_session_outputs_read(root,&out->outputs,&out->outputs_present)) { cJSON_Delete(root); return -1; }
    if (read_optional_flag(root, "live_grants", &out->live_grants) ||
        read_optional_flag(root, MD_VIDEO_CHUNKS_TOKEN, &out->video_chunks) ||
        read_optional_flag(root, "input_edges", &out->input_edges) || clipboard_read(root,&out->clipboard_directions)) { cJSON_Delete(root); return -1; }
    /* tree_format (optional — defaults to JSON for backwards compat) */
    cJSON *tf = cJSON_GetObjectItem(root, "tree_format");
    if (cJSON_IsString(tf) && strcmp(tf->valuestring, "compact") == 0)
        out->tree_format = MD_TREE_FORMAT_COMPACT;
    else
        out->tree_format = MD_TREE_FORMAT_JSON;

    /* session_id */
    cJSON *sid = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(sid)) {
        strncpy(out->session_id, sid->valuestring, sizeof(out->session_id) - 1);
        out->session_id[sizeof(out->session_id) - 1] = '\0';
    }

    if (parse_request_id(root, out->request_id) < 0 ||
        parse_unix_time(root, "startup_until", &out->startup_until) < 0) {
        cJSON_Delete(root);
        memset(out, 0, sizeof(*out));
        return -1;
    }

    cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "stream_token");
    if (token) {
        if (!cJSON_IsString(token) || strlen(token->valuestring) != 64) {
            cJSON_Delete(root);
            return -1;
        }
        memcpy(out->stream_token, token->valuestring, 65);
    }

    cJSON *pin = cJSON_GetObjectItemCaseSensitive(root, "tls_cert_sha256");
    if (pin) {
        if (!cJSON_IsString(pin) || strlen(pin->valuestring) != 64 ||
            strspn(pin->valuestring, "0123456789abcdef") != 64) {
            cJSON_Delete(root);
            return -1;
        }
        memcpy(out->tls_cert_sha256, pin->valuestring, 65);
    }

    if (parse_fips_node(root, out->fips_node) < 0) {
        cJSON_Delete(root);
        OPENSSL_cleanse(out, sizeof(*out));
        return -1;
    }

    /* granted */
    cJSON *granted = cJSON_GetObjectItem(root, "granted");
    if (parse_capability_array(granted, &out->granted) < 0 ||
        md_features_read(root, &out->features) ||
        (out->features && (!out->live_grants || !out->granted))) {
        cJSON_Delete(root);
        return -1;
    }

    cJSON_Delete(root);
    return 0;
}

/* Grant state is deliberately separate from quality and output state. */
static cJSON *grant_state(const char *id, const char *type) {
    if (!id || !*id || strlen(id) >= sizeof(((MdSessionAccept *)0)->session_id)) return NULL;
    cJSON *root = cJSON_CreateObject();
    if (root && cJSON_AddStringToObject(root, "type", type) &&
        cJSON_AddNumberToObject(root, "v", 1) && cJSON_AddStringToObject(root, "session_id", id))
        return root;
    cJSON_Delete(root);
    return NULL;
}

char *md_session_grants_json(const char *id, MdSessionGrants grants) {
    if (!grants.granted || !grants.revision || grants.revision > UINT64_C(9007199254740991)) return NULL;
    cJSON *root = grant_state(id, "session_grants");
    if (!root) return NULL;
    char *json = NULL;
    const char *names[CAP_TABLE_LEN];
    int count = md_caps_to_strings(grants.granted, names, CAP_TABLE_LEN);
    cJSON *array = NULL;
    /* cJSON's number printer may round an adjacent double to 15 digits.
     * Emit only the validated integer's decimal digits, still a JSON number. */
    char digits[sizeof "9007199254740991"];
    snprintf(digits, sizeof(digits), "%" PRIu64, grants.revision);
    if (md_caps_from_strings(names, count) == grants.granted &&
        cJSON_AddRawToObject(root, "revision", digits)) {
        array = cJSON_CreateStringArray(names, count);
        if (array && cJSON_AddItemToObject(root, "granted", array)) {
            array = NULL;
            if (!md_features_write(root, grants.features)) json = cJSON_PrintUnformatted(root);
        }
    }
    cJSON_Delete(array);
    cJSON_Delete(root);
    return json;
}

char *md_session_end_json(const char *id) {
    cJSON *root = grant_state(id, "session_end");
    char *json = root && cJSON_AddStringToObject(root, "reason", "revoked")
        ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    return json;
}

MdSessionGrantResult md_session_grants_receive(const cJSON *root, bool negotiated,
                                               const char *id, MdSessionGrants *current) {
    if (!negotiated || !id || !*id || !current || !cJSON_IsObject(root)) return MD_GRANTS_INVALID;
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "v");
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    if (!cJSON_IsString(type) || !cJSON_IsNumber(v) || v->valuedouble != 1 ||
        !cJSON_IsString(sid) || strcmp(sid->valuestring, id)) return MD_GRANTS_INVALID;
    if (!strcmp(type->valuestring, "session_end")) {
        const cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason");
        return cJSON_GetArraySize(root) == 4 && cJSON_IsString(reason) &&
            !strcmp(reason->valuestring, "revoked") ? MD_GRANTS_REVOKED : MD_GRANTS_INVALID;
    }
    bool feature_bind = current->features_negotiated || current->features != 0;
    uint32_t features;
    if (strcmp(type->valuestring, "session_grants") || md_features_read(root, &features) ||
        (features && !feature_bind) || cJSON_GetArraySize(root) != (features ? 6 : 5))
        return MD_GRANTS_INVALID;
    int64_t revision;
    uint32_t mask;
    cJSON *array = cJSON_GetObjectItemCaseSensitive(root, "granted");
    if (parse_unix_time(root, "revision", &revision) != 1 ||
        cJSON_GetArraySize(array) > (int)CAP_TABLE_LEN || parse_capability_array(array, &mask) || !mask) return MD_GRANTS_INVALID;
    const char *names[CAP_TABLE_LEN];
    int count = md_caps_to_strings(mask, names, CAP_TABLE_LEN);
    if (cJSON_GetArraySize(array) != count) return MD_GRANTS_INVALID;
    for (int i = 0; i < count; ++i)
        if (strcmp(cJSON_GetArrayItem(array, i)->valuestring, names[i])) return MD_GRANTS_INVALID;
    if ((uint64_t)revision < current->revision) return MD_GRANTS_UNCHANGED;
    if ((uint64_t)revision == current->revision)
        return mask == current->granted && features == current->features ? MD_GRANTS_UNCHANGED : MD_GRANTS_INVALID;
    if ((mask & ~current->granted) || (features & ~current->features)) return MD_GRANTS_INVALID;
    bool reduced = mask != current->granted || features != current->features;
    *current = (MdSessionGrants){.revision = (uint64_t)revision, .granted = mask,
        .features = features, .features_negotiated = feature_bind};
    return reduced ? MD_GRANTS_REDUCED : MD_GRANTS_UNCHANGED;
}

/* ── Correlated admission refusal ────────────────────────────── */

char *md_session_pending_to_json(const MdSessionPending *pending) {
    if (!pending || !is_request_id(pending->request_id) || pending->startup_until <= 0) return NULL;
    cJSON *root = cJSON_CreateObject();
    char *json = NULL;
    if (cJSON_AddStringToObject(root, "type", "session_pending") &&
        cJSON_AddNumberToObject(root, "v", 1) &&
        cJSON_AddStringToObject(root, "request_id", pending->request_id) &&
        cJSON_AddNumberToObject(root, "startup_until", (double)pending->startup_until))
        json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

int md_session_pending_from_json(const char *json, MdSessionPending *out) {
    if (!out || !md_session_json_strings_safe(json)) return -1;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "type"));
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "v");
    bool ok = type && !strcmp(type, "session_pending") && cJSON_GetArraySize(root) == 4 &&
        cJSON_IsNumber(v) && v->valuedouble == 1 && parse_request_id(root, out->request_id) == 1 &&
        parse_unix_time(root, "startup_until", &out->startup_until) == 1 && out->startup_until > 0;
    cJSON_Delete(root);
    return ok ? 0 : -1;
}

bool md_session_pending_matches(const MdSessionPending *pending, const MdSessionRequest *req,
                                int64_t rumor_created_at) {
    return pending && req && req->startup_wait && is_request_id(req->request_id) &&
        !strcmp(req->request_id, pending->request_id) && req->issued_at > 0 &&
        pending->startup_until > req->expires_at &&
        pending->startup_until - req->issued_at <= MD_SESSION_STARTUP_MAX_S &&
        rumor_created_at >= req->issued_at - MD_SESSION_CLOCK_SKEW_S &&
        rumor_created_at < req->expires_at;
}

bool md_session_reply_in_window(const MdSessionRequest *req, int64_t announced_until,
                                 int64_t reply_until, int64_t rumor_created_at) {
    if (!req || !req->expires_at) return false;
    if (!announced_until && !reply_until) return true; /* legacy receipt deadline is monotonic */
    if (announced_until && reply_until != announced_until) return false;
    return req->startup_wait && reply_until > req->expires_at &&
        reply_until - req->issued_at <= MD_SESSION_STARTUP_MAX_S &&
        rumor_created_at < reply_until &&
        /* Relays can reorder a fast final and its interim. Without the
         * interim only an on-time final can count, never a late one. */
        (announced_until || rumor_created_at < req->expires_at);
}

const char *md_session_reject_message(const MdSessionReject *reject) {
    if (!reject) return NULL;
    if (!strcmp(reject->reason, "startup_expired"))
        return "host startup expired before screen sharing was ready";
    if (!strcmp(reject->reason, "startup_unavailable"))
        return "host could not confirm startup signaling";
    if (!strcmp(reject->reason, "consent_timeout"))
        return "local screen sharing approval timed out on the host";
    if (!strcmp(reject->reason, "consent_refused"))
        return "local screen sharing was cancelled or refused on the host";
    if (!strcmp(reject->reason, "busy"))
        return "host is busy; retry shortly";
    if (!strcmp(reject->reason,"quality_unsupported"))
        return "host capture/encoder cannot honor requested quality; choose a larger resolution cap or lower frame rate";
    if (!strcmp(reject->reason,"output_unavailable"))
        return "requested output unavailable or monitor grant missing; Linux portal switching requires new local consent";
    if (!strcmp(reject->reason, "tls_required"))
        return "Pinned TLS 1.3 required; upgrade both host and client";
    if (!strcmp(reject->reason, "capture_no_frame"))
        return "host screen capture started but delivered no first frame; check that the host display is awake and retry";
    if (!strcmp(reject->reason, "desktop_locked"))
        return "host desktop is locked; unlock it locally and retry";
    if (!strcmp(reject->reason, "capture_unavailable"))
        return "host screen capture unavailable; authorize screen sharing on the host and retry";
    if (!strcmp(reject->reason, "request_refused"))
        return "host refused session: it is busy with another request, or this account has no access grant there";
    return NULL;
}

char *md_session_reject_to_json(const MdSessionReject *reject) {
    if (!reject || !is_request_id(reject->request_id) ||
        !md_session_reject_message(reject)) return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    char *json = NULL;
    if (cJSON_AddStringToObject(root, "type", "session_reject") &&
        cJSON_AddNumberToObject(root, "v", 1) &&
        cJSON_AddStringToObject(root, "request_id", reject->request_id) &&
        cJSON_AddStringToObject(root, "reason", reject->reason) &&
        (!reject->startup_until || cJSON_AddNumberToObject(root, "startup_until", (double)reject->startup_until)))
        json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

int md_session_reject_from_json(const char *json, MdSessionReject *out) {
    if (!json || !out) return -1;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    if (!root) return -1;
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason");
    int extended = parse_unix_time(root, "startup_until", &out->startup_until);
    bool valid = extended >= 0 && cJSON_IsObject(root) && cJSON_GetArraySize(root) == 4 + extended &&
        cJSON_IsString(type) && !strcmp(type->valuestring, "session_reject") &&
        cJSON_IsNumber(v) && v->valuedouble == 1 &&
        parse_request_id(root, out->request_id) == 1 &&
        cJSON_IsString(reason) && strlen(reason->valuestring) < sizeof(out->reason);
    if (valid) {
        strcpy(out->reason, reason->valuestring);
        valid = md_session_reject_message(out) != NULL;
    }
    cJSON_Delete(root);
    if (!valid) memset(out, 0, sizeof(*out));
    return valid ? 0 : -1;
}

bool md_session_reject_matches_request(const MdSessionReject *reject,
                                       const MdSessionRequest *req,
                                       int64_t rumor_created_at) {
    return reject && req && is_request_id(req->request_id) &&
        !strcmp(reject->request_id, req->request_id) &&
        md_session_reject_message(reject) && req->issued_at > 0 &&
        rumor_created_at >= req->issued_at - MD_SESSION_CLOCK_SKEW_S;
}

int md_session_cancel_from_json(const char *json, char request_id[MD_SESSION_REQUEST_ID_LEN + 1]) {
    if (!json || !request_id || strlen(json) > MD_SESSION_JSON_MAX) return -1;
    request_id[0] = 0;
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    if (!root) return -1;
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "request_id");
    bool ok = cJSON_IsObject(root) && cJSON_GetArraySize(root) == 3 &&
        cJSON_IsString(type) && !strcmp(type->valuestring, "session_cancel") &&
        cJSON_IsNumber(v) && v->valuedouble == 1 &&
        cJSON_IsString(id) && is_request_id(id->valuestring);
    if (ok) memcpy(request_id, id->valuestring, MD_SESSION_REQUEST_ID_LEN + 1);
    cJSON_Delete(root);
    return ok ? 0 : -1;
}

int md_session_outputs_write(cJSON *root,const MdCaptureOutputs *outputs) {
    if (!root || !outputs || outputs->count>MD_CAPTURE_OUTPUTS_MAX) return -1;
    cJSON *state=cJSON_AddObjectToObject(root,"displays");
    if (!state || !cJSON_AddBoolToObject(state,"switch_supported",outputs->switch_supported) ||
        !cJSON_AddStringToObject(state,"selected",outputs->selected)) return -1;
    cJSON *array=cJSON_AddArrayToObject(state,"outputs"); if (!array) return -1;
    for (size_t i=0;i<outputs->count;i++) {
        const MdCaptureOutput *o=&outputs->items[i]; cJSON *item=cJSON_CreateObject();
        if (!item || !cJSON_AddItemToArray(array,item)) { cJSON_Delete(item); return -1; }
        if (!cJSON_AddStringToObject(item,"id",o->id) || !cJSON_AddStringToObject(item,"name",o->name) ||
            !cJSON_AddNumberToObject(item,"x",o->rect.x) || !cJSON_AddNumberToObject(item,"y",o->rect.y) ||
            !cJSON_AddNumberToObject(item,"width",o->rect.width) || !cJSON_AddNumberToObject(item,"height",o->rect.height)) return -1;
    }
    return 0;
}
int md_session_outputs_read(const cJSON *root,MdCaptureOutputs *out,bool *present) {
    memset(out,0,sizeof(*out)); *present=false;
    cJSON *state=cJSON_GetObjectItemCaseSensitive(root,"displays"); if (!state) return 0;
    cJSON *array=cJSON_GetObjectItemCaseSensitive(state,"outputs");
    cJSON *selected=cJSON_GetObjectItemCaseSensitive(state,"selected");
    cJSON *supported=cJSON_GetObjectItemCaseSensitive(state,"switch_supported");
    if (!cJSON_IsObject(state) || !cJSON_IsArray(array) || cJSON_GetArraySize(array)>MD_CAPTURE_OUTPUTS_MAX ||
        !cJSON_IsString(selected) || strlen(selected->valuestring)>=sizeof(out->selected) ||
        (selected->valuestring[0] && !md_capture_output_id_valid(selected->valuestring)) || !cJSON_IsBool(supported)) return -1;
    out->switch_supported=cJSON_IsTrue(supported); strcpy(out->selected,selected->valuestring);
    cJSON *item;
    cJSON_ArrayForEach(item,array) {
        MdCaptureOutput *o=&out->items[out->count];
        cJSON *id=cJSON_GetObjectItemCaseSensitive(item,"id"), *name=cJSON_GetObjectItemCaseSensitive(item,"name");
        if (!cJSON_IsString(id) || strlen(id->valuestring)>=sizeof(o->id) || !md_capture_output_id_valid(id->valuestring) ||
            !cJSON_IsString(name) || strlen(name->valuestring)>=sizeof(o->name)) return -1;
        for (size_t i=0;i<out->count;i++) if (!strcmp(out->items[i].id,id->valuestring)) return -1;
        strcpy(o->id,id->valuestring); strcpy(o->name,name->valuestring);
        const char *keys[]={"x","y","width","height"};
        double vals[4];
        for (size_t k=0;k<4;k++) {
            cJSON *n=cJSON_GetObjectItemCaseSensitive(item,keys[k]);
            if (!cJSON_IsNumber(n) || n->valuedouble<(k<2 ? INT32_MIN : 0) ||
                n->valuedouble>INT32_MAX || n->valuedouble!=(double)(int32_t)n->valuedouble) return -1;
            vals[k]=n->valuedouble;
        }
        o->rect=(MdCaptureRect){(int32_t)vals[0],(int32_t)vals[1],(uint32_t)vals[2],(uint32_t)vals[3]}; out->count++;
    }
    *present=true; return 0;
}
char *md_session_outputs_json(const MdCaptureOutputs *outputs,const char *error) {
    cJSON *root=cJSON_CreateObject(); char *s=NULL;
    if (root && cJSON_AddStringToObject(root,"type","outputs") && !md_session_outputs_write(root,outputs) &&
        (!error || cJSON_AddStringToObject(root,"error",error))) s=cJSON_PrintUnformatted(root);
    cJSON_Delete(root); return s;
}
