#include "audio_resampler.h"
#include "host_audio.h"
#include "md_test.h"
#include "mcp_context.h"

#include <math.h>
#include <ogg/ogg.h>
#include <opus.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

void host_audio_test_drain(HostAudio *);

#define LIVE MD_FEATURE_AUDIO_LIVE
#define RECORD MD_FEATURE_AUDIO_RECORD
#define BLOCK_NS UINT64_C(20000000)

uint64_t host_audio_test_clock_ns(void) { return UINT64_C(10000000000); }

/* Real capture owner with an inert video backend and caller-driven PCM. */
static int video_start(MdCaptureCtx *ctx) { (void)ctx; return 0; }
static int video_frame(MdCaptureCtx *ctx, MdFrame *out, uint32_t timeout_ms) {
    (void)timeout_ms;
    static uint8_t pixels[80 * 80 * 4];
    ctx->output_rect = (MdCaptureRect){ .width = 80, .height = 80 };
    *out = (MdFrame){ .width = 80, .height = 80, .stride = 320, .data = pixels,
                      .data_size = sizeof(pixels), .buf_type = MD_BUF_CPU, .format = MD_PIX_CAPTURE_BGRA };
    return 0;
}

const MdCaptureBackend *md_capture_backend_create(void) {
    static const MdCaptureBackend backend = { .init = video_start, .start = video_start, .get_frame = video_frame };
    return &backend;
}

typedef struct {
    HostServices services;
    HostAudio *audio;
    HostOperationOwner agent, viewer;
    uint64_t gen, ns;
} Fixture;

static const MdCapabilityPolicy policy = { .enabled = LIVE | RECORD, .audio_source = "fixture:endpoint" };

static void setup(Fixture *f) {
    HostServices *s = &f->services;
    if (!host_services_init(s, &policy)) abort();
    s->capture = host_capture_owner_create(&(MdCaptureConfig){0});
    HostCaptureFrame first;
    if (!s->capture || host_capture_owner_arm(s->capture, 0, &first)) abort();
    MD_CHECK(!host_audio_arm(s, "fixture:wrong-endpoint", &f->gen));
    f->audio = host_audio_arm(s, policy.audio_source, &f->gen);
    if (!f->audio) abort();
    MD_CHECK(f->gen == first.generation);
    MD_CHECK(!host_audio_arm(s, policy.audio_source, &f->gen));
    uint64_t gen = atomic_load(&s->generation);
    f->agent = (HostOperationOwner){ .kind = HOST_OWNER_STDIO, .generation = gen, .id.stdio_connection = 1 };
    f->viewer = (HostOperationOwner){ .kind = HOST_OWNER_VIEWER, .generation = gen,
                                      .id.viewer = { .session = "session", .peer = "peer" } };
    f->ns = host_audio_test_clock_ns() + UINT64_C(1000000000);
}

static void teardown(Fixture *f) {
    host_services_fence(&f->services);
    host_services_invalidate(&f->services);
    host_services_stop(&f->services);
    host_services_destroy(&f->services);
}

static HostAudioPcm mono(const float *pcm, unsigned frames, uint64_t ns) {
    return (HostAudioPcm){ .format = { .rate = 48000, .channels = 1, .sample = HOST_AUDIO_F32,
                                       .layout = HOST_AUDIO_MONO },
                           .planes = {pcm}, .frames = frames, .capture_ns = ns };
}

static bool push(Fixture *f, const HostAudioPcm *pcm) {
    return host_audio_push(f->audio, f->gen, pcm);
}

static void feed(Fixture *f, HostAudioPcm *pcm, unsigned blocks) {
    for (unsigned i = 0; i < blocks; ++i) {
        MD_CHECK(push(f, pcm));
        host_audio_test_drain(f->audio);
        pcm->capture_ns += BLOCK_NS;
    }
}

static uint64_t record(Fixture *f, HostAudioClipFormat format, unsigned ms) {
    uint64_t id = 0;
    MD_CHECK(host_audio_record_begin(f->audio, &f->agent, RECORD, format, ms, &id) == HOST_AUDIO_OK);
    return id;
}

static HostAudioResult take(Fixture *f, uint64_t id, HostAudioClip *clip) {
    return host_audio_record_take(f->audio, &f->agent, RECORD, id, clip);
}

static unsigned u16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static unsigned u32(const uint8_t *p) { return u16(p) | u16(p + 2) << 16; }

