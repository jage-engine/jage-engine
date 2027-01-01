#include "gpu_hang_guard.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

#include "jage/core/frame_thread.hpp"
#include "jage/rhi/rhi.hpp"

#include "gpu_failure_log.hpp"

namespace jage::rhi {

namespace {
std::string seconds(std::int64_t ns) {
    char text[32];
    std::snprintf(text, sizeof text, "%.2f s", static_cast<double>(ns) / 1e9);
    return text;
}
}  // namespace

std::string pauses_text(const GpuPauses& pauses) {
    if (pauses.count == 0) return {};
    return "the graphics card stopped answering " + (pauses.count == 1 ? std::string("once") : std::to_string(pauses.count) + " times") + ", drawing waited " + seconds(pauses.ns) + " for it";
}

void wait_for_pause(Device& device) {
    if (device.takes_work()) return;
    const core::LoadWait here("the graphics card after a hang");
    while (!device.takes_work() && device.lost_reason().empty()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

std::string GpuHangGuard::failed(const CommandBufferFailure& failure, std::uint64_t seq, std::int64_t now_ns) {
    const bool own = is_own_encoder_hang(failure);
    if (!own && !is_gpu_recovery(failure)) return {};
    std::lock_guard lock(mutex_);
    if (!lost_.empty() || seq <= opened_seq_) return {};
    const std::string label = failure.label.empty() ? "(unnamed)" : failure.label;
    failed_ns_ = now_ns;
    if (closed_.load(std::memory_order_relaxed)) {
        if (own && !own_) { own_ = true; suspect_ = label; }
        return {};
    }
    own_ = own;
    asking_ = false;
    suspect_ = label;
    closed_ns_ = now_ns;
    answer_.reset();
    ++total_.count;
    closed_.store(true, std::memory_order_release);
    std::string text = "the graphics card stopped answering";
    if (failure.wall_ns != 0) text += " at " + time_of_day(failure.wall_ns);
    return text + " with " + label + " on it (hang " + std::to_string(total_.count) + " of this device): drawing waits until it answers";
}

void GpuHangGuard::completed(std::string_view label, std::uint64_t seq) {
    std::lock_guard lock(mutex_);
    if (closed_.load(std::memory_order_relaxed) || seq <= opened_seq_ || (label.empty() ? std::string_view("(unnamed)") : label) != suspect_) return;
    hangs_ = own_hangs_ = 0;
    counting_.store(false, std::memory_order_release);
}

GpuHangGuard::Step GpuHangGuard::next(std::int64_t now_ns) {
    std::lock_guard lock(mutex_);
    if (!lost_.empty()) return Step::Lost;
    if (!closed_.load(std::memory_order_relaxed)) return Step::Go;
    if (!asking_) {
        if (now_ns < failed_ns_ + kPauseNs) return Step::Refuse;
        if (give_up_locked()) return Step::Lost;
    }
    if (answer_ && answer_->sample(now_ns) >= kAnswerNs) {
        lost_ = "the graphics card did not answer for " + std::to_string(kAnswerNs / 1'000'000'000) + " seconds after it stopped with " + suspect_ + " on it";
        return Step::Lost;
    }
    if (asking_) return Step::Refuse;
    asking_ = true;
    if (!answer_) answer_.emplace(now_ns, kPauseNs);
    return Step::Ask;
}

std::string GpuHangGuard::answered(bool clean, std::uint64_t newest_seq, std::int64_t now_ns, std::int64_t wall_ns) {
    std::lock_guard lock(mutex_);
    if (!asking_ || !lost_.empty() || !closed_.load(std::memory_order_relaxed)) return {};
    asking_ = false;
    if (!clean) {
        failed_ns_ = now_ns;
        return {};
    }
    if (give_up_locked()) return {};
    ++hangs_;
    own_hangs_ += own_ ? 1u : 0u;
    opened_seq_ = newest_seq;
    const std::int64_t stood = now_ns - closed_ns_;
    total_.ns += stood;
    counting_.store(true, std::memory_order_release);
    closed_.store(false, std::memory_order_release);
    return "the graphics card answers again at " + time_of_day(wall_ns) + ": drawing goes on after " + seconds(stood);
}

std::string GpuHangGuard::lost() const {
    std::lock_guard lock(mutex_);
    return lost_;
}

std::uint64_t GpuHangGuard::over() const {
    std::lock_guard lock(mutex_);
    return total_.count - (closed_.load(std::memory_order_relaxed) ? 1 : 0);
}

GpuPauses GpuHangGuard::pauses(std::int64_t now_ns) const {
    std::lock_guard lock(mutex_);
    GpuPauses p = total_;
    if (closed_.load(std::memory_order_relaxed)) p.ns += now_ns - closed_ns_;
    return p;
}

bool GpuHangGuard::give_up_locked() {
    const std::uint32_t hangs = hangs_ + 1;
    if (hangs < kHangs && own_hangs_ + (own_ ? 1u : 0u) < kOwnHangs) return false;
    lost_ = "the graphics card stopped answering " + std::to_string(hangs) + " times in a row with " + suspect_ + " on it; no more work goes to it, so that the desktop keeps working";
    return true;
}

}  // namespace jage::rhi
