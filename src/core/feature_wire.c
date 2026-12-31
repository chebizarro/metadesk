#include "feature_wire.h"
#include "session.h"

#include <stdlib.h>
#include <string.h>

static uint64_t read_le(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void write_le(uint8_t *p, unsigned n, uint64_t v) {
    for (unsigned i = 0; i < n; i++, v >>= 8) p[i] = (uint8_t)v;
}

uint32_t md_feature_grant(MdWireFeature feature) {
    static const uint32_t grants[MD_WIRE_FEATURE_END] = {
        [MD_WIRE_SCREENSHOT] = MD_FEATURE_SCREENSHOT,
        [MD_WIRE_AUDIO_LIVE] = MD_FEATURE_AUDIO_LIVE,
        [MD_WIRE_AUDIO_RECORD] = MD_FEATURE_AUDIO_RECORD,
        [MD_WIRE_FILES_READ] = MD_FEATURE_FILES_READ,
        [MD_WIRE_FILES_WRITE] = MD_FEATURE_FILES_WRITE,
        [MD_WIRE_SHELL] = MD_FEATURE_SHELL,
    };
    return (unsigned)feature < MD_WIRE_FEATURE_END ? grants[feature] : 0;
}

const char *md_feature_wire_name(MdWireFeature feature) {
    static const char *const names[MD_WIRE_FEATURE_END] = {
        [MD_WIRE_SCREENSHOT] = "screenshot", [MD_WIRE_AUDIO_LIVE] = "audio-live",
        [MD_WIRE_AUDIO_RECORD] = "audio-record", [MD_WIRE_FILES_READ] = "files-read",
        [MD_WIRE_FILES_WRITE] = "files-write", [MD_WIRE_SHELL] = "shell",
    };
    return (unsigned)feature < MD_WIRE_FEATURE_END && names[feature] ? names[feature] : "?";
}

const char *md_feature_kind_name(MdFeatureKind kind) {
    static const char *const names[] = {
        [MD_FEATURE_START] = "START", [MD_FEATURE_STATE] = "STATE", [MD_FEATURE_COMMAND] = "COMMAND",
        [MD_FEATURE_DATA] = "DATA", [MD_FEATURE_CREDIT] = "CREDIT", [MD_FEATURE_CANCEL] = "CANCEL",
    };
    return (unsigned)kind < sizeof(names) / sizeof(*names) && names[kind] ? names[kind] : "?";
}

static bool data_sender(MdWireFeature feature, MdFeatureSender sender) {
    if (feature == MD_WIRE_SHELL) return true;
    return sender == (feature == MD_WIRE_FILES_WRITE ? MD_FEATURE_VIEWER : MD_FEATURE_HOST);
}

bool md_feature_direction(const MdFeatureFrame *f, MdFeatureSender sender) {
    switch (f->kind) {
    case MD_FEATURE_START:
    case MD_FEATURE_COMMAND: return sender == MD_FEATURE_VIEWER;
    case MD_FEATURE_STATE: return sender == MD_FEATURE_HOST;
    case MD_FEATURE_DATA: return data_sender(f->feature, sender);
    case MD_FEATURE_CREDIT: return data_sender(f->feature, sender ^ 1);
    case MD_FEATURE_CANCEL: return true;
    }
    return false;
}

bool md_feature_is_file_data(const MdFeatureFrame *f) {
    return f->kind == MD_FEATURE_DATA &&
        (f->feature == MD_WIRE_FILES_READ || f->feature == MD_WIRE_FILES_WRITE);
}

static bool envelope_valid(const MdFeatureFrame *f) {
    if (!md_feature_grant(f->feature) || !f->operation_id || (f->body_len && !f->body)) return false;
    switch (f->kind) {
    case MD_FEATURE_START:
    case MD_FEATURE_STATE:
    case MD_FEATURE_COMMAND:
        return !f->position && !f->value && f->body_len >= 2 && f->body_len <= MD_FEATURE_JSON_MAX;
    case MD_FEATURE_DATA:
        if (f->value) return false;
        return f->feature == MD_WIRE_AUDIO_LIVE
            ? f->body_len > MD_FEATURE_AUDIO_HEADER && f->body_len <= MD_FEATURE_AUDIO_HEADER + MD_FEATURE_OPUS_MAX
            : f->body_len && f->body_len <= MD_FEATURE_DATA_MAX;
    case MD_FEATURE_CREDIT:
        return !f->body_len && f->value <= (f->feature == MD_WIRE_AUDIO_LIVE
            ? MD_FEATURE_AUDIO_CREDIT_MAX : MD_FEATURE_BYTE_WINDOW);
    case MD_FEATURE_CANCEL:
        return !f->body_len && !f->position && !f->value;
    }
    return false;
}

size_t md_feature_encode(const MdFeatureFrame *f, uint8_t *out, size_t capacity) {
    if (!f || !out || !envelope_valid(f) || capacity < MD_FEATURE_HEADER_SIZE + f->body_len) return 0;
    out[0] = 1;
    out[1] = (uint8_t)f->feature;
    out[2] = (uint8_t)f->kind;
    out[3] = 0;
    write_le(out + 4, 8, f->operation_id);
    write_le(out + 12, 8, f->position);
    write_le(out + 20, 4, f->value);
    if (f->body_len) memcpy(out + MD_FEATURE_HEADER_SIZE, f->body, f->body_len);
    return MD_FEATURE_HEADER_SIZE + f->body_len;
}

bool md_feature_decode(MdFeatureFrame *f, const uint8_t *wire, size_t len) {
    if (!f || !wire || len < MD_FEATURE_HEADER_SIZE || len > MD_FEATURE_PAYLOAD_MAX ||
        wire[0] != 1 || wire[3]) return false;
    MdFeatureFrame decoded = {
        .feature = wire[1], .kind = wire[2], .operation_id = read_le(wire + 4, 8),
        .position = read_le(wire + 12, 8), .value = (uint32_t)read_le(wire + 20, 4),
        .body = wire + MD_FEATURE_HEADER_SIZE, .body_len = len - MD_FEATURE_HEADER_SIZE,
    };
    if (!envelope_valid(&decoded)) return false;
    *f = decoded;
    return true;
}

uint64_t md_feature_capture_ns(const MdFeatureFrame *audio) {
    return read_le(audio->body, MD_FEATURE_AUDIO_HEADER);
}

/* cJSON handles structural syntax and escape decoding but accepts non-JSON
 * whitespace and number forms. Check lexical tokens before passing them in. */
static bool digit(uint8_t c) { return c >= '0' && c <= '9'; }

static const uint8_t *number_end(const uint8_t *p, const uint8_t *end) {
    if (*p == '-') p++;
    if (p == end || !digit(*p)) return NULL;
    if (*p++ != '0') while (p < end && digit(*p)) p++;
    if (p < end && *p == '.') {
        p++;
        if (p == end || !digit(*p)) return NULL;
        while (p < end && digit(*p)) p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (p == end || !digit(*p)) return NULL;
        while (p < end && digit(*p)) p++;
    }
    if (p < end && *p && !strchr(" \t\r\n,}]", *p)) return NULL;
    return p;
}

static const uint8_t *utf8_end(const uint8_t *p, const uint8_t *end) {
    uint8_t lead = *p++;
    unsigned n = lead < 0xc2 ? 0 : lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : lead <= 0xf4 ? 3 : 0;
    if (!n || (size_t)(end - p) < n) return NULL;
    if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
        (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90)) return NULL;
    while (n--) if ((*p++ & 0xc0) != 0x80) return NULL;
    return p;
}

