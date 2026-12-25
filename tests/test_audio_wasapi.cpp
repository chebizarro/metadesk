#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include "audio_wasapi.h"
#include "audio_wasapi_notice.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

struct Packets {
    unsigned count = 0;
    HostAudioPcm pcm[2]{};
    uint8_t bytes[2][HOST_AUDIO_SOURCE_MAX_FRAMES * 2 * sizeof(float)]{};
    bool reject = false;
};

static bool push(void *data, const HostAudioPcm *pcm) {
    auto &p = *static_cast<Packets *>(data);
    unsigned i = p.count++;
    CHECK(i < 2);
    p.pcm[i] = *pcm;
    unsigned stride = pcm->format.channels * (pcm->format.sample == HOST_AUDIO_F32 ? 4 : 2);
    std::memcpy(p.bytes[i], pcm->planes[0], pcm->frames * stride);
    return !p.reject;
}

/* Packet QPC jitter (measured: up to 2.6 ms on the ARM64 VM) must not break
 * the half-sample timeline HostAudio enforces; drift is tracked, gaps are not. */
static void packet_clock() {
    constexpr uint64_t ms = 1000000, half_sample = 1000000000 / (2 * 48000);
    const int64_t jitter[] = {0, 2600000, -1900000, 700000, -2600000, 1300000, 0, -400000};
    AudioWasapiClock clock;
    uint64_t base = 5000 * ms, previous = 0;
    for (unsigned k = 0; k < 64; ++k) {
        unsigned flags = 0;
        uint64_t ns = clock.stamp(base + k * 10 * ms + jitter[k % 8], 480, 48000, flags);
        CHECK(!flags);
        if (k) {
            uint64_t step = ns - previous;
            CHECK((step > 10 * ms ? step - 10 * ms : 10 * ms - step) <= half_sample);
        }
        previous = ns;
    }
    // A 50 ppm device clock over ten minutes stays continuous and tracked.
    clock = {};
    for (unsigned k = 0; k < 60000; ++k) {
        unsigned flags = 0;
        uint64_t qpc = base + k * 10 * ms + k * 500;
        uint64_t ns = clock.stamp(qpc, 480, 48000, flags);
        CHECK(!flags);
        if (k == 59999) CHECK((ns > qpc ? ns - qpc : qpc - ns) < ms);
    }
    // An unflagged jump past 20 ms becomes a gap; a flagged one re-anchors as is.
    clock = {};
    unsigned flags = 0;
    clock.stamp(base, 480, 48000, flags);
    uint64_t ns = clock.stamp(base + 41 * ms, 480, 48000, flags);
    CHECK(ns == base + 41 * ms && flags == AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY);
    flags = AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR;
    ns = clock.stamp(base + 52 * ms, 480, 48000, flags);
    CHECK(ns == base + 52 * ms && flags == AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR);
    flags = 0;
    CHECK(clock.stamp(base + 61 * ms, 480, 48000, flags) == base + 62 * ms - 1000 && !flags);
}

static void endpoint_notifications(bool is_default) {
    constexpr wchar_t id[] = L"selected";
    auto *copy = static_cast<wchar_t *>(CoTaskMemAlloc(sizeof(id)));
    CHECK(copy);
    std::memcpy(copy, id, sizeof(id));
    auto *notice = new EndpointNotice(copy, is_default);
    CHECK(notice->lost);
    notice->OnDeviceRemoved(L"other");
    notice->OnDeviceStateChanged(id, DEVICE_STATE_ACTIVE);
    notice->OnDefaultDeviceChanged(eCapture, eConsole, L"other");
    notice->OnDefaultDeviceChanged(eRender, eCommunications, L"other");
    notice->OnDefaultDeviceChanged(eRender, eConsole, id);
    CHECK(WaitForSingleObject(notice->lost, 0) == WAIT_TIMEOUT);
    notice->OnDefaultDeviceChanged(eRender, eConsole, L"other");
    if (!is_default) {
        CHECK(WaitForSingleObject(notice->lost, 0) == WAIT_TIMEOUT);
        notice->OnDeviceRemoved(id);
    }
    CHECK(WaitForSingleObject(notice->lost, 0) == WAIT_OBJECT_0);
    notice->OnDeviceStateChanged(id, DEVICE_STATE_ACTIVE);
    CHECK(WaitForSingleObject(notice->lost, 0) == WAIT_OBJECT_0);
    // Explicitly reset only in the fixture to exercise the separate callback.
    ResetEvent(notice->lost);
    notice->OnDeviceStateChanged(id, DEVICE_STATE_DISABLED);
    CHECK(WaitForSingleObject(notice->lost, 0) == WAIT_OBJECT_0);
    notice->Release();
}

