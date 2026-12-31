// Web Audio output (manual 30, "Devices"): a pump thread renders into a ring in the module's shared memory, an AudioWorklet plays it.
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "device_callback.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/web.hpp"

extern "C" int jage_webaudio_available();
extern "C" int jage_webaudio_open(std::uint32_t rate, std::uint32_t channels, float* ring, std::uint32_t capacity, std::uint32_t* header);
extern "C" int jage_webaudio_state(int id);
extern "C" void jage_webaudio_close(int id);

namespace jage::audio {
namespace {

// header words: written frames, read frames, underruns, frames played, running, the context's rate once the worklet is up (-1 failed)
enum Word { Written, Read, Underruns, Played, Running, Ready, Words };
constexpr std::uint32_t kCapacity = 4096;  // frames in the ring, a power of two

class WebAudioOutput final : public detail::CallbackStream {
public:
    bool open(const DeviceDesc& desc, detail::CallbackDevice& callback, DeviceInfo& info, std::string& error) override {
        if (platform::web::host_info().host == platform::web::Host::Node || jage_webaudio_available() == 0) {
            error = "no Web Audio in this host (AudioContext and AudioWorkletNode are a page's)";
            return false;
        }
        callback_ = &callback;
        channels_ = desc.channels;
        rate_ = desc.rate;
        period_ = desc.period_frames == 0 ? 256 : desc.period_frames;
        ring_ = static_cast<float*>(std::calloc(static_cast<std::size_t>(kCapacity) * channels_, sizeof(float)));
        header_ = static_cast<std::atomic<std::uint32_t>*>(std::calloc(Words, sizeof(std::atomic<std::uint32_t>)));
        if (ring_ == nullptr || header_ == nullptr) { error = "no memory for the Web Audio ring"; return false; }
        id_ = jage_webaudio_open(rate_, channels_, ring_, kCapacity, reinterpret_cast<std::uint32_t*>(header_));
        if (id_ == 0) { error = "the browser refused an AudioContext at " + std::to_string(rate_) + " Hz"; return false; }
        const std::int64_t give_up = platform::monotonic_ns() + 5'000'000'000;
        std::int32_t ready = 0;
        while ((ready = static_cast<std::int32_t>(header_[Ready].load(std::memory_order_acquire))) == 0 && platform::monotonic_ns() < give_up) platform::sleep_ns(2'000'000);
        if (ready <= 0) { error = ready < 0 ? "the audio worklet did not load" : "the audio worklet did not start within 5 s"; return false; }
        info.backend = "webaudio";
        info.name = "Web Audio output";
        info.rate = static_cast<std::uint32_t>(ready);
        info.channels = channels_;
        info.frames_per_burst = 128;
        info.buffer_frames = kCapacity;
        return true;
    }

    bool start(std::string& error) override {
        quit_.store(false, std::memory_order_release);
        header_[Running].store(1, std::memory_order_release);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &WebAudioOutput::pump, this, thread_)) {
            error = "the Web Audio pump thread did not start";
            return false;
        }
        return true;
    }

    void request_stop() noexcept override {
        quit_.store(true, std::memory_order_release);
        if (header_ != nullptr) header_[Running].store(0, std::memory_order_release);
    }

    void wait_stopped() noexcept override {
        if (thread_.joinable) platform::join_thread(thread_);
    }

    void close() noexcept override {
        request_stop();
        wait_stopped();
        if (id_ != 0) jage_webaudio_close(id_);
        else {
            std::free(ring_);
            std::free(header_);
        }
        id_ = 0;
        ring_ = nullptr;
        header_ = nullptr;
    }

private:
    static void pump(void* user) {
        auto& s = *static_cast<WebAudioOutput*>(user);
        platform::set_current_thread_name("jage-webaudio");
        std::uint32_t last_underruns = 0;
        while (!s.quit_.load(std::memory_order_acquire)) {
            const std::uint32_t written = s.header_[Written].load(std::memory_order_relaxed);
            const std::uint32_t read = s.header_[Read].load(std::memory_order_acquire);
            const std::uint32_t buffered = written - read;
            const std::uint32_t room = kCapacity - buffered;
            // keep about a period and a half ahead of the worklet, so the ring adds little latency
            if (buffered >= s.period_ + s.period_ / 2 || room < 128) { platform::sleep_ns(1'000'000); continue; }
            const std::uint32_t at = written & (kCapacity - 1);
            const std::uint32_t frames = std::min({s.period_, room, kCapacity - at});
            detail::StreamTime time;
            time.now_ns = platform::monotonic_ns();
            time.estimated_output_ns = time.now_ns + static_cast<std::int64_t>(buffered) * 1'000'000'000 / s.rate_;
            const std::uint32_t underruns = s.header_[Underruns].load(std::memory_order_relaxed);
            time.xruns = static_cast<std::int32_t>(underruns);
            last_underruns = underruns;
            if (!s.callback_->data(s.ring_ + static_cast<std::size_t>(at) * s.channels_, frames, time)) break;
            s.header_[Written].store(written + frames, std::memory_order_release);
        }
        (void)last_underruns;
    }

    detail::CallbackDevice* callback_ = nullptr;
    float* ring_ = nullptr;
    std::atomic<std::uint32_t>* header_ = nullptr;
    std::uint32_t channels_ = 2, rate_ = 48000, period_ = 256;
    int id_ = 0;
    std::atomic<bool> quit_{false};
    platform::ThreadHandle thread_{};
};

std::unique_ptr<Device> make_webaudio(const DeviceDesc& desc, RenderFn render, void* user, std::string& error) {
    auto d = std::make_unique<detail::CallbackDevice>(std::make_unique<WebAudioOutput>(), desc, render, user);
    if (!d->open(error)) return nullptr;
    return d;
}

void register_webaudio_once() noexcept {
    static const bool done = [] {
        register_device_backend("webaudio", &make_webaudio, true);
        return true;
    }();
    (void)done;
}

struct Register { Register() { register_webaudio_once(); } };
const Register g_register;

}  // namespace
void link_webaudio() noexcept { register_webaudio_once(); }
}  // namespace jage::audio
