/* metadesk — synchronous low-latency VideoToolbox for native NV12. */
#include "encode_videotoolbox.h"
#include <VideoToolbox/VideoToolbox.h>
#include <libavutil/intreadwrite.h>
#include <libyuv.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct MdVideoToolbox {
    VTCompressionSessionRef session;
    CFDictionaryRef force;
    CMSampleBufferRef sample;
    OSStatus status;
    VTEncodeInfoFlags flags;
    int fps;
};

static void output(void *opaque, void *source, OSStatus status,
                   VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    (void)source;
    MdVideoToolbox *vt = opaque;
    vt->status = status;
    vt->flags = flags;
    if (sample) CFRetain(sample);
    vt->sample = sample;
}

void md_vt_destroy(MdVideoToolbox *vt) {
    if (!vt) return;
    if (vt->session) {
        VTCompressionSessionInvalidate(vt->session);
        CFRelease(vt->session);
    }
    if (vt->sample) CFRelease(vt->sample);
    if (vt->force) CFRelease(vt->force);
    free(vt);
}

static OSStatus set_int(VTCompressionSessionRef session, CFStringRef key, int value) {
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    if (!n) return -1;
    OSStatus rc = VTSessionSetProperty(session, key, n);
    CFRelease(n);
    return rc;
}

int md_vt_bitrate(MdVideoToolbox *vt, int bitrate) {
    if (set_int(vt->session, kVTCompressionPropertyKey_AverageBitRate, bitrate))
        return -1;

    /* DataRateLimits is optional on some sessions. It takes a byte budget
     * and a window in seconds, not bits per second. */
    int bytes = bitrate / 8, seconds = 1;
    CFNumberRef budget = CFNumberCreate(NULL, kCFNumberIntType, &bytes);
    CFNumberRef window = CFNumberCreate(NULL, kCFNumberIntType, &seconds);
    if (budget && window) {
        const void *values[] = {budget, window};
        CFArrayRef limits = CFArrayCreate(NULL, values, 2, &kCFTypeArrayCallBacks);
        if (limits) {
            VTSessionSetProperty(vt->session, kVTCompressionPropertyKey_DataRateLimits, limits);
            CFRelease(limits);
        }
    }
    if (budget) CFRelease(budget);
    if (window) CFRelease(window);
    return 0;
}

