/*
 * metadesk — test_packet.c
 * Wire format round-trip tests.
 */
#include "packet.h"
#include "feature_wire.h"
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include "md_test.h"

static void test_header_round_trip(void) {
    MdPacketHeader hdr_out = {
        .version      = MD_PROTOCOL_VERSION,
        .type         = MD_PKT_VIDEO_FRAME,
        .flags        = 0,
        .payload_len  = 1024,
        .sequence     = 42,
        .timestamp_ms = 1700000000,
    };

    uint8_t buf[MD_PACKET_HEADER_SIZE];
    int ret = md_packet_header_write(&hdr_out, buf, sizeof(buf));
    MD_CHECK(ret == MD_PACKET_HEADER_SIZE);

    MdPacketHeader hdr_in;
    ret = md_packet_header_read(&hdr_in, buf, sizeof(buf));
    MD_CHECK(ret == 0);

    MD_CHECK(hdr_in.version == hdr_out.version);
    MD_CHECK(hdr_in.type == hdr_out.type);
    MD_CHECK(hdr_in.flags == hdr_out.flags);
    MD_CHECK(hdr_in.payload_len == hdr_out.payload_len);
    MD_CHECK(hdr_in.sequence == hdr_out.sequence);
    MD_CHECK(hdr_in.timestamp_ms == hdr_out.timestamp_ms);

    printf("  PASS: header round-trip\n");
}

static void test_packet_encode_decode(void) {
    const char *payload = "hello metadesk";
    uint32_t payload_len = (uint32_t)strlen(payload);

    uint8_t buf[256];
    int total = md_packet_encode(MD_PKT_ACTION, 7, 12345,
                                 (const uint8_t *)payload, payload_len,
                                 buf, sizeof(buf));
    MD_CHECK(total == (int)(MD_PACKET_HEADER_SIZE + payload_len));

    MdPacketHeader hdr;
    const uint8_t *decoded_payload = NULL;
    int ret = md_packet_decode(buf, (size_t)total, &hdr, &decoded_payload);
    MD_CHECK(ret == 0);
    MD_CHECK(hdr.type == MD_PKT_ACTION);
    MD_CHECK(hdr.sequence == 7);
    MD_CHECK(hdr.timestamp_ms == 12345);
    MD_CHECK(hdr.payload_len == payload_len);
    MD_CHECK(memcmp(decoded_payload, payload, payload_len) == 0);

    printf("  PASS: packet encode/decode\n");
}

static void test_packet_encode_rejects_int_overflow(void) {
    uint8_t buf[MD_PACKET_HEADER_SIZE];
    int ret = md_packet_encode(MD_PKT_VIDEO_FRAME, 1, 2,
                               NULL, (uint32_t)INT_MAX,
                               buf, (size_t)INT_MAX + MD_PACKET_HEADER_SIZE + 1u);
    MD_CHECK(ret == -1);

    printf("  PASS: packet encode int overflow rejected\n");
}

static void test_bad_version(void) {
    uint8_t buf[MD_PACKET_HEADER_SIZE] = {0};
    buf[0] = 99; /* bad version */

    MdPacketHeader hdr;
    int ret = md_packet_header_read(&hdr, buf, sizeof(buf));
    MD_CHECK(ret == -1);

    printf("  PASS: bad version rejected\n");
}

static void test_buffer_too_small(void) {
    MdPacketHeader hdr = { .version = MD_PROTOCOL_VERSION };
    uint8_t buf[4]; /* too small */
    int ret = md_packet_header_write(&hdr, buf, sizeof(buf));
    MD_CHECK(ret == -1);

    printf("  PASS: buffer too small rejected\n");
}

