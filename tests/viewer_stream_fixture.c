/* The real viewer, main loop included, with only the overlay's actions
 * scripted: once streaming, it presses "Unmute host audio" and then "Open
 * terminal" as a person would, and reports what each feature is doing.
 * viewer_stream_session.py runs it against the real host (md-ky28). */
#include <stdbool.h>
#include <stdio.h>
#include "stream.h"
#include "ui.h"
static MdOverlayAction fixture_take_action(void *ctx, MdStream *stream, MdOverlay *overlay);
#define main md_client_main_not_run
/* Only pump_client_ui calls this; ctx and stream are its parameters. */
#define md_overlay_take_action(overlay) fixture_take_action(ctx, stream, overlay)
#include "../src/client/main.c"
#undef md_overlay_take_action
#undef main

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
