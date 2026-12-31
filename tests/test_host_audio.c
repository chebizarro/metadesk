#include "audio_resampler.h"
#include "host_audio.h"
#ifdef MD_HAVE_AUDIO_PIPEWIRE
#include "audio_pipewire.h"
#endif
#include "md_test.h"
#include "mcp_context.h"
#include "mcp_audio.h"
#include "mcp_tools.h"
#include "mcp_context_fixture.h"
#include "md_mcp_fixture.h"

#include <math.h>
#include <ogg/ogg.h>
#include <opus.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void host_audio_test_drain(HostAudio *);
void host_audio_test_wait_record(HostAudio *);
unsigned host_audio_test_record_starts(HostAudio *);

static _Atomic(ContextGate *) publish_gate, begin_gate, collect_gate;

static void pause_at(_Atomic(ContextGate *) *point) {
    ContextGate *gate = atomic_load(point);
    if (!gate) return;
    pthread_mutex_lock(&gate->mu);
    ++gate->entered;
    pthread_cond_broadcast(&gate->cv);
    while (!gate->release) pthread_cond_wait(&gate->cv, &gate->mu);
    pthread_mutex_unlock(&gate->mu);
}

void host_audio_test_before_record_publish(void) { pause_at(&publish_gate); }
void host_mcp_audio_test_before_begin(void) { pause_at(&begin_gate); }
void host_mcp_audio_test_after_collect(void) { pause_at(&collect_gate); }

#define LIVE MD_FEATURE_AUDIO_LIVE
#define RECORD MD_FEATURE_AUDIO_RECORD
#define BLOCK_NS UINT64_C(20000000)

static bool use_native_clock;
uint64_t host_audio_test_clock_ns(void) {
    return use_native_clock ? md_capture_clock_ns() : UINT64_C(10000000000);
}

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

static void setup_unarmed(Fixture *f) {
    HostServices *s = &f->services;
    if (!host_services_init(s, &policy)) abort();
    s->capture = host_capture_owner_create(&(MdCaptureConfig){0});
    if (!s->capture || !s->audio.instance) abort();
    MD_CHECK(!host_audio_ready(s));
    MD_CHECK(!host_audio_arm(s, policy.audio_source, &f->gen));
    uint64_t gen = atomic_load(&s->generation);
    f->agent = (HostOperationOwner){ .kind = HOST_OWNER_STDIO, .generation = gen, .id.stdio_connection = 1 };
    f->viewer = (HostOperationOwner){ .kind = HOST_OWNER_VIEWER, .generation = gen,
                                      .id.viewer = { .session = "session", .peer = "peer" } };
    f->ns = host_audio_test_clock_ns() + UINT64_C(1000000000);
}

static void arm(Fixture *f) {
    HostServices *s = &f->services;
    HostCaptureFrame first;
    if (host_capture_owner_arm(s->capture, 0, &first)) abort();
    MD_CHECK(!host_audio_arm(s, "fixture:wrong-endpoint", &f->gen));
    f->audio = host_audio_arm(s, policy.audio_source, &f->gen);
    if (!f->audio) abort();
    MD_CHECK(s->audio.instance == f->audio && f->gen == first.generation);
    MD_CHECK(!host_audio_arm(s, policy.audio_source, &f->gen));
}

static void setup(Fixture *f) {
    setup_unarmed(f);
    arm(f);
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

static void test_record_stall_does_not_block_live(void) {
    Fixture f = {0};
    setup(&f);
    Sink s = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
    uint64_t live;
    MD_CHECK(host_audio_live_begin(f.audio, &f.viewer, LIVE, 0, sink_packet, &s, &live) == HOST_AUDIO_OK);
    ContextGate gate;
    context_gate_init(&gate);
    atomic_store(&publish_gate, &gate);
    uint64_t id = record(&f, HOST_AUDIO_WAV, 100);
    float silence[960] = {0};
    HostAudioPcm pcm = mono(silence, 960, f.ns);
    for (unsigned i = 0; i < 15; ++i) {
        MD_CHECK(push(&f, &pcm));
        pcm.capture_ns += BLOCK_NS;
        pthread_mutex_lock(&s.mu);
        while (s.count <= i) pthread_cond_wait(&s.cv, &s.mu);
        pthread_mutex_unlock(&s.mu);
        if (i == 4) context_gate_wait(&gate, 1);
    }
    HostAudioClip clip = {0};
    MD_CHECK(take(&f, id, &clip) == HOST_AUDIO_INTERRUPTED && !clip.bytes);
    context_gate_release(&gate);
    host_audio_test_drain(f.audio);
    atomic_store(&publish_gate, NULL);
    context_gate_destroy(&gate);
    MD_CHECK(s.count == 15);
    for (unsigned i = 0; i < s.count; ++i) {
        MD_CHECK(!s.packets[i].discontinuity);
        MD_CHECK(s.packets[i].capture_ns == f.ns + i * BLOCK_NS);
    }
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

static uint32_t ready(void *host) { return host_audio_ready(host); }

static uint32_t live_grant(const char *pubkey, uint32_t caps, void *data) {
    return pubkey[0] == 'a' && !(caps & ~MD_CAP_AGENT) ? atomic_load((atomic_uint *)data) : 0;
}

static int64_t mcp_clock(void *clock) { return atomic_load((atomic_int_fast64_t *)clock); }

static int capture_rpc(const char *json, size_t len, void *arg) {
    (void)len;
    *(char **)arg = strdup(json);
    return *(char **)arg ? 0 : -1;
}

static cJSON *rpc(MdMcpServer *server, MdMcpCaller caller, const char *request) {
    MdMcpReply reply = {0};
    char *wire = NULL;
    if (md_mcp_server_handle_caller(server, request, strlen(request), capture_rpc, &wire, caller, &reply)) abort();
    if (reply.prefix) wire = md_mcp_reply_render(&reply, NULL);
    md_mcp_reply_clear(&reply);
    cJSON *json = wire ? cJSON_Parse(wire) : NULL;
    free(wire);
    if (!json) abort();
    return json;
}

static cJSON *call(MdMcpServer *server, MdMcpCaller caller, const char *name, const char *args) {
    char request[512];
    snprintf(request, sizeof(request), "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", name, args);
    return rpc(server, caller, request);
}

static void expect_field(cJSON *response, const char *key, const char *value) {
    cJSON *meta = context_fixture_meta(response);
    MD_CHECK(context_meta_is(meta, key, value));
    cJSON_Delete(meta);
    cJSON_Delete(response);
}

static void expect_list(MdMcpServer *server, MdMcpCaller caller, int count) {
    cJSON *json = rpc(server, caller, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/list\"}");
    const cJSON *tools = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "tools");
    MD_CHECK(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == count);
    cJSON_Delete(json);
}

#define MCP_START "metadesk_audio_record"
#define MCP_GET "metadesk_audio_record_get"
#define MCP_CANCEL "metadesk_capability_cancel"

static void mcp_start(MdMcpServer *server, MdMcpCaller caller, const char *args, char handle[33]) {
    cJSON *json = call(server, caller, MCP_START, args);
    cJSON *meta = context_fixture_meta(json);
    MD_CHECK(context_meta_is(meta, "state", "pending"));
    const char *h = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(meta, "handle"));
    if (!h || strlen(h) != 32) abort();
    memcpy(handle, h, 33);
    cJSON_Delete(meta);
    cJSON_Delete(json);
}

