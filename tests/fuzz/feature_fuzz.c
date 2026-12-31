#include "feature_fuzz.h"
#include "feature_wire.h"
#include "session.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Never compiled out: libFuzzer and the meson test both need the abort. */
#define FUZZ_CHECK(cond) do { \
        if (!(cond)) { \
            fprintf(stderr, "feature fuzz invariant failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
            abort(); \
        } \
    } while (0)

#define HEADER MD_FEATURE_HEADER_SIZE
#define NS_PER_SEC UINT64_C(1000000000)
#define FILE_BURST ((uint64_t)MD_FEATURE_BYTE_WINDOW * NS_PER_SEC)

/* Exact-size heap copy: a read past the input is an ASan error, not a read of
 * the caller's slack. */
static uint8_t *copy_exact(const uint8_t *data, size_t size) {
    uint8_t *copy = malloc(size ? size : 1);
    FUZZ_CHECK(copy != NULL);
    if (size) memcpy(copy, data, size);
    return copy;
}

static bool json_kind(MdFeatureKind kind) {
    return kind >= MD_FEATURE_START && kind <= MD_FEATURE_COMMAND;
}

static uint32_t window_max(MdWireFeature feature) {
    return feature == MD_WIRE_AUDIO_LIVE ? MD_FEATURE_AUDIO_CREDIT_MAX : MD_FEATURE_BYTE_WINDOW;
}

/* ── Envelope ─────────────────────────────────────────────────── */

static void check_bounds(const MdFeatureFrame *f) {
    FUZZ_CHECK(md_feature_grant(f->feature) != 0 && f->operation_id != 0);
    switch (f->kind) {
    case MD_FEATURE_START: case MD_FEATURE_STATE: case MD_FEATURE_COMMAND:
        FUZZ_CHECK(!f->position && !f->value && f->body_len >= 2 && f->body_len <= MD_FEATURE_JSON_MAX);
        break;
    case MD_FEATURE_DATA:
        FUZZ_CHECK(!f->value);
        if (f->feature == MD_WIRE_AUDIO_LIVE)
            FUZZ_CHECK(f->body_len > MD_FEATURE_AUDIO_HEADER &&
                       f->body_len <= MD_FEATURE_AUDIO_HEADER + MD_FEATURE_OPUS_MAX);
        else
            FUZZ_CHECK(f->body_len >= 1 && f->body_len <= MD_FEATURE_DATA_MAX);
        break;
    case MD_FEATURE_CREDIT:
        FUZZ_CHECK(!f->body_len && f->value <= window_max(f->feature));
        break;
    case MD_FEATURE_CANCEL:
        FUZZ_CHECK(!f->body_len && !f->position && !f->value);
        break;
    default:
        FUZZ_CHECK(!"unknown kind decoded");
    }
}

static void check_direction(const MdFeatureFrame *f) {
    bool viewer = md_feature_direction(f, MD_FEATURE_VIEWER);
    bool host = md_feature_direction(f, MD_FEATURE_HOST);
    switch (f->kind) {
    case MD_FEATURE_START: case MD_FEATURE_COMMAND: FUZZ_CHECK(viewer && !host); break;
    case MD_FEATURE_STATE: FUZZ_CHECK(!viewer && host); break;
    case MD_FEATURE_CANCEL: FUZZ_CHECK(viewer && host); break;
    case MD_FEATURE_DATA: case MD_FEATURE_CREDIT: {
        MdFeatureFrame data = *f, credit = *f;
        data.kind = MD_FEATURE_DATA;
        credit.kind = MD_FEATURE_CREDIT;
        for (int s = MD_FEATURE_VIEWER; s <= MD_FEATURE_HOST; ++s) {
            bool d = md_feature_direction(&data, (MdFeatureSender)s);
            bool c = md_feature_direction(&credit, (MdFeatureSender)s);
            /* Shell DATA is bidirectional; otherwise the receiver credits. */
            FUZZ_CHECK(f->feature == MD_WIRE_SHELL ? d && c : d != c);
        }
        break;
    }
    }
    FUZZ_CHECK(md_feature_is_file_data(f) == (f->kind == MD_FEATURE_DATA &&
        (f->feature == MD_WIRE_FILES_READ || f->feature == MD_WIRE_FILES_WRITE)));
}