/* Opt-in live loopback on a real render endpoint (MD_TEST_WASAPI_LIVE=1).
 * It plays an audible 1 kHz tone on that endpoint, captures it through
 * audio_wasapi_start, and qualifies render-side silent buffers, demand-driven
 * close/reopen and stop. Waits are on render/capture events; deadlines only
 * bound failures. Endpoint removal, default change and lock are disruptive
 * on a shared machine and stay with the injected-notification tests above. */
namespace live {
using Clock = std::chrono::steady_clock;
constexpr auto deadline = std::chrono::seconds(10);

template<class T> struct Com {
    T *p = nullptr;
    ~Com() { if (p) p->Release(); }
    T *operator->() const { return p; }
};

struct Tone {
    Com<IAudioClient> client;
    Com<IAudioRenderClient> render;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE thread = nullptr;
    UINT32 size = 0;
    unsigned channels = 0, rate = 0;
    bool is_float = false;
    double phase = 0;
    std::atomic<bool> silent{false};
    std::mutex mu;
    std::condition_variable cv;
    unsigned periods = 0;

    ~Tone() {
        SetEvent(stop);
        if (thread) { WaitForSingleObject(thread, INFINITE); CloseHandle(thread); }
        if (client.p) client->Stop();
        CloseHandle(event);
        CloseHandle(stop);
    }

    bool fill(UINT32 n) {
        BYTE *data;
        if (!n) return true;
        if (FAILED(render->GetBuffer(n, &data))) return false;
        if (silent) return SUCCEEDED(render->ReleaseBuffer(n, AUDCLNT_BUFFERFLAGS_SILENT));
        for (UINT32 i = 0; i < n; ++i) {
            float v = 0.1f * static_cast<float>(std::sin(phase));
            phase = std::fmod(phase + 2 * 3.14159265358979 * 1000 / rate, 2 * 3.14159265358979);
            for (unsigned c = 0; c < channels; ++c) {
                if (is_float) reinterpret_cast<float *>(data)[i * channels + c] = v;
                else reinterpret_cast<int16_t *>(data)[i * channels + c] = static_cast<int16_t>(v * 32767);
            }
        }
        return SUCCEEDED(render->ReleaseBuffer(n, 0));
    }

    static DWORD WINAPI run(void *data) {
        auto &t = *static_cast<Tone *>(data);
        HANDLE events[]{t.stop, t.event};
        while (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
            UINT32 padding;
            if (FAILED(t.client->GetCurrentPadding(&padding)) || !t.fill(t.size - padding)) break;
            std::lock_guard<std::mutex> lock(t.mu);
            ++t.periods;
            t.cv.notify_all();
        }
        return 0;
    }

    bool start(IMMDevice *device) {
        WAVEFORMATEX *mix = nullptr;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void **>(&client.p))) ||
            FAILED(client->GetMixFormat(&mix))) return false;
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mix);
        bool extensible = mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22;
        is_float = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
            (extensible && ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        bool pcm16 = mix->wBitsPerSample == 16 && (mix->wFormatTag == WAVE_FORMAT_PCM ||
            (extensible && ext->SubFormat == KSDATAFORMAT_SUBTYPE_PCM));
        channels = mix->nChannels;
        rate = mix->nSamplesPerSec;
        bool ok = (is_float ? mix->wBitsPerSample == 32 : pcm16) &&
            SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                         200000, 0, mix, nullptr));
        CoTaskMemFree(mix);
        ok = ok && SUCCEEDED(client->SetEventHandle(event)) && SUCCEEDED(client->GetBufferSize(&size)) &&
            SUCCEEDED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&render.p))) &&
            fill(size) && SUCCEEDED(client->Start());
        if (ok) thread = CreateThread(nullptr, 0, run, this, 0, nullptr);
        return ok && thread;
    }

    bool wait_periods(unsigned more) {
        std::unique_lock<std::mutex> lock(mu);
        unsigned target = periods + more;
        return cv.wait_until(lock, Clock::now() + deadline, [&] { return periods >= target; });
    }
};

struct Capture {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> want{false};
    bool armed = false, lost = false, closed = true, expect_silence = false, silence_started = false;
    uint64_t frames = 0, silent_frames = 0, nonzero_after_silence = 0, pushes_after_close = 0;
    uint64_t discontinuities = 0, next_ns = 0, max_ns_error = 0;
    unsigned rate = 0, rising = 0;
    double energy = 0;
    float previous = 0;

    void reset() {
        std::lock_guard<std::mutex> lock(mu);
        frames = silent_frames = nonzero_after_silence = discontinuities = 0;
        rising = 0;
        energy = 0;
        next_ns = max_ns_error = 0;
    }
    template<class P> bool wait(P done) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_until(lock, Clock::now() + deadline, [&] { return done(); });
    }
};

