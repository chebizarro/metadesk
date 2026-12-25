#include "send_queue.h"
#include "packet.h"

#include <stdlib.h>

static MdSendPacket *slot(MdSendQueue *q, unsigned i) {
    return &q->slots[(q->head + i) % q->capacity];
}

static MdSendPacket remove_at(MdSendQueue *q, unsigned i) {
    MdSendPacket packet = *slot(q, i);
    if (!i) q->head = (q->head + 1) % q->capacity;
    else for (; i + 1 < q->count; i++) *slot(q, i) = *slot(q, i + 1);
    q->count--;
    q->bytes -= packet.len;
    return packet;
}

MdSendPacket md_send_queue_pop(MdSendQueue *q) { return remove_at(q, 0); }

void md_send_queue_clear(MdSendQueue *q) {
    while (q->count) free(md_send_queue_pop(q).data);
}

bool md_send_queue_push(MdSendQueue *q, MdSendPacket packet, size_t max_bytes) {
    if (q->count >= q->capacity || q->bytes > max_bytes || packet.len > max_bytes - q->bytes)
        return false;
    *slot(q, q->count++) = packet;
    q->bytes += packet.len;
    return true;
}

static bool audio(const MdFeatureFrame *f) {
    return f->kind == MD_FEATURE_DATA && f->feature == MD_WIRE_AUDIO_LIVE;
}

bool md_feature_queue_push(MdSendQueue *q, const MdFeatureFrame *f,
    MdFeatureSender sender, uint32_t epoch, MdFeatureSendClass send_class, uint64_t now_ns) {
    bool terminal = send_class == MD_SEND_TERMINAL;
    if (q->capacity <= MD_FEATURE_ACTIVE_MAX || !md_feature_direction(f, sender) ||
        f->body_len > MD_FEATURE_DATA_MAX ||
        (terminal && f->kind != MD_FEATURE_STATE && f->kind != MD_FEATURE_CANCEL)) return false;
    unsigned replace = q->count, audio_count = 0, oldest_audio = q->count;
    unsigned regular = 0;
    size_t regular_bytes = 0;
    for (unsigned i = 0; i < q->count; i++) {
        MdSendPacket *p = slot(q, i);
        if (!p->terminal) { regular++; regular_bytes += p->len; }
        if (audio(&p->feature)) {
            if (oldest_audio == q->count) oldest_audio = i;
            audio_count++;
        }
        if (p->feature.operation_id != f->operation_id) continue;
        if (p->terminal) return false;
        if (p->feature.kind != f->kind) continue;
        if (f->kind == MD_FEATURE_DATA && !audio(f)) return false;
        if (!p->ordered && (terminal || (send_class == MD_SEND_PROGRESS &&
            (f->kind == MD_FEATURE_STATE || f->kind == MD_FEATURE_CREDIT)))) replace = i;
    }
    if (audio(f) && audio_count >= MD_FEATURE_AUDIO_WINDOW) replace = oldest_audio;
    const size_t reserve = MD_FEATURE_ACTIVE_MAX * (MD_FEATURE_HEADER_SIZE + MD_FEATURE_JSON_MAX);
    size_t len = MD_FEATURE_HEADER_SIZE + f->body_len;
    bool replacing = replace < q->count;
    size_t old_len = replacing ? slot(q, replace)->len : 0;
    if (q->count - replacing >= q->capacity || q->bytes - old_len + len > MD_FEATURE_QUEUE_BYTES ||
        (!terminal && (regular - replacing >= q->capacity - MD_FEATURE_ACTIVE_MAX ||
            regular_bytes - old_len + len > MD_FEATURE_QUEUE_BYTES - reserve))) return false;
    uint8_t *data = malloc(len);
    if (!data) return false;
    if (!md_feature_encode(f, data, len)) { free(data); return false; }
    MdSendPacket packet = {
        .type = MD_PKT_FEATURE, .data = data, .len = len, .epoch = epoch, .enqueued_ns = now_ns,
        .feature = *f, .terminal = terminal, .ordered = send_class != MD_SEND_PROGRESS,
    };
    packet.feature.body = NULL;
    if (replacing && !audio(f) && !terminal) {
        free(slot(q, replace)->data);
        *slot(q, replace) = packet;
        q->bytes = q->bytes - old_len + len;
        return true;
    }
    /* Append new audio and terminal frames rather than moving them in front
     * of earlier queued DATA. Cancellation callers purge the op first. */
    if (replacing) free(remove_at(q, replace).data);
    *slot(q, q->count++) = packet; /* capacity checked before allocation */
    q->bytes += len;
    return true;
}

void md_feature_queue_cancel(MdSendQueue *q, uint64_t id) {
    for (unsigned i = 0; i < q->count;)
        if (slot(q, i)->feature.operation_id == id) free(remove_at(q, i).data);
        else i++;
}

void md_feature_queue_prune(MdSendQueue *q, uint32_t grants, uint32_t epoch) {
    for (unsigned i = 0; i < q->count;) {
        MdSendPacket *p = slot(q, i);
        if (p->epoch != epoch || !(md_feature_grant(p->feature.feature) & grants))
            free(remove_at(q, i).data);
        else i++;
    }
}

static bool rr_before(uint64_t a, uint64_t b, uint64_t last) {
    if ((a > last) != (b > last)) return a > last;
    return a < b;
}

bool md_feature_queue_take(MdSendQueue *q, bool video, MdFeatureFileBucket *files,
    uint64_t now_ns, MdSendPacket *packet, uint64_t *ready_ns) {
    /* A capture block is 20 ms. Do not send an entire stale burst after
     * TCP was stuck; packet indices preserve the resulting discontinuity. */
    for (unsigned i = 0; i < q->count;) {
        MdSendPacket *p = slot(q, i);
        if (audio(&p->feature) && now_ns >= p->enqueued_ns &&
            now_ns - p->enqueued_ns >= MD_FEATURE_AUDIO_WINDOW * UINT64_C(20000000))
            free(remove_at(q, i).data);
        else i++;
    }
    unsigned sound = q->count, reliable = q->count;
    MdFeatureFileBucket charged = *files;
    *ready_ns = 0;
    for (unsigned i = 0; i < q->count; i++) {
        const MdFeatureFrame *f = &slot(q, i)->feature;
        /* Do not reorder a single operation's START/STATE/DATA/terminal. */
        unsigned j = 0;
        while (j < i && slot(q, j)->feature.operation_id != f->operation_id) j++;
        if (j != i) continue;
        if (audio(f)) {
            if (sound == q->count && (!video || !q->audio_sent)) sound = i;
        } else if ((!video || !q->reliable_sent) &&
            (reliable == q->count || rr_before(f->operation_id,
                slot(q, reliable)->feature.operation_id, q->last_operation))) {
            MdFeatureFileBucket candidate = *files;
            uint64_t at = 0;
            if (md_feature_is_file_data(f) && !md_feature_file_take(&candidate, f->body_len, now_ns, &at)) {
                if (!*ready_ns || at < *ready_ns) *ready_ns = at;
                continue;
            }
            reliable = i;
            charged = candidate;
        }
    }
    if (sound < q->count && (!q->audio_sent || reliable == q->count)) {
        *packet = remove_at(q, sound);
        q->audio_sent = true;
        return true;
    }
    if (reliable < q->count) {
        *packet = remove_at(q, reliable);
        *files = charged;
        q->reliable_sent = true;
        if (!video) q->audio_sent = false;
        q->last_operation = packet->feature.operation_id;
        return true;
    }
    return false;
}
