#include "terminal_view.h"
#include "pty_vt_profile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool send_frame(MdTerminalView *t, MdFeatureKind kind, uint64_t position,
                       uint32_t value, const void *body, size_t len, MdFeatureSendClass cls)
{
    MdFeatureFrame f = {.feature = MD_WIRE_SHELL, .kind = kind, .operation_id = t->op->id,
        .position = position, .value = value, .body = body, .body_len = len};
    return t->send(t->user, &f, cls);
}

void md_terminal_clear(MdTerminalView *t, const char *status)
{
    bool visible = t->visible;
    if (t->op) md_feature_retire(t->op);
    if (t->vt) vterm_free(t->vt);
    free(t->paste);
    *t = (MdTerminalView){.visible = visible, .status = status};
}

/* Forget input not yet sent: typed bytes and any paste still draining. */
static void drop_input(MdTerminalView *t)
{
    t->input_len = 0;
    free(t->paste);
    t->paste = NULL;
    t->paste_len = t->paste_off = 0;
}

bool md_terminal_start(MdTerminalView *t, MdFeatureOperations *ops, uint64_t id,
                       uint32_t bound, uint32_t current, MdTerminalSend send, void *user)
{
    if (t->op) return false;
    md_terminal_clear(t, NULL);
    t->visible = true;
    t->send = send;
    t->user = user;
    static const uint8_t body[] = "{}";
    MdFeatureFrame f = {.feature = MD_WIRE_SHELL, .kind = MD_FEATURE_START,
        .operation_id = id, .body = body, .body_len = sizeof(body) - 1};
    if (md_feature_admit(ops, &f, MD_FEATURE_VIEWER, bound, current, &t->op) != MD_FEATURE_DISPATCH ||
        !send(user, &f, MD_SEND_ORDERED)) {
        md_terminal_clear(t, "Could not start terminal");
        return false;
    }
    t->status = "Starting…";
    return true;
}

bool md_terminal_stop(MdTerminalView *t)
{
    t->focused = t->focus_pending = false;
    if (!t->op || t->closing) return true;
    drop_input(t);
    t->closing = true;
    t->status = "Stopping…";
    const char body[] = "{\"op\":\"close\"}";
    return send_frame(t, MD_FEATURE_COMMAND, 0, 0, body, sizeof(body) - 1, MD_SEND_ORDERED);
}

static int dimension(const cJSON *json, const char *name, int lo, int hi)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(json, name);
    return cJSON_IsNumber(n) && n->valuedouble >= lo && n->valuedouble <= hi &&
        n->valuedouble == n->valueint ? n->valueint : 0;
}

bool md_terminal_receive(MdTerminalView *t, const MdFeatureFrame *f, const cJSON *json)
{
    if (!t->op || t->op->id != f->operation_id) return false;
    if (f->kind == MD_FEATURE_DATA) {
        if (!t->vt || vterm_input_write(t->vt, (const char *)f->body, f->body_len) != f->body_len)
            return false;
        /* Host libvterm owns replies to queries. Do not forward viewer replies. */
        char discard[256];
        while (vterm_output_read(t->vt, discard, sizeof(discard))) {}
        t->credit_dirty = true;
        return true;
    }
    if (f->kind == MD_FEATURE_CREDIT) return true;
    if (f->kind != MD_FEATURE_STATE) return false;
    const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "state"));
    if (!state) return false;
    if (!strcmp(state, "failed") || !strcmp(state, "closed")) {
        bool failed = !strcmp(state, "failed");
        if (!failed && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "eof"))) return false;
        if (failed || t->closing) {
            const char *code = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "code"));
            const char *status = failed ? "Host terminal failed" : "Terminal stopped";
            if (failed && code) {
                if (!strcmp(code, "cancelled")) status = "Terminal stopped";
                else if (!strcmp(code, "disarmed")) status = "Shell access was stopped on the host";
                else if (!strcmp(code, "unavailable")) status = "Terminal unavailable on the host";
                else if (!strcmp(code, "busy")) status = "Host terminal is busy";
            }
            md_terminal_clear(t, status);
        } else {
            md_feature_retire(t->op);
            t->op = NULL;
            t->focused = t->focus_pending = false;
            drop_input(t);
            t->status = "Terminal exited (EOF)";
        }
        return true;
    }
    if (!strcmp(state, "pending")) {
        t->focused = t->focus_pending = false;
        t->closing = true;
        drop_input(t);
        t->status = "Stopping…";
        return true;
    }
    if (strcmp(state, "open")) return false;
    int cols = dimension(json, "cols", MD_TERM_MIN_COLS, MD_TERM_MAX_COLS);
    int rows = dimension(json, "rows", MD_TERM_MIN_ROWS, MD_TERM_MAX_ROWS);
    if (!cols || !rows) return false;
    if (!t->vt) {
        t->vt = vterm_new(rows, cols);
        if (!t->vt) return false;
        t->screen = md_pty_vt_screen(t->vt);
        vterm_screen_reset(t->screen, 1);
        t->credit_dirty = true;
        t->sent_cols = cols;
        t->sent_rows = rows;
    } else {
        vterm_set_size(t->vt, rows, cols);
    }
    t->op->opened = true;
