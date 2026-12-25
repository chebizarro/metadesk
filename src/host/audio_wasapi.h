#ifndef MD_AUDIO_WASAPI_H
#define MD_AUDIO_WASAPI_H

#include "audio_pcm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AudioWasapi AudioWasapi;
typedef struct {
    void *data;
    bool (*arm)(void *, AudioWasapi *);
    bool (*demand)(void *);
    bool (*push)(void *, const HostAudioPcm *);
    void (*lost)(void *);
} AudioWasapiSink;

/* UTF-8 MMDevice render endpoint ID, or "default" (eRender/eConsole).
 * Resolves once. Only opens the loopback stream when demand becomes true. */
AudioWasapi *audio_wasapi_start(const char *endpoint, AudioWasapiSink);
void audio_wasapi_wake(AudioWasapi *);
void audio_wasapi_stop(AudioWasapi *);

#ifndef __cplusplus
#include "host_services.h"

/* Startup only, once a local indicator is available. */
bool host_audio_wasapi_start(HostServices *);
#else
}

/* Shared by the capture worker and injected-packet tests. */
bool audio_wasapi_packet(AudioWasapiSink, HostAudioFormat, const void *,
                         unsigned frames, unsigned flags, uint64_t capture_ns,
                         bool first_packet = false);

/* Loopback packet QPC times jitter by milliseconds on some endpoints, but
 * HostAudio needs a sample-exact timeline. Follow the frame count, slew toward
 * QPC by at most 100 ppm of each packet (device clock drift), and re-anchor on
 * a flagged gap or a jump beyond 20 ms, adding DATA_DISCONTINUITY to flags
 * when the driver did not flag it. One per opened stream. */
struct AudioWasapiClock {
    uint64_t next_ns = 0;
    bool timed = false;
    uint64_t stamp(uint64_t qpc_ns, unsigned frames, unsigned rate, unsigned &flags);
};
#endif
#endif
