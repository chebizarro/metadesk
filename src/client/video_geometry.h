#ifndef MD_VIDEO_GEOMETRY_H
#define MD_VIDEO_GEOMETRY_H
#include <stdbool.h>
#include <stdint.h>

typedef struct { int x, y, w, h; } MdVideoRect;

/* Fit in physical drawable pixels, shared by presentation and input mapping. */
static inline MdVideoRect md_video_fit(uint32_t fw, uint32_t fh, int ow, int oh) {
    MdVideoRect r = {0};
    if (!fw || !fh || ow <= 0 || oh <= 0) return r;
    if ((uint64_t)fw * (uint32_t)oh >= (uint64_t)fh * (uint32_t)ow) {
        r.w = ow;
        r.h = (int)((uint64_t)(uint32_t)ow * fh / fw);
    } else {
        r.h = oh;
        r.w = (int)((uint64_t)(uint32_t)oh * fw / fh);
    }
    if (r.w < 1) r.w = 1;
    if (r.h < 1) r.h = 1;
    r.x = (ow - r.w) / 2;
    r.y = (oh - r.h) / 2;
    return r;
}

typedef struct { int top, left, bottom, right; } MdWindowBorders;

static inline bool md_rect_contains(MdVideoRect outer, MdVideoRect inner) {
    return outer.w > 0 && outer.h > 0 && inner.w > 0 && inner.h > 0 &&
        inner.x >= outer.x && inner.y >= outer.y &&
        (int64_t)inner.x + inner.w <= (int64_t)outer.x + outer.w &&
        (int64_t)inner.y + inner.h <= (int64_t)outer.y + outer.h;
}

/* SDL normally returns desktop coordinates. Accept a clearly display-local
 * work area only when it cannot already be a valid desktop rectangle. */
static inline MdVideoRect md_window_work_area(MdVideoRect display, MdVideoRect usable) {
    if (display.w <= 0 || display.h <= 0 || md_rect_contains(display, usable))
        return usable;
    if (md_rect_contains((MdVideoRect){0, 0, display.w, display.h}, usable)) {
        usable.x += display.x;
        usable.y += display.y;
        return usable;
    }
    return display;
}

/* Client-area geometry in SDL window units, not drawable pixels. Reserve
 * space for the entire frame, including the title bar. A zero result leaves
 * placement to the window manager (no usable display geometry). */
static inline MdVideoRect md_window_fit(uint32_t fw, uint32_t fh,
                                        MdVideoRect work, MdWindowBorders b) {
    int w = work.w - b.left - b.right;
    int h = work.h - b.top - b.bottom;
    if (!fw || !fh || w <= 0 || h <= 0) return (MdVideoRect){0};
    if (fw < (uint32_t)w) w = (int)fw;
    if (fh < (uint32_t)h) h = (int)fh;
    MdVideoRect r = md_video_fit(fw, fh, w, h);
    r.x = work.x + b.left + (work.w - b.left - b.right - r.w) / 2;
    r.y = work.y + b.top + (work.h - b.top - b.bottom - r.h) / 2;
    return r;
}

static inline bool md_window_same_rect(MdVideoRect a, MdVideoRect b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

/* Consume independent move/resize acknowledgements. A configuration outside
 * both the last observed values and the pending request is not ours. */
static inline bool md_window_acknowledge(MdVideoRect *observed, MdVideoRect requested,
                                          MdVideoRect actual) {
    if (((actual.x != observed->x || actual.y != observed->y) &&
         (actual.x != requested.x || actual.y != requested.y)) ||
        ((actual.w != observed->w || actual.h != observed->h) &&
         (actual.w != requested.w || actual.h != requested.h)))
        return false;
    *observed = actual;
    return true;
}

/* SDL input is in window points; reject bars/outside instead of edge-clamping. */
static inline bool md_video_map(uint32_t fw, uint32_t fh, int ww, int wh,
                                int ow, int oh, int wx, int wy,
                                uint32_t *fx, uint32_t *fy) {
    MdVideoRect r = md_video_fit(fw, fh, ow, oh);
    if (!fx || !fy || ww <= 0 || wh <= 0 || r.w <= 0 || r.h <= 0 ||
        wx < 0 || wy < 0 || wx >= ww || wy >= wh) return false;
    int64_t px = (int64_t)wx * ow / ww;
    int64_t py = (int64_t)wy * oh / wh;
    if (px < r.x || py < r.y || px >= (int64_t)r.x + r.w || py >= (int64_t)r.y + r.h)
        return false;
    *fx = (uint32_t)((uint64_t)(px - r.x) * fw / (uint32_t)r.w);
    *fy = (uint32_t)((uint64_t)(py - r.y) * fh / (uint32_t)r.h);
    return true;
}
#endif
