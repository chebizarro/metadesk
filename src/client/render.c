/*
 * metadesk — render.c
 * SDL2 frame display for the human video client.
 *
 * Architecture:
 *   - One SDL_Window; accelerated SDL renderer chosen by a probed plan
 *     (md-rnc), software last
 *   - One SDL_Texture in STREAMING mode (RGBA, updated per frame)
 *   - vsync disabled for lowest latency (spec §9.1: <2ms present)
 *   - Texture is recreated on resolution change
 *   - Window is resizable; frame is scaled to fit
 *
 * The renderer exposes SDL handles for ImGui integration (M1.8).
 * ImGui will render on top of the video frame texture.
 */
#include "render.h"
#include "video_geometry.h"
#define MD_LOG_TAG "render"
#include "log.h"

#include <SDL2/SDL.h>

#include <libavutil/frame.h>
#include <stdlib.h>
#include <stdio.h>

struct MdRenderer {
    SDL_Window   *window;
    SDL_Renderer *sdl_renderer;
    SDL_Texture  *texture;

    Uint32        tex_format;
    SDL_YUV_CONVERSION_MODE tex_yuv_mode, saved_yuv_mode;
    Uint32        yuv_formats;   /* renderer-native formats only */
    uint32_t      tex_width;     /* current texture dimensions     */
    uint32_t      tex_height;
    uint32_t      win_width;     /* current window dimensions (points) */
    uint32_t      win_height;
    uint32_t      out_width;     /* renderer output size (pixels)      */
    uint32_t      out_height;
    float         hidpi_scale_x; /* pixels / points (1.0 on non-HiDPI) */
    float         hidpi_scale_y;
    bool          open;          /* false after window close event  */
    bool          manual_window;
    MdVideoRect   auto_window;   /* last geometry observed after a fit */
    MdVideoRect   requested_window; /* geometry may arrive in separate events */

    MdSdlEventCallback event_cb; /* receives every SDL event first    */
    void              *event_userdata;
};

/* ── Internal helpers ────────────────────────────────────────── */

/* Some window managers cannot report decorations before the window is shown. */
static const MdWindowBorders fallback_borders = {40, 8, 8, 8};

static bool compositor_places_window(void) {
    return SDL_strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0;
}

static int launch_display(void) {
    /* Wayland has no global pointer position; the compositor places windows. */
    if (compositor_places_window())
        return 0;
    SDL_Point p;
    SDL_GetGlobalMouseState(&p.x, &p.y);
    int display = SDL_GetPointDisplayIndex(&p);
    return display >= 0 ? display : 0;
}

static MdVideoRect work_area(int display) {
    SDL_Rect full = {0}, usable = {0};
    if (SDL_GetDisplayBounds(display, &full) < 0) full = (SDL_Rect){0};
    if (SDL_GetDisplayUsableBounds(display, &usable) < 0) usable = (SDL_Rect){0};
    return md_window_work_area((MdVideoRect){full.x, full.y, full.w, full.h},
                               (MdVideoRect){usable.x, usable.y, usable.w, usable.h});
}

static MdVideoRect window_rect(SDL_Window *window) {
    MdVideoRect r = {0};
    SDL_GetWindowPosition(window, &r.x, &r.y);
    SDL_GetWindowSize(window, &r.w, &r.h);
    return r;
}