static void expect_clip(cJSON *json, bool wav, unsigned ms, uint64_t ns) {
    cJSON *meta = context_fixture_meta(json);
    MD_CHECK(context_meta_is(meta, "state", "ready"));
    MD_CHECK(context_meta_is(meta, "format", wav ? "wav" : "ogg-opus"));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "duration_ms")) == ms);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "sample_rate")) == 48000);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "channels")) == 2);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "start_ns")) == (double)ns);
    double bytes = cJSON_GetNumberValue(cJSON_GetObjectItem(meta, "bytes"));
    MD_CHECK(wav ? bytes == 44 + ms*48*4 : bytes > 0 && bytes <= 512*1024);
    const cJSON *result = cJSON_GetObjectItem(json, "result");
    const cJSON *content = cJSON_GetObjectItem(result, "content");
    const cJSON *media = cJSON_GetArrayItem(content, 1);
    MD_CHECK(cJSON_GetArraySize(content) == 2 && context_meta_is(media, "type", "audio"));
    MD_CHECK(context_meta_is(media, "mimeType", wav ? "audio/wav" : "audio/ogg"));
    const char *payload = cJSON_GetStringValue(cJSON_GetObjectItem(media, "data"));
    MD_CHECK(payload && !strncmp(payload, wav ? "UklG" : "T2dnUw", wav ? 4 : 6));
    cJSON_Delete(meta);
    cJSON_Delete(json);
}

