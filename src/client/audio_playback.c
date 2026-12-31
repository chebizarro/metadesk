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
/* Plan §live: a 60 ms target and a 120 ms ceiling including the SDL queue.
 * The ring holds 80 ms ahead of playout and the pump queues at most two
 * blocks to SDL. */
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
    SDL_AudioStream *convert;
    SDL_AudioSpec format;
    Block ring[RING];
    uint64_t position, stamp, due, played, end;
    unsigned misses, revision;
    bool audio_init;
    float volume;
};

MdAudioPlayback *md_audio_playback_create(bool device) {
    MdAudioPlayback *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->volume = 1.f;
    a->decoder = opus_decoder_create(48000, 2, NULL);
    if (!a->decoder) goto fail;
    if (device) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) goto fail;
        a->audio_init = true;
        SDL_AudioSpec want = {.freq = 48000, .format = AUDIO_F32SYS, .channels = 2,
                              .samples = 512};
        a->device = SDL_OpenAudioDevice(NULL, 0, &want, &a->format, SDL_AUDIO_ALLOW_ANY_CHANGE);
        if (!a->device) goto fail;
        if (a->format.freq != want.freq || a->format.channels != want.channels ||
            a->format.format != want.format) {
            a->convert = SDL_NewAudioStream(want.format, want.channels, want.freq,
                a->format.format, a->format.channels, a->format.freq);
            if (!a->convert) goto fail;
        }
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
    if (a->convert) SDL_FreeAudioStream(a->convert);
    if (a->audio_init) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    if (a->decoder) opus_decoder_destroy(a->decoder);
    free(a);
}

void md_audio_playback_volume(MdAudioPlayback *a, float volume) {
    if (a && volume >= 0.f && volume <= 1.f) a->volume = volume;
}

unsigned md_audio_playback_revision(const MdAudioPlayback *a) {
    return a ? a->revision : 0;
}

static void reset_playback(MdAudioPlayback *a) {
    memset(a->ring, 0, sizeof(a->ring));
    a->due = a->played = a->end = 0;
    a->misses = 0;
    ++a->revision;
    opus_decoder_ctl(a->decoder, OPUS_RESET_STATE);
    if (a->device) SDL_ClearQueuedAudio(a->device);
    if (a->convert) SDL_AudioStreamClear(a->convert);
}

/* Play forward over the oldest n buffered blocks: the next due slot plays
 * newer audio, so latency falls by n blocks without a rebuffer. */
static void skip_blocks(MdAudioPlayback *a, uint64_t n) {
    for (uint64_t i = 0; i < n && i < RING; ++i) a->ring[(a->position + i) % RING].size = 0;
    a->position += n;
    a->stamp += n * BLOCK;
}

bool md_audio_playback_push(MdAudioPlayback *a, uint64_t pos, uint64_t stamp,
    bool reset, const uint8_t *data, size_t size, uint64_t now) {
    if (!a || !stamp || stamp >= MD_FEATURE_AUDIO_RESET || !size ||
        size > MD_FEATURE_OPUS_MAX || opus_packet_get_nb_samples(data, (opus_int32)size, 48000) != MD_AUDIO_SAMPLES)
        return false;
    if (!reset && a->due && pos < a->position) return true; /* late */
    if (a->due && !reset) {
        /* Reanchor only if the timeline jumped or playout stalled. */
        uint64_t gap = pos - a->position;
        uint64_t expected = a->stamp + gap * BLOCK;
        reset = gap >= UINT64_MAX / BLOCK || now >= a->due + JITTER ||
                (expected > stamp ? expected - stamp : stamp - expected) > 5 * MS;
        /* Early past the ceiling (a late anchor, a faster path or a slow
         * device): shed the oldest audio and keep the newest. */
        if (!reset && gap >= RING) skip_blocks(a, gap - RING + 1);
    }
    if (reset || !a->due) {
        reset_playback(a);
        a->position = pos;
        a->stamp = stamp;
        a->due = now + JITTER;
    }
    Block *b = &a->ring[pos % RING];
    *b = (Block){.position = pos, .stamp = stamp, .size = size};
    memcpy(b->data, data, size);
    return true;
}

