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
static int fixture_recv(MdStream *, MdPacketHeader *, uint8_t **, uint32_t);
static MdOverlayAction fixture_take_action(void *ctx, MdStream *stream, MdOverlay *overlay);
#define main md_client_main_not_run
#define md_stream_recv fixture_recv
/* Only pump_client_ui calls this; ctx and stream are its parameters. */
#define md_overlay_take_action(overlay) fixture_take_action(ctx, stream, overlay)
/* terminal_view.h's declaration becomes fixture_terminal_receive's. */
#define md_terminal_receive(t, f, json) fixture_terminal_receive(t, f, json)
#include "../src/client/main.c"
#undef md_terminal_receive
#undef md_overlay_take_action
#undef md_stream_recv
#undef main

/* Count video packets received from the wire, not frames shown at vsync. */
#define VIDEO_SAMPLE_INTERVALS 600u
static bool sample_video;
static unsigned video_intervals;
static uint64_t first_video_ns;

static int fixture_recv(MdStream *stream, MdPacketHeader *hdr, uint8_t **payload,
                        uint32_t timeout_ms) {
    int rc = md_stream_recv(stream, hdr, payload, timeout_ms);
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

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    return md_client_main_not_run(argc, argv);
}
