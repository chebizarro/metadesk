/*
 * metadesk — decode.c
 * FFmpeg H.264 decoding pipeline with libyuv YUV → RGBA conversion.
 *
 * Receives H.264 NAL units, decodes to YUV, converts to RGBA for display.
 * Uses software decoding (libavcodec h264 decoder). Hardware decode
 * can be added later if needed, but software is fine for the client
 * side (spec §9.1: <5ms target for software decode on laptop).
 *
 * The decoder auto-detects frame dimensions from the bitstream.
 * RGBA output buffer is managed internally and resized as needed.
 */
#include "decode.h"
#include "perf.h"

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
#include <libyuv.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct MdDecoder {
    const AVCodec    *codec;
    AVCodecContext   *ctx;
    AVFrame          *frame;       /* reusable decoded YUV frame             */
    AVPacket         *pkt;         /* reusable input packet                  */

    /* RGBA output buffer (resized on dimension change) */
    uint8_t          *rgba_buf;
    uint32_t          rgba_width;
    uint32_t          rgba_height;
    uint32_t          rgba_stride;
    size_t            rgba_size;
};

/* ── YUV → RGBA conversion ───────────────────────────────────── */

/*
 * Convert a decoded AVFrame (NV12 or I420) to RGBA via libyuv.
 * libyuv "ARGB" is BGRA in memory; "ABGR" is R,G,B,A — the byte order
 * the client's SDL texture (SDL_PIXELFORMAT_ABGR8888) expects.
 * Returns 0 on success.
 */
static int frame_to_rgba(const AVFrame *frame, uint8_t *dst, uint32_t dst_stride) {
    int w = frame->width;
    int h = frame->height;

    bool full = frame->color_range == AVCOL_RANGE_JPEG || frame->format == AV_PIX_FMT_YUVJ420P;
    bool bt709 = frame->colorspace == AVCOL_SPC_BT709;
    const struct YuvConstants *matrix = bt709
        ? (full ? &kYvuF709Constants : &kYvuH709Constants)
        : (full ? &kYvuJPEGConstants : &kYvuI601Constants);

    switch (frame->format) {
    case AV_PIX_FMT_NV12:
        return NV21ToARGBMatrix(frame->data[0], frame->linesize[0],
                               frame->data[1], frame->linesize[1],
                               dst, (int)dst_stride, matrix, w, h);

    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
        return I420ToARGBMatrix(frame->data[0], frame->linesize[0],
                               frame->data[2], frame->linesize[2],
                               frame->data[1], frame->linesize[1],
                               dst, (int)dst_stride, matrix, w, h);

    case AV_PIX_FMT_NV21:
        return NV12ToARGBMatrix(frame->data[0], frame->linesize[0],
                               frame->data[1], frame->linesize[1],
                               dst, (int)dst_stride, matrix, w, h);

    default:
        /* Unsupported pixel format from decoder */
        return -1;
    }
}

/* ── Ensure RGBA buffer is large enough ──────────────────────── */

static int ensure_rgba_buf(MdDecoder *dec, uint32_t width, uint32_t height) {
    if (dec->rgba_width == width && dec->rgba_height == height && dec->rgba_buf)
        return 0;

    if (width == 0 || height == 0 || width > (uint32_t)(INT_MAX / 4))
        return -1;

    size_t stride_size = (size_t)width * 4u;
    if (stride_size > (size_t)UINT32_MAX || height > SIZE_MAX / stride_size)
        return -1;

    size_t size = stride_size * (size_t)height;

    uint8_t *buf = realloc(dec->rgba_buf, size);
    if (!buf)
        return -1;

    dec->rgba_buf    = buf;
    dec->rgba_width  = width;
    dec->rgba_height = height;
    dec->rgba_stride = (uint32_t)stride_size;
    dec->rgba_size   = size;
    return 0;
}

/* ── Receive decoded frames from the codec ───────────────────── */

int md_decoder_rgba(MdDecoder *dec, const AVFrame *frame, MdDecodedFrame *out) {
    if (ensure_rgba_buf(dec, frame->width, frame->height) < 0) return -1;
    uint64_t start = MD_PERF_START();
    int ret = frame_to_rgba(frame, dec->rgba_buf, dec->rgba_stride);
    MD_PERF_END(decode_convert, start);
    if (ret < 0) return -1;
    *out = (MdDecodedFrame){dec->rgba_buf, frame->width, frame->height,
                            dec->rgba_stride, frame->pts};
    return 0;
}

