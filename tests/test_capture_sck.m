/*
 * metadesk — tests/test_capture_sck.m
 * ScreenCaptureKit backend: a stream the system stops (SCStreamDelegate
 * stream:didStopWithError:) is reported broken (md-2p10).
 *
 * Drives the production delegate through a test seam on an initialised but
 * unstarted context, so it needs no Screen Recording permission and never
 * captures: the seam binds a delegate the way sck_start does, and the test
 * calls its delegate method as SCK would.
 */
#include "capture.h"
#include "capture_sck_audio.h"
#include "log.h"
#include "md_time.h"
#include "md_test.h"

#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <pthread.h>
#include <string.h>

extern void *md_capture_sck_test_bind_delegate(MdCaptureCtx *ctx);

/* ── Captured log lines ──────────────────────────────────────── */

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_log[4096];

static void capture_sink(MdLogLevel level, const char *tag, const char *msg, void *ud)
{
    (void)level; (void)ud;
    pthread_mutex_lock(&g_log_mu);
    size_t n = strlen(g_log);
    snprintf(g_log + n, sizeof(g_log) - n, "[%s] %s\n", tag, msg);
    pthread_mutex_unlock(&g_log_mu);
}

static void log_clear(void)
{
    pthread_mutex_lock(&g_log_mu);
    g_log[0] = '\0';
    pthread_mutex_unlock(&g_log_mu);
}

static bool log_has(const char *needle)
{
    pthread_mutex_lock(&g_log_mu);
    bool found = strstr(g_log, needle) != NULL;
    pthread_mutex_unlock(&g_log_mu);
    return found;
}

/* ── Helpers ─────────────────────────────────────────────────── */

API_AVAILABLE(macos(12.3))
static id<SCStreamDelegate> bind_delegate(MdCaptureCtx *ctx)
{
    return (__bridge id<SCStreamDelegate>)md_capture_sck_test_bind_delegate(ctx);
}

API_AVAILABLE(macos(12.3))
static void system_stop(id<SCStreamDelegate> d, long code)
{
    [d stream:(SCStream *_Nonnull)nil
        didStopWithError:[NSError errorWithDomain:SCStreamErrorDomain
                                             code:code
                                         userInfo:nil]];
}

static int poll_frame(MdCaptureCtx *ctx)
{
    MdFrame f;
    int r = md_capture_get_frame(ctx, &f, 0);
    if (r == 0) md_capture_release_frame(ctx, &f);
    return r;
}

static MdCaptureCtx *new_ctx(void)
{
    MdCaptureCtx *ctx = md_capture_create(NULL);
    /* What a successful start leaves set; get_frame then means "healthy". */
    if (ctx) ctx->active = true;
    return ctx;
}

/* ── Tests ───────────────────────────────────────────────────── */

API_AVAILABLE(macos(12.3))
static void test_system_stop_reports_error(void)
{
    TEST("system stop -> broken -> MD_CAPTURE_ERROR, promptly");
    MdCaptureCtx *ctx = new_ctx();
    MD_CHECK(ctx != NULL);
    if (!ctx) return;
    id<SCStreamDelegate> d = bind_delegate(ctx);
    MD_CHECK(d != nil);
    MD_CHECK([d respondsToSelector:@selector(stream:didStopWithError:)]);

    /* Healthy, no frames: idle, not broken. */
    MD_CHECK(poll_frame(ctx) == MD_CAPTURE_IDLE);

    /* The stop arrives on another queue while the consumer is blocked in a
     * long get_frame: it must wake and fail at once, not idle out. */
    log_clear();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                   dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        system_stop(d, -3815 /* SCStreamErrorNoCaptureSource */);
    });
    const uint64_t t0 = md_monotonic_ns();
    MdFrame f;
    MD_CHECK(md_capture_get_frame(ctx, &f, 10000) == MD_CAPTURE_ERROR);
    MD_CHECK(md_monotonic_ns() - t0 < 2000ull * 1000000ull);

    /* Stays broken until a restart, without waiting out the timeout. */
    const uint64_t t1 = md_monotonic_ns();
    MD_CHECK(md_capture_get_frame(ctx, &f, 10000) == MD_CAPTURE_ERROR);
    MD_CHECK(md_monotonic_ns() - t1 < 1000ull * 1000000ull);

    /* Domain, code and meaning are logged. */
    MD_CHECK(log_has("capture stream ended by ScreenCaptureKit"));
    MD_CHECK(log_has("SCStreamErrorDomain -3815 NoCaptureSource"));
    MD_CHECK(log_has("the captured display is gone"));

    /* A restart binds a fresh delegate and clears the fault. */
    d = bind_delegate(ctx);
    MD_CHECK(poll_frame(ctx) == MD_CAPTURE_IDLE);

    md_capture_destroy(ctx);
    PASS();
}

