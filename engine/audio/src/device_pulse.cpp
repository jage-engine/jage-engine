// PulseAudio output, which PipeWire serves too (pipewire-pulse): libpulse-simple is opened at run time, so building needs no headers.
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include "jage/audio/device.hpp"
#include "jage/audio/layout.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {

void register_alsa() noexcept;

namespace {

// simple.h, sample.h and def.h as their headers define them
struct pa_simple;
struct SampleSpec { int format; std::uint32_t rate; std::uint8_t channels; };
struct BufferAttr { std::uint32_t maxlength, tlength, prebuf, minreq, fragsize; };
struct ChannelMap { std::uint8_t channels; int map[32]; };
constexpr int kPositions[kSpeakers] = {1, 2, 3, 7, 5, 6, 8, 9, 4, 10, 11};  // pa_channel_position_t of each WAVE speaker

// Without a map the server takes more than two channels in another order than WAVE's.
ChannelMap channel_map(std::uint32_t channels) noexcept {
    ChannelMap m{static_cast<std::uint8_t>(channels), {}};
    if (channels == 1) return m;  // position 0: mono
    std::uint32_t at = 0;
    for (std::uint32_t s = 0; s < kSpeakers; ++s) if ((layout_mask(channels) & (std::uint32_t{1} << s)) != 0) m.map[at++] = kPositions[s];
    return m;
}
// introspect.h, up to what is read; mainloop.h and context.h are used through pointers alone
struct SinkInfo { const char* name; std::uint32_t index; const char* description; SampleSpec spec; ChannelMap map; };
using SinkFn = void (*)(void* context, const SinkInfo* info, int end, void* user);
constexpr int kContextReady = 4, kContextFailed = 5, kNoSpawn = 1;
constexpr std::int64_t kSinkNs = 500'000'000;  // the server's time to say what its default sink is
constexpr int kStreamPlayback = 1, kSampleFloat32Le = 5;
constexpr std::int64_t kReopenNs = 500'000'000;

struct Pulse {
    pa_simple* (*open)(const char*, const char*, int, const char*, const char*, const SampleSpec*, const ChannelMap*, const BufferAttr*, int*) = nullptr;
    void (*free)(pa_simple*) = nullptr;
    int (*write)(pa_simple*, const void*, std::size_t, int*) = nullptr;
    int (*flush)(pa_simple*, int*) = nullptr;
    std::uint64_t (*latency)(pa_simple*, int*) = nullptr;
    const char* (*error)(int) = nullptr;
    void* (*loop_new)() = nullptr;
    void* (*loop_api)(void*) = nullptr;
    int (*loop_step)(void*, int, int*) = nullptr;
    void (*loop_free)(void*) = nullptr;
    void* (*context_new)(void*, const char*) = nullptr;
    int (*context_connect)(void*, const char*, int, const void*) = nullptr;
    int (*context_state)(void*) = nullptr;
    void (*context_disconnect)(void*) = nullptr;
    void (*context_free)(void*) = nullptr;
    void* (*sink)(void*, const char*, SinkFn, void*) = nullptr;
    void (*operation_free)(void*) = nullptr;
    bool load() {
        void* simple = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
        void* common = dlopen("libpulse.so.0", RTLD_NOW | RTLD_LOCAL);
        if (simple == nullptr || common == nullptr) return false;
        open = reinterpret_cast<decltype(open)>(dlsym(simple, "pa_simple_new"));
        free = reinterpret_cast<decltype(free)>(dlsym(simple, "pa_simple_free"));
        write = reinterpret_cast<decltype(write)>(dlsym(simple, "pa_simple_write"));
        flush = reinterpret_cast<decltype(flush)>(dlsym(simple, "pa_simple_flush"));
        latency = reinterpret_cast<decltype(latency)>(dlsym(simple, "pa_simple_get_latency"));
        error = reinterpret_cast<decltype(error)>(dlsym(common, "pa_strerror"));
        loop_new = reinterpret_cast<decltype(loop_new)>(dlsym(common, "pa_mainloop_new"));
        loop_api = reinterpret_cast<decltype(loop_api)>(dlsym(common, "pa_mainloop_get_api"));
        loop_step = reinterpret_cast<decltype(loop_step)>(dlsym(common, "pa_mainloop_iterate"));
        loop_free = reinterpret_cast<decltype(loop_free)>(dlsym(common, "pa_mainloop_free"));
        context_new = reinterpret_cast<decltype(context_new)>(dlsym(common, "pa_context_new"));
        context_connect = reinterpret_cast<decltype(context_connect)>(dlsym(common, "pa_context_connect"));
        context_state = reinterpret_cast<decltype(context_state)>(dlsym(common, "pa_context_get_state"));
        context_disconnect = reinterpret_cast<decltype(context_disconnect)>(dlsym(common, "pa_context_disconnect"));
        context_free = reinterpret_cast<decltype(context_free)>(dlsym(common, "pa_context_unref"));
        sink = reinterpret_cast<decltype(sink)>(dlsym(common, "pa_context_get_sink_info_by_name"));
        operation_free = reinterpret_cast<decltype(operation_free)>(dlsym(common, "pa_operation_unref"));
        return open != nullptr && free != nullptr && write != nullptr && flush != nullptr && latency != nullptr && error != nullptr;
    }
};

const Pulse* pulse() {
    static const Pulse* const p = [] {
        auto* made = new Pulse();
        if (!made->load()) { delete made; return static_cast<const Pulse*>(nullptr); }
        return static_cast<const Pulse*>(made);
    }();
    return p;
}

// The layout of the server's default sink, 2 when it does not say.
std::uint32_t sink_channels() {
    const Pulse& p = *pulse();
    if (p.loop_new == nullptr || p.loop_api == nullptr || p.loop_step == nullptr || p.loop_free == nullptr || p.context_new == nullptr || p.context_connect == nullptr ||
        p.context_state == nullptr || p.context_disconnect == nullptr || p.context_free == nullptr || p.sink == nullptr || p.operation_free == nullptr) return 2;
    struct Answer { std::uint32_t channels = 2; bool done = false; } answer;
    void* const loop = p.loop_new();
    if (loop == nullptr) return 2;
    const std::string name = platform::application_name();
    void* const context = p.context_new(p.loop_api(loop), name.c_str());
    if (context != nullptr && p.context_connect(context, nullptr, kNoSpawn, nullptr) >= 0) {
        const SinkFn take = [](void*, const SinkInfo* info, int end, void* user) {
            auto& a = *static_cast<Answer*>(user);
            a.done = a.done || end != 0;
            if (end != 0 || info == nullptr) return;
            std::uint32_t mask = 0;
            for (std::uint32_t c = 0; c < std::min<std::uint32_t>(info->map.channels, 32); ++c)
                for (std::uint32_t s = 0; s < kSpeakers; ++s) if (info->map.map[c] == kPositions[s]) mask |= std::uint32_t{1} << s;
            a.channels = std::max<std::uint32_t>(mixer_channels(mask, info->map.channels), 2);
        };
        void* asked = nullptr;
        const std::int64_t until = platform::monotonic_ns() + kSinkNs;
        while (!answer.done && platform::monotonic_ns() < until && p.loop_step(loop, 0, nullptr) >= 0) {
            const int state = p.context_state(context);
            if (state >= kContextFailed) break;
            if (state == kContextReady && asked == nullptr && (asked = p.sink(context, "@DEFAULT_SINK@", take, &answer)) == nullptr) break;
            if (!answer.done) platform::sleep_ns(1'000'000);
        }
        if (asked != nullptr) p.operation_free(asked);
        p.context_disconnect(context);
    }
    if (context != nullptr) p.context_free(context);
    p.loop_free(loop);
    return answer.channels;
}

class PulseDevice final : public Device {
public:
    PulseDevice(const DeviceDesc& d, RenderFn render, void* user) : desc_(d), render_(render), user_(user) {}
    ~PulseDevice() override {
        stop();
        if (stream_ != nullptr) pulse()->free(stream_);
    }
    bool open(std::string& error) {
        if (pulse() == nullptr) { error = "libpulse-simple.so.0 is not installed"; return false; }
        info_.backend = "pulse";
        info_.name = "default";
        info_.rate = desc_.rate != 0 ? desc_.rate : 48000;
        info_.channels = desc_.channels != 0 ? std::min(desc_.channels, kMaxOutputChannels) : sink_channels();  // the server folds them to a later sink
        info_.period_frames = std::max<std::uint32_t>(desc_.period_frames, 64);
        info_.buffer_frames = info_.period_frames * 3;
        buffer_.assign(static_cast<std::size_t>(info_.period_frames) * info_.channels, 0.0f);
        return connect(error);
    }
    bool start(std::string& error) override {
        quit_.store(false);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &PulseDevice::main, this, thread_)) { error = "no audio thread"; return false; }
        return true;
    }
    void stop() noexcept override {
        quit_.store(true);
        if (thread_.joinable) platform::join_thread(thread_);
        if (int e = 0; stream_ != nullptr) (void)pulse()->flush(stream_, &e);
    }
    DeviceInfo info() const override { return info_; }