int md_fuzz_feature_envelope(const uint8_t *data, size_t size) {
    uint8_t *wire = copy_exact(data, size);
    MdFeatureFrame f, untouched;
    memset(&f, 0xa5, sizeof(f));
    untouched = f;
    if (!md_feature_decode(&f, wire, size)) {
        FUZZ_CHECK(!memcmp(&f, &untouched, sizeof(f))); /* rejection writes nothing */
    } else {
        FUZZ_CHECK(size >= HEADER && size <= MD_FEATURE_PAYLOAD_MAX && wire[0] == 1 && !wire[3]);
        FUZZ_CHECK((unsigned)f.feature == wire[1] && (unsigned)f.kind == wire[2]);
        FUZZ_CHECK(f.body == wire + HEADER && f.body_len == size - HEADER);
        check_bounds(&f);
        check_direction(&f);
        if (f.kind == MD_FEATURE_DATA && f.feature == MD_WIRE_AUDIO_LIVE) {
            uint64_t expected = 0;
            for (unsigned i = 0; i < MD_FEATURE_AUDIO_HEADER; ++i) expected |= (uint64_t)f.body[i] << (8 * i);
            FUZZ_CHECK(md_feature_capture_ns(&f) == expected);
        }
        /* The accepted encoding is canonical and capacity-checked. */
        uint8_t *out = malloc(size);
        FUZZ_CHECK(out != NULL);
        FUZZ_CHECK(md_feature_encode(&f, out, size) == size && !memcmp(out, wire, size));
        FUZZ_CHECK(md_feature_encode(&f, out, size - 1) == 0);
        free(out);
        MdFeatureFrame prefix;
        FUZZ_CHECK(!md_feature_decode(&prefix, wire, HEADER - 1));
        if (json_kind(f.kind)) cJSON_Delete(md_feature_parse_json(&f));
        uint64_t deadline = md_feature_stall_deadline(f.feature, f.operation_id);
        FUZZ_CHECK(!deadline || deadline > f.operation_id || deadline == UINT64_MAX);
    }
    /* Encoder validity matches decoder validity for the same fields, and it
     * never writes past an exact-size buffer. */
    if (size >= HEADER) {
        MdFeatureFrame raw = {
            .feature = (MdWireFeature)wire[1], .kind = (MdFeatureKind)wire[2],
            .body = wire + HEADER, .body_len = size - HEADER,
        };
        for (unsigned i = 0; i < 8; ++i) {
            raw.operation_id |= (uint64_t)wire[4 + i] << (8 * i);
            raw.position |= (uint64_t)wire[12 + i] << (8 * i);
        }
        for (unsigned i = 0; i < 4; ++i) raw.value |= (uint32_t)wire[20 + i] << (8 * i);
        uint8_t *out = malloc(size);
        FUZZ_CHECK(out != NULL);
        size_t n = md_feature_encode(&raw, out, size);
        MdFeatureFrame back;
        FUZZ_CHECK(n == 0 || (n == size && md_feature_decode(&back, out, n) &&
                   back.operation_id == raw.operation_id && back.position == raw.position &&
                   back.value == raw.value));
        if (wire[0] == 1 && !wire[3] && size <= MD_FEATURE_PAYLOAD_MAX)
            FUZZ_CHECK((n != 0) == md_feature_decode(&back, wire, size));
        free(out);
    }
    free(wire);
    return 0;
}

/* ── START/STATE/COMMAND JSON ─────────────────────────────────── */

