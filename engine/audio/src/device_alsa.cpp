// ALSA output (PipeWire and PulseAudio serve it through their ALSA plugins); libasound is opened at run time, so building needs no headers.
#include <cstdlib>
#include <dlfcn.h>
#include "jage/audio/voice.hpp"
#include <cerrno>
#include <cstdarg>
#include <cstdio>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include "jage/audio/device.hpp"
#include "jage/audio/layout.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {

struct snd_pcm_t;
using snd_pcm_sframes_t = long;
using snd_pcm_uframes_t = unsigned long;
constexpr int kStreamPlayback = 0;
constexpr int kFormatFloatLe = 14;
constexpr int kAccessRwInterleaved = 3;
using ErrorHandler = void (*)(const char*, int, const char*, int, const char*, ...);

constinit thread_local char t_last_error[256] = {};

// libasound prints its errors to stderr unless a handler takes them
__attribute__((format(printf, 5, 6))) void keep_error(const char*, int, const char*, int, const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vsnprintf(t_last_error, sizeof t_last_error, format, args);
    va_end(args);
}

struct Alsa {
    void* lib = nullptr;
    int (*open)(snd_pcm_t**, const char*, int, int) = nullptr;
    int (*set_params)(snd_pcm_t*, int, int, unsigned, unsigned, int, unsigned) = nullptr;
    int (*get_params)(snd_pcm_t*, snd_pcm_uframes_t*, snd_pcm_uframes_t*) = nullptr;
    snd_pcm_sframes_t (*writei)(snd_pcm_t*, const void*, snd_pcm_uframes_t) = nullptr;
    int (*recover)(snd_pcm_t*, int, int) = nullptr;
    int (*delay)(snd_pcm_t*, snd_pcm_sframes_t*) = nullptr;
    int (*close)(snd_pcm_t*) = nullptr;
    int (*drop)(snd_pcm_t*) = nullptr;
    snd_pcm_sframes_t (*readi)(snd_pcm_t*, void*, snd_pcm_uframes_t) = nullptr;
    int (*start)(snd_pcm_t*) = nullptr;
    int (*hints)(int, const char*, void***) = nullptr;
    char* (*hint)(const void*, const char*) = nullptr;
    int (*free_hints)(void**) = nullptr;
    bool load() {
        lib = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) return false;
        readi = reinterpret_cast<decltype(readi)>(dlsym(lib, "snd_pcm_readi"));
        start = reinterpret_cast<decltype(start)>(dlsym(lib, "snd_pcm_start"));
        hints = reinterpret_cast<decltype(hints)>(dlsym(lib, "snd_device_name_hint"));
        hint = reinterpret_cast<decltype(hint)>(dlsym(lib, "snd_device_name_get_hint"));
        free_hints = reinterpret_cast<decltype(free_hints)>(dlsym(lib, "snd_device_name_free_hint"));
        open = reinterpret_cast<decltype(open)>(dlsym(lib, "snd_pcm_open"));
        set_params = reinterpret_cast<decltype(set_params)>(dlsym(lib, "snd_pcm_set_params"));
        get_params = reinterpret_cast<decltype(get_params)>(dlsym(lib, "snd_pcm_get_params"));
        writei = reinterpret_cast<decltype(writei)>(dlsym(lib, "snd_pcm_writei"));
        recover = reinterpret_cast<decltype(recover)>(dlsym(lib, "snd_pcm_recover"));
        delay = reinterpret_cast<decltype(delay)>(dlsym(lib, "snd_pcm_delay"));
        close = reinterpret_cast<decltype(close)>(dlsym(lib, "snd_pcm_close"));
        drop = reinterpret_cast<decltype(drop)>(dlsym(lib, "snd_pcm_drop"));
        if (auto* set_handler = reinterpret_cast<int (*)(ErrorHandler)>(dlsym(lib, "snd_lib_error_set_handler")); set_handler != nullptr) set_handler(&keep_error);
        return open != nullptr && set_params != nullptr && get_params != nullptr && writei != nullptr && recover != nullptr && delay != nullptr && close != nullptr && drop != nullptr;
    }
};

