#include "audio_playback.h"
#include "perf.h"
#include "capture.h"
#include "feature_wire.h"

#include <SDL.h>
#include <opus.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK MD_AUDIO_BLOCK_NS
#define JITTER (3 * BLOCK)
#define MS UINT64_C(1000000)
/* Four encoded slots, including the next block to decode. */
#define RING 4u
_Static_assert(MD_AUDIO_CREDIT <= MD_FEATURE_AUDIO_WINDOW, "credit within the wire's audio window");

typedef struct {
    uint64_t position, stamp;
    size_t size;
    uint8_t data[MD_FEATURE_OPUS_MAX];
} Block;

struct MdAudioPlayback {
    OpusDecoder *decoder;
    SDL_AudioDeviceID device;
    SDL_mutex *mu;
    SDL_AudioSpec format;
    Block ring[RING];
    uint64_t position, stamp, due, played, cursor, cursor_at;
    bool primed;
    /* Callback-owned decoder and fractional PCM cursor. */
    unsigned decoded_revision;
    uint64_t decoded_stamp;
    float pcm[MD_AUDIO_SAMPLES * 2], previous[2];
    double phase, step, drift;
    unsigned misses, revision;
    MdAudioResetReason reset_reason;
    bool audio_init;
    float volume;
#ifdef MD_AUDIO_CALLBACK_FIXTURE
    uint64_t fixture_now;
    unsigned fixture_missing, fixture_skipped, fixture_written;
#endif
};

static void SDLCALL playback_callback(void *arg, Uint8 *out, int len);

static void lock(const MdAudioPlayback *a) { if (a->mu) SDL_LockMutex(a->mu); }
static void unlock(const MdAudioPlayback *a) { if (a->mu) SDL_UnlockMutex(a->mu); }

static uint64_t period_ns(const MdAudioPlayback *a) {
    return (uint64_t)a->format.samples * UINT64_C(1000000000) / a->format.freq;
}

MdAudioPlayback *md_audio_playback_create(bool device) {
    MdAudioPlayback *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->volume = 1.f;
    a->decoder = opus_decoder_create(48000, 2, NULL);
    if (!a->decoder) goto fail;
    if (device) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) goto fail;
        a->audio_init = true;
        a->mu = SDL_CreateMutex();
        if (!a->mu) goto fail;
        SDL_AudioSpec want = {.freq = 48000, .format = AUDIO_F32SYS, .channels = 2,
                              .samples = 512, .callback = playback_callback, .userdata = a};
        /* SDL handles native format conversion outside our callback if needed. */
        a->device = SDL_OpenAudioDevice(NULL, 0, &want, &a->format, 0);
        if (!a->device) goto fail;
        a->phase = MD_AUDIO_SAMPLES;
        SDL_PauseAudioDevice(a->device, 0);
    }
    return a;
fail:
    md_audio_playback_destroy(a);
    return NULL;
}

void md_audio_playback_destroy(MdAudioPlayback *a) {
    if (!a) return;
    if (a->device) SDL_CloseAudioDevice(a->device);
    if (a->mu) SDL_DestroyMutex(a->mu);
    if (a->audio_init) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    if (a->decoder) opus_decoder_destroy(a->decoder);
    free(a);
}

void md_audio_playback_volume(MdAudioPlayback *a, float volume) {
    if (!a || !(volume >= 0.f && volume <= 1.f)) return;
    lock(a);
    a->volume = volume;
    unlock(a);
}

unsigned md_audio_playback_revision_reason(const MdAudioPlayback *a, MdAudioResetReason *reason) {
    if (!a) return 0;
    lock(a);
    unsigned revision = a->revision;
    if (reason) *reason = a->reset_reason;
    unlock(a);
    return revision;
}

unsigned md_audio_playback_revision(const MdAudioPlayback *a) {
    return md_audio_playback_revision_reason(a, NULL);
}

