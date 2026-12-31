/*
 * metadesk — capture_screencapturekit.m
 * macOS capture backend: ScreenCaptureKit (spec §2.3.1).
 *
 * Flow:
 *   1. SCShareableContent.getExcludingDesktopWindows — enumerate displays
 *   2. SCStreamConfiguration — resolution (the display's backing pixels:
 *      points x pointPixelScale), framerate, pixel format
 *   3. SCStream — create stream for the selected display (config.output:
 *      NULL/"" = main display, index into shareableContent.displays,
 *      "id:N" CGDirectDisplayID, or unique NSScreen name; see capture.h)
 *   4. addStreamOutput — receive CMSampleBuffers via delegate
 *   5. CVPixelBuffer lock/unlock — map frame data for consumer
 *
 * ScreenCaptureKit delivers frames on an internal dispatch queue.
 * Frames are handed to the consumer via get_frame / release_frame
 * synchronised with a mutex + condition variable (same pattern as
 * the PipeWire backend).
 *
 * Display moves and mode changes without a restart (md-f1oo): every SCK
 * frame carries the display's onscreen rect and pixel/point scale
 * (SCStreamFrameInfoScreenRect / ScaleFactor; before macOS 13.1, which has
 * no ScreenRect, each frame reads CGDisplayBounds). When those change, the
 * capture queue re-reads CGDisplayBounds, the authoritative global rect
 * input addresses, and records it with the frame; get_frame publishes it
 * to ctx->output_rect on the consumer thread, so md_capture_get_output_rect
 * there is never torn and always describes the frame just returned. If the
 * pixel size changed too, the stream is reconfigured to it
 * (updateConfiguration) and frames at the old size, which SCK letterboxes
 * into the new aspect, are dropped until the new size arrives; a failed
 * reconfiguration reports the stream broken so the host watchdog restarts
 * it. CGDisplayRegisterReconfigurationCallback is not used: it fires only
 * on a thread processing events (CGDisplayConfiguration.h), and the host
 * runs no run loop.
 *
 * System stops (md-2p10): the stream's SCStreamDelegate is the per-start
 * MdSCKDelegate. stream:didStopWithError: (display removed, Screen Recording
 * revoked, capture service lost, ...) logs the error and marks the stream
 * broken, so get_frame returns MD_CAPTURE_ERROR at once and the host
 * watchdog restarts capture. That callback can arrive on any queue, also
 * after a restart or sck_destroy, so the delegate reaches SCKState only
 * through a back-pointer it guards and that restart and destroy detach.
 *
 * Size cap (md-n9p2): config.max_width/max_height shrink the configured
 * stream size (md_capture_fit_size, aspect kept so SCK never letterboxes),
 * and SCK scales in hardware. The rect stays in points, so input maps onto
 * the smaller frame unchanged.
 *
 * Requires macOS 12.3+ (ScreenCaptureKit).
 * Built as Objective-C (.m) — see meson.build darwin block.
 */
#include "capture.h"
#include "capture_sck_audio.h"
#include "macos_permissions.h"

#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>  /* NSScreen.localizedName for name selection */

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include "log.h"
#include "md_time.h"
#define MD_LOG_TAG "capture_sck"

/* ── Backend-private state ───────────────────────────────────── */

typedef struct {
    /* ScreenCaptureKit objects (bridged to void* for C struct) */
    void *stream;          /* SCStream *           */
    void *delegate;        /* MdSCKDelegate *      */
    void *captureQueue;    /* dispatch_queue_t     */

    /* Frame delivery (SCK queue → consumer) */
    pthread_mutex_t         frame_lock;
    pthread_cond_t          frame_cond;
    MdFrame                 pending_frame;
    MdCaptureRect           pending_rect;  /* output rect of pending_frame */
    bool                    frame_ready;
    /* A reconfiguration failed or the system stopped the stream: get_frame
     * reports MD_CAPTURE_ERROR until a restart (frame_lock). */
    bool                    broken;

    /* Geometry, owned by the capture queue once the stream starts (sck_start
     * sets it before startCapture, after the previous stream stopped). */
    CGDirectDisplayID       display_id;
    MdCaptureRect           rect;          /* CG global points */
    uint32_t                want_w, want_h; /* configured stream size */
    CGRect                  seen_screen;   /* last SCK ScreenRect */
    double                  seen_scale;    /* last SCK ScaleFactor */

    void *audioQueue;      /* dispatch_queue_t, audio samples only */
    /* Configuration is owned by captureQueue; the sample handler reads
     * the enable/failure flags on audioQueue. */
    uint32_t applied_w, applied_h;
    bool updating, audio_output, audio_watching;
    atomic_bool audio_enabled, audio_failed;

    /* Currently held sample buffer (retained until release_frame) */
    void                   *held_sample_buf;   /* CMSampleBufferRef */
    void                   *held_pixel_buf;    /* CVPixelBufferRef (locked) */

    /* True while the consumer holds a frame handed out by get_frame.
     * The producer must not overwrite held_* in that state — the old
     * buffer would leak and the consumer's release_frame would release
     * the new one (the PipeWire backend already guards this). */
    bool                    frame_checked_out;

    /* One diagnostic for a pixel format outside the requested set. */
    bool                    format_warned;

    /* Sequence counter */
    atomic_uint_least32_t   seq;

    /* Last timestamp_ns handed out (capture queue only). */
    uint64_t                last_ts;

    /* Back-pointer */
    MdCaptureCtx           *ctx;
} SCKState;

/* ── Frame timestamps ──────────────────────────────────────── */

/* Both SCK media types use CoreMedia's host clock, as does
 * md_capture_clock_ns(). Convert only units; preserve the PCM sample time. */