static void test_mcp_record(void) {
    Fixture f = {0};
    setup_unarmed(&f);
    static const MdMcpHostProviders providers = { .ready = ready, .commit_ready = ready };
    atomic_uint live = RECORD;
    atomic_int_fast64_t now = 1000;
    const MdMcpContextConfig context = { .enabled = RECORD, .stdio = RECORD, .providers = &providers,
        .provider_context = &f.services, .live_features = live_grant, .live_data = &live,
        .now_ms = mcp_clock, .clock_data = &now };
    MdMcpServer *server = md_mcp_server_create(&(MdMcpServerConfig){
        .contextual = &context, .write_fn = context_fixture_discard });
    if (!server || host_mcp_audio_register(server, &f.services) ||
        md_mcp_register_media_cancel(server, RECORD | MD_FEATURE_SCREENSHOT)) abort();
    md_test_mcp_handshake(server);
    MdMcpContext *runtime = md_mcp_server_context(server);
    MdMcpCaller stdio = { .provenance = MD_MCP_STDIO, .caps = MD_CAP_AGENT, .connection = 10 };
    MdMcpCaller http = { .provenance = MD_MCP_LIVE_NIP98, .caps = MD_CAP_AGENT };
    memset(http.pubkey, 'a', 64);
    const char args[] = "{\"duration_ms\":101}";
    expect_list(server, stdio, 0);
    expect_list(server, http, 0);
    expect_field(call(server, stdio, MCP_START, args), "code", "denied");
    arm(&f);
    expect_list(server, stdio, 3);
    expect_list(server, http, 3);
    for (MdMcpProvenance p = MD_MCP_LOOPBACK; p <= MD_MCP_STATIC_NPUB; ++p) {
        MdMcpCaller legacy = http;
        legacy.provenance = p;
        legacy.caps = MD_MCP_CALLER_ALL_CAPS;
        expect_list(server, legacy, 0);
        expect_field(call(server, legacy, MCP_START, args), "code", "denied");
    }
    MdMcpCaller not_agent = http;
    not_agent.caps = 0;
    expect_field(call(server, not_agent, MCP_START, args), "code", "denied");
    expect_field(call(server, stdio, MCP_START, "{\"duration_ms\":100.5}"), "code", "invalid_args");
    expect_field(call(server, stdio, MCP_START, "{\"duration_ms\":99}"), "code", "invalid_args");
    expect_field(call(server, stdio, MCP_START, "{\"duration_ms\":10001}"), "code", "invalid_args");
    expect_field(call(server, stdio, MCP_START, "{\"duration_ms\":100,\"format\":\"mp3\"}"), "code", "invalid_args");
    expect_field(call(server, stdio, MCP_START, "{\"duration_ms\":100,\"source\":\"other\"}"), "code", "invalid_args");

    char handle[33], get[64], cancel[96];
    float silence[960] = {0};
    HostAudioPcm pcm = mono(silence, 960, f.ns);
    mcp_start(server, stdio, args, handle);
    host_audio_test_wait_record(f.audio);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    expect_field(call(server, stdio, MCP_GET, get), "state", "pending");
    expect_field(call(server, http, MCP_GET, get), "code", "not_found");
    feed(&f, &pcm, 6);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    expect_clip(call(server, stdio, MCP_GET, get), true, 120, f.ns);

    mcp_start(server, http, "{\"duration_ms\":100,\"format\":\"ogg-opus\"}", handle);
    host_audio_test_wait_record(f.audio);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    uint64_t ns = pcm.capture_ns;
    feed(&f, &pcm, 5);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    expect_clip(call(server, http, MCP_GET, get), false, 100, ns);

    mcp_start(server, stdio, args, handle);
    host_audio_test_wait_record(f.audio);
    snprintf(cancel, sizeof(cancel), "{\"feature\":\"audio-record\",\"handle\":\"%s\"}", handle);
    expect_field(call(server, http, MCP_CANCEL, cancel), "code", "not_found");
    expect_field(call(server, stdio, MCP_CANCEL, cancel), "state", "closed");
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(!host_audio_demand(f.audio, f.gen) && !push(&f, &pcm));

    /* Stall the finished PCM clip before host publication; revoke while the
     * handle is still pending and make the old worker complete after re-grant. */
    ContextGate gate;
    context_gate_init(&gate);
    atomic_store(&publish_gate, &gate);
    mcp_start(server, http, args, handle);
    host_audio_test_wait_record(f.audio);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    feed(&f, &pcm, 5);
    MD_CHECK(push(&f, &pcm));
    context_gate_wait(&gate, 1);
    atomic_store(&live, 0);
    md_mcp_context_project(runtime, live_grant, &live);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(!host_audio_demand(f.audio, f.gen));
    expect_field(call(server, http, MCP_GET, get), "code", "denied");
    atomic_store(&live, RECORD);
    md_mcp_context_project(runtime, live_grant, &live);
    context_gate_release(&gate);
    host_audio_test_drain(f.audio);
    atomic_store(&publish_gate, NULL);
    context_gate_destroy(&gate);
    expect_field(call(server, http, MCP_GET, get), "code", "not_found");

    mcp_start(server, stdio, args, handle);
    host_audio_test_wait_record(f.audio);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    atomic_store(&now, 3100);
    expect_field(call(server, stdio, MCP_GET, get), "state", "pending");
    atomic_store(&now, 3101);
    expect_field(call(server, stdio, MCP_GET, get), "code", "timeout");
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(!host_audio_demand(f.audio, f.gen));

    /* Delay the worker past its deadline after the first lease check, without
     * a Get call to process expiration before the worker attempts admission. */
    context_gate_init(&gate);
    atomic_store(&begin_gate, &gate);
    unsigned starts = host_audio_test_record_starts(f.audio);
    mcp_start(server, stdio, args, handle);
    context_gate_wait(&gate, 1);
    atomic_store(&now, 5202);
    context_gate_release(&gate);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    atomic_store(&begin_gate, NULL);
    context_gate_destroy(&gate);
    MD_CHECK(host_audio_test_record_starts(f.audio) == starts);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    expect_field(call(server, stdio, MCP_GET, get), "code", "timeout");

    /* The adapter already owns the bytes, but source revocation still fences
     * its MCP result and invalidates older ready handles for this generation. */
    context_gate_init(&gate);
    atomic_store(&collect_gate, &gate);
    mcp_start(server, http, args, handle);
    host_audio_test_wait_record(f.audio);
    feed(&f, &pcm, 6);
    context_gate_wait(&gate, 1);
    host_audio_source_lost(f.audio, f.gen);
    expect_list(server, http, 0);
    context_gate_release(&gate);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    atomic_store(&collect_gate, NULL);
    context_gate_destroy(&gate);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    expect_field(call(server, http, MCP_GET, get), "code", "denied");
    host_services_fence(&f.services);
    host_services_invalidate(&f.services);
    md_mcp_context_stop(runtime);
    host_services_wake(&f.services);
    host_services_stop(&f.services);
    md_mcp_server_destroy(server);
    host_services_destroy(&f.services);
}

static cJSON *audio_status(MdHostAccess *access) {
    cJSON *snapshot = cJSON_CreateObject();
    access->feature_snapshot(access->feature_data, snapshot);
    cJSON *row;
    cJSON_ArrayForEach(row, cJSON_GetObjectItemCaseSensitive(snapshot, "feature_status")) {
        if (context_meta_is(row, "feature", "audio-record")) {
            cJSON *copy = cJSON_Duplicate(row, true);
            cJSON_Delete(snapshot);
            if (!copy) abort();
            return copy;
        }
    }
    abort();
}

/* The single listed audio-record operation's owner fields (else NULL). */
static const cJSON *audio_op(const cJSON *row) {
    const cJSON *ops = cJSON_GetObjectItemCaseSensitive(row, "operations");
    MD_CHECK(cJSON_GetArraySize(ops) == 1 && context_meta_is(row, "state", "active"));
    return cJSON_GetArrayItem(ops, 0);
}

static int audio_ops(MdHostAccess *access) {
    cJSON *row = audio_status(access);
    int n = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(row, "operations"));
    cJSON_Delete(row);
    return n;
}

