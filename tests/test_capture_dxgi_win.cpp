/* metadesk — tests/test_capture_dxgi_win.cpp (md-7yc, md-346)
 *
 * Standalone Windows harness for the DXGI Desktop Duplication backend against
 * the capture HAL contract (capture.h, md-m0e):
 *
 *   test_capture_dxgi_win.exe                 SSH / session 0: pointer
 *                                             compositing and output selection
 *                                             on synthetic data, then init must
 *                                             fail cleanly (no desktop)
 *   test_capture_dxgi_win.exe --interactive   console session: the same, then
 *                                             output selection, frames, IDLE,
 *                                             timeouts, stop, loss recovery,
 *                                             and real pointer shapes
 *
 * Frames are read in memory only (never saved) and no input is injected: the
 * user's pointer is never moved. Duplication loss is simulated through the
 * backend's own loss handler, the code path DXGI_ERROR_ACCESS_LOST takes,
 * rather than by switching the user's desktop. A static desktop presents
 * nothing, and Desktop Duplication delivers nothing at all while the console
 * display is powered off (the VM console's usual state), so frame cells run
 * while the test's own small, non-activating window repaints on a timer.
 * Every test window asks for the display to be on (SC_MONITORPOWER to itself,
 * ES_DISPLAY_REQUIRED for its thread's lifetime) and waits for
 * GUID_CONSOLE_DISPLAY_STATE to report it.
 *
 * Pointer cells show a static, non-activating window around wherever the
 * pointer already is and change only that window's own cursor (SetCursor on
 * its thread), so each change is a pointer-only update. The windows never
 * take focus, send input or touch other windows.
 *
 * md-v9wt: such an update arrives before DWM repaints, so a frame can show
 * the previous software cursor still in the desktop image, or (when the
 * console powers the display off first) a pointer DXGI reports hidden at
 * 0,0. The pointer cells accept only positive evidence (the composited
 * shape exactly, or DWM's own rendering of this shape), prove pointer-only
 * delivery by the frame timestamp, and repeat stateful cells that span a
 * display power change.
 *
 * md-4dsa: while the VM console display changes power state, Desktop
 * Duplication stalls: AcquireNextFrame overruns its timeout by hundreds of
 * milliseconds and the staging Map can stall too. The test windows keep
 * re-waking the display, which the console powers off again about a second
 * later, so wall-clock cells only count samples during which the display
 * held one state (display watch below) and the test process kept being
 * scheduled (scheduling watch: on a busy host the VM's virtual CPUs stall).
 *
 * md-m5x4: GetMonitorInfoW is replaced, in this translation unit only, by a
 * fake that DPI-virtualizes a synthetic mixed-DPI layout for threads that
 * are not per-monitor aware, as Windows does, and forwards real monitors.
 * The VM has one output at 100%, so mixed DPI is covered synthetically only.
 *
 * md-jie5: the size cap's math, layouts and scaled pointer are synthetic
 * cells; the GPU scaler runs on a real device in both modes against the CPU
 * filter; the console runs capped frames, rotation, pointer and "all" cells.
 */
#include <windows.h>
#include "../src/core/win_dpi.h"

/* Physical desktop rectangles and DPI of the synthetic monitors. */
struct SyntheticMonitor {
    RECT physical;
    UINT dpi;
};
static const SyntheticMonitor synthetic_monitors[] = {
    { { 0, 0, 1920, 1080 }, 96 },         /* primary, 100% */
    { { 1920, -540, 5760, 1620 }, 144 },  /* 3840x2160 at 150%, right */
    { { -2560, 0, 0, 1440 }, 120 },       /* 2560x1440 at 125%, left */
};
static const int synthetic_monitor_count = 3;

static HMONITOR synthetic_monitor(int i) { return (HMONITOR)(INT_PTR)(0x5D000 + i); }

static bool thread_per_monitor_aware() {
    auto get = (MdGetDpiContextFn)md_win_dpi_proc(L"user32.dll", "GetThreadDpiAwarenessContext");
    auto awareness = (MdDpiContextAwarenessFn)md_win_dpi_proc(
        L"user32.dll", "GetAwarenessFromDpiAwarenessContext");
    return get && awareness && awareness(get()) == 2; /* DPI_AWARENESS_PER_MONITOR_AWARE */
}

/* What a thread that is not per-monitor aware sees: the rectangle in
 * 96-DPI logical units. */
static RECT virtualized(const SyntheticMonitor &m) {
    const RECT &p = m.physical;
    const auto s = [&](LONG v) { return (LONG)((LONGLONG)v * 96 / (LONGLONG)m.dpi); };
    return { s(p.left), s(p.top), s(p.right), s(p.bottom) };
}

static BOOL WINAPI dpi_monitor_info(HMONITOR monitor, LPMONITORINFO mi) {
    for (int i = 0; i < synthetic_monitor_count; i++) {
        if (monitor != synthetic_monitor(i)) continue;
        if (!mi || mi->cbSize < sizeof(MONITORINFO)) return FALSE;
        const SyntheticMonitor &m = synthetic_monitors[i];
        mi->rcMonitor = mi->rcWork = thread_per_monitor_aware() ? m.physical : virtualized(m);
        mi->dwFlags = i == 0 ? MONITORINFOF_PRIMARY : 0;
        return TRUE;
    }
    return GetMonitorInfoW(monitor, mi);
}

#define GetMonitorInfoW dpi_monitor_info
#include "../src/core/capture_dxgi.cpp"
#undef GetMonitorInfoW

#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    ExitProcess(1); \
} } while (0)

static double now_ms() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* ── Synthetic pointer compositing ───────────────────────────── */

struct Bgr { uint8_t b, g, r; };

struct TestFrame {
    uint32_t w, h, stride;
    std::vector<uint8_t> px;
    TestFrame(uint32_t w_, uint32_t h_, uint32_t pad, Bgr c, uint8_t a)
        : w(w_), h(h_), stride(w_ * 4 + pad), px((size_t)(w_ * 4 + pad) * h_, 0xEE) {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint8_t *p = at(x, y);
                p[0] = c.b; p[1] = c.g; p[2] = c.r; p[3] = a;
            }
    }
    uint8_t *at(uint32_t x, uint32_t y) { return px.data() + (size_t)y * stride + (size_t)x * 4; }
};

static bool px_is(const uint8_t *p, Bgr c, int tol = 0) {
    return abs(p[0] - c.b) <= tol && abs(p[1] - c.g) <= tol && abs(p[2] - c.r) <= tol;
}

static bool px_is(Bgr p, Bgr c, int tol = 0) {
    const uint8_t b[3] = { p.b, p.g, p.r };
    return px_is(b, c, tol);
}

static Bgr inverted(Bgr c) { return { (uint8_t)~c.b, (uint8_t)~c.g, (uint8_t)~c.r }; }

static Bgr blended(Bgr s, unsigned a, Bgr d) {
    auto mix = [&](uint8_t sc, uint8_t dc) {
        return (uint8_t)((sc * a + dc * (255u - a) + 127u) / 255u);
    };
    return { mix(s.b, d.b), mix(s.g, d.g), mix(s.r, d.r) };
}

static DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info(UINT type, UINT w, UINT h, UINT pitch) {
    DXGI_OUTDUPL_POINTER_SHAPE_INFO si = {};
    si.Type = type;
    si.Width = w;
    si.Height = h;
    si.Pitch = pitch;
    return si;
}

static void draw(TestFrame &f, const DXGI_OUTDUPL_POINTER_SHAPE_INFO &si,
                 const uint8_t *shape, LONG x, LONG y) {
    PointerRect r;
    if (pointer_clip(si, x, y, f.w, f.h, &r)) pointer_blend(f.px.data(), f.stride, r, shape, si, x, y);
}

/* md-dbg: where the image pixel (sx, sy) of a w x h desktop image lands in
 * the frame, per Microsoft's DXGIDesktopDuplication sample (SetDirtyVert maps
 * dirty rects the same way): the forward direction, independent of the
 * backend's inverse. */
static void sample_rotation(int turns, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h,
                            uint32_t *fx, uint32_t *fy) {
    switch (turns) {
    case 1:  *fx = h - 1 - sy; *fy = sx;         break; /* ROTATE90 */
    case 2:  *fx = w - 1 - sx; *fy = h - 1 - sy; break; /* ROTATE180 */
    case 3:  *fx = sy;         *fy = w - 1 - sx; break; /* ROTATE270 */
    default: *fx = sx;         *fy = sy;
    }
}

static void rotation_unit_tests() {
    const DXGI_MODE_ROTATION rotations[] = {
        DXGI_MODE_ROTATION_IDENTITY, DXGI_MODE_ROTATION_ROTATE90,
        DXGI_MODE_ROTATION_ROTATE180, DXGI_MODE_ROTATION_ROTATE270,
    };
    CHECK(rotation_turns(DXGI_MODE_ROTATION_UNSPECIFIED) == 0);
    /* Every pixel of odd-sized images (padded strides, one larger than a
     * 32-pixel tile) lands where the sample puts it, for all rotations. */
    for (const uint32_t w : { 5u, 37u }) {
        const uint32_t h = w == 5 ? 3 : 70, pad = 12;
        const uint32_t src_stride = w * 4 + pad;
        std::vector<uint8_t> src((size_t)src_stride * h, 0xEE);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t v = y * 1000 + x;
                memcpy(&src[(size_t)y * src_stride + x * 4], &v, 4);
            }
        for (int i = 0; i < 4; i++) {
            const int turns = rotation_turns(rotations[i]);
            CHECK(turns == i);
            uint32_t fw, fh;
            rotated_size(turns, w, h, &fw, &fh);
            CHECK(fw == (i % 2 ? h : w) && fh == (i % 2 ? w : h));
            const uint32_t dst_stride = fw * 4 + pad;
            std::vector<uint8_t> dst((size_t)dst_stride * fh, 0xEE);
            rotate_image(src.data(), src_stride, w, h, turns, dst.data(), dst_stride);
            for (uint32_t sy = 0; sy < h; sy++)
                for (uint32_t sx = 0; sx < w; sx++) {
                    uint32_t fx, fy, v;
                    sample_rotation(turns, sx, sy, w, h, &fx, &fy);
                    CHECK(fx < fw && fy < fh);
                    memcpy(&v, &dst[(size_t)fy * dst_stride + fx * 4], 4);
                    CHECK(v == sy * 1000 + sx);
                }
            for (uint32_t y = 0; y < fh; y++) /* padding untouched */
                for (uint32_t b = fw * 4; b < dst_stride; b++)
                    CHECK(dst[(size_t)y * dst_stride + b] == 0xEE);
            /* Turning back by the remaining quarter turns restores the image. */
            std::vector<uint8_t> back((size_t)src_stride * h, 0xEE);
            rotate_image(dst.data(), dst_stride, fw, fh, (4 - turns) % 4, back.data(), src_stride);
            CHECK(back == src);
        }
    }
    /* ROTATE90 turns the image clockwise: its top-left is the frame's top-right. */
    uint32_t fx, fy;
    sample_rotation(1, 0, 0, 1920, 1080, &fx, &fy);
    CHECK(fx == 1079 && fy == 0);

    /* The frame is sized in desktop orientation; only rotated outputs get a
     * CPU frame. */
    MdCaptureCtx ctx = {};
    DxgiState st = {};
    st.count = 1;
    st.out[0].rect = { 0, 0, 1920, 1080 };
    for (const DXGI_MODE_ROTATION r : rotations) {
        output_configure(&st.out[0], 1920, 1080, r);
        CHECK(SUCCEEDED(frame_layout(&ctx, &st)));
        const bool portrait = r == DXGI_MODE_ROTATION_ROTATE90 || r == DXGI_MODE_ROTATION_ROTATE270;
        CHECK(st.out[0].image_w == 1920 && st.out[0].image_h == 1080);
        CHECK(ctx.width == (portrait ? 1080u : 1920u) && ctx.height == (portrait ? 1920u : 1080u));
        CHECK(st.width == ctx.width && st.height == ctx.height);
        CHECK(st.canvas_mode == (r != DXGI_MODE_ROTATION_IDENTITY));
        CHECK(st.canvas_cap >= 1920u * 1080 * 4);
    }
    free(st.canvas);
    puts("PASS rotation: all four rotations match Microsoft's sample mapping (tiles, padding, "
         "inverse), frames sized in desktop orientation");
}