static bool sck_pts_ns(CMTime pts, uint64_t *ns) {
    if (!CMTIME_IS_NUMERIC(pts)) return false;
    const CMTime p = CMTimeConvertScale(pts, 1000000000, kCMTimeRoundingMethod_Default);
    if (!CMTIME_IS_NUMERIC(p) || p.value < 0) return false;
    *ns = (uint64_t)p.value;
    return true;
}

static uint64_t sck_frame_clock_ns(CMTime pts) {
    uint64_t ns, now = md_capture_clock_ns();
    /* A video display time can be a few ms ahead of delivery. */
    return sck_pts_ns(pts, &ns) && ns < now ? ns : now;
}

bool md_sck_audio_available(void) {
    if (@available(macOS 13.0, *)) return md_macos_screen_recording_allowed();
    return false;
}

bool md_sck_audio_deliver(CMSampleBufferRef sample, const MdSckAudioSource *source,
                          uint64_t ns) {
    if (!sample || !CMSampleBufferDataIsReady(sample)) return false;
    CMFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample);
    const AudioStreamBasicDescription *asbd = desc ?
        CMAudioFormatDescriptionGetStreamBasicDescription(desc) : NULL;
    if (!asbd || asbd->mFormatID != kAudioFormatLinearPCM ||
        !(asbd->mFormatFlags & kAudioFormatFlagIsFloat) ||
        !(asbd->mFormatFlags & kAudioFormatFlagIsPacked) ||
        (asbd->mFormatFlags & kAudioFormatFlagIsBigEndian) != kAudioFormatFlagsNativeEndian ||
        asbd->mBitsPerChannel != 32 || !(asbd->mSampleRate >= 8000 && asbd->mSampleRate <= 192000) ||
        floor(asbd->mSampleRate) != asbd->mSampleRate ||
        asbd->mChannelsPerFrame < 1 || asbd->mChannelsPerFrame > 2)
        return false;
    unsigned channels = asbd->mChannelsPerFrame;
    bool planar = asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
    unsigned stride = sizeof(float) * (planar ? 1 : channels);
    if (asbd->mBytesPerFrame != stride) return false;

    size_t layout_size = 0;
    const AudioChannelLayout *layout = CMAudioFormatDescriptionGetChannelLayout(desc, &layout_size);
    if (layout && layout->mChannelLayoutTag !=
                  (channels == 1 ? kAudioChannelLayoutTag_Mono : kAudioChannelLayoutTag_Stereo))
        return false;

    CMItemCount frames = CMSampleBufferGetNumSamples(sample);
    if (frames <= 0 || (uint64_t)frames > UINT32_MAX / stride) return false;
    union {
        AudioBufferList list;
        char space[offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)];
    } buffers;
    unsigned count = planar ? channels : 1;
    size_t size = offsetof(AudioBufferList, mBuffers) + count * sizeof(AudioBuffer);
    CMBlockBufferRef backing = NULL;
    OSStatus rc = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sample, NULL, &buffers.list, size, NULL, NULL,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &backing);
    const float *planes[2] = {0};
    bool valid = !rc && buffers.list.mNumberBuffers == count;
    for (unsigned i = 0; valid && i < count; ++i) {
        AudioBuffer b;
        memcpy(&b, buffers.space + offsetof(AudioBufferList, mBuffers) + i * sizeof(b), sizeof(b));
        valid = b.mData && b.mNumberChannels == (planar ? 1 : channels) &&
                b.mDataByteSize >= (uint64_t)frames * stride;
        planes[i] = b.mData;
    }
    if (valid) source->pcm(source->data, (unsigned)asbd->mSampleRate, channels, planar,
                           planes, (unsigned)frames, ns);
    if (backing) CFRelease(backing);
    return valid;
}

/* ── SCStreamOutput delegate ───────────────────────────────── */

API_AVAILABLE(macos(12.3))
@interface MdSCKDelegate : NSObject <SCStreamOutput, SCStreamDelegate>
/* Frame callbacks read it unlocked: they run only while this delegate's
 * stream does, and the state outlives that. Everything else goes through
 * -detach and the @synchronized block in -stream:didStopWithError:. */
@property (assign) SCKState *state;
/* Set by an updateConfiguration completion, which may outlive the state:
 * it only touches this (block-retained) object; the next frame reads it. */
@property (atomic) BOOL reconfigureFailed;
/* The stream has ended: stopped by the system, or by sck_stop. */
@property (atomic) BOOL streamStopped;
- (void)detach;
@end

API_AVAILABLE(macos(12.3))
static void sck_log_system_stop(CGDirectDisplayID display_id, NSError *error);

API_AVAILABLE(macos(12.3))
static void sck_check_geometry(SCKState *sck, MdSCKDelegate *delegate,
                               CMSampleBufferRef sampleBuffer);

@implementation MdSCKDelegate