static void fit_window(MdRenderer *r, uint32_t width, uint32_t height, int display) {
    MdVideoRect work = work_area(display);
    MdWindowBorders b;
    if (SDL_GetWindowBordersSize(r->window, &b.top, &b.left, &b.bottom, &b.right) < 0)
        b = fallback_borders;
    MdVideoRect fit = md_window_fit(width, height, work, b);
    MdVideoRect before = window_rect(r->window);
    if (fit.w > 0 && fit.h > 0) {
        if (fit.w != before.w || fit.h != before.h) {
            SDL_SetWindowSize(r->window, fit.w, fit.h);
            before = window_rect(r->window);
        }
        if (!compositor_places_window() && (fit.x != before.x || fit.y != before.y))
            SDL_SetWindowPosition(r->window, fit.x, fit.y);
    }
    r->auto_window = window_rect(r->window);
    r->requested_window = fit.w > 0 ? fit : r->auto_window;
    if (compositor_places_window()) {
        r->requested_window.x = r->auto_window.x;
        r->requested_window.y = r->auto_window.y;
    }
    MD_LOG_I("window rect=(%d,%d %dx%d) requested=(%d,%d %dx%d) display=%d work=(%d,%d %dx%d)%s",
             r->auto_window.x, r->auto_window.y, r->auto_window.w, r->auto_window.h,
             fit.x, fit.y, fit.w, fit.h, display, work.x, work.y, work.w, work.h,
             fit.w > 0 ? "" : " (no fit; window manager placement)");
}

static void update_window_size(MdRenderer *r) {
    MdVideoRect actual = window_rect(r->window);
    if (actual.w > 0) r->win_width = (uint32_t)actual.w;
    if (actual.h > 0) r->win_height = (uint32_t)actual.h;
    md_renderer_update_hidpi_scale(r);
}

static void note_window_geometry(MdRenderer *r) {
    /* A requested move and resize can be acknowledged independently by SDL.
     * Geometry other than those requests belongs to the user/window manager. */
    MdVideoRect actual = window_rect(r->window);
    if (compositor_places_window()) {
        r->auto_window.x = actual.x;
        r->auto_window.y = actual.y;
        r->requested_window.x = actual.x;
        r->requested_window.y = actual.y;
    }
    if (!md_window_acknowledge(&r->auto_window, r->requested_window, actual))
        r->manual_window = true;
}

static void fit_stream_window(MdRenderer *r, uint32_t width, uint32_t height) {
    note_window_geometry(r);
    if (r->manual_window || (SDL_GetWindowFlags(r->window) &
        (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED | SDL_WINDOW_FULLSCREEN))) return;
    int display = SDL_GetWindowDisplayIndex(r->window);
    fit_window(r, width, height, display >= 0 ? display : launch_display());
    update_window_size(r);
}

/* (Re)create the streaming texture to match frame dimensions. */
static int ensure_texture(MdRenderer *r, uint32_t width, uint32_t height, Uint32 format,
                          SDL_YUV_CONVERSION_MODE mode) {
    if (r->texture && r->tex_format == format && r->tex_yuv_mode == mode &&
        r->tex_width == width && r->tex_height == height)
        return 0;

    if (r->texture) {
        SDL_DestroyTexture(r->texture);
        r->texture = NULL;
    }

    /* SDL uses ABGR8888 for RGBA byte order on little-endian.
     * Our decoded frames are RGBA (R in byte 0), which maps to
     * SDL_PIXELFORMAT_ABGR8888 on LE or SDL_PIXELFORMAT_RGBA32. */
    SDL_YUV_CONVERSION_MODE saved = SDL_GetYUVConversionMode();
    SDL_SetYUVConversionMode(mode);
    r->texture = SDL_CreateTexture(r->sdl_renderer,
                                   format,
                                   SDL_TEXTUREACCESS_STREAMING,
                                   (int)width, (int)height);
    SDL_SetYUVConversionMode(saved);
    if (!r->texture) {
        fprintf(stderr, "render: failed to create %ux%u texture: %s\n",
                width, height, SDL_GetError());
        return -1;
    }

    bool resized = r->tex_width != width || r->tex_height != height;
    r->tex_format = format;
    r->tex_yuv_mode = mode;
    r->tex_width  = width;
    r->tex_height = height;

    if (resized) fit_stream_window(r, width, height);

    return 0;
}

/* SDL drivers that accept windows but present them nowhere a person can
 * see. SDL 2 selects "offscreen" on its own when no display is reachable. */