static bool arm(void *data, AudioWasapi *) {
    auto &c = *static_cast<Capture *>(data);
    std::lock_guard<std::mutex> lock(c.mu);
    c.armed = true;
    return true;
}

static bool demand(void *data) {
    auto &c = *static_cast<Capture *>(data);
    bool want = c.want;
    std::lock_guard<std::mutex> lock(c.mu);
    c.closed = !want;
    c.cv.notify_all();
    return want;
}

static float sample(const HostAudioPcm *pcm, unsigned i, unsigned channel) {
    unsigned n = i * pcm->format.channels + channel;
    return pcm->format.sample == HOST_AUDIO_F32 ? static_cast<const float *>(pcm->planes[0])[n] :
        static_cast<const int16_t *>(pcm->planes[0])[n] / 32768.0f;
}

static bool push(void *data, const HostAudioPcm *pcm) {
    auto &c = *static_cast<Capture *>(data);
    std::lock_guard<std::mutex> lock(c.mu);
    if (c.closed) ++c.pushes_after_close;
    c.rate = pcm->format.rate;
    if (pcm->discontinuity) ++c.discontinuities;
    else if (c.next_ns) {
        uint64_t error = pcm->capture_ns > c.next_ns ? pcm->capture_ns - c.next_ns : c.next_ns - pcm->capture_ns;
        if (error > c.max_ns_error) c.max_ns_error = error;
    }
    c.next_ns = pcm->capture_ns + uint64_t(pcm->frames) * 1000000000 / pcm->format.rate;
    bool all_zero = true;
    for (unsigned i = 0; i < pcm->frames; ++i) {
        float left = sample(pcm, i, 0);
        for (unsigned ch = 0; ch < pcm->format.channels; ++ch) all_zero = all_zero && sample(pcm, i, ch) == 0;
        c.energy += double(left) * left;
        if (c.previous < 0 && left >= 0) ++c.rising;
        c.previous = left;
    }
    c.frames += pcm->frames;
    if (c.expect_silence) {
        if (all_zero) c.silence_started = true;
        if (c.silence_started) {
            c.silent_frames += pcm->frames;
            if (!all_zero) c.nonzero_after_silence += pcm->frames;
        }
    }
    c.cv.notify_all();
    return true;
}

static void lost(void *data) {
    auto &c = *static_cast<Capture *>(data);
    std::lock_guard<std::mutex> lock(c.mu);
    c.lost = true;
    c.cv.notify_all();
}

static void check_tone(Capture &c, const char *phase) {
    std::lock_guard<std::mutex> lock(c.mu);
    double hz = c.frames ? double(c.rising) * c.rate / double(c.frames) : 0;
    double rms = c.frames ? std::sqrt(c.energy / double(c.frames)) : 0;
    std::printf("WASAPI live %s: %llu frames at %u Hz, tone %.0f Hz, rms %.3f, "
                "timestamp error <= %.3f ms, discontinuities %llu\n", phase,
                static_cast<unsigned long long>(c.frames), c.rate, hz, rms, c.max_ns_error / 1e6,
                static_cast<unsigned long long>(c.discontinuities));
    CHECK(hz > 950 && hz < 1050 && rms > 0.01 && !c.lost);
    CHECK(c.max_ns_error <= 1000000000ull / (2 * c.rate)); // HostAudio's half-sample rule
}