/* md-246: several outputs composed into one frame. */
static void all_outputs_unit_tests() {
    CHECK(output_is_all("all") && output_is_all("ALL") && output_is_all("All"));
    CHECK(!output_is_all(nullptr) && !output_is_all("") && !output_is_all("all1") &&
          !output_is_all("0") && !output_is_all("al"));

    /* Layout: primary 1920x1080 at (0,0); a 2560x1440 output above-left at
     * (-2560,-200); a portrait output (ROTATE90 of a 1920x1080 image) right
     * of the primary with an 80-pixel gap, at (2000,100). */
    {
        MdCaptureCtx ctx = {};
        DxgiState st = {};
        st.count = 3;
        st.all = true;
        st.out[0].rect = { 0, 0, 1920, 1080 };
        output_configure(&st.out[0], 1920, 1080, DXGI_MODE_ROTATION_IDENTITY);
        st.out[1].rect = { -2560, -200, 0, 1240 };
        output_configure(&st.out[1], 2560, 1440, DXGI_MODE_ROTATION_IDENTITY);
        st.out[2].rect = { 2000, 100, 3080, 2020 };
        output_configure(&st.out[2], 1920, 1080, DXGI_MODE_ROTATION_ROTATE90);
        CHECK(SUCCEEDED(frame_layout(&ctx, &st)));
        CHECK(st.canvas_mode && ctx.width == 5640 && ctx.height == 2220);
        CHECK(ctx.output_rect.x == -2560 && ctx.output_rect.y == -200 &&
              ctx.output_rect.width == 5640 && ctx.output_rect.height == 2220);
        CHECK(st.out[0].frame_x == 2560 && st.out[0].frame_y == 200);
        CHECK(st.out[1].frame_x == 0 && st.out[1].frame_y == 0);
        CHECK(st.out[2].frame_x == 4560 && st.out[2].frame_y == 300 &&
              st.out[2].width == 1080 && st.out[2].height == 1920);
        free(st.canvas);
    }

    /* Composition, pixel for pixel: A 4x3 at (0,0), B 2x2 at (-3,-1), and C a
     * 3x2 image rotated 90 degrees (a 2x3 region) at (6,0). The frame is
     * (-3,-1) 11x4; everything outside the three regions stays opaque black. */
    {
        MdCaptureCtx ctx = {};
        DxgiState st = {};
        st.count = 3;
        st.all = true;
        const DXGI_MODE_ROTATION rot[3] = { DXGI_MODE_ROTATION_IDENTITY,
            DXGI_MODE_ROTATION_IDENTITY, DXGI_MODE_ROTATION_ROTATE90 };
        const uint32_t iw[3] = { 4, 2, 3 }, ih[3] = { 3, 2, 2 };
        const LONG ox[3] = { 0, -3, 6 }, oy[3] = { 0, -1, 0 };
        for (int i = 0; i < 3; i++) {
            output_configure(&st.out[i], iw[i], ih[i], rot[i]);
            st.out[i].rect = { ox[i], oy[i], ox[i] + (LONG)st.out[i].width,
                               oy[i] + (LONG)st.out[i].height };
        }
        CHECK(SUCCEEDED(frame_layout(&ctx, &st)));
        CHECK(ctx.width == 11 && ctx.height == 4 && ctx.output_rect.x == -3 &&
              ctx.output_rect.y == -1);
        std::vector<uint32_t> expect(11 * 4, 0xFF000000u);
        std::vector<uint8_t> first; /* output A's image, re-sent below */
        for (int i = 0; i < 3; i++) {
            const uint32_t pitch = iw[i] * 4 + 8; /* padded rows */
            std::vector<uint8_t> image((size_t)pitch * ih[i], 0xEE);
            for (uint32_t y = 0; y < ih[i]; y++)
                for (uint32_t x = 0; x < iw[i]; x++) {
                    const uint32_t v = (uint32_t)(i + 1) << 16 | y << 8 | x;
                    memcpy(&image[(size_t)y * pitch + x * 4], &v, 4);
                    uint32_t fx, fy;
                    sample_rotation(st.out[i].turns, x, y, iw[i], ih[i], &fx, &fy);
                    expect[(st.out[i].frame_y + fy) * 11 + st.out[i].frame_x + fx] = v;
                }
            output_blit(&st, st.out[i], image.data(), pitch);
            if (i == 0) first = image;
        }
        CHECK(memcmp(st.canvas, expect.data(), expect.size() * 4) == 0);

        /* A pointer drawn over B is taken off before A's next image lands, so
         * B's pixels come back and the save-under stays valid. */
        uint8_t shape[2 * 2 * 4];
        memset(shape, 0xFF, sizeof(shape)); /* opaque white */
        PointerState &p = st.pointer;
        p.shape = shape;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 2, 2, 8);
        p.has_shape = p.visible = true;
        p.x = 0;
        p.y = 0;
        CHECK(pointer_composite(&p, st.canvas, 11 * 4, st.scale) && p.under_rect.w == 2);
        CHECK(memcmp(st.canvas, expect.data(), expect.size() * 4) != 0);
        const RECT patch = { 1, 1, 3, 2 };
        Damage damage = {};
        CHECK(!damage.add({ -1, 0, 1, 1 }, 4, 3));
        CHECK(!damage.add({ 0, 0, 5, 1 }, 4, 3));
        CHECK(damage.add(patch, 4, 3));
        CHECK(!damage.add({ 0, 0, 4, 3 }, 4, 3));
        CHECK(damage.count == 1);
        const uint32_t pitch = iw[0] * 4 + 8;
        memset(first.data(), 0x5A, first.size()); /* Only the patch is valid staging data. */
        for (LONG x = patch.left; x < patch.right; x++)
            expect[(st.out[0].dst_y + patch.top) * 11 + st.out[0].dst_x + x] = 0x5A5A5A5Au;
        output_blit(&st, st.out[0], first.data(), pitch, &damage.rects[0]);
        CHECK(p.under_rect.w == 0 && memcmp(st.canvas, expect.data(), expect.size() * 4) == 0);
        free(p.under);
        p.shape = nullptr;
        free(st.canvas);
    }
    puts("PASS all outputs: bounding-rectangle layout (negative origin, gap, portrait), "
         "pixel-exact composition with black gaps, pointer save-under across outputs");

    /* Pointer ownership: output 1's region starts at (50,10) in a 100x100
     * frame. A "not visible" report only counts from the output that placed
     * the pointer, and the newer of two visible reports wins. */
    {
        PointerState p = {};
        uint8_t shape[4 * 4 * 4] = {};
        p.shape = shape;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 16);
        p.has_shape = true;
        auto report = [&](UINT output, BOOL visible, LONG x, LONG y, LONGLONG when) {
            DXGI_OUTDUPL_FRAME_INFO info = {};
            info.LastMouseUpdateTime.QuadPart = when;
            info.PointerPosition.Visible = visible;
            info.PointerPosition.Position = { x, y };
            PointerRect r;
            const bool drawn = pointer_drawn(&p, 100, 100, &r);
            const LONG ox = output ? 50 : 0, oy = output ? 10 : 0;
            return pointer_apply(&p, info, output, ox, oy, drawn, false, 100, 100);
        };
        CHECK(report(1, TRUE, 5, 5, 10) && p.visible && p.x == 55 && p.y == 15 && p.owner == 1);
        CHECK(!report(0, FALSE, 0, 0, 11) && p.visible && p.x == 55);  /* not on output 0 */
        CHECK(report(0, TRUE, 3, 4, 12) && p.x == 3 && p.y == 4 && p.owner == 0); /* moved over */
        CHECK(!report(1, TRUE, 6, 6, 11) && p.x == 3);                 /* older than output 0's */
        CHECK(!report(1, FALSE, 0, 0, 13) && p.visible);              /* not on output 1 */
        CHECK(report(0, FALSE, 0, 0, 14) && !p.visible);              /* hidden by its owner */
        CHECK(report(1, TRUE, 0, 0, 15) && p.visible && p.x == 50 && p.y == 10 && p.owner == 1);
        CHECK(!report(1, TRUE, 9, 9, 0) && p.x == 50);                 /* stale position */
    }
    puts("PASS pointer across outputs: owner-only hide, newer visible report wins, offsets");
}

/* md-m5x4: output rectangles are physical on a mixed-DPI desktop even on a
 * thread that is not per-monitor aware, so "all" composes each output's
 * physical-size image into a region of exactly that size and the published
 * rectangle is the physical bounding rectangle SendInput targets. */
static void dpi_unit_tests() {
    typedef HANDLE(WINAPI * SetThreadContext)(HANDLE);
    auto set_thread = (SetThreadContext)md_win_dpi_proc(L"user32.dll", "SetThreadDpiAwarenessContext");
    CHECK(set_thread); /* Windows 10 1607+ */
    const HANDLE before = set_thread(MD_DPI_CONTEXT_UNAWARE);
    CHECK(before && !thread_per_monitor_aware());

    /* The fake virtualizes, as Windows does, so a query outside the
     * backend's per-monitor scope would be caught. */
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    CHECK(dpi_monitor_info(synthetic_monitor(1), &mi));
    CHECK(mi.rcMonitor.left == 1280 && mi.rcMonitor.top == -360 && mi.rcMonitor.right == 3840);

    MdCaptureCtx ctx = {};
    DxgiState st = {};
    st.count = 3;
    st.all = true;
    for (int i = 0; i < 3; i++) {
        const SyntheticMonitor &m = synthetic_monitors[i];
        DXGI_OUTPUT_DESC d = {};
        d.Monitor = synthetic_monitor(i);
        d.DesktopCoordinates = virtualized(m); /* what DXGI reports to this thread */
        d.AttachedToDesktop = TRUE;
        st.out[i].rect = output_physical_rect(d);
        CHECK(!thread_per_monitor_aware()); /* the scope restored the context */
        CHECK(EqualRect(&st.out[i].rect, &m.physical));
        /* Desktop Duplication images are physical: the mode is the
         * rectangle's size, so the image fills its region exactly. */
        output_configure(&st.out[i], (uint32_t)(m.physical.right - m.physical.left),
                         (uint32_t)(m.physical.bottom - m.physical.top), DXGI_MODE_ROTATION_IDENTITY);
    }
    /* A monitor the fake does not know (none) falls back to DXGI's own. */
    {
        DXGI_OUTPUT_DESC d = {};
        d.DesktopCoordinates = { 7, 8, 9, 10 };
        const RECT r = output_physical_rect(d);
        CHECK(r.left == 7 && r.bottom == 10);
    }
    CHECK(SUCCEEDED(frame_layout(&ctx, &st)));
    /* Bounding rectangle (-2560,-540) to (5760,1620). */
    CHECK(ctx.width == 8320 && ctx.height == 2160);
    CHECK(ctx.output_rect.x == -2560 && ctx.output_rect.y == -540 &&
          ctx.output_rect.width == 8320 && ctx.output_rect.height == 2160);
    CHECK(st.out[0].frame_x == 2560 && st.out[0].frame_y == 540);
    CHECK(st.out[1].frame_x == 4480 && st.out[1].frame_y == 0 && st.out[1].width == 3840);
    CHECK(st.out[2].frame_x == 0 && st.out[2].frame_y == 540 && st.out[2].width == 2560);
    /* Adjacent outputs abut without overlap: the 150% output starts where
     * the primary's region ends, in frame and desktop pixels alike. */
    CHECK(st.out[0].frame_x + st.out[0].width == st.out[1].frame_x);
    CHECK(st.out[2].frame_x + st.out[2].width == st.out[0].frame_x);
    /* A UIA point on the 150% output (physical, from a per-monitor aware
     * process) is its frame pixel: frame = global - output_rect origin. */
    const LONG gx = 1920 + 1000, gy = -540 + 700;
    CHECK(gx - ctx.output_rect.x == (LONG)st.out[1].frame_x + 1000 &&
          gy - ctx.output_rect.y == (LONG)st.out[1].frame_y + 700);
    free(st.canvas);

    set_thread(before);
    puts("PASS mixed DPI (synthetic): physical output rects from a DPI-unaware thread, "
         "'all' regions abut, UIA physical points map to frame pixels");
}

/* ── Size cap (md-jie5) ──────────────────────────────────────── */