static void test_feature_le(void) {
    static const uint8_t le[] = {
        1, 4, 5, 0, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
        0x98, 0x87, 0x76, 0x65, 0x54, 0x43, 0x32, 0x21, 0x56, 0x34, 0, 0,
    };
    const MdFeatureFrame frame = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_CREDIT,
        .operation_id = UINT64_C(0x0102030405060708), .position = UINT64_C(0x2132435465768798),
        .value = 0x3456};
    uint8_t out[MD_PACKET_HEADER_SIZE + sizeof(le)];
    MD_CHECK(md_feature_encode(&frame, out + MD_PACKET_HEADER_SIZE, sizeof(le)) == sizeof(le));
    MD_CHECK(!memcmp(le, out + MD_PACKET_HEADER_SIZE, sizeof(le)));
    MdPacketHeader header = {.version = 1, .type = MD_PKT_FEATURE, .payload_len = sizeof(le)};
    MD_CHECK(md_packet_header_write(&header, out, sizeof(out)) == MD_PACKET_HEADER_SIZE);
    MD_CHECK(out[1] == 0x24 && out[4] == 24 && MD_PKT_SCREENSHOT == 0x05);
    MdFeatureFrame decoded = {0};
    MD_CHECK(md_feature_decode(&decoded, le, sizeof(le)));
    MD_CHECK(decoded.feature == frame.feature && decoded.kind == frame.kind &&
        decoded.operation_id == frame.operation_id && decoded.position == frame.position &&
        decoded.value == frame.value && !decoded.body_len);

    static const uint8_t audio[] = {1, 2, 4, 0, 1, 0, 0, 0, 0, 0, 0, 0,
        2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99, 0x88, 0xf8};
    MD_CHECK(md_feature_decode(&decoded, audio, sizeof(audio)));
    MD_CHECK(decoded.position == 2 && decoded.body_len == 9 &&
        md_feature_capture_ns(&decoded) == UINT64_C(0x8899aabbccddeeff));
}

static void test_feature_envelope_table(void) {
    static const uint8_t valid[] = {1, MD_WIRE_SCREENSHOT, MD_FEATURE_COMMAND, 0,
        1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '{', '}'};
    static const struct { size_t byte; uint8_t value; } mutations[] = {
        {0, 0}, {0, 2}, {1, 0}, {1, 255}, {2, 0}, {2, 255},
        {3, 1}, {4, 0}, {12, 1}, {19, 128}, {20, 1}, {23, 128},
    };
    MdFeatureFrame f;
    MD_CHECK(md_feature_decode(&f, valid, sizeof(valid)));
    for (size_t len = 0; len < sizeof(valid); len++)
        MD_CHECK(!md_feature_decode(&f, valid, len));
    for (size_t i = 0; i < sizeof(mutations)/sizeof(*mutations); i++) {
        uint8_t wire[sizeof(valid)];
        memcpy(wire, valid, sizeof(wire));
        wire[mutations[i].byte] = mutations[i].value;
        MD_CHECK(!md_feature_decode(&f, wire, sizeof(wire)));
    }
}

static void test_video_chunk_limits(void) {
    MdVideoAssembly a = {0};
    uint8_t wire[MD_VIDEO_CHUNK_MAX + 1] = {0};
    md_video_chunk_prefix(wire, 4, 0);
    wire[8] = 0x12;
    wire[9] = 0x34;
    for (unsigned len = 0; len <= MD_VIDEO_CHUNK_PREFIX; ++len)
        MD_CHECK(md_video_assembly_add(&a, wire, len) < 0 && !a.data);
    MD_CHECK(md_video_assembly_add(&a, wire, sizeof(wire)) < 0 && !a.data);
    MD_CHECK(md_video_assembly_add(&a, wire, 10) == 0 && a.received == 2);
    MD_CHECK(md_video_assembly_add(&a, wire, 10) < 0 && a.received == 2); /* duplicate start */
    uint32_t seed = 1;
    for (unsigned i = 0; i < 4096; ++i) {
        seed = seed * 1664525u + 1013904223u;
        md_video_chunk_prefix(wire, i & 1 ? 4 : MD_VIDEO_CHUNK_FRAME_MAX + 1, seed | 4u);
        MD_CHECK(md_video_assembly_add(&a, wire, 10) < 0 && a.received == 2);
    }
    md_video_chunk_prefix(wire, 5, 2); /* interleaved frame with another size */
    MD_CHECK(md_video_assembly_add(&a, wire, 10) < 0);
    md_video_chunk_prefix(wire, 4, 2);
    wire[8] = 0x56;
    wire[9] = 0x78;
    MD_CHECK(md_video_assembly_add(&a, wire, 10) == 1);
    MD_CHECK(a.received == 4 && !memcmp(a.data, "\x12\x34\x56\x78", 4));
    md_video_assembly_clear(&a);
    md_video_chunk_prefix(wire, MD_VIDEO_CHUNK_FRAME_MAX + 1, 0);
    MD_CHECK(md_video_assembly_add(&a, wire, 10) < 0 && !a.data);
}

int main(void) {
    printf("test_packet:\n");
    test_header_round_trip();
    test_video_chunk_limits();
    test_feature_le();
    test_feature_envelope_table();
    test_packet_encode_decode();
    test_packet_encode_rejects_int_overflow();
    test_bad_version();
    test_buffer_too_small();
    printf("All packet tests passed.\n");
    return md_test_report();
}
