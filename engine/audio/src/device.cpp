// The backend registry, the real-time null device and the offline device.
#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/audio/device.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"

#if defined(_MSC_VER)
#include <float.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <xmmintrin.h>
#endif

namespace jage::audio {
#if defined(JAGE_AUDIO_REMOTE_IO)
std::unique_ptr<Device> open_mobile(const DeviceDesc&, RenderFn, void*, std::string&);
#endif
namespace {

struct Backend { std::string name; DeviceFactory factory; bool native; };
std::vector<Backend>& registry() {
    static auto* r = new std::vector<Backend>();
    return *r;
}
std::mutex& registry_mutex() {
    static auto* m = new std::mutex();
    return *m;
}

// Whole frames at `rate` per second as nanoseconds, rounded down, without overflowing 64 bits for days of audio.
std::int64_t frames_to_ns(std::uint64_t frames, std::uint32_t rate) noexcept {
    return static_cast<std::int64_t>(frames / rate) * 1'000'000'000LL + static_cast<std::int64_t>(frames % rate) * 1'000'000'000LL / rate;
}

// The longest burst the null device renders after its thread was not scheduled. Hardware does not wait for a late callback, so the frames
// owed are rendered; a pause of minutes (a debugger, a suspended process) would run the mixer flat out for as long, so the excess is given up.
constexpr std::int64_t kMaxCatchUpNs = 1'000'000'000;

// Calls the mixer at the device's rate without any output: servers with sound off, CI hosts without an endpoint.
class NullDevice final : public Device {
public:
    NullDevice(const DeviceDesc& d, RenderFn render, void* user) : render_(render), user_(user) {
        info_.backend = "null";
        info_.name = "no output";
        info_.rate = d.rate != 0 ? d.rate : 48000;
        info_.channels = d.channels != 0 ? d.channels : 2;
        info_.period_frames = std::clamp<std::uint32_t>(d.period_frames, 32, 4096);
        info_.buffer_frames = info_.period_frames;
        buffer_.assign(static_cast<std::size_t>(info_.period_frames) * info_.channels, 0.0f);
    }
    ~NullDevice() override { stop(); }
    bool start(std::string& error) override {
        quit_.store(false);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &NullDevice::main, this, thread_)) { error = "null audio device: no thread"; return false; }
        return true;
    }
    void stop() noexcept override {
        quit_.store(true);
        if (thread_.joinable) platform::join_thread(thread_);
    }
    DeviceInfo info() const override { return info_; }

private:
    static void main(void* self) { static_cast<NullDevice*>(self)->run(); }
    // The clock is the device: periods fall due at the rate whatever the thread's wake-ups do, as a hardware device consumes them. A late
    // wake renders the periods it owes back to back, one per render call; a stall past kMaxCatchUpNs gives up the excess.
    void run() {
        platform::set_current_thread_name("jage-audio");
        if (!platform::set_current_thread_priority(platform::ThreadPriority::TimeCritical))
            core::emit(core::Severity::Info, "audio", "the mixer thread keeps its priority: the system refused TimeCritical");
        const FlushDenormals ftz;
        core::prepare_thread();
        std::int64_t start = platform::monotonic_ns();
        std::uint64_t rendered = 0;  // frames handed to the mixer since `start`
        while (!quit_.load(std::memory_order_relaxed)) {
            const std::int64_t elapsed = platform::monotonic_ns() - start;
            const std::int64_t due = frames_to_ns(rendered, info_.rate);  // when the next period falls due
            if (elapsed < due) {
                platform::sleep_ns(due - elapsed);  // no spin: nothing listens to a null device's timing that closely
                continue;
            }
            if (elapsed - due > kMaxCatchUpNs) start += elapsed - due - kMaxCatchUpNs;
            render_(user_, buffer_.data(), info_.period_frames, info_.channels, start + frames_to_ns(rendered + info_.period_frames, info_.rate));
            rendered += info_.period_frames;
        }
    }
    RenderFn render_;
    void* user_;
    DeviceInfo info_;
    std::vector<float> buffer_;
    std::atomic<bool> quit_{false};
    platform::ThreadHandle thread_{};
};