#ifdef __APPLE__
    if (!t->closing) t->status = "Click the terminal to type; Cmd+V pastes. Escape releases focus.";
#else
    if (!t->closing) t->status = "Click the terminal to type; Ctrl+Shift+V pastes. Escape releases focus.";
#endif
    return true;
}

void md_terminal_pump(MdTerminalView *t)
{
    if (!t->op || !t->op->opened) return;
    MdFeatureFlow *out = &t->op->flow[MD_FEATURE_HOST], *in = &t->op->flow[MD_FEATURE_VIEWER];
    if (t->credit_dirty && send_frame(t, MD_FEATURE_CREDIT, out->next, MD_FEATURE_BYTE_WINDOW,
                                      NULL, 0, MD_SEND_PROGRESS)) {
        md_feature_credit(out, false, out->next, MD_FEATURE_BYTE_WINDOW);
        t->credit_dirty = false;
    }
    if (t->closing) return;
    if (t->want_cols && (t->want_cols != t->sent_cols || t->want_rows != t->sent_rows)) {
        char body[80];
        int len = snprintf(body, sizeof(body), "{\"op\":\"resize\",\"cols\":%d,\"rows\":%d}",
                           t->want_cols, t->want_rows);
        if (send_frame(t, MD_FEATURE_COMMAND, 0, 0, body, (size_t)len, MD_SEND_ORDERED)) {
            t->sent_cols = t->want_cols;
            t->sent_rows = t->want_rows;
        }
    }
    for (;;) {
        if (t->paste) {
            size_t n = t->paste_len - t->paste_off;
            if (n > sizeof(t->input) - t->input_len) n = sizeof(t->input) - t->input_len;
            memcpy(t->input + t->input_len, t->paste + t->paste_off, n);
            t->input_len += n;
            t->paste_off += n;
            if (t->paste_off == t->paste_len) {
                free(t->paste);
                t->paste = NULL;
                t->paste_len = t->paste_off = 0;
            }
        }
        if (!t->input_len || in->cap - in->next < t->input_len ||
            !send_frame(t, MD_FEATURE_DATA, in->next, 0, t->input, t->input_len, MD_SEND_ORDERED))
            return;
        md_feature_data(in, false, in->next, t->input_len);
        t->input_len = 0;
        t->input_full = false;
    }
}

/* Append to the paste in progress; false if it would exceed the limit. */
static bool paste_append(MdTerminalView *t, const void *bytes, size_t len)
{
    const size_t limit = 2 * (size_t)MD_TERM_PASTE_MAX;
    if (t->paste_len > limit || len > limit - t->paste_len) return false;
    uint8_t *grown = realloc(t->paste, t->paste_len + len);
    if (!grown) return false;
    memcpy(grown + t->paste_len, bytes, len);
    t->paste = grown;
    t->paste_len += len;
    return true;
}

static void append(MdTerminalView *t, const char *bytes, size_t len)
{
    if (t->paste) {
        if (!paste_append(t, bytes, len)) t->input_full = true;
        return;
    }
    if (len > sizeof(t->input) - t->input_len) {
        t->input_full = true;
        return;
    }
    memcpy(t->input + t->input_len, bytes, len);
    t->input_len += len;
}

bool md_terminal_paste(MdTerminalView *t, const char *utf8)
{
    if (!t->op || !t->op->opened || t->closing || !t->vt || !utf8 || !*utf8) return false;
    size_t len = strlen(utf8);
    if (len > MD_TERM_PASTE_MAX) {
        t->status = "Paste is larger than 1 MiB; nothing was sent.";
        return false;
    }
    /* libvterm emits the brackets only while the host's terminal has
     * bracketed paste (DECSET 2004) on. */
    char open[16], close[16];
    vterm_keyboard_start_paste(t->vt);
    size_t open_len = vterm_output_read(t->vt, open, sizeof(open));
    vterm_keyboard_end_paste(t->vt);
    size_t close_len = vterm_output_read(t->vt, close, sizeof(close));
    uint8_t *chunk = malloc(open_len + len + close_len);
    if (!chunk) return false;
    memcpy(chunk, open, open_len);
    size_t n = open_len;
    /* Lines end in CR, as typed. Inside brackets, drop ESC so the text
     * cannot hold an end marker that ends the paste early and runs the rest. */
    for (size_t i = 0; i < len; ++i) {
        if ((close_len && utf8[i] == '\x1b') || (utf8[i] == '\r' && utf8[i + 1] == '\n')) continue;
        chunk[n++] = utf8[i] == '\n' ? '\r' : (uint8_t)utf8[i];
    }
    bool queued = n > open_len;
    memcpy(chunk + n, close, close_len);
    n += close_len;
    /* Input already typed goes first; keys typed during the paste follow
     * it (append()). */
    if (queued && !paste_append(t, chunk, n)) {
        t->status = "Paste not sent: out of memory or another large paste is still sending.";
        queued = false;
    }
    free(chunk);
    md_terminal_pump(t);
    return queued;
}