static void wav_check(const HostAudioClip *clip, unsigned ms) {
    MD_CHECK(clip->format == HOST_AUDIO_WAV && clip->duration_ms == ms);
    const uint8_t *b = clip->bytes;
    MD_CHECK(clip->size == 44 + ms * 48 * 4 && clip->size < MD_MCP_CLIP_LIMIT);
    MD_CHECK(!memcmp(b, "RIFF", 4) && u32(b + 4) == clip->size - 8);
    MD_CHECK(!memcmp(b + 8, "WAVEfmt ", 8) && u32(b + 16) == 16);
    MD_CHECK(u16(b + 20) == 1 && u16(b + 22) == 2 && u32(b + 24) == 48000);
    MD_CHECK(u32(b + 28) == 192000 && u16(b + 32) == 4 && u16(b + 34) == 16);
    MD_CHECK(!memcmp(b + 36, "data", 4) && u32(b + 40) == ms * 48 * 4);
}

static void test_wav(void) {
    Fixture f = {0};
    setup(&f);
    float samples[960] = {2, -3, NAN, INFINITY, 0.5f, -0.5f};
    HostAudioPcm pcm = mono(samples, 960, f.ns);
    MD_CHECK(!host_audio_demand(f.audio, f.gen));
    MD_CHECK(!push(&f, &pcm));
    uint64_t id;
    MD_CHECK(host_audio_record_begin(f.audio, &f.agent, RECORD, HOST_AUDIO_WAV, 99, &id) == HOST_AUDIO_INVALID);
    MD_CHECK(host_audio_record_begin(f.audio, &f.agent, RECORD, HOST_AUDIO_WAV, 10001, &id) == HOST_AUDIO_INVALID);
    MD_CHECK(host_audio_record_begin(f.audio, &f.agent, 0, HOST_AUDIO_WAV, 100, &id) == HOST_AUDIO_DENIED);
    id = record(&f, HOST_AUDIO_WAV, 101);
    uint64_t other;
    MD_CHECK(host_audio_record_begin(f.audio, &f.agent, RECORD, HOST_AUDIO_WAV, 100, &other) == HOST_AUDIO_BUSY);
    MD_CHECK(host_audio_demand(f.audio, f.gen) == RECORD);
    MD_CHECK(!host_audio_push(f.audio, f.gen + 1, &pcm));
    /* A callback queued after admission may still carry pre-admission PCM. */
    HostAudioPcm late = mono(samples, 960, host_audio_test_clock_ns() - UINT64_C(1000000000));
    feed(&f, &late, 1);
    HostAudioClip clip = {0};
    feed(&f, &pcm, 5);
    MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_PENDING);
    feed(&f, &pcm, 1);
    HostOperationOwner wrong = f.agent;
    wrong.id.stdio_connection++;
    host_audio_cancel(f.audio, &wrong, id);
    MD_CHECK(host_audio_record_take(f.audio, &wrong, RECORD, id, &clip) == HOST_AUDIO_DENIED);
    MD_CHECK(host_audio_record_take(f.audio, &f.agent, 0, id, &clip) == HOST_AUDIO_DENIED);
    if (take(&f, id, &clip) != HOST_AUDIO_OK) abort();
    wav_check(&clip, 120);
    MD_CHECK(clip.start_ns == f.ns);
    const unsigned expected[] = {32767, 32768, 0, 0, 16384, 49152};
    for (unsigned i = 0; i < 6; ++i) {
        MD_CHECK(u16(clip.bytes + 44 + 4*i) == expected[i]);
        MD_CHECK(u16(clip.bytes + 46 + 4*i) == expected[i]);
    }
    free(clip.bytes);
    MD_CHECK(!host_audio_demand(f.audio, f.gen));
    MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_DENIED);

    int16_t left[960] = {16384}, right[960] = {-8192};
    pcm.format = (HostAudioFormat){ .rate = 48000, .channels = 2, .layout = HOST_AUDIO_FL_FR,
                                   .sample = HOST_AUDIO_S16, .planar = true };
    pcm.planes[0] = left;
    pcm.planes[1] = right;
    id = record(&f, HOST_AUDIO_WAV, 10000);
    feed(&f, &pcm, 500);
    if (take(&f, id, &clip) != HOST_AUDIO_OK) abort();
    wav_check(&clip, 10000);
    MD_CHECK(u16(clip.bytes + 44) == 16384 && u16(clip.bytes + 46) == 57344);
    free(clip.bytes);
    teardown(&f);
}

