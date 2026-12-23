#include "video_geometry.h"
#include "input_event.h"
#include "md_test.h"
#include <limits.h>

static void rect(uint32_t fw, uint32_t fh, int ow, int oh,
                 int x, int y, int w, int h) {
    MdVideoRect r = md_video_fit(fw, fh, ow, oh);
    MD_CHECK(r.x == x && r.y == y && r.w == w && r.h == h);
}

static void window_placement(void) {
    const MdVideoRect display = {-1024, 120, 1024, 768};
    const MdVideoRect usable = {-1024, 140, 1024, 728};
    const MdWindowBorders borders = {32, 8, 8, 8};
    MdVideoRect work = md_window_work_area(display, usable);
    MD_CHECK(md_window_same_rect(work, usable));
    MD_CHECK(md_window_same_rect(md_window_work_area(display, (MdVideoRect){0, 20, 1024, 728}), usable));
    MD_CHECK(md_window_same_rect(md_window_work_area(display, (MdVideoRect){0}), display));
    MD_CHECK(md_window_same_rect(md_window_work_area((MdVideoRect){0}, usable), usable));
    MD_CHECK(md_window_same_rect(md_window_fit(1920, 1080,
                                    md_window_work_area((MdVideoRect){0}, (MdVideoRect){0}), borders),
                                 (MdVideoRect){0}));

    /* Startup request is bigger than the entire desktop. The outer window
     * must fit, not just the drawable; keep the monitor's negative origin. */
    MdVideoRect startup = md_window_fit(1920, 1080, work, borders);
    MD_CHECK(md_window_same_rect(startup, (MdVideoRect){-1016, 232, 1008, 567}));
    MD_CHECK(md_rect_contains(work, (MdVideoRect){startup.x - 8, startup.y - 32,
                                                 startup.w + 16, startup.h + 40}));
    MdVideoRect first = md_window_fit(849, 720, work, borders);
    MD_CHECK(md_window_same_rect(first, (MdVideoRect){-918, 172, 811, 688}));
    /* A resize can arrive before the move; after both have arrived,
     * a user move or resize must not be mistaken for an acknowledgement. */
    MdVideoRect observed = startup;
    MD_CHECK(md_window_acknowledge(&observed, first,
                                   (MdVideoRect){startup.x, startup.y, first.w, first.h}));
    MD_CHECK(md_window_acknowledge(&observed, first, first));
    MD_CHECK(!md_window_acknowledge(&observed, first, startup));
    MD_CHECK(!md_window_acknowledge(&observed, first,
                                    (MdVideoRect){first.x + 32, first.y, first.w, first.h}));
    MD_CHECK(!md_window_acknowledge(&observed, first,
                                    (MdVideoRect){first.x, first.y, first.w - 40, first.h}));
    MD_CHECK(md_window_same_rect(md_window_fit(849, 719, (MdVideoRect){100, 50, 1100, 820}, borders),
                                 (MdVideoRect){225, 112, 849, 719}));
    MD_CHECK(md_window_same_rect(md_window_fit(848, 720, (MdVideoRect){0, 0, 1024, 768}, borders),
                                 (MdVideoRect){88, 36, 848, 720}));
}

int main(void) {
    window_placement();
    rect(1200, 720, 1200, 720, 0, 0, 1200, 720);
    rect(1200, 720, 1600, 900, 50, 0, 1500, 900);
    rect(1200, 720, 900, 1600, 0, 530, 900, 540);
    rect(1920, 1080, 1000, 1000, 0, 219, 1000, 562);
    rect(1200, 720, 2400, 1440, 0, 0, 2400, 1440);
    rect(0, 720, 800, 600, 0, 0, 0, 0);
    rect(1200, 0, 800, 600, 0, 0, 0, 0);
    rect(1200, 720, 0, 600, 0, 0, 0, 0);
    rect(UINT32_MAX, 1, 512, 512, 0, 255, 512, 1);
    uint32_t x, y;
    MD_CHECK(md_video_map(1200, 720, 800, 450, 1600, 900, 400, 225, &x, &y));
    MD_CHECK(x == 600 && y == 360);
    MD_CHECK(md_video_map(1200, 720, 800, 450, 1600, 900, 25, 0, &x, &y));
    MD_CHECK(x == 0 && y == 0);
    MD_CHECK(md_video_map(1200, 720, 800, 450, 1600, 900, 774, 449, &x, &y));
    MD_CHECK(x == 1198 && y == 718);
    MD_CHECK(!md_video_map(1200, 720, 800, 450, 1600, 900, 24, 225, &x, &y));
    MD_CHECK(!md_video_map(1200, 720, 800, 450, 1600, 900, 775, 225, &x, &y));
    MD_CHECK(!md_video_map(1200, 720, 900, 1600, 900, 1600, 450, 529, &x, &y));
    MD_CHECK(!md_video_map(1200, 720, 900, 1600, 900, 1600, 450, 1070, &x, &y));
    MD_CHECK(md_video_map(1200, 720, 900, 1600, 900, 1600, 450, 800, &x, &y));
    MD_CHECK(x == 600 && y == 360);
    MD_CHECK(md_video_map(1200, 720, 600, 1066, 900, 1599, 300, 533, &x, &y));
    MD_CHECK(x == 600 && y == 360);
    MD_CHECK(!md_video_map(1200, 720, 800, 450, 1600, 900, -1, 1, &x, &y));
    MD_CHECK(!md_video_map(1200, 720, 800, 450, 1600, 900, 800, 1, &x, &y));
    MD_CHECK(!md_video_map(1200, 720, 0, 450, 1600, 900, 0, 1, &x, &y));
    MD_CHECK(!md_video_map(1200, 720, 800, 450, 1600, 900, 25, 0, NULL, &y));
    /* Capped portal frame in a 4:3 Windows client area. Pillarbox starts
     * outside the fitted image; the centre is not the remote origin. */
    rect(848, 720, 1024, 768, 60, 0, 904, 768);
    MD_CHECK(!md_video_map(848, 720, 1024, 768, 1024, 768, 59, 384, &x, &y));
    MD_CHECK(md_video_map(848, 720, 1024, 768, 1024, 768, 512, 384, &x, &y));
    MD_CHECK(x == 424 && y == 360);
    uint8_t payload[MD_INPUT_EVENT_MAX_LEN], kind, button;
    int16_t wire_x, wire_y;
    uint16_t wire_w, wire_h, len;
    uint32_t seq;
    const char *name;
    size_t n = md_input_event_pack(payload, sizeof(payload), MD_INPUT_EV_MOVE, 0,
                                   (int16_t)x, (int16_t)y, NULL, 0, 848, 720, 12);
    MD_CHECK(md_input_event_unpack(payload, n, &kind, &button, &wire_x, &wire_y,
                                   &name, &len, &wire_w, &wire_h, &seq) == 0);
    MD_CHECK(kind == MD_INPUT_EV_MOVE && wire_x == 424 && wire_y == 360 &&
             wire_w == 848 && wire_h == 720 && seq == 12);
    return md_test_report();
}
