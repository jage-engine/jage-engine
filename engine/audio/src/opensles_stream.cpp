#include "opensles_stream.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio::detail {
namespace {

struct CallbackGuard {
    std::atomic<int>& active;
    explicit CallbackGuard(std::atomic<int>& count) noexcept : active(count) { active.fetch_add(1, std::memory_order_acq_rel); }
    ~CallbackGuard() { active.fetch_sub(1, std::memory_order_acq_rel); }
    CallbackGuard(const CallbackGuard&) = delete;
    CallbackGuard& operator=(const CallbackGuard&) = delete;
};

}  // namespace

void convert_float_to_int16(const float* src, std::int16_t* dst, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        const float sample = std::isfinite(src[i]) ? std::clamp(src[i], -1.0f, 1.0f) : 0.0f;
        const float scaled = sample >= 0.0f ? sample * 32767.0f + 0.5f : sample * 32767.0f - 0.5f;
        dst[i] = static_cast<std::int16_t>(scaled);
    }
}

OpenSlesStream::OpenSlesStream(std::unique_ptr<OpenSlesBackend> backend) : backend_(std::move(backend)) {}

OpenSlesStream::~OpenSlesStream() { close(); }

bool OpenSlesStream::open(const DeviceDesc& desc, CallbackDevice& callback, DeviceInfo& info, std::string& error) {
    if (!backend_) { error = "OpenSL ES backend missing"; return false; }
    if (desc.channels == 0 || desc.channels > 8) { error = "OpenSL ES unsupported channel count"; return false; }
    callback_ = &callback;
    rate_ = desc.rate;
    channels_ = desc.channels;
    burst_frames_ = std::clamp<std::uint32_t>(desc.period_frames != 0 ? desc.period_frames : 256u, 128u, 2048u);
    stopping_.store(false, std::memory_order_release);
    next_slot_ = 0;
    std::string float_err;
    if (backend_->open_player(desc.rate, desc.channels, kBufferCount, OpenSlesFormat::Float32, &OpenSlesStream::buffer_trampoline, this, float_err)) {
        format_ = OpenSlesFormat::Float32;
    } else {
        std::string int16_err;
        if (!backend_->open_player(desc.rate, desc.channels, kBufferCount, OpenSlesFormat::Int16, &OpenSlesStream::buffer_trampoline, this, int16_err)) {
            error = float_err.empty() ? int16_err : float_err + "; int16 fallback: " + int16_err;
            callback_ = nullptr;
            return false;
        }
        format_ = OpenSlesFormat::Int16;
    }
    const std::size_t samples = static_cast<std::size_t>(burst_frames_) * channels_;
    if (format_ == OpenSlesFormat::Float32) {
        for (auto& slot : float_slots_) slot.assign(samples, 0.0f);
        for (auto& slot : int16_slots_) slot.clear();
        scratch_.clear();
    } else {
        for (auto& slot : float_slots_) slot.clear();
        for (auto& slot : int16_slots_) slot.assign(samples, 0);
        scratch_.assign(samples, 0.0f);
    }
    info.backend = "opensles";
    info.name = format_ == OpenSlesFormat::Float32 ? "Android OpenSL ES (float32)" : "Android OpenSL ES (int16)";
    info.rate = desc.rate;
    info.channels = desc.channels;
    info.frames_per_burst = burst_frames_;
    info.buffer_frames = burst_frames_ * kBufferCount;
    return true;
}