static bool json_tokens(const uint8_t *p, const uint8_t *end) {
    bool string = false;
    unsigned depth = 0;
    while (p < end) {
        uint8_t c = *p++;
        if (c == '"') string = !string;
        else if (string) {
            if (c < 0x20) return false;
            if (c >= 0x80) {
                p = utf8_end(p - 1, end);
                if (!p) return false;
            } else if (c == '\\') {
                if (p == end || !*p || !strchr("\"\\/bfnrtu", *p)) return false;
                if (*p++ == 'u') {
                    if (end - p < 4 || !memcmp(p, "0000", 4)) return false;
                    for (unsigned i = 0; i < 4; i++, p++)
                        if (!*p || !strchr("0123456789abcdefABCDEF", *p)) return false;
                }
            }
        } else if (c == '-' || digit(c)) {
            p = number_end(p - 1, end);
            if (!p) return false;
        } else if (c == '{' || c == '[') {
            if (++depth > 32) return false;
        } else if (c == '}' || c == ']') {
            if (!depth) return false;
            depth--;
        } else if (!c || !strchr(" \t\r\n,:truefalsn", c)) return false;
    }
    return !string && !depth;
}

static bool unique_keys(const cJSON *node) {
    const cJSON *child;
    cJSON_ArrayForEach(child, node) {
        if (child->string)
            for (const cJSON *prev = node->child; prev != child; prev = prev->next)
                if (!strcmp(prev->string, child->string)) return false;
        if (!unique_keys(child)) return false;
    }
    return true;
}

