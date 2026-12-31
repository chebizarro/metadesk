#include "host_audio.h"
#include "audio_clip.h"
#include "audio_resampler.h"
#include "mcp_context.h"
#include "log.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define MD_LOG_TAG "host_audio"

_Static_assert(HOST_AUDIO_RATE == AUDIO_RESAMPLE_RATE, "resampler output rate mismatch");

#define RING_SLOTS 8u
#define NS_PER_SEC UINT64_C(1000000000)
/* Worst-case conversion (8 kHz to 48 kHz) plus filter slack. */
#define OUTPUT_FRAMES (6 * HOST_AUDIO_SOURCE_MAX_FRAMES + 512)

#ifdef MD_AUDIO_TEST
uint64_t host_audio_test_clock_ns(void);
void host_audio_test_before_record_publish(void);
#define record_clock_ns host_audio_test_clock_ns
#else
#define record_clock_ns md_capture_clock_ns
#endif

typedef struct {
    HostAudioFormat format;
    uint64_t seq, ns;
    unsigned frames;
    bool gap;
    uint8_t bytes[HOST_AUDIO_SOURCE_MAX_FRAMES * 2 * sizeof(float)];
} SourceBlock;

typedef struct {
    uint64_t id, first;
    HostOperationOwner owner;
    unsigned bitrate;
    HostAudioLiveSink sink;
    void *arg;
} Live;

typedef struct {
    uint64_t id, first, since_ns;
    HostOperationOwner owner;
    unsigned duration_ms;
    HostAudioClipFormat format;
} Record;

struct HostAudio {
    HostServices *services;
    HostCaptureOwner *capture;
    MdMcpContext *mcp;
    void (*source_notify)(void *), (*source_destroy)(void *);
    void *source_data;
    uint64_t generation, next_seq, next_id, revision;
    pthread_mutex_t mu;
#ifdef __APPLE__
    void (*native_wake)(void *);
    void *native_data;
    bool native_wanted;
#endif
    pthread_cond_t cv, record_cv;
    pthread_t worker, recorder;
    struct Worker *scratch, *record_scratch;
    bool revoked, stopping, joined;
    unsigned head, count;
    SourceBlock ring[RING_SLOTS];
    unsigned record_head, record_count;
    SourceBlock record_ring[RING_SLOTS];
    Live live;
    Record record;
    HostAudioResult result;
    HostAudioClip clip;
#ifdef MD_AUDIO_TEST
    unsigned record_starts;
    bool working, recording;
#endif
};

typedef struct {
    AudioResampler resampler;
    HostAudioFormat format;
    uint64_t seq, prev_ns, base_ns, emitted;
    unsigned prev_frames, used;
    bool started, gap;
    float block[HOST_AUDIO_BLOCK * 2];
} Pipeline;

typedef struct Worker {
    Pipeline live, record;
    uint64_t live_id, record_id;
    OpusEncoder *opus;
    AudioClipWriter clip;
    SourceBlock source;
    float in[HOST_AUDIO_SOURCE_MAX_FRAMES * 2], out[OUTPUT_FRAMES * 2];
} Worker;

static uint64_t time_for(uint64_t frames, unsigned rate) {
    return frames / rate * NS_PER_SEC + frames % rate * NS_PER_SEC / rate;
}

static bool same_format(const HostAudioFormat *a, const HostAudioFormat *b) {
    return a->rate == b->rate && a->channels == b->channels && a->layout == b->layout &&
           a->sample == b->sample && a->planar == b->planar;
}

static bool valid_pcm(const HostAudioPcm *p) {
    const HostAudioFormat *f = &p->format;
    return p->frames && p->frames <= HOST_AUDIO_SOURCE_MAX_FRAMES &&
           f->rate >= 8000 && f->rate <= 192000 && p->capture_ns < UINT64_MAX - NS_PER_SEC &&
           ((f->channels == 1 && f->layout == HOST_AUDIO_MONO) ||
            (f->channels == 2 && f->layout == HOST_AUDIO_FL_FR)) &&
           (f->sample == HOST_AUDIO_F32 || f->sample == HOST_AUDIO_S16) &&
           p->planes[0] && (!f->planar || f->channels == 1 || p->planes[1]);
}

static size_t sample_bytes(const HostAudioFormat *f) {
    return f->sample == HOST_AUDIO_F32 ? sizeof(float) : sizeof(int16_t);
}

static float clamp(float x) {
    if (!isfinite(x)) return 0;
    return x < -1 ? -1 : x > 1 ? 1 : x;
}

