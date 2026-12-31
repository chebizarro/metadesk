#include "feature_wire.h"
#include "session.h"
#include "md_test.h"

#include <stdio.h>
#include <string.h>

static void envelope_table(void) {
    static const struct {
        MdWireFeature feature;
        MdFeatureKind kind;
        uint64_t id, position;
        uint32_t value;
        size_t len;
        bool valid;
    } cases[] = {
        {1, 1, 1, 0, 0, 2, true}, {1, 1, 0, 0, 0, 2, false},
        {7, 1, 1, 0, 0, 2, false}, {1, 7, 1, 0, 0, 2, false},
        {1, 1, 1, 1, 0, 2, false}, {1, 2, 1, 0, 1, 2, false},
        {6, 3, 1, 0, 0, 4096, true}, {6, 3, 1, 0, 0, 4097, false},
        {4, 4, 2, 0, 0, 16384, true}, {4, 4, 2, 0, 0, 16385, false},
        {4, 4, 2, 0, 0, 0, false}, {4, 4, 2, 0, 1, 1, false},
        {2, 4, 3, 7, 0, 1283, true}, {2, 4, 3, 7, 0, 1284, false},
        {2, 4, 3, 7, 0, 8, false}, {2, 4, 3, 7, 0, 9, true},
        {2, 5, 3, 7, MD_FEATURE_AUDIO_CREDIT_MAX, 0, true},
        {2, 5, 3, 7, MD_FEATURE_AUDIO_CREDIT_MAX + 1, 0, false},
        {4, 5, 2, 0, 65536, 0, true}, {4, 5, 2, 0, 65537, 0, false},
        {4, 5, 2, 0, 65536, 1, false}, {6, 6, 4, 0, 0, 1, false},
        {6, 6, 4, 1, 0, 0, false}, {6, 6, UINT64_MAX, 0, 0, 0, true},
    };
    uint8_t body[MD_FEATURE_DATA_MAX + 1] = {0}, wire[MD_FEATURE_PAYLOAD_MAX + 1];
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        MdFeatureFrame f = {cases[i].feature, cases[i].kind, cases[i].id,
            cases[i].position, cases[i].value, body, cases[i].len};
        size_t n = md_feature_encode(&f, wire, sizeof(wire));
        MD_CHECK((n != 0) == cases[i].valid);
        if (!n) continue;
        MdFeatureFrame decoded;
        MD_CHECK(md_feature_decode(&decoded, wire, n));
        MD_CHECK(decoded.feature == f.feature && decoded.kind == f.kind && decoded.operation_id == f.operation_id);
        wire[0] = 2;
        MD_CHECK(!md_feature_decode(&decoded, wire, n));
        wire[0] = 1;
        wire[3] = 1;
        MD_CHECK(!md_feature_decode(&decoded, wire, n));
        for (size_t j = 0; j < MD_FEATURE_HEADER_SIZE; j++)
            MD_CHECK(!md_feature_decode(&decoded, wire, j));
    }

    static const MdFeatureSender data_senders[] = {
        MD_FEATURE_HOST, MD_FEATURE_HOST, MD_FEATURE_HOST, MD_FEATURE_HOST, MD_FEATURE_VIEWER,
    };
    for (size_t i = 0; i < sizeof(data_senders) / sizeof(*data_senders); i++) {
        MdFeatureFrame f = {.feature = i + 1, .kind = MD_FEATURE_DATA};
        MD_CHECK(md_feature_direction(&f, data_senders[i]));
        MD_CHECK(!md_feature_direction(&f, data_senders[i] ^ 1));
        f.kind = MD_FEATURE_CREDIT;
        MD_CHECK(md_feature_direction(&f, data_senders[i] ^ 1));
        MD_CHECK(!md_feature_direction(&f, data_senders[i]));
    }
}