static void test_local_stop(void) {
    Fixture f = {0};
    setup_unarmed(&f);
    MdHostAccess access;
    if (md_host_access_init(&access)) abort();
    host_services_bind_status(&f.services, &access);
    cJSON *row = audio_status(&access);
    MD_CHECK(context_meta_is(row, "state", "disabled"));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(row, "armed")));
    cJSON_Delete(row);
    arm(&f);
    row = audio_status(&access);
    MD_CHECK(context_meta_is(row, "state", "ready"));
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(row, "armed")));
    cJSON_Delete(row);

    static const MdMcpHostProviders providers = { .ready = ready, .commit_ready = ready,
                                                  .operation = host_services_mcp_operation };
    atomic_int_fast64_t now = 1000;
    atomic_uint live = RECORD;
    const MdMcpContextConfig context = { .enabled = RECORD, .stdio = RECORD, .providers = &providers,
        .provider_context = &f.services, .live_features = live_grant, .live_data = &live,
        .now_ms = mcp_clock, .clock_data = &now };
    MdMcpServer *server = md_mcp_server_create(&(MdMcpServerConfig){
        .contextual = &context, .write_fn = context_fixture_discard });
    if (!server || host_mcp_audio_register(server, &f.services) ||
        md_mcp_register_media_cancel(server, RECORD | MD_FEATURE_SCREENSHOT)) abort();
    md_test_mcp_handshake(server);
    MdMcpContext *runtime = md_mcp_server_context(server);
    host_services_set_mcp(&f.services, runtime);
    MdMcpCaller stdio = { .provenance = MD_MCP_STDIO, .caps = MD_CAP_AGENT, .connection = 10 };
    const char args[] = "{\"duration_ms\":100}";
    char handle[33], get[64];
    mcp_start(server, stdio, args, handle);
    host_audio_test_wait_record(f.audio);
    char wrong_feature[96];
    snprintf(wrong_feature, sizeof(wrong_feature), "{\"feature\":\"screenshot\",\"handle\":\"%s\"}", handle);
    expect_field(call(server, stdio, MCP_CANCEL, wrong_feature), "code", "denied");
    row = audio_status(&access);
    MD_CHECK(context_meta_is(row, "state", "active"));
    const cJSON *ops = cJSON_GetObjectItemCaseSensitive(row, "operations");
    MD_CHECK(cJSON_GetArraySize(ops) == 1);
    const cJSON *op = cJSON_GetArrayItem(ops, 0);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(op, "operation_id"));
    if (!id) abort();
    uint64_t serial = strtoull(id, NULL, 10);
    MD_CHECK(serial && context_meta_is(op, "transport", "stdio") && context_meta_is(op, "direction", "outbound"));
    /* Owner: the authenticated stdio connection instance, never a pubkey. */
    MD_CHECK(context_meta_is(op, "owner_class", "local") && context_meta_is(op, "owner_connection", "10") &&
             !cJSON_GetObjectItemCaseSensitive(op, "owner_pubkey"));
    cJSON_Delete(row);
    MD_CHECK(!access.feature_stop(access.feature_data, RECORD, serial));
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    expect_field(call(server, stdio, MCP_GET, get), "code", "not_found");
    row = audio_status(&access);
    MD_CHECK(context_meta_is(row, "state", "ready"));
    MD_CHECK(!cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(row, "operations")));
    cJSON_Delete(row);

    /* Every other terminal path retires the entry exactly when the lease ends. */
    float silence[960] = {0};
    HostAudioPcm pcm = mono(silence, 960, f.ns);
    mcp_start(server, stdio, args, handle);
    host_audio_test_wait_record(f.audio);
    MD_CHECK(audio_ops(&access) == 1);
    feed(&f, &pcm, 5);                              /* natural completion (100 ms) */
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(audio_ops(&access) == 0);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    expect_field(call(server, stdio, MCP_GET, get), "state", "ready");
    MD_CHECK(audio_ops(&access) == 0);

    MdMcpCaller http = { .provenance = MD_MCP_LIVE_NIP98, .caps = MD_CAP_AGENT };
    memset(http.pubkey, 'a', 64);
    mcp_start(server, http, args, handle);          /* owner cancel over MCP */
    host_audio_test_wait_record(f.audio);
    row = audio_status(&access);
    op = audio_op(row);
    const char *pubkey = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(op, "owner_pubkey"));
    MD_CHECK(context_meta_is(op, "owner_class", "live_nip98") && context_meta_is(op, "transport", "http") &&
             pubkey && !strncmp(pubkey, http.pubkey, 64) && !cJSON_GetObjectItemCaseSensitive(op, "owner_connection"));
    cJSON_Delete(row);
    char cancel[96];
    snprintf(cancel, sizeof(cancel), "{\"feature\":\"audio-record\",\"handle\":\"%s\"}", handle);
    expect_field(call(server, http, MCP_CANCEL, cancel), "state", "closed");
    MD_CHECK(audio_ops(&access) == 0);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));

    mcp_start(server, stdio, args, handle);         /* deadline (injected clock) */
    host_audio_test_wait_record(f.audio);
    MD_CHECK(audio_ops(&access) == 1);
    atomic_fetch_add(&now, 2000 + 100 + 1);
    snprintf(get, sizeof(get), "{\"handle\":\"%s\"}", handle);
    cJSON_Delete(call(server, stdio, MCP_GET, get)); /* lookup applies the deadline */
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(audio_ops(&access) == 0);
    expect_field(call(server, stdio, MCP_GET, get), "code", "timeout");

    MdMcpCaller leaving = stdio;                    /* caller disconnect */
    leaving.connection = 12;
    mcp_start(server, leaving, args, handle);
    host_audio_test_wait_record(f.audio);
    MD_CHECK(audio_ops(&access) == 1);
    leaving.context = runtime;
    md_mcp_caller_disconnect(&leaving);
    MD_CHECK(audio_ops(&access) == 0);
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));

    mcp_start(server, stdio, args, handle);
    host_audio_test_wait_record(f.audio);
    MD_CHECK(!access.feature_stop(access.feature_data, RECORD, 0));
    MD_CHECK(md_mcp_context_wait_idle(runtime, md_now_ms() + 3000));
    MD_CHECK(host_audio_ready(&f.services) == LIVE);
    host_services_status_arm(&f.services, RECORD);
    row = audio_status(&access);
    MD_CHECK(context_meta_is(row, "state", "disabled"));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(row, "armed")));
    MD_CHECK(!cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(row, "operations")));
    cJSON_Delete(row);
    expect_list(server, stdio, 0);
    expect_field(call(server, stdio, MCP_START, args), "code", "denied");
    MD_CHECK(!host_audio_demand(f.audio, f.gen));
    host_services_fence(&f.services);
    host_services_invalidate(&f.services);
    md_mcp_context_stop(runtime);
    host_services_stop(&f.services);
    host_services_set_mcp(&f.services, NULL);
    md_mcp_server_destroy(server);
    host_services_destroy(&f.services);
    md_host_access_destroy(&access);
}

typedef struct { unsigned notifications, destroys; } SourceEvents;

static void notify_source(void *p) { ++((SourceEvents *)p)->notifications; }
static void destroy_source(void *p) { ++((SourceEvents *)p)->destroys; }

