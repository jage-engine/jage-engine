#include "device_callback.hpp"

#include <algorithm>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio::detail {

static_assert(std::atomic<std::int64_t>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

CallbackDevice::CallbackDevice(std::unique_ptr<CallbackStream> stream, const DeviceDesc& desc, RenderFn render, void* user)
    : stream_(std::move(stream)), desc_(desc), render_(render), user_(user) {
    desc_.rate = desc.rate == 0 ? 48000 : desc.rate;
    desc_.channels = desc.channels == 0 ? 2 : desc.channels;
    alive_.store(false);
    resumes_ = platform::application_resumes();
}

CallbackDevice::~CallbackDevice() { stop(); }

bool CallbackDevice::open(std::string& error) {
    if (desc_.rate < 8000 || desc_.rate > 384000 || desc_.channels > 8) { error = "unsupported output format"; return false; }
    DeviceInfo info;
    if (!stream_->open(desc_, *this, info, error)) {
        stream_->close();
        if (desc_.channels <= 2) return false;
        // no such speakers: a pair, which the callback folds to
        desc_.channels = 2;
        info = DeviceInfo{};
        error.clear();
        if (!stream_->open(desc_, *this, info, error)) { stream_->close(); return false; }
    }
    opened_ = true;
    if (info.rate != desc_.rate || info.channels != desc_.channels) {
        error = "the stream did not keep the mixer's rate and channel count";
        close();
        return false;
    }
    const std::lock_guard lock(info_mutex_);
    info_ = std::move(info);
    period_.store(info_.period_frames, std::memory_order_relaxed);
    return true;
}

bool CallbackDevice::start(std::string& error) {
    if (thread_.joinable) return true;
    quit_.store(false, std::memory_order_release);
    if (!service(suspended(), platform::monotonic_ns(), error)) return false;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &CallbackDevice::main, this, thread_)) {
        close();
        error = "audio callback control thread did not start";
        return false;
    }
    return true;
}

void CallbackDevice::close() noexcept {
    enabled_.store(false, std::memory_order_release);
    alive_.store(false, std::memory_order_release);
    if (opened_) {
        if (started_) {
            stream_->request_stop();
            stream_->wait_stopped();
        }
        stream_->close();
    }
    opened_ = started_ = false;
    lost_.store(false, std::memory_order_release);
    latency_ns_.store(-1, std::memory_order_relaxed);
    last_xruns_ = 0;
}

void CallbackDevice::stop() noexcept {
    quit_.store(true, std::memory_order_release);
    if (thread_.joinable) platform::join_thread(thread_);
    close();
}

bool CallbackDevice::suspended() const noexcept { return platform::application_suspended(); }

bool CallbackDevice::service(bool paused, std::int64_t now, std::string& error) {
    const std::uint64_t resumes = platform::application_resumes();
    if (paused || resumes != resumes_ || lost_.load(std::memory_order_acquire)) close();
    resumes_ = resumes;
    if (paused || started_ || now < retry_ns_) return true;
    if (!opened_ && !open(error)) { retry_ns_ = now + 500'000'000; return false; }
    enabled_.store(true, std::memory_order_release);
    alive_.store(true, std::memory_order_release);
    started_ = true;
    if (!stream_->start(error)) { close(); retry_ns_ = now + 500'000'000; return false; }
    retry_ns_ = 0;
    return true;
}

void CallbackDevice::main(void* user) {
    auto& d = *static_cast<CallbackDevice*>(user);
    platform::set_current_thread_name("jage-audio-cb");
    while (!d.quit_.load(std::memory_order_acquire)) {
        std::string error;
        if (!d.service(d.suspended(), platform::monotonic_ns(), error)) {
            const std::string tag = d.info().backend.empty() ? "audio" : d.info().backend;
            core::emit(core::Severity::Warning, "audio", tag + " reopen: " + error);
        }
        platform::sleep_ns(10'000'000);
    }
}

DeviceInfo CallbackDevice::info() const {
    const std::lock_guard lock(info_mutex_);
    DeviceInfo info = info_;
    info.period_frames = period_.load(std::memory_order_relaxed);
    const std::int64_t ns = latency_ns_.load(std::memory_order_relaxed);
    info.measured_output_latency = ns < 0 ? -1 : static_cast<double>(ns) / 1e9;
    return info;
}

bool CallbackDevice::data(float* out, std::uint32_t frames, const StreamTime& time) noexcept {
    if (out == nullptr || frames == 0) return true;
    if (!enabled_.load(std::memory_order_acquire) || lost_.load(std::memory_order_acquire) || suspended()) {
        disconnected();
        std::fill_n(out, static_cast<std::size_t>(frames) * desc_.channels, 0.0f);
        return true;
    }
    const core::PreparedThreadScope profiler(profiler_);
    const FlushDenormals ftz;
    period_.store(std::max(period_.load(std::memory_order_relaxed), frames), std::memory_order_relaxed);
    if (time.xruns >= last_xruns_) xruns_.fetch_add(static_cast<std::uint64_t>(time.xruns - last_xruns_), std::memory_order_relaxed);
    if (time.xruns >= 0) last_xruns_ = time.xruns;
    std::int64_t output = 0;
    if (time.timestamp_valid && time.written >= time.position) {
        const std::int64_t frames_ahead = time.written - time.position;
        output = time.presentation_ns + frames_ahead / desc_.rate * 1'000'000'000 + frames_ahead % desc_.rate * 1'000'000'000 / desc_.rate;
        latency_ns_.store(std::max<std::int64_t>(0, output - time.now_ns), std::memory_order_relaxed);
    } else {
        output = time.estimated_output_ns;
        latency_ns_.store(-1, std::memory_order_relaxed);
    }
    render_(user_, out, frames, desc_.channels, output);
    return true;
}

void CallbackDevice::disconnected() noexcept {
    alive_.store(false, std::memory_order_release);
    lost_.store(true, std::memory_order_release);
}

}  // namespace jage::audio::detail
