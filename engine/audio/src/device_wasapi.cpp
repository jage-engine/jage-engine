// WASAPI shared-mode output, event driven, on its own MMCSS "Pro Audio" thread; IAudioClient3's smallest engine period when offered.
#include "device_wasapi.hpp"

#include <audioclient.h>
#include <avrt.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "jage/audio/layout.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {

// One activated endpoint: rebuilt whenever the device goes away or the default changes.
struct Endpoint {
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    IAudioClock* clock = nullptr;
    UINT64 frequency = 0;
    UINT32 buffer = 0;
    std::uint64_t written = 0;
    void reset() noexcept {
        if (client != nullptr) (void)client->Stop();
        release(clock);
        release(render);
        release(client);
        release(device);
        frequency = 0;
        buffer = 0;
        written = 0;
    }
};

class WasapiDevice final : public Device {
public:
    WasapiDevice(const DeviceDesc& d, RenderFn render, void* user) : desc_(d), render_(render), user_(user) {
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~WasapiDevice() override {
        stop();
        if (ready_ != nullptr) CloseHandle(ready_);
    }

    // The client lives on the render thread from creation to release, so COM's apartment is the thread's own.
    bool open(std::string& error) {
        if (ready_ == nullptr) { error = "no event"; return false; }
        quit_.store(false);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &WasapiDevice::main, this, thread_)) { error = "no audio thread"; return false; }
        const bool signalled = WaitForSingleObject(ready_, 5000) == WAIT_OBJECT_0;
        if (!signalled || !opened_.load(std::memory_order_acquire)) {
            quit_.store(true);
            if (thread_.joinable) platform::join_thread(thread_);
            error = !signalled ? std::string("the endpoint did not answer within 5 s") : open_error_.empty() ? std::string("the endpoint did not open") : open_error_;
            return false;
        }
        return true;
    }

    bool start(std::string&) override {
        started_.store(true, std::memory_order_release);
        return true;
    }
    void stop() noexcept override {
        quit_.store(true);
        if (thread_.joinable) platform::join_thread(thread_);
    }
    DeviceInfo info() const override {
        const std::lock_guard lock(info_mutex_);
        return info_;
    }