static void test_independent_source(void) {
    HostServices services;
    if (!host_services_init(&services, &policy)) abort();
    SourceEvents events = {0};
    uint64_t gen, id;
    HostAudio *audio = host_audio_arm_independent(&services, &gen, notify_source, destroy_source, &events);
    if (!audio) abort();
    MD_CHECK(!services.capture && host_audio_ready(&services) == (LIVE | RECORD));
    MD_CHECK(!host_audio_arm_independent(&services, &gen, notify_source, destroy_source, &events));
    HostOperationOwner owner = { .kind = HOST_OWNER_STDIO, .generation = atomic_load(&services.generation),
                                 .id.stdio_connection = 1 };
    MD_CHECK(!host_audio_demand(audio, gen));
    MD_CHECK(host_audio_record_begin(audio, &owner, RECORD, HOST_AUDIO_WAV, 100, &id) == HOST_AUDIO_OK);
    MD_CHECK(host_audio_demand(audio, gen) == RECORD && events.notifications == 1);
    host_audio_cancel(audio, &owner, id);
    MD_CHECK(!host_audio_demand(audio, gen) && events.notifications == 2);
    MD_CHECK(host_audio_record_begin(audio, &owner, RECORD, HOST_AUDIO_WAV, 100, &id) == HOST_AUDIO_OK);
    host_audio_source_lost(audio, gen);
    MD_CHECK(!host_audio_ready(&services) && !host_audio_demand(audio, gen));
    HostAudioClip clip = {0};
    MD_CHECK(host_audio_record_take(audio, &owner, RECORD, id, &clip) == HOST_AUDIO_INTERRUPTED);
    MD_CHECK(!clip.bytes);
    host_services_stop(&services);
    MD_CHECK(events.destroys == 1);
    host_services_destroy(&services);
    MD_CHECK(events.destroys == 1);
}

#ifdef __APPLE__
/* SCK audio serves live viewer audio and clips alike: a live-only policy
 * still gets the source (or reports that TCC needs interaction). */
static void test_prepare_sck(void) {
    const uint32_t masks[] = { LIVE, RECORD, LIVE | RECORD };
    for (size_t i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i) {
        MdCapabilityPolicy p = { .enabled = masks[i], .audio_source = "system" };
        HostServices s;
        if (!host_services_init(&s, &p)) abort();
        MdSckAudioSource source = {0};
        if (host_audio_prepare_sck(&s, &source)) {
            MD_CHECK(source.data == s.audio.instance && source.watch && source.demand &&
                     source.pcm && source.lost);
        } else {
            for (unsigned bit = 0; bit < MD_FEATURE_COUNT; ++bit)
                MD_CHECK(s.status[bit] == ((masks[i] & (1u << bit)) ?
                    HOST_FEATURE_NEEDS_INTERACTION : HOST_FEATURE_DISABLED));
        }
        host_services_destroy(&s);
    }
    MdCapabilityPolicy endpoint = { .enabled = LIVE | RECORD, .audio_source = "fixture:endpoint" };
    HostServices s;
    if (!host_services_init(&s, &endpoint)) abort();
    MdSckAudioSource source = {0};
    MD_CHECK(!host_audio_prepare_sck(&s, &source) && !source.data);
    MD_CHECK(s.status[1] == HOST_FEATURE_DISABLED && s.status[2] == HOST_FEATURE_DISABLED);
    host_services_destroy(&s);
}
#endif

#ifdef MD_HAVE_AUDIO_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <errno.h>
#include <time.h>

/* Live capture against a private PipeWire daemon and session manager started
 * by tests/pipewire_live.py. The test owns the null sink and a 1 kHz tone
 * player, and observes the backend's capture node through the registry. */
#define RIG_SINK "metadesk-test-sink"
#define RIG_DEADLINE_NS INT64_C(20000000000)

typedef struct {
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_hook, registry_hook, sink_hook, play_hook;
    struct pw_proxy *sink;
    struct pw_stream *play;
    enum pw_stream_state play_state;
    uint32_t sink_id, capture_id;
    unsigned phase, capture_links, capture_opened, capture_closed;
    int sync, synced;
    bool failed;
} Rig;

static void rig_signal(Rig *r) { pw_thread_loop_signal(r->loop, false); }

static void rig_done(void *data, uint32_t id, int seq) {
    Rig *r = data;
    if (id == PW_ID_CORE && seq == r->sync) { r->synced = seq; rig_signal(r); }
}

/* Removing the sink errors out the tone stream; its late updates then name a
 * resource the daemon already freed (-ENOENT). Anything else is fatal. */
static void rig_error(void *data, uint32_t id, int seq, int res, const char *message) {
    (void)seq;
    Rig *r = data;
    if (res == -ENOENT) return;
    fprintf(stderr, "PipeWire rig error on %u: %d %s\n", id, res, message ? message : "");
    if (id == PW_ID_CORE) { r->failed = true; rig_signal(r); }
}

static const struct pw_core_events rig_core_events = {
    PW_VERSION_CORE_EVENTS, .done = rig_done, .error = rig_error,
};

static uint32_t dict_id(const struct spa_dict *props, const char *key) {
    const char *value = spa_dict_lookup(props, key);
    return value ? (uint32_t)strtoul(value, NULL, 10) : SPA_ID_INVALID;
}

static void rig_global(void *data, uint32_t id, uint32_t perms, const char *type,
                       uint32_t version, const struct spa_dict *props) {
    (void)perms;
    (void)version;
    Rig *r = data;
    if (!props) return;
    const char *klass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    /* The private graph has one capture stream: the backend's sink monitor. */
    if (!strcmp(type, PW_TYPE_INTERFACE_Node) && klass && !strcmp(klass, "Stream/Input/Audio")) {
        r->capture_id = id;
        r->capture_links = 0;
        ++r->capture_opened;
        rig_signal(r);
    } else if (!strcmp(type, PW_TYPE_INTERFACE_Link) && r->capture_id != SPA_ID_INVALID &&
               dict_id(props, PW_KEY_LINK_INPUT_NODE) == r->capture_id) {
        /* Never a microphone or any other node: only the selected sink. */
        if (dict_id(props, PW_KEY_LINK_OUTPUT_NODE) == r->sink_id) ++r->capture_links;
        else r->failed = true;
        rig_signal(r);
    }
}

