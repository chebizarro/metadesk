#ifndef MD_TERMINAL_VIEW_H
#define MD_TERMINAL_VIEW_H

#include <SDL.h>
#include "feature_wire.h"
#include "send_queue.h"
#include <vterm.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MD_TERM_MIN_COLS = 20, MD_TERM_MAX_COLS = 240,
       MD_TERM_MIN_ROWS = 5, MD_TERM_MAX_ROWS = 100 };
#define MD_TERM_PASTE_MAX (1u << 20) /* bytes of clipboard text per paste */

typedef bool (*MdTerminalSend)(void *, const MdFeatureFrame *, MdFeatureSendClass);

typedef struct MdTerminalView {
    MdFeatureOperation *op;
    VTerm *vt;
    VTermScreen *screen;
    const char *status;
    bool visible, focused, focus_pending, closing, credit_dirty, input_full;
    int sent_cols, sent_rows, want_cols, want_rows;
    float x, y, w, h;
    uint8_t input[4096];
    size_t input_len;
    /* A paste, then any keys typed while it drains, sent in credit order. */
    uint8_t *paste;
    size_t paste_len, paste_off;
    MdTerminalSend send;
    void *user;
} MdTerminalView;

bool md_terminal_start(MdTerminalView *, MdFeatureOperations *, uint64_t,
                       uint32_t bound, uint32_t current, MdTerminalSend, void *);
void md_terminal_clear(MdTerminalView *, const char *);
bool md_terminal_stop(MdTerminalView *);
bool md_terminal_receive(MdTerminalView *, const MdFeatureFrame *, const cJSON *);
void md_terminal_pump(MdTerminalView *);
bool md_terminal_event(MdTerminalView *, const SDL_Event *, unsigned mods);
/* Queue clipboard text as typed input, bracketed if the host's terminal
 * asked for bracketed paste. Cmd+V (macOS) or Ctrl+Shift+V calls it. */
bool md_terminal_paste(MdTerminalView *, const char *utf8);
void md_terminal_resolve_focus(MdTerminalView *, bool hovered);
void md_terminal_draw(MdTerminalView *); /* inside an ImGui frame */

#ifdef __cplusplus
}
#endif
#endif