cJSON *md_feature_parse_json(const MdFeatureFrame *f) {
    if (f->kind < MD_FEATURE_START || f->kind > MD_FEATURE_COMMAND || !envelope_valid(f) ||
        !json_tokens(f->body, f->body + f->body_len)) return NULL;
    char text[MD_FEATURE_JSON_MAX + 1];
    memcpy(text, f->body, f->body_len);
    text[f->body_len] = 0;
    cJSON *root = cJSON_ParseWithLengthOpts(text, f->body_len + 1, NULL, true);
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(root, "op");
    if (!cJSON_IsObject(root) || !unique_keys(root) ||
        (f->kind == MD_FEATURE_COMMAND && (!cJSON_IsString(op) || !op->valuestring[0]))) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

bool md_feature_availability_read(const uint8_t *wire, size_t len, uint32_t grants,
                                  uint32_t *unavailable) {
    if (!wire || len != MD_FEATURE_AVAILABILITY_V1_SIZE || wire[0] != 1) return false;
    uint32_t mask = 0;
    for (unsigned i = 1; i < MD_FEATURE_AVAILABILITY_V1_SIZE; ++i) {
        uint32_t bit = md_feature_grant((MdWireFeature)i);
        if (wire[i] > MD_FEATURE_DISARMED || (wire[i] && !(grants & bit))) return false;
        if (wire[i] >= MD_FEATURE_UNAVAILABLE) mask |= bit;
    }
    *unavailable = mask;
    return true;
}

bool md_feature_json_fields(const cJSON *object, const char *const *keys, size_t count) {
    if (!cJSON_IsObject(object)) return false;
    const cJSON *item;
    cJSON_ArrayForEach(item, object) {
        size_t i = 0;
        while (i < count && strcmp(item->string, keys[i])) i++;
        if (i == count) return false;
    }
    return true;
}

static MdFeatureResult feature_credit(MdFeatureFlow *flow, uint64_t consumed,
    uint32_t window, uint32_t limit) {
    if (window > limit ||
        consumed > flow->next || consumed > UINT64_MAX - window) return MD_FEATURE_INVALID;
    if (consumed < flow->consumed) return MD_FEATURE_IGNORED;
    uint64_t cap = consumed + window;
    if (cap < flow->cap || cap < flow->next) return MD_FEATURE_INVALID;
    if (consumed == flow->consumed && cap == flow->cap) return MD_FEATURE_IGNORED;
    flow->consumed = consumed;
    flow->cap = cap;
    return MD_FEATURE_OK;
}

MdFeatureResult md_feature_audio_credit(MdFeatureFlow *flow, bool extended,
    uint64_t consumed, uint32_t window) {
    return feature_credit(flow, consumed, window,
        extended ? MD_FEATURE_AUDIO_CREDIT_MAX : MD_FEATURE_AUDIO_WINDOW);
}

MdFeatureResult md_feature_credit(MdFeatureFlow *flow, bool audio, uint64_t consumed, uint32_t window) {
    return feature_credit(flow, consumed, window,
        audio ? MD_FEATURE_AUDIO_WINDOW : MD_FEATURE_BYTE_WINDOW);
}

bool md_feature_file_credit(const MdFeatureFlow *flow, uint64_t consumed, uint64_t size,
    uint32_t limit, uint32_t *window) {
    if (!limit || limit > MD_FEATURE_BYTE_WINDOW || consumed < flow->consumed ||
        consumed > flow->next || flow->next > flow->cap || flow->cap > size) return false;
    if (consumed == size) {
        *window = 0;
        return consumed != flow->consumed;
    }
    uint64_t outstanding = flow->cap - consumed;
    if (limit == MD_FEATURE_DATA_MAX ? outstanding != 0 : outstanding > limit / 2)
        return false;
    uint64_t left = size - consumed;
    *window = left < limit ? (uint32_t)left : limit;
    return *window > outstanding;
}

bool md_feature_data(MdFeatureFlow *flow, bool audio, uint64_t position, size_t len) {
    size_t advance = audio ? 1 : len;
    if (!len || position < flow->next || (!audio && position != flow->next) ||
        position > flow->cap || advance > flow->cap - position) return false;
    flow->next = position + advance;
    return true;
}

/* Compress the ordinary sequential-ID case without treating skipped IDs as
 * retired. Keep the feature ID so cross-feature substitution is unsolicited. */
struct MdFeatureIdRun { uint64_t first, last; MdWireFeature feature; };

static bool remember_start(MdFeatureOperations *ops, const MdFeatureFrame *f) {
    if (ops->issued_count) {
        MdFeatureIdRun *last = &ops->issued[ops->issued_count - 1];
        if (f->operation_id <= last->last) return false;
        if (f->operation_id - last->last == 1 && f->feature == last->feature) {
            last->last = f->operation_id;
            return true;
        }
    }
    if (ops->issued_count == ops->issued_capacity) {
        size_t n = ops->issued_capacity ? ops->issued_capacity * 2 : 8;
        if (n > SIZE_MAX / sizeof(*ops->issued)) return false;
        MdFeatureIdRun *runs = realloc(ops->issued, n * sizeof(*runs));
        if (!runs) return false;
        ops->issued = runs;
        ops->issued_capacity = n;
    }
    ops->issued[ops->issued_count++] = (MdFeatureIdRun){f->operation_id, f->operation_id, f->feature};
    return true;
}

static bool was_issued(const MdFeatureOperations *ops, const MdFeatureFrame *f) {
    size_t lo = 0, hi = ops->issued_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const MdFeatureIdRun *run = &ops->issued[mid];
        if (f->operation_id < run->first) hi = mid;
        else if (f->operation_id > run->last) lo = mid + 1;
        else return run->feature == f->feature;
    }
    return false;
}