uint64_t md_audio_playback_pull(MdAudioPlayback *a, uint64_t now, float *pcm, bool *plc) {
    if (!a || !a->due || now < a->due) return 0;
    if (now - a->due >= JITTER) {
        reset_playback(a);
        return 0;
    }
    Block *b = &a->ring[a->position % RING];
    bool found = b->size && b->position == a->position;
    *plc = !found;
    if (md_perf_enabled && !found) md_perf_record(MD_PERF_audio_missing_block, 0);
    if (found) a->misses = 0;
    else if (++a->misses > 3) {
        reset_playback(a);
        memset(pcm, 0, MD_AUDIO_SAMPLES * 2 * sizeof(*pcm));
        return 0;
    }
    int n = opus_decode_float(a->decoder, found ? b->data : NULL,
        found ? (opus_int32)b->size : 0, pcm, MD_AUDIO_SAMPLES, 0);
    if (n != MD_AUDIO_SAMPLES) {
        reset_playback(a);
        return 0;
    }
    if (found) {
        a->stamp = b->stamp;
        b->size = 0;
    }
    for (unsigned i = 0; i < MD_AUDIO_SAMPLES * 2; ++i) pcm[i] *= a->volume;
    a->played = a->stamp;
    a->end = a->played + BLOCK;
    a->stamp += BLOCK;
    ++a->position;
    a->due += BLOCK;
    return a->played;
}

static uint64_t queued_ns(const MdAudioPlayback *a) {
    unsigned bytes_per_frame = (SDL_AUDIO_BITSIZE(a->format.format)/8) * a->format.channels;
    return (uint64_t)SDL_GetQueuedAudioSize(a->device) * UINT64_C(1000000000) /
           (bytes_per_frame * (uint64_t)a->format.freq);
}

static uint64_t period_ns(const MdAudioPlayback *a) {
    return (uint64_t)a->format.samples * UINT64_C(1000000000) / a->format.freq;
}

bool md_audio_playback_pump(MdAudioPlayback *a, uint64_t now) {
    if (!a || !a->device) return true;
    /* The device's clock paces playout, not ours: a device still busy with
     * queued audio is slow, not late, and one about to run dry is fast.
     * Either way the jitter buffer absorbs the drift (catch-up or PLC). */
    uint64_t queued = queued_ns(a);
    if (queued > BLOCK) {
        if (a->due && now > a->due) a->due = now;
        return true;
    }
    if (a->played && a->due > now && queued < period_ns(a)) a->due = now;
    if (SDL_GetAudioDeviceStatus(a->device) != SDL_AUDIO_PLAYING) return false;
    float pcm[MD_AUDIO_SAMPLES * 2];
    bool plc;
    uint64_t stamp = md_audio_playback_pull(a, now, pcm, &plc);
    if (!stamp) return true;
    if (md_perf_enabled && !plc) {
        uint64_t estimated_play = md_capture_clock_ns() + queued + period_ns(a);
        MD_PERF_SINCE(audio_playout_estimate, stamp, estimated_play);
    }
    if (!a->convert) return SDL_QueueAudio(a->device, pcm, sizeof(pcm)) == 0;
    if (SDL_AudioStreamPut(a->convert, pcm, sizeof(pcm))) return false;
    uint8_t converted[8192];
    int n;
    while ((n = SDL_AudioStreamGet(a->convert, converted, sizeof(converted))) > 0)
        if (SDL_QueueAudio(a->device, converted, (uint32_t)n)) return false;
    return n == 0;
}

uint64_t md_audio_playback_clock(const MdAudioPlayback *a, uint64_t now) {
    if (!a || !a->played || !a->due || now >= a->due + BLOCK) return 0;
    if (!a->device) return a->played;
    uint64_t remaining = queued_ns(a);
    uint64_t period = period_ns(a);
    /* SDL reports software queue depth, not the device's audible cursor. */
    return a->end > remaining + period ? a->end - remaining - period : 0;
}

MdAudioVideo md_audio_video_schedule(uint64_t audio, uint64_t video, uint64_t age) {
    if (!audio || !video) return MD_AUDIO_VIDEO_SHOW;
    if (audio > video && audio - video > 100 * MS) return MD_AUDIO_VIDEO_DROP;
    if (video > audio && age < JITTER) return MD_AUDIO_VIDEO_HOLD;
    return MD_AUDIO_VIDEO_SHOW;
}