static void normalize(const SourceBlock *b, unsigned offset, float *stereo) {
    const HostAudioFormat *f = &b->format;
    const size_t bytes = sample_bytes(f);
    for (unsigned i = offset; i < b->frames; ++i) {
        for (unsigned c = 0; c < f->channels; ++c) {
            size_t index = f->planar ? c * b->frames + i : i * f->channels + c;
            float x;
            if (f->sample == HOST_AUDIO_F32) {
                memcpy(&x, b->bytes + index * bytes, bytes);
                x = clamp(x);
            } else {
                int16_t v;
                memcpy(&v, b->bytes + index * bytes, bytes);
                x = v / 32768.0f;
            }
            stereo[2 * (i - offset) + c] = x;
        }
        if (f->channels == 1) stereo[2 * (i - offset) + 1] = stereo[2 * (i - offset)];
    }
}

static void pipe_clear(Pipeline *p) {
    audio_resampler_clear(&p->resampler);
    *p = (Pipeline){0};
}

static const char *interruption(const Pipeline *p, const SourceBlock *b, uint64_t first) {
    if (b->gap) return "capture backend reported a PCM discontinuity";
    if (b->seq != (p->started ? p->seq + 1 : first)) return "missing PCM block";
    if (!p->started) return NULL;
    if (!same_format(&p->format, &b->format)) return "PCM format changed";
    uint64_t expected = p->prev_ns + time_for(p->prev_frames, p->format.rate);
    uint64_t delta = b->ns > expected ? b->ns - expected : expected - b->ns;
    /* Sub-sample rounding is not a missing or duplicated sample. */
    return delta > NS_PER_SEC / (2 * p->format.rate) ? "PCM timestamp discontinuity" : NULL;
}

static int convert(Worker *w, Pipeline *p, unsigned offset, const float **samples) {
    const SourceBlock *b = &w->source;
    if (!p->started) {
        if (!audio_resampler_init(&p->resampler, AUDIO_RESAMPLE_DEFAULT, b->format.rate)) return -1;
        p->started = true;
        p->format = b->format;
        p->base_ns = b->ns + time_for(offset, b->format.rate);
    }
    p->seq = b->seq;
    p->prev_ns = b->ns;
    p->prev_frames = b->frames;
    normalize(b, offset, w->in);
    return audio_resampler_run(&p->resampler, w->in, b->frames - offset,
                               w->out, OUTPUT_FRAMES, samples);
}

static unsigned fill_block(Pipeline *p, const float **samples, unsigned remaining) {
    unsigned count = HOST_AUDIO_BLOCK - p->used;
    if (count > remaining) count = remaining;
    for (unsigned i = 0; i < count * 2; ++i) p->block[p->used * 2 + i] = clamp((*samples)[i]);
    *samples += count * 2;
    p->used += count;
    return count;
}

static uint32_t demand(const HostAudio *a);
static bool usable(const HostAudio *a);

/* mu protects publication and the ring, never codec work or sink callbacks. */
static void changed(HostAudio *a) {
    if (!a->live.id && (!a->record.id || a->result != HOST_AUDIO_PENDING))
        a->head = a->count = 0;
    if (!a->record.id || a->result != HOST_AUDIO_PENDING)
        a->record_head = a->record_count = 0;
#ifdef __APPLE__
    bool wanted = usable(a) && demand(a);
    if (wanted != a->native_wanted) {
        a->native_wanted = wanted;
        if (a->native_wake) a->native_wake(a->native_data);
    }
#endif
    ++a->revision;
    if (a->source_notify) a->source_notify(a->source_data);
    pthread_cond_signal(&a->cv);
    pthread_cond_broadcast(&a->record_cv);
}

static bool usable(const HostAudio *a) {
    return a->generation && !a->revoked && !a->stopping && !atomic_load(&a->services->fenced);
}

bool host_audio_live_current(HostAudio *a, uint64_t generation, uint64_t id) {
    pthread_mutex_lock(&a->mu);
    bool ok = usable(a) && generation == a->generation && id && id == a->live.id &&
              !(atomic_load(&a->services->disarmed) & MD_FEATURE_AUDIO_LIVE);
    pthread_mutex_unlock(&a->mu);
    return ok;
}