- (void)stream:(SCStream *)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
               ofType:(SCStreamOutputType)type
    API_AVAILABLE(macos(12.3))
{
    if (@available(macOS 13.0, *)) {
        if (type == SCStreamOutputTypeAudio) {
            if (self.streamStopped) return;
            SCKState *sck = self.state;
            const MdSckAudioSource *source = sck ? sck->ctx->config.sck_audio : NULL;
            if (!source || !sck->audio_enabled || sck->audio_failed || !source->demand(source->data))
                return;
            uint64_t ns;
            if (!sck_pts_ns(CMSampleBufferGetPresentationTimeStamp(sampleBuffer), &ns) ||
                !md_sck_audio_deliver(sampleBuffer, source, ns))
                source->pcm(source->data, 0, 0, false, NULL, 0, 0);
            return;
        }
    }
    if (type != SCStreamOutputTypeScreen || self.streamStopped)
        return;

    SCKState *sck = self.state;
    if (!sck) return;
    sck_check_geometry(sck, self, sampleBuffer);

    CVImageBufferRef imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!imageBuffer)
        return;

    uint32_t w = (uint32_t)CVPixelBufferGetWidth(imageBuffer);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(imageBuffer);
    /* Configured for an older geometry (a reconfiguration is in flight):
     * letterboxed relative to the published rect, so input would miss. */
    if (w != sck->want_w || h != sck->want_h)
        return;

    OSType pixFmt = CVPixelBufferGetPixelFormatType(imageBuffer);
    bool native = pixFmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
        sck->ctx->config.sck_native_nv12;
    MdCapturePixFmt capFmt;
    switch (pixFmt) {
    case kCVPixelFormatType_32BGRA: capFmt = MD_PIX_CAPTURE_BGRA; break;
    case kCVPixelFormatType_32RGBA: capFmt = MD_PIX_CAPTURE_RGBA; break;
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        if (native) { capFmt = MD_PIX_CAPTURE_NV12; break; }
        /* fall through */
    default:
        if (!sck->format_warned) {
            sck->format_warned = true;
            MD_LOG_W("dropping frames with unsupported pixel format 0x%08x", (unsigned)pixFmt);
        }
        return;
    }
    if (!native && CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly)
        != kCVReturnSuccess) return;
    size_t stride = native ? 0 : CVPixelBufferGetBytesPerRow(imageBuffer);
    uint8_t *base = native ? NULL : CVPixelBufferGetBaseAddress(imageBuffer);
    size_t dataSize = native ? 0 : CVPixelBufferGetDataSize(imageBuffer);

    uint64_t ts_ns = sck_frame_clock_ns(CMSampleBufferGetPresentationTimeStamp(sampleBuffer));
    if (ts_ns < sck->last_ts) ts_ns = sck->last_ts;
    sck->last_ts = ts_ns;

    MdFrame frame = {
        .width        = w,
        .height       = h,
        .stride       = (uint32_t)stride,
        .format       = capFmt,
        .buf_type     = native ? MD_BUF_GPU : MD_BUF_CPU,
        .dmabuf_fd    = -1,
        .data         = base,
        .gpu_handle   = native ? (void *)imageBuffer : NULL,
        .data_size    = dataSize,
        .timestamp_ns = ts_ns,
        .seq          = atomic_fetch_add_explicit(&sck->seq, 1, memory_order_relaxed),
    };

    pthread_mutex_lock(&sck->frame_lock);

    if (sck->frame_checked_out) {
        /* Consumer still holds the previous frame — drop this one
         * instead of corrupting the buffer it is reading. */
        pthread_mutex_unlock(&sck->frame_lock);
        if (!native) CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
        return;
    }

    /* If a previous frame is pending (consumer too slow), release it */
    if (sck->frame_ready && sck->held_pixel_buf) {
        if (sck->pending_frame.buf_type == MD_BUF_CPU)
            CVPixelBufferUnlockBaseAddress((CVPixelBufferRef)sck->held_pixel_buf,
                                       kCVPixelBufferLock_ReadOnly);
        CFRelease(sck->held_sample_buf);
        sck->held_sample_buf = NULL;
        sck->held_pixel_buf  = NULL;
    }

    /* Retain the sample buffer so the pixel data stays valid */
    CFRetain(sampleBuffer);
    sck->held_sample_buf = (void *)sampleBuffer;
    sck->held_pixel_buf  = (void *)imageBuffer;
    sck->pending_frame   = frame;
    sck->pending_rect    = sck->rect;
    sck->frame_ready     = true;

    pthread_cond_signal(&sck->frame_cond);
    pthread_mutex_unlock(&sck->frame_lock);
}

/* SCK's queue, any time after startCapture: the stream is over. */
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
    API_AVAILABLE(macos(12.3))
{
    (void)stream;
    self.streamStopped = YES;
    @synchronized (self) {
        SCKState *sck = self.state;
        if (!sck) return; /* restarted or destroyed since: nothing to report */
        sck_log_system_stop(sck->display_id, error);
        pthread_mutex_lock(&sck->frame_lock);
        sck->broken = true;
        pthread_cond_signal(&sck->frame_cond);
        pthread_mutex_unlock(&sck->frame_lock);
    }
}

/* Never touch the state again; waits out a -stream:didStopWithError: that is
 * using it. Call without frame_lock held. */
- (void)detach {
    @synchronized (self) {
        self.state = NULL;
    }
}

@end

/* ── System stops ────────────────────────────────────────────── */

/* SCStreamErrorCode values (SCError.h), by number: several are newer than
 * the 12.3 deployment floor, and these are only names for a log line. */
static const struct { long code; const char *name, *meaning; } sck_stop_errors[] = {
    { -3801, "UserDeclined", "Screen Recording permission was denied or revoked" },
    { -3804, "FailedApplicationConnectionInvalid", "lost the connection to the capture service" },
    { -3805, "FailedApplicationConnectionInterrupted", "lost the connection to the capture service" },
    { -3811, "InternalError", "the capture service failed" },
    { -3814, "NoDisplayList", "no displays are available" },
    { -3815, "NoCaptureSource", "the captured display is gone" },
    { -3817, "UserStopped", "stopped by the user" },
    { -3821, "SystemStoppedStream", "stopped by the system" },
};

