/* The real viewer, main loop included, with only the overlay's actions
 * scripted: once streaming, it presses "Unmute host audio" and then "Open
 * terminal" as a person would, and reports what each feature is doing.
 * With the terminal open it types '%' through the viewer's SDL event handler
 * every TYPE_NS and reports when the tty's echo reaches the viewer (md-z9jj).
 * viewer_stream_session.py runs it against the real host (md-ky28). */
#include <stdbool.h>
#include <stdio.h>
#include "stream.h"
#include "ui.h"
static int fixture_recv(MdStream *, MdPacketHeader *, uint8_t **, struct AVBufferRef **, uint32_t);
static MdOverlayAction fixture_take_action(void *ctx, MdStream *stream, MdOverlay *overlay);
#define main md_client_main_not_run
#define md_stream_recv_video_ref fixture_recv
#define md_audio_video_schedule fixture_video_schedule
/* Only pump_client_ui calls this; ctx and stream are its parameters. */
#define md_overlay_take_action(overlay) fixture_take_action(ctx, stream, overlay)
/* terminal_view.h's declaration becomes fixture_terminal_receive's. */
#define md_terminal_receive(t, f, json) fixture_terminal_receive(t, f, json)
#include "../src/client/main.c"
#undef md_terminal_receive
#undef md_overlay_take_action
#undef md_stream_recv_video_ref
#undef md_audio_video_schedule
#undef main

#ifdef MD_HAVE_CLIENT_AUDIO
static bool trace_av;
static unsigned initial[3], held[3], held_over_30ms;
static uint64_t max_hold_ns;
MdAudioVideo md_audio_video_schedule(uint64_t audio_ns, uint64_t video_ns, uint64_t held_ns);

MdAudioVideo fixture_video_schedule(uint64_t audio_ns, uint64_t video_ns, uint64_t held_ns) {
    MdAudioVideo action = md_audio_video_schedule(audio_ns, video_ns, held_ns);
    if (trace_av) {
        (held_ns ? held : initial)[action]++;
        if (held_ns && action != MD_AUDIO_VIDEO_HOLD) {
            held_over_30ms += held_ns >= UINT64_C(30000000);
            if (held_ns > max_hold_ns) max_hold_ns = held_ns;
        }
    }
    return action;
}
#endif

/* Count video packets received from the wire, not frames shown at vsync. */
#define VIDEO_SAMPLE_INTERVALS 600u
static bool sample_video;
/* Benchmark the original allocation/copy path with the same viewer and colour handling. */
static bool unpooled_video;
static unsigned video_intervals;
static uint64_t first_video_ns;

static int fixture_recv(MdStream *stream, MdPacketHeader *hdr, uint8_t **payload,
                        AVBufferRef **video_ref, uint32_t timeout_ms) {
    *video_ref = NULL;
    int rc = unpooled_video ? md_stream_recv(stream, hdr, payload, timeout_ms)
                            : md_stream_recv_video_ref(stream, hdr, payload, video_ref, timeout_ms);
    if (!rc && hdr->type == MD_PKT_VIDEO_FRAME && sample_video &&
        video_intervals < VIDEO_SAMPLE_INTERVALS) {
        uint64_t now = md_monotonic_ns();
        if (!first_video_ns) first_video_ns = now;
        else if (++video_intervals == VIDEO_SAMPLE_INTERVALS)
            printf("fixture: delivered video %.2f fps\n",
                   1e9 * video_intervals / (double)(now - first_video_ns));
    }
    return rc;
}

#ifdef MD_HAVE_VIEWER_TERMINAL
#define TYPE_NS UINT64_C(300000000)
#define ECHO_LOST_NS UINT64_C(3000000000)
static uint64_t typed_ns; /* nonzero while a typed '%' awaits its echo */

bool md_terminal_receive(MdTerminalView *, const MdFeatureFrame *, const cJSON *);

bool fixture_terminal_receive(MdTerminalView *t, const MdFeatureFrame *f, const cJSON *json) {
    if (typed_ns && f->kind == MD_FEATURE_DATA && f->body && memchr(f->body, '%', f->body_len)) {
        printf("fixture: echo %.1f ms\n", (double)(md_monotonic_ns() - typed_ns) / 1e6);
        typed_ns = 0;
    }
    return md_terminal_receive(t, f, json);
}

static void fixture_type(ClientCtx *ctx, uint64_t now) {
    static uint64_t next;
    if (typed_ns && now - typed_ns > ECHO_LOST_NS) {
        printf("fixture: echo lost\n");
        typed_ns = 0;
    }
    if (typed_ns || now < next) return;
    next = now + TYPE_NS;
    ctx->terminal.focused = true; /* as a click on the pane does */
    /* The renderer's callback for each polled event. (sdl2-compat crashes
     * pushing a synthetic SDL_TEXTINPUT through SDL's own queue.) */
    SDL_Event ev = {.text = {.type = SDL_TEXTINPUT, .timestamp = SDL_GetTicks(), .text = "%"}};
    typed_ns = now;
    overlay_event_forward(&ev, ctx);
}
#endif

