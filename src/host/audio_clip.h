#ifndef AUDIO_CLIP_H
#define AUDIO_CLIP_H

#include "host_audio.h"
#include <ogg/ogg.h>
#include <opus.h>

typedef struct {
    HostAudioClip clip;
    size_t capacity;
    unsigned blocks;
    OpusEncoder *opus;
    int preskip;
    ogg_stream_state ogg;
    bool ogg_ready;
} AudioClipWriter;

OpusEncoder *audio_encoder_create(unsigned bitrate);
bool audio_clip_init(AudioClipWriter *, HostAudioClipFormat, unsigned duration_ms);
bool audio_clip_block(AudioClipWriter *, const float *stereo);
void audio_clip_clear(AudioClipWriter *);

#endif