static bool unique_tree(const cJSON *node) {
    for (const cJSON *child = node->child; child; child = child->next) {
        if (child->string)
            for (const cJSON *prev = node->child; prev != child; prev = prev->next)
                if (prev->string && !strcmp(prev->string, child->string)) return false;
        if (!unique_tree(child)) return false;
    }
    return true;
}

static bool finite_tree(const cJSON *node) {
    if (cJSON_IsNumber(node) && !isfinite(node->valuedouble)) return false;
    for (const cJSON *child = node->child; child; child = child->next)
        if (!finite_tree(child)) return false;
    return true;
}

static bool only_keys(const cJSON *object, const char *const *keys, size_t count) {
    for (const cJSON *child = object->child; child; child = child->next) {
        size_t i = 0;
        while (i < count && strcmp(child->string, keys[i])) ++i;
        if (i == count) return false;
    }
    return true;
}

int md_fuzz_feature_json(const uint8_t *data, size_t size) {
    if (!size) return 0;
    static const MdFeatureKind kinds[] = {MD_FEATURE_START, MD_FEATURE_STATE, MD_FEATURE_COMMAND};
    MdFeatureKind kind = kinds[data[0] % 3];
    MdWireFeature feature = (MdWireFeature)(1 + (data[0] / 3) % 6);
    size_t len = size - 1;
    uint8_t *body = copy_exact(data + 1, len);
    MdFeatureFrame f = {.feature = feature, .kind = kind, .operation_id = 1, .body = body, .body_len = len};
    cJSON *root = md_feature_parse_json(&f);
    if (len < 2 || len > MD_FEATURE_JSON_MAX) FUZZ_CHECK(root == NULL);
    if (root) {
        FUZZ_CHECK(cJSON_IsObject(root) && unique_tree(root));
        FUZZ_CHECK(!memchr(body, 0, len));
        const cJSON *op = cJSON_GetObjectItemCaseSensitive(root, "op");
        if (kind == MD_FEATURE_COMMAND) FUZZ_CHECK(cJSON_IsString(op) && op->valuestring[0]);

        /* Exact-key schemas, as the stream adapters apply them. */
        const char *keys[64];
        size_t n = 0;
        for (const cJSON *child = root->child; child; child = child->next, ++n)
            if (n < 64) keys[n] = child->string;
        if (n <= 64) {
            FUZZ_CHECK(md_feature_json_fields(root, keys, n));
            if (n) FUZZ_CHECK(!md_feature_json_fields(root, keys + 1, n - 1));
        }
        FUZZ_CHECK(md_feature_json_fields(root, NULL, 0) == (n == 0));
        static const char *const shell_start[] = {"cols", "rows"};
        static const char *const resize[] = {"op", "cols", "rows"};
        static const char *const control[] = {"op"};
        FUZZ_CHECK(md_feature_json_fields(root, shell_start, 2) == only_keys(root, shell_start, 2));
        FUZZ_CHECK(md_feature_json_fields(root, resize, 3) == only_keys(root, resize, 3));
        FUZZ_CHECK(md_feature_json_fields(root, control, 1) == only_keys(root, control, 1));

        /* Canonical round trip. cJSON prints a non-finite number (from an
         * out-of-range literal) as null, so only finite trees must survive. */
        char *text = cJSON_PrintUnformatted(root);
        FUZZ_CHECK(text != NULL);
        size_t text_len = strlen(text);
        if (text_len <= MD_FEATURE_JSON_MAX && finite_tree(root)) {
            uint8_t *again_body = copy_exact((const uint8_t *)text, text_len);
            MdFeatureFrame g = f;
            g.body = again_body;
            g.body_len = text_len;
            cJSON *again = md_feature_parse_json(&g);
            FUZZ_CHECK(again && cJSON_Compare(root, again, true));
            cJSON_Delete(again);
            free(again_body);
        }
        cJSON_free(text);
    }

    /* Receive pipeline: a viewer START dispatches exactly the strict JSON;
     * a COMMAND for a never-issued ID closes, and the caller owns the JSON. */
    if (len >= 2 && len <= MD_FEATURE_JSON_MAX && kind != MD_FEATURE_STATE) {
        uint8_t *wire = malloc(HEADER + len);
        FUZZ_CHECK(wire != NULL);
        FUZZ_CHECK(md_feature_encode(&f, wire, HEADER + len) == HEADER + len);
        MdFeatureOperations ops = {0};
        MdFeatureFrame got;
        MdFeatureOperation *op = NULL;
        cJSON *json = NULL;
        uint32_t bit = md_feature_grant(feature);
        MdFeatureAdmission a = md_feature_receive(&ops, wire, HEADER + len, MD_FEATURE_VIEWER,
                                                  bit, bit, &got, &op, &json);
        if (!root) FUZZ_CHECK(a == MD_FEATURE_CLOSE && !json && !op);
        else if (kind == MD_FEATURE_START)
            /* cJSON_Compare treats inf as unequal to itself; compare finite trees. */
            FUZZ_CHECK(a == MD_FEATURE_DISPATCH && op && op->id == 1 && op->feature == feature && json &&
                       (!finite_tree(root) || cJSON_Compare(json, root, true)));
        else FUZZ_CHECK(a == MD_FEATURE_CLOSE && !op && json);
        cJSON_Delete(json);
        md_feature_operations_clear(&ops);
        free(wire);
    }
    cJSON_Delete(root);
    free(body);
    return 0;
}