static MdOverlayAction fixture_take_action(void *data, MdStream *stream, MdOverlay *overlay) {
    ClientCtx *ctx = data;
    static uint64_t streaming_since;
    static bool audio_pressed, terminal_pressed, audio_playing, terminal_open;
    MdOverlayAction action = md_overlay_take_action(overlay);
#ifdef MD_HAVE_CLIENT_AUDIO
    bool playing = ctx->audio && ctx->audio_op && ctx->audio_op->opened && !ctx->audio_status;
    if (playing != audio_playing) {
        if (playing) printf("fixture: audio playing\n");
        else printf("fixture: audio stopped: %s\n", ctx->audio_status ? ctx->audio_status : "muted");
        audio_playing = playing;
    }
#endif
#ifdef MD_HAVE_VIEWER_TERMINAL
    bool open = ctx->terminal.op && ctx->terminal.op->opened;
    if (open != terminal_open) {
        if (open) printf("fixture: terminal open\n");
        else printf("fixture: terminal closed: %s\n", ctx->terminal.status ? ctx->terminal.status : "");
        terminal_open = open;
    }
    if (open && !ctx->terminal.closing) {
        sample_video = true;
        fixture_type(ctx, md_monotonic_ns());
    }
#endif
    if (action || !stream) return action;
    uint64_t now = md_monotonic_ns();
    if (!streaming_since) streaming_since = now;
    if (!audio_pressed && now - streaming_since >= UINT64_C(1000000000)) {
        audio_pressed = true;
        printf("fixture: pressing Unmute host audio\n");
        return MD_OVERLAY_AUDIO;
    }
    if (!terminal_pressed && now - streaming_since >= UINT64_C(2000000000)) {
        terminal_pressed = true;
        printf("fixture: pressing Open terminal\n");
        return MD_OVERLAY_TERMINAL_OPEN;
    }
    return action;
}

#ifdef MD_HAVE_CLIENT_AUDIO
/* Audio stays 80 ms behind 30 fps video. Each early frame ages out of the
 * 60 ms hold independently; the next input must not displace it. */
static int check_video_hold(void) {
    const uint64_t step = UINT64_C(33333333), lag = UINT64_C(80000000);
    const uint64_t start = UINT64_C(1000000000);
    ClientCtx ctx = {0};
    AVFrame *frame = av_frame_alloc();
    if (!frame) return 1;
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = frame->height = 16;
    int rc = 1;
    if (av_frame_get_buffer(frame, 0) < 0) goto done;
    for (unsigned i = 0; i < 10; ++i) {
        uint64_t now = start + i * step;
        frame->pts = i;
        schedule_decoded_video(&ctx, frame, now, now, now - lag);
        if (ctx.held_count != (i == 0 ? 1u : 2u)) goto done;
        if (i < 2) {
            if (ctx.ready_video) goto done;
        } else {
            if (!ctx.ready_video || ctx.ready_video->pts != (int64_t)i - 2 ||
                ctx.ready_stamp != now - 2 * step || ctx.ready_video->data[0] != frame->data[0])
                goto done;
            av_frame_free(&ctx.ready_video);
        }
    }
    clear_video_clock(&ctx);
    /* Overflow keeps recent frames, and a cursor jump coalesces all due
     * frames to the newest before conversion/upload. */
    for (unsigned i = 0; i < 8; ++i) {
        frame->pts = i;
        schedule_decoded_video(&ctx, frame, start + i, start + i, start - lag);
    }
    if (ctx.ready_video || ctx.held_count != 6 || ctx.held_video[0].frame->pts != 2) goto done;
    present_held_video(&ctx, start + 8, start + 8);
    if (ctx.held_count || !ctx.ready_video || ctx.ready_video->pts != 7) goto done;
    rc = 0;
done:
    clear_video_clock(&ctx);
    av_frame_free(&frame);
    if (rc) fprintf(stderr, "viewer did not retain early frames independently\n");
    return rc;
}
#endif

/* Invoke with SDL_VIDEODRIVER=cocoa SDL_RENDER_DRIVER=metal on macOS.
 * Read back the center of each 8-pixel bar, away from chroma boundaries. */