static int receive_frames(MdDecoder *dec, MdDecodeCallback cb,
                          MdNativeDecodeCallback native, void *userdata) {
    int count = 0;

    while (1) {
        uint64_t decode_start = MD_PERF_START();
        int ret = avcodec_receive_frame(dec->ctx, dec->frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            break;
        if (ret < 0)
            return -1;

        MD_PERF_END(decode, decode_start);
        if (dec->frame->width <= 0 || dec->frame->height <= 0) {
            av_frame_unref(dec->frame);
            return -1;
        }

        if (native) {
            native(dec->frame, userdata);
        } else if (cb) {
            MdDecodedFrame out;
            if (md_decoder_rgba(dec, dec->frame, &out) < 0) {
                av_frame_unref(dec->frame);
                return -1;
            }
            cb(&out, userdata);
        }

        count++;
        av_frame_unref(dec->frame);
    }

    return count;
}

/* ── Public API ──────────────────────────────────────────────── */

MdDecoder *md_decoder_create(void) {
    MdDecoder *dec = calloc(1, sizeof(MdDecoder));
    if (!dec) return NULL;

    /* Use the generic h264 decoder — FFmpeg selects the best available */
    dec->codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!dec->codec) {
        free(dec);
        return NULL;
    }

    dec->ctx = avcodec_alloc_context3(dec->codec);
    if (!dec->ctx) {
        free(dec);
        return NULL;
    }

    /* Low-latency settings */
    dec->ctx->flags  |= AV_CODEC_FLAG_LOW_DELAY;
    dec->ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    /* Slice workers never introduce the extra frames of frame threading. */
    dec->ctx->thread_type = FF_THREAD_SLICE;
    dec->ctx->thread_count = 2;

    int ret = avcodec_open2(dec->ctx, dec->codec, NULL);
    if (ret < 0) {
        avcodec_free_context(&dec->ctx);
        free(dec);
        return NULL;
    }

    dec->frame = av_frame_alloc();
    if (!dec->frame) {
        avcodec_free_context(&dec->ctx);
        free(dec);
        return NULL;
    }

    dec->pkt = av_packet_alloc();
    if (!dec->pkt) {
        av_frame_free(&dec->frame);
        avcodec_free_context(&dec->ctx);
        free(dec);
        return NULL;
    }

    return dec;
}

static int submit_packet(MdDecoder *dec, int64_t pts);

int md_decoder_submit(MdDecoder *dec, const uint8_t *data,
                      size_t size, int64_t pts) {
    if (!dec || !data || size == 0 || !dec->ctx)
        return -1;

    /* Create a properly reference-counted packet.
     * av_packet_from_data would take ownership; instead we use
     * av_new_packet (which allocates + copies) to keep the caller's
     * buffer ownership clean and avoid dangling pointer issues. */
    av_packet_unref(dec->pkt);

    if (size > (size_t)INT_MAX)
        return -1;

    int ret = av_new_packet(dec->pkt, (int)size);
    if (ret < 0)
        return -1;

    memcpy(dec->pkt->data, data, size);
    return submit_packet(dec, pts);
}

int md_decoder_submit_ref(MdDecoder *dec, AVBufferRef **buffer, size_t size, int64_t pts) {
    if (!dec || !dec->ctx || !buffer || !*buffer || !size || size > INT_MAX ||
        (*buffer)->size < size + AV_INPUT_BUFFER_PADDING_SIZE) return -1;

    av_packet_unref(dec->pkt);
    dec->pkt->buf = *buffer;
    *buffer = NULL;
    dec->pkt->data = dec->pkt->buf->data;
    dec->pkt->size = (int)size;
    return submit_packet(dec, pts);
}

static int submit_packet(MdDecoder *dec, int64_t pts) {
    dec->pkt->pts = pts;
    dec->pkt->dts = pts;

    uint64_t decode_start = MD_PERF_START();
    int ret = avcodec_send_packet(dec->ctx, dec->pkt);
    MD_PERF_END(decode_submit, decode_start);
    av_packet_unref(dec->pkt);

    if (ret < 0)
        return -1;

    return 0;
}

int md_decoder_poll(MdDecoder *dec, MdDecodeCallback cb, void *userdata) {
    if (!dec || !dec->ctx)
        return -1;

    return receive_frames(dec, cb, NULL, userdata);
}

int md_decoder_poll_native(MdDecoder *dec, MdNativeDecodeCallback cb, void *userdata) {
    return dec && cb ? receive_frames(dec, NULL, cb, userdata) : -1;
}

int md_decoder_flush(MdDecoder *dec, MdDecodeCallback cb, void *userdata) {
    if (!dec || !dec->ctx)
        return -1;

    /* Send NULL packet to signal end of stream */
    int ret = avcodec_send_packet(dec->ctx, NULL);
    if (ret < 0 && ret != AVERROR_EOF)
        return -1;

    return receive_frames(dec, cb, NULL, userdata);
}

void md_decoder_destroy(MdDecoder *dec) {
    if (!dec) return;

    if (dec->pkt)
        av_packet_free(&dec->pkt);
    if (dec->frame)
        av_frame_free(&dec->frame);
    if (dec->ctx)
        avcodec_free_context(&dec->ctx);

    free(dec->rgba_buf);
    free(dec);
}
