#pragma once
#include <cstdint>
#include <functional>
#include <source_location>
#include <string_view>

#include "jage/core/timing.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::test {

// A timing bound is measured by a callable; a miss waits for a calm machine and measures once more; two misses fail (manual 02, "Timing bounds").
using core::Bound;
using core::TimingEnvironment;
using core::TimingMeasure;
using core::TimingVerdict;
using core::bound_holds;
using core::bound_text;
using core::judge_timing;
using core::load_average_1min;

// The real machine, its lines printed into the test log.
[[nodiscard]] TimingEnvironment machine_timing();

// A bound the callable decides itself (several figures, a count with a time); `bound` is the text printed beside the figures.
// False only when it failed the test: asserted and missed twice. A miss that is only reported returns true.
bool timing_holds(std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure,
                  std::source_location where = std::source_location::current());

// A bound on one number: `measure` returns it in `unit`; `limit` is how it is judged (kind). Returns as `timing_holds`.
bool timing_bound(std::string_view what, Bound kind, double limit, std::string_view unit, const std::function<double()>& measure,
                  std::source_location where = std::source_location::current());

// Both on a given machine, for the test of the helper.
bool timing_holds(const TimingEnvironment& env, std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure,
                  std::source_location where = std::source_location::current());
bool timing_bound(const TimingEnvironment& env, std::string_view what, Bound kind, double limit, std::string_view unit, const std::function<double()>& measure,
                  std::source_location where = std::source_location::current());

// A limit so far above the expected figure that no load reaches it (a hang detector): asserted once, always, and printed.
bool hang_guard(std::string_view what, double value, double limit, std::string_view unit,
                std::source_location where = std::source_location::current());

// The deadline of a wait for a state: open for `seconds` of wall time, a limit only a hang reaches; the checks after it name the state.
class HangDeadline {
public:
    explicit HangDeadline(double seconds = 60.0) noexcept;
    [[nodiscard]] bool open() const noexcept;

private:
    std::int64_t until_ns_ = 0;
};

}  // namespace jage::test

JAGE_FP_STRICT_END
