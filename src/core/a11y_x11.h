#ifndef MD_A11Y_X11_H
#define MD_A11Y_X11_H

#include <stdint.h>

typedef struct {
    uint32_t xid, pid;
    int x, y, width, height;
    char title[512];
} MdA11yX11Window;

/* NULL on a verified hit; otherwise a fixed, log-safe refusal reason. */
const char *md_a11y_x11_window_at(int x, int y, MdA11yX11Window *window);

const char *md_a11y_x11_gtk_window_at(uint32_t pid, const char *title, int w, int h,
                                     int x, int y, MdA11yX11Window *out);

#endif