API_AVAILABLE(macos(12.3))
static void sck_log_system_stop(CGDirectDisplayID display_id, NSError *error) {
    const char *domain = error.domain.UTF8String;
    const long code = (long)error.code;
    const bool sck_domain = [error.domain isEqualToString:SCStreamErrorDomain];
    const char *name = "", *meaning = NULL;
    for (size_t i = 0; sck_domain && i < sizeof(sck_stop_errors) / sizeof(sck_stop_errors[0]); i++) {
        if (sck_stop_errors[i].code == code) {
            name = sck_stop_errors[i].name;
            meaning = sck_stop_errors[i].meaning;
        }
    }
    if (!meaning) meaning = error ? error.localizedDescription.UTF8String : NULL;
    MD_LOG_E("display id:%u capture stream ended by ScreenCaptureKit (%s %ld%s%s): %s",
             display_id, domain ? domain : "no error", error ? code : 0L,
             *name ? " " : "", name, meaning ? meaning : "no reason given");
    /* Revocation can also surface as another code; the preflight does not
     * prompt. */
    if ((sck_domain && code == -3801) || !md_macos_screen_recording_allowed())
        MD_LOG_E("Screen Recording permission revoked: capture cannot resume until it is "
                 "granted again in System Settings > Privacy & Security > Screen & "
                 "System Audio Recording (macOS may require restarting metadesk-host)");
}

/* ── Stream geometry ───────────────────────────────────────────── */

/* Stream size for a display of `points` at `scale` pixels per point: its
 * native pixels, shrunk to config.max_width/max_height. */
static void sck_stream_size(const MdCaptureCtx *ctx, CGSize points, double scale,
                            uint32_t *w, uint32_t *h) {
    const uint32_t px_w = (uint32_t)lround(points.width * scale);
    const uint32_t px_h = (uint32_t)lround(points.height * scale);
    if (md_capture_fit_size(px_w, px_h, ctx->config.max_width,
                            ctx->config.max_height, w, h) != 0) {
        *w = px_w;
        *h = px_h;
    }
}

API_AVAILABLE(macos(12.3))
static SCStreamConfiguration *sck_stream_config(const MdCaptureCtx *ctx,
                                                uint32_t w, uint32_t h, bool audio) {
    SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
    config.width = w;
    config.height = h;
    config.showsCursor = ctx->config.show_cursor;
    /* BGRA: most compatible with our encoder */
    bool native = ctx->config.sck_native_nv12 && !(w & 1u) && !(h & 1u);
    config.pixelFormat = native ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange :
        kCVPixelFormatType_32BGRA;
    if (native)
        config.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_601_4;
    const uint32_t fps = ctx->config.target_fps ? ctx->config.target_fps : 60;
    config.minimumFrameInterval = CMTimeMake(1, (int32_t)fps);
    if (@available(macOS 13.0, *)) {
        config.capturesAudio = audio;
        config.excludesCurrentProcessAudio = YES;
        config.sampleRate = 48000;
        config.channelCount = 2;
    }
    if (@available(macOS 15.0, *)) config.captureMicrophone = NO;
    return config;
}

API_AVAILABLE(macos(13.0))
static void sck_audio_fail(SCKState *sck, MdSCKDelegate *delegate, NSError *error) {
    SCStream *stream = (__bridge SCStream *)sck->stream;
    if (sck->audio_output) {
        [stream removeStreamOutput:delegate type:SCStreamOutputTypeAudio error:NULL];
        sck->audio_output = false;
    }
    sck->audio_failed = true;
    const MdSckAudioSource *source = sck->ctx->config.sck_audio;
    MD_LOG_E("system audio unavailable: %s", error ? error.localizedDescription.UTF8String :
             "Screen Recording authorization missing");
    source->lost(source->data);
}

/* Use a single writer and one in-flight configuration for both geometry
 * and audio. An audio failure retries the latest geometry without audio;
 * only failure of a video-only update can mark video broken. */
API_AVAILABLE(macos(12.3))
static void sck_update(SCKState *sck, MdSCKDelegate *delegate) {
    if (delegate.streamStopped || sck->updating) return;
    SCStream *stream = (__bridge SCStream *)sck->stream;
    const MdSckAudioSource *source = sck->ctx->config.sck_audio;
    bool audio = source && !sck->audio_failed && source->demand(source->data);
    if (@available(macOS 13.0, *)) {
        if (audio && !sck->audio_output) {
            if (!sck->audioQueue)
                sck->audioQueue = (__bridge_retained void *)
                    dispatch_queue_create("com.metadesk.capture.sck.audio", DISPATCH_QUEUE_SERIAL);
            NSError *error = nil;
            if (!md_macos_screen_recording_allowed() ||
                ![stream addStreamOutput:delegate type:SCStreamOutputTypeAudio
                      sampleHandlerQueue:(__bridge dispatch_queue_t)sck->audioQueue error:&error]) {
                sck_audio_fail(sck, delegate, error);
                audio = false;
            } else {
                sck->audio_output = true;
            }
        }
    }
    uint32_t w = sck->want_w, h = sck->want_h;
    bool audio_change = audio != sck->audio_enabled;
    if (!audio_change && w == sck->applied_w && h == sck->applied_h) return;
    sck->updating = true;
    dispatch_queue_t queue = (__bridge dispatch_queue_t)sck->captureQueue;
    [stream updateConfiguration:sck_stream_config(sck->ctx, w, h, audio)
             completionHandler:^(NSError *error) {
        dispatch_async(queue, ^{
            if (delegate.streamStopped || !delegate.state) return;
            SCKState *current = delegate.state;
            current->updating = false;
            if (error) {
                if (@available(macOS 13.0, *)) {
                    if ((audio || audio_change) && !current->audio_failed) {
                        sck_audio_fail(current, delegate, error);
                        sck_update(current, delegate);
                        return;
                    }
                    if (audio_change && current->audio_failed) {
                        /* The output was removed. Do not kill video if SCK
                         * refuses the audio-disable update. */
                        current->audio_enabled = false;
                        sck_update(current, delegate);
                        return;
                    }
                }
                MD_LOG_E("cannot reconfigure display id:%u stream to %ux%u: %s",
                         current->display_id, w, h, error.localizedDescription.UTF8String);
                delegate.reconfigureFailed = YES;
                return;
            }
            current->applied_w = w;
            current->applied_h = h;
            current->audio_enabled = audio;
            sck_update(current, delegate);
        });
    }];
}