/* Deterministic pseudo-random bytes. */
static uint32_t lcg(uint32_t *s) {
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

/* A single-output layout: an image of w x h shown with rotation r at the
 * desktop origin, laid out under a max_w x max_h cap. */
static void layout_one(MdCaptureCtx *ctx, DxgiState *st, uint32_t w, uint32_t h,
                       DXGI_MODE_ROTATION r, uint32_t max_w, uint32_t max_h) {
    ctx->config.max_width = max_w;
    ctx->config.max_height = max_h;
    st->count = 1;
    st->all = false;
    output_configure(&st->out[0], w, h, r);
    st->out[0].rect = { 0, 0, (LONG)st->out[0].width, (LONG)st->out[0].height };
    CHECK(SUCCEEDED(frame_layout(ctx, st)));
}

static void size_cap_unit_tests() {
    /* Coordinates: round half up, negatives too (a pointer left of the
     * frame); identity without a cap. */
    CHECK(scale_coord(0, 1000, 500) == 0 && scale_coord(1000, 1000, 500) == 500);
    CHECK(scale_coord(3, 2, 1) == 2 && scale_coord(1, 2, 1) == 1 && scale_coord(-1, 2, 1) == 0);
    CHECK(scale_coord(-3, 2, 1) == -1 && scale_coord(-4, 2, 1) == -2);
    CHECK(scale_coord(-3, 1000, 500) == -1 && scale_coord(-1, 1000, 500) == 0);
    for (LONG v : { -40L, -1L, 0L, 1L, 767L, 768L, 5000L }) CHECK(scale_coord(v, 768, 768) == v);
    CHECK(scale_length(32, 1024, 640) == 20 && scale_length(32, 768, 300) == 13);
    CHECK(scale_length(1, 1000, 1) == 1); /* never 0 */
    uint32_t s0, n0, s1, n1;
    scale_span(0, 2560, 5640, 2820, &s0, &n0);
    scale_span(2560, 4480, 5640, 2820, &s1, &n1);
    CHECK(s0 == 0 && n0 == 1280 && s1 == 1280 && n1 == 960 && s0 + n0 == s1); /* abut */
    scale_span(10, 11, 1000, 10, &s0, &n0);  /* thinner than a pixel */
    CHECK(s0 == 0 && n0 == 1);
    scale_span(999, 1000, 1000, 10, &s0, &n0); /* ... at the far edge */
    CHECK(s0 == 9 && n0 == 1);
    CHECK(point_source(0, 2, 4) == 1 && point_source(1, 2, 4) == 3);
    CHECK(point_source(0, 13, 32) == 1 && point_source(12, 13, 32) == 30);
    for (uint32_t i = 0; i < 7; i++) CHECK(point_source(i, 7, 7) == i);

    /* Area averaging: 3x1 -> 2x1 weighs the middle pixel half to each side;
     * 2x2 -> 1x1 is the mean; uniform stays uniform; same size is a copy. */
    {
        const uint8_t row[3 * 4] = { 0, 30, 90, 255,  60, 60, 60, 255,  120, 90, 30, 255 };
        uint8_t out[2 * 4];
        area_scale(row, sizeof(row), 3, 1, out, sizeof(out), 2, 1);
        CHECK(out[0] == 20 && out[1] == 40 && out[2] == 80 && out[3] == 255);
        CHECK(out[4] == 100 && out[5] == 80 && out[6] == 40);
        const uint8_t quad[2 * 2 * 4] = { 0, 0, 0, 0,  100, 0, 0, 0,  0, 200, 0, 0,  3, 0, 255, 255 };
        uint8_t one[4];
        area_scale(quad, 8, 2, 2, one, 4, 1, 1);
        CHECK(one[0] == 26 && one[1] == 50 && one[2] == 64 && one[3] == 64);
        std::vector<uint8_t> flat(37 * 23 * 4), reduced(16 * 10 * 4);
        for (size_t i = 0; i < flat.size(); i += 4) {
            flat[i] = 10; flat[i + 1] = 100; flat[i + 2] = 200; flat[i + 3] = 255;
        }
        area_scale(flat.data(), 37 * 4, 37, 23, reduced.data(), 16 * 4, 16, 10);
        for (size_t i = 0; i < reduced.size(); i += 4)
            CHECK(reduced[i] == 10 && reduced[i + 1] == 100 && reduced[i + 2] == 200 && reduced[i + 3] == 255);
        uint32_t seed = 7;
        std::vector<uint8_t> noise(9 * 5 * 4 + 5 * 12), copy(9 * 5 * 4);
        for (uint8_t &b : noise) b = (uint8_t)lcg(&seed);
        area_scale(noise.data(), 9 * 4 + 12, 9, 5, copy.data(), 9 * 4, 9, 5);
        for (uint32_t y = 0; y < 5; y++)
            CHECK(memcmp(&copy[y * 9 * 4], &noise[y * (9 * 4 + 12)], 9 * 4) == 0);
    }
    puts("PASS size cap math: rounding (negatives), abutting and thin spans, point and area "
         "sampling (weights, mean, uniform, identity)");

    /* Layout: the cap fits the frame (aspect kept) and the copy is the
     * image scaled to its region; the output rectangle stays physical. */
    {
        MdCaptureCtx ctx = {};
        DxgiState st = {};
        layout_one(&ctx, &st, 1920, 1080, DXGI_MODE_ROTATION_IDENTITY, 1280, 0);
        CHECK(ctx.width == 1280 && ctx.height == 720 && st.width == 1280 && st.height == 720);
        CHECK(st.scale.from_w == 1920 && st.scale.from_h == 1080 && !scale_is_identity(st.scale));
        CHECK(st.out[0].copy_w == 1280 && st.out[0].copy_h == 720 && output_scaled(st.out[0]));
        CHECK(st.out[0].dst_x == 0 && st.out[0].dst_y == 0 && !st.canvas_mode);
        CHECK(ctx.output_rect.width == 1920 && ctx.output_rect.height == 1080);
        /* A cap the frame fits, or none: nothing is scaled. */
        for (const uint32_t cap : { 0u, 1920u, 4000u }) {
            layout_one(&ctx, &st, 1920, 1080, DXGI_MODE_ROTATION_IDENTITY, cap, cap);
            CHECK(scale_is_identity(st.scale) && !output_scaled(st.out[0]));
            CHECK(ctx.width == 1920 && ctx.height == 1080 && st.out[0].copy_w == 1920);
        }
        layout_one(&ctx, &st, 1920, 1080, DXGI_MODE_ROTATION_IDENTITY, 0, 1080);
        CHECK(scale_is_identity(st.scale));
        /* Odd ratio: 1024x768 into 700x700 is 700x525 (aspect 4:3 kept). */
        layout_one(&ctx, &st, 1024, 768, DXGI_MODE_ROTATION_IDENTITY, 700, 700);
        CHECK(ctx.width == 700 && ctx.height == 525 && st.out[0].copy_w == 700);
        /* Rotated: the cap applies in desktop orientation, the copy stays in
         * the image's native orientation (CPU-rotated into the frame). */
        layout_one(&ctx, &st, 1920, 1080, DXGI_MODE_ROTATION_ROTATE90, 0, 960);
        CHECK(ctx.width == 540 && ctx.height == 960 && st.canvas_mode);
        CHECK(st.out[0].copy_w == 960 && st.out[0].copy_h == 540);
        CHECK(st.canvas_cap >= 540u * 960 * 4);
        layout_one(&ctx, &st, 1024, 768, DXGI_MODE_ROTATION_ROTATE270, 640, 0);
        CHECK(ctx.width == 640 && ctx.height == 853 && st.out[0].copy_w == 853 &&
              st.out[0].copy_h == 640);
        free(st.canvas);
    }
    /* "all": the bounding frame is capped and every region follows it, the
     * edges shared by abutting outputs staying shared. */
    {
        MdCaptureCtx ctx = {};
        ctx.config.max_width = 2820;
        DxgiState st = {};
        st.count = 3;
        st.all = true;
        st.out[0].rect = { 0, 0, 1920, 1080 };
        output_configure(&st.out[0], 1920, 1080, DXGI_MODE_ROTATION_IDENTITY);
        st.out[1].rect = { -2560, -200, 0, 1240 };
        output_configure(&st.out[1], 2560, 1440, DXGI_MODE_ROTATION_IDENTITY);
        st.out[2].rect = { 2000, 100, 3080, 2020 };
        output_configure(&st.out[2], 1920, 1080, DXGI_MODE_ROTATION_ROTATE90);
        CHECK(SUCCEEDED(frame_layout(&ctx, &st)));
        CHECK(ctx.width == 2820 && ctx.height == 1110 && st.canvas_mode);
        CHECK(ctx.output_rect.x == -2560 && ctx.output_rect.width == 5640 &&
              ctx.output_rect.height == 2220);
        CHECK(st.out[1].dst_x == 0 && st.out[1].dst_y == 0 && st.out[1].copy_w == 1280 &&
              st.out[1].copy_h == 720);
        CHECK(st.out[0].dst_x == 1280 && st.out[0].dst_y == 100 && st.out[0].copy_w == 960 &&
              st.out[0].copy_h == 540);
        CHECK(st.out[2].dst_x == 2280 && st.out[2].dst_y == 150 && st.out[2].copy_w == 960 &&
              st.out[2].copy_h == 540); /* a 540x960 region, native 960x540 */
        free(st.canvas);
    }
    /* Random rows of abutting outputs (some rotated, with gaps) under random
     * caps: regions are never empty, stay inside the frame, and abut where
     * the outputs do. */
    {
        uint32_t seed = 12345;
        for (int round = 0; round < 300; round++) {
            MdCaptureCtx ctx = {};
            DxgiState st = {};
            st.all = true;
            st.count = 1 + lcg(&seed) % 4;
            LONG x = -(LONG)(lcg(&seed) % 2000);
            bool abut[MAX_OUTPUTS] = {};
            for (UINT i = 0; i < st.count; i++) {
                const DXGI_MODE_ROTATION r = lcg(&seed) % 3 ? DXGI_MODE_ROTATION_IDENTITY
                                                            : DXGI_MODE_ROTATION_ROTATE90;
                output_configure(&st.out[i], 1 + lcg(&seed) % 700, 1 + lcg(&seed) % 500, r);
                abut[i] = i > 0 && lcg(&seed) % 2;
                if (i > 0 && !abut[i]) x += 1 + lcg(&seed) % 200;
                const LONG y = (LONG)(lcg(&seed) % 300) - 150;
                st.out[i].rect = { x, y, x + (LONG)st.out[i].width, y + (LONG)st.out[i].height };
                x += (LONG)st.out[i].width;
            }
            ctx.config.max_width = lcg(&seed) % 2 ? 1 + lcg(&seed) % 2000 : 0;
            ctx.config.max_height = !ctx.config.max_width || lcg(&seed) % 2 ? 1 + lcg(&seed) % 1000 : 0;
            CHECK(SUCCEEDED(frame_layout(&ctx, &st)));
            uint32_t fit_w, fit_h;
            CHECK(md_capture_fit_size(st.scale.from_w, st.scale.from_h, ctx.config.max_width,
                                      ctx.config.max_height, &fit_w, &fit_h) == 0);
            CHECK(ctx.width == fit_w && ctx.height == fit_h);
            CHECK(ctx.width <= st.scale.from_w && ctx.height <= st.scale.from_h);
            for (UINT i = 0; i < st.count; i++) {
                const OutputDup &o = st.out[i];
                uint32_t rw, rh;
                rotated_size(o.turns, o.copy_w, o.copy_h, &rw, &rh);
                CHECK(rw >= 1 && rh >= 1 && rw <= o.width && rh <= o.height);
                CHECK(o.dst_x + rw <= ctx.width && o.dst_y + rh <= ctx.height);
                if (abut[i]) {
                    const OutputDup &l = st.out[i - 1];
                    uint32_t lw, lh;
                    rotated_size(l.turns, l.copy_w, l.copy_h, &lw, &lh);
                    CHECK(l.dst_x + lw == o.dst_x || (lw == 1 && l.dst_x == o.dst_x) ||
                          (rw == 1 && l.dst_x + lw == o.dst_x + 1)); /* thin regions */
                }
            }
            free(st.canvas);
        }
    }
    puts("PASS size cap layout: fit (aspect, never up), copies in native orientation, "
         "rotation, 'all' regions abut and stay inside the frame (300 random layouts)");

    /* Pointer shapes scaled like the frame: colour area averaged, monochrome
     * and masked colour point sampled, each keeping its type. */
    {
        PointerState p = {};
        const FrameScale half = { 100, 100, 50, 50 };
        /* Colour 4x4: quadrants red, clear, 50% blue, white. */
        uint8_t color[4 * 4 * 4];
        for (uint32_t y = 0; y < 4; y++)
            for (uint32_t x = 0; x < 4; x++) {
                const int q = (y >= 2) * 2 + (x >= 2);
                const uint8_t px[4][4] = { { 0, 0, 255, 255 }, { 0, 0, 0, 0 },
                                           { 128, 0, 0, 128 }, { 255, 255, 255, 255 } };
                memcpy(&color[(y * 4 + x) * 4], px[q], 4);
            }
        p.shape = color;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 16);
        p.shape_info.HotSpot = { 3, 1 };
        CHECK(pointer_scale_shape(&p, half) && p.drawn_valid);
        CHECK(p.drawn_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR && p.drawn_info.Width == 2 &&
              p.drawn_info.Height == 2 && p.drawn_info.Pitch == 8);
        CHECK(p.drawn_info.HotSpot.x == 2 && p.drawn_info.HotSpot.y == 1);
        const uint8_t want[2 * 2 * 4] = { 0, 0, 255, 255,  0, 0, 0, 0,  128, 0, 0, 128,  255, 255, 255, 255 };
        CHECK(memcmp(p.drawn, want, sizeof(want)) == 0);
        /* Monochrome 8x8 (AND rows 0-7, XOR rows 8-15) to 4x4: every other
         * column and row, from the pixel under each centre. */
        uint8_t mono[16];
        for (int y = 0; y < 8; y++) {
            mono[y] = (uint8_t)(y % 2 ? 0x55 : 0x0F);       /* AND */
            mono[8 + y] = (uint8_t)(y < 4 ? 0xF0 : 0x33);   /* XOR */
        }
        p.shape = mono;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 8, 16, 1);
        CHECK(pointer_scale_shape(&p, half));
        CHECK(p.drawn_info.Width == 4 && p.drawn_info.Height == 8 && p.drawn_info.Pitch == 1 &&
              pointer_shape_height(p.drawn_info) == 4);
        CHECK(pointer_shape_valid(p.drawn_info, 8));
        /* Rows 1, 3, 5, 7 and columns 1, 3, 5, 7: AND 0x55 -> 1111, XOR rows
         * 1, 3 of 0xF0 -> 1100, rows 5, 7 of 0x33 -> 0101. */
        for (int y = 0; y < 4; y++) CHECK(p.drawn[y] == 0xF0);
        CHECK(p.drawn[4] == 0xC0 && p.drawn[5] == 0xC0 && p.drawn[6] == 0x50 && p.drawn[7] == 0x50);
        /* Masked colour 4x2 to 2x1: point sampled, alpha (the operation) kept. */
        uint8_t masked[4 * 2 * 4] = {
            1, 1, 1, 0,  2, 2, 2, 0xFF,  3, 3, 3, 0,  4, 4, 4, 0xFF,
            5, 5, 5, 0,  6, 6, 6, 0xFF,  7, 7, 7, 0,  8, 8, 8, 0xFF };
        p.shape = masked;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR, 4, 2, 16);
        CHECK(pointer_scale_shape(&p, half));
        CHECK(p.drawn_info.Width == 2 && p.drawn_info.Height == 1);
        CHECK(memcmp(p.drawn, &masked[(4 + 1) * 4], 4) == 0 && memcmp(p.drawn + 4, &masked[(4 + 3) * 4], 4) == 0);
        free(p.drawn);
    }
    /* Composited at the scaled position on a half-size frame; hiding it
     * restores the frame exactly, also partly off its left edge. */
    {
        const Bgr bg = { 10, 100, 200 };
        TestFrame f(50, 50, 4, bg, 255);
        const std::vector<uint8_t> original = f.px;
        uint8_t shape[4 * 4 * 4];
        for (size_t i = 0; i < sizeof(shape); i += 4) {
            shape[i] = 1; shape[i + 1] = 2; shape[i + 2] = 3; shape[i + 3] = 0xFF;
        }
        PointerState p = {};
        p.visible = p.has_shape = true;
        p.shape = shape;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 16);
        const FrameScale half = { 100, 100, 50, 50 };
        p.x = 21; p.y = 30;                    /* -> (11, 15), 2x2 */
        CHECK(pointer_composite(&p, f.px.data(), f.stride, half));
        CHECK(p.under_rect.x == 11 && p.under_rect.y == 15 && p.under_rect.w == 2 && p.under_rect.h == 2);
        for (uint32_t y = 14; y < 18; y++)
            for (uint32_t x = 10; x < 14; x++)
                CHECK(px_is(f.at(x, y), x >= 11 && x < 13 && y >= 15 && y < 17 ? Bgr{ 1, 2, 3 } : bg));
        p.x = -3; p.y = 0;                     /* -> (-1, 0): one column on the frame */
        CHECK(pointer_composite(&p, f.px.data(), f.stride, half));
        CHECK(p.under_rect.x == 0 && p.under_rect.w == 1 && px_is(f.at(0, 1), { 1, 2, 3 }) &&
              px_is(f.at(1, 1), bg) && px_is(f.at(11, 15), bg));
        p.visible = false;
        CHECK(pointer_composite(&p, f.px.data(), f.stride, half));
        CHECK(f.px == original && p.under_rect.w == 0);
        /* A new layout drops the scaled shape and the save-under. */
        MdCaptureCtx ctx = {};
        DxgiState st = {};
        st.pointer.drawn_valid = true;
        st.pointer.under_rect = { 1, 1, 1, 1 };
        layout_one(&ctx, &st, 64, 64, DXGI_MODE_ROTATION_IDENTITY, 32, 0);
        CHECK(!st.pointer.drawn_valid && st.pointer.under_rect.w == 0);
        free(p.under);
        free(p.drawn);
    }
    puts("PASS size cap pointer: shapes scaled per type (area / point sampled), composited at "
         "the scaled position, save-under exact, reset on a new layout");
}

/* The GPU pass against area_scale on a real D3D11 device (session 0 has
 * one too: the render-only Basic Render Driver), sampling the image directly
 * and through the copy an unbindable image needs; then its cost. */
