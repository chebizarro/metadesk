#include "host_screenshot.h"

#include <png.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t *data;
    size_t size, capacity;
    HostScreenshotStatus error;
} PngOutput;

static void png_fail(png_structp png, png_const_charp message) {
    (void)message;
    png_longjmp(png, 1);
}

static void png_ignore_warning(png_structp png, png_const_charp message) {
    (void)png;
    (void)message;
}

static png_voidp png_alloc(png_structp png, png_alloc_size_t size) {
    PngOutput *out = png_get_mem_ptr(png);
    void *data = malloc(size);
    if (!data) out->error = HOST_SCREENSHOT_OOM;
    return data;
}

static void png_dealloc(png_structp png, png_voidp data) {
    (void)png;
    free(data);
}

static void png_append(png_structp png, png_bytep data, png_size_t size) {
    PngOutput *out = png_get_io_ptr(png);
    if (size > HOST_SCREENSHOT_PNG_MAX - out->size) {
        out->error = HOST_SCREENSHOT_TOO_LARGE;
        png_error(png, "screenshot exceeds PNG limit");
    }
    size_t needed = out->size + size;
    if (needed > out->capacity) {
        size_t capacity = out->capacity ? out->capacity : 4096;
        while (capacity < needed) {
            capacity *= 2;
            if (capacity > HOST_SCREENSHOT_PNG_MAX) capacity = HOST_SCREENSHOT_PNG_MAX;
        }
        uint8_t *next = realloc(out->data, capacity);
        if (!next) {
            out->error = HOST_SCREENSHOT_OOM;
            png_error(png, "allocating screenshot output");
        }
        out->data = next;
        out->capacity = capacity;
    }
    memcpy(out->data + out->size, data, size);
    out->size = needed;
}

/* Mutable cleanup state lives in the caller, outside the setjmp frame. */
static HostScreenshotStatus write_png(png_structp png, png_infop info,
    PngOutput *output, uint8_t *rgb, uint32_t width, uint32_t height,
    bool (*cancelled)(void *), void *cancel_data) {
    if (setjmp(png_jmpbuf(png))) return output->error;
    png_set_write_fn(png, output, png_append, NULL);
    png_set_IHDR(png, info, width, height, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (uint32_t y = 0; y < height; y++) {
        if (cancelled && cancelled(cancel_data)) return HOST_SCREENSHOT_CANCELLED;
        png_write_row(png, rgb + (size_t)y * width * 3);
    }
    if (cancelled && cancelled(cancel_data)) return HOST_SCREENSHOT_CANCELLED;
    png_write_end(png, info);
    return HOST_SCREENSHOT_OK;
}

/* Box filter by exact source-pixel coverage. In each axis the destination
 * footprint is `src` units wide, and a source pixel is `dst` units wide. */
static HostScreenshotStatus downscale(uint8_t **rgb, uint32_t sw, uint32_t sh,
    uint32_t dw, uint32_t dh, bool (*cancelled)(void *), void *cancel_data) {
    if (dw == sw && dh == sh) return HOST_SCREENSHOT_OK;
    uint8_t *scaled = malloc((size_t)dw * dh * 3);
    if (!scaled) return HOST_SCREENSHOT_OOM;
    uint64_t area = (uint64_t)sw * sh;
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t top = y * sh, bottom = top + sh;
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t left = x * sw, right = left + sw;
            uint64_t sum[3] = {0};
            for (uint32_t sy = top / dh; sy * dh < bottom; sy++) {
                if (x == 0 && cancelled && cancelled(cancel_data)) {
                    free(scaled);
                    return HOST_SCREENSHOT_CANCELLED;
                }
                uint32_t lo = sy * dh, hi = lo + dh;
                uint32_t wy = (hi < bottom ? hi : bottom) - (lo > top ? lo : top);
                for (uint32_t sx = left / dw; sx * dw < right; sx++) {
                    lo = sx * dw; hi = lo + dw;
                    uint32_t wx = (hi < right ? hi : right) - (lo > left ? lo : left);
                    uint32_t weight = wx * wy;
                    const uint8_t *p = *rgb + ((size_t)sy * sw + sx) * 3;
                    for (unsigned c = 0; c < 3; c++) sum[c] += p[c] * weight;
                }
            }
            uint8_t *p = scaled + ((size_t)y * dw + x) * 3;
            for (unsigned c = 0; c < 3; c++) p[c] = (uint8_t)((sum[c] + area / 2) / area);
        }
    }
    free(*rgb);
    *rgb = scaled;
    return HOST_SCREENSHOT_OK;
}