static void test_straddling_callback(void) {
    Fixture f = {0};
    setup(&f);
    float pcm_buf[960];
    for (unsigned i = 0; i < 960; ++i) pcm_buf[i] = i < 480 ? 0.75f : -0.5f;
    uint64_t id = record(&f, HOST_AUDIO_WAV, 100);
    HostAudioPcm pcm = mono(pcm_buf, 960, host_audio_test_clock_ns() - BLOCK_NS / 2);
    feed(&f, &pcm, 1);
    const float silence[960] = {0};
    pcm.planes[0] = silence;
    feed(&f, &pcm, 5);
    HostAudioClip clip = {0};
    if (take(&f, id, &clip) != HOST_AUDIO_OK) abort();
    wav_check(&clip, 100);
    MD_CHECK(clip.start_ns == host_audio_test_clock_ns());
    for (unsigned i = 0; i < 4800; ++i) {
        unsigned expected = i < 480 ? 49152 : 0;
        MD_CHECK(u16(clip.bytes + 44 + 4*i) == expected && u16(clip.bytes + 46 + 4*i) == expected);
    }
    free(clip.bytes);
    teardown(&f);
}

static void test_ogg(void) {
    Fixture f = {0};
    setup(&f);
    float samples[960];
    for (unsigned i = 0; i < 960; ++i) samples[i] = 0.5f * sinf((float)i * 0.130899694f);
    HostAudioPcm pcm = mono(samples, 960, f.ns);
    uint64_t id = record(&f, HOST_AUDIO_OGG_OPUS, 1001);
    feed(&f, &pcm, 51);
    HostAudioClip clip = {0};
    if (take(&f, id, &clip) != HOST_AUDIO_OK) abort();
    MD_CHECK(clip.format == HOST_AUDIO_OGG_OPUS && clip.duration_ms == 1020 && clip.size <= 512*1024);
    ogg_sync_state sync;
    ogg_stream_state stream;
    if (ogg_sync_init(&sync)) abort();
    memcpy(ogg_sync_buffer(&sync, (long)clip.size), clip.bytes, clip.size);
    if (ogg_sync_wrote(&sync, (long)clip.size)) abort();
    OpusDecoder *dec = opus_decoder_create(48000, 2, NULL);
    if (!dec) abort();
    ogg_page page;
    unsigned packets = 0, preskip = 0, decoded = 0, kept = 0, pages = 0;
    ogg_int64_t granule = 0;
    bool eos = false;
    double energy = 0;
    int rc;
    while ((rc = ogg_sync_pageout(&sync, &page)) == 1) {
        MD_CHECK(!eos);
        if (!pages++ && ogg_stream_init(&stream, ogg_page_serialno(&page))) abort();
        MD_CHECK(ogg_stream_pagein(&stream, &page) == 0);
        ogg_packet packet;
        granule = ogg_page_granulepos(&page);
        eos = ogg_page_eos(&page) != 0;
        while ((rc = ogg_stream_packetout(&stream, &packet)) == 1) {
            if (packets == 0) {
                if (packet.bytes != 19 || memcmp(packet.packet, "OpusHead", 8)) abort();
                preskip = u16(packet.packet + 10);
                MD_CHECK(preskip > 0 && packet.b_o_s && packet.packet[9] == 2 && granule == 0);
            } else if (packets == 1) {
                MD_CHECK(packet.bytes >= 16 && !memcmp(packet.packet, "OpusTags", 8) && granule == 0);
            } else {
                float out[1920];
                int n = opus_decode_float(dec, packet.packet, (int)packet.bytes, out, 960, 0);
                if (n != 960) abort();
                for (int i = 0; i < n; ++i, ++decoded) {
                    if (decoded < preskip || (eos && decoded >= (unsigned)granule)) continue;
                    energy += out[2*i] * out[2*i];
                    ++kept;
                }
                if (packet.granulepos >= 0) {
                    MD_CHECK(packet.granulepos == (eos ? 1020*48 + preskip : decoded));
                    MD_CHECK(!!packet.e_o_s == eos);
                }
            }
            ++packets;
        }
        MD_CHECK(rc == 0);
    }
    MD_CHECK(rc == 0 && eos && packets == 54 && pages > 3);
    MD_CHECK(decoded == 52 * 960 && granule == 1020*48 + preskip && kept == 1020*48);
    MD_CHECK(energy / kept > 0.08 && energy / kept < 0.18);
    opus_decoder_destroy(dec);
    if (pages) ogg_stream_clear(&stream);
    ogg_sync_clear(&sync);
    free(clip.bytes);
    teardown(&f);
}