static void live_block(HostAudio *a, Worker *w, const Live *live) {
    Pipeline *p = &w->live;
    if (!live->id || w->source.seq < live->first) return;
    if (interruption(p, &w->source, live->first)) {
        pipe_clear(p);
        p->gap = true;
        if (w->opus && opus_encoder_ctl(w->opus, OPUS_RESET_STATE) != OPUS_OK) goto error;
    }
    if (!w->opus && !(w->opus = audio_encoder_create(live->bitrate))) goto error;
    const float *samples;
    int frames = convert(w, p, 0, &samples);
    if (frames < 0) goto error;
    while (frames && host_audio_live_current(a, a->generation, live->id)) {
        frames -= (int)fill_block(p, &samples, (unsigned)frames);
        if (p->used != HOST_AUDIO_BLOCK) continue;
        HostAudioPacket packet = { .generation = a->generation, .subscription = live->id,
            .capture_ns = p->base_ns + time_for(p->emitted, HOST_AUDIO_RATE), .discontinuity = p->gap };
        int size = opus_encode_float(w->opus, p->block, HOST_AUDIO_BLOCK, packet.data, sizeof(packet.data));
        if (size < 0) goto error;
        packet.size = (size_t)size;
        if (host_audio_live_current(a, a->generation, live->id)) live->sink(live->arg, &packet);
        p->used = 0;
        p->emitted += HOST_AUDIO_BLOCK;
        p->gap = false;
    }
    return;
error:
    pthread_mutex_lock(&a->mu);
    if (a->live.id == live->id) {
        a->live = (Live){0};
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
}

static HostAudioResult record_block(Worker *w, const Record *rec, const char **reason) {
    Pipeline *p = &w->record;
    const SourceBlock *b = &w->source;
    if (b->seq < rec->first) return HOST_AUDIO_PENDING;
    /* A first callback can straddle the call, or arrive late with old PCM.
     * Do not feed that prefix into even the recording resampler's filter. */
    unsigned offset = 0;
    if (!p->started && b->ns < rec->since_ns) {
        uint64_t delta = rec->since_ns - b->ns;
        if (delta > time_for(b->frames, b->format.rate)) return HOST_AUDIO_PENDING;
        offset = (unsigned)((delta * b->format.rate + NS_PER_SEC - 1) / NS_PER_SEC);
        if (offset >= b->frames) return HOST_AUDIO_PENDING;
    }
    *reason = interruption(p, b, p->started ? rec->first : b->seq);
    if (*reason) return HOST_AUDIO_INTERRUPTED;
    if (!w->clip.clip.bytes && !audio_clip_init(&w->clip, rec->format, rec->duration_ms))
        return HOST_AUDIO_ERROR;
    const float *samples;
    int frames = convert(w, p, offset, &samples);
    if (frames < 0) return HOST_AUDIO_ERROR;
    w->clip.clip.start_ns = p->base_ns;
    while (frames) {
        frames -= (int)fill_block(p, &samples, (unsigned)frames);
        if (p->used != HOST_AUDIO_BLOCK) continue;
        if (!audio_clip_block(&w->clip, p->block)) return HOST_AUDIO_ERROR;
        if (w->clip.blocks * 20 == rec->duration_ms) return HOST_AUDIO_OK;
        p->used = 0;
    }
    return HOST_AUDIO_PENDING;
}

static void worker_reset(Worker *w, uint64_t live, uint64_t record) {
    if (live != w->live_id) {
        pipe_clear(&w->live);
        if (w->opus) opus_encoder_destroy(w->opus);
        w->opus = NULL;
        w->live_id = live;
    }
    if (record != w->record_id) {
        pipe_clear(&w->record);
        audio_clip_clear(&w->clip);
        w->record_id = record;
    }
}

static uint32_t configured_audio(const HostAudio *a) {
    return a->services->policy->enabled & (MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD);
}

static void report_source_lost(HostAudio *a) {
    if (atomic_load(&a->services->fenced)) return;
    uint32_t configured = configured_audio(a);
    if (configured & MD_FEATURE_AUDIO_RECORD)
        host_services_status_set(a->services, MD_FEATURE_AUDIO_RECORD, HOST_FEATURE_FAILED);
    if (configured & MD_FEATURE_AUDIO_LIVE)
        host_services_status_set(a->services, MD_FEATURE_AUDIO_LIVE, HOST_FEATURE_FAILED);
}

static void *worker_main(void *arg) {
    HostAudio *a = arg;
    Worker *w = a->scratch;
    uint64_t seen = 0;
    bool loss_reported = false;
    pthread_mutex_lock(&a->mu);
    while (!a->stopping) {
        while (!a->stopping && !a->count && seen == a->revision)
            pthread_cond_wait(&a->cv, &a->mu);
        if (a->stopping) break;
        seen = a->revision;
        bool report_loss = a->revoked && a->generation && !loss_reported;
        loss_reported |= report_loss;
        MdMcpContext *revoke = a->revoked ? a->mcp : NULL;
        if (revoke) a->mcp = NULL;
        Live live = a->live;
        bool have_source = a->count != 0;
        if (have_source) {
            SourceBlock *src = &a->ring[a->head];
            size_t used = src->frames * src->format.channels * sample_bytes(&src->format);
            memcpy(&w->source, src, offsetof(SourceBlock, bytes) + used);
            a->head = (a->head + 1) % RING_SLOTS;
            --a->count;
        }
#ifdef MD_AUDIO_TEST
        a->working = true;
#endif
        pthread_mutex_unlock(&a->mu);
        if (report_loss) report_source_lost(a);
        if (revoke) md_mcp_context_invalidate(revoke, MD_FEATURE_AUDIO_RECORD);
        worker_reset(w, live.id, 0);
        if (have_source && live.id) live_block(a, w, &live);

        pthread_mutex_lock(&a->mu);
        if (have_source && (demand(a) & MD_FEATURE_AUDIO_RECORD) &&
            w->source.seq >= a->record.first) {
            if (a->record_count == RING_SLOTS) {
                a->result = HOST_AUDIO_INTERRUPTED;
                changed(a);
            } else {
                unsigned tail = (a->record_head + a->record_count) % RING_SLOTS;
                size_t used = w->source.frames * w->source.format.channels *
                              sample_bytes(&w->source.format);
                memcpy(&a->record_ring[tail], &w->source, offsetof(SourceBlock, bytes) + used);
                ++a->record_count;
                pthread_cond_broadcast(&a->record_cv);
            }
        }
#ifdef MD_AUDIO_TEST
        a->working = false;
        pthread_cond_broadcast(&a->cv);
#endif
    }
    pthread_mutex_unlock(&a->mu);
    worker_reset(w, 0, 0);
    return NULL;
}

/* Recording may allocate, encode or stall without blocking capture or live.
 * Overflow fails only the recording; no consumer waits for queue space. */
static void *recorder_main(void *arg) {
    HostAudio *a = arg;
    Worker *w = a->record_scratch;
    uint64_t seen = 0;
    pthread_mutex_lock(&a->mu);
    while (!a->stopping) {
        while (!a->stopping && !a->record_count && seen == a->revision)
            pthread_cond_wait(&a->record_cv, &a->mu);
        if (a->stopping) break;
        seen = a->revision;
        Record rec = a->result == HOST_AUDIO_PENDING ? a->record : (Record){0};
        bool have_source = a->record_count != 0;
        if (have_source) {
            SourceBlock *src = &a->record_ring[a->record_head];
            size_t used = src->frames * src->format.channels * sample_bytes(&src->format);
            memcpy(&w->source, src, offsetof(SourceBlock, bytes) + used);
            a->record_head = (a->record_head + 1) % RING_SLOTS;
            --a->record_count;
        }
#ifdef MD_AUDIO_TEST
        a->recording = true;
#endif
        pthread_mutex_unlock(&a->mu);
        worker_reset(w, 0, rec.id);
        HostAudioResult result = HOST_AUDIO_PENDING;
        const char *reason = NULL;
        if (have_source && rec.id) result = record_block(w, &rec, &reason);
#ifdef MD_AUDIO_TEST
        if (result == HOST_AUDIO_OK) host_audio_test_before_record_publish();
#endif
        pthread_mutex_lock(&a->mu);
        if (result != HOST_AUDIO_PENDING && usable(a) &&
            a->record.id == rec.id && a->result == HOST_AUDIO_PENDING) {
            a->result = result;
            if (reason) {
                MD_LOG_W("audio recording source lost: %s (previous timestamp=%llu ns, frames=%u; new timestamp=%llu ns)",
                         reason, (unsigned long long)w->record.prev_ns, w->record.prev_frames,
                         (unsigned long long)w->source.ns);
            }
            if (result == HOST_AUDIO_OK) {
                a->clip = w->clip.clip;
                w->clip.clip.bytes = NULL;
            }
            changed(a);
        }
#ifdef MD_AUDIO_TEST
        a->recording = false;
        pthread_cond_broadcast(&a->cv);
#endif
    }
    pthread_mutex_unlock(&a->mu);
    worker_reset(w, 0, 0);
    return NULL;
}

static void invalidate_locked(HostAudio *a, const char *reason) {
    if (reason && !a->revoked && a->generation)
        MD_LOG_W("audio source lost: %s (generation=%llu)", reason,
                 (unsigned long long)a->generation);
    a->revoked = true;
    a->live = (Live){0};
    free(a->clip.bytes);
    a->clip = (HostAudioClip){0};
    if (a->record.id) a->result = HOST_AUDIO_INTERRUPTED;
    changed(a);
}

static void audio_invalidate(void *instance) {
    HostAudio *a = instance;
    pthread_mutex_lock(&a->mu);
    invalidate_locked(a, "capture owner invalidated the source");
    pthread_mutex_unlock(&a->mu);
}

static void audio_stop(void *instance) {
    HostAudio *a = instance;
    if (a->joined) return;
    pthread_mutex_lock(&a->mu);
    a->stopping = true;
    invalidate_locked(a, NULL); /* orderly shutdown */
    a->source_notify = NULL;
    pthread_mutex_unlock(&a->mu);
    if (a->source_destroy) a->source_destroy(a->source_data);
    pthread_join(a->worker, NULL);
    pthread_join(a->recorder, NULL);
    a->joined = true;
}

static void audio_destroy(void *instance) {
    HostAudio *a = instance;
    if (a->capture) host_capture_owner_unbind_audio(a->capture, a);
    audio_stop(a);
    pthread_cond_destroy(&a->record_cv);
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mu);
    free(a->record_scratch);
    free(a->scratch);
    free(a);
}