Alsa* alsa() {
    static Alsa* a = [] {
        auto* x = new Alsa();
        if (!x->load()) { delete x; return static_cast<Alsa*>(nullptr); }
        return x;
    }();
    return a;
}

// ALSA keeps the back pair before the centre and the LFE: the WAVE channel at each of its places.
constexpr std::uint8_t kAlsaOrder[kMaxOutputChannels] = {0, 1, 4, 5, 2, 3, 6, 7};
void to_alsa_order(float* data, std::uint32_t frames, std::uint32_t channels) noexcept {
    for (std::uint32_t f = 0; f < frames; ++f, data += channels) {
        float wave[kMaxOutputChannels];
        std::copy_n(data, channels, wave);
        for (std::uint32_t c = 0; c < channels; ++c) data[c] = wave[kAlsaOrder[c]];
    }
}

class AlsaDevice final : public Device {
public:
    AlsaDevice(const DeviceDesc& d, RenderFn render, void* user) : desc_(d), render_(render), user_(user) {}
    ~AlsaDevice() override {
        stop();
        if (pcm_ != nullptr) alsa()->close(pcm_);
    }
    bool open(std::string& error) {
        Alsa* a = alsa();
        if (a == nullptr) { error = "libasound.so.2 is not installed"; return false; }
        t_last_error[0] = '\0';
        if (a->open(&pcm_, "default", kStreamPlayback, 0) < 0) {
            error = "the default PCM did not open";
            if (t_last_error[0] != '\0') error += std::string(": ") + t_last_error;
            pcm_ = nullptr;
            return false;
        }
        info_.backend = "alsa";
        info_.name = "default";
        info_.rate = desc_.rate != 0 ? desc_.rate : 48000;
        info_.channels = desc_.channels != 0 ? desc_.channels : 2;
        const unsigned latency_us = static_cast<unsigned>(static_cast<double>(std::max<std::uint32_t>(desc_.period_frames, 64)) * 3 * 1e6 / info_.rate);
        const auto asked = [&] { return a->set_params(pcm_, kFormatFloatLe, kAccessRwInterleaved, info_.channels, info_.rate, 1, latency_us) >= 0; };
        const bool layout = info_.channels <= 2 || info_.channels == 4 || info_.channels == 6 || info_.channels == 8;
        if (!layout || !asked()) {
            // a card without those speakers: a pair, which the callback folds to
            info_.channels = 2;
            if (!asked()) { error = "the PCM refused float32"; return false; }
        }
        snd_pcm_uframes_t buffer = 0, period = 0;
        (void)a->get_params(pcm_, &buffer, &period);
        info_.buffer_frames = static_cast<std::uint32_t>(buffer);
        info_.period_frames = static_cast<std::uint32_t>(std::max<snd_pcm_uframes_t>(period, 32));
        buffer_.assign(static_cast<std::size_t>(info_.period_frames) * info_.channels, 0.0f);
        return true;
    }
    bool start(std::string& error) override {
        quit_.store(false);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &AlsaDevice::main, this, thread_)) { error = "no audio thread"; return false; }
        return true;
    }
    void stop() noexcept override {
        quit_.store(true);
        if (thread_.joinable) platform::join_thread(thread_);
        if (pcm_ != nullptr && alsa() != nullptr) (void)alsa()->drop(pcm_);
    }
    DeviceInfo info() const override { return info_; }

