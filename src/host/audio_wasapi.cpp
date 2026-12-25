#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ks.h>
#include <ksmedia.h>
#include <wtsapi32.h>

#include "audio_wasapi.h"
#include "audio_wasapi_notice.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>

template<class T> struct Com {
    T *p = nullptr;
    ~Com() { if (p) p->Release(); }
    T *operator->() const { return p; }
};

struct Event {
    HANDLE h;
    explicit Event(bool manual = false) : h(CreateEventW(nullptr, manual, FALSE, nullptr)) {}
    ~Event() { if (h) CloseHandle(h); }
};

struct AudioWasapi {
    explicit AudioWasapi(AudioWasapiSink callbacks) : sink(callbacks) {}
    AudioWasapiSink sink;
    wchar_t endpoint[256] = {};
    Event stop{true}, wake, ready;
    HANDLE thread = nullptr;
    bool armed = false;
};

static bool mix_format(const WAVEFORMATEX &w, HostAudioFormat &f) {
    if (w.nChannels < 1 || w.nChannels > 2 ||
        w.nSamplesPerSec < 8000 || w.nSamplesPerSec > 192000) return false;
    bool fp = w.wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    bool pcm = w.wFormatTag == WAVE_FORMAT_PCM;
    if (w.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (w.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) return false;
        const auto &x = reinterpret_cast<const WAVEFORMATEXTENSIBLE &>(w);
        if (x.dwChannelMask != (w.nChannels == 1 ? SPEAKER_FRONT_CENTER :
                               SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT) ||
            x.Samples.wValidBitsPerSample != w.wBitsPerSample) return false;
        fp = x.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        pcm = x.SubFormat == KSDATAFORMAT_SUBTYPE_PCM;
    }
    unsigned bits = fp ? 32 : 16;
    if ((!fp && !pcm) || w.wBitsPerSample != bits ||
        w.nBlockAlign != w.nChannels * (bits / 8)) return false;
    f = {w.nSamplesPerSec, w.nChannels, w.nChannels == 1 ? HOST_AUDIO_MONO : HOST_AUDIO_FL_FR,
         fp ? HOST_AUDIO_F32 : HOST_AUDIO_S16, false};
    return true;
}

bool audio_wasapi_packet(AudioWasapiSink sink, HostAudioFormat f, const void *data,
                         unsigned frames, unsigned flags, uint64_t ns, bool first_packet) {
    // Some loopback drivers mark the initial stream transition as a gap.
    // Do not use that buffer as the start of a clip. Once past the boundary,
    // discontinuities are loss; timestamp errors are loss even at startup.
    if (first_packet && (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) &&
        !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) return true;
    bool silent = flags & AUDCLNT_BUFFERFLAGS_SILENT;
    if (!silent && !data && frames) return false;
    alignas(float) static const uint8_t silence[HOST_AUDIO_SOURCE_MAX_FRAMES * 2 * sizeof(float)] = {};
    const auto *bytes = static_cast<const uint8_t *>(data);
    unsigned stride = f.channels * (f.sample == HOST_AUDIO_F32 ? sizeof(float) : sizeof(int16_t));
    for (unsigned offset = 0; offset < frames;) {
        unsigned n = std::min(HOST_AUDIO_SOURCE_MAX_FRAMES, frames - offset);
        HostAudioPcm pcm{f, {silent ? silence : bytes + size_t(offset) * stride, nullptr},
                         n, ns + uint64_t(offset) * 1000000000 / f.rate,
                         !offset && !!(flags & (AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY |
                                                AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR))};
        if (!sink.push(sink.data, &pcm)) break; // no retry after rejection
        offset += n;
    }
    return true;
}

uint64_t AudioWasapiClock::stamp(uint64_t qpc_ns, unsigned frames, unsigned rate, unsigned &flags) {
    constexpr int64_t reanchor = 20000000;
    const uint64_t duration = uint64_t(frames) * 1000000000 / rate;
    bool flagged = flags & (AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY | AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR);
    int64_t error = timed ? static_cast<int64_t>(qpc_ns - next_ns) : 0;
    uint64_t ns;
    if (!timed || flagged || error > reanchor || error < -reanchor) {
        if (timed && !flagged) flags |= AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY;
        ns = qpc_ns;
    } else {
        int64_t slew = static_cast<int64_t>(duration / 10000);
        ns = next_ns + static_cast<uint64_t>(std::clamp(error, -slew, slew));
    }
    timed = true;
    next_ns = ns + duration;
    return ns;
}