bool host_audio_init_slot(HostServices *s) {
    if (s->audio.instance || !s->policy->audio_source[0] ||
        !(s->policy->enabled & (MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD))) return false;
    HostAudio *a = calloc(1, sizeof(*a));
    if (!a) return false;
    a->services = s;
    a->scratch = calloc(1, sizeof(*a->scratch));
    a->record_scratch = calloc(1, sizeof(*a->record_scratch));
    if (!a->scratch || !a->record_scratch || pthread_mutex_init(&a->mu, NULL)) goto fail_alloc;
    if (pthread_cond_init(&a->cv, NULL)) goto fail_mutex;
    if (pthread_cond_init(&a->record_cv, NULL)) goto fail_cv;
    if (pthread_create(&a->worker, NULL, worker_main, a)) goto fail_record_cv;
    if (pthread_create(&a->recorder, NULL, recorder_main, a)) {
        pthread_mutex_lock(&a->mu);
        a->stopping = true;
        pthread_cond_signal(&a->cv);
        pthread_mutex_unlock(&a->mu);
        pthread_join(a->worker, NULL);
        goto fail_record_cv;
    }
    s->audio = (HostServiceSlot){ .instance = a, .invalidate = audio_invalidate,
                                  .stop = audio_stop, .destroy = audio_destroy };
    return true;
fail_record_cv:
    pthread_cond_destroy(&a->record_cv);
fail_cv:
    pthread_cond_destroy(&a->cv);
fail_mutex:
    pthread_mutex_destroy(&a->mu);
fail_alloc:
    free(a->record_scratch);
    free(a->scratch);
    free(a);
    return false;
}

