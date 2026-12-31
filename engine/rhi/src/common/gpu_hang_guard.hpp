// What a device does after the GPU hung (manual 08, "After a hang"); the Metal backend asks it, no graphics API in here.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "jage/platform/stall_clock.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

struct CommandBufferFailure;

// Refuses work for a GPU that stopped answering until an empty buffer came back from it, and gives the device up when its work stops the GPU again and again.
class GpuHangGuard {
public:
    static constexpr std::int64_t kPauseNs = 250'000'000;      // from the last failed buffer to the empty one
    static constexpr std::int64_t kAnswerNs = 5'000'000'000;   // the longest the empty one may take
    static constexpr std::uint32_t kOwnHangs = 2;              // hangs named on this device's work, no clean run of it between them
    static constexpr std::uint32_t kHangs = 3;                 // hangs of any cause with its work on the GPU, likewise

    enum class Step : std::uint8_t { Go, Refuse, Ask, Lost };

    // A buffer committed as `seq` failed: a hang closes the way. Returns the line for the log when it does.
    [[nodiscard]] std::string failed(const CommandBufferFailure& failure, std::uint64_t seq, std::int64_t now_ns);
    // A buffer ended clean: the work the GPU hung in ran through, so the hangs before it no longer count.
    void completed(std::string_view label, std::uint64_t seq);
    // Before work goes to the GPU: only Go lets it through. Ask goes to one caller alone, who sends the empty buffer and hands its end to `answered`.
    [[nodiscard]] Step next(std::int64_t now_ns);
    // `newest_seq`: the newest buffer committed so far; a failure up to it belongs to the hang that is over. Returns the line for the log when the way opens.
    [[nodiscard]] std::string answered(bool clean, std::uint64_t newest_seq, std::int64_t now_ns, std::int64_t wall_ns);

    [[nodiscard]] bool closed() const noexcept { return closed_.load(std::memory_order_acquire); }
    [[nodiscard]] bool counting() const noexcept { return counting_.load(std::memory_order_acquire); }  // `completed` has something to do
    [[nodiscard]] std::string lost() const;  // empty until the device is given up
    [[nodiscard]] std::uint64_t over() const;  // the hangs whose pause has ended
    [[nodiscard]] GpuPauses pauses(std::int64_t now_ns) const;

private:
    [[nodiscard]] bool give_up_locked();

    mutable std::mutex mutex_;
    std::atomic<bool> closed_{false}, counting_{false};
    bool own_ = false, asking_ = false;
    std::string suspect_, lost_;  // the first buffer of the hang, or the one it is named on
    std::uint32_t hangs_ = 0, own_hangs_ = 0;  // without a clean run of suspect_ since, the open one not counted
    std::uint64_t opened_seq_ = 0;
    std::int64_t closed_ns_ = 0, failed_ns_ = 0;
    std::optional<platform::StallClock> answer_;
    GpuPauses total_;
};

}  // namespace jage::rhi