static void gpu_scale_tests() {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *dc = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, nullptr, &dc);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                               D3D11_SDK_VERSION, &device, nullptr, &dc);
    CHECK(SUCCEEDED(hr));
    IDXGIDevice *dxgi = nullptr;
    IDXGIAdapter *adapter = nullptr;
    DXGI_ADAPTER_DESC ad = {};
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi)) &&
        SUCCEEDED(dxgi->GetAdapter(&adapter)))
        adapter->GetDesc(&ad);
    safe_release(adapter);
    safe_release(dxgi);
    printf("GPU scaler on \"%ls\", feature level 0x%x\n", ad.Description,
           (unsigned)device->GetFeatureLevel());

    auto texture = [&](uint32_t w, uint32_t h, UINT bind, D3D11_USAGE usage, UINT cpu,
                       const uint8_t *data) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.Usage = usage;
        d.BindFlags = bind;
        d.CPUAccessFlags = cpu;
        D3D11_SUBRESOURCE_DATA init = { data, w * 4, 0 };
        ID3D11Texture2D *t = nullptr;
        CHECK(SUCCEEDED(device->CreateTexture2D(&d, data ? &init : nullptr, &t)));
        return t;
    };
    /* Read a texture back through a staging copy. */
    auto read = [&](ID3D11Texture2D *t, uint32_t w, uint32_t h, std::vector<uint8_t> *out) {
        ID3D11Texture2D *staging = texture(w, h, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, nullptr);
        dc->CopyResource(staging, t);
        D3D11_MAPPED_SUBRESOURCE m = {};
        CHECK(SUCCEEDED(dc->Map(staging, 0, D3D11_MAP_READ, 0, &m)));
        out->resize((size_t)w * h * 4);
        for (uint32_t y = 0; y < h; y++)
            memcpy(out->data() + (size_t)y * w * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
        dc->Unmap(staging, 0);
        staging->Release();
    };

    struct Case { uint32_t sw, sh, dw, dh; };
    const Case cases[] = {
        { 37, 23, 16, 10 }, { 1024, 768, 640, 480 }, { 1024, 768, 400, 300 },
        { 1024, 768, 333, 250 }, { 768, 1024, 480, 640 }, { 300, 200, 1, 1 },
        { 64, 48, 63, 47 }, { 1000, 3, 500, 2 },
    };
    Scaler s = {};
    int worst = 0;
    uint32_t seed = 99;
    for (const bool bindable : { true, false }) {
        for (const Case &c : cases) {
            /* Noise in some cells, sharp black/white edges in others. */
            std::vector<uint8_t> src((size_t)c.sw * c.sh * 4);
            for (uint32_t y = 0; y < c.sh; y++)
                for (uint32_t x = 0; x < c.sw; x++) {
                    uint8_t *p = &src[((size_t)y * c.sw + x) * 4];
                    if ((x / 16 + y / 16) % 3 == 0) {
                        p[0] = p[1] = p[2] = (x + y) % 2 ? 255 : 0;
                        p[3] = 255;
                    } else {
                        for (int k = 0; k < 4; k++) p[k] = (uint8_t)lcg(&seed);
                    }
                }
            ID3D11Texture2D *image = texture(c.sw, c.sh,
                bindable ? D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET
                         : D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, src.data());
            ID3D11VertexShader *vs_before = s.vs;
            CHECK(SUCCEEDED(scaler_prepare(&s, device, c.sw, c.sh, c.dw, c.dh)));
            CHECK(!vs_before || s.vs == vs_before); /* shaders compiled once */
            CHECK(SUCCEEDED(scaler_run(&s, device, dc, image)));
            CHECK(s.copy_source == !bindable);
            std::vector<uint8_t> gpu, cpu((size_t)c.dw * c.dh * 4);
            read(s.target, c.dw, c.dh, &gpu);
            area_scale(src.data(), c.sw * 4, c.sw, c.sh, cpu.data(), c.dw * 4, c.dw, c.dh);
            for (size_t i = 0; i < cpu.size(); i++) {
                const int d = abs((int)gpu[i] - (int)cpu[i]);
                if (d > 1)
                    fprintf(stderr, "  %ux%u -> %ux%u: byte %zu (pixel %zu,%zu) gpu %u cpu %u\n",
                            c.sw, c.sh, c.dw, c.dh, i, i / 4 % c.dw, i / 4 / c.dw, gpu[i], cpu[i]);
                CHECK(d <= 1);
                worst = d > worst ? d : worst;
            }
            image->Release();
        }
        scaler_release(&s);
        s.copy_source = false;
    }
    printf("PASS GPU area scaling matches the CPU filter within %d/255 (%zu size pairs, "
           "direct and copied source)\n", worst, sizeof(cases) / sizeof(cases[0]));

    /* Cost per frame, as take_update pays it: scale + copy to staging + Map,
     * against the uncapped copy + Map of the full image. */
    for (const Case &c : { Case{ 1024, 768, 640, 480 }, Case{ 1920, 1080, 1280, 720 },
                           Case{ 3840, 2160, 1920, 1080 } }) {
        std::vector<uint8_t> src((size_t)c.sw * c.sh * 4);
        for (uint8_t &b : src) b = (uint8_t)lcg(&seed);
        ID3D11Texture2D *image = texture(c.sw, c.sh, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                         D3D11_USAGE_DEFAULT, 0, src.data());
        ID3D11Texture2D *full = texture(c.sw, c.sh, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, nullptr);
        ID3D11Texture2D *reduced = texture(c.dw, c.dh, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, nullptr);
        CHECK(SUCCEEDED(scaler_prepare(&s, device, c.sw, c.sh, c.dw, c.dh)));
        auto timed = [&](bool scaled) {
            const int n = 10;
            double best = 1e9;
            for (int i = 0; i < n; i++) {
                const double t0 = now_ms();
                if (scaled) {
                    CHECK(SUCCEEDED(scaler_run(&s, device, dc, image)));
                    dc->CopyResource(reduced, s.target);
                } else {
                    dc->CopyResource(full, image);
                }
                D3D11_MAPPED_SUBRESOURCE m = {};
                ID3D11Texture2D *staging = scaled ? reduced : full;
                CHECK(SUCCEEDED(dc->Map(staging, 0, D3D11_MAP_READ, 0, &m)));
                dc->Unmap(staging, 0);
                const double took = now_ms() - t0;
                best = took < best ? took : best;
            }
            return best;
        };
        const double plain = timed(false), scaled = timed(true);
        printf("  %ux%u: copy + map %.2f ms; scaled to %ux%u + copy + map %.2f ms (best of 10)\n",
               c.sw, c.sh, plain, c.dw, c.dh, scaled);
        reduced->Release();
        full->Release();
        image->Release();
    }
    scaler_release(&s);
    dc->Release();
    device->Release();
    puts("PASS GPU scaler timing reported");
}

static void unit_tests() {
    const Bgr bg = { 10, 100, 200 };

    /* Monochrome 4x2: AND row then XOR row per pixel, MSB first. */
    {
        TestFrame f(4, 2, 0, bg, 77);
        const uint8_t mono[4 * 4] = {
            0x30, 0, 0, 0,  0x30, 0, 0, 0,   /* AND: 0 0 1 1 */
            0x50, 0, 0, 0,  0x50, 0, 0, 0,   /* XOR: 0 1 0 1 */
        };
        auto si = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 4, 4, 4);
        CHECK(pointer_shape_valid(si, sizeof(mono)) && pointer_shape_height(si) == 2);
        draw(f, si, mono, 0, 0);
        for (uint32_t y = 0; y < 2; y++) {
            CHECK(px_is(f.at(0, y), { 0, 0, 0 }));          /* black */
            CHECK(px_is(f.at(1, y), { 255, 255, 255 }));    /* white */
            CHECK(px_is(f.at(2, y), bg));                   /* transparent */
            CHECK(px_is(f.at(3, y), inverted(bg)));         /* invert */
            for (uint32_t x = 0; x < 4; x++) CHECK(f.at(x, y)[3] == 77);
        }
    }
    /* Color: premultiplied alpha 0, 255 and 128; colour above alpha clamps. */
    {
        TestFrame f(4, 1, 0, bg, 255);
        const uint8_t color[4 * 4] = {
            0, 0, 0, 0,  40, 50, 60, 255,  100, 0, 128, 128,  255, 255, 255, 128 };
        auto si = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 1, 16);
        CHECK(pointer_shape_valid(si, sizeof(color)));
        draw(f, si, color, 0, 0);
        CHECK(px_is(f.at(0, 0), bg));
        CHECK(px_is(f.at(1, 0), { 40, 50, 60 }));
        /* 50% of straight (200, 0, 255) premultiplied, over bg. */
        CHECK(px_is(f.at(2, 0), { 105, 50, 228 }));
        CHECK(px_is(f.at(2, 0), blended({ 200, 0, 255 }, 128, bg), 1));
        CHECK(px_is(f.at(3, 0), { 255, 255, 255 }));
    }
    /* Masked color: alpha 0 replaces, 0xFF XORs. */
    {
        TestFrame f(2, 1, 0, bg, 255);
        const uint8_t masked[2 * 4] = { 7, 8, 9, 0,  0xFF, 0x0F, 0, 0xFF };
        auto si = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR, 2, 1, 8);
        CHECK(pointer_shape_valid(si, sizeof(masked)));
        draw(f, si, masked, 0, 0);
        CHECK(px_is(f.at(0, 0), { 7, 8, 9 }));
        CHECK(px_is(f.at(1, 0), { (uint8_t)(bg.b ^ 0xFF), (uint8_t)(bg.g ^ 0x0F), bg.r }));
    }
    puts("PASS pointer shapes: monochrome AND/XOR, color alpha, masked-color replace/XOR");

    /* Clipping at every edge never writes outside the frame or its padding. */
    {
        std::vector<uint8_t> opaque(4 * 4 * 4);
        for (size_t i = 0; i < opaque.size(); i += 4) {
            opaque[i] = 0xAA; opaque[i + 1] = 0xBB; opaque[i + 2] = 0xCC; opaque[i + 3] = 0xFF;
        }
        auto si = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 16);
        TestFrame f(8, 8, 8, bg, 255);
        draw(f, si, opaque.data(), -2, -2);
        draw(f, si, opaque.data(), 6, 6);
        draw(f, si, opaque.data(), 6, -3);
        for (uint32_t y = 0; y < 8; y++)
            for (uint32_t x = 0; x < 8; x++) {
                const bool hit = (x < 2 && y < 2) || (x >= 6 && y >= 6) || (x >= 6 && y < 1);
                CHECK(px_is(f.at(x, y), hit ? Bgr{ 0xAA, 0xBB, 0xCC } : bg));
            }
        for (uint32_t y = 0; y < 8; y++)
            for (uint32_t i = 0; i < 8; i++) CHECK(f.px[(size_t)y * f.stride + 32 + i] == 0xEE);
        PointerRect r;
        CHECK(!pointer_clip(si, 8, 0, 8, 8, &r) && !pointer_clip(si, 0, -4, 8, 8, &r));
        CHECK(!pointer_clip(si, LONG_MIN, LONG_MIN, 8, 8, &r));
        CHECK(!pointer_clip(si, LONG_MAX, 0, 8, 8, &r));
    }
    /* Shapes that do not fit their buffer are rejected. */
    {
        CHECK(!pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 15), 1024));
        CHECK(!pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 16), 63));
        CHECK(pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 32), 112));
        CHECK(!pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 8, 3, 1), 64));
        CHECK(!pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 9, 2, 1), 64));
        CHECK(!pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR, 0, 4, 16), 64));
        CHECK(!pointer_shape_valid(shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 0, 16), 64));
        CHECK(!pointer_shape_valid(shape_info(8u, 4, 4, 16), 64));
    }
    puts("PASS pointer clipping at all edges; oversized or malformed shapes rejected");

    /* Composite, move, hide: the saved pixels restore the frame exactly. */
    {
        TestFrame f(16, 16, 4, bg, 255);
        const std::vector<uint8_t> original = f.px;
        uint8_t shape[3 * 3 * 4];
        for (size_t i = 0; i < sizeof(shape); i += 4) {
            shape[i] = 1; shape[i + 1] = 2; shape[i + 2] = 3; shape[i + 3] = 0xFF;
        }
        PointerState p = {};
        p.visible = true;
        p.has_shape = true;
        p.shape = shape;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 3, 3, 12);
        const FrameScale unscaled = { f.w, f.h, f.w, f.h };
        p.x = 2; p.y = 3;
        pointer_composite(&p, f.px.data(), f.stride, unscaled);
        CHECK(px_is(f.at(2, 3), { 1, 2, 3 }) && px_is(f.at(4, 5), { 1, 2, 3 }));
        p.x = 14; p.y = -1;                   /* move, partly off-frame */
        pointer_composite(&p, f.px.data(), f.stride, unscaled);
        CHECK(px_is(f.at(2, 3), bg) && px_is(f.at(15, 1), { 1, 2, 3 }));
        p.visible = false;
        pointer_composite(&p, f.px.data(), f.stride, unscaled);
        CHECK(f.px == original && p.under_rect.w == 0);
        free(p.under);
    }
    puts("PASS save-under: move and hide restore the uncomposited pixels exactly");

    /* Which pointer updates are damage (on a 100x100 frame). */
    {
        PointerState p = {};
        uint8_t shape[4 * 4 * 4] = {};
        p.shape = shape;
        p.shape_info = shape_info(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 4, 4, 16);
        auto apply = [&](const DXGI_OUTDUPL_FRAME_INFO &i, bool new_shape) {
            PointerRect r;
            const bool drawn = pointer_drawn(&p, 100, 100, &r);
            return pointer_apply(&p, i, 0, 0, 0, drawn, new_shape, 100, 100);
        };
        DXGI_OUTDUPL_FRAME_INFO info = {};
        CHECK(!apply(info, false));                           /* no update */
        info.LastMouseUpdateTime.QuadPart = 1;
        info.PointerPosition.Visible = TRUE;
        info.PointerPosition.Position = { 5, 6 };
        CHECK(!apply(info, false) && p.visible);              /* shown, no shape yet */
        p.has_shape = true;
        CHECK(apply(info, true));                             /* shape arrives */
        CHECK(!apply(info, false));                           /* same place */
        info.PointerPosition.Position = { 7, 6 };
        CHECK(apply(info, false) && p.x == 7);                /* moved */
        CHECK(apply(info, true));                             /* new shape */
        DXGI_OUTDUPL_FRAME_INFO stale = info;
        stale.LastMouseUpdateTime.QuadPart = 0;
        stale.PointerPosition.Position = { 99, 99 };
        CHECK(!apply(stale, false) && p.x == 7);              /* position is stale */
        info.PointerPosition.Position = { 200, 6 };
        CHECK(apply(info, false));                            /* moved off the frame */
        info.PointerPosition.Position = { 300, 6 };
        CHECK(!apply(info, false));                           /* moved while off it */
        info.PointerPosition.Position = { 7, 6 };
        CHECK(apply(info, false));                            /* back on it */
        info.PointerPosition.Visible = FALSE;
        CHECK(apply(info, false) && !p.visible);              /* hidden */
        info.PointerPosition.Position = { 50, 60 };
        CHECK(!apply(info, false));                           /* moved while hidden */
        CHECK(!apply(info, true));                            /* new shape, hidden */
        info.PointerPosition.Visible = TRUE;
        CHECK(apply(info, false));                            /* shown again */
        PointerRect r;
        const bool was_drawn = pointer_drawn(&p, 100, 100, &r);
        p.has_shape = false;                                  /* unusable new shape: */
        CHECK(was_drawn && pointer_apply(&p, info, 0, 0, 0, was_drawn, true, 100, 100)); /* removed */
    }
    puts("PASS pointer damage: appear, disappear, move or new shape while drawn; else none");

    /* Output selectors. */
    {
        DXGI_OUTPUT_DESC d[2] = {};
        wcscpy_s(d[0].DeviceName, _countof(d[0].DeviceName), L"\\\\.\\DISPLAY1");
        d[0].DesktopCoordinates = { 1920, 0, 3840, 1080 };
        wcscpy_s(d[1].DeviceName, _countof(d[1].DeviceName), L"\\\\.\\DISPLAY2");
        d[1].DesktopCoordinates = { 0, 0, 1920, 1080 };
        CHECK(output_choose(nullptr, d, 2) == 1 && output_choose("", d, 2) == 1);
        CHECK(output_choose("0", d, 2) == 0 && output_choose("1", d, 2) == 1);
        CHECK(output_choose("01", d, 2) == 1);
        CHECK(output_choose("2", d, 2) == -1 && output_choose("99999", d, 2) == -1);
        CHECK(output_choose("display1", d, 2) == 0);
        CHECK(output_choose("\\\\.\\DISPLAY2", d, 2) == 1);
        CHECK(output_choose("\\\\.\\display2", d, 2) == 1);
        CHECK(output_choose("DISPLAY3", d, 2) == -1 && output_choose("-1", d, 2) == -1);
        CHECK(output_choose("id:2", d, 2) == 1 && output_choose("ID:1", d, 2) == 0);
        CHECK(output_choose("id:3", d, 2) == -1 && output_choose("id:0", d, 2) == -1);
        CHECK(display_number("DISPLAY12") == 12 && display_number("display7") == 7);
        CHECK(display_number("DISPLAY") == 0 && display_number("DISPLAY2x") == 0 &&
              display_number("MONITOR2") == 0);
        CHECK(output_choose("1x", d, 2) == -1 && output_choose(" 1", d, 2) == -1);
        d[1].DesktopCoordinates = { -1920, 0, 0, 1080 };      /* no output at origin */
        CHECK(output_choose(nullptr, d, 2) == 0);
        CHECK(output_choose(nullptr, d, 0) == -1 && output_choose("0", d, 0) == -1);
    }
    puts("PASS output selectors: primary default, index, device name; unknown -> none");

    rotation_unit_tests();
    all_outputs_unit_tests();
    dpi_unit_tests();
    size_cap_unit_tests();
}

