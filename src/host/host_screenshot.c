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

HostScreenshotStatus host_screenshot_encode(HostCaptureFrame *snapshot,
    const MdCaptureRegion *region, uint8_t *rgb, bool (*cancelled)(void *), void *cancel_data,
    HostScreenshot *out) {
    if (out) *out = (HostScreenshot){0};
    if (!snapshot) {
        free(rgb);
        return HOST_SCREENSHOT_INVALID;
    }
    MdFrame frame = snapshot->frame;
    MdCaptureCropResult crop = MD_CAPTURE_CROP_INVALID;
    if (out) {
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

    PngOutput output = { .error = HOST_SCREENSHOT_ENCODE_ERROR };
    png_structp png = png_create_write_struct_2(PNG_LIBPNG_VER_STRING, NULL,
        png_fail, png_ignore_warning, &output, png_alloc, png_dealloc);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    HostScreenshotStatus status = info ? write_png(png, info, &output, rgb,
        (uint32_t)out->region.width, (uint32_t)out->region.height,
        cancelled, cancel_data) : output.error;
    png_destroy_write_struct(&png, &info);
    free(rgb);
    if (status == HOST_SCREENSHOT_OK) {
        out->png = output.data;
        out->png_size = output.size;
    } else {
        free(output.data);
    }
    return status;
}