private:
    bool connect(std::string& error) {
        const auto bytes = static_cast<std::uint32_t>(sizeof(float) * info_.channels);
        const SampleSpec spec{kSampleFloat32Le, info_.rate, static_cast<std::uint8_t>(info_.channels)};
        const ChannelMap map = channel_map(info_.channels);
        const BufferAttr attr{info_.buffer_frames * 2 * bytes, info_.buffer_frames * bytes, info_.period_frames * bytes, info_.period_frames * bytes, 0xFFFFFFFFu};
        int e = 0;
        const std::string name = platform::application_name();
        stream_ = pulse()->open(nullptr, name.c_str(), kStreamPlayback, nullptr, "game", &spec, &map, &attr, &e);
        if (stream_ == nullptr) error = std::string("no PulseAudio or PipeWire server: ") + pulse()->error(e);
        return stream_ != nullptr;
    }
    static void main(void* self) { static_cast<PulseDevice*>(self)->run(); }
    void run() {
        platform::set_current_thread_name("jage-audio");
        if (!platform::set_current_thread_priority(platform::ThreadPriority::TimeCritical))
            core::emit(core::Severity::Info, "audio", "the mixer thread keeps its priority: the system refused TimeCritical");
        const FlushDenormals ftz;
        core::prepare_thread();
        while (!quit_.load(std::memory_order_relaxed)) {
            int e = 0;
            const std::uint64_t ahead_us = pulse()->latency(stream_, &e);
            render_(user_, buffer_.data(), info_.period_frames, info_.channels, e == 0 ? platform::monotonic_ns() + static_cast<std::int64_t>(ahead_us) * 1000 : 0);
            if (pulse()->write(stream_, buffer_.data(), buffer_.size() * sizeof(float), &e) >= 0) continue;
            // the server went (a restart, a new session): nothing renders until it is back
            core::emit(core::Severity::Info, "audio", std::string("the audio server is gone: ") + pulse()->error(e));
            alive_.store(false, std::memory_order_release);
            pulse()->free(stream_);
            stream_ = nullptr;
            for (std::string why; !quit_.load(std::memory_order_relaxed) && !connect(why);) platform::sleep_ns(kReopenNs);
            if (stream_ == nullptr) return;
            alive_.store(true, std::memory_order_release);
            core::emit(core::Severity::Info, "audio", "the audio server is back");
        }
    }

    DeviceDesc desc_;
    RenderFn render_;
    void* user_;
    DeviceInfo info_;
    pa_simple* stream_ = nullptr;
    std::vector<float> buffer_;
    std::atomic<bool> quit_{false};
    platform::ThreadHandle thread_{};
};

std::unique_ptr<Device> make_pulse(const DeviceDesc& d, RenderFn r, void* u, std::string& error) {
    auto dev = std::make_unique<PulseDevice>(d, r, u);
    if (!dev->open(error)) return nullptr;
    return dev;
}

// the sound server first: it mixes every program's output; ALSA's own device where none runs
struct Registration {
    Registration() {
        register_device_backend("pulse", &make_pulse, true);
        register_alsa();
    }
};
const Registration g_registration;

}  // namespace

void link_linux_devices() noexcept {}

}  // namespace jage::audio