static bool paste_chord(SDL_Keycode sym, unsigned mods)
{
#ifdef __APPLE__
    return sym == SDLK_v && (mods & 15) == 8; /* Cmd+V */
#else
    return sym == SDLK_v && (mods & 15) == (1 | 2); /* Ctrl+Shift+V */
#endif
}

bool md_terminal_event(MdTerminalView *t, const SDL_Event *ev, unsigned mods)
{
    if (ev->type == SDL_MOUSEBUTTONDOWN) {
        t->focused = false;
        t->focus_pending = t->visible && t->op && t->op->opened && !t->closing &&
            ev->button.button == SDL_BUTTON_LEFT && ev->button.x >= t->x &&
            ev->button.y >= t->y && ev->button.x < t->x + t->w && ev->button.y < t->y + t->h;
        return t->focus_pending;
    }
    if (ev->type == SDL_WINDOWEVENT &&
        (ev->window.event == SDL_WINDOWEVENT_FOCUS_LOST || ev->window.event == SDL_WINDOWEVENT_HIDDEN ||
         ev->window.event == SDL_WINDOWEVENT_MINIMIZED || ev->window.event == SDL_WINDOWEVENT_CLOSE))
        t->focused = t->focus_pending = false;
    if (ev->type == SDL_KEYDOWN &&
        (ev->key.keysym.sym == SDLK_ESCAPE || ev->key.keysym.sym == SDLK_F1)) {
        t->focused = t->focus_pending = false;
        return false;
    }
    if (!t->focused)
        return t->focus_pending && (ev->type == SDL_KEYDOWN || ev->type == SDL_KEYUP ||
                                    ev->type == SDL_TEXTINPUT || ev->type == SDL_TEXTEDITING);
    if (ev->type == SDL_TEXTEDITING) return true;
    if (ev->type == SDL_TEXTINPUT) {
        if (!(mods & (1 | 4 | 8))) append(t, ev->text.text, strlen(ev->text.text));
        return true;
    }
    if (ev->type != SDL_KEYDOWN && ev->type != SDL_KEYUP) return false;
    SDL_Keycode sym = ev->key.keysym.sym;
    if (ev->type == SDL_KEYDOWN && paste_chord(sym, mods)) {
        char *text = SDL_GetClipboardText();
        md_terminal_paste(t, text);
        SDL_free(text);
        return true;
    }
    if (ev->type == SDL_KEYUP || (mods & 8)) return true;
    VTermModifier mod = (VTermModifier)(((mods & 1) ? VTERM_MOD_CTRL : 0) |
        ((mods & 2) ? VTERM_MOD_SHIFT : 0) | ((mods & 4) ? VTERM_MOD_ALT : 0));
    VTermKey key = VTERM_KEY_NONE;
    switch (sym) {
    case SDLK_RETURN: case SDLK_KP_ENTER: key = VTERM_KEY_ENTER; break;
    case SDLK_TAB: key = VTERM_KEY_TAB; break;
    case SDLK_BACKSPACE: key = VTERM_KEY_BACKSPACE; break;
    case SDLK_UP: key = VTERM_KEY_UP; break;
    case SDLK_DOWN: key = VTERM_KEY_DOWN; break;
    case SDLK_LEFT: key = VTERM_KEY_LEFT; break;
    case SDLK_RIGHT: key = VTERM_KEY_RIGHT; break;
    case SDLK_HOME: key = VTERM_KEY_HOME; break;
    case SDLK_END: key = VTERM_KEY_END; break;
    case SDLK_INSERT: key = VTERM_KEY_INS; break;
    case SDLK_DELETE: key = VTERM_KEY_DEL; break;
    case SDLK_PAGEUP: key = VTERM_KEY_PAGEUP; break;
    case SDLK_PAGEDOWN: key = VTERM_KEY_PAGEDOWN; break;
    default:
        if (sym >= SDLK_F2 && sym <= SDLK_F12) key = VTERM_KEY_FUNCTION(sym - SDLK_F1 + 1);
        else if ((mods & (1 | 4)) && sym >= 32 && sym < 127) {
            if ((mods & 2) && sym >= 'a' && sym <= 'z') sym -= 'a' - 'A';
            vterm_keyboard_unichar(t->vt, sym, mod);
        }
        break;
    }
    if (key != VTERM_KEY_NONE) vterm_keyboard_key(t->vt, key, mod);
    char bytes[128];
    size_t n = vterm_output_read(t->vt, bytes, sizeof(bytes));
    if (n) append(t, bytes, n);
    return true;
}


void md_terminal_resolve_focus(MdTerminalView *t, bool hovered)
{
    if (!t->focus_pending) return;
    t->focus_pending = false;
    t->focused = hovered && t->op && t->op->opened && !t->closing;
}
