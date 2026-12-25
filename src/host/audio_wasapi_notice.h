#ifndef MD_AUDIO_WASAPI_NOTICE_H
#define MD_AUDIO_WASAPI_NOTICE_H

#include <mmdeviceapi.h>
#include <atomic>
#include <cwchar>

class EndpointNotice final : public IMMNotificationClient {
    std::atomic<ULONG> refs{1};
    LPWSTR id;
    bool is_default;
public:
    HANDLE lost = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    EndpointNotice(LPWSTR endpoint, bool use_default) : id(endpoint), is_default(use_default) {}
    ~EndpointNotice() { if (lost) CloseHandle(lost); CoTaskMemFree(id); }
    bool matches(LPCWSTR other) const { return other && !wcscmp(id, other); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG count = --refs;
        if (!count) delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR next) override {
        if (is_default && flow == eRender && role == eConsole && !matches(next))
            SetEvent(lost);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR device, DWORD state) override {
        if (state != DEVICE_STATE_ACTIVE && matches(device)) SetEvent(lost);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR device) override {
        if (matches(device)) SetEvent(lost);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};

#endif