API_AVAILABLE(macos(12.3))
static void sck_audio_wake(void *data) {
    SCKState *sck = data;
    MdSCKDelegate *delegate = (__bridge MdSCKDelegate *)sck->delegate;
    dispatch_async((__bridge dispatch_queue_t)sck->captureQueue, ^{
        if (!delegate.streamStopped && delegate.state) sck_update(delegate.state, delegate);
    });
}

static MdCaptureRect sck_rect_from_cg(CGRect b) {
    return (MdCaptureRect){
        .x = (int32_t)b.origin.x, .y = (int32_t)b.origin.y,
        .width = (uint32_t)b.size.width, .height = (uint32_t)b.size.height,
    };
}

/* Capture queue, before each frame: follow a display that moved or changed
 * mode while the stream kept running (see the file comment). */
API_AVAILABLE(macos(12.3))
static void sck_check_geometry(SCKState *sck, MdSCKDelegate *delegate,
                               CMSampleBufferRef sampleBuffer) {
    if (delegate.reconfigureFailed) {
        delegate.reconfigureFailed = NO;
        pthread_mutex_lock(&sck->frame_lock);
        sck->broken = true;
        pthread_cond_signal(&sck->frame_cond);
        pthread_mutex_unlock(&sck->frame_lock);
        return;
    }

    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (!attachments || CFArrayGetCount(attachments) < 1) return;
    NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(attachments, 0);

    CGRect screen = sck->seen_screen;
    if (@available(macOS 13.1, *)) {
        id rep = info[SCStreamFrameInfoScreenRect];
        if (![rep isKindOfClass:[NSDictionary class]] ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)rep, &screen))
            screen = sck->seen_screen;
    } else {
        /* No ScreenRect before 13.1: the frame's CG bounds are the trigger. */
        screen = CGDisplayBounds(sck->display_id);
    }
    id scale_num = info[SCStreamFrameInfoScaleFactor];
    double scale = sck->seen_scale;
    if ([scale_num isKindOfClass:[NSNumber class]] && [scale_num doubleValue] > 0)
        scale = [scale_num doubleValue];
    if (CGRectEqualToRect(screen, sck->seen_screen) && scale == sck->seen_scale)
        return;
    sck->seen_screen = screen;
    sck->seen_scale = scale;

    /* ScreenRect is only the trigger; input addresses CG global points. */
    const CGRect bounds = CGDisplayBounds(sck->display_id);
    if (CGRectIsEmpty(bounds)) return; /* removed: SCK ends the stream */
    const MdCaptureRect rect = sck_rect_from_cg(bounds);
    uint32_t w = 0, h = 0;
    sck_stream_size(sck->ctx, bounds.size, scale, &w, &h);
    if (memcmp(&rect, &sck->rect, sizeof(rect)) != 0) {
        MD_LOG_I("display id:%u now %ux%u points at (%d,%d), scale %.2f",
                 sck->display_id, rect.width, rect.height, rect.x, rect.y, scale);
        sck->rect = rect;
    }
    if (w == sck->want_w && h == sck->want_h) return;

    MD_LOG_I("reconfiguring display id:%u stream %ux%u -> %ux%u pixels",
             sck->display_id, sck->want_w, sck->want_h, w, h);
    sck->want_w = w;
    sck->want_h = h;
    sck_update(sck, delegate);
}

/* ── Backend vtable implementation ───────────────────────────── */

static int sck_init(MdCaptureCtx *ctx) {
    SCKState *sck = calloc(1, sizeof(SCKState));
    if (!sck) return -1;
    atomic_init(&sck->audio_enabled, false);
    atomic_init(&sck->audio_failed, false);

    sck->ctx = ctx;
    pthread_mutex_init(&sck->frame_lock, NULL);
    md_cond_init_monotonic(&sck->frame_cond);

    ctx->backend_data = sck;
    return 0;
}

/* Name of each display by CGDirectDisplayID (NSScreen.localizedName). */
static NSDictionary<NSNumber *, NSString *> *sck_display_names(void) {
    NSMutableDictionary<NSNumber *, NSString *> *names = [NSMutableDictionary dictionary];
    for (NSScreen *screen in [NSScreen screens]) {
        NSNumber *num = screen.deviceDescription[@"NSScreenNumber"];
        if (num) names[num] = screen.localizedName;
    }
    return names;
}

API_AVAILABLE(macos(12.3))
static void sck_log_displays(NSArray<SCDisplay *> *displays,
                             const MdCaptureDisplay *list, const char *sel) {
    MD_LOG_E("capture output \"%s\" not found; displays (select by index, id:N or name):%s",
             sel, displays.count ? "" : " none");
    for (NSUInteger i = 0; i < displays.count; i++) {
        CGRect b = CGDisplayBounds(list[i].id);
        MD_LOG_E("  %lu: id:%u \"%s\" %.0fx%.0f at (%.0f,%.0f)%s", (unsigned long)i,
                 list[i].id, list[i].name ? list[i].name : "",
                 b.size.width, b.size.height, b.origin.x, b.origin.y,
                 list[i].primary ? " main" : "");
    }
}

