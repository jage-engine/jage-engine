// When a cross-queue wait goes to the GPU (manual 08, "Cross-queue waits on Metal"); plain bookkeeping, so its tests need no GPU.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace jage::rhi {

// A wait is committed once its signalling buffer is scheduled, or, while the device's signals are slow, once that buffer ended.
class HeldWaits {
public:
    using Commit = std::function<void()>;
    using Clock = std::int64_t (*)();  // nanoseconds
    static constexpr std::int64_t kSlowSignal = 250'000'000;  // from a buffer's commit to its end
    static constexpr std::uint32_t kQuickSignals = 60;        // this many in a row make the device quick again

    explicit HeldWaits(Clock clock) noexcept : clock_(clock) {}

    // Before the commit of a buffer that signals `value`.
    void sent(int queue, std::uint64_t value) {
        const std::lock_guard lock(mutex_);
        sent_[queue].push_back({value, clock_()});
    }
    // Commits the wait now or when its signal allows it.
    void hold(int signaling, std::uint64_t value, Commit commit) {
        const std::lock_guard lock(mutex_);
        waits_.push_back({std::move(commit), signaling, value});
        release();
    }
    void scheduled(int queue, std::uint64_t value) {
        const std::lock_guard lock(mutex_);
        scheduled_[queue] = std::max(scheduled_[queue], value);
        release();
    }
    void ended(int queue, std::uint64_t value) {
        const std::lock_guard lock(mutex_);
        const std::int64_t now = clock_();
        ended_[queue] = std::max(ended_[queue], value);
        std::deque<Sent>& sent = sent_[queue];
        while (!sent.empty() && sent.front().value <= value) {
            quick_ = now - sent.front().at > kSlowSignal ? 0 : std::min(quick_ + 1, kQuickSignals);
            sent.pop_front();
        }
        release();
    }
    [[nodiscard]] std::size_t held() const {
        const std::lock_guard lock(mutex_);
        return waits_.size();
    }

private:
    struct Sent { std::uint64_t value = 0; std::int64_t at = 0; };
    struct Wait { Commit commit; int signaling = 0; std::uint64_t value = 0; };
    [[nodiscard]] bool slow() const {
        if (quick_ < kQuickSignals) return true;
        const std::int64_t now = clock_();
        return std::any_of(std::begin(sent_), std::end(sent_), [&](const std::deque<Sent>& s) { return !s.empty() && now - s.front().at > kSlowSignal; });
    }
    void release() {
        if (waits_.empty()) return;
        const bool careful = slow();
        std::erase_if(waits_, [&](const Wait& w) {
            if (w.value > ended_[w.signaling] && (careful || w.value > scheduled_[w.signaling])) return false;
            w.commit();
            return true;
        });
    }
    Clock clock_;
    mutable std::mutex mutex_;
    std::vector<Wait> waits_;
    std::deque<Sent> sent_[3];
    std::uint64_t scheduled_[3] = {}, ended_[3] = {};
    std::uint32_t quick_ = 0;  // quick signals in a row; a new device starts slow
};

}  // namespace jage::rhi
