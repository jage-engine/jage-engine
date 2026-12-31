#pragma once
// The player's frame-rate policy (manual 26, "Frame-rate policy"): the display's rate, half of it, or half while the full rate does not hold.
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::player::detail {

enum class FrameRatePolicy : std::uint8_t { Display, Adaptive, Half };
[[nodiscard]] bool parse_frame_rate_policy(std::string_view text, FrameRatePolicy& out) noexcept;
[[nodiscard]] std::string_view frame_rate_policy_name(FrameRatePolicy p) noexcept;

// The adaptive policy's rules (manual 26, "Frame-rate policy"): late is over 1.25 display periods, as in the per-second series.
struct AdaptiveRules {
    std::size_t down_window = 120, down_late = 24;   // 2 s at 60 Hz, a fifth late
    double up_work = 0.6;                            // of one display period
    std::int64_t up_window_ns = 5'000'000'000;       // the frame thread's work under that for 5 s
    std::int64_t dwell_ns = 30'000'000'000;          // at half at least 30 s, then 60, 120, 240
    std::int64_t max_dwell_ns = 240'000'000'000;
    std::size_t probe_window = 60, probe_late = 6;   // the first second of a try
    std::int64_t reset_after_ns = 60'000'000'000;    // a minute at the full rate restores the first dwell
};

struct RateSwitch {
    bool to_half = false;
    std::uint64_t frame = 0;
    std::int64_t at_ns = 0;
    std::string reason;
};

// Fed once per active, display-paced frame; `half()` is the state the next frame paces at. Pure: the frame clock is the caller's.
class AdaptiveRate {
public:
    explicit AdaptiveRate(AdaptiveRules rules = {}) : rules_(rules), dwell_ns_(rules.dwell_ns) {}
    // frame_ns: start to start; work_ns: the frame thread's own work (no pacing, no waits); period_ns: the display's full-rate period
    // returns true when this frame switched the state
    bool feed(std::uint64_t frame, std::int64_t now_ns, std::int64_t frame_ns, std::int64_t work_ns, std::int64_t period_ns);
    [[nodiscard]] bool half() const noexcept { return half_; }
    [[nodiscard]] const std::vector<RateSwitch>& switches() const noexcept { return switches_; }
    [[nodiscard]] std::int64_t time_half_ns() const noexcept { return time_half_ns_; }
    [[nodiscard]] std::int64_t time_full_ns() const noexcept { return time_full_ns_; }

private:
    void enter(bool half, std::uint64_t frame, std::int64_t now_ns, std::string reason);
    AdaptiveRules rules_;
    bool half_ = false;
    bool probing_ = false;
    std::int64_t since_ns_ = 0;   // when the state began
    std::int64_t dwell_ns_;
    std::deque<std::uint8_t> late_;                                  // the last frames at the full rate, 1: late
    std::size_t late_count_ = 0, probe_frames_ = 0, probe_late_ = 0;
    std::deque<std::pair<std::int64_t, std::int64_t>> work_;         // (time, work) at half, the last up_window
    std::int64_t time_half_ns_ = 0, time_full_ns_ = 0;
    std::vector<RateSwitch> switches_;
};

// The summary's line: "frame rate policy adaptive: 2 switches, full 61% half 39%; to half at frame 812 (13.5 s): ...; to full at ..."
[[nodiscard]] std::string frame_rate_policy_line(FrameRatePolicy policy, const AdaptiveRate& rate);

}  // namespace jage::player::detail
