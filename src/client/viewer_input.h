#ifndef MD_VIEWER_INPUT_H
#define MD_VIEWER_INPUT_H

#include <SDL.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *keys[SDL_NUM_SCANCODES];
    uint8_t buttons;
} MdViewerInput;

typedef void (*MdViewerEmit)(void *, uint8_t kind, uint8_t detail,
                             int16_t x, int16_t y, const char *name);

/* x/y are already mapped to the displayed frame, or -1 when unmappable. */
void md_viewer_input_event(MdViewerInput *state, const SDL_Event *ev, bool edges,
                           bool block_mouse, bool block_keys, int16_t x, int16_t y,
                           unsigned legacy_mods, MdViewerEmit emit, void *user);
void md_viewer_input_release(MdViewerInput *state, bool mouse, bool keys,
                             MdViewerEmit emit, void *user);
const char *md_viewer_us_key(SDL_Scancode code);

#endif