struct Stream {
    Com<IAudioClient> client;
    Com<IAudioCaptureClient> capture;
    AudioWasapiClock clock;
    HostAudioFormat format{};
    bool running = false, first_packet = true;
    ~Stream() { if (running) client->Stop(); }

    HRESULT open(IMMDevice *device, HANDLE event) {
        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void **>(&client.p));
        WAVEFORMATEX *mix = nullptr;
        if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
        if (SUCCEEDED(hr) && !mix_format(*mix, format)) hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (SUCCEEDED(hr))
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr);
        CoTaskMemFree(mix);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(event);
        if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioCaptureClient),
                                                  reinterpret_cast<void **>(&capture.p));
        return hr;
    }

    HRESULT start() {
        HRESULT hr = client->Start();
        running = SUCCEEDED(hr);
        return hr;
    }

    HRESULT packet(AudioWasapiSink sink) {
        BYTE *data;
        UINT32 frames;
        DWORD flags;
        UINT64 qpc = 0;
        HRESULT hr = capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc);
        if (hr != S_OK) return hr;
        // WASAPI expresses QPC in 100 ns units; capture.c uses the same QPC epoch.
        // An unreliable timestamp is a gap, not a valid clip sample time.
        uint64_t ns = qpc * 100;
        if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) {
            LARGE_INTEGER ticks, frequency;
            QueryPerformanceCounter(&ticks);
            QueryPerformanceFrequency(&frequency);
            uint64_t t = ticks.QuadPart, hz = frequency.QuadPart;
            ns = t / hz * 1000000000 + t % hz * 1000000000 / hz;
        }
        unsigned packet_flags = flags;
        ns = clock.stamp(ns, frames, format.rate, packet_flags);
        bool valid = audio_wasapi_packet(sink, format, data, frames, packet_flags, ns, first_packet);
        if (frames) first_packet = false;
        hr = capture->ReleaseBuffer(frames);
        return valid ? hr : E_UNEXPECTED;
    }
};

static LRESULT CALLBACK lock_window(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto *cs = reinterpret_cast<CREATESTRUCTW *>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    } else if (msg == WM_WTSSESSION_CHANGE &&
               (wp == WTS_SESSION_LOCK || wp == WTS_SESSION_LOGOFF ||
                wp == WTS_CONSOLE_DISCONNECT || wp == WTS_REMOTE_DISCONNECT)) {
        SetEvent(reinterpret_cast<HANDLE>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

struct SessionNotice {
    static constexpr wchar_t class_name[] = L"Metadesk.Wasapi.Session";
    HINSTANCE instance = GetModuleHandleW(nullptr);
    ATOM type = 0;
    HWND window = nullptr;
    bool registered = false;
    ~SessionNotice() {
        if (registered) WTSUnRegisterSessionNotification(window);
        if (window) DestroyWindow(window);
        if (type) UnregisterClassW(class_name, instance);
    }
    bool open(HANDLE lost) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = lock_window;
        wc.hInstance = instance;
        wc.lpszClassName = class_name;
        type = RegisterClassW(&wc);
        if (!type) return false;
        window = CreateWindowExW(0, class_name, L"", 0, 0, 0, 0, 0,
                                 nullptr, nullptr, instance, lost);
        registered = window && WTSRegisterSessionNotification(window, NOTIFY_FOR_THIS_SESSION);
        if (!registered) return false;
        LPWSTR buffer = nullptr;
        DWORD size = 0;
        if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                         WTSSessionInfoEx, &buffer, &size)) return false;
        const auto *info = reinterpret_cast<WTSINFOEXW *>(buffer);
        bool unlocked = size >= sizeof(*info) && info->Level == 1 &&
            info->Data.WTSInfoExLevel1.SessionState == WTSActive &&
            info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
        WTSFreeMemory(buffer);
        return unlocked;
    }
};

static void pump_messages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