/* ── Test windows ────────────────────────────────────────────── */

/* GUID_CONSOLE_DISPLAY_STATE; spelled out to avoid needing initguid.h. */
static const GUID console_display_state =
    { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
static const UINT WM_SET_TEST_CURSOR = WM_APP + 1;
static const wchar_t test_class[] = L"MetadeskDxgiTest";

struct TestWindow {
    RECT rect;        /* virtual-desktop coordinates */
    bool animate;     /* repaint on a timer (damage) or stay static */
    COLORREF color;   /* static fill */
    HCURSOR cursor;   /* client-area cursor; owned by the window thread */
    unsigned tick;
    HANDLE ready, display_on, thread;
    HWND window;
};

static LRESULT CALLBACK test_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto *tw = reinterpret_cast<TestWindow *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE:
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)
                          reinterpret_cast<CREATESTRUCTW *>(lp)->lpCreateParams);
        break;
    case WM_POWERBROADCAST:
        if (tw && wp == PBT_POWERSETTINGCHANGE) {
            auto *setting = reinterpret_cast<POWERBROADCAST_SETTING *>(lp);
            DWORD state = 0;
            if (setting->DataLength >= sizeof(state))
                memcpy(&state, setting->Data, sizeof(state));
            if (IsEqualGUID(setting->PowerSetting, console_display_state)) {
                /* The VM console turns the display off again within about
                 * a second of being woken, ES_DISPLAY_REQUIRED or not, and
                 * duplication then stalls: wake it again each time. */
                if (state == 1) SetEvent(tw->display_on);
                else PostMessageW(window, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)-1);
            }
        }
        return TRUE;
    case WM_TIMER:
        tw->tick++;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        if (tw && LOWORD(lp) == HTCLIENT) {
            SetCursor(tw->cursor);
            return TRUE;
        }
        break;
    case WM_SET_TEST_CURSOR:
        tw->cursor = (HCURSOR)wp;
        SetCursor(tw->cursor); /* the pointer is over this thread's window */
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(window, &ps);
        const unsigned t = tw ? tw->tick : 0;
        HBRUSH brush = CreateSolidBrush(tw && !tw->animate ? tw->color
            : RGB(t * 37 & 255, t * 91 & 255, t * 13 & 255));
        FillRect(dc, &ps.rcPaint, brush);
        DeleteObject(brush);
        EndPaint(window, &ps);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, msg, wp, lp);
}

static DWORD WINAPI test_window_thread(LPVOID data) {
    auto *tw = static_cast<TestWindow *>(data);
    const RECT &r = tw->rect;
    tw->window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        test_class, L"metadesk DXGI capture test", WS_POPUP, r.left, r.top,
        r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), tw);
    CHECK(tw->window);
    /* Twice: a scheduled task's STARTUPINFO may carry SW_HIDE. */
    ShowWindow(tw->window, SW_SHOWNOACTIVATE);
    ShowWindow(tw->window, SW_SHOWNOACTIVATE);
    UpdateWindow(tw->window);
    /* Registration delivers the current display state immediately. */
    HPOWERNOTIFY notify = RegisterPowerSettingNotification(
        tw->window, &console_display_state, DEVICE_NOTIFY_WINDOW_HANDLE);
    CHECK(notify);
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
    SendMessageW(tw->window, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)-1);
    if (tw->animate) SetTimer(tw->window, 1, 30, nullptr);
    SetEvent(tw->ready);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    UnregisterPowerSettingNotification(notify);
    SetThreadExecutionState(ES_CONTINUOUS);
    return 0;
}

static void window_start(TestWindow *tw) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = test_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = test_class;
        CHECK(RegisterClassW(&wc));
        registered = true;
    }
    tw->ready = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    tw->display_on = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    CHECK(tw->ready && tw->display_on);
    tw->thread = CreateThread(nullptr, 0, test_window_thread, tw, 0, nullptr);
    CHECK(tw->thread && WaitForSingleObject(tw->ready, 10000) == WAIT_OBJECT_0);
    if (WaitForSingleObject(tw->display_on, 10000) != WAIT_OBJECT_0) {
        fprintf(stderr, "FAIL console display did not report on within 10 s; "
                        "Desktop Duplication delivers no frames while it is off\n");
        ExitProcess(1);
    }
}

static void window_stop(TestWindow *tw) {
    PostMessageW(tw->window, WM_CLOSE, 0, 0);
    CHECK(WaitForSingleObject(tw->thread, 10000) == WAIT_OBJECT_0);
    CloseHandle(tw->thread);
    CloseHandle(tw->ready);
    CloseHandle(tw->display_on);
}

/* ── Display watch (md-4dsa) ─────────────────────────────────── */

/* Observes the console display's power state for the whole interactive run,
 * on its own thread with a hidden window; the test windows do the waking.
 * A wall-clock bound on get_frame only means something while the display
 * holds one state. During a power change (the VM console turns the display
 * off about a second after every wake), measured on the VM with
 * AcquireNextFrame traced against these notifications: 10188 calls, every
 * one more than 50 ms past its timeout overlapped a change (AcquireNextFrame
 * blocking up to 630 ms on a 250 ms timeout, Map stalling 195 ms), and no
 * call without a change was more than 24 ms past it. */
static const UINT WM_DISPLAY_BARRIER = WM_APP + 2;
static volatile LONG display_changes = 0; /* GUID_CONSOLE_DISPLAY_STATE notifications */
static HANDLE display_is_on;              /* manual reset: set while the display is on */
static HWND display_watch_window;

static LRESULT CALLBACK display_watch_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_POWERBROADCAST && wp == PBT_POWERSETTINGCHANGE) {
        auto *setting = reinterpret_cast<POWERBROADCAST_SETTING *>(lp);
        DWORD state = 0;
        if (setting->DataLength >= sizeof(state)) memcpy(&state, setting->Data, sizeof(state));
        if (IsEqualGUID(setting->PowerSetting, console_display_state)) {
            if (state == 1) SetEvent(display_is_on);
            else ResetEvent(display_is_on);
            InterlockedIncrement(&display_changes);
        }
        return TRUE;
    }
    if (msg == WM_DISPLAY_BARRIER) {
        SetEvent((HANDLE)lp);
        return 0;
    }
    return DefWindowProcW(window, msg, wp, lp);
}

static DWORD WINAPI display_watch_thread(LPVOID ready) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = display_watch_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MetadeskDxgiDisplayWatch";
    CHECK(RegisterClassW(&wc));
    /* Never shown; top-level, since power notifications go to top-level
     * windows. Registration delivers the current state immediately. */
    display_watch_window = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1,
                                           nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(display_watch_window);
    CHECK(RegisterPowerSettingNotification(display_watch_window, &console_display_state,
                                           DEVICE_NOTIFY_WINDOW_HANDLE));
    SetEvent((HANDLE)ready);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    return 0;
}

/* Scheduling watch: a normal-priority thread that sleeps 1 ms at a time
 * and records the longest gap between its wake-ups. A gap of 50 ms or more
 * means the process (on the VM, its virtual CPU) was not scheduled, so no
 * bound on get_frame's duration can hold, whatever the backend does. The
 * backend cannot cause such a gap: it blocks in DXGI and never spins. */
static volatile LONG sched_max_gap_us = 0;
static HANDLE sched_tick; /* auto reset: set on every heartbeat wake-up */

static DWORD WINAPI sched_watch_thread(LPVOID) {
    double last = now_ms();
    for (;;) {
        Sleep(1);
        const double t = now_ms();
        const LONG gap = (LONG)((t - last) * 1000.0);
        last = t;
        LONG seen = sched_max_gap_us;
        while (gap > seen) {
            const LONG prior = InterlockedCompareExchange(&sched_max_gap_us, gap, seen);
            if (prior == seen) break;
            seen = prior;
        }
        SetEvent(sched_tick);
    }
}

/* The longest scheduling gap since the last call, in ms, once the heartbeat
 * has woken after this call: a gap still open now is counted too. */
static double sched_gap_settled() {
    ResetEvent(sched_tick);
    CHECK(WaitForSingleObject(sched_tick, 10000) == WAIT_OBJECT_0);
    return InterlockedExchange(&sched_max_gap_us, 0) / 1000.0;
}

static void display_watch_start() {
    display_is_on = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    HANDLE ready = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    CHECK(display_is_on && ready);
    HANDLE thread = CreateThread(nullptr, 0, display_watch_thread, ready, 0, nullptr);
    CHECK(thread && WaitForSingleObject(ready, 10000) == WAIT_OBJECT_0);
    CloseHandle(thread); /* lives until the process exits */
    CloseHandle(ready);
    sched_tick = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    CHECK(sched_tick);
    thread = CreateThread(nullptr, 0, sched_watch_thread, nullptr, 0, nullptr);
    CHECK(thread);
    CloseHandle(thread);
}

/* Display power changes so far, once the watch has handled every
 * notification already queued to it: a posted message is retrieved after
 * the messages sent or posted to that thread before it, so the event is an
 * ordering barrier, not a delay. */
static LONG display_changes_settled() {
    static HANDLE handled = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    CHECK(handled && PostMessageW(display_watch_window, WM_DISPLAY_BARRIER, 0, (LPARAM)handled));
    CHECK(WaitForSingleObject(handled, 10000) == WAIT_OBJECT_0);
    return display_changes;
}

/* get_frame for a cell that bounds its duration: retried until one call
 * ran while the display held one state (and, with need_on, was on, so
 * duplication can deliver) and the process kept being scheduled. Every
 * call's result goes to `handle`, timed or not. Returns the timed call's
 * result and duration, and the longest scheduling gap during it. */
template <typename Handle>
static int steady_get_frame(const MdCaptureBackend *be, MdCaptureCtx *ctx, MdFrame *f,
                            uint32_t timeout, bool need_on, double *took, double *gap,
                            int *discarded, Handle handle) {
    for (int attempt = 0; attempt < 40; attempt++) {
        if (need_on && WaitForSingleObject(display_is_on, 10000) != WAIT_OBJECT_0) {
            fprintf(stderr, "FAIL console display did not report on within 10 s\n");
            ExitProcess(1);
        }
        const LONG before = display_changes_settled();
        const bool on = WaitForSingleObject(display_is_on, 0) == WAIT_OBJECT_0;
        sched_gap_settled();
        const double t0 = now_ms();
        const int rc = be->get_frame(ctx, f, timeout);
        *took = now_ms() - t0;
        *gap = sched_gap_settled();
        handle(rc);
        const bool steady = display_changes_settled() == before && (on || !need_on);
        if (steady && *gap < 50) return rc;
        ++*discarded;
        printf("  timeout %u: %s after %.1f ms %s; not timed\n", timeout,
               rc == 0 ? "frame" : rc == MD_CAPTURE_IDLE ? "IDLE" : "ERROR", *took,
               steady ? "while the process was not scheduled" : "across a display power change");
        if (steady) printf("    scheduling gap %.1f ms\n", *gap);
    }
    fprintf(stderr, "FAIL no steady get_frame call (display power state, scheduling) in 40\n");
    ExitProcess(1);
}

/* ── Frame helpers ───────────────────────────────────────────── */

static uint64_t now_ns(const DxgiState *st) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return qpc_to_ns(st, t.QuadPart);
}

/* Validate a delivered frame against the HAL contract and touch every row. */
static void check_frame(const MdCaptureCtx *ctx, const DxgiState *st,
                        const MdFrame &f, uint64_t *last_ts, uint32_t *last_seq) {
    CHECK(f.width == ctx->width && f.height == ctx->height);
    CHECK(f.format == MD_PIX_CAPTURE_BGRA && f.buf_type == MD_BUF_CPU);
    CHECK(f.dmabuf_fd == -1 && !f.gpu_handle && f.data);
    CHECK(f.stride >= f.width * 4 && f.data_size == (size_t)f.stride * f.height);
    unsigned sum = 0;
    for (uint32_t y = 0; y < f.height; y++)
        sum += f.data[(size_t)y * f.stride] + f.data[(size_t)y * f.stride + f.width * 4 - 1];
    (void)sum;
    /* Monotonic nanoseconds on the QPC clock, never in the future. */
    CHECK(f.timestamp_ns <= now_ns(st) && f.timestamp_ns >= *last_ts);
    if (*last_seq != UINT32_MAX) CHECK(f.seq == *last_seq + 1);
    *last_ts = f.timestamp_ns;
    *last_seq = f.seq;
}

/* Consume frames until the desktop has been still for `quiet_ms`. */
static bool drain_to_idle(const MdCaptureBackend *be, MdCaptureCtx *ctx, uint32_t quiet_ms,
                          double budget_ms) {
    const double end = now_ms() + budget_ms;
    MdFrame f = {};
    while (now_ms() < end) {
        const int rc = be->get_frame(ctx, &f, quiet_ms);
        CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
        if (rc == MD_CAPTURE_IDLE) return true;
        be->release_frame(ctx, &f);
    }
    return false;
}

static MdCaptureCtx make_ctx(const MdCaptureBackend *be, bool show_cursor, const char *output) {
    MdCaptureCtx ctx = {};
    ctx.vtable = be;
    ctx.config.target_fps = 60;
    ctx.config.show_cursor = show_cursor;
    ctx.config.output = output;
    return ctx;
}

/* ── Interactive: output selection ───────────────────────────── */