API_AVAILABLE(macos(12.3))
static void test_permission_revoked_logged(void)
{
    TEST("revoked Screen Recording permission: clear log line");
    MdCaptureCtx *ctx = new_ctx();
    MD_CHECK(ctx != NULL);
    if (!ctx) return;
    id<SCStreamDelegate> d = bind_delegate(ctx);
    log_clear();
    system_stop(d, -3801 /* SCStreamErrorUserDeclined */);
    MD_CHECK(poll_frame(ctx) == MD_CAPTURE_ERROR);
    MD_CHECK(log_has("SCStreamErrorDomain -3801 UserDeclined"));
    MD_CHECK(log_has("Screen Recording permission revoked"));
    MD_CHECK(log_has("System Settings > Privacy & Security"));

    /* Other domains and codes are still logged and still fatal. */
    d = bind_delegate(ctx);
    log_clear();
    [d stream:(SCStream *_Nonnull)nil
        didStopWithError:[NSError errorWithDomain:NSOSStatusErrorDomain
                                             code:-12345
                                         userInfo:nil]];
    MD_CHECK(poll_frame(ctx) == MD_CAPTURE_ERROR);
    MD_CHECK(log_has("NSOSStatusErrorDomain -12345"));
    md_capture_destroy(ctx);
    PASS();
}

API_AVAILABLE(macos(12.3))
static void test_stale_and_late_stops_ignored(void)
{
    TEST("stop from a previous start or after destroy is a no-op");
    MdCaptureCtx *ctx = new_ctx();
    MD_CHECK(ctx != NULL);
    if (!ctx) return;
    id<SCStreamDelegate> old = bind_delegate(ctx);
    id<SCStreamDelegate> cur = bind_delegate(ctx); /* restart: old is detached */
    MD_CHECK(old != cur);
    log_clear();
    system_stop(old, -3821 /* SCStreamErrorSystemStoppedStream */);
    MD_CHECK(poll_frame(ctx) == MD_CAPTURE_IDLE);
    MD_CHECK(!log_has("capture stream ended"));

    /* The stream may outlive the backend state: a stop reported after
     * destroy must not touch the freed state. `cur` stays retained here. */
    md_capture_destroy(ctx);
    system_stop(cur, -3821);
    MD_CHECK(!log_has("capture stream ended"));
    PASS();
}

typedef struct {
    bool wanted;
    unsigned calls, invalid;
    uint64_t stamp;
    dispatch_semaphore_t ready;
} AudioProbe;

static bool audio_wanted(void *data) { return ((AudioProbe *)data)->wanted; }

static void audio_pcm(void *data, unsigned rate, unsigned channels, bool planar,
                      const float *const planes[2], unsigned frames, uint64_t ns) {
    AudioProbe *probe = data;
    if (!planes) { ++probe->invalid; return; }
    ++probe->calls;
    probe->stamp = ns;
    if (probe->ready) { dispatch_semaphore_signal(probe->ready); return; }
    MD_CHECK(rate == 48000 && frames == 2 && ns != 0);
    MD_CHECK(planes[0][0] == 1.0f);
    MD_CHECK(planes[0][planar ? 1 : channels] == 2.0f);
    if (channels == 2) {
        MD_CHECK((planar ? planes[1][0] : planes[0][1]) == 3.0f);
        MD_CHECK((planar ? planes[1][1] : planes[0][3]) == 4.0f);
    }
}

static CMSampleBufferRef make_pcm(unsigned channels, bool planar) {
    unsigned stride = sizeof(float) * (planar ? 1 : channels);
    AudioStreamBasicDescription asbd = {
        .mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked |
                        (planar ? kAudioFormatFlagIsNonInterleaved : 0),
        .mBytesPerPacket = stride, .mFramesPerPacket = 1, .mBytesPerFrame = stride,
        .mChannelsPerFrame = channels, .mBitsPerChannel = 32,
    };
    CMAudioFormatDescriptionRef format = NULL;
    CMSampleBufferRef sample = NULL;
    OSStatus rc = CMAudioFormatDescriptionCreate(NULL, &asbd, 0, NULL, 0, NULL, NULL, &format);
    if (!rc) rc = CMAudioSampleBufferCreateWithPacketDescriptions(NULL, NULL, false, NULL, NULL,
                                    format, 2, CMTimeMake(1, 1), NULL, &sample);
    float pcm[] = {1, 2, 3, 4, 5, 6};
    if (!planar && channels == 2) { pcm[1] = 3; pcm[2] = 2; }
    if (!rc) {
        union {
            AudioBufferList list;
            char space[offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)];
        } buffers = {0};
        buffers.list.mNumberBuffers = planar ? channels : 1;
        for (unsigned i = 0; i < buffers.list.mNumberBuffers; ++i) {
            AudioBuffer b = { planar ? 1 : channels, stride * 2, pcm + i * 2 };
            memcpy(buffers.space + offsetof(AudioBufferList, mBuffers) + i * sizeof(b), &b, sizeof(b));
        }
        rc = CMSampleBufferSetDataBufferFromAudioBufferList(sample, NULL, NULL, 0, &buffers.list);
        if (!rc) rc = CMSampleBufferSetDataReady(sample);
    }
    if (format) CFRelease(format);
    if (rc && sample) { CFRelease(sample); sample = NULL; }
    return sample;
}