// Renders only when pulled: deterministic captures and tests run the mixer in lockstep with frames.
class OfflineDevice final : public Device {
public:
    OfflineDevice(const DeviceDesc& d, RenderFn render, void* user) : render_(render), user_(user) {
        info_.backend = "offline";
        info_.name = "offline";
        info_.rate = d.rate != 0 ? d.rate : 48000;
        info_.channels = d.channels != 0 ? d.channels : 2;
        info_.period_frames = std::clamp<std::uint32_t>(d.period_frames, 32, 4096);
        buffer_.assign(static_cast<std::size_t>(info_.period_frames) * info_.channels, 0.0f);
    }
    bool start(std::string&) override { return true; }
    void stop() noexcept override {}
    DeviceInfo info() const override { return info_; }
    bool pulled() const noexcept override { return true; }
    void pull(std::uint32_t frames) noexcept override {
        const FlushDenormals ftz;
        while (frames > 0) {
            const std::uint32_t n = std::min(frames, info_.period_frames);
            render_(user_, buffer_.data(), n, info_.channels, 0);
            frames -= n;
        }
    }

private:
    RenderFn render_;
    void* user_;
    DeviceInfo info_;
    std::vector<float> buffer_;
};

std::unique_ptr<Device> make_null(const DeviceDesc& d, RenderFn r, void* u, std::string&) { return std::make_unique<NullDevice>(d, r, u); }
std::unique_ptr<Device> make_offline(const DeviceDesc& d, RenderFn r, void* u, std::string&) { return std::make_unique<OfflineDevice>(d, r, u); }

struct Builtins {
    Builtins() {
#if defined(JAGE_AUDIO_REMOTE_IO)
        register_device_backend("coreaudio", &open_mobile, true);
#endif
        register_device_backend("null", &make_null, false);
        register_device_backend("offline", &make_offline, false);
    }
};
const Builtins g_builtins;

}  // namespace

FlushDenormals::FlushDenormals() noexcept {
#if defined(_MSC_VER)
    unsigned int cur = 0;
    (void)_controlfp_s(&cur, 0, 0);
    saved_ = cur;
    (void)_controlfp_s(&cur, _DN_FLUSH, _MCW_DN);
#elif defined(__x86_64__) || defined(__i386__)
    saved_ = _mm_getcsr();
    _mm_setcsr(static_cast<unsigned int>(saved_) | 0x8040u);  // FTZ and DAZ
#elif defined(__aarch64__)
    std::uint64_t fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    saved_ = fpcr;
    fpcr |= std::uint64_t{1} << 24;  // FZ: denormal inputs and results flush to zero
    __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__arm__) && defined(__ARM_FP)
    std::uint32_t fpscr = 0;
    __asm__ __volatile__("vmrs %0, fpscr" : "=r"(fpscr));
    saved_ = fpscr;
    fpscr |= std::uint32_t{1} << 24;  // FZ: denormal inputs and results flush to zero
    __asm__ __volatile__("vmsr fpscr, %0" : : "r"(fpscr));
#endif
}

FlushDenormals::~FlushDenormals() {
#if defined(_MSC_VER)
    unsigned int cur = 0;
    (void)_controlfp_s(&cur, static_cast<unsigned int>(saved_) & _MCW_DN, _MCW_DN);
#elif defined(__x86_64__) || defined(__i386__)
    _mm_setcsr(static_cast<unsigned int>(saved_));
#elif defined(__aarch64__)
    __asm__ __volatile__("msr fpcr, %0" : : "r"(saved_));
#elif defined(__arm__) && defined(__ARM_FP)
    const std::uint32_t fpscr = static_cast<std::uint32_t>(saved_);
    __asm__ __volatile__("vmsr fpscr, %0" : : "r"(fpscr));
#endif
}

DeviceFactory register_device_backend(std::string_view name, DeviceFactory factory, bool native) noexcept {
    const std::lock_guard lock(registry_mutex());
    for (Backend& b : registry())
        if (b.name == name) { b.native = native; return std::exchange(b.factory, factory); }
    registry().push_back(Backend{std::string(name), factory, native});
    return nullptr;
}

std::vector<std::string> device_backends() {
    const std::lock_guard lock(registry_mutex());
    std::vector<std::string> out;
    for (const Backend& b : registry()) out.push_back(b.name);
    return out;
}

std::unique_ptr<Device> open_device(const DeviceDesc& desc, RenderFn render, void* user, std::string& error) {
    std::vector<Backend> candidates;
    {
        const std::lock_guard lock(registry_mutex());
        for (const Backend& b : registry())
            if (desc.backend.empty() ? b.native : b.name == desc.backend) candidates.push_back(b);
        if (desc.backend.empty() && !desc.look)
            for (const Backend& b : registry()) if (b.name == "null") candidates.push_back(b);
    }
    if (candidates.empty()) { error = desc.backend.empty() ? std::string("no native audio backend") : "no audio backend named " + desc.backend; return nullptr; }
    std::string reasons;
    for (const Backend& b : candidates) {
        std::string e;
        std::unique_ptr<Device> d = b.factory(desc, render, user, e);
        if (d != nullptr) return d;
        reasons += (reasons.empty() ? "" : "; ") + b.name + ": " + e;
    }
    error = reasons;
    return nullptr;
}

}  // namespace jage::audio