static MdFeatureAdmission close_because(MdFeatureOperations *ops, const char *reason) {
    ops->close_reason = reason;
    return MD_FEATURE_CLOSE;
}

MdFeatureAdmission md_feature_admit(MdFeatureOperations *ops, const MdFeatureFrame *f,
    MdFeatureSender sender, uint32_t bound, uint32_t current, MdFeatureOperation **out) {
    *out = NULL;
    uint32_t bit = md_feature_grant(f->feature);
    if (!envelope_valid(f)) return close_because(ops, "invalid feature envelope");
    if (!md_feature_direction(f, sender)) return close_because(ops, "frame kind sent in the wrong direction");
    if (!(bound & bit)) return close_because(ops, "feature not bound to this session");
    if (!(current & bit)) return MD_FEATURE_DROP;
    if (f->kind == MD_FEATURE_START) {
        if (!remember_start(ops, f)) return close_because(ops, "START reuses or lowers an operation ID");
        for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; i++) {
            MdFeatureOperation *op = &ops->active[i];
            if (op->id) continue;
            *op = (MdFeatureOperation){.id = f->operation_id, .feature = f->feature};
            *out = op;
            return MD_FEATURE_DISPATCH;
        }
        return MD_FEATURE_BUSY;
    }
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; i++) {
        MdFeatureOperation *op = &ops->active[i];
        if (op->id != f->operation_id) continue;
        if (op->feature != f->feature) return close_because(ops, "operation ID used by another feature");
        if (f->kind == MD_FEATURE_CANCEL) {
            md_feature_retire(op);
            return MD_FEATURE_CANCELLED;
        }
        *out = op;
        bool audio = f->feature == MD_WIRE_AUDIO_LIVE;
        if (f->kind == MD_FEATURE_DATA && (!op->opened ||
            !md_feature_data(&op->flow[sender], audio, f->position, f->body_len)))
            return MD_FEATURE_FLOW_ERROR;
        if (f->kind == MD_FEATURE_CREDIT) {
            MdFeatureFlow *flow = &op->flow[sender ^ 1];
            MdFeatureResult result = audio
                ? md_feature_audio_credit(flow, op->audio_credit_window, f->position, f->value)
                : md_feature_credit(flow, false, f->position, f->value);
            if (result == MD_FEATURE_INVALID) return MD_FEATURE_FLOW_ERROR;
            if (result == MD_FEATURE_IGNORED) return MD_FEATURE_DROP;
        }
        return MD_FEATURE_DISPATCH;
    }
    return was_issued(ops, f) ? MD_FEATURE_DROP : close_because(ops, "frame for an operation ID never started");
}

