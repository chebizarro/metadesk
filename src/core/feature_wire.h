/* Negotiated MD_PKT_FEATURE v1, independent of base packet framing. */
#ifndef MD_FEATURE_WIRE_H
#define MD_FEATURE_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <cjson/cJSON.h>

#define MD_FEATURE_HEADER_SIZE 24u
#define MD_FEATURE_JSON_MAX 4096u
#define MD_FEATURE_DATA_MAX 16384u
#define MD_FEATURE_PAYLOAD_MAX (MD_FEATURE_HEADER_SIZE + MD_FEATURE_DATA_MAX)
#define MD_FEATURE_BYTE_WINDOW 65536u
#define MD_FEATURE_AUDIO_WINDOW 8u /* legacy credit and local send queue bound */
#define MD_FEATURE_AUDIO_CREDIT_MAX 50u /* negotiated credit only: 1 s of 20 ms packets */
#define MD_FEATURE_AUDIO_HEADER 8u
/* High bit in the little-endian capture timestamp signals a codec reset. */
#define MD_FEATURE_AUDIO_RESET (UINT64_C(1) << 63)
#define MD_FEATURE_OPUS_MAX 1275u
#define MD_FEATURE_ACTIVE_MAX 16u

typedef enum {
    MD_WIRE_SCREENSHOT = 1, MD_WIRE_AUDIO_LIVE, MD_WIRE_AUDIO_RECORD,
    MD_WIRE_FILES_READ, MD_WIRE_FILES_WRITE, MD_WIRE_SHELL, MD_WIRE_FEATURE_END
} MdWireFeature;
typedef enum {
    MD_FEATURE_START = 1, MD_FEATURE_STATE, MD_FEATURE_COMMAND,
    MD_FEATURE_DATA, MD_FEATURE_CREDIT, MD_FEATURE_CANCEL
} MdFeatureKind;
typedef enum { MD_FEATURE_VIEWER, MD_FEATURE_HOST } MdFeatureSender;

/* MD_PKT_FEATURE_AVAILABILITY: byte 0 is version 1; bytes 1..6 are
 * indexed by MdWireFeature. Only currently granted features may have
 * nonzero values. This is service availability, not grant authority. */
typedef enum {
    MD_FEATURE_AVAILABLE = 0, MD_FEATURE_DEGRADED = 1,
    MD_FEATURE_UNAVAILABLE = 2, MD_FEATURE_DISARMED = 3
} MdFeatureAvailability;
#define MD_FEATURE_AVAILABILITY_V1_SIZE 7u
bool md_feature_availability_read(const uint8_t *wire, size_t len, uint32_t grants,
                                  uint32_t *unavailable);

typedef struct {
    MdWireFeature feature;
    MdFeatureKind kind;
    uint64_t operation_id, position;
    uint32_t value;
    const uint8_t *body;
    size_t body_len;
} MdFeatureFrame;

uint32_t md_feature_grant(MdWireFeature feature);
/* Log names: "audio-live", "STATE"; "?" when out of range. */
const char *md_feature_wire_name(MdWireFeature feature);
const char *md_feature_kind_name(MdFeatureKind kind);
bool md_feature_direction(const MdFeatureFrame *frame, MdFeatureSender sender);
bool md_feature_is_file_data(const MdFeatureFrame *frame);
/* Check envelope and kind-specific bounds, not JSON syntax. */
size_t md_feature_encode(const MdFeatureFrame *frame, uint8_t *out, size_t capacity);
bool md_feature_decode(MdFeatureFrame *frame, const uint8_t *wire, size_t len);
uint64_t md_feature_capture_ns(const MdFeatureFrame *audio);
/* Strict UTF-8 object with unique keys. Caller owns result. COMMAND adapters
 * select a schema by op, then use md_feature_json_fields to reject extra keys. */
cJSON *md_feature_parse_json(const MdFeatureFrame *frame);
bool md_feature_json_fields(const cJSON *object, const char *const *keys, size_t count);

/* One flow per DATA sender. Issue CREDIT only after bounded consumption. */
typedef struct { uint64_t next, consumed, cap; } MdFeatureFlow;
typedef enum { MD_FEATURE_INVALID = -1, MD_FEATURE_IGNORED, MD_FEATURE_OK } MdFeatureResult;
MdFeatureResult md_feature_audio_credit(MdFeatureFlow *flow, bool extended,
    uint64_t consumed, uint32_t window);
MdFeatureResult md_feature_credit(MdFeatureFlow *flow, bool audio, uint64_t consumed, uint32_t window);
bool md_feature_data(MdFeatureFlow *flow, bool audio, uint64_t position, size_t len);
/* Plan a cumulative file grant (or final download acknowledgement), without
 * changing flow until the frame is queued. consumed is committed file bytes. */
bool md_feature_file_credit(const MdFeatureFlow *flow, uint64_t consumed, uint64_t size,
    uint32_t limit, uint32_t *window);

typedef struct {
    uint64_t id;
    MdWireFeature feature;
    bool opened, terminal_queued;
    bool audio_credit_window; /* extended audio credit negotiated in ready STATE */
    unsigned service_error; /* adapter's pending terminal error, if any */
    uint64_t local_activity; /* host-local status ID, not a wire field */
    MdFeatureFlow flow[2];
} MdFeatureOperation;

typedef struct MdFeatureIdRun MdFeatureIdRun;
typedef struct {
    MdFeatureOperation active[MD_FEATURE_ACTIVE_MAX];
    MdFeatureIdRun *issued;
    size_t issued_count, issued_capacity;
    /* Why the last MD_FEATURE_CLOSE verdict closed (static text). */
    const char *close_reason;
} MdFeatureOperations;

typedef enum {
    MD_FEATURE_CLOSE, MD_FEATURE_DROP, MD_FEATURE_DISPATCH,
    MD_FEATURE_BUSY, MD_FEATURE_FLOW_ERROR, MD_FEATURE_CANCELLED
} MdFeatureAdmission;

/* Apply in wire order on both endpoints, including local STARTs. An adapter
 * sets opened on successful STATE. CANCEL retires and returns no live op. */
MdFeatureAdmission md_feature_admit(MdFeatureOperations *ops, const MdFeatureFrame *frame,
    MdFeatureSender sender, uint32_t bound, uint32_t current, MdFeatureOperation **op);
/* Decode, validate JSON, then perform direction, authority and flow checks.
 * On return the caller owns *json (possibly NULL), even for dropped frames. */
MdFeatureAdmission md_feature_receive(MdFeatureOperations *ops, const uint8_t *wire, size_t len,
    MdFeatureSender sender, uint32_t bound, uint32_t current, MdFeatureFrame *frame,
    MdFeatureOperation **op, cJSON **json);
void md_feature_retire(MdFeatureOperation *op);
void md_feature_operations_clear(MdFeatureOperations *ops);

/* Start on credit starvation / full PTY output. Restart only on progress. */
uint64_t md_feature_stall_deadline(MdWireFeature feature, uint64_t now_ns);

/* Shared across both file DATA directions at the host. */
typedef struct { uint64_t updated_ns, units; } MdFeatureFileBucket;
void md_feature_file_bucket_init(MdFeatureFileBucket *bucket, uint64_t now_ns);
bool md_feature_file_take(MdFeatureFileBucket *bucket, size_t len, uint64_t now_ns, uint64_t *ready_ns);

#endif