static const char *const k_headless_video_drivers[] = {
    "offscreen", "dummy", "evdev",
};

static bool g_display_open;

/* ── Renderer selection (md-rnc) ─────────────────────────────── */

size_t md_render_driver_plan(const MdRenderDriver *drivers, size_t n,
                             const char *hint, MdRenderDriverUsable usable,
                             void *userdata, int *order, size_t cap) {
    size_t count = 0;
    int hinted = -1;
    for (size_t i = 0; hint && *hint && i < n; i++) {
        if (drivers[i].name && SDL_strcasecmp(drivers[i].name, hint) == 0) {
            hinted = (int)i;
            break;
        }
    }
    /* Pass 0: the hint; pass 1: accelerated drivers; pass 2: the rest. */
    for (int pass = 0; pass < 3; pass++) {
        for (size_t i = 0; i < n && count < cap; i++) {
            bool in_pass = pass == 0 ? (int)i == hinted
                         : (int)i != hinted && drivers[i].accelerated == (pass == 1);
            if (!in_pass || !drivers[i].name)
                continue;
            if (usable && !usable(drivers[i].name, userdata))
                continue;
            order[count++] = (int)i;
        }
    }
    return count;
}

const char *md_render_framebuffer_accel(const MdRenderDriver *drivers,
                                        const int *order, size_t planned) {
    for (size_t k = 0; k < planned; k++) {
        if (drivers[order[k]].accelerated)
            return drivers[order[k]].name;
    }
    return "0";
}

#if !defined(__APPLE__) && !defined(_WIN32) && !defined(__ANDROID__)
/* True if `env` (an SDL library override, used alone when set) or else `a`
 * or `b` loads; otherwise reports what could not be loaded. */
static bool gl_library_loads(const char *env, const char *a, const char *b,
                             char *missing, size_t missing_len) {
    const char *forced = SDL_getenv(env);
    const char *names[] = { forced && *forced ? forced : a, forced && *forced ? NULL : b };
    for (size_t i = 0; i < 2; i++) {
        void *lib = names[i] ? SDL_LoadObject(names[i]) : NULL;
        if (lib) {
            SDL_UnloadObject(lib);
            return true;
        }
    }
    SDL_ClearError();
    snprintf(missing, missing_len, "%s%s%s", names[0], names[1] ? " or " : "",
             names[1] ? names[1] : "");
    return false;
}
#endif

/* SDL 2.30's GL renderers on EGL video drivers (Wayland, KMSDRM) segfault
 * instead of failing when a library they need is absent: "opengl" without
 * libGL.so.1/libOpenGL.so.0 or without libEGL, "opengles2" without
 * libGLESv2 or libEGL. A crash cannot be retried, so each GL driver's
 * libraries are probed before it is tried. X11 creates GL contexts through
 * GLX (GLES included) and reports load failures, so there only desktop GL is
 * required of "opengl". Apple and Windows always ship their system GL. */
static bool render_driver_usable(const char *name, void *userdata) {
    int *skipped = userdata;
#if defined(__APPLE__) || defined(_WIN32) || defined(__ANDROID__)
    (void)name;
    (void)skipped;
    return true;
#else
    bool gl = SDL_strcasecmp(name, "opengl") == 0;
    bool gles2 = SDL_strcasecmp(name, "opengles2") == 0;
    bool gles1 = SDL_strcasecmp(name, "opengles") == 0;
    const char *video = SDL_GetCurrentVideoDriver();
    bool x11 = video && SDL_strcasecmp(video, "x11") == 0;
    if (!gl && (x11 || (!gles2 && !gles1)))
        return true;
    char missing[256] = "";
    bool ok = (gl ? gl_library_loads("SDL_VIDEO_GL_DRIVER", "libGL.so.1", "libOpenGL.so.0",
                                     missing, sizeof(missing))
                  : gl_library_loads("SDL_VIDEO_GL_DRIVER",
                                     gles2 ? "libGLESv2.so.2" : "libGLESv1_CM.so.1", NULL,
                                     missing, sizeof(missing)))
           && (x11 || gl_library_loads("SDL_VIDEO_EGL_DRIVER", "libEGL.so.1", NULL,
                                       missing, sizeof(missing)));
    if (!ok) {
        fprintf(stderr, "render: skipping SDL renderer '%s': cannot load %s\n", name, missing);
        (*skipped)++;
    }
    return ok;
#endif
}