HostAudio *host_audio_arm(HostServices *s, const char *endpoint, uint64_t *generation) {
    if (!s || !s->capture || !generation || !endpoint ||
        strcmp(endpoint, s->policy->audio_source) || atomic_load(&s->fenced)) return NULL;
    HostAudio *a = s->audio.instance;
    uint64_t bound;
    if (!a || !host_capture_owner_bind_audio(s->capture, a, audio_invalidate, &bound)) return NULL;
    pthread_mutex_lock(&a->mu);
    bool ready = !a->generation && !a->revoked && !a->stopping && !atomic_load(&s->fenced);
    if (ready) {
        a->generation = bound;
        a->capture = s->capture;
    }
    pthread_mutex_unlock(&a->mu);
    if (!ready) {
        host_capture_owner_unbind_audio(s->capture, a);
        return NULL;
    }
    uint32_t configured = configured_audio(a);
    if (configured & MD_FEATURE_AUDIO_RECORD) host_services_status_arm(s, MD_FEATURE_AUDIO_RECORD);
    if (configured & MD_FEATURE_AUDIO_LIVE) host_services_status_arm(s, MD_FEATURE_AUDIO_LIVE);
    /* A terminal loss can win concurrently with the arm status update. */
    pthread_mutex_lock(&a->mu);
    bool lost = a->revoked;
    pthread_mutex_unlock(&a->mu);
    if (lost) report_source_lost(a);
    *generation = bound;
    return a;
}