static void test_pcm_layouts(void) {
    TEST("ScreenCaptureKit float PCM: mono, stereo interleaved/planar, reject multichannel");
    AudioProbe probe = {0};
    MdSckAudioSource source = { .data = &probe, .pcm = audio_pcm };
    for (unsigned channels = 1; channels <= 3; ++channels) {
        for (unsigned planar = 0; planar <= (channels < 3); ++planar) {
            CMSampleBufferRef sample = make_pcm(channels, planar);
            MD_CHECK(sample != NULL);
            if (!sample) continue;
            MD_CHECK(md_sck_audio_deliver(sample, &source, 1) == (channels <= 2));
            CFRelease(sample);
        }
    }
    MD_CHECK(probe.calls == 4);
    PASS();
}

extern void md_capture_sck_test_audio_enabled(MdCaptureCtx *);

API_AVAILABLE(macos(13.0))
static void send_audio(id<SCStreamOutput> delegate, CMSampleBufferRef sample) {
    [delegate stream:(SCStream *_Nonnull)nil didOutputSampleBuffer:sample ofType:SCStreamOutputTypeAudio];
}

API_AVAILABLE(macos(13.0))
static void test_audio_lifecycle(void) {
    TEST("ScreenCaptureKit audio callbacks require demand and a live delegate");
    AudioProbe probe = { .wanted = true };
    MdSckAudioSource source = { .data = &probe, .demand = audio_wanted, .pcm = audio_pcm };
    MdCaptureConfig config = { .sck_audio = &source };
    MdCaptureCtx *ctx = md_capture_create(&config);
    CMSampleBufferRef sample = make_pcm(2, true);
    MD_CHECK(ctx && sample);
    if (ctx && sample) {
        id<SCStreamOutput> delegate = (id)bind_delegate(ctx);
        send_audio(delegate, sample);
        MD_CHECK(probe.calls == 0); /* demand but not configured */
        md_capture_sck_test_audio_enabled(ctx);
        send_audio(delegate, sample);
        MD_CHECK(probe.calls == 1);
        /* Callback arrival and clock-read latency cannot alter the native
         * sample time (the fixture's PTS is exactly one second). */
        MD_CHECK(probe.stamp == UINT64_C(1000000000));
        probe.wanted = false;
        send_audio(delegate, sample);
        MD_CHECK(probe.calls == 1); /* revoked while update is still pending */
        probe.wanted = true;
        id<SCStreamOutput> current = (id)bind_delegate(ctx);
        send_audio(delegate, sample);
        MD_CHECK(probe.calls == 1); /* retired delegate */
        system_stop((id)current, -3821);
        send_audio(current, sample);
        MD_CHECK(probe.calls == 1);
        md_capture_destroy(ctx);
        ctx = NULL;
        send_audio(current, sample);
        MD_CHECK(probe.calls == 1);
    }
    if (sample) CFRelease(sample);
    md_capture_destroy(ctx);
    PASS();
}

API_AVAILABLE(macos(13.0))
@interface FakeAudioStream : NSObject
@property (nonatomic, strong) SCStreamConfiguration *lastConfig;
@property (nonatomic) BOOL failEnable;
@property (nonatomic) unsigned removals;
@end

@implementation FakeAudioStream
- (void)updateConfiguration:(SCStreamConfiguration *)config
          completionHandler:(void (^)(NSError *))completion {
    self.lastConfig = config;
    completion(config.capturesAudio && self.failEnable ?
               [NSError errorWithDomain:SCStreamErrorDomain code:-1 userInfo:nil] : nil);
}
- (BOOL)removeStreamOutput:(id<SCStreamOutput>)output type:(SCStreamOutputType)type
                    error:(NSError **)error {
    (void)output; (void)error;
    if (type == SCStreamOutputTypeAudio) ++self.removals;
    return YES;
}
- (void)stopCaptureWithCompletionHandler:(void (^)(NSError *))completion { completion(nil); }
@end

