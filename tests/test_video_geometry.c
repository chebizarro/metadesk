#include "video_geometry.h"
#include "input_event.h"
#include "md_test.h"
#include <limits.h>

static void rect(uint32_t fw, uint32_t fh, int ow, int oh,
                 int x, int y, int w, int h) {
    MdVideoRect r = md_video_fit(fw, fh, ow, oh);
    MD_CHECK(r.x == x && r.y == y && r.w == w && r.h == h);
}

int main(void) {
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