bool OpenSlesStream::start(std::string& error) {
    if (!backend_) { error = "OpenSL ES backend missing"; return false; }
    stopping_.store(false, std::memory_order_release);
    next_slot_ = 0;
    std::string clear_err;
    (void)backend_->clear_queue(clear_err);
    // Prime every buffer slot with silence while stopped so no callback races priming.
    for (std::uint32_t i = 0; i < kBufferCount; ++i) {
        const void* payload = nullptr;
        std::uint32_t bytes = 0;
        if (format_ == OpenSlesFormat::Float32) {
            std::fill(float_slots_[i].begin(), float_slots_[i].end(), 0.0f);
            payload = float_slots_[i].data();
            bytes = static_cast<std::uint32_t>(float_slots_[i].size() * sizeof(float));
        } else {
            std::fill(int16_slots_[i].begin(), int16_slots_[i].end(), static_cast<std::int16_t>(0));
            payload = int16_slots_[i].data();
            bytes = static_cast<std::uint32_t>(int16_slots_[i].size() * sizeof(std::int16_t));
        }
        if (!backend_->enqueue(payload, bytes)) {
            std::string ignored;
            (void)backend_->clear_queue(ignored);
            error = "OpenSL ES could not enqueue initial silence buffer";
            return false;
        }
    }
    if (!backend_->set_playing(error)) {
        std::string ignored;
        (void)backend_->set_stopped(ignored);
        (void)backend_->clear_queue(ignored);
        return false;
    }
    return true;
}

void OpenSlesStream::request_stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    if (!backend_) return;
    std::string error;
    if (!backend_->set_stopped(error)) core::emit(core::Severity::Warning, "audio", "OpenSL ES stop: " + error);
    error.clear();
    if (!backend_->clear_queue(error)) core::emit(core::Severity::Warning, "audio", "OpenSL ES clear: " + error);
}

void OpenSlesStream::wait_stopped() noexcept {
    if (!backend_) return;
    const std::int64_t deadline = platform::monotonic_ns() + 1'000'000'000;
    while (!backend_->play_state_stopped() || in_callback_.load(std::memory_order_acquire) > 0) {
        if (platform::monotonic_ns() >= deadline) {
            core::emit(core::Severity::Warning, "audio", "OpenSL ES wait for stop timed out");
            break;
        }
        platform::sleep_ns(1'000'000);
    }
    if (in_callback_.load(std::memory_order_acquire) == 0) {
        std::string ignored;
        (void)backend_->clear_queue(ignored);
    }
}

void OpenSlesStream::close() noexcept {
    stopping_.store(true, std::memory_order_release);
    if (backend_) backend_->close_player();
    callback_ = nullptr;
}

void OpenSlesStream::buffer_trampoline(void* user) {
    static_cast<OpenSlesStream*>(user)->on_buffer();
}

void OpenSlesStream::on_buffer() noexcept {
    const CallbackGuard active(in_callback_);
    if (stopping_.load(std::memory_order_acquire) || callback_ == nullptr || !backend_) return;
    StreamTime time;
    time.now_ns = platform::monotonic_ns();
    const std::int64_t queued_frames = static_cast<std::int64_t>(burst_frames_) * (kBufferCount - 1u);
    const std::int64_t queued_ns = rate_ > 0 ? queued_frames * 1'000'000'000LL / static_cast<std::int64_t>(rate_) : 0;
    time.estimated_output_ns = time.now_ns + queued_ns;
    const std::uint32_t slot = next_slot_;
    next_slot_ = (next_slot_ + 1u) % kBufferCount;
    const void* payload = nullptr;
    std::uint32_t bytes = 0;
    if (format_ == OpenSlesFormat::Float32) {
        float* dst = float_slots_[slot].data();
        (void)callback_->data(dst, burst_frames_, time);
        payload = dst;
        bytes = static_cast<std::uint32_t>(float_slots_[slot].size() * sizeof(float));
    } else {
        (void)callback_->data(scratch_.data(), burst_frames_, time);
        std::int16_t* dst = int16_slots_[slot].data();
        convert_float_to_int16(scratch_.data(), dst, scratch_.size());
        payload = dst;
        bytes = static_cast<std::uint32_t>(int16_slots_[slot].size() * sizeof(std::int16_t));
    }
    if (stopping_.load(std::memory_order_acquire)) return;
    if (!backend_->enqueue(payload, bytes) && !stopping_.load(std::memory_order_acquire)) callback_->disconnected();
}

}  // namespace jage::audio::detail
