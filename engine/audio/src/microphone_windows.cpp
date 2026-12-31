#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>
#include <wrl/client.h>
#include "capture_ring.hpp"
#include "jage/platform/thread.hpp"

#include "jage/audio/voice.hpp"

namespace jage::audio {
namespace {
using Microsoft::WRL::ComPtr;

struct Devices {
    HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> enumerator;
    Devices() {
        if (SUCCEEDED(init))
            (void)CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.GetAddressOf()));
    }
    ~Devices() {
        enumerator.Reset();
        if (SUCCEEDED(init)) CoUninitialize();
    }
};

std::string utf8(const wchar_t* text) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
    result.pop_back();
    return result;
}

class Input final : public Microphone {
public:
    explicit Input(const std::string& id) : id_(id) {
        if (!stop_ || !data_ || !jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Service, 256u << 10, &Input::run, this, thread_))
            status_.store(InputState::Unavailable);
    }
    ~Input() override {
        if (thread_.joinable) {
            SetEvent(stop_);
            jage::platform::join_thread(thread_);
        }
        if (data_) CloseHandle(data_);
        if (stop_) CloseHandle(stop_);
    }
    InputState state() override { return status_.load(); }
    std::uint32_t rate() const override { return 48000; }
    std::size_t read(std::span<float> out) override { return ring_.read(out); }

private:
    static void run(void* context) {
        auto& self = *static_cast<Input*>(context);
        jage::platform::set_current_thread_name("jage-capture");
        const HRESULT hr = self.capture();
        if (FAILED(hr)) self.status_.store(hr == E_ACCESSDENIED ? InputState::Denied : InputState::Unavailable);
    }

    HRESULT capture() {
        Devices devices;
        if (!devices.enumerator) return E_FAIL;
        ComPtr<IMMDevice> device;
        HRESULT hr;
        if (id_.empty()) {
            hr = devices.enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device);
        } else {
            const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, id_.c_str(), -1, nullptr, 0);
            if (size <= 1) return E_INVALIDARG;
            std::wstring uid(static_cast<std::size_t>(size), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, id_.c_str(), -1, uid.data(), size);
            hr = devices.enumerator->GetDevice(uid.c_str(), &device);
        }
        if (FAILED(hr)) return hr;
        const WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, 1, 48000, 192000, 4, 32, 0};
        const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> reader;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 800000, 0, &format, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(data_);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(reader.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr)) return hr;
        status_.store(InputState::Ready);
        const HANDLE events[]{stop_, data_};
        for (;;) {
            const DWORD ready = WaitForMultipleObjects(2, events, FALSE, 2000);
            if (ready == WAIT_OBJECT_0) break;
            if (ready != WAIT_OBJECT_0 + 1) { hr = E_FAIL; break; }
            for (;;) {
                UINT32 count = 0;
                DWORD packet = 0;
                BYTE* bytes = nullptr;
                hr = reader->GetBuffer(&bytes, &count, &packet, nullptr, nullptr);
                if (FAILED(hr) || hr == AUDCLNT_S_BUFFER_EMPTY) break;
                const float* samples = (packet & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : reinterpret_cast<const float*>(bytes);
                const bool taken = ring_.push(samples, count);
                hr = reader->ReleaseBuffer(taken ? count : 0);
                if (FAILED(hr) || !taken || count == 0) break;
            }
            if (FAILED(hr)) break;
        }
        (void)client->Stop();
        return hr;
    }

    std::string id_;
    HANDLE stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE data_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<InputState> status_{InputState::Pending};
    CaptureRing ring_;
    jage::platform::ThreadHandle thread_{};
};

std::vector<InputDevice> enumerate() {
    Devices devices;
    std::vector<InputDevice> list;
    ComPtr<IMMDeviceCollection> collection;
    UINT count = 0;
    if (!devices.enumerator || FAILED(devices.enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection)) ||
        FAILED(collection->GetCount(&count))) return list;
    constexpr PROPERTYKEY friendly{{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        ComPtr<IPropertyStore> store;
        LPWSTR uid = nullptr;
        if (FAILED(collection->Item(i, &device)) || FAILED(device->GetId(&uid))) continue;
        const auto id = utf8(uid);
        CoTaskMemFree(uid);
        PROPVARIANT value{};
        const bool ok = SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && SUCCEEDED(store->GetValue(friendly, &value));
        list.push_back({id, ok && value.vt == VT_LPWSTR ? utf8(value.pwszVal) : id});
        PropVariantClear(&value);
    }
    return list;
}
}  // namespace

std::vector<InputDevice> microphones() {
    std::vector<InputDevice> result;
    (void)jage::platform::run_on_thread_with_stack(256u << 10, [](void* data) {
        *static_cast<std::vector<InputDevice>*>(data) = enumerate();
    }, &result);
    return result;
}

std::unique_ptr<Microphone> open_microphone(const std::string& id) { return std::make_unique<Input>(id); }
}  // namespace jage::audio
