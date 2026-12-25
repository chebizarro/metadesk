#include "audio_playback.h"
#include "md_test.h"

#include <opus/opus.h>
#include <stdio.h>
#include <stdlib.h>

#define MS UINT64_C(1000000)
#define FRAMES 300

static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t p95(uint64_t *values, unsigned n) {
    qsort(values, n, sizeof(*values), compare);
    return values[(95 * n + 99) / 100 - 1];
}

int main(void) {
    MdAudioPlayback *a = md_audio_playback_create(false);
    OpusEncoder *encoder = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, NULL);
    if (!a || !encoder) return 1;
    float pcm[2 * MD_AUDIO_SAMPLES] = {0};
    uint8_t opus[1275];
    pcm[0] = pcm[1] = .8f;
    int bytes = opus_encode_float(encoder, pcm, MD_AUDIO_SAMPLES, opus, sizeof(opus));
    if (bytes <= 0) return 1;
    const uint64_t base = 1000;
    uint64_t latency[FRAMES], skew[FRAMES];
    unsigned num_audio = 0, num_video = 0, concealed = 0, arrived = 0, video = 0;
    for (uint64_t t = base; t < base + FRAMES * 20 + 140; ++t) {
        if (arrived < FRAMES && t == base + arrived * 20u + 26u + (arrived * 7u) % 17u) {
            /* Include packetization time, deterministic path jitter and single losses. */
            if (arrived % 31 != 13)
                MD_CHECK(md_audio_playback_push(a, arrived, (base + arrived * 20u) * MS,
                    false, opus, (size_t)bytes, t * MS));
            ++arrived;
        }
        bool plc;
        uint64_t host = md_audio_playback_pull(a, t * MS, pcm, &plc);
        if (host && num_audio < FRAMES) {
            latency[num_audio++] = t * MS - host;
            concealed += plc;
        }
        uint64_t capture = (base + video * 20u) * MS;
        uint64_t ready = capture + 40 * MS;
        uint64_t cursor = md_audio_playback_clock(a, t * MS);
        if (video < FRAMES && t * MS >= ready && cursor) {
            MdAudioVideo action = md_audio_video_schedule(cursor, capture, t * MS - ready);
            if (action == MD_AUDIO_VIDEO_SHOW) {
                skew[num_video++] = cursor >= capture ? cursor - capture : capture - cursor;
                ++video;
            } else if (action == MD_AUDIO_VIDEO_DROP) ++video;
        }
    }
    MD_CHECK(num_audio == FRAMES && num_video == FRAMES);
    MD_CHECK(concealed >= 9);
    if (num_audio && num_video) {
        uint64_t l = p95(latency, num_audio), s = p95(skew, num_video);
        printf("Simulated p95 capture→playout: %.1f ms; p95 absolute A/V skew: %.1f ms\n",
               (double)l / MS, (double)s / MS);
        MD_CHECK(l <= 250 * MS && s <= 100 * MS);
    }

    /* New timeline purges the old cursor; a long loss gets at most three PLC blocks. */
    unsigned rev = md_audio_playback_revision(a);
    MD_CHECK(md_audio_playback_push(a, 900, 9000 * MS, true, opus, (size_t)bytes, 9500 * MS));
    MD_CHECK(md_audio_playback_revision(a) != rev);
    MD_CHECK(!md_audio_playback_clock(a, 9500 * MS));
    bool plc;
    MD_CHECK(md_audio_playback_pull(a, 9560 * MS, pcm, &plc) == 9000 * MS && !plc);
    for (unsigned i = 1; i <= 3; ++i)
        MD_CHECK(md_audio_playback_pull(a, (9560u + 20u*i) * MS, pcm, &plc) && plc);
    MD_CHECK(!md_audio_playback_pull(a, 9640 * MS, pcm, &plc));
    MD_CHECK(!md_audio_playback_clock(a, 9640 * MS));
    MD_CHECK(md_audio_video_schedule(1000 * MS, 800 * MS, 0) == MD_AUDIO_VIDEO_DROP);
    MD_CHECK(md_audio_video_schedule(1000 * MS, 1200 * MS, 60 * MS) == MD_AUDIO_VIDEO_SHOW);
    md_audio_playback_destroy(a);
    opus_encoder_destroy(encoder);
    return md_test_report();
}
