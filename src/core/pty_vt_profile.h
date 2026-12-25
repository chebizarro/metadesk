#ifndef MD_PTY_VT_PROFILE_H
#define MD_PTY_VT_PROFILE_H

#include <vterm.h>

/* UTF-8 VT screen, including DEC alternate screen. Do not install selection,
 * OSC/DCS fallback or scrollback callbacks. The pane owns any title and link
 * policy; terminal bytes never drive the host clipboard, files or GUI.
 * Do not generate replies on the viewer (the host owns the PTY input path). */
static inline VTermScreen *md_pty_vt_screen(VTerm *vt)
{
    vterm_set_utf8(vt, 1);
    VTermScreen *screen = vterm_obtain_screen(vt);
    vterm_screen_enable_altscreen(screen, 1);
    return screen;
}

#endif
