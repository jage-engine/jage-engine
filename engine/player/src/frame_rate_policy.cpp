// The player's frame-rate policy (manual 26, "Frame-rate policy").
#include "frame_rate_policy.hpp"

#include <algorithm>
#include <cstdio>

namespace jage::player::detail {

bool parse_frame_rate_policy(std::string_view text, FrameRatePolicy& out) noexcept {
    if (text == "display") out = FrameRatePolicy::Display;
    else if (text == "adaptive") out = FrameRatePolicy::Adaptive;
    else if (text == "half") out = FrameRatePolicy::Half;
    else return false;
    return true;
}

std::string_view frame_rate_policy_name(FrameRatePolicy p) noexcept { return p == FrameRatePolicy::Adaptive ? "adaptive" : p == FrameRatePolicy::Half ? "half" : "display"; }

void AdaptiveRate::enter(bool half, std::uint64_t frame, std::int64_t now_ns, std::string reason) {
    half_ = half;
    since_ns_ = now_ns;
    late_.clear();
    late_count_ = 0;
    work_.clear();
    switches_.push_back(RateSwitch{half, frame, now_ns, std::move(reason)});
}

bool AdaptiveRate::feed(std::uint64_t frame, std::int64_t now_ns, std::int64_t frame_ns, std::int64_t work_ns, std::int64_t period_ns) {
    if (period_ns <= 0) return false;
    (half_ ? time_half_ns_ : time_full_ns_) += frame_ns;
    char text[160];
    if (!half_) {
        const bool late = frame_ns > period_ns + period_ns / 4;
        if (probing_) {
            ++probe_frames_;
            probe_late_ += late ? 1 : 0;
            if (probe_late_ >= rules_.probe_late) {
                probing_ = false;
                dwell_ns_ = std::min(dwell_ns_ * 2, rules_.max_dwell_ns);
                std::snprintf(text, sizeof text, "the try failed: %zu late of its first %zu frames; next dwell %.0f s", probe_late_, probe_frames_, static_cast<double>(dwell_ns_) / 1e9);
                enter(true, frame, now_ns, text);
                return true;
            }
            if (probe_frames_ >= rules_.probe_window) probing_ = false;
        }
        if (!probing_ && now_ns - since_ns_ >= rules_.reset_after_ns) dwell_ns_ = rules_.dwell_ns;
        late_.push_back(late ? 1 : 0);
        late_count_ += late ? 1 : 0;
        if (late_.size() > rules_.down_window) {
            late_count_ -= late_.front();
            late_.pop_front();
        }
        if (late_.size() == rules_.down_window && late_count_ >= rules_.down_late) {
            std::snprintf(text, sizeof text, "%zu late of the last %zu frames", late_count_, rules_.down_window);
            enter(true, frame, now_ns, text);
            return true;
        }
        return false;
    }
    work_.emplace_back(now_ns, work_ns);
    while (!work_.empty() && now_ns - work_.front().first > rules_.up_window_ns) work_.pop_front();
    if (now_ns - since_ns_ < dwell_ns_ || work_.empty() || now_ns - work_.front().first < rules_.up_window_ns - period_ns * 2) return false;
    std::int64_t worst = 0;
    for (const auto& [t, w] : work_) worst = std::max(worst, w);
    if (static_cast<double>(worst) >= rules_.up_work * static_cast<double>(period_ns)) return false;
    std::snprintf(text, sizeof text, "a try after %.0f s at half: the frame thread's work at most %.2f ms for %.0f s", static_cast<double>(now_ns - since_ns_) / 1e9,
                  static_cast<double>(worst) / 1e6, static_cast<double>(rules_.up_window_ns) / 1e9);
    probing_ = true;
    probe_frames_ = probe_late_ = 0;
    enter(false, frame, now_ns, text);
    return true;
}

std::string frame_rate_policy_line(FrameRatePolicy policy, const AdaptiveRate& rate) {
    std::string line = "frame rate policy " + std::string(frame_rate_policy_name(policy));
    if (policy != FrameRatePolicy::Adaptive) return line;
    const double total = static_cast<double>(rate.time_full_ns() + rate.time_half_ns());
    char text[200];
    std::snprintf(text, sizeof text, ": %zu switches, full %.0f%% half %.0f%%", rate.switches().size(), total > 0 ? 100.0 * static_cast<double>(rate.time_full_ns()) / total : 100.0,
                  total > 0 ? 100.0 * static_cast<double>(rate.time_half_ns()) / total : 0.0);
    line += text;
    for (const RateSwitch& s : rate.switches()) {
        std::snprintf(text, sizeof text, "; to %s at frame %llu (%.1f s): ", s.to_half ? "half" : "full", static_cast<unsigned long long>(s.frame), static_cast<double>(s.at_ns) / 1e9);
        line += text + s.reason;
    }
    return line;
}

}  // namespace jage::player::detail