static void output_cells(const MdCaptureBackend *be) {
    OutputList outs = {};
    CHECK(SUCCEEDED(outputs_enum(&outs)) && outs.count > 0);
    int primary = -1;
    for (UINT i = 0; i < outs.count; i++) {
        char name[128];
        output_name(outs.desc[i], name, (int)sizeof(name));
        const RECT &r = outs.desc[i].DesktopCoordinates, &p = outs.rect[i];
        printf("output %u: %s %ldx%ld at (%ld,%ld)%s; physical %ldx%ld at (%ld,%ld)\n", i, name,
               r.right - r.left, r.bottom - r.top, r.left, r.top,
               output_is_primary(outs.desc[i]) ? " primary" : "", p.right - p.left,
               p.bottom - p.top, p.left, p.top);
        if (primary < 0 && output_is_primary(outs.desc[i])) primary = (int)i;
    }
    CHECK(primary >= 0);

    MdCaptureCtx ctx = make_ctx(be, true, nullptr);
    CHECK(be->init(&ctx) == 0);
    auto *st = static_cast<DxgiState *>(ctx.backend_data);
    CHECK(st->count == 1 && st->out[0].index == (UINT)primary && output_is_primary(st->out[0].desc));
    be->destroy(&ctx);
    puts("PASS default output is the primary display");

    char index[16], name[128];
    for (UINT i = 0; i < outs.count; i++) {
        snprintf(index, sizeof(index), "%u", i);
        output_name(outs.desc[i], name, (int)sizeof(name));
        for (const char *spec : { (const char *)index, (const char *)name,
                                  strip_device_prefix(name) }) {
            ctx = make_ctx(be, true, spec);
            CHECK(be->init(&ctx) == 0);
            st = static_cast<DxgiState *>(ctx.backend_data);
            CHECK(st->count == 1 && st->out[0].index == i);
            const RECT &r = outs.rect[i];
            const uint32_t dw = (uint32_t)(r.right - r.left), dh = (uint32_t)(r.bottom - r.top);
            CHECK((ctx.width == dw && ctx.height == dh) || (ctx.width == dh && ctx.height == dw));
            /* md-w65: where input must aim, in physical desktop pixels. */
            CHECK(ctx.output_rect.x == r.left && ctx.output_rect.y == r.top &&
                  ctx.output_rect.width == dw && ctx.output_rect.height == dh);
            be->destroy(&ctx);
        }
    }
    printf("PASS every output selectable by index, device name and bare name (%u); "
           "ctx->output_rect is its physical rectangle\n", outs.count);

    snprintf(index, sizeof(index), "%u", outs.count);
    for (const char *spec : { (const char *)index, "DISPLAY99", "1x" }) {
        ctx = make_ctx(be, true, spec);
        CHECK(be->init(&ctx) == -1 && !ctx.backend_data);
    }
    outputs_release(&outs);
    puts("PASS unknown outputs fail init (attached outputs logged above)");
}

/* ── Interactive: rotation on real frames (md-dbg) ─────────── */

static Bgr frame_px(const DxgiState *st, const MdFrame &f, LONG x, LONG y);

/* The frame size ctx delivers for an unscaled w x h frame under its cap. */
static void capped(const MdCaptureCtx *ctx, uint32_t w, uint32_t h, uint32_t *fw, uint32_t *fh) {
    CHECK(md_capture_fit_size(w, h, ctx->config.max_width, ctx->config.max_height, fw, fh) == 0);
}

/* The VM's only output cannot be rotated, so each rotation is forced onto
 * it: the backend then turns the real desktop image into the frame, and a
 * static window must appear exactly where the rotation puts it (under a
 * size cap, where the rotation and then the scale put it: md-jie5). */
static void rotation_cells(const MdCaptureBackend *be, MdCaptureCtx *ctx) {
    auto *st = static_cast<DxgiState *>(ctx->backend_data);
    OutputDup &o = st->out[0];
    const RECT out = o.rect;
    const uint32_t w = o.image_w, h = o.image_h;
    const RECT win = { 40, 40, 200, 120 }; /* image coordinates, not square */
    TestWindow mark = {};
    mark.color = RGB(20, 200, 60);
    const Bgr green = { 60, 200, 20 };
    mark.rect = { out.left + win.left, out.top + win.top, out.left + win.right,
                  out.top + win.bottom };
    TestWindow damage = {}; /* keeps frames coming */
    damage.animate = true;
    damage.rect = { out.left + 300, out.top + 300, out.left + 364, out.top + 364 };
    window_start(&mark);
    window_start(&damage);
    /* Inset so a scaled pixel there only covers the window. */
    const POINT probes[] = {
        { win.left + 8, win.top + 8 }, { win.right - 9, win.top + 8 },
        { win.left + 8, win.bottom - 9 }, { win.right - 9, win.bottom - 9 },
        { (win.left + win.right) / 2, (win.top + win.bottom) / 2 },
    };
    for (const DXGI_MODE_ROTATION r : { DXGI_MODE_ROTATION_ROTATE90, DXGI_MODE_ROTATION_ROTATE180,
                                        DXGI_MODE_ROTATION_ROTATE270, DXGI_MODE_ROTATION_IDENTITY }) {
        output_configure(&o, w, h, r);
        CHECK(SUCCEEDED(frame_setup(ctx, st)));
        o.delivered = false; /* as after re-duplicating: copy the whole desktop */
        const int turns = rotation_turns(r);
        uint32_t rw, rh, fw, fh;
        rotated_size(turns, w, h, &rw, &rh);
        capped(ctx, rw, rh, &fw, &fh);
        CHECK(ctx->width == fw && ctx->height == fh);
        CHECK(st->scale.from_w == rw && st->scale.from_h == rh);
        const double end = now_ms() + 3000;
        bool landed = false;
        while (!landed && now_ms() < end) {
            MdFrame f = {};
            const int rc = be->get_frame(ctx, &f, 1000);
            CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
            if (rc != 0) continue;
            CHECK(f.width == fw && f.height == fh && f.stride >= fw * 4 &&
                  f.data_size == (size_t)f.stride * fh);
            landed = true;
            for (const POINT &p : probes) {
                uint32_t fx, fy;
                sample_rotation(turns, (uint32_t)p.x, (uint32_t)p.y, w, h, &fx, &fy);
                if (!px_is(frame_px(st, f, (LONG)fx, (LONG)fy), green, 2)) landed = false;
            }
            be->release_frame(ctx, &f);
        }
        CHECK(landed);
        printf("PASS forced rotation %d degrees: %ux%u frame%s, the window lands where "
               "the rotation puts it\n", turns * 90, fw, fh,
               scale_is_identity(st->scale) ? "" : " (size cap: scaled on the GPU)");
    }
    uint32_t fw, fh;
    capped(ctx, w, h, &fw, &fh);
    CHECK(o.turns == 0 && ctx->width == fw && ctx->height == fh);
    window_stop(&damage);
    window_stop(&mark);
}

/* ── Interactive: all outputs as one frame (md-246) ─────────────── */

static void pointer_cells(const MdCaptureBackend *be, MdCaptureCtx *ctx);

/* "all" on the console. The VM has a single output, so this runs the
 * composed path (canvas frame, layout, per-output copies, the pointer in
 * frame coordinates) on real frames rather than several outputs; those are
 * the synthetic cells. */
static void all_cells(const MdCaptureBackend *be, uint32_t max_w = 0, uint32_t max_h = 0) {
    OutputList outs = {};
    CHECK(SUCCEEDED(outputs_enum(&outs)) && outs.count > 0);
    LONG l = LONG_MAX, t = LONG_MAX, r = LONG_MIN, b = LONG_MIN;
    for (UINT i = 0; i < outs.count; i++) {
        const RECT &o = outs.rect[i];
        l = o.left < l ? o.left : l;
        t = o.top < t ? o.top : t;
        r = o.right > r ? o.right : r;
        b = o.bottom > b ? o.bottom : b;
    }
    MdCaptureCtx ctx = make_ctx(be, true, "ALL");
    ctx.config.max_width = max_w;
    ctx.config.max_height = max_h;
    CHECK(be->init(&ctx) == 0);
    auto *st = static_cast<DxgiState *>(ctx.backend_data);
    CHECK(st->all && st->canvas_mode && st->count == outs.count);
    CHECK(ctx.output_rect.x == l && ctx.output_rect.y == t &&
          ctx.output_rect.width == (uint32_t)(r - l) && ctx.output_rect.height == (uint32_t)(b - t));
    uint32_t fw, fh;
    capped(&ctx, ctx.output_rect.width, ctx.output_rect.height, &fw, &fh);
    CHECK(ctx.width == fw && ctx.height == fh);
    char cap[48] = "";
    if (max_w || max_h) snprintf(cap, sizeof(cap), " (size cap %ux%u)", max_w, max_h);
    printf("PASS \"all\"%s: %u output(s) as one %ux%u frame at (%d,%d)\n", cap, st->count,
           ctx.width, ctx.height, ctx.output_rect.x, ctx.output_rect.y);
    outputs_release(&outs);

    CHECK(be->start(&ctx) == 0);
    rotation_cells(be, &ctx);   /* canvas frames, every rotation */
    pointer_cells(be, &ctx);    /* the pointer composited into the canvas */
    be->stop(&ctx);
    be->destroy(&ctx);
    CHECK(!ctx.backend_data);
    printf("PASS \"all\"%s: frames, rotation and pointer cells on the composed frame\n", cap);
}

/* ── Interactive: size cap (md-jie5) ─────────────────────────────── */

/* One output under caps: a cap the frame fits changes nothing (no scaler,
 * zero-copy); a binding cap delivers md_capture_fit_size frames, still
 * zero-copy, with a static window where the scale puts it and the output
 * rectangle physical, then rotation and the pointer on the capped frame. */
static void cap_cells(const MdCaptureBackend *be) {
    MdCaptureCtx ctx = make_ctx(be, true, nullptr);
    CHECK(be->init(&ctx) == 0);
    const MdCaptureRect native = ctx.output_rect;
    const uint32_t nw = ctx.width, nh = ctx.height;
    be->destroy(&ctx);

    for (const uint32_t cap : { nw, 16384u }) {
        ctx = make_ctx(be, true, nullptr);
        ctx.config.max_width = cap;
        ctx.config.max_height = cap == nw ? 0 : cap;
        CHECK(be->init(&ctx) == 0);
        auto *st = static_cast<DxgiState *>(ctx.backend_data);
        CHECK(ctx.width == nw && ctx.height == nh && scale_is_identity(st->scale));
        CHECK(!output_scaled(st->out[0]) && !st->out[0].scaler.vs && !st->canvas_mode);
        be->destroy(&ctx);
    }
    printf("PASS size cap the frame fits (%ux0, 16384x16384): native %ux%u, no scaler, "
           "zero-copy\n", nw, nw, nh);

    struct Cap { uint32_t w, h; };
    for (const Cap cap : { Cap{ 640, 0 }, Cap{ 0, 300 }, Cap{ 700, 700 } }) {
        ctx = make_ctx(be, true, nullptr);
        ctx.config.max_width = cap.w;
        ctx.config.max_height = cap.h;
        CHECK(be->init(&ctx) == 0);
        auto *st = static_cast<DxgiState *>(ctx.backend_data);
        uint32_t fw, fh;
        CHECK(md_capture_fit_size(nw, nh, cap.w, cap.h, &fw, &fh) == 0);
        CHECK(ctx.width == fw && ctx.height == fh && fw < nw);
        /* Aspect kept to within the rounding of one side. */
        CHECK(fabs((double)fw / fh - (double)nw / nh) <= (double)nw / nh / fh + 1e-9);
        CHECK(ctx.output_rect.x == native.x && ctx.output_rect.y == native.y &&
              ctx.output_rect.width == native.width && ctx.output_rect.height == native.height);
        CHECK(output_scaled(st->out[0]) && st->out[0].scaler.vs && !st->canvas_mode);
        CHECK(be->start(&ctx) == 0);

        /* A static window and its scaled image: inner probes match its
         * colour, outer ones (just outside it, on the desktop) are never
         * required. The frame is the mapped staging texture (zero-copy). */
        const RECT out = st->out[0].rect;
        const RECT win = { 100, 80, 300, 220 }; /* frame coordinates */
        TestWindow mark = {};
        mark.color = RGB(200, 40, 120);
        const Bgr magenta = { 120, 40, 200 };
        mark.rect = { out.left + win.left, out.top + win.top, out.left + win.right,
                      out.top + win.bottom };
        TestWindow damage = {};
        damage.animate = true;
        damage.rect = { out.left + 400, out.top + 300, out.left + 464, out.top + 364 };
        window_start(&mark);
        window_start(&damage);
        const POINT probes[] = {
            { win.left + 6, win.top + 6 }, { win.right - 7, win.top + 6 },
            { win.left + 6, win.bottom - 7 }, { win.right - 7, win.bottom - 7 },
            { (win.left + win.right) / 2, (win.top + win.bottom) / 2 },
        };
        const double end = now_ms() + 3000;
        bool landed = false;
        int frames = 0;
        while (!landed && now_ms() < end) {
            MdFrame f = {};
            const int rc = be->get_frame(&ctx, &f, 1000);
            CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
            if (rc != 0) continue;
            frames++;
            CHECK(f.width == fw && f.height == fh && f.stride >= fw * 4 &&
                  f.data_size == (size_t)f.stride * fh);
            CHECK(st->out[0].mapped && f.data == st->map_data); /* zero-copy */
            landed = true;
            for (const POINT &p : probes)
                if (!px_is(frame_px(st, f, p.x, p.y), magenta, 2)) landed = false;
            be->release_frame(&ctx, &f);
        }
        CHECK(landed);
        window_stop(&damage);
        window_stop(&mark);
        printf("PASS size cap %ux%u: %ux%u frames from %ux%u (aspect kept, zero-copy, output "
               "rect physical %ux%u at %d,%d), the window where the scale puts it (%d frame(s))\n",
               cap.w, cap.h, fw, fh, nw, nh, ctx.output_rect.width, ctx.output_rect.height,
               ctx.output_rect.x, ctx.output_rect.y, frames);

        if (cap.w == 640) {
            rotation_cells(be, &ctx); /* forced rotations, CPU-rotated scaled copies */
            pointer_cells(be, &ctx);  /* the pointer on the capped zero-copy frame */
        }
        be->stop(&ctx);
        be->destroy(&ctx);
    }
    all_cells(be, 0, 300); /* "all" + cap: rotation and pointer on the capped canvas */
    puts("PASS size cap: frames, rotation, pointer and \"all\" under a cap");
}

/* ── Interactive: real pointer shapes ──────────────────────── */

enum { QUAD = 4 };

struct TestCursor {
    const char *label;
    UINT type;               /* expected DXGI shape type */
    POINT hotspot;
    HCURSOR cursor;
    Bgr expect[QUAD];        /* TL, TR, BL, BR quadrant centres */
    int tol;
    /* DWM's own rendering when the driver shows the shape as a software
     * cursor, if it differs from `expect`: DWM reduces a masked-color shape
     * to monochrome (md-v9wt, Basic Display adapter): the masked quadrants
     * stay exact (transparent, XOR) and opaque colours become black or
     * white. Unset quadrants mean `expect`. */
    Bgr soft[QUAD];
    bool has_soft;
};

static const int CUR = 32;

/* Monochrome: TL black, TR white, BL transparent, BR invert. */
static HCURSOR make_mono_cursor(POINT hot) {
    uint8_t and_plane[CUR * CUR / 8], xor_plane[CUR * CUR / 8];
    for (int y = 0; y < CUR; y++)
        for (int b = 0; b < CUR / 8; b++) {
            const bool right = b >= CUR / 16, bottom = y >= CUR / 2;
            and_plane[y * CUR / 8 + b] = bottom ? 0xFF : 0x00;
            xor_plane[y * CUR / 8 + b] = right ? 0xFF : 0x00;
        }
    return CreateCursor(GetModuleHandleW(nullptr), hot.x, hot.y, CUR, CUR, and_plane, xor_plane);
}