static HostScreenshotStatus encode(HostCaptureFrame *snapshot,
    const MdCaptureRegion *region, uint8_t *rgb, const char *screenshot_id,
    uint32_t edge, bool (*cancelled)(void *), void *cancel_data, HostScreenshot *out) {
    if (out) *out = (HostScreenshot){0};
    if (!snapshot) {
        free(rgb);
        return HOST_SCREENSHOT_INVALID;
    }
    MdFrame frame = snapshot->frame;
    MdCaptureCropResult crop = MD_CAPTURE_CROP_INVALID;
    if (out && (!edge || (edge >= MD_COMPUTER_LONG_EDGE_MIN &&
        edge <= MD_COMPUTER_LONG_EDGE_MAX && screenshot_id && screenshot_id[0] &&
        strlen(screenshot_id) <= MD_COMPUTER_ID_MAX))) {
        *out = (HostScreenshot){
            .source_width = frame.width, .source_height = frame.height,
            .region = region ? *region : (MdCaptureRegion){0, 0, frame.width, frame.height},
            .rect = snapshot->rect, .generation = snapshot->generation,
            .capture_ns = frame.timestamp_ns, .frame_seq = frame.seq,
        };
        if (!cancelled || !cancelled(cancel_data))
            crop = rgb ? MD_CAPTURE_CROP_OK : md_capture_crop_checked(&frame, &out->region, &rgb);
        else {
            free(rgb);
            free(frame.data);
            *snapshot = (HostCaptureFrame){0};
            return HOST_SCREENSHOT_CANCELLED;
        }
    }
    free(frame.data);
    *snapshot = (HostCaptureFrame){0};
    if (crop != MD_CAPTURE_CROP_OK) free(rgb);
    switch (crop) {
    case MD_CAPTURE_CROP_OK: break;
    case MD_CAPTURE_CROP_UNSUPPORTED: return HOST_SCREENSHOT_UNSUPPORTED;
    case MD_CAPTURE_CROP_TOO_LARGE: return HOST_SCREENSHOT_TOO_LARGE;
    case MD_CAPTURE_CROP_OOM: return HOST_SCREENSHOT_OOM;
    default: return HOST_SCREENSHOT_INVALID;
    }

    uint32_t width = (uint32_t)out->region.width, height = (uint32_t)out->region.height;
    if (edge) {
        uint32_t long_edge = width > height ? width : height;
        if (long_edge > edge) {
            width = (uint32_t)((uint64_t)width * edge / long_edge);
            height = (uint32_t)((uint64_t)height * edge / long_edge);
            if (!width) width = 1;
            if (!height) height = 1;
        }
        HostScreenshotStatus status = downscale(&rgb, (uint32_t)out->region.width,
            (uint32_t)out->region.height, width, height, cancelled, cancel_data);
        if (status != HOST_SCREENSHOT_OK) {
            free(rgb);
            return status;
        }
    }
    PngOutput output = { .error = HOST_SCREENSHOT_ENCODE_ERROR };
    png_structp png = png_create_write_struct_2(PNG_LIBPNG_VER_STRING, NULL,
        png_fail, png_ignore_warning, &output, png_alloc, png_dealloc);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    HostScreenshotStatus status = info ? write_png(png, info, &output, rgb,
        width, height,
        cancelled, cancel_data) : output.error;
    png_destroy_write_struct(&png, &info);
    free(rgb);
    if (status == HOST_SCREENSHOT_OK) {
        out->png = output.data;
        out->png_size = output.size;
        if (edge) {
            memcpy(out->screenshot_id, screenshot_id, strlen(screenshot_id) + 1);
            out->width = width;
            out->height = height;
            out->scale_x = (double)width / out->region.width;
            out->scale_y = (double)height / out->region.height;
        }
    } else {
        free(output.data);
    }
    return status;
}

HostScreenshotStatus host_screenshot_encode(HostCaptureFrame *snapshot,
    const MdCaptureRegion *region, uint8_t *rgb, bool (*cancelled)(void *), void *cancel_data,
    HostScreenshot *out) {
    return encode(snapshot, region, rgb, NULL, 0, cancelled, cancel_data, out);
}

HostScreenshotStatus host_screenshot_encode_scaled(HostCaptureFrame *snapshot,
    const MdCaptureRegion *region, uint8_t *rgb, const char *screenshot_id,
    uint32_t max_long_edge, bool (*cancelled)(void *), void *cancel_data,
    HostScreenshot *out) {
    return encode(snapshot, region, rgb, screenshot_id,
        max_long_edge ? max_long_edge : MD_COMPUTER_LONG_EDGE_DEFAULT, cancelled, cancel_data, out);
}

bool host_screenshot_to_frame(const HostScreenshot *image, uint32_t x, uint32_t y,
    uint32_t *frame_x, uint32_t *frame_y) {
    if (!image || !image->screenshot_id[0] || !frame_x || !frame_y ||
        x >= image->width || y >= image->height) return false;
    const MdCaptureRegion *r = &image->region;
    if (r->x < 0 || r->x >= image->source_width || r->width < image->width ||
        r->width > image->source_width - r->x ||
        r->y < 0 || r->y >= image->source_height || r->height < image->height ||
        r->height > image->source_height - r->y) return false;
    /* Equivalent to floor((p + 0.5) * source / delivered), without doubling. */
    *frame_x = (uint32_t)(r->x + ((uint64_t)x * r->width + r->width / 2) / image->width);
    *frame_y = (uint32_t)(r->y + ((uint64_t)y * r->height + r->height / 2) / image->height);
    return true;
}