static HRESULT capture_loop(AudioWasapi &s, IMMDevice *device, HANDLE lost) {
    Event samples;
    if (!samples.h) return E_FAIL;
    HANDLE events[]{s.stop.h, lost, s.wake.h, samples.h};
    for (;;) {
        Stream stream;
        bool drain = false;
        for (;;) {
            pump_messages();
            if (WaitForSingleObject(s.stop.h, 0) == WAIT_OBJECT_0) return S_OK;
            if (WaitForSingleObject(lost, 0) == WAIT_OBJECT_0) return AUDCLNT_E_DEVICE_INVALIDATED;
            bool demand = s.sink.demand(s.sink.data);
            if (stream.running && !demand) break;
            if (!stream.running && demand) {
                ResetEvent(samples.h);
                HRESULT hr = stream.open(device, samples.h);
                if (FAILED(hr)) return hr;
                pump_messages();
                if (WaitForSingleObject(s.stop.h, 0) == WAIT_OBJECT_0) return S_OK;
                if (WaitForSingleObject(lost, 0) == WAIT_OBJECT_0) return AUDCLNT_E_DEVICE_INVALIDATED;
                if (!s.sink.demand(s.sink.data)) break;
                hr = stream.start();
                if (FAILED(hr)) return hr;
                continue;
            }
            if (drain && stream.running) {
                HRESULT hr = stream.packet(s.sink);
                if (FAILED(hr)) return hr;
                if (hr == S_OK) continue;
                drain = false;
            }
            DWORD result = MsgWaitForMultipleObjectsEx(4, events, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (result == WAIT_FAILED) return E_FAIL;
            drain = result == WAIT_OBJECT_0 + 3;
        }
    }
}

static HRESULT run(AudioWasapi &s) {
    Com<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator.p));
    if (FAILED(hr)) return hr;
    Com<IMMDevice> device;
    bool use_default = !s.endpoint[0] || !wcscmp(s.endpoint, L"default");
    hr = use_default ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device.p)
                     : enumerator->GetDevice(s.endpoint, &device.p);
    if (FAILED(hr)) return hr;
    Com<IMMEndpoint> endpoint;
    EDataFlow flow;
    hr = device->QueryInterface(IID_PPV_ARGS(&endpoint.p));
    if (FAILED(hr) || FAILED(endpoint->GetDataFlow(&flow)) || flow != eRender) return E_INVALIDARG;
    LPWSTR id;
    hr = device->GetId(&id);
    if (FAILED(hr)) return hr;
    Com<EndpointNotice> notice;
    notice.p = new (std::nothrow) EndpointNotice(id, use_default);
    if (!notice.p) { CoTaskMemFree(id); return E_OUTOFMEMORY; }
    if (!notice->lost) return E_FAIL;
    SessionNotice session;
    if (!session.open(notice->lost)) return E_ACCESSDENIED;
    hr = enumerator->RegisterEndpointNotificationCallback(notice.p);
    if (FAILED(hr)) return hr;
    DWORD state;
    hr = device->GetState(&state);
    if (SUCCEEDED(hr) && state != DEVICE_STATE_ACTIVE) hr = AUDCLNT_E_DEVICE_INVALIDATED;
    // Close the default-resolution/registration window without falling back.
    if (SUCCEEDED(hr) && use_default) {
        Com<IMMDevice> current;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &current.p);
        LPWSTR current_id = nullptr;
        if (SUCCEEDED(hr)) hr = current->GetId(&current_id);
        if (SUCCEEDED(hr) && !notice->matches(current_id)) hr = AUDCLNT_E_DEVICE_INVALIDATED;
        CoTaskMemFree(current_id);
    }
    pump_messages();
    if (SUCCEEDED(hr) && WaitForSingleObject(notice->lost, 0) == WAIT_OBJECT_0)
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
    if (SUCCEEDED(hr) && s.sink.arm(s.sink.data, &s)) {
        s.armed = true;
        SetEvent(s.ready.h);
        hr = capture_loop(s, device.p, notice->lost);
        if (FAILED(hr)) s.sink.lost(s.sink.data);
    }
    enumerator->UnregisterEndpointNotificationCallback(notice.p);
    return hr;
}

static DWORD WINAPI worker(void *data) {
    auto &s = *static_cast<AudioWasapi *>(data);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        hr = run(s);
        CoUninitialize();
    }
    if (FAILED(hr)) std::fprintf(stderr, "host: WASAPI loopback unavailable (0x%08lx)\n",
                                 static_cast<unsigned long>(hr));
    SetEvent(s.ready.h);
    return 0;
}

AudioWasapi *audio_wasapi_start(const char *endpoint, AudioWasapiSink sink) {
    auto *s = new (std::nothrow) AudioWasapi(sink);
    if (!s) return nullptr;
    if (s->stop.h && s->wake.h && s->ready.h &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, endpoint, -1, s->endpoint, 256)) {
        s->thread = CreateThread(nullptr, 0, worker, s, 0, nullptr);
        if (s->thread && WaitForSingleObject(s->ready.h, INFINITE) == WAIT_OBJECT_0 && s->armed)
            return s;
    }
    audio_wasapi_stop(s);
    return nullptr;
}

void audio_wasapi_wake(AudioWasapi *s) { if (s) SetEvent(s->wake.h); }

void audio_wasapi_stop(AudioWasapi *s) {
    if (!s) return;
    if (s->thread) {
        SetEvent(s->stop.h);
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    delete s;
}