static bool callback_driven(const MdAudioPlayback *a) {
#ifdef MD_AUDIO_CALLBACK_FIXTURE
    if (a->fixture_now) return true;
#endif
    return a->device != 0;
}

static void reset_playback(MdAudioPlayback *a, MdAudioResetReason reason) {
    memset(a->ring, 0, sizeof(a->ring));
    a->due = a->played = a->cursor = 0;
    a->primed = false;
    a->misses = 0;
    ++a->revision;
    a->reset_reason = reason;
    if (!callback_driven(a)) opus_decoder_ctl(a->decoder, OPUS_RESET_STATE);
}

/* Hard overflow recovery only: reclaim slots before a burst would overwrite
 * unread audio. Ordinary device skew is handled by fractional rate matching. */
static void skip_blocks(MdAudioPlayback *a, uint64_t n) {
    for (uint64_t i = 0; i < n && i < RING; ++i) a->ring[(a->position + i) % RING].size = 0;
#ifdef MD_AUDIO_CALLBACK_FIXTURE
    a->fixture_skipped += (unsigned)n;
#endif
    a->position += n;
    a->stamp += n * BLOCK;
}

bool md_audio_playback_push(MdAudioPlayback *a, uint64_t pos, uint64_t stamp,
    bool reset, const uint8_t *data, size_t size, uint64_t now) {
    if (!a || !stamp || stamp >= MD_FEATURE_AUDIO_RESET || !size ||
        size > MD_FEATURE_OPUS_MAX || opus_packet_get_nb_samples(data, (opus_int32)size, 48000) != MD_AUDIO_SAMPLES)
        return false;
    lock(a);
    if (!reset && a->due && pos < a->position) {
        unlock(a);
        return true; /* late */
    }
    MdAudioResetReason reason = reset ? MD_AUDIO_RESET_SOURCE : MD_AUDIO_RESET_ANCHOR;
    if (a->due && !reset) {
        /* Reanchor only if the timeline jumped or playout stalled. */
        uint64_t gap = pos - a->position;
        uint64_t expected = a->stamp + gap * BLOCK;
        bool deadline = !callback_driven(a) && now >= a->due + JITTER;
        reset = gap >= UINT64_MAX / BLOCK || deadline ||
                (expected > stamp ? expected - stamp : stamp - expected) > 5 * MS;
        if (reset) reason = deadline ? MD_AUDIO_RESET_DEADLINE : MD_AUDIO_RESET_TIMELINE;
        /* Early past the ceiling (a late anchor, a faster path or a slow
         * device): shed the oldest audio and keep the newest. */
        if (!reset && gap >= RING) skip_blocks(a, gap - RING + 1);
    }
    if (reset || !a->due) {
        reset_playback(a, reason);
        a->position = pos;
        a->stamp = stamp;
        a->due = now + JITTER;
    }
    Block *b = &a->ring[pos % RING];
    *b = (Block){.position = pos, .stamp = stamp, .size = size};
    memcpy(b->data, data, size);
    unlock(a);
    return true;
}

uint64_t md_audio_playback_pull(MdAudioPlayback *a, uint64_t now, float *pcm, bool *plc) {
    if (!a || a->device || !a->due || now < a->due) return 0;
    if (now - a->due >= JITTER) {
        reset_playback(a, MD_AUDIO_RESET_DEADLINE);
        return 0;
    }
    Block *b = &a->ring[a->position % RING];
    bool found = b->size && b->position == a->position;
    *plc = !found;
    if (md_perf_enabled && !found) md_perf_record(MD_PERF_audio_missing_block, 0);
    if (found) a->misses = 0;
    else if (++a->misses > 3) {
        reset_playback(a, MD_AUDIO_RESET_MISSING);
        memset(pcm, 0, MD_AUDIO_SAMPLES * 2 * sizeof(*pcm));
        return 0;
    }
    int n = opus_decode_float(a->decoder, found ? b->data : NULL,
        found ? (opus_int32)b->size : 0, pcm, MD_AUDIO_SAMPLES, 0);
    if (n != MD_AUDIO_SAMPLES) {
        reset_playback(a, MD_AUDIO_RESET_DECODE);
        return 0;
    }
    if (found) {
        a->stamp = b->stamp;
        b->size = 0;
    }
    for (unsigned i = 0; i < MD_AUDIO_SAMPLES * 2; ++i) pcm[i] *= a->volume;
    a->played = a->stamp;
    a->stamp += BLOCK;
    ++a->position;
    a->due += BLOCK;
    return a->played;
}

