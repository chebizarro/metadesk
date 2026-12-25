/* Internal 48 kHz interleaved stereo float resampler. */
#ifndef AUDIO_RESAMPLER_H
#define AUDIO_RESAMPLER_H

#include <stdbool.h>

#define AUDIO_RESAMPLE_RATE 48000u

typedef enum { AUDIO_RESAMPLE_DEFAULT, AUDIO_RESAMPLE_SWR, AUDIO_RESAMPLE_SPEEX } AudioResampleBackend;
typedef struct {
    void *state;
    unsigned rate;
    AudioResampleBackend backend;
} AudioResampler;

bool audio_resampler_init(AudioResampler *, AudioResampleBackend, unsigned rate);
void audio_resampler_clear(AudioResampler *);
/* Output capacity is in stereo frames, with room for the conversion ratio
 * plus filter delay. Returns produced frames or -1. Passthrough aliases input. */
int audio_resampler_run(AudioResampler *, const float *in, unsigned frames,
                        float *out, unsigned capacity, const float **result);

#endif
