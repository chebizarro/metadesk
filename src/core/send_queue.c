#include "send_queue.h"
#include "packet.h"

#include <stdlib.h>

#define TERMINAL_BYTES (MD_FEATURE_HEADER_SIZE + MD_FEATURE_JSON_MAX)
#define RESERVED_SLOTS (MD_FEATURE_ACTIVE_MAX + 1u) /* includes one refusal */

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
    for (unsigned i = 0; i < MD_FEATURE_ACTIVE_MAX; i++) {
        free(q->terminals[i].data);
        q->terminals[i].data = NULL;
        q->terminals[i].id = 0;
    }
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

static unsigned terminal_slot(const MdSendQueue *q, uint64_t id) {
    unsigned i = 0;
    while (i < MD_FEATURE_ACTIVE_MAX && q->terminals[i].id != id) i++;
    return i;
}

bool md_feature_queue_reserve(MdSendQueue *q, uint64_t id) {
    if (!id || q->capacity <= RESERVED_SLOTS ||
        terminal_slot(q, id) < MD_FEATURE_ACTIVE_MAX) return false;
    unsigned used = 0;
    for (unsigned i = 0; i < MD_FEATURE_ACTIVE_MAX; i++) used += q->terminals[i].id != 0;
    for (unsigned i = 0; i < q->count; i++) {
        MdSendPacket *p = slot(q, i);
        if (p->terminal && !p->refusal) used++;
        if (p->terminal && p->feature.operation_id == id) return false;
    }
    if (used >= MD_FEATURE_ACTIVE_MAX) return false;
    unsigned i = terminal_slot(q, 0);
    uint8_t *data = malloc(TERMINAL_BYTES);
    if (!data) return false;
    q->terminals[i].id = id;
    q->terminals[i].data = data;
    return true;
}

void md_feature_queue_release(MdSendQueue *q, uint64_t id) {
    if (!id) return;
    unsigned i = terminal_slot(q, id);
    if (i == MD_FEATURE_ACTIVE_MAX) return;
    free(q->terminals[i].data);
    q->terminals[i].id = 0;
    q->terminals[i].data = NULL;
}

