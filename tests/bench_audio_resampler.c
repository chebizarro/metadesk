#include "audio_resampler.h"
#include "md_time.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define ROUNDS 7
#define CALLS 4000

static volatile float sink;

static int cmp(const void *a, const void *b) {
    double d = *(const double *)a - *(const double *)b;
    return (d > 0) - (d < 0);
}

static double measure(AudioResampleBackend backend, unsigned rate) {
    AudioResampler resampler;
    if (!audio_resampler_init(&resampler, backend, rate)) return -1;
    unsigned block = rate / 50;
    float input[1920], output[2304];
    for (unsigned i = 0; i < block; ++i) {
        input[2*i] = 0.5f * sinf((float)i * 0.119f);
        input[2*i + 1] = 0.25f * sinf((float)i * 0.321f);
    }
    float checksum = 0;
    uint64_t start = md_monotonic_ns();
    for (unsigned i = 0; i < CALLS; ++i) {
        const float *out;
        int n = audio_resampler_run(&resampler, input, block, output, 1152, &out);
        if (n <= 0) abort();
        checksum += out[2 * (i % (unsigned)n)];
    }
    uint64_t elapsed = md_monotonic_ns() - start;
    sink = checksum;
    audio_resampler_clear(&resampler);
    return (double)elapsed / CALLS;
}

int main(void) {
    const AudioResampleBackend backends[] = { AUDIO_RESAMPLE_SWR, AUDIO_RESAMPLE_SPEEX };
    const char *names[] = { "libswresample", "speexdsp q6" };
    const unsigned rates[] = {44100, 48000};
    for (unsigned r = 0; r < 2; ++r) {
        double ns[2][ROUNDS];
        for (unsigned k = 0; k < ROUNDS; ++k) {
            for (unsigned i = 0; i < 2; ++i) {
                unsigned b = (i + k) % 2;
                ns[b][k] = measure(backends[b], rates[r]);
            }
        }
        for (unsigned b = 0; b < 2; ++b) {
            qsort(ns[b], ROUNDS, sizeof(double), cmp);
            double median = ns[b][ROUNDS / 2];
            if (median < 0) continue;
            printf("%s %u->48000 stereo: %.2f ns/block, %.4f ns/input frame (median of %d x %d)\n",
                   names[b], rates[r], median, median / (rates[r] / 50), ROUNDS, CALLS);
        }
    }
    return 0;
}