MdFeatureAdmission md_feature_receive(MdFeatureOperations *ops, const uint8_t *wire, size_t len,
    MdFeatureSender sender, uint32_t bound, uint32_t current, MdFeatureFrame *frame,
    MdFeatureOperation **op, cJSON **json) {
    *json = NULL;
    *op = NULL;
    if (!md_feature_decode(frame, wire, len)) {
        *frame = (MdFeatureFrame){0};
        if (len >= MD_FEATURE_HEADER_SIZE) {
            frame->feature = wire[1];
            frame->kind = wire[2];
            frame->operation_id = read_le(wire + 4, 8);
        }
        return close_because(ops, "undecodable feature frame");
    }
    if (frame->kind <= MD_FEATURE_COMMAND) {
        *json = md_feature_parse_json(frame);
        if (!*json) return close_because(ops, "invalid JSON body");
    }
    return md_feature_admit(ops, frame, sender, bound, current, op);
}

void md_feature_retire(MdFeatureOperation *op) {
    if (op) *op = (MdFeatureOperation){0};
}

void md_feature_operations_clear(MdFeatureOperations *ops) {
    free(ops->issued);
    *ops = (MdFeatureOperations){0};
}

uint64_t md_feature_stall_deadline(MdWireFeature feature, uint64_t now_ns) {
    uint64_t sec = feature == MD_WIRE_SHELL ? 10 :
        (feature == MD_WIRE_SCREENSHOT || feature == MD_WIRE_FILES_READ || feature == MD_WIRE_FILES_WRITE) ? 30 : 0;
    if (!sec) return 0;
    uint64_t duration = sec * 1000000000u;
    return now_ns > UINT64_MAX - duration ? UINT64_MAX : now_ns + duration;
}

#define NS_PER_SEC UINT64_C(1000000000)
#define FILE_RATE (512u * 1024u)
#define FILE_BURST (MD_FEATURE_BYTE_WINDOW * NS_PER_SEC)

void md_feature_file_bucket_init(MdFeatureFileBucket *b, uint64_t now_ns) {
    *b = (MdFeatureFileBucket){now_ns, FILE_BURST};
}

bool md_feature_file_take(MdFeatureFileBucket *b, size_t len, uint64_t now_ns, uint64_t *ready_ns) {
    if (len > MD_FEATURE_BYTE_WINDOW) return false;
    if (now_ns > b->updated_ns) {
        uint64_t elapsed = now_ns - b->updated_ns;
        uint64_t missing = FILE_BURST - b->units;
        b->units += elapsed > missing / FILE_RATE ? missing : elapsed * FILE_RATE;
        b->updated_ns = now_ns;
    }
    uint64_t cost = len * NS_PER_SEC;
    if (cost > b->units) {
        if (ready_ns) {
            uint64_t delay = (cost - b->units + FILE_RATE - 1) / FILE_RATE;
            *ready_ns = b->updated_ns > UINT64_MAX - delay ? UINT64_MAX : b->updated_ns + delay;
        }
        return false;
    }
    b->units -= cost;
    return true;
}