HostAudio *host_audio_arm_independent(HostServices *s, uint64_t *generation,
                                     void (*notify)(void *), void (*destroy)(void *), void *data) {
    HostAudio *a = s->audio.instance;
    if (!a) return NULL;
    pthread_mutex_lock(&a->mu);
    bool ready = !a->generation && !a->revoked && !a->stopping && !atomic_load(&s->fenced);
    if (ready) {
        *generation = a->generation = atomic_load(&s->generation);
        a->source_notify = notify;
        a->source_destroy = destroy;
        a->source_data = data;
    }
    pthread_mutex_unlock(&a->mu);
    if (!ready) return NULL;
    uint32_t configured = configured_audio(a);
    if (configured & MD_FEATURE_AUDIO_RECORD) host_services_status_arm(s, MD_FEATURE_AUDIO_RECORD);
    if (configured & MD_FEATURE_AUDIO_LIVE) host_services_status_arm(s, MD_FEATURE_AUDIO_LIVE);
    pthread_mutex_lock(&a->mu);
    bool lost = a->revoked;
    pthread_mutex_unlock(&a->mu);
    if (lost) report_source_lost(a);
    return a;
}

uint32_t host_audio_ready(const HostServices *s) {
    HostAudio *a = s->audio.instance;
    if (!a) return 0;
    pthread_mutex_lock(&a->mu);
    uint32_t ready = usable(a) ? configured_audio(a) & ~atomic_load(&s->disarmed) : 0;
    pthread_mutex_unlock(&a->mu);
    return ready;
}

void host_audio_attach_mcp(HostAudio *a, MdMcpContext *ctx) {
    pthread_mutex_lock(&a->mu);
    a->mcp = ctx;
    changed(a);
    pthread_mutex_unlock(&a->mu);
}

static uint32_t demand(const HostAudio *a) {
    uint32_t bits = (a->live.id ? MD_FEATURE_AUDIO_LIVE : 0) |
                    (a->record.id && a->result == HOST_AUDIO_PENDING ? MD_FEATURE_AUDIO_RECORD : 0);
    return bits & ~atomic_load(&a->services->disarmed);
}

uint32_t host_audio_demand(HostAudio *a, uint64_t generation) {
    pthread_mutex_lock(&a->mu);
    uint32_t bits = usable(a) && generation == a->generation ? demand(a) : 0;
    pthread_mutex_unlock(&a->mu);
    return bits;
}

bool host_audio_push(HostAudio *a, uint64_t generation, const HostAudioPcm *pcm) {
    pthread_mutex_lock(&a->mu);
    bool accepted = false;
    if (!usable(a) || generation != a->generation || !demand(a)) goto out;
    uint64_t seq = ++a->next_seq;
    if (!pcm || !valid_pcm(pcm)) {
        if (demand(a) & MD_FEATURE_AUDIO_RECORD) {
            MD_LOG_W("audio recording source lost: invalid PCM block");
            a->result = HOST_AUDIO_INTERRUPTED;
        }
        changed(a);
        goto out;
    }
    if (a->count == RING_SLOTS) {
        if ((demand(a) & MD_FEATURE_AUDIO_RECORD) && a->ring[a->head].seq >= a->record.first) {
            MD_LOG_W("audio recording source lost: PCM ingress ring overrun");
            a->result = HOST_AUDIO_INTERRUPTED;
        }
        a->head = (a->head + 1) % RING_SLOTS;
        --a->count;
        changed(a);
        if (!demand(a)) goto out;
    }
    SourceBlock *b = &a->ring[(a->head + a->count) % RING_SLOTS];
    b->format = pcm->format;
    b->seq = seq;
    b->ns = pcm->capture_ns;
    b->frames = pcm->frames;
    b->gap = pcm->discontinuity;
    size_t bytes = b->frames * sample_bytes(&b->format);
    if (!b->format.planar) bytes *= b->format.channels;
    memcpy(b->bytes, pcm->planes[0], bytes);
    if (b->format.planar && b->format.channels == 2) memcpy(b->bytes + bytes, pcm->planes[1], bytes);
    ++a->count;
    pthread_cond_signal(&a->cv);
    accepted = true;
out:
    pthread_mutex_unlock(&a->mu);
    return accepted;
}

void host_audio_source_lost(HostAudio *a, uint64_t generation) {
    pthread_mutex_lock(&a->mu);
    if (generation == a->generation) invalidate_locked(a, "capture backend ended the source");
    pthread_mutex_unlock(&a->mu);
}

