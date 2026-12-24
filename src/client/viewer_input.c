#include "viewer_input.h"
#include "input_event.h"
#include "input.h"
#include <string.h>

const char *md_viewer_us_key(SDL_Scancode code) {
    static const char *const names[SDL_NUM_SCANCODES] = {
#define K(code, name) [SDL_SCANCODE_##code] = name
        K(A,"a"), K(B,"b"), K(C,"c"), K(D,"d"), K(E,"e"), K(F,"f"),
        K(G,"g"), K(H,"h"), K(I,"i"), K(J,"j"), K(K,"k"), K(L,"l"),
        K(M,"m"), K(N,"n"), K(O,"o"), K(P,"p"), K(Q,"q"), K(R,"r"),
        K(S,"s"), K(T,"t"), K(U,"u"), K(V,"v"), K(W,"w"), K(X,"x"),
        K(Y,"y"), K(Z,"z"),
        K(1,"1"), K(2,"2"), K(3,"3"), K(4,"4"), K(5,"5"), K(6,"6"),
        K(7,"7"), K(8,"8"), K(9,"9"), K(0,"0"),
        K(MINUS,"-"), K(EQUALS,"="), K(LEFTBRACKET,"["), K(RIGHTBRACKET,"]"),
        K(BACKSLASH,"\\"), K(SEMICOLON,";"), K(APOSTROPHE,"'"), K(GRAVE,"`"),
        K(COMMA,","), K(PERIOD,"."), K(SLASH,"/"),
        K(RETURN,"enter"), K(SPACE,"space"), K(TAB,"tab"), K(BACKSPACE,"backspace"),
        K(DELETE,"delete"), K(INSERT,"insert"), K(HOME,"home"), K(END,"end"),
        K(UP,"up"), K(DOWN,"down"), K(LEFT,"left"), K(RIGHT,"right"),
        K(PAGEUP,"pageup"), K(PAGEDOWN,"pagedown"), K(CAPSLOCK,"capslock"),
        K(F2,"f2"), K(F3,"f3"), K(F4,"f4"), K(F5,"f5"), K(F6,"f6"),
        K(F7,"f7"), K(F8,"f8"), K(F9,"f9"), K(F10,"f10"), K(F11,"f11"), K(F12,"f12"),
        K(LCTRL,"lctrl"), K(RCTRL,"rctrl"), K(LSHIFT,"lshift"), K(RSHIFT,"rshift"),
        K(LALT,"lalt"), K(RALT,"ralt"), K(LGUI,"lsuper"), K(RGUI,"rsuper"),
        K(KP_0,"kp0"), K(KP_1,"kp1"), K(KP_2,"kp2"), K(KP_3,"kp3"), K(KP_4,"kp4"),
        K(KP_5,"kp5"), K(KP_6,"kp6"), K(KP_7,"kp7"), K(KP_8,"kp8"), K(KP_9,"kp9"),
        K(KP_DIVIDE,"kpdivide"), K(KP_MULTIPLY,"kpmultiply"), K(KP_MINUS,"kpminus"),
        K(KP_PLUS,"kpplus"), K(KP_PERIOD,"kpdecimal"), K(KP_ENTER,"kpenter"),
        K(NUMLOCKCLEAR,"numlock"),
        K(PRINTSCREEN,"printscreen"), K(SCROLLLOCK,"scrolllock"), K(PAUSE,"pause"),
        K(APPLICATION,"menu"),
#undef K
    };
    return (unsigned)code < SDL_NUM_SCANCODES ? names[code] : NULL;
}

void md_viewer_input_release(MdViewerInput *s, bool mouse, bool keys,
                             MdViewerEmit emit, void *user) {
    if (mouse) {
        for (uint8_t b = 1; b <= 3; b++)
            if (s->buttons & (1u << b))
                emit(user, MD_INPUT_EV_BUTTON_UP, b, -1, -1, NULL);
        s->buttons = 0;
    }
    if (keys) {
        for (unsigned i = 0; i < SDL_NUM_SCANCODES; i++) {
            if (s->keys[i]) emit(user, MD_INPUT_EV_KEY_UP, 0, 0, 0, s->keys[i]);
            s->keys[i] = NULL;
        }
    }
}

