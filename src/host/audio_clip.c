#include "audio_clip.h"
#include "mcp_context.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define OGG_LIMIT (512u * 1024)
#define WAV_HEADER 44u
#define PCM_BYTES (HOST_AUDIO_BLOCK * 4u)

_Static_assert(WAV_HEADER + 500 * PCM_BYTES < MD_MCP_CLIP_LIMIT, "WAV exceeds MCP limit");

static void le16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void le32(uint8_t *p, uint32_t v) {
    le16(p, v);
    le16(p + 2, v >> 16);
}

OpusEncoder *audio_encoder_create(unsigned bitrate) {
    OpusEncoder *opus = opus_encoder_create(HOST_AUDIO_RATE, 2, OPUS_APPLICATION_AUDIO, NULL);
    if (opus && opus_encoder_ctl(opus, OPUS_SET_BITRATE((int)bitrate)) != OPUS_OK) {
        opus_encoder_destroy(opus);
        return NULL;
    }
    return opus;
}

static bool append(AudioClipWriter *w, const void *src, size_t len) {
    if (len > w->capacity - w->clip.size) return false;
    memcpy(w->clip.bytes + w->clip.size, src, len);
    w->clip.size += len;
    return true;
}

static bool mux(AudioClipWriter *w, uint8_t *bytes, long size, unsigned number,
                unsigned granule, bool eos, bool flush) {
    ogg_packet packet = { .packet = bytes, .bytes = size, .packetno = number,
                          .b_o_s = number == 0, .e_o_s = eos, .granulepos = granule };
    if (ogg_stream_packetin(&w->ogg, &packet) != 0) return false;
    ogg_page page;
    while (flush ? ogg_stream_flush(&w->ogg, &page) : ogg_stream_pageout(&w->ogg, &page)) {
        if (!append(w, page.header, (size_t)page.header_len) ||
            !append(w, page.body, (size_t)page.body_len)) return false;
    }
    return true;
}

bool audio_clip_init(AudioClipWriter *w, HostAudioClipFormat format, unsigned duration_ms) {
    *w = (AudioClipWriter){ .clip = { .format = format, .duration_ms = duration_ms } };
    const unsigned pcm_bytes = duration_ms / 20 * PCM_BYTES;
    w->capacity = format == HOST_AUDIO_WAV ? WAV_HEADER + pcm_bytes : OGG_LIMIT;
    w->clip.bytes = malloc(w->capacity);
    if (!w->clip.bytes) return false;
    if (format == HOST_AUDIO_WAV) {
        uint8_t header[WAV_HEADER] = "RIFF\0\0\0\0WAVEfmt ";
        le32(header + 4, 36 + pcm_bytes);
        le32(header + 16, 16);
        le16(header + 20, 1);
        le16(header + 22, 2);
        le32(header + 24, HOST_AUDIO_RATE);
        le32(header + 28, HOST_AUDIO_RATE * 4);
        le16(header + 32, 4);
        le16(header + 34, 16);
        memcpy(header + 36, "data", 4);
        le32(header + 40, pcm_bytes);
        return append(w, header, sizeof(header));
    }
    w->opus = audio_encoder_create(96000);
    if (!w->opus || opus_encoder_ctl(w->opus, OPUS_GET_LOOKAHEAD(&w->preskip)) != OPUS_OK ||
        w->preskip <= 0 || w->preskip > (int)HOST_AUDIO_BLOCK || ogg_stream_init(&w->ogg, 1))
        return false;
    w->ogg_ready = true;
    uint8_t head[19] = "OpusHead\1\2"; /* mapping family 0, zero output gain */
    le16(head + 10, (unsigned)w->preskip);
    le32(head + 12, HOST_AUDIO_RATE);
    uint8_t tags[24] = "OpusTags\10\0\0\0Metadesk"; /* vendor length 8, zero comments */
    return mux(w, head, sizeof(head), 0, 0, false, true) &&
           mux(w, tags, sizeof(tags), 1, 0, false, true);
}

bool audio_clip_block(AudioClipWriter *w, const float *stereo) {
    ++w->blocks;
    if (w->clip.format == HOST_AUDIO_WAV) {
        uint8_t pcm[PCM_BYTES];
        for (unsigned i = 0; i < 2 * HOST_AUDIO_BLOCK; ++i) {
            long sample = lrintf(stereo[i] * 32768.0f);
            le16(pcm + 2*i, (uint16_t)(sample > 32767 ? 32767 : sample));
        }
        return append(w, pcm, sizeof(pcm));
    }
    uint8_t bytes[HOST_AUDIO_PACKET_LIMIT];
    unsigned granule = w->blocks * HOST_AUDIO_BLOCK;
    int size = opus_encode_float(w->opus, stereo, HOST_AUDIO_BLOCK, bytes, sizeof(bytes));
    if (size < 0 || !mux(w, bytes, size, w->blocks + 1, granule, false, false)) return false;
    if (w->blocks * 20 != w->clip.duration_ms) return true;
    /* Drain encoder lookahead, then trim padding in the EOS granule (RFC 7845). */
    const float padding[2 * HOST_AUDIO_BLOCK] = {0};
    size = opus_encode_float(w->opus, padding, HOST_AUDIO_BLOCK, bytes, sizeof(bytes));
    return size >= 0 && mux(w, bytes, size, w->blocks + 2,
                           granule + (unsigned)w->preskip, true, true);
}

void audio_clip_clear(AudioClipWriter *w) {
    if (w->opus) opus_encoder_destroy(w->opus);
    if (w->ogg_ready) ogg_stream_clear(&w->ogg);
    free(w->clip.bytes);
    *w = (AudioClipWriter){0};
}