static bool authorized(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                       uint32_t feature) {
    return (grants & a->services->policy->enabled & feature & ~atomic_load(&a->services->disarmed)) &&
           host_services_same_owner(a->services, owner, owner);
}

HostAudioResult host_audio_live_begin(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                                      unsigned bitrate, HostAudioLiveSink sink, void *arg, uint64_t *id) {
    if (!id || !sink || (bitrate && (bitrate < 6000 || bitrate > 510000))) return HOST_AUDIO_INVALID;
    pthread_mutex_lock(&a->mu);
    HostAudioResult result = HOST_AUDIO_DENIED;
    if (owner && owner->kind == HOST_OWNER_VIEWER && authorized(a, owner, grants, MD_FEATURE_AUDIO_LIVE)) {
        result = !usable(a) ? HOST_AUDIO_UNAVAILABLE : a->live.id ? HOST_AUDIO_BUSY : HOST_AUDIO_OK;
        if (result == HOST_AUDIO_OK) {
            *id = ++a->next_id;
            a->live = (Live){ .id = *id, .first = a->next_seq + 1, .owner = *owner,
                              .bitrate = bitrate ? bitrate : 96000, .sink = sink, .arg = arg };
            changed(a);
        }
    }
    pthread_mutex_unlock(&a->mu);
    return result;
}

HostAudioResult host_audio_record_begin(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                                        HostAudioClipFormat format, unsigned duration_ms, uint64_t *id) {
    return host_audio_record_begin_guarded(a, owner, grants, format, duration_ms, id, NULL, NULL);
}

HostAudioResult host_audio_record_begin_guarded(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                                                 HostAudioClipFormat format, unsigned duration_ms, uint64_t *id,
                                                 bool (*permit)(const void *), const void *arg) {
    if (!id || duration_ms < 100 || duration_ms > 10000 ||
        (format != HOST_AUDIO_WAV && format != HOST_AUDIO_OGG_OPUS)) return HOST_AUDIO_INVALID;
    pthread_mutex_lock(&a->mu);
    HostAudioResult result = HOST_AUDIO_DENIED;
    if (owner && owner->kind != HOST_OWNER_VIEWER && authorized(a, owner, grants, MD_FEATURE_AUDIO_RECORD)) {
        result = !usable(a) ? HOST_AUDIO_UNAVAILABLE : a->record.id ? HOST_AUDIO_BUSY : HOST_AUDIO_OK;
        if (result == HOST_AUDIO_OK && permit && !permit(arg)) result = HOST_AUDIO_DENIED;
        if (result == HOST_AUDIO_OK) {
#ifdef MD_AUDIO_TEST
            ++a->record_starts;
#endif
            *id = ++a->next_id;
            a->record = (Record){ .id = *id, .first = a->next_seq + 1, .since_ns = record_clock_ns(),
                                  .owner = *owner, .format = format,
                                  .duration_ms = (duration_ms + 19) / 20 * 20 };
            a->result = HOST_AUDIO_PENDING;
            changed(a);
        }
    }
    pthread_mutex_unlock(&a->mu);
    return result;
}

static HostAudioResult record_collect(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                                      uint64_t id, HostAudioClip *out, bool wait) {
    if (!out) return HOST_AUDIO_INVALID;
    pthread_mutex_lock(&a->mu);
    HostAudioResult result = HOST_AUDIO_DENIED;
    while (owner && id && id == a->record.id && authorized(a, owner, grants, MD_FEATURE_AUDIO_RECORD) &&
           host_services_same_owner(a->services, owner, &a->record.owner)) {
        result = a->result;
        if (result == HOST_AUDIO_PENDING && wait) {
            pthread_cond_wait(&a->record_cv, &a->mu);
            result = HOST_AUDIO_DENIED;
            continue;
        }
        if (result != HOST_AUDIO_PENDING) {
            if (result == HOST_AUDIO_OK) *out = a->clip;
            a->clip = (HostAudioClip){0};
            a->record = (Record){0};
            changed(a);
        }
        break;
    }
    pthread_mutex_unlock(&a->mu);
    return result;
}

HostAudioResult host_audio_record_take(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                                       uint64_t id, HostAudioClip *out) {
    return record_collect(a, owner, grants, id, out, false);
}

HostAudioResult host_audio_record_wait(HostAudio *a, const HostOperationOwner *owner, uint32_t grants,
                                       uint64_t id, HostAudioClip *out) {
    return record_collect(a, owner, grants, id, out, true);
}

