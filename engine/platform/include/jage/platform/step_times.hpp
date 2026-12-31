#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

#include "jage/core/fp_strict.hpp"
#include "jage/platform/time.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// The parts of one long step with their times, for its log line (manual 14, "The start of Play").
class StepTimes {
public:
    StepTimes() : began_(monotonic_ns()), last_(began_) {}
    // `part` took the time since the lap before.
    void lap(const char* part) {
        const std::int64_t now = monotonic_ns();
        if (now - last_ >= 10'000'000) {
            char text[96];
            std::snprintf(text, sizeof text, "%s%s %.3f", parts_.empty() ? ": " : ", ", part, static_cast<double>(now - last_) * 1e-9);
            parts_ += text;
        }
        last_ = now;
    }
    // "1.234 s: terrain 0.900, chunks 0.334", without the parts under 10 ms
    [[nodiscard]] std::string text() const {
        char text[32];
        std::snprintf(text, sizeof text, "%.3f s", static_cast<double>(last_ - began_) * 1e-9);
        return text + parts_;
    }

private:
    std::int64_t began_, last_;
    std::string parts_;
};

}  // namespace jage::platform

JAGE_FP_STRICT_END