static void resample(AudioResampleBackend backend) {
    AudioResampler r;
    if (!audio_resampler_init(&r, backend, 44100)) abort();
    unsigned count = 0, crossings = 0;
    double left = 0, right = 0;
    float prev = 0;
    for (unsigned block = 0; block < 50; ++block) {
        float in[882*2], out[1152*2];
        for (unsigned i = 0; i < 882; ++i) {
            in[2*i] = 0.6f * sinf((float)(block*882 + i) * 0.14247586f);
            in[2*i+1] = 0.2f;
        }
        const float *samples;
        int n = audio_resampler_run(&r, in, 882, out, 1152, &samples);
        if (n <= 0) abort();
        for (int i = 0; i < n; ++i, ++count) {
            if (count < 960) continue;
            float x = samples[2*i];
            if (prev < 0 && x >= 0) ++crossings;
            prev = x;
            left += x * x;
            right += samples[2*i+1];
        }
    }
    MD_CHECK(count <= 48000 && count > 47700);
    MD_CHECK(fabs(crossings * 48000.0 / (count - 960) - 1000) < 3);
    MD_CHECK(fabs(sqrt(left * 2 / (count - 960)) - 0.6) < 0.015);
    MD_CHECK(fabs(right / (count - 960) - 0.2) < 0.005);
    audio_resampler_clear(&r);
    if (!audio_resampler_init(&r, backend, 48000)) abort();
    float in[2] = {0.1f, 0.2f}, out[2];
    const float *samples = NULL;
    MD_CHECK(audio_resampler_run(&r, in, 1, out, 1, &samples) == 1 && samples == in);
    audio_resampler_clear(&r);
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool hold;
    unsigned count;
    HostAudioPacket packets[32];
} Sink;

static void sink_packet(void *arg, const HostAudioPacket *packet) {
    Sink *s = arg;
    pthread_mutex_lock(&s->mu);
    if (s->count >= 32) abort();
    s->packets[s->count++] = *packet;
    pthread_cond_broadcast(&s->cv);
    while (s->hold) pthread_cond_wait(&s->cv, &s->mu);
    pthread_mutex_unlock(&s->mu);
}

static void test_live_overflow(void) {
    Fixture f = {0};
    setup(&f);
    Sink s = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .hold = true };
    uint64_t live;
    MD_CHECK(host_audio_live_begin(f.audio, &f.viewer, LIVE, 0, sink_packet, &s, &live) == HOST_AUDIO_OK);
    float samples[960];
    for (unsigned i = 0; i < 960; ++i) samples[i] = 0.5f * sinf((float)i * 0.130899694f);
    HostAudioPcm pcm = mono(samples, 960, f.ns);
    MD_CHECK(push(&f, &pcm));
    pthread_mutex_lock(&s.mu);
    while (!s.count) pthread_cond_wait(&s.cv, &s.mu);
    pthread_mutex_unlock(&s.mu);
    uint64_t id = record(&f, HOST_AUDIO_WAV, 100);
    for (unsigned i = 1; i <= 12; ++i) {
        pcm.capture_ns = f.ns + i * BLOCK_NS;
        MD_CHECK(push(&f, &pcm));
    }
    HostAudioClip clip = {0};
    MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_INTERRUPTED && !clip.bytes);
    pthread_mutex_lock(&s.mu);
    s.hold = false;
    pthread_cond_signal(&s.cv);
    pthread_mutex_unlock(&s.mu);
    host_audio_test_drain(f.audio);
    MD_CHECK(s.count == 9 && !s.packets[0].discontinuity && s.packets[1].discontinuity);
    for (unsigned i = 0; i < s.count; ++i) {
        MD_CHECK(s.packets[i].capture_ns == f.ns + (i ? i + 4 : 0) * BLOCK_NS);
        MD_CHECK(s.packets[i].generation == f.gen && s.packets[i].subscription == live);
        MD_CHECK(s.packets[i].size > 0 && s.packets[i].size <= HOST_AUDIO_PACKET_LIMIT);
        if (i > 1) MD_CHECK(!s.packets[i].discontinuity);
    }
    OpusDecoder *dec = opus_decoder_create(48000, 2, NULL);
    if (!dec) abort();
    float out[1920];
    for (unsigned i = 1; i <= 4; ++i) {
        const HostAudioPacket *p = &s.packets[i];
        MD_CHECK(opus_decode_float(dec, i == 3 ? NULL : p->data,
                                  i == 3 ? 0 : (int)p->size, out, 960, 0) == 960);
        for (unsigned j = 0; j < 1920; ++j) MD_CHECK(isfinite(out[j]));
    }
    opus_decoder_destroy(dec);
    host_audio_cancel(f.audio, &f.viewer, live);
    MD_CHECK(!host_audio_live_current(f.audio, f.gen, live) && !host_audio_demand(f.audio, f.gen));
    teardown(&f);
    pthread_cond_destroy(&s.cv);
    pthread_mutex_destroy(&s.mu);
}

