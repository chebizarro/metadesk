#ifndef MD_AUDIO_PCM_H
#define MD_AUDIO_PCM_H

#include <stdbool.h>
#include <stdint.h>

#define HOST_AUDIO_SOURCE_MAX_FRAMES 4096u

typedef enum { HOST_AUDIO_F32, HOST_AUDIO_S16 } HostAudioSample;
/* Only qualified mappings: mono (duplicated) or stereo in FL, FR order. */
typedef enum { HOST_AUDIO_MONO, HOST_AUDIO_FL_FR } HostAudioLayout;
typedef struct {
    uint32_t rate; /* 8000..192000 Hz */
    unsigned channels;
    HostAudioLayout layout;
    HostAudioSample sample; /* native endian */
    bool planar;
} HostAudioFormat;

typedef struct {
    HostAudioFormat format;
    const void *planes[2]; /* tightly packed; plane 0 holds all interleaved samples */
    unsigned frames;
    uint64_t capture_ns; /* first sample, on md_capture_clock_ns() */
    bool discontinuity;
} HostAudioPcm;

#endif