static void rig_global_remove(void *data, uint32_t id) {
    Rig *r = data;
    if (id == r->capture_id) {
        r->capture_id = SPA_ID_INVALID;
        r->capture_links = 0;
        ++r->capture_closed;
    }
    if (id == r->sink_id) r->sink_id = SPA_ID_INVALID;
    rig_signal(r);
}

static const struct pw_registry_events rig_registry_events = {
    PW_VERSION_REGISTRY_EVENTS, .global = rig_global, .global_remove = rig_global_remove,
};

static void rig_sink_bound(void *data, uint32_t global_id) {
    Rig *r = data;
    r->sink_id = global_id;
    rig_signal(r);
}

static const struct pw_proxy_events rig_sink_events = {
    PW_VERSION_PROXY_EVENTS, .bound = rig_sink_bound,
};

static void rig_play_state(void *data, enum pw_stream_state old, enum pw_stream_state state,
                           const char *error) {
    (void)old;
    (void)error;
    Rig *r = data;
    r->play_state = state;
    rig_signal(r);
}

static void rig_play_process(void *data) {
    Rig *r = data;
    struct pw_buffer *b = pw_stream_dequeue_buffer(r->play);
    if (!b) return;
    struct spa_data *d = &b->buffer->datas[0];
    if (d->data) {
        uint32_t frames = d->maxsize / (2 * sizeof(float));
        if (b->requested && b->requested < frames) frames = (uint32_t)b->requested;
        float *out = d->data;
        for (uint32_t i = 0; i < frames; ++i) {
            out[2 * i] = out[2 * i + 1] = 0.25f * sinf(6.28318530718f * (float)r->phase / 48.0f);
            r->phase = (r->phase + 1) % 48;
        }
        d->chunk->offset = 0;
        d->chunk->stride = 2 * sizeof(float);
        d->chunk->size = frames * 2 * sizeof(float);
    }
    pw_stream_queue_buffer(r->play, b);
}

static const struct pw_stream_events rig_play_events = {
    PW_VERSION_STREAM_EVENTS, .state_changed = rig_play_state, .process = rig_play_process,
};

typedef bool (*RigCondition)(const Rig *, unsigned);
static bool rig_wait(Rig *r, RigCondition cond, unsigned arg) {
    struct timespec deadline;
    pw_thread_loop_get_time(r->loop, &deadline, RIG_DEADLINE_NS);
    while (!r->failed && !cond(r, arg))
        if (pw_thread_loop_timed_wait_full(r->loop, &deadline) < 0) break;
    return !r->failed && cond(r, arg);
}

static bool sink_bound(const Rig *r, unsigned arg) { (void)arg; return r->sink_id != SPA_ID_INVALID; }
static bool sink_gone(const Rig *r, unsigned arg) { (void)arg; return r->sink_id == SPA_ID_INVALID; }
static bool playing(const Rig *r, unsigned arg) { (void)arg; return r->play_state == PW_STREAM_STATE_STREAMING; }
static bool synced(const Rig *r, unsigned arg) { (void)arg; return r->synced == r->sync; }
static bool capture_linked(const Rig *r, unsigned arg) {
    (void)arg;
    return r->capture_id != SPA_ID_INVALID && r->capture_links;
}
static bool capture_closed(const Rig *r, unsigned count) {
    return r->capture_id == SPA_ID_INVALID && r->capture_closed >= count;
}

/* Flush registry events the daemon has already queued for this client. */
static bool rig_sync(Rig *r) {
    r->sync = pw_core_sync(r->core, PW_ID_CORE, r->sync);
    return r->sync >= 0 && rig_wait(r, synced, 0);
}

static bool rig_add_sink(Rig *r) {
    struct pw_properties *props = pw_properties_new(
        "factory.name", "support.null-audio-sink", PW_KEY_NODE_NAME, RIG_SINK,
        PW_KEY_MEDIA_CLASS, "Audio/Sink", "audio.position", "FL,FR", "audio.channels", "2",
        "audio.rate", "48000", "object.linger", "false", "monitor.channel-volumes", "true", NULL);
    if (!props) return false;
    r->sink_id = SPA_ID_INVALID;
    r->sink = pw_core_create_object(r->core, "adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE,
                                    &props->dict, 0);
    pw_properties_free(props);
    if (!r->sink) return false;
    pw_proxy_add_listener(r->sink, &r->sink_hook, &rig_sink_events, r);
    return rig_wait(r, sink_bound, 0) && rig_sync(r);
}

/* object.linger=false: destroying the owning proxy removes the node. */
static bool rig_remove_sink(Rig *r) {
    spa_hook_remove(&r->sink_hook);
    pw_proxy_destroy(r->sink);
    r->sink = NULL;
    return rig_wait(r, sink_gone, 0);
}

static bool rig_play(Rig *r) {
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_TARGET_OBJECT, RIG_SINK, "node.dont-reconnect", "true", NULL);
    if (!props) return false;
    r->play = pw_stream_new(r->core, "metadesk test tone", props);
    if (!r->play) return false;
    r->play_state = PW_STREAM_STATE_UNCONNECTED;
    pw_stream_add_listener(r->play, &r->play_hook, &rig_play_events, r);
    uint8_t pod[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
    const struct spa_pod *format = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat,
        &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32, .rate = HOST_AUDIO_RATE, .channels = 2,
                                .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }));
    return pw_stream_connect(r->play, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                             PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, &format, 1) >= 0 &&
           rig_wait(r, playing, 0);
}

static void rig_stop_play(Rig *r) {
    if (!r->play) return;
    spa_hook_remove(&r->play_hook);
    pw_stream_destroy(r->play);
    r->play = NULL;
}