MdVideoToolbox *md_vt_create(int width, int height, int fps, int bitrate) {
    MdVideoToolbox *vt = calloc(1, sizeof(*vt));
    if (!vt) return NULL;
    vt->fps = fps;
    const void *keys[] = {kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
                         CFSTR("EnableLowLatencyRateControl")};
    const void *values[] = {kCFBooleanTrue, kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, values, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *force_key = kVTEncodeFrameOptionKey_ForceKeyFrame;
    vt->force = CFDictionaryCreate(NULL, &force_key, values, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef fmt = CFNumberCreate(NULL, kCFNumberIntType, &format);
    const void *attr_key = kCVPixelBufferPixelFormatTypeKey;
    const void *attr_value = fmt;
    CFDictionaryRef attrs = fmt ? CFDictionaryCreate(NULL, &attr_key, &attr_value, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    OSStatus rc = spec && attrs && vt->force ? VTCompressionSessionCreate(NULL,
        width, height, kCMVideoCodecType_H264, spec, attrs, NULL, output, vt, &vt->session) : -1;
    if (attrs) CFRelease(attrs);
    if (fmt) CFRelease(fmt);
    if (spec) CFRelease(spec);
    if (rc || md_vt_bitrate(vt, bitrate) ||
        VTSessionSetProperty(vt->session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel) ||
        VTSessionSetProperty(vt->session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) ||
        VTSessionSetProperty(vt->session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) ||
        VTCompressionSessionPrepareToEncodeFrames(vt->session)) {
        md_vt_destroy(vt);
        return NULL;
    }
    return vt;
}

/* The existing FFmpeg path emits Annex B, with in-band SPS/PPS on sync frames.
 * Keep the format description's parameter sets (including their VUI) intact. */
static int annex_b(CMSampleBufferRef sample, int64_t pts, AVPacket *pkt) {
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    CFBooleanRef not_sync = attachments && CFArrayGetCount(attachments) ?
        CFDictionaryGetValue(CFArrayGetValueAtIndex(attachments, 0), kCMSampleAttachmentKey_NotSync) : NULL;
    bool key = !not_sync || !CFBooleanGetValue(not_sync);
    CMFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample);
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    size_t count, prefix = 0;
    int length_size;
    if (!desc || !block || CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, 0,
            NULL, NULL, &count, &length_size) || length_size != 4)
        return -1;
    size_t size = CMBlockBufferGetDataLength(block);
    if (!size || size > INT_MAX) return -1;
    for (size_t i = 0; key && i < count; i++) {
        size_t len;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, i, NULL, &len, NULL, NULL) ||
            len > INT_MAX - 4 || size + prefix + len + 4 > INT_MAX)
            return -1;
        prefix += len + 4;
    }
    if (av_new_packet(pkt, (int)(size + prefix)) < 0) return -1;
    uint8_t *dst = pkt->data;
    for (size_t i = 0; key && i < count; i++) {
        const uint8_t *data;
        size_t len;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, i, &data, &len, NULL, NULL))
            goto fail;
        AV_WB32(dst, 1);
        memcpy(dst + 4, data, len);
        dst += 4 + len;
    }
    if (CMBlockBufferCopyDataBytes(block, 0, size, dst)) goto fail;
    while (size) {
        if (size < 4) goto fail;
        uint32_t len = AV_RB32(dst);
        if (!len || len > size - 4) goto fail;
        AV_WB32(dst, 1);
        dst += len + 4;
        size -= len + 4;
    }
    pkt->pts = pkt->dts = pts;
    if (key) pkt->flags |= AV_PKT_FLAG_KEY;
    return 0;
fail:
    av_packet_unref(pkt);
    return -1;
}

int md_vt_encode(MdVideoToolbox *vt, CVPixelBufferRef pixel, const AVFrame *cpu,
                 int64_t pts, bool force_keyframe, AVPacket *pkt) {
    CVPixelBufferRef upload = NULL;
    if (!pixel) {
        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(vt->session);
        if (!pool || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &upload)) return -1;
        if (CVPixelBufferLockBaseAddress(upload, 0)) {
            CVPixelBufferRelease(upload);
            return -1;
        }
        NV12Copy(cpu->data[0], cpu->linesize[0], cpu->data[1], cpu->linesize[1],
            CVPixelBufferGetBaseAddressOfPlane(upload, 0), (int)CVPixelBufferGetBytesPerRowOfPlane(upload, 0),
            CVPixelBufferGetBaseAddressOfPlane(upload, 1), (int)CVPixelBufferGetBytesPerRowOfPlane(upload, 1),
            cpu->width, cpu->height);
        CVPixelBufferUnlockBaseAddress(upload, 0);
        pixel = upload;
    }
    vt->status = 0;
    vt->flags = 0;
    CMTime time = CMTimeMake(pts, vt->fps);
    VTEncodeInfoFlags flags = 0;
    OSStatus rc = VTCompressionSessionEncodeFrame(vt->session, pixel, time, kCMTimeInvalid,
        force_keyframe ? vt->force : NULL, NULL, &flags);
    /* Wait only for this frame. The public callback must run on the caller's
     * thread, not VT's worker and not on a subsequent capture tick. */
    if (!rc) rc = VTCompressionSessionCompleteFrames(vt->session, time);
    if (rc) VTCompressionSessionInvalidate(vt->session);
    if (upload) CVPixelBufferRelease(upload);
    int result = -1;
    if (!rc && !vt->status) {
        if (vt->sample) result = annex_b(vt->sample, pts, pkt);
        else if ((flags | vt->flags) & kVTEncodeInfo_FrameDropped) result = 0;
    }
    if (vt->sample) {
        CFRelease(vt->sample);
        vt->sample = NULL;
    }
    return result;
}