void host_audio_cancel(HostAudio *a, const HostOperationOwner *owner, uint64_t id) {
    if (!owner || !id) return;
    pthread_mutex_lock(&a->mu);
    if (id == a->live.id && host_services_same_owner(a->services, owner, &a->live.owner)) {
        a->live = (Live){0};
        changed(a);
    }
    if (id == a->record.id && host_services_same_owner(a->services, owner, &a->record.owner)) {
        a->record = (Record){0};
        free(a->clip.bytes);
        a->clip = (HostAudioClip){0};
        changed(a);
    }
    pthread_mutex_unlock(&a->mu);
}

#ifdef MD_AUDIO_TEST
unsigned host_audio_test_record_starts(HostAudio *a) {
    pthread_mutex_lock(&a->mu);
    unsigned starts = a->record_starts;
    pthread_mutex_unlock(&a->mu);
    return starts;
}

/* Synthetic tests only: wait for operation admission, without polling. */
void host_audio_test_wait_record(HostAudio *a) {
    pthread_mutex_lock(&a->mu);
    while (usable(a) && !(demand(a) & MD_FEATURE_AUDIO_RECORD))
        pthread_cond_wait(&a->record_cv, &a->mu);
    pthread_mutex_unlock(&a->mu);
}

/* Synthetic tests only: wait until all pushed input has been processed. */
void host_audio_test_drain(HostAudio *a) {
    pthread_mutex_lock(&a->mu);
    while (a->working || a->count || a->recording || a->record_count) pthread_cond_wait(&a->cv, &a->mu);
    pthread_mutex_unlock(&a->mu);
}
#endif

#ifdef __APPLE__
#include "capture_sck_audio.h"

static void sck_watch(void *data, void (*wake)(void *), void *arg) {
    HostAudio *a = data;
    pthread_mutex_lock(&a->mu);
    a->native_wake = wake;
    a->native_data = arg;
    if (wake && usable(a) && demand(a)) wake(arg);
    pthread_mutex_unlock(&a->mu);
}

static uint64_t sck_generation(HostAudio *a) {
    pthread_mutex_lock(&a->mu);
    uint64_t generation = a->generation;
    pthread_mutex_unlock(&a->mu);
    return generation;
}

static bool sck_demand(void *data) {
    return host_audio_demand(data, sck_generation(data)) != 0;
}

static void sck_pcm(void *data, unsigned rate, unsigned channels, bool planar,
                    const float *const planes[2], unsigned frames, uint64_t ns) {
    HostAudio *a = data;
    uint64_t generation = sck_generation(a);
    if (!planes) {
        host_audio_push(a, generation, NULL);
        return;
    }
    for (unsigned offset = 0; offset < frames;) {
        unsigned n = frames - offset;
        if (n > HOST_AUDIO_SOURCE_MAX_FRAMES) n = HOST_AUDIO_SOURCE_MAX_FRAMES;
        HostAudioPcm pcm = {
            .format = { rate, channels, channels == 1 ? HOST_AUDIO_MONO : HOST_AUDIO_FL_FR,
                        HOST_AUDIO_F32, planar },
            .planes = { planes[0] + offset * (planar ? 1 : channels),
                        planar && channels == 2 ? planes[1] + offset : NULL },
            .frames = n, .capture_ns = ns + (uint64_t)offset * 1000000000ULL / rate,
        };
        if (!host_audio_push(a, generation, &pcm)) break;
        offset += n;
    }
}

static void sck_lost(void *data) {
    host_audio_source_lost(data, sck_generation(data));
}

bool host_audio_prepare_sck(HostServices *s, MdSckAudioSource *source) {
    /* Live viewer audio and agent clips share the one SCStream audio output. */
    const uint32_t features = s->policy->enabled & (MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD);
    if (!features || !s->audio.instance || strcmp(s->policy->audio_source, "system")) return false;
    if (__builtin_available(macOS 13.0, *)) {
        if (md_sck_audio_available()) {
            *source = (MdSckAudioSource){ s->audio.instance, sck_watch, sck_demand, sck_pcm, sck_lost };
            return true;
        }
        for (uint32_t bit = MD_FEATURE_AUDIO_LIVE; bit <= MD_FEATURE_AUDIO_RECORD; bit <<= 1)
            if (features & bit) host_services_status_set(s, bit, HOST_FEATURE_NEEDS_INTERACTION);
    }
    return false;
}
#endif
