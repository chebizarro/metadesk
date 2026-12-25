#ifndef MD_AUDIO_WASAPI_H
#define MD_AUDIO_WASAPI_H

#include "audio_pcm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AudioWasapi AudioWasapi;
typedef struct {
    void *data;
    bool (*arm)(void *);
    bool (*demand)(void *);
    bool (*push)(void *, const HostAudioPcm *);
    void (*lost)(void *);
} AudioWasapiSink;

/* UTF-8 MMDevice render endpoint ID, or "default" (eRender/eConsole).
 * Resolves once. Only opens the loopback stream when demand becomes true. */
AudioWasapi *audio_wasapi_start(const char *endpoint, AudioWasapiSink);
void audio_wasapi_wake(AudioWasapi *);
void audio_wasapi_stop(AudioWasapi *);

#ifdef __cplusplus
}

/* Shared by the capture worker and injected-packet tests. */
bool audio_wasapi_packet(AudioWasapiSink, HostAudioFormat, const void *,
                         unsigned frames, unsigned flags, uint64_t capture_ns,
                         bool first_packet = false);
#endif
#endif