static void command_table(void) {
    static const char *const keys[] = {"op", "rows", "cols", "note"};
    static const struct { const char *text; bool parse, fields; } cases[] = {
        {" {\"op\":\"resize\",\"rows\":24,\"cols\":80}\n", true, true},
        {"{\"op\":\"resize\",\"cols\":1e+2,\"note\":\"\xe2\x98\x83\"}", true, true},
        {"{\"op\":\"close\",\"handle\":\"no\"}", true, false},
        {"{\"op\":\"close\",\"OP\":\"no\"}", true, false},
        {"{\"op\":\"close\",\"\\u006fp\":\"open\"}", false, false},
        {"{\"op\":\"close\",\"note\":{\"x\":1,\"x\":2}}", false, false},
        {"{\"op\":\"close\",\"note\":\"\\u0000\"}", false, false},
        {"{\"op\":\"close\",\"note\":\"\xc0\xaf\"}", false, false},
        {"{\"op\":\"close\",\"note\":\"\xed\xa0\x80\"}", false, false},
        {"{\"op\":\"close\",\"note\":\"\\ud800\"}", false, false},
        {"{\"op\":\"close\",\"note\":\"\t\"}", false, false},
        {"{\"op\":\"close\",\"rows\":01}", false, false},
        {"{\"op\":\"close\",\"rows\":1.}", false, false},
        {"{\"op\":\"close\",\"rows\":1e}", false, false},
        {"{\"op\":\"close\",\"rows\":+2}", false, false},
        {"{\"op\":\"close\",\"rows\":.2}", false, false},
        {"{\"op\":\"close\"}\v", false, false},
        {"{\"op\":\"close\"}{}", false, false},
        {"{\"op\":\"close\",}", false, false},
        {"[\"close\"]", false, false}, {"{}", false, false}, {"{\"op\":4}", false, false},
        {"{\"op\":\"\"}", false, false}, {"{\"op\":\"close\",\"note\":-1.5e+2}", true, true},
    };
    MdFeatureFrame f = {.kind = MD_FEATURE_COMMAND, .feature = MD_WIRE_SHELL, .operation_id = 1};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        f.body = (const uint8_t *)cases[i].text;
        f.body_len = strlen(cases[i].text);
        cJSON *obj = md_feature_parse_json(&f);
        MD_CHECK((obj != NULL) == cases[i].parse);
        MD_CHECK(md_feature_json_fields(obj, keys, sizeof(keys) / sizeof(*keys)) == cases[i].fields);
        cJSON_Delete(obj);
    }
}