/* 32bpp cursor from per-quadrant BGRA pixels and mask bits. */
static HCURSOR make_color_cursor(POINT hot, const uint32_t quad_bgra[QUAD], const bool quad_mask[QUAD]) {
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = CUR;
    bi.bmiHeader.biHeight = -CUR; /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    CHECK(color && bits);
    uint8_t mask_bits[CUR * CUR / 8] = {};
    for (int y = 0; y < CUR; y++)
        for (int x = 0; x < CUR; x++) {
            const int q = (y >= CUR / 2) * 2 + (x >= CUR / 2);
            static_cast<uint32_t *>(bits)[y * CUR + x] = quad_bgra[q];
            if (quad_mask[q]) mask_bits[y * CUR / 8 + x / 8] |= (uint8_t)(0x80 >> (x % 8));
        }
    HBITMAP mask = CreateBitmap(CUR, CUR, 1, 1, mask_bits);
    CHECK(mask);
    ICONINFO ii = {};
    ii.fIcon = FALSE;
    ii.xHotspot = (DWORD)hot.x;
    ii.yHotspot = (DWORD)hot.y;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HCURSOR cursor = (HCURSOR)CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return cursor;
}

/* The delivered frame's pixel at unscaled frame pixel (x, y): the one whose
 * area holds that pixel's centre (itself without a size cap). */
static Bgr frame_px(const DxgiState *st, const MdFrame &f, LONG x, LONG y) {
    const FrameScale &s = st->scale;
    x = (LONG)((2 * (int64_t)x + 1) * s.to_w / (2 * (int64_t)s.from_w));
    y = (LONG)((2 * (int64_t)y + 1) * s.to_h / (2 * (int64_t)s.from_h));
    CHECK(x >= 0 && y >= 0 && (uint32_t)x < f.width && (uint32_t)y < f.height);
    const uint8_t *p = f.data + (size_t)y * f.stride + (size_t)x * 4;
    return { p[0], p[1], p[2] };
}

/* Where a test cursor's quadrant centres land, in unscaled frame
 * coordinates (frame_px maps them onto a capped frame). */
struct Samples {
    LONG x[QUAD], y[QUAD];
    bool in[QUAD];   /* on the frame and well inside the test window */
    int count;
};

static Samples samples(const DxgiState *st, LONG left, LONG top, const RECT &win) {
    Samples s = {};
    const LONG inset = 4; /* a scaled pixel there only covers the window */
    for (int q = 0; q < QUAD; q++) {
        s.x[q] = left + CUR / 4 + (q % 2) * CUR / 2;
        s.y[q] = top + CUR / 4 + (q / 2) * CUR / 2;
        s.in[q] = s.x[q] >= win.left + inset && s.x[q] < win.right - inset &&
                  s.y[q] >= win.top + inset && s.y[q] < win.bottom - inset &&
                  s.x[q] >= 0 && s.y[q] >= 0 && s.x[q] < (LONG)st->scale.from_w &&
                  s.y[q] < (LONG)st->scale.from_h;
        s.count += s.in[q] ? 1 : 0;
    }
    return s;
}

static bool samples_match(const DxgiState *st, const MdFrame &f, const Samples &s,
                          const Bgr expect[QUAD], int tol) {
    for (int q = 0; q < QUAD; q++)
        if (s.in[q] && !px_is(frame_px(st, f, s.x[q], s.y[q]), expect[q], tol)) return false;
    return s.count > 0;
}

static void samples_dump(const char *label, const DxgiState *st, const MdFrame &f,
                         const Samples &s, const Bgr expect[QUAD]) {
    for (int q = 0; q < QUAD; q++) {
        if (!s.in[q]) continue;
        const Bgr got = frame_px(st, f, s.x[q], s.y[q]);
        fprintf(stderr, "  %s quadrant %d at (%ld,%ld): got %u,%u,%u want %u,%u,%u\n", label, q,
                s.x[q], s.y[q], got.b, got.g, got.r, expect[q].b, expect[q].g, expect[q].r);
    }
}

static bool pointer_only_frame(const DxgiState *st, const MdFrame &f, LONGLONG since);

/* Get frames for up to 3 s until the cursor quadrants show `expect`. Returns
 * the still-borrowed frame, and in `pointer_frames` how many frames were
 * delivered for a pointer update newer than QPC tick `since` alone. */
static bool wait_pixels(const MdCaptureBackend *be, MdCaptureCtx *ctx, LONG left, LONG top,
                        const RECT &win, const Bgr expect[QUAD], int tol, LONGLONG since,
                        MdFrame *f, int *pointer_frames) {
    const auto *st = static_cast<const DxgiState *>(ctx->backend_data);
    const double end = now_ms() + 3000;
    *pointer_frames = 0;
    int misses = 0;
    while (now_ms() < end) {
        const int rc = be->get_frame(ctx, f, 1000);
        CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
        if (rc != 0) continue;
        if (pointer_only_frame(st, *f, since)) ++*pointer_frames;
        const Samples s = samples(st, left, top, win);
        if (samples_match(st, *f, s, expect, tol)) return true;
        if (misses++ < 3) { /* transient misses are normal; these explain a failure */
            const PointerState &p = st->pointer;
            fprintf(stderr, "  no match in frame %u (DXGI pointer visible %d at %ld,%ld)\n",
                    f->seq, p.visible, p.x, p.y);
            samples_dump("   ", st, *f, s, expect);
        }
        be->release_frame(ctx, f);
    }
    return false;
}

enum class Seen { none, composited, software };

static LONGLONG qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

/* Whether frame f was delivered for a pointer update alone, one newer than
 * QPC tick `since`. The backend stamps a frame with the update's
 * LastPresentTime when the desktop image changed and with its
 * LastMouseUpdateTime when only the pointer did, and a single output's
 * frame carries one AcquireNextFrame update. This is exact evidence, unlike
 * "the first answer after a quiet desktop was a frame": DWM repaints when it
 * likes (md-v9wt). */
static bool pointer_only_frame(const DxgiState *st, const MdFrame &f, LONGLONG since) {
    return st->count == 1 && st->pointer.updated > since &&
           f.timestamp_ns == qpc_to_ns(st, st->pointer.updated);
}

/* Get frames for up to 3 s until cursor c shows up, either composited by the
 * backend from DXGI's shape (which must then match exactly) or, when the
 * driver cannot show it as a hardware pointer, drawn into the desktop image
 * by DWM with DXGI reporting no pointer (the backend must draw nothing).
 * Both need positive evidence in the pixels (md-v9wt). A shape change is a
 * pointer-only update that arrives before DWM repaints: after a software
 * cursor the image still holds it until DWM's next present erases it (2-47
 * ms later on the VM), and when the display powers off first, DXGI reports
 * the pointer hidden at 0,0 while DWM presents nothing until the wake
 * redraw. Such frames match neither rendering and are skipped; the 3 s is
 * only a failure bound. `pointer_frames` counts frames delivered for a
 * pointer update newer than `since` alone (pointer_only_frame) while this
 * shape was drawn. */
static Seen wait_cursor(const MdCaptureBackend *be, MdCaptureCtx *ctx, const TestCursor &c,
                        LONG left, LONG top, const RECT &win, LONGLONG since, MdFrame *f,
                        int *pointer_frames, bool *exact) {
    const auto *st = static_cast<const DxgiState *>(ctx->backend_data);
    const PointerState &p = st->pointer;
    const double end = now_ms() + 3000;
    *pointer_frames = 0;
    int misses = 0;
    while (now_ms() < end) {
        const int rc = be->get_frame(ctx, f, 1000);
        CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
        if (rc != 0) continue;
        const Samples s = samples(st, left, top, win);
        *exact = samples_match(st, *f, s, c.expect, c.tol);
        const bool shape = p.visible && p.has_shape && p.shape_info.Type == c.type &&
                           p.shape_info.HotSpot.x == c.hotspot.x &&
                           p.shape_info.HotSpot.y == c.hotspot.y;
        if (shape && pointer_only_frame(st, *f, since)) ++*pointer_frames;
        if (shape && *exact) return Seen::composited;
        if (!p.visible && p.under_rect.w == 0 &&
            (*exact || (c.has_soft && samples_match(st, *f, s, c.soft, c.tol))))
            return Seen::software;
        if (misses++ < 3) { /* transient misses are normal; these explain a failure */
            fprintf(stderr, "  %s: no match in frame %u (DXGI pointer visible %d at %ld,%ld)\n",
                    c.label, f->seq, p.visible, p.x, p.y);
            samples_dump("   ", st, *f, s, c.expect);
        }
        be->release_frame(ctx, f);
    }
    return Seen::none;
}

