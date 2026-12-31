// Windows spatial sound (ISpatialAudioClient): the mixer's channels as the static 7.1 bed, 3D voices as dynamic objects, on one MMCSS thread.
#include "device_wasapi.hpp"

#include <avrt.h>
#include <spatialaudioclient.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <vector>

#include "jage/audio/layout.hpp"
#include "jage/audio/objects.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {
constexpr std::uint32_t kBedChannels = 8;
constexpr std::int64_t kHandOver = 1'000'000'000;  // the director's time to open the output after this one, before it goes on by itself
constexpr AudioObjectType kBed[kBedChannels] = {AudioObjectType_FrontLeft, AudioObjectType_FrontRight, AudioObjectType_FrontCenter, AudioObjectType_LowFrequency,
                                                AudioObjectType_BackLeft,  AudioObjectType_BackRight,  AudioObjectType_SideLeft,    AudioObjectType_SideRight};
constexpr AudioObjectType bed_mask() noexcept {
    std::uint32_t mask = 0;
    for (const AudioObjectType t : kBed) mask |= static_cast<std::uint32_t>(t);
    return static_cast<AudioObjectType>(mask);
}

// One activated endpoint: every object is taken at once and filled in every pass, since one without a buffer goes back to the system.
struct Endpoint {
    IMMDevice* device = nullptr;
    ISpatialAudioClient* client = nullptr;
    ISpatialAudioObjectRenderStream* stream = nullptr;
    std::array<ISpatialAudioObject*, kBedChannels> bed{};
    std::array<ISpatialAudioObject*, kMaxObjects> dynamic{};
    std::uint32_t objects = 0;
    void reset() noexcept {
        if (stream != nullptr) (void)stream->Stop();
        for (ISpatialAudioObject*& o : dynamic) release(o);
        for (ISpatialAudioObject*& o : bed) release(o);
        if (stream != nullptr) (void)stream->Reset();
        release(stream);
        release(client);
        release(device);
        objects = 0;
    }
};

class SpatialDevice final : public Device {
public:
    SpatialDevice(const DeviceDesc& d, RenderFn render, void* user) : desc_(d), render_(render), user_(user) { ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~SpatialDevice() override {
        stop();
        if (ready_ != nullptr) CloseHandle(ready_);
    }

    // The client lives on the render thread from creation to release, so COM's apartment is the thread's own.
    bool open(std::string& error) {
        if (ready_ == nullptr) { error = "no event"; return false; }
        quit_.store(false);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &SpatialDevice::main, this, thread_)) { error = "no audio thread"; return false; }
        const bool signalled = WaitForSingleObject(ready_, 5000) == WAIT_OBJECT_0;
        if (signalled && opened_.load(std::memory_order_acquire)) return true;
        quit_.store(true);
        if (thread_.joinable) platform::join_thread(thread_);
        error = !signalled ? std::string("the endpoint did not answer within 5 s") : open_error_;
        return false;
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
    ObjectRenderer* objects() noexcept override { return &renderer_; }

private:
    // Called by the mixer inside render_ below, with the pass's buffers open.
    class Renderer final : public ObjectRenderer {
    public:
        explicit Renderer(SpatialDevice& device) : d_(device) {}
        ObjectInfo info() const override { return {"windows", "the endpoint", d_.object_count_, true}; }
        std::uint32_t places() const noexcept override { return d_.places_.load(std::memory_order_acquire); }
        void render(const ObjectBlock& block, float*, std::uint32_t) noexcept override {
            const std::uint32_t frames = d_.done_ < d_.pass_ ? std::min(block.frames, d_.pass_ - d_.done_) : 0;
            for (std::uint32_t k = 0; k < block.count; ++k) {
                const std::uint32_t i = block.id[k];
                if (i >= kMaxObjects || d_.data_[i] == nullptr) continue;
                std::memcpy(d_.data_[i] + d_.done_, block.samples[k], static_cast<std::size_t>(frames) * sizeof(float));
                (void)d_.endpoint_.dynamic[i]->SetPosition(block.to[k].x, block.to[k].y, block.to[k].z);
            }
            d_.done_ += frames;
        }
    private:
        SpatialDevice& d_;
    };
    static void main(void* self) { static_cast<SpatialDevice*>(self)->run(); }

    bool fail(const char* why) {
        open_error_ = why;
        return false;
    }