bool md_feature_queue_push(MdSendQueue *q, const MdFeatureFrame *f,
    MdFeatureSender sender, uint32_t epoch, MdFeatureSendClass send_class, uint64_t now_ns) {
    bool refusal = send_class == MD_SEND_REFUSAL;
    bool terminal = refusal || send_class == MD_SEND_TERMINAL;
    unsigned reserved = terminal_slot(q, f->operation_id);
    if (q->capacity <= RESERVED_SLOTS || !md_feature_direction(f, sender) ||
        f->body_len > MD_FEATURE_DATA_MAX ||
        (terminal && f->kind != MD_FEATURE_STATE && f->kind != MD_FEATURE_CANCEL) ||
        (refusal && (f->kind != MD_FEATURE_STATE || reserved < MD_FEATURE_ACTIVE_MAX)) ||
        (send_class == MD_SEND_TERMINAL && reserved == MD_FEATURE_ACTIVE_MAX)) return false;
    unsigned replace = q->count, audio_count = 0, oldest_audio = q->count;
    unsigned regular = 0;
    size_t regular_bytes = 0;
    for (unsigned i = 0; i < q->count; i++) {
        MdSendPacket *p = slot(q, i);
        /* Keep the oldest refusal; never let a new START evict it. */
        if (refusal && p->refusal) return false;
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
    const size_t reserve = RESERVED_SLOTS * TERMINAL_BYTES;
    size_t len = MD_FEATURE_HEADER_SIZE + f->body_len;
    bool replacing = replace < q->count;
    size_t old_len = replacing ? slot(q, replace)->len : 0;
    if (q->count - replacing >= q->capacity || q->bytes - old_len + len > MD_FEATURE_QUEUE_BYTES ||
        (!terminal && (regular - replacing >= q->capacity - RESERVED_SLOTS ||
            regular_bytes - old_len + len > MD_FEATURE_QUEUE_BYTES - reserve))) return false;
    bool guaranteed = terminal && !refusal;
    uint8_t *data = guaranteed ? q->terminals[reserved].data : malloc(len);
    if (!data) return false;
    if (!md_feature_encode(f, data, len)) {
        if (!guaranteed) free(data);
        return false;
    }
    if (guaranteed) {
        q->terminals[reserved].id = 0;
        q->terminals[reserved].data = NULL;
    }
    MdSendPacket packet = {
        .type = MD_PKT_FEATURE, .data = data, .len = len, .epoch = epoch, .enqueued_ns = now_ns,
        .feature = *f, .terminal = terminal, .refusal = refusal, .ordered = send_class != MD_SEND_PROGRESS,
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

static void cancel_queued(MdSendQueue *q, uint64_t id, bool replace_terminal) {
    for (unsigned i = 0; i < q->count;) {
        if (slot(q, i)->feature.operation_id != id) { i++; continue; }
        MdSendPacket p = remove_at(q, i);
        if (replace_terminal && p.terminal && !p.refusal) {
            /* Every reserved terminal in the lane consumed one slot in
             * this table; the bound on both together leaves room here. */
            unsigned reserved = terminal_slot(q, 0);
            if (reserved < MD_FEATURE_ACTIVE_MAX) {
                q->terminals[reserved].id = id;
                q->terminals[reserved].data = p.data;
                continue;
            }
        }
        free(p.data);
    }
}

void md_feature_queue_require(MdSendQueue *q, uint64_t id, uint32_t caps) {
    for (unsigned i = 0; i < q->count; ++i) {
        MdSendPacket *p = &q->slots[(q->head + i) % q->capacity];
        if (p->feature.operation_id == id) p->required_caps |= caps;
    }
}

void md_feature_queue_cancel(MdSendQueue *q, uint64_t id) {
    cancel_queued(q, id, false);
}

void md_feature_queue_cancel_for_replacement(MdSendQueue *q, uint64_t id) {
    cancel_queued(q, id, true);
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

static bool feature_queue_take(MdSendQueue *q, bool video, MdFeatureFileBucket *files,
    size_t (*file_room)(void *), void *file_context, uint64_t file_due_ns, bool file_due_only,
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
    unsigned sound = q->count, reliable = q->count, refusal = q->count;
    unsigned scavenger = q->count;
    MdFeatureFileBucket charged = files ? *files : (MdFeatureFileBucket){0};
    *ready_ns = 0;
    for (unsigned i = 0; i < q->count; i++) {
        const MdFeatureFrame *f = &slot(q, i)->feature;
        /* Do not reorder a single operation's START/STATE/DATA/terminal. */
        unsigned j = 0;
        while (j < i && slot(q, j)->feature.operation_id != f->operation_id) j++;
        if (j != i) continue;
        if (file_room && md_feature_is_file_data(f)) {
            if (scavenger == q->count || rr_before(f->operation_id,
                slot(q, scavenger)->feature.operation_id, q->last_operation)) scavenger = i;
        } else if (audio(f)) {
            if (sound == q->count && (!video || !q->audio_sent)) sound = i;
        } else if (slot(q, i)->refusal) {
            if (!video || !q->reliable_sent) refusal = i;
        } else if ((!video || !q->reliable_sent) &&
            (reliable == q->count || rr_before(f->operation_id,
                slot(q, reliable)->feature.operation_id, q->last_operation))) {
            MdFeatureFileBucket candidate = charged;
            if (files) candidate = *files;
            uint64_t at = 0;
            if (md_feature_is_file_data(f) && !md_feature_file_take(&candidate, f->body_len, now_ns, &at)) {
                if (!*ready_ns || at < *ready_ns) *ready_ns = at;
                continue;
            }
            reliable = i;
            charged = candidate;
        }
    }
    if (refusal < q->count && (!q->refusal_sent || reliable == q->count)) {
        reliable = refusal;
        if (files) charged = *files;
    }
    if (sound < q->count && (!q->audio_sent || reliable == q->count)) {
        *packet = remove_at(q, sound);
        q->audio_sent = true;
        return true;
    }
    if (reliable < q->count) {
        *packet = remove_at(q, reliable);
        if (files) *files = charged;
        q->reliable_sent = true;
        if (!video) q->audio_sent = false;
        q->refusal_sent = packet->refusal;
        if (!packet->refusal) q->last_operation = packet->feature.operation_id;
        return true;
    }
    if (scavenger < q->count) {
        /* Only the non-banked progress floor may preempt video or bypass
         * the socket backlog heuristic. Audio and control still go first. */
        bool due = file_due_ns && now_ns >= file_due_ns;
        if (!due && video) return false;
        if (!due && file_due_only) {
            *ready_ns = file_due_ns;
            return false;
        }
        if (!due && slot(q, scavenger)->len > file_room(file_context)) {
            /* Socket drain does not signal the producer condition. Wake on
             * new foreground work immediately, or recheck the blocked file. */
            *ready_ns = now_ns + UINT64_C(2000000);
            if (file_due_ns && file_due_ns < *ready_ns) *ready_ns = file_due_ns;
            return false;
        }
        *packet = remove_at(q, scavenger);
        q->last_operation = packet->feature.operation_id;
        return true;
    }
    return false;
}

bool md_feature_queue_take(MdSendQueue *q, bool video, MdFeatureFileBucket *files,
    uint64_t now_ns, MdSendPacket *packet, uint64_t *ready_ns) {
    return feature_queue_take(q, video, files, NULL, NULL, 0, false, now_ns, packet, ready_ns);
}

bool md_feature_queue_take_scavenger(MdSendQueue *q, bool video,
    size_t (*file_room)(void *), void *file_context, uint64_t file_due_ns, bool file_due_only,
    uint64_t now_ns, MdSendPacket *packet, uint64_t *ready_ns) {
    return feature_queue_take(q, video, NULL, file_room, file_context, file_due_ns, file_due_only,
                              now_ns, packet, ready_ns);
}