/* ── Stateful offset/credit transitions ───────────────────────── */

/* Script format (all fields read with zero fill past the end):
 *   bound, current, then steps of: opcode % 10, operands.
 *   0 START feature id-sel id sender      1 OPEN slot
 *   2 DATA  target sender offset len       3 CREDIT target sender offset window
 *   4 CANCEL target sender                 5 MASK current
 *   6 RAW   flow kind offset len|window    7 BUCKET dt len
 *   8 JSON  target kind sender             9 FRAME arbitrary envelope fields
 * A target is a slot byte (bit 7: wrong feature); an empty slot falls back to
 * feature and id selectors. Offsets favour the flow's next/consumed/cap. */
#define FLOW_STEPS 4096u

typedef struct { const uint8_t *p, *end; } Reader;

static uint8_t take(Reader *r) { return r->p < r->end ? *r->p++ : 0; }
static uint64_t take_le(Reader *r, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= (uint64_t)take(r) << (8 * i);
    return v;
}

static const uint64_t edges[] = {
    0, 1, 2, 8, 9, 16384, 65535, 65536, 65537, UINT64_MAX / 2, (UINT64_MAX >> 1) + 1,
    UINT64_MAX - 65536, UINT64_MAX - 8, UINT64_MAX - 1, UINT64_MAX,
};
#define EDGE_COUNT (sizeof(edges) / sizeof(*edges))

typedef struct {
    MdFeatureOperations ops;
    MdFeatureOperation shadow[MD_FEATURE_ACTIVE_MAX];
    uint32_t bound, current;
    uint64_t max_issued;
    MdFeatureFlow raw[2]; /* [0] byte flow, [1] audio flow */
    MdFeatureFileBucket bucket;
    uint64_t now;
    uint8_t *body; /* MD_FEATURE_DATA_MAX + 1 bytes */
} FlowState;

static uint64_t pick_offset(Reader *r, const MdFeatureFlow *flow) {
    static const MdFeatureFlow none = {0};
    if (!flow) flow = &none;
    uint8_t sel = take(r);
    switch (sel % 8) {
    case 0: return flow->next;
    case 1: return flow->consumed;
    case 2: return flow->cap;
    case 3: return flow->next + take(r);
    case 4: return flow->next - take(r) % (flow->next + 1);
    case 5: return edges[take(r) % EDGE_COUNT];
    default: return take_le(r, 1 + sel % 8);
    }
}