    bool activate(IMMDeviceEnumerator* enumerator, HANDLE event, bool first) {
        Endpoint& ep = endpoint_;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &ep.device))) return fail("no default render endpoint");
        if (FAILED(ep.device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&ep.client)))) return fail("the endpoint has no spatial sound");
        UINT32 most = 0;
        if (FAILED(ep.client->GetMaxDynamicObjectCount(&most)) || most == 0) return fail("no spatial sound format is switched on for the endpoint");
        IAudioFormatEnumerator* formats = nullptr;
        WAVEFORMATEX* offered = nullptr;
        UINT32 count = 0;
        WAVEFORMATEXTENSIBLE format{};
        if (SUCCEEDED(ep.client->GetSupportedAudioObjectFormatEnumerator(&formats)) && SUCCEEDED(formats->GetCount(&count))) {
            for (UINT32 i = 0; i < count && format.Format.nSamplesPerSec == 0; ++i) {
                if (FAILED(formats->GetFormat(i, &offered)) || offered == nullptr) continue;
                const bool extensible = offered->wFormatTag == WAVE_FORMAT_EXTENSIBLE;
                const bool is_float = offered->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                                      (extensible && std::memcmp(&reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(offered)->SubFormat, &kFloatSubtype, sizeof(GUID)) == 0);
                if (is_float && offered->wBitsPerSample == 32 && offered->nChannels == 1 && (first || offered->nSamplesPerSec == rate_))
                    std::memcpy(&format, offered, extensible ? sizeof(WAVEFORMATEXTENSIBLE) : sizeof(WAVEFORMATEX));
            }
        }
        release(formats);
        if (format.Format.nSamplesPerSec == 0) return fail("the endpoint takes no float32 objects at the mixer's rate");
        UINT32 frames = 0;
        if (FAILED(ep.client->GetMaxFrameCount(&format.Format, &frames)) || frames == 0) return fail("the endpoint names no period");
        SpatialAudioObjectRenderStreamActivationParams params{};
        params.ObjectFormat = &format.Format;
        params.StaticObjectTypeMask = bed_mask();
        params.MinDynamicObjectCount = 0;
        // taken back by itself, the endpoint gets the bed alone: its objects stay free for the output the director opens beside this one
        params.MaxDynamicObjectCount = first ? std::min<UINT32>(most, kMaxObjects) : 0;
        params.Category = AudioCategory_GameEffects;
        params.EventHandle = event;
        params.NotifyObject = nullptr;
        PROPVARIANT activation{};
        activation.vt = VT_BLOB;
        activation.blob.cbSize = sizeof params;
        activation.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
        if (FAILED(ep.client->ActivateSpatialAudioStream(&activation, __uuidof(ISpatialAudioObjectRenderStream), reinterpret_cast<void**>(&ep.stream)))) return fail("the object stream did not open");
        for (std::uint32_t c = 0; c < kBedChannels; ++c)
            if (FAILED(ep.stream->ActivateSpatialAudioObject(kBed[c], &ep.bed[c]))) return fail("the object stream has no 7.1 bed");
        for (std::uint32_t i = 0; i < params.MaxDynamicObjectCount; ++i) {
            if (FAILED(ep.stream->ActivateSpatialAudioObject(AudioObjectType_Dynamic, &ep.dynamic[i]))) break;
            ep.objects = i + 1;
        }
        if (first && ep.objects == 0) return fail("other programs hold every object of the endpoint");
        if (first) {
            rate_ = format.Format.nSamplesPerSec;
            period_ = frames;
            object_count_ = ep.objects;
            bed_.assign(static_cast<std::size_t>(frames) * kBedChannels, 0.0f);
        } else if (frames > period_) {
            return fail("the endpoint's period is longer than the first one's");
        }
        places_.store(ep.objects, std::memory_order_release);
        const std::lock_guard lock(info_mutex_);
        info_.backend = "wasapi";
        info_.name = "default render endpoint, spatial";
        info_.rate = rate_;
        info_.channels = kBedChannels;
        info_.speakers = layout_mask(kBedChannels);
        info_.period_frames = frames;
        info_.buffer_frames = frames * 2;
        return true;
    }

    // One period: false when the stream is gone.
    bool pass() noexcept {
        Endpoint& ep = endpoint_;
        UINT32 available = 0, frames = 0;
        if (FAILED(ep.stream->BeginUpdatingAudioObjects(&available, &frames))) return false;
        frames = std::min<UINT32>(frames, period_);
        bool ok = true;
        const auto buffer = [&](ISpatialAudioObject* object) noexcept -> float* {
            BYTE* data = nullptr;
            UINT32 bytes = 0;
            if (object == nullptr || FAILED(object->GetBuffer(&data, &bytes)) || data == nullptr || bytes < frames * sizeof(float)) { ok = ok && object == nullptr; return nullptr; }
            std::memset(data, 0, bytes);
            return reinterpret_cast<float*>(data);
        };
        std::array<float*, kBedChannels> bed{};
        for (std::uint32_t c = 0; c < kBedChannels; ++c) bed[c] = buffer(ep.bed[c]);
        for (std::uint32_t i = 0; i < kMaxObjects; ++i) data_[i] = buffer(ep.dynamic[i]);
        done_ = 0;
        pass_ = frames;
        if (frames > 0) render_(user_, bed_.data(), frames, kBedChannels, 0);
        data_.fill(nullptr);
        for (std::uint32_t c = 0; c < kBedChannels; ++c)
            for (std::uint32_t f = 0; f < frames && bed[c] != nullptr; ++f) bed[c][f] = bed_[static_cast<std::size_t>(f) * kBedChannels + c];
        return SUCCEEDED(ep.stream->EndUpdatingAudioObjects()) && ok;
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
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool ok = event != nullptr && wake != nullptr;
        if (ok && FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)))) ok = fail("no device enumerator");
        ok = ok && activate(enumerator, event, true);
        EndpointWatch* watch = nullptr;
        if (ok) {
            watch = new EndpointWatch(switched_, wake);
            if (FAILED(enumerator->RegisterEndpointNotificationCallback(watch))) release(watch);
        }
        opened_.store(ok, std::memory_order_release);
        SetEvent(ready_);
        if (ok) {
            core::prepare_thread();  // a refused open leaves no ring behind
            while (!quit_.load(std::memory_order_relaxed) && !started_.load(std::memory_order_acquire)) Sleep(1);
            bool up = !quit_.load() && SUCCEEDED(endpoint_.stream->Start());
            std::int64_t retry_at = 0, leave_at = 0;
            while (!quit_.load(std::memory_order_relaxed)) {
                if (switched_.exchange(false, std::memory_order_acq_rel)) {
                    // the director opens the new endpoint as it is, with or without objects; until then this one plays on
                    changed_.store(true, std::memory_order_release);
                    leave_at = platform::monotonic_ns() + kHandOver;
                }
                if (up && leave_at != 0 && platform::monotonic_ns() >= leave_at) { up = false; retry_at = 0; }  // it did not, a recording runs for one
                if (!up) {
                    // the endpoint is gone or left: the mixer keeps time while the default one is tried again
                    leave_at = 0;
                    alive_.store(false, std::memory_order_release);
                    const std::int64_t now = platform::monotonic_ns();
                    if (now >= retry_at) {
                        changed_.store(true, std::memory_order_release);
                        endpoint_.reset();
                        if (activate(enumerator, event, false) && SUCCEEDED(endpoint_.stream->Start())) {
                            up = true;
                            alive_.store(true, std::memory_order_release);
                            continue;
                        }
                        endpoint_.reset();
                        retry_at = now + 500'000'000;
                    }
                    render_(user_, bed_.data(), period_, kBedChannels, 0);
                    platform::sleep_ns(static_cast<std::int64_t>(static_cast<double>(period_) * 1e9 / rate_));
                    continue;
                }
                const HANDLE handles[2] = {event, wake};
                if (WaitForMultipleObjects(2, handles, FALSE, 200) != WAIT_OBJECT_0) continue;
                up = pass();
                if (!up) {
                    // invalidated: its objects go back at once, for the output the director opens
                    endpoint_.reset();
                    changed_.store(true, std::memory_order_release);
                    retry_at = platform::monotonic_ns() + kHandOver;
                }
            }
        }
        if (watch != nullptr) {
            (void)enumerator->UnregisterEndpointNotificationCallback(watch);
            release(watch);
        }
        endpoint_.reset();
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
    Endpoint endpoint_;
    Renderer renderer_{*this};
    std::vector<float> bed_;
    std::array<float*, kMaxObjects> data_{};  // this pass's buffers of the dynamic objects
    std::uint32_t done_ = 0, pass_ = 0;       // its frames the mixer handed over, and all of them
    std::uint32_t rate_ = 48000, period_ = 480, object_count_ = 0;
    std::atomic<std::uint32_t> places_{0};  // the objects held now
    HANDLE ready_ = nullptr;
    std::atomic<bool> opened_{false};
    std::string open_error_;
    std::atomic<bool> quit_{false}, started_{false}, switched_{false};
    platform::ThreadHandle thread_{};
};
}  // namespace

std::unique_ptr<Device> open_wasapi_spatial(const DeviceDesc& d, RenderFn r, void* u, std::string& error) {
    auto dev = std::make_unique<SpatialDevice>(d, r, u);
    if (!dev->open(error)) return nullptr;
    return dev;
}

}  // namespace jage::audio