static bool rig_open(Rig *r) {
    *r = (Rig){ .sink_id = SPA_ID_INVALID, .capture_id = SPA_ID_INVALID };
    r->loop = pw_thread_loop_new("md-test-rig", NULL);
    if (!r->loop) return false;
    r->context = pw_context_new(pw_thread_loop_get_loop(r->loop), NULL, 0);
    if (!r->context) return false;
    pw_thread_loop_lock(r->loop);
    r->core = pw_context_connect(r->context, NULL, 0);
    bool ok = r->core && pw_thread_loop_start(r->loop) == 0;
    if (ok) {
        pw_core_add_listener(r->core, &r->core_hook, &rig_core_events, r);
        r->registry = pw_core_get_registry(r->core, PW_VERSION_REGISTRY, 0);
        ok = r->registry != NULL;
        if (ok) pw_registry_add_listener(r->registry, &r->registry_hook, &rig_registry_events, r);
    }
    pw_thread_loop_unlock(r->loop);
    return ok;
}

static void rig_close(Rig *r) {
    if (r->loop) pw_thread_loop_stop(r->loop);
    rig_stop_play(r);
    if (r->sink) pw_proxy_destroy(r->sink);
    if (r->registry) pw_proxy_destroy((struct pw_proxy *)r->registry);
    if (r->core) pw_core_disconnect(r->core);
    if (r->context) pw_context_destroy(r->context);
    if (r->loop) pw_thread_loop_destroy(r->loop);
}

/* Locks the rig loop around a wait; the backend runs on its own loop. */
static bool rig_locked(Rig *r, RigCondition cond, unsigned arg) {
    pw_thread_loop_lock(r->loop);
    bool ok = rig_wait(r, cond, arg);
    pw_thread_loop_unlock(r->loop);
    return ok;
}

/* The recorded clip is the 1 kHz tone: real sink-monitor audio, not silence.
 * The monitor may deliver a few ms of silence as the capture node links;
 * that is valid audio, so frequency and level are measured once voiced. */
static void check_tone(const HostAudioClip *clip, unsigned ms) {
    wav_check(clip, ms);
    const uint8_t *pcm = clip->bytes + 44;
    size_t frames = (clip->size - 44) / 4, onset = frames;
    for (size_t i = 0; i < frames && onset == frames; ++i)
        if (abs((int16_t)u16(pcm + 4 * i)) > 1600) onset = i;
    MD_CHECK(onset <= frames / 2);
    if (onset > frames / 2) return;
    double energy = 0;
    unsigned rising = 0;
    for (size_t i = onset; i < frames; ++i) {
        int left = (int16_t)u16(pcm + 4 * i), right = (int16_t)u16(pcm + 4 * i + 2);
        energy += (double)left * left;
        MD_CHECK(left == right);
        if (i > onset && (int16_t)u16(pcm + 4 * (i - 1)) < 0 && left >= 0) ++rising;
    }
    size_t voiced = frames - onset;
    double rms = sqrt(energy / (double)voiced) / 32768.0, hz = rising * 48000.0 / (double)voiced;
    MD_CHECK(rms > 0.05 && rms < 0.3);
    MD_CHECK(hz > 950 && hz < 1050);
    printf("PipeWire clip %u ms: %.1f ms leading silence, rms %.3f, %.0f Hz\n",
           ms, onset / 48.0, rms, hz);
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    OpusDecoder *decoder;
    unsigned packets, voiced;
} LiveRx;

static void live_rx(void *data, const HostAudioPacket *packet) {
    LiveRx *rx = data;
    float pcm[HOST_AUDIO_BLOCK * 2];
    int n = opus_decode_float(rx->decoder, packet->data, (opus_int32)packet->size, pcm,
                              HOST_AUDIO_BLOCK, 0);
    double energy = 0;
    for (int i = 0; i < n * 2; ++i) energy += (double)pcm[i] * pcm[i];
    pthread_mutex_lock(&rx->mu);
    ++rx->packets;
    if (n == (int)HOST_AUDIO_BLOCK && sqrt(energy / (n * 2)) > 0.01) ++rx->voiced;
    pthread_cond_broadcast(&rx->cv);
    pthread_mutex_unlock(&rx->mu);
}

static bool live_wait(LiveRx *rx, unsigned voiced) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += RIG_DEADLINE_NS / 1000000000;
    pthread_mutex_lock(&rx->mu);
    while (rx->voiced < voiced && pthread_cond_timedwait(&rx->cv, &rx->mu, &deadline) == 0) {}
    bool ok = rx->voiced >= voiced;
    pthread_mutex_unlock(&rx->mu);
    return ok;
}

static HostAudioResult record_live(HostServices *s, const HostOperationOwner *owner, unsigned ms,
                                   HostAudioClip *clip, HostAudioResult expected) {
    uint64_t id;
    HostAudioResult result = host_audio_record_begin(s->audio.instance, owner, RECORD,
                                                     HOST_AUDIO_WAV, ms, &id);
    if (result == HOST_AUDIO_OK) result = host_audio_record_wait(s->audio.instance, owner, RECORD, id, clip);
    if (result != expected) fprintf(stderr, "PipeWire %u ms record: result %d, expected %d\n", ms, result, expected);
    return result;
}