/* The display config.output selects, or nil (after logging the choices).
 * Default, index and id selections never touch AppKit: a watchdog restart
 * runs start on the capture thread, and NSScreen is a main-thread class.
 * Names are only looked up for a name selection or the error listing. */
API_AVAILABLE(macos(12.3))
static SCDisplay *sck_select_display(NSArray<SCDisplay *> *displays, const char *sel) {
    const NSUInteger count = displays.count;
    MdCaptureDisplay *list = calloc(count ? count : 1, sizeof(*list));
    if (!list) return nil;
    const CGDirectDisplayID main_id = CGMainDisplayID();
    for (NSUInteger i = 0; i < count; i++) {
        list[i].id = displays[i].displayID;
        list[i].primary = list[i].id == main_id;
    }
    int pick = md_capture_display_choose(list, count, sel);
    if (pick < 0 && sel && *sel) {
        /* Precise lifetime: list[].name borrows these strings' buffers. */
        __attribute__((objc_precise_lifetime))
        NSDictionary<NSNumber *, NSString *> *names = sck_display_names();
        for (NSUInteger i = 0; i < count; i++)
            list[i].name = names[@(list[i].id)].UTF8String;
        pick = md_capture_display_choose(list, count, sel);
        if (pick < 0) sck_log_displays(displays, list, sel);
    } else if (pick < 0) {
        MD_LOG_I("no displays found");
    }
    free(list);
    return pick < 0 ? nil : displays[(NSUInteger)pick];
}

/* Backing pixels per point: SCK's own figure on macOS 14+, else the current
 * display mode's pixel/point ratio (CoreGraphics, safe off the main thread,
 * unlike NSScreen.backingScaleFactor). 1 if neither is known. */
API_AVAILABLE(macos(12.3))
static double sck_backing_scale(SCDisplay *display, SCContentFilter *filter) {
    if (@available(macOS 14.0, *)) {
        if (filter.pointPixelScale > 0) return filter.pointPixelScale;
    }
    double scale = 1.0;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display.displayID);
    if (mode) {
        const size_t pt = CGDisplayModeGetWidth(mode);
        const size_t px = CGDisplayModeGetPixelWidth(mode);
        if (pt && px) scale = (double)px / (double)pt;
        CGDisplayModeRelease(mode);
    }
    return scale;
}

/* A fresh delegate for the stream about to start, installed as
 * sck->delegate. The previous start's delegate is detached first, so a late
 * stop report from its stream cannot mark this one broken. */
API_AVAILABLE(macos(12.3))
static MdSCKDelegate *sck_bind_delegate(SCKState *sck) {
    if (sck->delegate) {
        [(__bridge MdSCKDelegate *)sck->delegate detach];
        CFRelease(sck->delegate);
        sck->delegate = NULL;
    }
    pthread_mutex_lock(&sck->frame_lock);
    sck->broken = false;
    pthread_mutex_unlock(&sck->frame_lock);
    MdSCKDelegate *delegate = [[MdSCKDelegate alloc] init];
    delegate.state = sck;
    sck->delegate = (__bridge_retained void *)delegate;
    return delegate;
}

/* Test seam (tests/test_capture_sck.m): bind a delegate to an initialised,
 * unstarted context the way sck_start does, and return it (borrowed), so a
 * test can call its SCStreamDelegate methods directly. */
void *md_capture_sck_test_bind_delegate(MdCaptureCtx *ctx);
void *md_capture_sck_test_bind_delegate(MdCaptureCtx *ctx) {
    if (@available(macOS 12.3, *)) {
        if (!ctx || !ctx->backend_data) return NULL;
        return (__bridge void *)sck_bind_delegate(ctx->backend_data);
    }
    return NULL;
}

/* Fake-stream tests can deliver audio as if an enable completed. */
void md_capture_sck_test_audio_enabled(MdCaptureCtx *ctx);
void md_capture_sck_test_audio_enabled(MdCaptureCtx *ctx) {
    SCKState *sck = ctx->backend_data;
    sck->audio_enabled = true;
}

/* Exercise configuration serialization without opening a real stream.
 * The fake stands in for a stream whose audio output is already attached. */
void md_capture_sck_test_update(MdCaptureCtx *, void *, uint32_t, uint32_t);
void md_capture_sck_test_update(MdCaptureCtx *ctx, void *stream, uint32_t w, uint32_t h) {
    if (@available(macOS 13.0, *)) {
        SCKState *sck = ctx->backend_data;
        if (!sck->stream) {
            sck->stream = CFRetain(stream);
            sck->captureQueue = (__bridge_retained void *)
                dispatch_queue_create("com.metadesk.capture.sck.test", DISPATCH_QUEUE_SERIAL);
            sck->audio_output = true;
        }
        dispatch_queue_t queue = (__bridge dispatch_queue_t)sck->captureQueue;
        dispatch_sync(queue, ^{
            sck->want_w = w;
            sck->want_h = h;
            sck_update(sck, (__bridge MdSCKDelegate *)sck->delegate);
        });
        /* The fake's synchronous completion enqueued its state commit. */
        dispatch_sync(queue, ^{});
    }
}

/* sck_start/sck_stop are reachable only through screencapturekit_backend,
 * which md_capture_backend_create gates at runtime; the annotations let the
 * compiler prove that instead of re-checking per call. */