static uint64_t pick_id(Reader *r, const FlowState *st) {
    uint8_t sel = take(r);
    switch (sel % 4) {
    case 0: return 1 + take(r) % 24;
    case 1: return st->max_issued + 1 + take(r) % 3;
    case 2: return st->ops.active[take(r) % MD_FEATURE_ACTIVE_MAX].id;
    default: return edges[take(r) % EDGE_COUNT];
    }
}

static size_t pick_len(Reader *r, MdWireFeature feature) {
    uint8_t sel = take(r);
    bool audio = feature == MD_WIRE_AUDIO_LIVE;
    if (sel % 16 == 0) return sel & 0x10 ? 0 : audio ? MD_FEATURE_AUDIO_HEADER + MD_FEATURE_OPUS_MAX + 1 :
        MD_FEATURE_DATA_MAX + 1;
    uint64_t v = take_le(r, 2);
    return audio ? MD_FEATURE_AUDIO_HEADER + 1 + v % MD_FEATURE_OPUS_MAX : 1 + v % MD_FEATURE_DATA_MAX;
}

static uint32_t pick_window(Reader *r, MdWireFeature feature) {
    uint32_t max = window_max(feature);
    switch (take(r) % 4) {
    case 0: return max;
    case 1: return 0;
    case 2: return max + 1;
    default: return (uint32_t)take_le(r, 3) % (max + 2);
    }
}

static MdFeatureSender pick_sender(Reader *r) {
    return take(r) & 1 ? MD_FEATURE_HOST : MD_FEATURE_VIEWER;
}

static int slot_of(const FlowState *st, uint64_t id) {
    if (!id) return -1;
    for (int i = 0; i < (int)MD_FEATURE_ACTIVE_MAX; ++i)
        if (st->ops.active[i].id == id) return i;
    return -1;
}

static void pick_target(Reader *r, const FlowState *st, MdFeatureFrame *f) {
    uint8_t sel = take(r);
    const MdFeatureOperation *op = &st->ops.active[sel % MD_FEATURE_ACTIVE_MAX];
    if (op->id) {
        f->operation_id = op->id;
        f->feature = (sel & 0x80) ? (MdWireFeature)(1 + op->feature % 6) : op->feature;
    } else {
        f->feature = (MdWireFeature)(1 + take(r) % 6);
        f->operation_id = pick_id(r, st);
    }
}

static bool flows_equal(const MdFeatureFlow *a, const MdFeatureFlow *b) {
    return a->next == b->next && a->consumed == b->consumed && a->cap == b->cap;
}

static bool encodable(const MdFeatureFrame *f, uint8_t *scratch) {
    return md_feature_encode(f, scratch, MD_FEATURE_PAYLOAD_MAX) != 0;
}