/* Decode outside the ring lock. A concurrent reset invalidates the result
 * via revision; only the callback ever touches the device's decoder. */
static bool next_pcm(MdAudioPlayback *a, uint64_t play_at, unsigned revision) {
    lock(a);
    if (a->revision != revision || !a->due || (!a->primed && play_at < a->due)) {
        unlock(a);
        return false;
    }
    Block *slot = &a->ring[a->position % RING];
    bool found = slot->size && slot->position == a->position;
    Block b = {.stamp = a->stamp};
    if (found) {
        b = *slot;
        slot->size = 0;
        a->misses = 0;
    } else {
#ifdef MD_AUDIO_CALLBACK_FIXTURE
        ++a->fixture_missing;
#endif
        if (md_perf_enabled) md_perf_record(MD_PERF_audio_missing_block, 0);
        if (++a->misses > 3) {
            reset_playback(a, MD_AUDIO_RESET_MISSING);
            unlock(a);
            return false;
        }
    }
    unsigned buffered = 0;
    for (unsigned i = 0; i < RING; ++i) buffered += a->ring[i].size != 0;
    a->primed = true;
    a->stamp = b.stamp + BLOCK;
    ++a->position;
    unlock(a);

    int n = opus_decode_float(a->decoder, found ? b.data : NULL,
        (opus_int32)b.size, a->pcm, MD_AUDIO_SAMPLES, 0);
    if (n != MD_AUDIO_SAMPLES) {
        lock(a);
        if (a->revision == revision) reset_playback(a, MD_AUDIO_RESET_DECODE);
        unlock(a);
        return false;
    }
    /* Integrate sustained occupancy error so a constant clock skew does
     * not require the queue to sit at an edge. Ignore PLC in the estimator:
     * a packet gap is not evidence of a different device clock. */
    double error = (double)buffered - 1.5;
    if (found) {
        a->drift += error * 0.00015;
        if (a->drift > 0.008) a->drift = 0.008;
        if (a->drift < -0.008) a->drift = -0.008;
    }
    double correction = a->drift + error * 0.0025;
    if (correction > 0.01) correction = 0.01;
    if (correction < -0.01) correction = -0.01;
    a->step += (1.0 + correction - a->step) * 0.125;
    a->decoded_stamp = b.stamp;
    if (md_perf_enabled && found) {
        uint64_t now = md_monotonic_ns();
        uint64_t estimated = md_capture_clock_ns() + (play_at > now ? play_at - now : 0);
        MD_PERF_SINCE(audio_playout_estimate, b.stamp, estimated);
    }
    return true;
}