static int run_live(const char *endpoint) {
    if (!std::getenv("MD_TEST_WASAPI_LIVE")) {
        std::puts("SKIP: set MD_TEST_WASAPI_LIVE=1 to play a tone on a real render endpoint");
        return 77;
    }
    CHECK(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    int rc = 0;
    {
        Com<IMMDeviceEnumerator> enumerator;
        CHECK(SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                         IID_PPV_ARGS(&enumerator.p))));
        Com<IMMDevice> device;
        wchar_t id[256];
        bool found = !std::strcmp(endpoint, "default") ?
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device.p)) :
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, endpoint, -1, id, 256) &&
                SUCCEEDED(enumerator->GetDevice(id, &device.p));
        if (!found) {
            std::puts("SKIP: no active render endpoint");
            rc = 77;
        } else {
            Tone tone;
            CHECK(tone.start(device.p));
            Capture capture;
            AudioWasapiSink sink{&capture, arm, demand, push, lost};
            AudioWasapi *source = audio_wasapi_start(endpoint, sink);
            CHECK(source && capture.armed);

            // Armed, but no loopback stream and no PCM until there is demand.
            CHECK(tone.wait_periods(10));
            CHECK(capture.wait([&] { return capture.closed; }) && !capture.frames);

            capture.want = true;
            audio_wasapi_wake(source);
            CHECK(capture.wait([&] { return capture.frames >= capture.rate / 2 && capture.rate; }));
            capture.reset();
            CHECK(capture.wait([&] { return capture.frames >= capture.rate / 2; }));
            check_tone(capture, "tone");

            // Render-side silent buffers arrive as exact zero PCM, without gaps.
            {
                std::lock_guard<std::mutex> lock(capture.mu);
                capture.expect_silence = true;
                capture.max_ns_error = 0;
            }
            tone.silent = true;
            bool silent = capture.wait([&] { return capture.silent_frames >= capture.rate / 2; });
            {
                std::lock_guard<std::mutex> lock(capture.mu);
                std::printf("WASAPI live silence: %llu zero frames, %llu non-zero after onset, "
                            "timestamp error <= %.3f ms\n",
                            static_cast<unsigned long long>(capture.silent_frames),
                            static_cast<unsigned long long>(capture.nonzero_after_silence),
                            capture.max_ns_error / 1e6);
                CHECK(silent && !capture.nonzero_after_silence &&
                      capture.max_ns_error <= 1000000000ull / (2 * capture.rate));
                capture.expect_silence = capture.silence_started = false;
            }

            // Zero demand closes the loopback stream; nothing is pushed after.
            capture.want = false;
            audio_wasapi_wake(source);
            CHECK(capture.wait([&] { return capture.closed; }));
            tone.silent = false;
            CHECK(tone.wait_periods(25));
            {
                std::lock_guard<std::mutex> lock(capture.mu);
                CHECK(!capture.pushes_after_close);
            }

            // Demand reopens the same pinned endpoint.
            capture.reset();
            capture.want = true;
            audio_wasapi_wake(source);
            CHECK(capture.wait([&] { return capture.frames >= capture.rate / 2; }));
            capture.reset();
            CHECK(capture.wait([&] { return capture.frames >= capture.rate / 2; }));
            check_tone(capture, "reopened");

            audio_wasapi_stop(source);
            std::lock_guard<std::mutex> lock(capture.mu);
            CHECK(!capture.lost && !capture.pushes_after_close);
            std::puts("WASAPI live loopback: PASS");
        }
    }
    CoUninitialize();
    return rc;
}
} // namespace live

int main(int argc, char **argv) {
    if (argc >= 2 && !std::strcmp(argv[1], "--live")) return live::run_live(argc > 2 ? argv[2] : "default");
    Packets p;
    AudioWasapiSink sink{&p, nullptr, nullptr, push, nullptr};
    HostAudioFormat stereo{48000, 2, HOST_AUDIO_FL_FR, HOST_AUDIO_F32, false};
    constexpr unsigned split = HOST_AUDIO_SOURCE_MAX_FRAMES;
    constexpr uint64_t ns = 100000000;
    CHECK(audio_wasapi_packet(sink, stereo, nullptr, 1,
        AUDCLNT_BUFFERFLAGS_SILENT | AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, ns, true));
    CHECK(p.count == 0);
    std::memset(p.bytes, 0xaa, sizeof(p.bytes));
    CHECK(audio_wasapi_packet(sink, stereo, nullptr, split + 3,
        AUDCLNT_BUFFERFLAGS_SILENT | AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, ns));
    CHECK(p.count == 2 && p.pcm[0].frames == split && p.pcm[1].frames == 3);
    CHECK(p.pcm[0].discontinuity && !p.pcm[1].discontinuity);
    CHECK(p.pcm[0].capture_ns == ns && p.pcm[1].capture_ns == ns + uint64_t(split) * 1000000000 / 48000);
    for (auto byte : p.bytes[0]) CHECK(byte == 0);
    for (unsigned i = 0; i < sizeof(p.bytes[1]); ++i)
        CHECK(p.bytes[1][i] == (i < 3 * 2 * sizeof(float) ? 0 : 0xaa));

    p = {};
    HostAudioFormat mono{44100, 1, HOST_AUDIO_MONO, HOST_AUDIO_S16, false};
    int16_t samples[split + 1] = {};
    samples[split - 1] = -1234;
    samples[split] = 2345;
    CHECK(audio_wasapi_packet(sink, mono, samples, split + 1, AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR |
        AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, ns, true));
    CHECK(p.count == 2 && p.pcm[0].discontinuity && !p.pcm[1].discontinuity);
    CHECK(!std::memcmp(p.bytes[0], samples, split * sizeof(int16_t)));
    CHECK(!std::memcmp(p.bytes[1], samples + split, sizeof(int16_t)));

    p = {};
    p.reject = true;
    CHECK(audio_wasapi_packet(sink, mono, samples, split + 1, 0, ns));
    CHECK(p.count == 1 && !p.pcm[0].discontinuity);
    CHECK(!audio_wasapi_packet(sink, mono, nullptr, 1, 0, ns) && p.count == 1);
    packet_clock();
    endpoint_notifications(false);
    endpoint_notifications(true);
    std::puts("WASAPI injected PCM and endpoint notifications: PASS");
}