API_AVAILABLE(macos(12.3))
static int sck_start(MdCaptureCtx *ctx) {
    if ((ctx->config.no_interaction || ctx->config.sck_audio) && !md_macos_screen_recording_allowed()) {
        MD_LOG_E("noninteractive capture requires prior Screen Recording authorization for this host identity");
        return MD_CAPTURE_INTERACTION_REQUIRED;
    }
    SCKState *sck = ctx->backend_data;
    if (!sck) return -1;

    /* Enumerate shareable content (synchronous via semaphore) */
    __block SCShareableContent *shareableContent = nil;
    __block NSError *contentError = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                              onScreenWindowsOnly:NO
                                                completionHandler:^(SCShareableContent * _Nullable content,
                                                                    NSError * _Nullable error) {
        shareableContent = content;
        contentError = error;
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);

    if (!shareableContent || contentError) {
        MD_LOG_E("failed to get shareable content: %s", contentError ? [[contentError localizedDescription] UTF8String] : "unknown error");
        return -1;
    }

    SCDisplay *display = sck_select_display(shareableContent.displays,
                                            ctx->config.output);
    if (!display) return -1;

    /* Content filter: the selected display, all windows */
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display
                                                      excludingWindows:@[]];

    /* Configure the stream at the display's native pixels (capped by
     * config.max_width/max_height). SCDisplay sizes are points; capturing at
     * them halves a Retina display's resolution. ctx->output_rect stays in
     * points for CGEvent (see capture.h). */
    const double scale = sck_backing_scale(display, filter);
    /* Size, rect and the change detector all from one CG read, so a mode
     * change since the SCDisplay snapshot cannot leave them inconsistent. */
    const CGRect bounds = CGDisplayBounds(display.displayID);
    uint32_t px_w = 0, px_h = 0;
    sck_stream_size(ctx, bounds.size, scale, &px_w, &px_h);

    /* The previous stream (if any) is stopped: no frame callback runs, and
     * after this no stop report from it reaches the state either. */
    MdSCKDelegate *delegate = sck_bind_delegate(sck);
    sck->display_id  = display.displayID;
    sck->rect        = sck_rect_from_cg(bounds);
    sck->want_w      = px_w;
    sck->want_h      = px_h;
    sck->seen_screen = bounds;
    sck->seen_scale  = scale;
    sck->applied_w = px_w;
    sck->applied_h = px_h;
    sck->updating = sck->audio_output = sck->audio_enabled = sck->audio_failed = false;

    /* Create the stream */
    SCStream *stream = [[SCStream alloc] initWithFilter:filter
                                          configuration:sck_stream_config(ctx, px_w, px_h, false)
                                               delegate:delegate];

    dispatch_queue_t captureQueue = dispatch_queue_create("com.metadesk.capture.sck",
                                                          DISPATCH_QUEUE_SERIAL);

    NSError *addOutputError = nil;
    [stream addStreamOutput:delegate
                       type:SCStreamOutputTypeScreen
             sampleHandlerQueue:captureQueue
                      error:&addOutputError];
    if (addOutputError) {
        delegate.streamStopped = YES; /* sck->stream is the stopped previous one */
        MD_LOG_E("failed to add stream output: %s", [[addOutputError localizedDescription] UTF8String]);
        return -1;
    }

    /* Store references, dropping a previous (stopped) start's objects. */
    if (sck->stream)       CFRelease(sck->stream);
    if (sck->captureQueue) CFRelease(sck->captureQueue);
    sck->stream       = (__bridge_retained void *)stream;
    sck->captureQueue = (__bridge_retained void *)captureQueue;

    /* Start capture (async, wait for completion) */
    __block NSError *startError = nil;
    dispatch_semaphore_t startSem = dispatch_semaphore_create(0);

    [stream startCaptureWithCompletionHandler:^(NSError * _Nullable error) {
        startError = error;
        dispatch_semaphore_signal(startSem);
    }];
    dispatch_semaphore_wait(startSem, DISPATCH_TIME_FOREVER);

    if (startError) {
        delegate.streamStopped = YES;
        MD_LOG_E("failed to start capture: %s", [[startError localizedDescription] UTF8String]);
        return -1;
    }

    if (@available(macOS 13.0, *)) {
        const MdSckAudioSource *source = ctx->config.sck_audio;
        if (source) {
            source->watch(source->data, sck_audio_wake, sck);
            sck->audio_watching = true;
        }
    }

    /* Frames republish both from get_frame if the display changes. */
    ctx->output_rect = sck_rect_from_cg(bounds);
    ctx->active = true;
    ctx->width  = px_w;
    ctx->height = px_h;
    MD_LOG_I("capturing display id:%u at %ux%u pixels (%ldx%ld points, scale %.2f%s)",
             display.displayID, px_w, px_h, (long)display.width,
             (long)display.height, scale,
             ctx->config.max_width || ctx->config.max_height ? ", size capped" : "");

    return 0;
}

static int sck_get_frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    SCKState *sck = ctx->backend_data;
    if (!sck) return MD_CAPTURE_ERROR;

    uint64_t deadline = md_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    pthread_mutex_lock(&sck->frame_lock);
    while (!sck->frame_ready && ctx->active && !sck->broken &&
           md_cond_timedwait_until(&sck->frame_cond, &sck->frame_lock,
                                   deadline) != ETIMEDOUT) {}

    if (sck->broken) {
        pthread_mutex_unlock(&sck->frame_lock);
        return MD_CAPTURE_ERROR;
    }
    if (!sck->frame_ready) {
        bool active = ctx->active;
        pthread_mutex_unlock(&sck->frame_lock);
        return active ? MD_CAPTURE_IDLE : MD_CAPTURE_ERROR;
    }

    *out = sck->pending_frame;
    /* Published on the consumer thread with the frame they describe. */
    ctx->output_rect = sck->pending_rect;
    ctx->width  = out->width;
    ctx->height = out->height;
    sck->frame_ready = false;
    sck->frame_checked_out = true;
    pthread_mutex_unlock(&sck->frame_lock);
    return 0;
}