static void test_record_during_live(void) {
    Fixture f = {0};
    setup(&f);
    Sink s = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .hold = true };
    uint64_t live;
    MD_CHECK(host_audio_live_begin(f.audio, &f.viewer, LIVE, 64000, sink_packet, &s, &live) == HOST_AUDIO_OK);
    float loud[882], silence[882] = {0};
    for (unsigned i = 0; i < 882; ++i) loud[i] = 0.75f;
    HostAudioPcm pcm = mono(loud, 882, f.ns);
    pcm.format.rate = 44100;
    MD_CHECK(push(&f, &pcm));
    pcm.capture_ns += BLOCK_NS;
    MD_CHECK(push(&f, &pcm));
    pthread_mutex_lock(&s.mu);
    while (!s.count) pthread_cond_wait(&s.cv, &s.mu);
    pthread_mutex_unlock(&s.mu);
    /* Work still queued at admission must not get into the clip, and the
     * recording filter must not inherit the live filter's loud samples. */
    pcm.capture_ns += BLOCK_NS;
    MD_CHECK(push(&f, &pcm));
    uint64_t id = record(&f, HOST_AUDIO_WAV, 100);
    pcm.planes[0] = silence;
    for (unsigned i = 0; i < 6; ++i) {
        pcm.capture_ns += BLOCK_NS;
        MD_CHECK(push(&f, &pcm));
    }
    pthread_mutex_lock(&s.mu);
    s.hold = false;
    pthread_cond_signal(&s.cv);
    pthread_mutex_unlock(&s.mu);
    host_audio_test_drain(f.audio);
    HostAudioClip clip = {0};
    if (take(&f, id, &clip) != HOST_AUDIO_OK) abort();
    wav_check(&clip, 100);
    MD_CHECK(clip.start_ns == f.ns + 3 * BLOCK_NS);
    for (size_t i = 44; i < clip.size; ++i) MD_CHECK(clip.bytes[i] == 0);
    free(clip.bytes);
    MD_CHECK(s.count == 8);
    for (unsigned i = 0; i < s.count; ++i)
        MD_CHECK(!s.packets[i].discontinuity && s.packets[i].capture_ns == f.ns + i * BLOCK_NS);
    teardown(&f);
    pthread_cond_destroy(&s.cv);
    pthread_mutex_destroy(&s.mu);
}

static void test_interrupt(void) {
    Fixture f = {0};
    setup(&f);
    float silence[960] = {0};
    HostAudioPcm pcm = mono(silence, 960, f.ns);
    HostAudioClip clip = {0};
    for (unsigned i = 0; i < 4; ++i) {
        uint64_t id = record(&f, HOST_AUDIO_WAV, 100);
        feed(&f, &pcm, 1);
        HostAudioPcm bad = pcm;
        switch (i) {
        case 0: bad.capture_ns += 30000; break; /* more than half a sample */
        case 1: bad.discontinuity = true; break;
        case 2: bad.format.rate = 44100; break;
        case 3: bad.format.layout = HOST_AUDIO_FL_FR; break; /* unknown mapping */
        }
        MD_CHECK(push(&f, &bad) == (i != 3));
        host_audio_test_drain(f.audio);
        MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_INTERRUPTED && !clip.bytes);
    }
    uint64_t id = record(&f, HOST_AUDIO_WAV, 100);
    host_audio_cancel(f.audio, &f.agent, id);
    MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_DENIED && !push(&f, &pcm));
    id = record(&f, HOST_AUDIO_WAV, 100);
    host_audio_source_lost(f.audio, f.gen + 1); /* stale producer */
    feed(&f, &pcm, 1);
    host_capture_owner_stop(f.services.capture);
    MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_INTERRUPTED && !clip.bytes);
    MD_CHECK(!host_audio_demand(f.audio, f.gen) && !push(&f, &pcm));
    MD_CHECK(host_audio_record_begin(f.audio, &f.agent, RECORD, HOST_AUDIO_WAV, 100, &id) == HOST_AUDIO_UNAVAILABLE);
    teardown(&f);
}

int main(void) {
#ifdef MD_AUDIO_HAVE_SWR
    resample(AUDIO_RESAMPLE_SWR);
#endif
#ifdef MD_AUDIO_HAVE_SPEEX
    resample(AUDIO_RESAMPLE_SPEEX);
#endif
    resample(AUDIO_RESAMPLE_DEFAULT);
    test_wav();
    test_straddling_callback();
    test_ogg();
    test_live_overflow();
    test_record_during_live();
    test_interrupt();
    return md_test_report();
}
