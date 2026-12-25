#include "audio_resampler.h"
#include <stdint.h>
#include <stddef.h>

#ifdef MD_AUDIO_HAVE_SWR
#include <libswresample/swresample.h>
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
#include <speex/speex_resampler.h>
#endif

bool audio_resampler_init(AudioResampler *r, AudioResampleBackend backend, unsigned rate) {
    if (backend == AUDIO_RESAMPLE_DEFAULT) {
/* Both measured ARM64 targets favor SWR for rate conversion. */
#ifdef MD_AUDIO_HAVE_SWR
        backend = AUDIO_RESAMPLE_SWR;
#else
        backend = AUDIO_RESAMPLE_SPEEX;
#endif
    }
    *r = (AudioResampler){ .rate = rate, .backend = backend };
    switch (backend) {
#ifdef MD_AUDIO_HAVE_SWR
    case AUDIO_RESAMPLE_SWR: {
        if (rate == AUDIO_RESAMPLE_RATE) return true;
        SwrContext *ctx = NULL;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&ctx, &stereo, AV_SAMPLE_FMT_FLT, AUDIO_RESAMPLE_RATE,
                                &stereo, AV_SAMPLE_FMT_FLT, (int)rate, 0, NULL) < 0 ||
            swr_init(ctx) < 0) {
            swr_free(&ctx);
            return false;
        }
        r->state = ctx;
        return true;
    }
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
    case AUDIO_RESAMPLE_SPEEX: {
        if (rate == AUDIO_RESAMPLE_RATE) return true;
        int err;
        SpeexResamplerState *ctx = speex_resampler_init(2, rate, AUDIO_RESAMPLE_RATE, 6, &err);
        if (!ctx) return false;
        speex_resampler_skip_zeros(ctx);
        r->state = ctx;
        return true;
    }
#endif
    default: return false;
    }
}

void audio_resampler_clear(AudioResampler *r) {
#ifdef MD_AUDIO_HAVE_SWR
    if (r->state && r->backend == AUDIO_RESAMPLE_SWR) {
        SwrContext *ctx = r->state;
        swr_free(&ctx);
    }
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
    if (r->state && r->backend == AUDIO_RESAMPLE_SPEEX) speex_resampler_destroy(r->state);
#endif
    *r = (AudioResampler){0};
}

int audio_resampler_run(AudioResampler *r, const float *in, unsigned frames,
                        float *out, unsigned capacity, const float **result) {
    if (r->rate == AUDIO_RESAMPLE_RATE) {
        *result = in;
        return (int)frames;
    }
    *result = out;
#ifdef MD_AUDIO_HAVE_SWR
    if (r->backend == AUDIO_RESAMPLE_SWR) {
        const uint8_t *src = (const uint8_t *)in;
        uint8_t *dst = (uint8_t *)out;
        return swr_convert(r->state, &dst, (int)capacity, &src, (int)frames);
    }
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
    if (r->backend == AUDIO_RESAMPLE_SPEEX) {
        spx_uint32_t consumed = frames, produced = capacity;
        if (speex_resampler_process_interleaved_float(r->state, in, &consumed, out, &produced) ||
            consumed != frames) return -1;
        return (int)produced;
    }
#endif
    return -1;
}