#define MD_MAX_RENDER_DRIVERS 16

static SDL_Renderer *create_sdl_renderer(SDL_Window *window) {
    MdRenderDriver drivers[MD_MAX_RENDER_DRIVERS];
    SDL_RendererInfo info;
    int n = SDL_GetNumRenderDrivers();
    size_t count = 0;
    for (int i = 0; i < n && count < MD_MAX_RENDER_DRIVERS; i++, count++) {
        bool ok = SDL_GetRenderDriverInfo(i, &info) == 0;
        drivers[count].name = ok ? info.name : NULL;  /* static driver strings */
        drivers[count].accelerated = ok && (info.flags & SDL_RENDERER_ACCELERATED);
    }
    int order[MD_MAX_RENDER_DRIVERS], skipped = 0;
    size_t planned = md_render_driver_plan(drivers, count, SDL_GetHint(SDL_HINT_RENDER_DRIVER),
                                           render_driver_usable, &skipped, order, MD_MAX_RENDER_DRIVERS);
    /* Normal priority: an operator's SDL_FRAMEBUFFER_ACCELERATION still wins. */
    if (skipped)
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION,
                    md_render_framebuffer_accel(drivers, order, planned));
    /* The stream is already paced; a compositor wait delays socket, input
     * and audio servicing. Keep the operator/fixture hint as an override. */
    SDL_SetHintWithPriority(SDL_HINT_RENDER_VSYNC, "0", SDL_HINT_DEFAULT);
    for (size_t k = 0; k < planned; k++) {
        const MdRenderDriver *d = &drivers[order[k]];
        SDL_Renderer *ren = SDL_CreateRenderer(window, order[k],
            d->accelerated ? SDL_RENDERER_ACCELERATED : SDL_RENDERER_SOFTWARE);
        if (ren)
            return ren;
        const char *err = SDL_GetError();
        fprintf(stderr, "render: SDL renderer '%s' failed: %s\n", d->name,
                err && *err ? err : "no error reported");
    }
    return NULL;
}

/* ── Public API ──────────────────────────────────────────────── */

int md_renderer_open_display(void) {
    if (g_display_open)
        return 0;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "render: SDL_Init failed: %s\n", SDL_GetError());
        SDL_Quit();
        return -1;
    }
    const char *driver = SDL_GetCurrentVideoDriver();
    /* tests/viewer_stream_fixture.c renders offscreen at simulated vsync. */
#ifndef MD_RENDER_HEADLESS_TEST
    for (size_t i = 0; i < sizeof(k_headless_video_drivers) / sizeof(*k_headless_video_drivers); i++) {
        if (driver && SDL_strcasecmp(driver, k_headless_video_drivers[i]) == 0) {
            fprintf(stderr, "render: SDL video driver '%s' has no visible output\n", driver);
            SDL_Quit();
            return -1;
        }
    }
#endif
    fprintf(stderr, "render: SDL video driver '%s'\n", driver ? driver : "?");
    g_display_open = true;
    return 0;
}

void md_renderer_close_display(void) {
    if (!g_display_open)
        return;
    SDL_Quit();
    g_display_open = false;
}

