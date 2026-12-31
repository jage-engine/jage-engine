// The parent's side of a watched run (manual 04, "Watched runs"): the backends of run_watched share it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "jage/platform/process.hpp"
#include "jage/platform/stall_clock.hpp"

namespace jage::platform::detail {

class StepWatch {
public:
    static constexpr int kPollMs = 250;
    explicit StepWatch(const ProcessWatch& watch);
    StepWatch(const ProcessWatch& watch, std::int64_t start_ns);
    // The file as the child left it, read again: true when no step came for the watch's stall_ms.
    [[nodiscard]] bool stalled();
    [[nodiscard]] bool stalled(std::int64_t now, const std::string& text);
    // The result the child told as its last step (progress_done).
    [[nodiscard]] const std::optional<int>& done() const noexcept { return done_; }
    // The last step and the longest one into `out`, at the child's end.
    void finish(ProcessResult& out);

private:
    void take(const std::string& text, std::int64_t now);
    std::string file_;
    std::int64_t stall_ns_ = 0;
    std::int64_t start_ns_ = 0;
    std::int64_t changed_ns_ = 0;
    StallClock idle_;
    std::size_t size_ = 0;
    std::string last_ = "before its first step";
    std::string longest_;
    std::int64_t longest_ns_ = 0;
    std::string last_step_;
    std::int64_t last_step_ms_ = -1;
    std::optional<int> done_;
};

}  // namespace jage::platform::detail