static int live_pipewire_private(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR"), *guard = getenv("MD_PIPEWIRE_PRIVATE_RUNTIME");
    if (!runtime || !guard || strcmp(runtime, guard) || getenv("PIPEWIRE_REMOTE")) {
        fprintf(stderr, "refusing to touch a PipeWire graph not started by tests/pipewire_live.py\n");
        return 1;
    }
    use_native_clock = true;
    pw_init(NULL, NULL);
    Rig rig;
    if (!rig_open(&rig)) { fprintf(stderr, "cannot reach the private PipeWire daemon\n"); return 1; }
    pw_thread_loop_lock(rig.loop);
    bool ready = rig_add_sink(&rig);
    if (!ready) fprintf(stderr, "PipeWire rig: null sink was not created\n");
    else if (!(ready = rig_play(&rig)))
        fprintf(stderr, "PipeWire rig: tone stream is %s, not linked to the sink\n",
                pw_stream_state_as_string(rig.play_state));
    pw_thread_loop_unlock(rig.loop);
    MD_CHECK(ready);
    if (!ready) { rig_close(&rig); return md_test_report(); }

    static const MdCapabilityPolicy pw_policy = { .enabled = LIVE | RECORD, .audio_source = RIG_SINK };
    HostServices services;
    if (!host_services_init(&services, &pw_policy)) abort();
    MD_CHECK(host_audio_pipewire_start(&services));
    MD_CHECK(host_audio_ready(&services) == (LIVE | RECORD));
    uint64_t gen = atomic_load(&services.generation);
    HostOperationOwner agent = { .kind = HOST_OWNER_STDIO, .generation = gen, .id.stdio_connection = 1 };
    HostOperationOwner viewer = { .kind = HOST_OWNER_VIEWER, .generation = gen,
                                  .id.viewer = { .session = "session", .peer = "peer" } };
    /* Demand-driven: no capture node until a consumer exists. */
    pw_thread_loop_lock(rig.loop);
    MD_CHECK(rig_sync(&rig) && rig.capture_opened == 0);
    pw_thread_loop_unlock(rig.loop);

    /* Record a clip, then the capture node closes on zero demand. */
    HostAudioClip clip = {0};
    MD_CHECK(record_live(&services, &agent, 200, &clip, HOST_AUDIO_OK) == HOST_AUDIO_OK);
    if (clip.bytes) check_tone(&clip, 200);
    free(clip.bytes);
    MD_CHECK(rig_locked(&rig, capture_closed, 1) && rig.capture_opened == 1);

    /* Live Opus to a viewer carries the tone; cancel closes the node. */
    LiveRx rx = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
    int opus_error;
    rx.decoder = opus_decoder_create(HOST_AUDIO_RATE, 2, &opus_error);
    if (!rx.decoder) abort();
    uint64_t live_id = 0;
    MD_CHECK(host_audio_live_begin(services.audio.instance, &viewer, LIVE, 0, live_rx, &rx, &live_id) ==
             HOST_AUDIO_OK);
    MD_CHECK(live_wait(&rx, 10));
    host_audio_cancel(services.audio.instance, &viewer, live_id);
    MD_CHECK(rig_locked(&rig, capture_closed, 2) && rig.capture_opened == 2);
    printf("PipeWire live: %u packets, %u voiced\n", rx.packets, rx.voiced);

    /* Removing the sink mid-recording interrupts it and loses the source. */
    uint64_t id = 0;
    MD_CHECK(host_audio_record_begin(services.audio.instance, &agent, RECORD, HOST_AUDIO_WAV, 10000, &id) ==
             HOST_AUDIO_OK);
    pw_thread_loop_lock(rig.loop);
    MD_CHECK(rig_wait(&rig, capture_linked, 0));
    MD_CHECK(rig_remove_sink(&rig));
    MD_CHECK(rig_wait(&rig, capture_closed, 3));
    pw_thread_loop_unlock(rig.loop);
    HostAudioClip interrupted = {0};
    MD_CHECK(host_audio_record_wait(services.audio.instance, &agent, RECORD, id, &interrupted) ==
             HOST_AUDIO_INTERRUPTED);
    MD_CHECK(!interrupted.bytes);
    MD_CHECK(!host_audio_ready(&services));
    MD_CHECK(record_live(&services, &agent, 100, &clip, HOST_AUDIO_UNAVAILABLE) == HOST_AUDIO_UNAVAILABLE);
    MD_CHECK(host_audio_live_begin(services.audio.instance, &viewer, LIVE, 0, live_rx, &rx, &live_id) ==
             HOST_AUDIO_UNAVAILABLE);

    /* A replacement sink with the same name is not followed automatically. */
    pw_thread_loop_lock(rig.loop);
    rig_stop_play(&rig);
    ready = rig_add_sink(&rig) && rig_play(&rig) && rig_sync(&rig);
    MD_CHECK(ready && rig.capture_opened == 3);
    pw_thread_loop_unlock(rig.loop);
    MD_CHECK(!host_audio_ready(&services));
    MD_CHECK(record_live(&services, &agent, 100, &clip, HOST_AUDIO_UNAVAILABLE) == HOST_AUDIO_UNAVAILABLE);
    host_services_stop(&services);
    host_services_destroy(&services);

    /* Local re-arm (a host restart) selects the replacement sink. */
    if (!host_services_init(&services, &pw_policy)) abort();
    MD_CHECK(host_audio_pipewire_start(&services));
    MD_CHECK(host_audio_ready(&services) == (LIVE | RECORD));
    gen = atomic_load(&services.generation);
    agent.generation = gen;
    MD_CHECK(record_live(&services, &agent, 200, &clip, HOST_AUDIO_OK) == HOST_AUDIO_OK);
    if (clip.bytes) check_tone(&clip, 200);
    free(clip.bytes);
    clip = (HostAudioClip){0};
    MD_CHECK(rig_locked(&rig, capture_closed, 4));

    /* Host stop mid-recording closes the capture node and ends the clip. */
    MD_CHECK(host_audio_record_begin(services.audio.instance, &agent, RECORD, HOST_AUDIO_WAV, 10000, &id) ==
             HOST_AUDIO_OK);
    MD_CHECK(rig_locked(&rig, capture_linked, 0));
    host_services_fence(&services);
    host_services_invalidate(&services);
    host_services_stop(&services);
    MD_CHECK(rig_locked(&rig, capture_closed, 5));
    HostAudioResult stopped = host_audio_record_take(services.audio.instance, &agent, RECORD, id, &clip);
    MD_CHECK(stopped != HOST_AUDIO_OK && stopped != HOST_AUDIO_PENDING && !clip.bytes);
    host_services_destroy(&services);

    opus_decoder_destroy(rx.decoder);
    rig_close(&rig);
    pw_deinit();
    return md_test_report();
}
#endif

int main(int argc, char **argv) {
#ifdef MD_HAVE_AUDIO_PIPEWIRE
    if (argc == 2 && !strcmp(argv[1], "--live-pipewire-private")) return live_pipewire_private();
#else
    (void)argc;
    (void)argv;
#endif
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
    test_record_stall_does_not_block_live();
    test_interrupt();
    test_mcp_record();
    test_local_stop();
    test_independent_source();
#ifdef __APPLE__
    test_prepare_sck();
#endif
    return md_test_report();
}