MdRenderer *md_renderer_create(uint32_t width, uint32_t height, const char *title) {
    if (md_renderer_open_display() < 0)
        return NULL;
    MdRenderer *r = calloc(1, sizeof(MdRenderer));
    if (!r) return NULL;

    /* Never center an oversized startup window. Fit before showing it, then
     * refine the placement using the actual native decoration sizes. */
    int display = launch_display();
    MdVideoRect initial = md_window_fit(width, height, work_area(display), fallback_borders);
    r->window = SDL_CreateWindow(
        title ? title : "metadesk",
        initial.w > 0 ? initial.x : (int)SDL_WINDOWPOS_UNDEFINED_DISPLAY(display),
        initial.h > 0 ? initial.y : (int)SDL_WINDOWPOS_UNDEFINED_DISPLAY(display),
        initial.w > 0 ? initial.w : 640, initial.h > 0 ? initial.h : 360,
        SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);

    if (!r->window) {
        fprintf(stderr, "render: SDL_CreateWindow failed: %s\n", SDL_GetError());
        free(r);
        return NULL;
    }

    /* vsync disabled for low latency: SDL_RENDERER_PRESENTVSYNC is
     * intentionally NOT set (spec §9.1). */
    r->sdl_renderer = create_sdl_renderer(r->window);
    SDL_RendererInfo formats;
    if (r->sdl_renderer && SDL_GetRendererInfo(r->sdl_renderer, &formats) == 0 &&
        (formats.flags & SDL_RENDERER_ACCELERATED)) {
        for (Uint32 i = 0; i < formats.num_texture_formats; i++) {
            if (formats.texture_formats[i] == SDL_PIXELFORMAT_NV12) r->yuv_formats |= 1u;
            if (formats.texture_formats[i] == SDL_PIXELFORMAT_IYUV) r->yuv_formats |= 2u;
        }
    }
    if (!r->sdl_renderer) {
        fprintf(stderr, "render: SDL_CreateRenderer failed: no SDL renderer could be created\n");
        SDL_DestroyWindow(r->window);
        free(r);
        return NULL;
    }
    SDL_RendererInfo info;
    if (SDL_GetRendererInfo(r->sdl_renderer, &info) == 0)
        fprintf(stderr, "render: SDL renderer '%s' (%s)\n", info.name,
                (info.flags & SDL_RENDERER_ACCELERATED) ? "accelerated" : "software");

    /* Set scaling quality to linear for smooth resize */
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");

    SDL_ShowWindow(r->window);
    SDL_PumpEvents();
    /* X11 decoration extents may only be available after mapping, and
     * Wayland may have placed the window on an output other than display 0. */
    int mapped_display = SDL_GetWindowDisplayIndex(r->window);
    fit_window(r, width, height,
               compositor_places_window() && mapped_display >= 0 ? mapped_display : display);
    r->open = true;
    update_window_size(r);

    return r;
}

int md_renderer_update_frame(MdRenderer *r, const uint8_t *rgba,
                             uint32_t width, uint32_t height) {
    if (!r || !r->open || !rgba || width == 0 || height == 0)
        return -1;

    /* Ensure texture matches frame dimensions */
    if (ensure_texture(r, width, height, SDL_PIXELFORMAT_ABGR8888, SDL_YUV_CONVERSION_BT601) < 0)
        return -1;

    /* Upload RGBA pixel data to the streaming texture.
     * SDL_UpdateTexture copies from our buffer to the GPU texture. */
    int stride = (int)(width * 4);
    if (SDL_UpdateTexture(r->texture, NULL, rgba, stride) < 0) {
        fprintf(stderr, "render: SDL_UpdateTexture failed: %s\n", SDL_GetError());
        return -1;
    }
    return 0;
}