static void pointer_cells(const MdCaptureBackend *be, MdCaptureCtx *ctx) {
    auto *st = static_cast<DxgiState *>(ctx->backend_data);
    /* Frame coordinates are desktop coordinates minus the frame's origin. */
    const MdCaptureRect fr = ctx->output_rect;
    const RECT out = { fr.x, fr.y, fr.x + (LONG)fr.width, fr.y + (LONG)fr.height };
    POINT pt;
    CHECK(GetCursorPos(&pt));
    if (pt.x < out.left || pt.x >= out.right || pt.y < out.top || pt.y >= out.bottom) {
        printf("SKIP pointer cells: the pointer (%ld,%ld) is not on the captured output\n",
               pt.x, pt.y);
        return;
    }
    const POINT at = { pt.x - out.left, pt.y - out.top }; /* frame coordinates */
    /* A static window around the pointer, inside the output. */
    const LONG half = 120;
    TestWindow tw = {};
    tw.color = RGB(200, 100, 10);
    const Bgr bg = { 10, 100, 200 };
    LONG left = pt.x - half, top = pt.y - half;
    left = left < out.left ? out.left : left > out.right - 2 * half ? out.right - 2 * half : left;
    top = top < out.top ? out.top : top > out.bottom - 2 * half ? out.bottom - 2 * half : top;
    tw.rect = { left, top, left + 2 * half, top + 2 * half };
    const RECT win = { left - out.left, top - out.top, left - out.left + 2 * half,
                       top - out.top + 2 * half };

    const uint32_t red = 0xFFFF0000, clear = 0x00000000, semi = 0x80FF0000, blue = 0xFF0000FF;
    const uint32_t color_quads[QUAD] = { red, clear, semi, blue };
    const bool no_mask[QUAD] = { false, false, false, false };
    const uint32_t green = 0x0000FF00, black = 0x00000000, white = 0x00FFFFFF, blue0 = 0x000000FF;
    const uint32_t masked_quads[QUAD] = { green, black, white, blue0 };
    const bool masked_mask[QUAD] = { false, true, true, false };
    TestCursor cursors[] = {
        { "monochrome", DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, { 5, 7 }, nullptr,
          { { 0, 0, 0 }, { 255, 255, 255 }, bg, inverted(bg) }, 0, {}, false },
        { "color", DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, { 3, 4 }, nullptr,
          { { 0, 0, 255 }, bg, blended({ 0, 0, 255 }, 0x80, bg), { 255, 0, 0 } }, 2, {}, false },
        { "masked color", DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR, { 9, 2 }, nullptr,
          { { 0, 255, 0 }, bg, inverted(bg), { 255, 0, 0 } }, 0,
          { { 0, 0, 0 }, bg, inverted(bg), { 255, 255, 255 } }, true },
    };
    cursors[0].cursor = make_mono_cursor(cursors[0].hotspot);
    cursors[1].cursor = make_color_cursor(cursors[1].hotspot, color_quads, no_mask);
    cursors[2].cursor = make_color_cursor(cursors[2].hotspot, masked_quads, masked_mask);
    for (const TestCursor &c : cursors) CHECK(c.cursor);
    const HCURSOR arrow = LoadCursor(nullptr, IDC_ARROW);
    tw.cursor = arrow; /* differs from every test shape */

    window_start(&tw);
    MdFrame f = {};
    bool moved = false;
    int pointer_only = 0;
    const TestCursor *hardware = nullptr; /* a shape DXGI reports as a pointer */
    for (const TestCursor &c : cursors) {
        drain_to_idle(be, ctx, 300, 3000); /* the previous change's repaints */
        const LONGLONG since = qpc_now();
        SendMessageW(tw.window, WM_SET_TEST_CURSOR, (WPARAM)c.cursor, 0);
        const LONG sx = at.x - c.hotspot.x, sy = at.y - c.hotspot.y;
        int pointer_frames = 0;
        bool exact = false;
        const Seen seen = wait_cursor(be, ctx, c, sx, sy, win, since, &f, &pointer_frames, &exact);
        if (seen == Seen::none) {
            const PointerState &p = st->pointer;
            fprintf(stderr, "FAIL %s pointer never appeared in a frame (DXGI pointer: visible "
                    "%d at %ld,%ld, shape %d type %u hotspot %ld,%ld)\n", c.label, p.visible,
                    p.x, p.y, p.has_shape, p.shape_info.Type, p.shape_info.HotSpot.x,
                    p.shape_info.HotSpot.y);
            ExitProcess(1);
        }
        POINT now;
        CHECK(GetCursorPos(&now));
        moved = moved || now.x != pt.x || now.y != pt.y;
        const PointerState &p = st->pointer;
        char scaled[96] = "";
        if (seen == Seen::composited) {
            /* Position is the shape's top-left: Position + HotSpot is the
             * pointer, and the pixels matched at pointer - hotspot. */
            CHECK(p.shape_info.Width == (UINT)CUR && pointer_shape_height(p.shape_info) == (UINT)CUR);
            if (!moved) CHECK(p.x == sx && p.y == sy);
            pointer_only += pointer_frames;
            hardware = hardware ? hardware : &c;
            if (!scale_is_identity(st->scale)) {
                /* md-jie5: drawn scaled, at the scaled position (the frame's
                 * pixels under it were saved there). */
                const FrameScale &s = st->scale;
                const LONG dx = scale_coord(p.x, s.from_w, s.to_w), dy = scale_coord(p.y, s.from_h, s.to_h);
                const DXGI_OUTDUPL_POINTER_SHAPE_INFO &d = p.drawn_info;
                CHECK(p.drawn_valid && d.Width == scale_length(CUR, s.from_w, s.to_w) &&
                      pointer_shape_height(d) == scale_length(CUR, s.from_h, s.to_h));
                if (dx >= 0 && dy >= 0 && dx + (LONG)d.Width <= (LONG)s.to_w &&
                    dy + (LONG)pointer_shape_height(d) <= (LONG)s.to_h)
                    CHECK((LONG)p.under_rect.x == dx && (LONG)p.under_rect.y == dy &&
                          p.under_rect.w == d.Width);
                snprintf(scaled, sizeof(scaled), "; drawn %ux%u at %ld,%ld of the %ux%u frame",
                         d.Width, pointer_shape_height(d), dx, dy, s.to_w, s.to_h);
            }
        }
        char raw[64] = "";
        if (p.visible && c.type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
            /* Evidence for the premultiplied blend: the 50% red quadrant. */
            const uint8_t *s = p.shape + (size_t)(CUR * 3 / 4) * p.shape_info.Pitch + CUR / 4 * 4;
            snprintf(raw, sizeof(raw), "; 50%% red shape pixel BGRA %u,%u,%u,%u",
                     s[0], s[1], s[2], s[3]);
        }
        char only[64] = "";
        if (pointer_frames)
            snprintf(only, sizeof(only), "; %d pointer-only update(s) delivered", pointer_frames);
        printf("PASS %s pointer in the frame at %ld,%ld (hotspot %ld,%ld): %s%s%s%s\n", c.label,
               sx, sy, c.hotspot.x, c.hotspot.y,
               seen == Seen::composited ? "composited from the DXGI shape"
               : exact ? "software cursor: DWM drew it into the desktop image and DXGI "
                         "reports no pointer, so the backend drew nothing"
                       : "software cursor: DWM drew it into the desktop image reduced to "
                         "monochrome and DXGI reports no pointer, so the backend drew nothing",
               scaled, only, raw);
        be->release_frame(ctx, &f);
    }
    if (moved) puts("note: the user moved the pointer; positions were not compared");

    /* Hide: the pixels under the last pointer go back to the window colour. */
    {
        const TestCursor &c = cursors[2];
        const LONG sx = at.x - c.hotspot.x, sy = at.y - c.hotspot.y;
        const Bgr plain[QUAD] = { bg, bg, bg, bg };
        drain_to_idle(be, ctx, 300, 3000);
        const LONGLONG since = qpc_now();
        SendMessageW(tw.window, WM_SET_TEST_CURSOR, 0, 0);
        int pointer_frames = 0;
        CHECK(wait_pixels(be, ctx, sx, sy, win, plain, 0, since, &f, &pointer_frames));
        CHECK(!st->pointer.visible);
        be->release_frame(ctx, &f);
        puts("PASS hidden pointer: frame delivered, pixels under it restored");
    }

    if (!hardware) {
        /* Every shape, color included, was seen positively drawn by DWM
         * while DXGI reported no pointer (a pointer DXGI reports must
         * composite, or wait_cursor fails): this driver has no hardware
         * pointer, so the backend has nothing to composite. */
        puts("SKIP pointer compositing cells: the display driver shows every test shape, "
             "color included, as a software cursor (DWM draws it into the desktop image "
             "and DXGI reports no pointer), so there is no DXGI pointer to composite");
        window_stop(&tw);
        for (const TestCursor &c : cursors) DestroyCursor(c.cursor);
        return;
    }
    /* Show, then hide, a composited pointer, each by a pointer-only update:
     * the frame delivered for that update alone already shows the pointer
     * exactly, then the pixels under it restored (a later desktop copy
     * would restore them anyway, proving nothing). Shown from hidden, no
     * DWM repaint is involved; the shape changes above can share their
     * update with DWM's erase of the previous software cursor when the
     * test is descheduled for its ~15-30 ms (1 of 80 color changes in
     * qualification). A display power change hides the pointer by itself
     * (DXGI reports it hidden at 0,0 until the wake), so only a hide while
     * the display held one state counts, and an update shared with a
     * desktop present is not pointer-only. Either repeats the cell. */
    {
        const TestCursor &c = *hardware;
        const LONG sx = at.x - c.hotspot.x, sy = at.y - c.hotspot.y;
        const Bgr plain[QUAD] = { bg, bg, bg, bg };
        int attempt = 0, removals = 0;
        for (; attempt < 5 && (!removals || !pointer_only); attempt++) {
            LONGLONG since = qpc_now();
            SendMessageW(tw.window, WM_SET_TEST_CURSOR, (WPARAM)c.cursor, 0);
            int pointer_frames = 0;
            CHECK(wait_pixels(be, ctx, sx, sy, win, c.expect, c.tol, since, &f, &pointer_frames));
            if (pointer_only_frame(st, f, since)) pointer_only++;
            else if (!pointer_only)
                puts("  the shown pointer shared its update with a desktop present; repeated");
            be->release_frame(ctx, &f);
            drain_to_idle(be, ctx, 300, 3000);
            const LONG changes = display_changes_settled();
            const bool on = WaitForSingleObject(display_is_on, 0) == WAIT_OBJECT_0;
            since = qpc_now();
            SendMessageW(tw.window, WM_SET_TEST_CURSOR, 0, 0);
            CHECK(wait_pixels(be, ctx, sx, sy, win, plain, 0, since, &f, &pointer_frames));
            CHECK(!st->pointer.visible);
            const bool by_pointer = pointer_only_frame(st, f, since);
            be->release_frame(ctx, &f);
            if (!on || display_changes_settled() != changes)
                puts("  hide across a display power change; repeated");
            else if (by_pointer)
                removals++;
            else if (pointer_frames)
                puts("  the hide's pointer-only frame still showed the pointer; repeated");
            else
                puts("  removal shared its update with a desktop present; repeated");
        }
        CHECK(pointer_only > 0); /* a shape change alone is a frame */
        CHECK(removals > 0);
        printf("PASS hidden %s pointer removed from the composited frame by a pointer-only "
               "update (attempt %d)\n", c.label, attempt);
    }
    printf("PASS pointer-only shape changes delivered as frames: %d\n", pointer_only);

    /* show_cursor off: the same pointer-only updates are consumed as no
     * damage. An attempt is evidence when get_frame consumed the update
     * (skipped counts it) and answered IDLE, with the display holding one
     * state (a power change sends its own pointer updates and a full
     * redraw). The update arrives within milliseconds of the change; the
     * call then waits out its 50 ms, and other desktop damage meanwhile (the
     * taskbar, a console caret blinking every ~530 ms) is a frame that
     * spoils the attempt. A backend that delivered pointer-only updates as
     * frames spoils every attempt and fails. Power changes are frequent
     * here, not rare: drain_to_idle ends after the wake redraw settles, so
     * each change lands ~100 ms before the console's next power-off (with
     * the old single 150 ms wait, the wake redraw then spoiled every color
     * attempt, md-v9wt). */
    MdCaptureConfig saved = ctx->config;
    be->destroy(ctx);
    *ctx = make_ctx(be, false, saved.output);
    ctx->config.max_width = saved.max_width; /* the same size cap */
    ctx->config.max_height = saved.max_height;
    CHECK(be->init(ctx) == 0 && be->start(ctx) == 0);
    st = static_cast<DxgiState *>(ctx->backend_data);
    int idle_cells = 0, framed = 0, unsteady = 0, unconsumed = 0, attempt = 0;
    for (; attempt < 40 && idle_cells < 2; attempt++) {
        drain_to_idle(be, ctx, 300, 3000);
        const LONG changes = display_changes_settled();
        const bool on = WaitForSingleObject(display_is_on, 0) == WAIT_OBJECT_0;
        const uint32_t skipped = st->skipped;
        SendMessageW(tw.window, WM_SET_TEST_CURSOR,
                     (WPARAM)(attempt % 2 ? arrow : hardware->cursor), 0);
        const double end = now_ms() + 3000;
        int rc;
        do {
            rc = be->get_frame(ctx, &f, 50);
            CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
        } while (rc == MD_CAPTURE_IDLE && st->skipped == skipped && now_ms() < end);
        if (rc == 0) be->release_frame(ctx, &f);
        if (!on || display_changes_settled() != changes) unsteady++;
        else if (rc == 0) framed++;
        else if (st->skipped == skipped) unconsumed++;
        else idle_cells++;
    }
    if (idle_cells < 2)
        fprintf(stderr, "FAIL show_cursor off: %d of %d attempts consumed a pointer-only update "
                "as IDLE (%d delivered a frame, %d across a display power change, %d saw no "
                "update in 3 s)\n", idle_cells, attempt, framed, unsteady, unconsumed);
    CHECK(idle_cells == 2);
    printf("PASS show_cursor off: pointer-only updates stay IDLE (%d attempts: %d spoiled by "
           "desktop damage, %d by a display power change)\n", attempt, framed, unsteady);

    window_stop(&tw);
    for (const TestCursor &c : cursors) DestroyCursor(c.cursor);
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool interactive = argc > 1 && strcmp(argv[1], "--interactive") == 0;
    /* As the host does (md-m5x4): GetCursorPos, window and output
     * rectangles then agree with DXGI's physical pixels on any DPI. */
    CHECK(md_win_dpi_process_init() != MD_DPI_PROCESS_NOT_PER_MONITOR);
    unit_tests();
    gpu_scale_tests();

    const MdCaptureBackend *be = md_capture_backend_create();
    CHECK(be == &dxgi_backend && !be->wait_size && !be->forget_authorization);

    MdCaptureCtx ctx = make_ctx(be, true, nullptr);
    int rc = be->init(&ctx);
    if (!interactive) {
        CHECK(rc == -1 && !ctx.backend_data && !ctx.active);
        ctx = make_ctx(be, true, "99");
        CHECK(be->init(&ctx) == -1 && !ctx.backend_data);
        ctx = make_ctx(be, true, "all");
        CHECK(be->init(&ctx) == -1 && !ctx.backend_data);
        ctx = make_ctx(be, true, nullptr);
        ctx.config.max_width = 640;
        CHECK(be->init(&ctx) == -1 && !ctx.backend_data);
        puts("PASS session 0: init fails cleanly without an interactive desktop");
        puts("ALL DXGI CAPTURE TESTS PASSED (session 0)");
        return 0;
    }
    CHECK(rc == 0 && ctx.backend_data);
    be->destroy(&ctx);
    display_watch_start();
    output_cells(be);

    ctx = make_ctx(be, true, nullptr);
    CHECK(be->init(&ctx) == 0);
    auto *st = static_cast<DxgiState *>(ctx.backend_data);
    printf("output %ux%u\n", ctx.width, ctx.height);
    CHECK(ctx.width >= 64 && ctx.height >= 64 && !ctx.active);

    MdFrame f = {};
    double t0 = now_ms();
    CHECK(be->get_frame(&ctx, &f, 2000) == MD_CAPTURE_ERROR && now_ms() - t0 < 50);
    puts("PASS not started: get_frame -> ERROR promptly");

    CHECK(be->start(&ctx) == 0 && ctx.active);
    uint64_t last_ts = 0;
    uint32_t last_seq = UINT32_MAX;

    /* Undamaged: whatever the desktop was doing, an answer within the
     * timeout that is never ERROR. The display may be off; it must not
     * change state during the timed call (md-4dsa). */
    const auto take = [&](int r) {
        CHECK(r == 0 || r == MD_CAPTURE_IDLE);
        if (r == 0) {
            check_frame(&ctx, st, f, &last_ts, &last_seq);
            be->release_frame(&ctx, &f);
        }
    };
    int discarded = 0;
    double took = 0, gap = 0;
    rc = steady_get_frame(be, &ctx, &f, 300, false, &took, &gap, &discarded, take);
    CHECK(took < 400);
    printf("PASS without test damage: %s after %.0f ms (timeout 300)\n",
           rc == 0 ? "frame" : "IDLE", took);

    const RECT origin = st->out[0].rect;
    TestWindow damage = {};
    damage.rect = { origin.left, origin.top, origin.left + 64, origin.top + 64 };
    damage.animate = true;
    window_start(&damage);
    CHECK(be->get_frame(&ctx, &f, 2000) == 0);
    check_frame(&ctx, st, f, &last_ts, &last_seq);
    CHECK(st->out[0].mapped);
    be->release_frame(&ctx, &f);
    be->release_frame(&ctx, &f); /* idempotent */
    CHECK(!st->out[0].mapped);
    puts("PASS damaged desktop delivers a frame (BGRA, CPU, stride, QPC ns, seq)");

    /* A healthy stream answers 0 or IDLE within the timeout, never ERROR,
     * timed while the display stays on (md-4dsa). MD_DXGI_HEALTHY_REPEAT
     * repeats the cell for qualification runs. */
    char repeat_env[16] = "";
    GetEnvironmentVariableA("MD_DXGI_HEALTHY_REPEAT", repeat_env, sizeof(repeat_env));
    const int repeats = atoi(repeat_env) > 0 ? atoi(repeat_env) : 1;
    int frames = 0, idles = 0;
    double worst_over = 0;
    discarded = 0;
    for (int pass = 0; pass < repeats; pass++) {
        for (uint32_t timeout : { 0u, 0u, 100u, 250u, 250u, 500u }) {
            rc = steady_get_frame(be, &ctx, &f, timeout, true, &took, &gap, &discarded, take);
            const double over = took - timeout;
            worst_over = over > worst_over ? over : worst_over;
            if (over >= 100)
                fprintf(stderr, "timeout %u: %s after %.1f ms with the display steady on "
                        "(longest scheduling gap %.1f ms)\n",
                        timeout, rc == 0 ? "frame" : "IDLE", took, gap);
            CHECK(over < 100); /* GetTickCount64 granularity, staging copy, slack */
            (rc == 0 ? frames : idles)++;
        }
    }
    CHECK(frames > 0);
    printf("PASS healthy stream: %d frames, %d IDLE, worst overrun %.1f ms past timeout "
           "(%d pass(es); %d call(s) across a display power change or a scheduling gap "
           "not timed)\n",
           frames, idles, worst_over, repeats, discarded);

    /* Duplication loss: ERROR promptly, then the HAL's stop + start recovers
     * and the first frame after re-duplicating is delivered. */
    CHECK(frame_failed(&ctx, st, DXGI_ERROR_ACCESS_LOST) == MD_CAPTURE_ERROR);
    CHECK(!ctx.active && !st->out[0].duplication);
    t0 = now_ms();
    CHECK(be->get_frame(&ctx, &f, 2000) == MD_CAPTURE_ERROR && now_ms() - t0 < 50);
    be->stop(&ctx);
    CHECK(be->start(&ctx) == 0 && ctx.active && st->out[0].duplication);
    CHECK(be->get_frame(&ctx, &f, 2000) == 0);
    check_frame(&ctx, st, f, &last_ts, &last_seq);
    puts("PASS access loss -> ERROR promptly; stop + start re-duplicates and delivers");

    /* That frame is still borrowed: the next get_frame must reclaim it before
     * copying into the staging texture again. */
    CHECK(st->out[0].mapped);
    rc = be->get_frame(&ctx, &f, 100);
    CHECK(rc == 0 || rc == MD_CAPTURE_IDLE);
    if (rc == MD_CAPTURE_IDLE) CHECK(!st->out[0].mapped);
    else check_frame(&ctx, st, f, &last_ts, &last_seq);
    be->release_frame(&ctx, &f);
    CHECK(!st->out[0].mapped);
    printf("PASS unreleased frame reclaimed by the next get_frame (%s)\n",
           rc == 0 ? "new frame" : "IDLE");

    window_stop(&damage);

    /* A non-loss failure is reported without tearing the duplication down. */
    CHECK(frame_failed(&ctx, st, E_INVALIDARG) == MD_CAPTURE_ERROR &&
          ctx.active && st->out[0].duplication);

    be->stop(&ctx);
    t0 = now_ms();
    CHECK(!ctx.active && be->get_frame(&ctx, &f, 2000) == MD_CAPTURE_ERROR &&
          now_ms() - t0 < 50);
    puts("PASS stopped: get_frame -> ERROR promptly");
    CHECK(be->start(&ctx) == 0 && ctx.active);

    rotation_cells(be, &ctx);
    pointer_cells(be, &ctx);
    be->stop(&ctx);

    be->destroy(&ctx);
    CHECK(!ctx.backend_data);
    all_cells(be);
    cap_cells(be);
    puts("ALL DXGI CAPTURE TESTS PASSED (interactive)");
    return 0;
}