static void SDLCALL playback_callback(void *arg, Uint8 *out, int len) {
    MdAudioPlayback *a = arg;
    /* Compare the startup deadline to estimated output time, not callback
     * time: the device period is part of the target, not an extra queue. */
    uint64_t now = md_monotonic_ns();
#ifdef MD_AUDIO_CALLBACK_FIXTURE
    if (a->fixture_now) now = a->fixture_now;
    a->fixture_written = 0;
#endif
    uint64_t play_at = now + period_ns(a);
    lock(a);
    unsigned revision = a->revision;
    float volume = a->volume;
    unlock(a);
    if (a->decoded_revision != revision) {
        opus_decoder_ctl(a->decoder, OPUS_RESET_STATE);
        a->decoded_revision = revision;
        a->phase = MD_AUDIO_SAMPLES;
        a->step = 1.0;
        a->drift = 0.0;
        a->previous[0] = a->previous[1] = 0;
    }
    memset(out, 0, (size_t)len);
    float *samples = (float *)out;
    uint64_t first = 0;
    for (unsigned i = 0; i < (unsigned)len / (2 * sizeof(float)); ++i) {
        if (a->phase >= MD_AUDIO_SAMPLES) {
            if (!next_pcm(a, play_at + i * UINT64_C(1000000000) / 48000, revision)) break;
            a->phase -= MD_AUDIO_SAMPLES;
        }
        if (!i) first = a->decoded_stamp + (uint64_t)(a->phase * 1e9 / 48000);
        unsigned frame = (unsigned)a->phase;
        float fraction = (float)(a->phase - frame);
        for (unsigned c = 0; c < 2; ++c) {
            float before = frame ? a->pcm[(frame - 1) * 2 + c] : a->previous[c];
            samples[i * 2 + c] = volume * (before + fraction * (a->pcm[frame * 2 + c] - before));
        }
#ifdef MD_AUDIO_CALLBACK_FIXTURE
        ++a->fixture_written;
#endif
        a->phase += a->step;
        if (a->phase >= MD_AUDIO_SAMPLES) {
            a->previous[0] = a->pcm[(MD_AUDIO_SAMPLES - 1) * 2];
            a->previous[1] = a->pcm[(MD_AUDIO_SAMPLES - 1) * 2 + 1];
        }
    }
    lock(a);
    if (a->revision == revision) {
        a->cursor = first;
        a->cursor_at = play_at;
    } else {
        memset(out, 0, (size_t)len);
    }
    unlock(a);
}

#ifdef MD_AUDIO_CALLBACK_FIXTURE
unsigned md_audio_playback_fixture_tick(MdAudioPlayback *a, uint64_t now,
    float *out, unsigned *missing, unsigned *skipped) {
    a->format.freq = 48000;
    a->format.samples = MD_AUDIO_FIXTURE_FRAMES;
    if (!a->fixture_now) a->phase = MD_AUDIO_SAMPLES;
    a->fixture_now = now;
    playback_callback(a, (Uint8 *)out, MD_AUDIO_FIXTURE_FRAMES * 2 * sizeof(*out));
    *missing = a->fixture_missing;
    *skipped = a->fixture_skipped;
    return a->fixture_written;
}
#endif

bool md_audio_playback_pump(MdAudioPlayback *a, uint64_t now) {
    (void)now;
    return !a || !a->device || SDL_GetAudioDeviceStatus(a->device) == SDL_AUDIO_PLAYING;
}

uint64_t md_audio_playback_clock(const MdAudioPlayback *a, uint64_t now) {
    if (!a) return 0;
    if (!a->device) return a->played && a->due && now < a->due + BLOCK ? a->played : 0;
    lock(a);
    uint64_t cursor = a->cursor;
    if (cursor && now >= a->cursor_at) {
        uint64_t elapsed = now - a->cursor_at;
        cursor = elapsed < 2 * period_ns(a) ? cursor + elapsed : 0;
    } else if (cursor) {
        uint64_t lead = a->cursor_at - now;
        cursor = cursor > lead ? cursor - lead : 0;
    }
    unlock(a);
    return cursor;
}

MdAudioVideo md_audio_video_schedule(uint64_t audio, uint64_t video, uint64_t age) {
    if (!audio || !video) return MD_AUDIO_VIDEO_SHOW;
    /* Budget against 100 ms at presentation, not at decode. The audio
     * cursor estimates the device playhead, and a selected frame can
     * still wait for the next present. Leave 25 ms for those two gaps. */
    if (audio > video && audio - video > 75 * MS) return MD_AUDIO_VIDEO_DROP;
    if (video > audio && age < JITTER) return MD_AUDIO_VIDEO_HOLD;
    return MD_AUDIO_VIDEO_SHOW;
}