int md_renderer_update_yuv(MdRenderer *r, const AVFrame *frame) {
    if (!r || !r->open || !r->yuv_formats) return -1;
    bool nv12 = frame->format == AV_PIX_FMT_NV12;
    Uint32 bit = nv12 ? 1u : 2u;
    bool full = frame->color_range == AVCOL_RANGE_JPEG || frame->format == AV_PIX_FMT_YUVJ420P;
    bool bt709 = frame->colorspace == AVCOL_SPC_BT709;
    /* SDL2 exposes no full-range BT.709 texture mode. Use RGBA there. */
    if (full && bt709) return -1;
    SDL_YUV_CONVERSION_MODE mode = full ? SDL_YUV_CONVERSION_JPEG :
                                  bt709 ? SDL_YUV_CONVERSION_BT709 : SDL_YUV_CONVERSION_BT601;
    if ((!nv12 && frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) || !(r->yuv_formats & bit) ||
        frame->linesize[0] <= 0 || frame->linesize[1] <= 0 ||
        (!nv12 && frame->linesize[2] <= 0)) return -1;
    int rc = ensure_texture(r, frame->width, frame->height,
                            nv12 ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_IYUV, mode);
    if (rc == 0) {
        if (nv12)
            rc = SDL_UpdateNVTexture(r->texture, NULL, frame->data[0], frame->linesize[0],
                                    frame->data[1], frame->linesize[1]);
        else
            rc = SDL_UpdateYUVTexture(r->texture, NULL, frame->data[0], frame->linesize[0],
                                     frame->data[1], frame->linesize[1],
                                     frame->data[2], frame->linesize[2]);
    }
    if (rc < 0) r->yuv_formats &= ~bit;
    return rc;
}

void md_renderer_begin_frame(MdRenderer *r) {
    if (!r || !r->open)
        return;
    /* Some SDL2 drivers choose the shader when queued draws execute,
     * rather than when the texture is created (Metal). */
    r->saved_yuv_mode = SDL_GetYUVConversionMode();
    SDL_SetYUVConversionMode(r->tex_yuv_mode);
    /* Draw the whole frame — video AND the ImGui overlay — in one coordinate
     * system: logical points at the HiDPI render scale. This keeps the
     * overlay's hit-testing (ImGui works in points) aligned with where it is
     * drawn, so dragging behaves correctly.
     *
     * Steps:
     *  - viewport: force the full output in pixels. On a HiDPI macOS window
     *    the default viewport is the window POINT size, which would clip the
     *    frame to the top-left quarter of the drawable.
     *  - video: fit the source aspect in physical pixels; clear the bars.
     *  - overlay: restore the HiDPI factor for ImGui's point-sized geometry.
     *  - clip: clear any leftover ImGui scissor rect. */
    int out_w = 0, out_h = 0;
    SDL_GetRendererOutputSize(r->sdl_renderer, &out_w, &out_h);
    SDL_RenderSetScale(r->sdl_renderer, 1.0f, 1.0f);
    if (out_w > 0 && out_h > 0) {
        SDL_Rect vp = { 0, 0, out_w, out_h };
        SDL_RenderSetViewport(r->sdl_renderer, &vp);
    }
    SDL_RenderSetClipRect(r->sdl_renderer, NULL);
    SDL_SetRenderDrawColor(r->sdl_renderer, 0, 0, 0, 255);
    SDL_RenderClear(r->sdl_renderer);
    if (r->texture) {
        MdVideoRect fit = md_video_fit(r->tex_width, r->tex_height, out_w, out_h);
        SDL_Rect dst = { fit.x, fit.y, fit.w, fit.h };
        if (dst.w > 0 && dst.h > 0)
            SDL_RenderCopy(r->sdl_renderer, r->texture, NULL, &dst);
    }
    SDL_RenderSetScale(r->sdl_renderer, r->hidpi_scale_x, r->hidpi_scale_y);
}

void md_renderer_end_frame(MdRenderer *r) {
    if (!r || !r->open)
        return;
    SDL_RenderPresent(r->sdl_renderer);
    SDL_SetYUVConversionMode(r->saved_yuv_mode);
}

