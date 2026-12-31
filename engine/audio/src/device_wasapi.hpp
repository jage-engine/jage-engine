#pragma once
// What the two Windows outputs share: the channel stream (device_wasapi.cpp) and the object stream (device_wasapi_spatial.cpp).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <atomic>
#include <memory>
#include <string>

#include "jage/audio/device.hpp"

namespace jage::audio {

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, spelled out so no GUID library is needed
constexpr GUID kFloatSubtype = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

template <typename T>
void release(T*& p) noexcept {
    if (p != nullptr) { p->Release(); p = nullptr; }
}

// Tells the render thread when the default console render endpoint changes.
class EndpointWatch final : public IMMNotificationClient {
public:
    EndpointWatch(std::atomic<bool>& changed, HANDLE wake) : changed_(changed), wake_(wake) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (out == nullptr) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            changed_.store(true, std::memory_order_release);
            SetEvent(wake_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    ~EndpointWatch() = default;
    std::atomic<bool>& changed_;
    HANDLE wake_;
    LONG refs_ = 1;
};

// The endpoint's object stream; null and the reason when the user has no spatial sound switched on or the endpoint takes no objects.
[[nodiscard]] std::unique_ptr<Device> open_wasapi_spatial(const DeviceDesc& desc, RenderFn render, void* user, std::string& error);

}  // namespace jage::audio