static void admit_step(FlowState *st, const MdFeatureFrame *f, MdFeatureSender sender, uint8_t *scratch) {
    MdFeatureOperation before[MD_FEATURE_ACTIVE_MAX];
    memcpy(before, st->ops.active, sizeof(before));
    uint32_t bit = md_feature_grant(f->feature);
    int slot = slot_of(st, f->operation_id);
    bool valid = bit && encodable(f, scratch);
    MdFeatureOperation *op = (MdFeatureOperation *)&before; /* must be overwritten */
    MdFeatureAdmission a = md_feature_admit(&st->ops, f, sender, st->bound, st->current, &op);
    bool same = !memcmp(before, st->ops.active, sizeof(before));

    /* Classification depends only on envelope, direction and authority. */
    if (!valid || !md_feature_direction(f, sender) || !(st->bound & bit)) {
        FUZZ_CHECK(a == MD_FEATURE_CLOSE);
    } else if (!(st->current & bit)) {
        FUZZ_CHECK(a == MD_FEATURE_DROP);
    } else if (f->kind == MD_FEATURE_START) {
        /* IDs are never reused, even after retirement. */
        FUZZ_CHECK(f->operation_id <= st->max_issued ? a == MD_FEATURE_CLOSE :
                   a == MD_FEATURE_DISPATCH || a == MD_FEATURE_BUSY);
        if (a != MD_FEATURE_CLOSE) st->max_issued = f->operation_id;
    } else if (slot < 0) {
        FUZZ_CHECK(a == MD_FEATURE_CLOSE || a == MD_FEATURE_DROP);
        if (f->operation_id > st->max_issued) FUZZ_CHECK(a == MD_FEATURE_CLOSE);
    } else if (before[slot].feature != f->feature) {
        FUZZ_CHECK(a == MD_FEATURE_CLOSE);
    }

    switch (a) {
    case MD_FEATURE_CLOSE: case MD_FEATURE_DROP: case MD_FEATURE_BUSY: case MD_FEATURE_FLOW_ERROR:
        FUZZ_CHECK(same); /* rejected input changes no operation state */
        if (a == MD_FEATURE_BUSY) FUZZ_CHECK(f->kind == MD_FEATURE_START && !op);
        if (a == MD_FEATURE_FLOW_ERROR)
            FUZZ_CHECK((f->kind == MD_FEATURE_DATA || f->kind == MD_FEATURE_CREDIT) && slot >= 0);
        break;
    case MD_FEATURE_CANCELLED:
        FUZZ_CHECK(f->kind == MD_FEATURE_CANCEL && slot >= 0 && op == NULL);
        for (int i = 0; i < (int)MD_FEATURE_ACTIVE_MAX; ++i) {
            static const MdFeatureOperation zero = {0};
            FUZZ_CHECK(!memcmp(&st->ops.active[i], i == slot ? &zero : &before[i], sizeof(zero)));
        }
        break;
    case MD_FEATURE_DISPATCH: {
        FUZZ_CHECK(op >= st->ops.active && op < st->ops.active + MD_FEATURE_ACTIVE_MAX);
        int idx = (int)(op - st->ops.active);
        for (int i = 0; i < (int)MD_FEATURE_ACTIVE_MAX; ++i)
            if (i != idx) FUZZ_CHECK(!memcmp(&st->ops.active[i], &before[i], sizeof(before[i])));
        if (f->kind == MD_FEATURE_START) {
            FUZZ_CHECK(slot < 0 && !before[idx].id && op->id == f->operation_id && op->feature == f->feature);
            FUZZ_CHECK(!op->opened && !op->terminal_queued && !op->flow[0].cap && !op->flow[1].cap);
            break;
        }
        FUZZ_CHECK(idx == slot && op->id == f->operation_id && op->feature == f->feature);
        const MdFeatureOperation *old = &before[idx];
        bool audio = f->feature == MD_WIRE_AUDIO_LIVE;
        if (f->kind == MD_FEATURE_DATA) {
            const MdFeatureFlow *o = &old->flow[sender], *n = &op->flow[sender];
            FUZZ_CHECK(old->opened && flows_equal(&old->flow[sender ^ 1], &op->flow[sender ^ 1]));
            FUZZ_CHECK(f->position >= o->next && (audio || f->position == o->next));
            FUZZ_CHECK(n->next == f->position + (audio ? 1 : f->body_len) && n->next <= n->cap);
            FUZZ_CHECK(n->consumed == o->consumed && n->cap == o->cap);
        } else if (f->kind == MD_FEATURE_CREDIT) {
            const MdFeatureFlow *o = &old->flow[sender ^ 1], *n = &op->flow[sender ^ 1];
            FUZZ_CHECK(flows_equal(&old->flow[sender], &op->flow[sender]));
            FUZZ_CHECK(n->consumed == f->position && n->cap == f->position + f->value);
            FUZZ_CHECK(n->consumed >= o->consumed && n->cap >= o->cap && n->next == o->next);
            FUZZ_CHECK(n->consumed <= n->next && !flows_equal(o, n));
        } else {
            FUZZ_CHECK(same);
        }
        break;
    }
    }
}