static void sck_release_frame(MdCaptureCtx *ctx, MdFrame *frame) {
    SCKState *sck = ctx->backend_data;
    (void)frame;
    if (!sck) return;

    pthread_mutex_lock(&sck->frame_lock);
    if (sck->held_pixel_buf) {
        if (sck->pending_frame.buf_type == MD_BUF_CPU)
            CVPixelBufferUnlockBaseAddress((CVPixelBufferRef)sck->held_pixel_buf,
                                       kCVPixelBufferLock_ReadOnly);
        sck->held_pixel_buf = NULL;
    }
    if (sck->held_sample_buf) {
        CFRelease(sck->held_sample_buf);
        sck->held_sample_buf = NULL;
    }
    sck->frame_checked_out = false;
    pthread_mutex_unlock(&sck->frame_lock);
}

API_AVAILABLE(macos(12.3))
static void sck_stop(MdCaptureCtx *ctx) {
    SCKState *sck = ctx->backend_data;
    if (!sck) return;

    ctx->active = false;

    /* Wake any blocked get_frame */
    pthread_mutex_lock(&sck->frame_lock);
    pthread_cond_signal(&sck->frame_cond);
    pthread_mutex_unlock(&sck->frame_lock);

    /* A stream the system ended (or an earlier stop did) is not running. */
    MdSCKDelegate *delegate = (__bridge MdSCKDelegate *)sck->delegate;
    if (sck->audio_watching) {
        const MdSckAudioSource *source = ctx->config.sck_audio;
        source->watch(source->data, NULL, NULL);
        sck->audio_watching = false;
    }
    bool was_stopped = delegate.streamStopped;
    delegate.streamStopped = YES;
    if (sck->stream && !was_stopped) {
        SCStream *stream = (__bridge SCStream *)sck->stream;
        dispatch_semaphore_t stopSem = dispatch_semaphore_create(0);
        [stream stopCaptureWithCompletionHandler:^(NSError * _Nullable error) {
            (void)error;
            dispatch_semaphore_signal(stopSem);
        }];
        dispatch_semaphore_wait(stopSem, DISPATCH_TIME_FOREVER);
    }
    if (sck->captureQueue)
        dispatch_sync((__bridge dispatch_queue_t)sck->captureQueue, ^{});
    if (sck->audioQueue)
        dispatch_sync((__bridge dispatch_queue_t)sck->audioQueue, ^{});

}

API_AVAILABLE(macos(12.3))
static void sck_destroy(MdCaptureCtx *ctx) {
    SCKState *sck = ctx->backend_data;
    if (!sck) return;

    /* Release any held frame */
    if (sck->held_pixel_buf) {
        if (sck->pending_frame.buf_type == MD_BUF_CPU)
            CVPixelBufferUnlockBaseAddress((CVPixelBufferRef)sck->held_pixel_buf,
                                       kCVPixelBufferLock_ReadOnly);
    }
    if (sck->held_sample_buf) {
        CFRelease(sck->held_sample_buf);
    }

    /* Release ObjC objects. The stream may still report a stop to its
     * delegate: detach it from the state about to be freed. */
    if (sck->delegate) {
        [(__bridge MdSCKDelegate *)sck->delegate detach];
        CFRelease(sck->delegate);
    }
    if (sck->stream)       { CFRelease(sck->stream); }
    if (sck->captureQueue) { CFRelease(sck->captureQueue); }
    if (sck->audioQueue)   { CFRelease(sck->audioQueue); }

    pthread_mutex_destroy(&sck->frame_lock);
    pthread_cond_destroy(&sck->frame_cond);

    free(sck);
    ctx->backend_data = NULL;
}

/* ── Singleton vtable ────────────────────────────────────────── */

API_AVAILABLE(macos(12.3))
static const MdCaptureBackend screencapturekit_backend = {
    .init          = sck_init,
    .start         = sck_start,
    .get_frame     = sck_get_frame,
    .release_frame = sck_release_frame,
    .stop          = sck_stop,
    .destroy       = sck_destroy,
};

const MdCaptureBackend *md_capture_backend_create(void) {
    if (@available(macOS 12.3, *)) {
        return &screencapturekit_backend;
    }
    MD_LOG_I("ScreenCaptureKit requires macOS 12.3+");
    return NULL;
}

int md_capture_outputs(MdCaptureOutputs *out) {
    if (!out) return -1;
    memset(out,0,sizeof(*out));
    CGDirectDisplayID ids[MD_CAPTURE_OUTPUTS_MAX]; uint32_t count=0;
    if (CGGetActiveDisplayList(MD_CAPTURE_OUTPUTS_MAX,ids,&count)!=kCGErrorSuccess) return -1;
    for (uint32_t i=0;i<count;i++) {
        MdCaptureOutput *o=&out->items[out->count++];
        snprintf(o->id,sizeof(o->id),"id:%u",ids[i]);
        snprintf(o->name,sizeof(o->name),"Display %u%s",ids[i],CGDisplayIsMain(ids[i]) ? " (primary)" : "");
        CGRect r=CGDisplayBounds(ids[i]);
        o->rect=(MdCaptureRect){(int32_t)r.origin.x,(int32_t)r.origin.y,(uint32_t)r.size.width,(uint32_t)r.size.height};
        o->primary=CGDisplayIsMain(ids[i]);
        if (o->primary) strcpy(out->selected,o->id);
    }
    out->switch_supported=true; return out->count ? 0 : -1;
}
