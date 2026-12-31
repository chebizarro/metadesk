#ifndef MD_AUDIO_PLAYBACK_H
#define MD_AUDIO_PLAYBACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MD_AUDIO_BLOCK_NS UINT64_C(20000000)
#define MD_AUDIO_SAMPLES 960
/* Blocks the viewer lets the host have in flight past the last one received:
 * the wire's audio window (MD_FEATURE_AUDIO_WINDOW), so a 160 ms congestion
 * stall delays audio instead of starving the host into dropping blocks. */
#define MD_AUDIO_CREDIT 8

typedef struct MdAudioPlayback MdAudioPlayback;
typedef enum { MD_AUDIO_VIDEO_SHOW, MD_AUDIO_VIDEO_HOLD, MD_AUDIO_VIDEO_DROP } MdAudioVideo;

/* NULL device is the deterministic sink: caller supplies block deadlines. */
MdAudioPlayback *md_audio_playback_create(bool device);
void md_audio_playback_destroy(MdAudioPlayback *);
void md_audio_playback_volume(MdAudioPlayback *, float volume);
typedef enum {
    MD_AUDIO_RESET_ANCHOR,
    MD_AUDIO_RESET_SOURCE,
    MD_AUDIO_RESET_TIMELINE,
    MD_AUDIO_RESET_DEADLINE,
    MD_AUDIO_RESET_MISSING,
    MD_AUDIO_RESET_DECODE,
} MdAudioResetReason;
unsigned md_audio_playback_revision(const MdAudioPlayback *);
unsigned md_audio_playback_revision_reason(const MdAudioPlayback *, MdAudioResetReason *);
bool md_audio_playback_push(MdAudioPlayback *, uint64_t position, uint64_t capture_ns,
    bool reset, const uint8_t *, size_t, uint64_t now_ns);
/* Decode one due block (or PLC). Returns its host capture time, or zero. */
uint64_t md_audio_playback_pull(MdAudioPlayback *, uint64_t now_ns, float *pcm, bool *plc);
bool md_audio_playback_pump(MdAudioPlayback *, uint64_t now_ns);
uint64_t md_audio_playback_clock(const MdAudioPlayback *, uint64_t now_ns);
MdAudioVideo md_audio_video_schedule(uint64_t audio_ns, uint64_t video_ns,
                                   uint64_t age_ns);
#ifdef MD_AUDIO_CALLBACK_FIXTURE
#define MD_AUDIO_FIXTURE_FRAMES 512u
/* Single-threaded SDL callback driver; returns rendered frames before zero fill. */
unsigned md_audio_playback_fixture_tick(MdAudioPlayback *, uint64_t now_ns,
    float *out, unsigned *missing, unsigned *skipped);
#endif
#endif