static void check_invariants(FlowState *st) {
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        const MdFeatureOperation *op = &st->ops.active[i];
        if (!op->id) { st->shadow[i] = *op; continue; }
        FUZZ_CHECK(md_feature_grant(op->feature) && op->id <= st->max_issued);
        for (size_t k = i + 1; k < MD_FEATURE_ACTIVE_MAX; ++k) FUZZ_CHECK(st->ops.active[k].id != op->id);
        for (int s = 0; s < 2; ++s) {
            const MdFeatureFlow *fl = &op->flow[s];
            FUZZ_CHECK(fl->consumed <= fl->next && fl->next <= fl->cap);
            if (st->shadow[i].id == op->id) {
                const MdFeatureFlow *prev = &st->shadow[i].flow[s];
                /* Credit, consumption and offsets only move forward. */
                FUZZ_CHECK(fl->next >= prev->next && fl->consumed >= prev->consumed && fl->cap >= prev->cap);
            }
        }
        st->shadow[i] = *op;
    }
    for (int s = 0; s < 2; ++s)
        FUZZ_CHECK(st->raw[s].consumed <= st->raw[s].next && st->raw[s].next <= st->raw[s].cap);
    FUZZ_CHECK(st->bucket.units <= FILE_BURST);
}

static void raw_step(Reader *r, FlowState *st) {
    uint8_t sel = take(r);
    bool audio = sel & 1;
    MdFeatureFlow *flow = &st->raw[audio], before = *flow;
    uint64_t offset = pick_offset(r, flow);
    if (sel & 2) {
        uint32_t max = audio ? MD_FEATURE_AUDIO_WINDOW : MD_FEATURE_BYTE_WINDOW;
        uint32_t window = (uint32_t)take_le(r, 3) % (max + 2);
        MdFeatureResult res = md_feature_credit(flow, audio, offset, window);
        if (window > max) FUZZ_CHECK(res == MD_FEATURE_INVALID);
        if (res != MD_FEATURE_OK) FUZZ_CHECK(flows_equal(flow, &before));
        else FUZZ_CHECK(flow->consumed == offset && flow->cap == offset + window && flow->next == before.next &&
                        flow->consumed >= before.consumed && flow->cap >= before.cap);
    } else {
        size_t len = (size_t)take_le(r, 2) % (MD_FEATURE_DATA_MAX + 2);
        bool ok = md_feature_data(flow, audio, offset, len);
        if (!ok) FUZZ_CHECK(flows_equal(flow, &before));
        else FUZZ_CHECK(len && offset >= before.next && (audio || offset == before.next) &&
                        flow->next == offset + (audio ? 1 : len) && flow->next <= flow->cap &&
                        flow->cap == before.cap && flow->consumed == before.consumed);
    }
}

static void bucket_step(Reader *r, FlowState *st) {
    uint8_t sel = take(r);
    uint64_t dt = sel & 0x80 ? edges[take(r) % EDGE_COUNT] : take_le(r, 1 + sel % 6);
    st->now = st->now > UINT64_MAX - dt ? UINT64_MAX : st->now + dt;
    size_t len = (size_t)take_le(r, 3) % (MD_FEATURE_BYTE_WINDOW + 2);
    MdFeatureFileBucket before = st->bucket;
    uint64_t ready = 0;
    bool ok = md_feature_file_take(&st->bucket, len, st->now, &ready);
    FUZZ_CHECK(st->bucket.units <= FILE_BURST);
    /* An oversized take is refused before any refill: no state change. */
    if (len > MD_FEATURE_BYTE_WINDOW) {
        FUZZ_CHECK(!ok && !memcmp(&st->bucket, &before, sizeof(before)));
        return;
    }
    FUZZ_CHECK(st->bucket.updated_ns == (st->now > before.updated_ns ? st->now : before.updated_ns));
    if (ok) FUZZ_CHECK(st->bucket.units + (uint64_t)len * NS_PER_SEC <= FILE_BURST);
    else {
        FUZZ_CHECK(st->bucket.units < (uint64_t)len * NS_PER_SEC);
        /* The retry time is in the future, saturating at the clock's end. */
        FUZZ_CHECK(ready > st->bucket.updated_ns || ready == UINT64_MAX);
    }
}