extern void md_capture_sck_test_update(MdCaptureCtx *, void *, uint32_t, uint32_t);

static void fake_audio_loss(void *data) { ((AudioProbe *)data)->wanted = false; }

API_AVAILABLE(macos(13.0))
static void test_audio_configuration(void) {
    TEST("ScreenCaptureKit audio changes preserve geometry and fail without breaking video");
    AudioProbe probe = { .wanted = true };
    MdSckAudioSource source = { .data = &probe, .demand = audio_wanted, .lost = fake_audio_loss };
    MdCaptureConfig config = { .sck_audio = &source, .show_cursor = true, .target_fps = 24 };
    MdCaptureCtx *ctx = md_capture_create(&config);
    MD_CHECK(ctx != NULL);
    if (!ctx) return;
    ctx->active = true;
    bind_delegate(ctx);
    FakeAudioStream *stream = [FakeAudioStream new];
    md_capture_sck_test_update(ctx, (__bridge void *)stream, 640, 480);
    MD_CHECK(stream.lastConfig.capturesAudio && stream.lastConfig.excludesCurrentProcessAudio);
    if (@available(macOS 15.0, *)) { MD_CHECK(!stream.lastConfig.captureMicrophone); }

    md_capture_sck_test_update(ctx, (__bridge void *)stream, 800, 600);
    MD_CHECK(stream.lastConfig.width == 800 && stream.lastConfig.height == 600);
    MD_CHECK(stream.lastConfig.capturesAudio);

    probe.wanted = false;
    md_capture_sck_test_update(ctx, (__bridge void *)stream, 800, 600);
    MD_CHECK(!stream.lastConfig.capturesAudio);
    MD_CHECK(stream.lastConfig.width == 800 && stream.lastConfig.height == 600);
    MD_CHECK(stream.lastConfig.showsCursor && stream.lastConfig.minimumFrameInterval.timescale == 24);
    MD_CHECK(stream.lastConfig.pixelFormat == kCVPixelFormatType_32BGRA);

    stream.failEnable = YES;
    probe.wanted = true;
    md_capture_sck_test_update(ctx, (__bridge void *)stream, 800, 600);
    MD_CHECK(!probe.wanted && stream.removals == 1);
    MD_CHECK(poll_frame(ctx) == MD_CAPTURE_IDLE);
    md_capture_destroy(ctx);
    PASS();
}

static void live_watch(void *data, void (*wake)(void *), void *arg) {
    (void)data;
    if (wake) wake(arg);
}

static void live_loss(void *data) {
    AudioProbe *probe = data;
    dispatch_semaphore_signal(probe->ready);
}

static int live_check(void) {
    if (!md_sck_audio_available()) {
        puts("SKIP: test process lacks prior Screen Recording authorization or macOS 13");
        return 77;
    }
    AudioProbe probe = { .wanted = true, .ready = dispatch_semaphore_create(0) };
    MdSckAudioSource source = { &probe, live_watch, audio_wanted, audio_pcm, live_loss };
    MdCaptureConfig config = { .sck_audio = &source, .no_interaction = true, .target_fps = 5 };
    MdCaptureCtx *ctx = md_capture_create(&config);
    int started = md_capture_start(ctx);
    long wait = started ? -1 : dispatch_semaphore_wait(probe.ready,
                        dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    md_capture_destroy(ctx);
    if (started || wait || !probe.calls) {
        fprintf(stderr, "No valid system PCM (start=%d, wait=%ld, invalid=%u)\n",
                started, wait, probe.invalid);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--live")) {
        @autoreleasepool { return live_check(); }
    }
    printf("test_capture_sck\n");
    md_log_set_sink(capture_sink, NULL);
    if (@available(macOS 12.3, *)) {
        @autoreleasepool {
            RUN_TEST(test_pcm_layouts);
            if (@available(macOS 13.0, *)) {
                RUN_TEST(test_audio_lifecycle);
                RUN_TEST(test_audio_configuration);
            }
            RUN_TEST(test_system_stop_reports_error);
            RUN_TEST(test_permission_revoked_logged);
            RUN_TEST(test_stale_and_late_stops_ignored);
        }
    } else {
        printf("  SKIP: ScreenCaptureKit requires macOS 12.3+\n");
    }
    md_log_set_sink(NULL, NULL);
    return md_test_report();
}