int md_renderer_present(MdRenderer *r, const uint8_t *rgba,
                        uint32_t width, uint32_t height) {
    if (md_renderer_update_frame(r, rgba, width, height) < 0)
        return -1;
    md_renderer_begin_frame(r);
    md_renderer_end_frame(r);
    return 0;
}

void md_renderer_reset_frame(MdRenderer *r) {
    if (!r) return;
    SDL_DestroyTexture(r->texture);
    r->texture = NULL;
    r->tex_width = r->tex_height = 0;
}

int md_renderer_poll_events(MdRenderer *r) {
    if (!r || !r->open)
        return -1;

    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        /* Give the overlay first sight of every event (single pump) */
        if (r->event_cb)
            r->event_cb(&event, r->event_userdata);

        switch (event.type) {
        case SDL_QUIT:
            r->open = false;
            return -1;

        case SDL_KEYDOWN:
        case SDL_KEYUP:
            if (!r->event_cb && event.key.keysym.sym == SDLK_ESCAPE && event.type == SDL_KEYDOWN) {
                r->open = false;
                return -1;
            }
            break;

        case SDL_WINDOWEVENT:
            if (event.window.windowID != SDL_GetWindowID(r->window)) break;
            if (event.window.event == SDL_WINDOWEVENT_CLOSE) {
                r->open = false;
                return -1;
            }
            if (event.window.event == SDL_WINDOWEVENT_MAXIMIZED ||
                event.window.event == SDL_WINDOWEVENT_MINIMIZED)
                r->manual_window = true;
            if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                event.window.event == SDL_WINDOWEVENT_MOVED ||
                event.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED) {
                note_window_geometry(r);
                update_window_size(r);
            }
            break;


        default:
            break;
        }
    }

    return 0;
}

int md_renderer_get_window_size(const MdRenderer *r, uint32_t *w, uint32_t *h) {
    if (!r || !w || !h) return -1;
    *w = r->win_width;
    *h = r->win_height;
    return 0;
}

void md_renderer_set_event_callback(MdRenderer *r, MdSdlEventCallback cb,
                                        void *userdata) {
    if (!r) return;
    r->event_cb = cb;
    r->event_userdata = userdata;
}

void md_renderer_update_hidpi_scale(MdRenderer *r) {
    if (!r || !r->sdl_renderer || !r->window) return;

    int out_w = 0, out_h = 0;
    SDL_GetRendererOutputSize(r->sdl_renderer, &out_w, &out_h);
    r->out_width  = (uint32_t)(out_w > 0 ? out_w : r->win_width);
    r->out_height = (uint32_t)(out_h > 0 ? out_h : r->win_height);

    r->hidpi_scale_x = r->win_width  > 0
        ? (float)r->out_width  / (float)r->win_width  : 1.0f;
    r->hidpi_scale_y = r->win_height > 0
        ? (float)r->out_height / (float)r->win_height : 1.0f;

    if (r->hidpi_scale_x != 1.0f || r->hidpi_scale_y != 1.0f) {
        fprintf(stderr, "render: HiDPI scale %.2fx%.2f (window %ux%u, output %ux%u)\n",
                r->hidpi_scale_x, r->hidpi_scale_y,
                r->win_width, r->win_height,
                r->out_width, r->out_height);
    }
}

void *md_renderer_get_sdl_window(MdRenderer *r) {
    return r ? r->window : NULL;
}

void *md_renderer_get_sdl_renderer(MdRenderer *r) {
    return r ? r->sdl_renderer : NULL;
}

bool md_renderer_is_open(const MdRenderer *r) {
    return r ? r->open : false;
}

void md_renderer_destroy(MdRenderer *r) {
    if (!r) return;

    if (r->texture)
        SDL_DestroyTexture(r->texture);
    if (r->sdl_renderer)
        SDL_DestroyRenderer(r->sdl_renderer);
    if (r->window)
        SDL_DestroyWindow(r->window);

    free(r);
}