static void audio_credit_accounting(void) {
    MdFeatureOperations ops = {0};
    MdFeatureOperation *op = NULL;
    uint32_t grant = MD_FEATURE_AUDIO_LIVE;
    MdFeatureFrame frame = {.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_START,
        .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2};
    MD_CHECK(md_feature_admit(&ops, &frame, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_DISPATCH);
    frame = (MdFeatureFrame){.feature = MD_WIRE_AUDIO_LIVE, .kind = MD_FEATURE_CREDIT,
        .operation_id = 1, .value = MD_FEATURE_AUDIO_CREDIT_MAX};
    uint8_t wire[MD_FEATURE_HEADER_SIZE];
    MD_CHECK(md_feature_encode(&frame, wire, sizeof(wire)) == sizeof(wire));
    MD_CHECK(md_feature_decode(&frame, wire, sizeof(wire)));
    MD_CHECK(md_feature_admit(&ops, &frame, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_FLOW_ERROR);
    MdFeatureFlow *flow = &op->flow[MD_FEATURE_HOST];
    MD_CHECK(!flow->cap);
    op->audio_credit_window = true;
    MD_CHECK(md_feature_admit(&ops, &frame, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_DISPATCH);
    MD_CHECK(md_feature_admit(&ops, &frame, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_DROP);
    MD_CHECK(!md_feature_data(flow, true, flow->cap, 9));
    MD_CHECK(md_feature_data(flow, true, 0, 9));
    MD_CHECK(md_feature_audio_credit(flow, true, 2, frame.value) == MD_FEATURE_INVALID);
    MD_CHECK(md_feature_audio_credit(flow, true, 1, frame.value + 1) == MD_FEATURE_INVALID);
    MD_CHECK(md_feature_audio_credit(flow, true, 1, frame.value) == MD_FEATURE_OK);
    MD_CHECK(md_feature_audio_credit(flow, true, 0, frame.value) == MD_FEATURE_IGNORED);
    MD_CHECK(flow->consumed == 1 && flow->cap == 1 + MD_FEATURE_AUDIO_CREDIT_MAX);
    md_feature_operations_clear(&ops);
}

static void offset_transitions(void) {
    for (unsigned audio = 0; audio <= 1; audio++) {
        const unsigned width = audio ? 8 : 65536;
        const size_t len = audio ? 9 : 4096;
        const unsigned advance = audio ? 1 : len;
        MdFeatureFlow flow = {0};
        MD_CHECK(!md_feature_data(&flow, audio, 0, len));
        MD_CHECK(md_feature_credit(&flow, audio, 0, width) == MD_FEATURE_OK);
        MD_CHECK(md_feature_credit(&flow, audio, 0, width) == MD_FEATURE_IGNORED);
        MD_CHECK(md_feature_credit(&flow, audio, 0, width - 1) == MD_FEATURE_INVALID);
        for (uint64_t offset = 0; offset < 128 * advance; offset += advance) {
            MD_CHECK(!md_feature_data(&flow, audio, flow.cap, len));
            if (!audio) MD_CHECK(!md_feature_data(&flow, audio, offset + 1, len));
            MD_CHECK(md_feature_data(&flow, audio, offset, len));
            MD_CHECK(!md_feature_data(&flow, audio, offset, len));
            MD_CHECK(md_feature_credit(&flow, audio, flow.next + 1, width) == MD_FEATURE_INVALID);
            MD_CHECK(md_feature_credit(&flow, audio, flow.next, width) == MD_FEATURE_OK);
            MD_CHECK(md_feature_credit(&flow, audio, offset, width) == MD_FEATURE_IGNORED);
        }
    }
    MdFeatureFlow flow = {.cap = 8};
    MD_CHECK(md_feature_data(&flow, true, 7, 10) && flow.next == 8);
    flow = (MdFeatureFlow){.next = UINT64_MAX - 1, .consumed = UINT64_MAX - 8, .cap = UINT64_MAX};
    MD_CHECK(md_feature_credit(&flow, false, UINT64_MAX - 1, 2) == MD_FEATURE_INVALID);
    MD_CHECK(flow.next == UINT64_MAX - 1 && flow.consumed == UINT64_MAX - 8 && flow.cap == UINT64_MAX);
    MD_CHECK(!md_feature_data(&flow, false, UINT64_MAX - 1, 2));
    MD_CHECK(md_feature_data(&flow, false, UINT64_MAX - 1, 1) && flow.next == UINT64_MAX);
    MD_CHECK(md_feature_credit(&flow, false, UINT64_MAX, 0) == MD_FEATURE_OK);
    MD_CHECK(!md_feature_data(&flow, false, UINT64_MAX, 1));
}

static void clipboard_stays_within_feature_envelope(void) {
    static const char watch[] = "{\"op\":\"clipboard_watch\"}";
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX], json_cap[MD_FEATURE_JSON_MAX + 1] = {0};
    MdFeatureOperations ops = {0};
    MdFeatureOperation *op = NULL;
    uint32_t grant = MD_FEATURE_FILES_READ;
    MdFeatureFrame f = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_START,
        .operation_id = 2, .body = (const uint8_t *)watch, .body_len = sizeof(watch)-1};
    MD_CHECK(md_feature_admit(&ops, &f, MD_FEATURE_HOST, grant, grant, &op) == MD_FEATURE_CLOSE);
    MD_CHECK(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_DISPATCH);
    md_feature_retire(op);
    MD_CHECK(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_CLOSE);
    f.operation_id = 1;
    MD_CHECK(md_feature_admit(&ops, &f, MD_FEATURE_VIEWER, grant, grant, &op) == MD_FEATURE_CLOSE);
    f.body = json_cap;
    for (MdFeatureKind kind = MD_FEATURE_START; kind <= MD_FEATURE_COMMAND; ++kind) {
        f.kind = kind;
        f.body_len = MD_FEATURE_JSON_MAX;
        MD_CHECK(md_feature_encode(&f, wire, sizeof(wire)) == MD_FEATURE_HEADER_SIZE + MD_FEATURE_JSON_MAX);
        ++f.body_len;
        MD_CHECK(!md_feature_encode(&f, wire, sizeof(wire)));
    }
    md_feature_operations_clear(&ops);
}

static void availability_snapshot(void) {
    uint8_t wire[MD_FEATURE_AVAILABILITY_V1_SIZE] = {1,
        [MD_WIRE_FILES_READ] = MD_FEATURE_DEGRADED, [MD_WIRE_SHELL] = MD_FEATURE_DISARMED};
    uint32_t mask = 0, grants = MD_FEATURE_FILES_READ | MD_FEATURE_SHELL;
    MD_CHECK(md_feature_availability_read(wire, sizeof(wire), grants, &mask) && mask == MD_FEATURE_SHELL);
    MD_CHECK(!md_feature_availability_read(wire, sizeof(wire) - 1, grants, &mask));
    MD_CHECK(!md_feature_availability_read(wire, sizeof(wire), MD_FEATURE_SHELL, &mask));
    wire[MD_WIRE_SHELL] = 255;
    MD_CHECK(!md_feature_availability_read(wire, sizeof(wire), grants, &mask) && mask == MD_FEATURE_SHELL);
    wire[MD_WIRE_SHELL] = MD_FEATURE_AVAILABLE;
    MD_CHECK(md_feature_availability_read(wire, sizeof(wire), grants, &mask) && !mask);
    wire[0] = 2;
    MD_CHECK(!md_feature_availability_read(wire, sizeof(wire), grants, &mask));
}

static void file_credit_accounting(void) {
    MdFeatureFlow flow = {0};
    const uint64_t size = MD_FEATURE_BYTE_WINDOW + 5;
    const uint32_t limit = MD_FEATURE_BYTE_WINDOW;
    uint32_t window = 0;
    MD_CHECK(md_feature_file_credit(&flow, 0, size, limit, &window) && window == limit);
    MD_CHECK(md_feature_credit(&flow, false, 0, window) == MD_FEATURE_OK);
    MD_CHECK(!md_feature_data(&flow, false, 1, 1));
    MD_CHECK(!md_feature_data(&flow, false, 0, limit + 1));
    MD_CHECK(md_feature_credit(&flow, false, 0, limit + 1) == MD_FEATURE_INVALID);
    MD_CHECK(md_feature_data(&flow, false, 0, MD_FEATURE_DATA_MAX));
    MD_CHECK(!md_feature_file_credit(&flow, flow.next, size, limit, &window));
    MD_CHECK(md_feature_data(&flow, false, flow.next, MD_FEATURE_DATA_MAX));
    MD_CHECK(!md_feature_file_credit(&flow, flow.next + 1, size, limit, &window));
    MD_CHECK(md_feature_file_credit(&flow, flow.next, size, limit, &window));
    MD_CHECK(window == limit / 2 + 5);
    MD_CHECK(md_feature_credit(&flow, false, flow.next, window) == MD_FEATURE_OK);
    MD_CHECK(flow.cap == size && flow.cap - flow.next <= limit);
    while (flow.cap - flow.next > MD_FEATURE_DATA_MAX)
        MD_CHECK(md_feature_data(&flow, false, flow.next, MD_FEATURE_DATA_MAX));
    MD_CHECK(!md_feature_data(&flow, false, flow.next, flow.cap - flow.next + 1));
    MD_CHECK(md_feature_data(&flow, false, flow.next, flow.cap - flow.next));
    MD_CHECK(md_feature_file_credit(&flow, flow.next, size, limit, &window) && window == 0);
    MD_CHECK(md_feature_credit(&flow, false, flow.next, window) == MD_FEATURE_OK);
    MD_CHECK(!md_feature_file_credit(&flow, flow.next, size, limit, &window));
}

/* RTT-only link: queued CREDIT and the resulting DATA take one 50 ms
 * round trip. No bandwidth shaping, disk or render scheduling in this model. */
static double file_link_rate(uint32_t limit) {
    const uint64_t size = 4 * 1024 * 1024;
    MdFeatureFlow sender = {0}, receiver = {0};
    unsigned elapsed_ms = 0;
    while (receiver.next < size && elapsed_ms < 20000) {
        MD_CHECK(md_feature_credit(&sender, false, receiver.consumed,
            (uint32_t)(receiver.cap - receiver.consumed)) != MD_FEATURE_INVALID);
        if (!elapsed_ms) {
            uint32_t window = 0;
            MD_CHECK(md_feature_file_credit(&receiver, 0, size, limit, &window));
            MD_CHECK(md_feature_credit(&receiver, false, 0, window) == MD_FEATURE_OK);
            MD_CHECK(md_feature_credit(&sender, false, 0, window) == MD_FEATURE_OK);
        }
        elapsed_ms += 50;
        while (sender.next < sender.cap) {
            uint64_t pos = sender.next;
            size_t len = sender.cap - pos;
            if (len > MD_FEATURE_DATA_MAX) len = MD_FEATURE_DATA_MAX;
            if (!md_feature_data(&sender, false, pos, len) ||
                !md_feature_data(&receiver, false, pos, len)) return 0;
            uint32_t window;
            if (md_feature_file_credit(&receiver, receiver.next, size, limit, &window)) {
                MD_CHECK(window <= limit);
                MD_CHECK(md_feature_credit(&receiver, false, receiver.next, window) == MD_FEATURE_OK);
            }
        }
    }
    return receiver.next == size ? size * 1000.0 / (1024 * elapsed_ms) : 0;
}

static void file_credit_throughput(void) {
    double before = file_link_rate(MD_FEATURE_DATA_MAX);
    double after = file_link_rate(MD_FEATURE_BYTE_WINDOW);
    printf("File credit at 50 ms RTT: %.0f -> %.0f KiB/s (RTT-only simulation)\n", before, after);
    MD_CHECK(before == 320 && after >= 3 * before);
}

int main(void) {
    file_credit_accounting();
    file_credit_throughput();
    availability_snapshot();
    envelope_table();
    clipboard_stays_within_feature_envelope();
    command_table();
    offset_transitions();
    audio_credit_accounting();
    return md_test_report();
}
