#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>

#include "audio_wasapi.h"
#include "audio_wasapi_notice.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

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

int main() {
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
    endpoint_notifications(false);
    endpoint_notifications(true);
    std::puts("WASAPI injected PCM and endpoint notifications: PASS");
}