void md_viewer_input_event(MdViewerInput *s, const SDL_Event *ev, bool edges,
                           bool block_mouse, bool block_keys, int16_t x, int16_t y,
                           unsigned legacy_mods, MdViewerEmit emit, void *user) {
    if (ev->type == SDL_WINDOWEVENT) {
        switch (ev->window.event) {
        case SDL_WINDOWEVENT_FOCUS_LOST:
        case SDL_WINDOWEVENT_CLOSE:
        case SDL_WINDOWEVENT_HIDDEN:
        case SDL_WINDOWEVENT_MINIMIZED:
            block_keys = true;
            /* fall through */
        case SDL_WINDOWEVENT_LEAVE:
            block_mouse = true;
            break;
        }
    }
    if (edges) md_viewer_input_release(s, block_mouse, block_keys, emit, user);

    switch (ev->type) {
    case SDL_MOUSEMOTION:
        if (!block_mouse && x >= 0 && y >= 0)
            emit(user, MD_INPUT_EV_MOVE, 0, x, y, NULL);
        break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        if (block_mouse) break;
        uint8_t b = 0;
        switch (ev->button.button) {
        case SDL_BUTTON_LEFT:   b = 1; break;
        case SDL_BUTTON_MIDDLE: b = 2; break;
        case SDL_BUTTON_RIGHT:  b = 3; break;
        default: break;
        }
        if (!b) break;
        unsigned bit = 1u << b;
        if (ev->type == SDL_MOUSEBUTTONUP) {
            if (edges && (s->buttons & bit)) {
                s->buttons &= ~bit;
                emit(user, MD_INPUT_EV_BUTTON_UP, b, x, y, NULL);
            }
        } else if (x >= 0 && y >= 0 && !(s->buttons & bit)) {
            if (edges) s->buttons |= bit;
            emit(user, edges ? MD_INPUT_EV_BUTTON_DOWN : MD_INPUT_EV_BUTTON, b, x, y, NULL);
        }
        break;
    }
    case SDL_MOUSEWHEEL:
        if (!block_mouse)
            emit(user, MD_INPUT_EV_WHEEL, 0, (int16_t)ev->wheel.x, (int16_t)ev->wheel.y, NULL);
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        if (block_keys) break;
        SDL_Scancode key = ev->key.keysym.scancode;
        if (edges) {
            const char *name = md_viewer_us_key(key);
            if (!name) break;
            if (ev->type == SDL_KEYUP) {
                if (s->keys[key]) emit(user, MD_INPUT_EV_KEY_UP, 0, 0, 0, s->keys[key]);
                s->keys[key] = NULL;
            } else if (ev->key.repeat) {
                if (s->keys[key] && md_input_key_is_repeatable(name))
                    emit(user, MD_INPUT_EV_KEY_REPEAT, 0, 0, 0, name);
            } else if (!s->keys[key]) {
                s->keys[key] = name;
                emit(user, MD_INPUT_EV_KEY_DOWN, 0, 0, 0, name);
            }
        } else if (ev->type == SDL_KEYDOWN) {
            SDL_Keycode sym = ev->key.keysym.sym;
            /* SDL's scancode-encoded keycodes are layout-independent. For
             * printable symbols preserve legacy layout-dependent lookup. */
            const char *name = NULL;
            char ascii[2] = {0, 0};
            if ((sym >= 'a' && sym <= 'z') || (sym >= '0' && sym <= '9') ||
                (sym > 0 && sym <= 127 && strchr("-=[]\\;'`,./", (char)sym))) {
                ascii[0] = (char)sym;
                name = ascii;
            } else switch (sym) {
                case SDLK_KP_ENTER: case SDLK_RETURN: name = "enter"; break;
                case SDLK_TAB: name = "tab"; break;
                case SDLK_BACKSPACE: name = "backspace"; break;
                case SDLK_SPACE: name = "space"; break;
                case SDLK_DELETE: name = "delete"; break;
                default:
                    if ((sym >= SDLK_F2 && sym <= SDLK_F12) ||
                        (sym >= SDLK_INSERT && sym <= SDLK_UP))
                        name = md_viewer_us_key(key);
                    break;
            }
            if (name) emit(user, MD_INPUT_EV_KEY, legacy_mods, 0, 0, name);
        }
        break;
    }
    }
}
