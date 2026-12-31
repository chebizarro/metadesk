/* Encoder-only VideoToolbox rate-step probe. See docs/perf/vt-rate-2026-12-31.md. */
#include "encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void packet(const MdEncodedPacket *pkt, void *unused) {
    (void)unused;
    printf("packet,%llu,%zu,%d\n", (unsigned long long)pkt->tag - 1,
           pkt->size, pkt->is_key);
}

static uint64_t ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int main(void) {
    enum { W = 1280, H = 720, FPS = 60, STEP = 180, FRAMES = 540 };
    MdEncoderConfig cfg = {.width = W, .height = H, .fps = FPS,
        .bitrate = 6000000, .encoder_name = "h264_videotoolbox"};
    MdEncoder *enc = md_encoder_create(&cfg);
    uint32_t *pixels = malloc(sizeof(*pixels) * W * H);
    uint32_t *texture = malloc(sizeof(*texture) * W * H);
    int rc = 1;
    if (!enc || !pixels || !texture) goto finish;
    uint32_t rng = 1;
    bool stress = getenv("MD_PERF_VT_NOISE") != NULL;
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            rng = rng * 1664525u + 1013904223u;
            unsigned r = (x ^ (y * 3)) & 255;
            unsigned g = ((x / 8) ^ (y / 4)) * 13 & 255;
            unsigned b = ((x + y) / 32 * 37) & 255;
            texture[y*W + x] = 0xff000000u | (stress ? rng >> 8 :
                (r << 16) | (g << 8) | b);
        }
    }
    puts("kind,frame,bytes_or_ns,key");
    for (unsigned i = 0; i < FRAMES; i++) {
        if (i == STEP || i == 2*STEP) {
            uint32_t rate = i == STEP ? 2000000 : 6000000;
            uint64_t t = ns();
            if (md_encoder_set_bitrate(enc, rate) || md_encoder_get_bitrate(enc) != rate)
                goto finish;
            printf("update,%u,%llu,0\n", i, (unsigned long long)(ns() - t));
        }
        /* A fixed, textured scene panning across each row. */
        for (unsigned y = 0; y < H; y++) {
            for (unsigned x = 0; x < W; x++)
                pixels[y*W + x] = texture[y*W + (x + 3*i) % W];
        }
        if (md_encoder_submit_tagged(enc, (const uint8_t *)pixels, W*4,
                                    MD_PIX_FMT_BGRA, -1, i + 1, packet, NULL))
            goto finish;
    }
    rc = md_encoder_flush(enc, packet, NULL) != 0;
finish:
    free(texture);
    free(pixels);
    md_encoder_destroy(enc);
    return rc;
}