private:
    static void main(void* self) { static_cast<WasapiDevice*>(self)->run(); }

    bool fail(const char* why, bool first) {
        if (first) open_error_ = why;
        return false;
    }

    // Activates the default endpoint. The rate and the channels stay the first endpoint's: the shared engine converts for a later one, whose
    // own layout the director opens (changed).
    bool activate(IMMDeviceEnumerator* enumerator, Endpoint& ep, HANDLE event, bool first) {
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &ep.device))) return fail("no default render endpoint", first);
        if (FAILED(ep.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ep.client)))) return fail("the endpoint gave no audio client", first);
        WAVEFORMATEX* mix = nullptr;
        if (FAILED(ep.client->GetMixFormat(&mix)) || mix == nullptr) return fail("no mix format", first);
        bool is_float = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && mix->wBitsPerSample == 32;
        DWORD mask = 0;
        if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix);
            is_float = std::memcmp(&ext->SubFormat, &kFloatSubtype, sizeof(GUID)) == 0 && mix->wBitsPerSample == 32;
            mask = ext->dwChannelMask;
        }
        if (first) {
            rate_ = mix->nSamplesPerSec;
            channels_ = mix->nChannels;
            mask_ = mask;
        }
        const bool same = mix->nChannels == channels_ && device_mask(mask, channels_) == device_mask(mask_, channels_);
        changed_.store(!first && (!same || desc_.objects), std::memory_order_release);
        const bool native = is_float && mix->nSamplesPerSec == rate_ && same;
        std::uint32_t period_frames = 0;
        HRESULT hr = E_FAIL;
        IAudioClient3* client3 = nullptr;
        if (native && SUCCEEDED(ep.client->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&client3)))) {
            UINT32 def = 0, fundamental = 0, minimum = 0, maximum = 0;
            if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix, &def, &fundamental, &minimum, &maximum)) && fundamental > 0) {
                // a whole number of fundamental periods, at least the minimum, never past the maximum
                const UINT32 wanted = std::clamp<UINT32>(desc_.period_frames, minimum, maximum);
                const UINT32 period = std::clamp<UINT32>((wanted + fundamental - 1) / fundamental * fundamental, minimum, maximum);
                hr = client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, mix, nullptr);
                if (SUCCEEDED(hr)) period_frames = period;
            }
            release(client3);
            if (FAILED(hr)) {
                // a client whose initialisation failed cannot be initialised again: a fresh one for the fallback
                release(ep.client);
                if (FAILED(ep.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ep.client)))) {
                    CoTaskMemFree(mix);
                    return fail("the endpoint gave no second audio client", first);
                }
            }
        }
        if (FAILED(hr)) {
            WAVEFORMATEXTENSIBLE want{};
            want.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            want.Format.nChannels = static_cast<WORD>(channels_);
            want.Format.nSamplesPerSec = rate_;
            want.Format.wBitsPerSample = 32;
            want.Format.nBlockAlign = static_cast<WORD>(4 * channels_);
            want.Format.nAvgBytesPerSec = want.Format.nBlockAlign * rate_;
            want.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            want.Samples.wValidBitsPerSample = 32;
            want.dwChannelMask = channels_ <= kMaxOutputChannels ? device_mask(mask_, channels_) : mask_;
            want.SubFormat = kFloatSubtype;
            const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            const REFERENCE_TIME duration = static_cast<REFERENCE_TIME>(static_cast<double>(std::max<std::uint32_t>(desc_.period_frames, 64)) * 2 * 10'000'000.0 / rate_);
            hr = ep.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, duration, 0, &want.Format, nullptr);
        }
        CoTaskMemFree(mix);
        if (FAILED(hr)) return fail("the audio client did not initialise", first);
        (void)ep.client->GetBufferSize(&ep.buffer);
        if (period_frames == 0) {
            REFERENCE_TIME def_period = 0, min_period = 0;
            (void)ep.client->GetDevicePeriod(&def_period, &min_period);
            period_frames = static_cast<std::uint32_t>(static_cast<double>(def_period) * rate_ / 10'000'000.0);
        }
        REFERENCE_TIME stream_latency = 0;
        (void)ep.client->GetStreamLatency(&stream_latency);
        if (FAILED(ep.client->SetEventHandle(event))) return fail("no event callback", first);
        if (FAILED(ep.client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&ep.render)))) return fail("no render client", first);
        (void)ep.client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(&ep.clock));
        if (ep.clock != nullptr) (void)ep.clock->GetFrequency(&ep.frequency);
        const std::lock_guard lock(info_mutex_);
        info_.backend = "wasapi";
        info_.name = "default render endpoint";
        info_.rate = rate_;
        info_.channels = channels_;
        info_.speakers = mask_;
        info_.period_frames = period_frames;
        period_ = period_frames;
        info_.buffer_frames = ep.buffer;
        info_.device_latency = static_cast<double>(stream_latency) / 10'000'000.0;
        return true;
    }

    // Silence first so the endpoint starts with a full buffer, then the stream runs.
    static bool begin(Endpoint& ep) {
        BYTE* data = nullptr;
        if (FAILED(ep.render->GetBuffer(ep.buffer, &data))) return false;
        if (FAILED(ep.render->ReleaseBuffer(ep.buffer, AUDCLNT_BUFFERFLAGS_SILENT))) return false;
        ep.written = ep.buffer;
        return SUCCEEDED(ep.client->Start());
    }

    void run() {
        platform::set_current_thread_name("jage-audio");
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task_index = 0;
        HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
        if (!platform::set_current_thread_priority(platform::ThreadPriority::TimeCritical))
            core::emit(core::Severity::Info, "audio", "the mixer thread keeps its priority: the system refused TimeCritical");
        const FlushDenormals ftz;
        IMMDeviceEnumerator* enumerator = nullptr;
        Endpoint ep;
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool ok = event != nullptr && wake != nullptr;
        if (ok && FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)))) ok = fail("no device enumerator", true);
        ok = ok && activate(enumerator, ep, event, true);
        EndpointWatch* watch = nullptr;
        std::vector<float> scratch;
        if (ok) {
            watch = new EndpointWatch(switched_, wake);
            if (FAILED(enumerator->RegisterEndpointNotificationCallback(watch))) release(watch);
            scratch.assign(static_cast<std::size_t>(std::max<std::uint32_t>(ep.buffer, 4096)) * channels_, 0.0f);
        }
        opened_.store(ok, std::memory_order_release);
        SetEvent(ready_);
        if (ok) {
            core::prepare_thread();  // a refused open leaves no ring behind
            while (!quit_.load(std::memory_order_relaxed) && !started_.load(std::memory_order_acquire)) Sleep(1);
            bool up = !quit_.load() && begin(ep);
            std::int64_t retry_at = 0;
            while (!quit_.load(std::memory_order_relaxed)) {
                if (up && switched_.exchange(false, std::memory_order_acq_rel)) {
                    ep.reset();
                    up = false;
                    retry_at = 0;
                }
                if (!up) {
                    // no endpoint: the mixer keeps time into a scratch buffer while the default endpoint is tried again
                    alive_.store(false, std::memory_order_release);
                    const std::int64_t now = platform::monotonic_ns();
                    if (now >= retry_at) {
                        switched_.store(false, std::memory_order_relaxed);
                        ep.reset();
                        if (activate(enumerator, ep, event, false) && begin(ep)) {
                            up = true;
                            alive_.store(true, std::memory_order_release);
                            continue;
                        }
                        ep.reset();
                        retry_at = now + 500'000'000;
                    }
                    const std::uint32_t frames = std::max<std::uint32_t>(64, std::min<std::uint32_t>(period_, static_cast<std::uint32_t>(scratch.size() / channels_)));
                    render_(user_, scratch.data(), frames, channels_, 0);
                    platform::sleep_ns(static_cast<std::int64_t>(static_cast<double>(frames) * 1e9 / rate_));
                    continue;
                }
                const HANDLE handles[2] = {event, wake};
                if (WaitForMultipleObjects(2, handles, FALSE, 200) != WAIT_OBJECT_0) continue;
                UINT32 padding = 0;
                if (FAILED(ep.client->GetCurrentPadding(&padding))) { up = false; continue; }  // invalidated: the next round reactivates
                if (padding == 0) xruns_.fetch_add(1, std::memory_order_relaxed);         // the endpoint played everything it had
                const UINT32 avail = ep.buffer - padding;
                if (avail == 0) continue;
                std::int64_t output = 0;
                UINT64 position = 0, qpc = 0;
                if (ep.clock != nullptr && ep.frequency != 0 && SUCCEEDED(ep.clock->GetPosition(&position, &qpc))) {
                    // the device played `position` (in its clock's units) at qpc; the new frames follow everything written before them
                    const double played = static_cast<double>(position) * rate_ / static_cast<double>(ep.frequency);
                    output = static_cast<std::int64_t>(qpc) * 100 + static_cast<std::int64_t>((static_cast<double>(ep.written) - played) * 1e9 / rate_);
                }
                BYTE* data = nullptr;
                if (FAILED(ep.render->GetBuffer(avail, &data))) { up = false; continue; }
                render_(user_, reinterpret_cast<float*>(data), avail, channels_, output);
                if (FAILED(ep.render->ReleaseBuffer(avail, 0))) { up = false; continue; }
                ep.written += avail;
            }
        }
        if (watch != nullptr) {
            (void)enumerator->UnregisterEndpointNotificationCallback(watch);
            release(watch);
        }
        ep.reset();
        release(enumerator);
        if (event != nullptr) CloseHandle(event);
        if (wake != nullptr) CloseHandle(wake);
        if (task != nullptr) AvRevertMmThreadCharacteristics(task);
        if (SUCCEEDED(co)) CoUninitialize();
    }

    DeviceDesc desc_;
    RenderFn render_;
    void* user_;
    mutable std::mutex info_mutex_;
    DeviceInfo info_;
    std::uint32_t rate_ = 48000, channels_ = 2, period_ = 0;
    DWORD mask_ = 0;  // the first endpoint's speakers
    HANDLE ready_ = nullptr;
    std::atomic<bool> opened_{false};
    std::string open_error_;
    std::atomic<bool> quit_{false}, started_{false}, switched_{false};
    platform::ThreadHandle thread_{};
};

std::unique_ptr<Device> make_wasapi(const DeviceDesc& d, RenderFn r, void* u, std::string& error) {
    if (d.objects) {
        std::string why;
        if (std::unique_ptr<Device> objects = open_wasapi_spatial(d, r, u, why)) return objects;
        if (!d.again) core::emit(core::Severity::Info, "audio", "object audio: " + why);
    }
    auto dev = std::make_unique<WasapiDevice>(d, r, u);
    if (!dev->open(error)) return nullptr;
    return dev;
}

struct Registration {
    Registration() { register_device_backend("wasapi", &make_wasapi, true); }
};
const Registration g_registration;

}  // namespace

void link_wasapi() noexcept {}

}  // namespace jage::audio