static int check_video_colors(void) {
    static const uint8_t bars[][3] = {
        {16,128,128}, {235,128,128}, {123,96,175}, {91,174,94}, {150,57,133}
    };
    enum { W = 8 * (sizeof bars / sizeof bars[0]), H = 8 };
    MdRenderer *r = md_renderer_create(W, H, "Metadesk colour bars");
    MdDecoder *dec = md_decoder_create();
    AVFrame *frame = av_frame_alloc();
    SDL_Renderer *renderer = md_renderer_get_sdl_renderer(r);
    SDL_Texture *target = renderer ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                                        SDL_TEXTUREACCESS_TARGET, W, H) : NULL;
    int rc = 1;
    if (!dec || !frame || !target || SDL_SetRenderTarget(renderer, target) < 0) goto done;
    for (int nv12 = 0; nv12 <= 1; nv12++) {
        av_frame_unref(frame);
        frame->format = nv12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        frame->width = W;
        frame->height = H;
        if (av_frame_get_buffer(frame, 0) < 0) goto done;
        for (unsigned i = 0; i < sizeof bars / sizeof bars[0]; i++) {
            for (int y = 0; y < H; y++)
                memset(frame->data[0] + y * frame->linesize[0] + 8*i, bars[i][0], 8);
            for (int y = 0; y < H/2; y++) for (int x = 0; x < 4; x++) {
                int cx = 4*i+x;
                frame->data[1][y * frame->linesize[1] + (nv12 ? 2*cx : cx)] = bars[i][1];
                frame->data[nv12 ? 1 : 2][y * frame->linesize[nv12 ? 1 : 2] +
                                            (nv12 ? 2*cx+1 : cx)] = bars[i][2];
            }
        }
        /* Change matrix/range without changing layout or dimensions. */
        for (int full = 0; full <= 1; full++) for (int bt709 = 0; bt709 <= 1; bt709++) {
            frame->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
            frame->colorspace = bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
            MdDecodedFrame rgba;
            if (md_decoder_rgba(dec, frame, &rgba) < 0) goto done;
            int native = md_renderer_update_yuv(r, frame);
            if (full && bt709) {
                if (native == 0 || md_renderer_update_frame(r, rgba.data, W, H) < 0) goto done;
            } else if (native != 0) goto done;
            md_renderer_begin_frame(r);
            uint8_t pixels[H][W][4];
            if (SDL_RenderReadPixels(renderer, NULL, SDL_PIXELFORMAT_RGBA32, pixels, W * 4) < 0)
                goto done;
            if (SDL_SetRenderTarget(renderer, NULL) < 0) goto done;
            md_renderer_end_frame(r);
            if (SDL_SetRenderTarget(renderer, target) < 0) goto done;
            int max_delta = 0;
            for (unsigned i = 0; i < sizeof bars / sizeof bars[0]; i++) {
                unsigned x = i*8+4;
                double y = full ? bars[i][0] : (bars[i][0] - 16) * 255.0 / 219;
                double u = (bars[i][1] - 128) * (full ? 1 : 255.0 / 224);
                double v = (bars[i][2] - 128) * (full ? 1 : 255.0 / 224);
                double kr = bt709 ? .2126 : .299, kb = bt709 ? .0722 : .114;
                double red = 2*(1-kr)*v, blue = 2*(1-kb)*u;
                double expected[3] = {y+red, y-(kr*red+kb*blue)/(1-kr-kb), y+blue};
                for (int ch = 0; ch < 3; ch++) {
                    int want = expected[ch] < 0 ? 0 : expected[ch] > 255 ? 255 : (int)(expected[ch]+.5);
                    int cpu = rgba.data[(H/2)*rgba.stride + x*4 + ch];
                    int gpu = pixels[H/2][x][ch];
                    int delta = abs(cpu-gpu);
                    if (delta > max_delta) max_delta = delta;
                    /* libyuv's fixed-point limited 709 blue coefficient is
                     * less precise than the Metal shader's. */
                    if (abs(cpu-want) > 9 || abs(gpu-want) > 2 || delta > 9) {
                        fprintf(stderr, "bar %u channel %d: CPU=%d GPU=%d expected=%d\n",
                                i, ch, cpu, gpu, want);
                        goto done;
                    }
                }
            }
            printf("%s BT.%s %s (%s): max RGB difference %d\n", nv12 ? "NV12" : "IYUV",
                   bt709 ? "709" : "601", full ? "full" : "limited",
                   native == 0 ? "native" : "RGBA", max_delta);
        }
    }
    rc = 0;
done:
    if (rc) fprintf(stderr, "colour-bar probe failed: %s\n", SDL_GetError());
    av_frame_free(&frame);
    md_decoder_destroy(dec);
    SDL_DestroyTexture(target);
    md_renderer_destroy(r);
    md_renderer_close_display();
    return rc;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--check-video-colors")) return check_video_colors();
    unpooled_video = getenv("MD_PERF_UNPOOLED_VIDEO") != NULL;
#ifdef MD_HAVE_CLIENT_AUDIO
    if (argc == 2 && !strcmp(argv[1], "--check-video-hold")) return check_video_hold();
#endif
    setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef MD_HAVE_CLIENT_AUDIO
    trace_av = getenv("MD_PERF_TRACE_AV_HOLD") != NULL;
#endif
    int rc = md_client_main_not_run(argc, argv);
#ifdef MD_HAVE_CLIENT_AUDIO
    if (trace_av)
        printf("fixture: A/V decisions show/hold/drop initial=%u/%u/%u held=%u/%u/%u "
               "held resolutions >=30ms=%u max=%.2fms\n",
               initial[0], initial[1], initial[2], held[0], held[1], held[2],
               held_over_30ms, max_hold_ns / 1e6);
#endif
    return rc;
}
