#ifndef MD_SEND_QUEUE_H
#define MD_SEND_QUEUE_H

#include "feature_wire.h"

#define MD_FEATURE_QUEUE_BYTES (256u * 1024u)
#define MD_FEATURE_QUEUE_SLOTS 80u

typedef struct {
    uint8_t *data;
    size_t len;
    uint8_t type;
    uint64_t capture_ns;
    uint64_t perf_enqueued_ns;
    uint32_t required_caps, epoch, geometry;
    uint64_t enqueued_ns;
    MdFeatureFrame feature; /* metadata only; body pointer is not retained */
    bool terminal, ordered, refusal, video_key;
} MdSendPacket;

typedef struct {
    MdSendPacket *slots;
    unsigned capacity, head, count;
    size_t bytes;
    uint64_t last_operation;
    bool audio_sent, reliable_sent, refusal_sent;
    struct {
        uint64_t id;
        uint8_t *data;
    } terminals[MD_FEATURE_ACTIVE_MAX];
} MdSendQueue;

MdSendPacket md_send_queue_pop(MdSendQueue *queue);
void md_send_queue_clear(MdSendQueue *queue);
/* On success the queue owns packet.data. No allocation or I/O. */
bool md_send_queue_push(MdSendQueue *queue, MdSendPacket packet, size_t max_bytes);
/* ORDERED prevents an open STATE from being replaced by later progress.
 * TERMINAL reserves capacity for final STATE / CANCEL of admitted operations. */
typedef enum {
    MD_SEND_PROGRESS, MD_SEND_ORDERED, MD_SEND_TERMINAL, MD_SEND_REFUSAL
} MdFeatureSendClass;
/* Reserve before dispatch/START. A valid terminal for this ID then needs
 * neither queue space nor allocation. Release on retirement without a reply. */
bool md_feature_queue_reserve(MdSendQueue *queue, uint64_t id);
void md_feature_queue_release(MdSendQueue *queue, uint64_t id);
bool md_feature_queue_push(MdSendQueue *queue, const MdFeatureFrame *frame,
    MdFeatureSender sender, uint32_t epoch, MdFeatureSendClass send_class, uint64_t now_ns);
void md_feature_queue_require(MdSendQueue *, uint64_t operation_id, uint32_t caps);
void md_feature_queue_cancel(MdSendQueue *queue, uint64_t operation_id);
/* Purge queued packets for a still-admitted operation. Reclaim a queued
 * non-refusal terminal's backing buffer for an allocation-free replacement. */
void md_feature_queue_cancel_for_replacement(MdSendQueue *queue, uint64_t operation_id);
void md_feature_queue_prune(MdSendQueue *queue, uint32_t grants, uint32_t epoch);
/* Caller checks control first. With video pending, allow at most one packet
 * per feature class until the caller commits video and resets the budgets. */
bool md_feature_queue_take(MdSendQueue *queue, bool video_pending,
    MdFeatureFileBucket *files, uint64_t now_ns, MdSendPacket *packet, uint64_t *ready_ns);

/* File DATA follows audio and reliable features, and uses idle video turns
 * with socket room until file_due_ns. file_due_only disables idle bursts;
 * a zero deadline disables forced turns. */
bool md_feature_queue_take_scavenger(MdSendQueue *queue, bool video_pending,
    size_t (*file_room)(void *), void *file_context, uint64_t file_due_ns, bool file_due_only,
    uint64_t now_ns, MdSendPacket *packet, uint64_t *ready_ns);

#endif