private:
    static void main(void* self) { static_cast<AlsaDevice*>(self)->run(); }
    void run() {
        platform::set_current_thread_name("jage-audio");
        if (!platform::set_current_thread_priority(platform::ThreadPriority::TimeCritical))
            core::emit(core::Severity::Info, "audio", "the mixer thread keeps its priority: the system refused TimeCritical");
        const FlushDenormals ftz;
        core::prepare_thread();
        Alsa* a = alsa();
        while (!quit_.load(std::memory_order_relaxed)) {
            snd_pcm_sframes_t queued = 0;
            std::int64_t output = 0;
            if (a->delay(pcm_, &queued) == 0) output = platform::monotonic_ns() + static_cast<std::int64_t>(static_cast<double>(queued) * 1e9 / info_.rate);
            render_(user_, buffer_.data(), info_.period_frames, info_.channels, output);
            if (info_.channels > 4) to_alsa_order(buffer_.data(), info_.period_frames, info_.channels);
            snd_pcm_uframes_t left = info_.period_frames;
            const float* p = buffer_.data();
            while (left > 0 && !quit_.load(std::memory_order_relaxed)) {
                const snd_pcm_sframes_t n = a->writei(pcm_, p, left);
                if (n < 0) {
                    if (n == -EPIPE) xruns_.fetch_add(1, std::memory_order_relaxed);
                    if (a->recover(pcm_, static_cast<int>(n), 1) < 0) {
                        // the card went: nothing renders any more, the director opens the next output
                        alive_.store(false, std::memory_order_release);
                        core::emit(core::Severity::Info, "audio", "the ALSA device is gone");
                        return;
                    }
                    continue;
                }
                left -= static_cast<snd_pcm_uframes_t>(n);
                p += static_cast<std::size_t>(n) * info_.channels;
            }
        }
    }
    DeviceDesc desc_;
    RenderFn render_;
    void* user_;
    DeviceInfo info_;
    snd_pcm_t* pcm_ = nullptr;
    std::vector<float> buffer_;
    std::atomic<bool> quit_{false};
    platform::ThreadHandle thread_{};
};

std::unique_ptr<Device> make_alsa(const DeviceDesc& d, RenderFn r, void* u, std::string& error) {
    auto dev = std::make_unique<AlsaDevice>(d, r, u);
    if (!dev->open(error)) return nullptr;
    return dev;
}

}  // namespace

// called by device_pulse.cpp, which comes before it in the choice
void register_alsa() noexcept { register_device_backend("alsa", &make_alsa, true); }

}  // namespace jage::audio

namespace jage::audio {
namespace {
namespace backend = jage::audio;
class Input final : public Microphone {
public:
    explicit Input(const std::string& id) {
        if (!api_ || !api_->readi || !api_->start) return;
        const int result = api_->open(&device_, id.empty() ? "default" : id.c_str(), 1, 1);
        if (result < 0) {
            device_ = nullptr;
            if (result == -EACCES || result == -EPERM) status_ = InputState::Denied;
            return;
        }
        if (api_->set_params(device_, backend::kFormatFloatLe, backend::kAccessRwInterleaved, 1, rate(), 1, 60000) >= 0 &&
            api_->start(device_) >= 0)
            status_ = InputState::Ready;
    }
    ~Input() override { if (device_) api_->close(device_); }
    InputState state() override { return status_; }
    std::uint32_t rate() const override { return 48000; }
    std::size_t read(std::span<float> out) override {
        if (status_ != InputState::Ready) return 0;
        const auto n = api_->readi(device_, out.data(), out.size());
        if (n > 0) return static_cast<std::size_t>(n);
        if (n < 0 && n != -EAGAIN && n != -EINTR) {
            if (api_->recover(device_, static_cast<int>(n), 1) < 0 || (n == -EPIPE && api_->start(device_) < 0))
                status_ = InputState::Unavailable;
        }
        return 0;
    }
private:
    backend::Alsa* api_ = backend::alsa();
    backend::snd_pcm_t* device_ = nullptr;
    InputState status_ = InputState::Unavailable;
};
}  // namespace

std::vector<InputDevice> microphones() {
    std::vector<InputDevice> list;
    auto* api = backend::alsa();
    void** hints = nullptr;
    if (!api || !api->hints || !api->hint || !api->free_hints || api->hints(-1, "pcm", &hints) < 0 || !hints) return list;
    for (void** device = hints; *device; ++device) {
        auto field = [&](const char* key) {
            char* value = api->hint(*device, key);
            std::string text = value ? value : "";
            std::free(value);
            return text;
        };
        const auto id = field("NAME");
        if (id.empty() || id == "null" || field("IOID") == "Output") continue;
        const auto name = field("DESC");
        list.push_back({id, name.empty() ? id : name.substr(0, name.find('\n'))});
    }
    api->free_hints(hints);
    return list;
}
std::unique_ptr<Microphone> open_microphone(const std::string& id) { return std::make_unique<Input>(id); }
}  // namespace jage::audio