int md_fuzz_feature_flow(const uint8_t *data, size_t size) {
    uint8_t *input = copy_exact(data, size);
    Reader r = {input, input + size};
    FlowState st = {0};
    st.body = calloc(1, MD_FEATURE_DATA_MAX + 1);
    uint8_t *scratch = malloc(MD_FEATURE_PAYLOAD_MAX);
    FUZZ_CHECK(st.body && scratch);
    st.bound = take(&r) & MD_FEATURE_ALL;
    st.current = st.bound & take(&r);
    md_feature_file_bucket_init(&st.bucket, 0);
    static const char json[] = "{}";
    for (unsigned step = 0; step < FLOW_STEPS && r.p < r.end; ++step) {
        MdFeatureFrame f = {.body = st.body};
        MdFeatureSender sender = MD_FEATURE_VIEWER;
        bool admit = true;
        switch (take(&r) % 10) {
        case 0:
            f.kind = MD_FEATURE_START;
            f.feature = (MdWireFeature)(1 + take(&r) % 6);
            f.operation_id = pick_id(&r, &st);
            sender = take(&r) % 4 == 3 ? MD_FEATURE_HOST : MD_FEATURE_VIEWER;
            f.body = (const uint8_t *)json;
            f.body_len = 2;
            break;
        case 1: {
            MdFeatureOperation *op = &st.ops.active[take(&r) % MD_FEATURE_ACTIVE_MAX];
            if (op->id) op->opened = true; /* an adapter's successful STATE */
            admit = false;
            break;
        }
        case 2: {
            pick_target(&r, &st, &f);
            f.kind = MD_FEATURE_DATA;
            sender = pick_sender(&r);
            int slot = slot_of(&st, f.operation_id);
            f.position = pick_offset(&r, slot >= 0 ? &st.ops.active[slot].flow[sender] : NULL);
            f.body_len = pick_len(&r, f.feature);
            break;
        }
        case 3: {
            pick_target(&r, &st, &f);
            f.kind = MD_FEATURE_CREDIT;
            sender = pick_sender(&r);
            int slot = slot_of(&st, f.operation_id);
            f.position = pick_offset(&r, slot >= 0 ? &st.ops.active[slot].flow[sender ^ 1] : NULL);
            f.value = pick_window(&r, f.feature);
            break;
        }
        case 4:
            pick_target(&r, &st, &f);
            f.kind = MD_FEATURE_CANCEL;
            sender = pick_sender(&r);
            break;
        case 5:
            st.current = st.bound & take(&r); /* local revocation or regrant */
            admit = false;
            break;
        case 6: raw_step(&r, &st); admit = false; break;
        case 7: bucket_step(&r, &st); admit = false; break;
        case 8:
            pick_target(&r, &st, &f);
            f.kind = take(&r) & 1 ? MD_FEATURE_STATE : MD_FEATURE_COMMAND;
            sender = pick_sender(&r);
            f.body = (const uint8_t *)json;
            f.body_len = 2;
            break;
        default:
            f.feature = (MdWireFeature)take(&r);
            f.kind = (MdFeatureKind)take(&r);
            f.operation_id = take(&r) & 1 ? pick_id(&r, &st) : take_le(&r, 8);
            f.position = take_le(&r, take(&r) % 9);
            f.value = (uint32_t)take_le(&r, take(&r) % 5);
            f.body_len = (size_t)take_le(&r, 2) % (MD_FEATURE_DATA_MAX + 2);
            sender = pick_sender(&r);
            break;
        }
        if (admit) admit_step(&st, &f, sender, scratch);
        check_invariants(&st);
    }
    md_feature_operations_clear(&st.ops);
    free(scratch);
    free(st.body);
    free(input);
    return 0;
}
