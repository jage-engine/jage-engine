#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// A timing bound is measured by a callable; a miss waits for a calm machine and measures once more; two misses fail (manual 02, "Timing bounds").
// Figures, bound and load are always printed; with JAGE_TIMING_ASSERT=0 nothing fails. Tests use jage/test/timing.hpp.

// One measurement: whether the bound held and the figures to print beside it.
struct TimingMeasure {
    bool held = false;
    std::string figures;
};

// How a scalar measurement is judged against its limit.
enum class Bound { AtMost, Below, AtLeast, Above };

// What the helper asks of the machine; a test of the helper injects all of it, `machine_timing()` is the real one.
struct TimingEnvironment {
    bool asserted = true;
    std::function<double()> load;  // 1-minute load average; negative where the platform has none
    std::function<double()> report_load;  // the load printed beside figures, never waiting; empty: `load`
    bool load_available = true;  // false where the platform has no load figure at all: a negative load reads "load not available"
    unsigned cpus = 1;
    std::function<std::int64_t()> now_ns;
    std::function<void(std::int64_t)> sleep_ns;
    std::function<void(std::string_view)> print;  // one report line, without the newline
    std::int64_t calm_wait_ns = 20'000'000'000;   // the most a miss waits for the load to fall to the number of cpus
    std::int64_t calm_hold_ns = 1'000'000'000;    // how long the load must stay there
    std::int64_t poll_ns = 250'000'000;
    std::int64_t settle_ns = 1'000'000'000;       // the wait where the platform has no load figure
    std::int64_t process_wait_cap_ns = 60'000'000'000;  // the most all misses of one process wait together
    std::atomic<std::int64_t>* process_waited_ns = nullptr;  // what the process has waited so far; null: no cap
};

[[nodiscard]] TimingEnvironment machine_timing();

struct TimingVerdict {
    bool failed = false;       // asserted and both measurements missed
    bool held_first = false;
    bool held_second = false;  // only meaningful when remeasured
    bool remeasured = false;
    bool calm = false;         // the load was at or below the number of cpus for calm_hold_ns before the second measurement
    std::int64_t waited_ns = 0;
    bool capped = false;       // the process had waited its cap: the second measurement followed at once
};

// The wait before a second measurement: the load at or below the cpus for calm_hold_ns, at most `most_ns`; settle_ns without a load figure.
struct CalmWait {
    bool calm = false;
    std::int64_t waited_ns = 0;
    double load = -1;
};
[[nodiscard]] CalmWait wait_for_calm(const TimingEnvironment& env, std::int64_t most_ns);
// "waited 1.0 s, calm at load 2.00 on 8 cpus": the line of that wait.
[[nodiscard]] std::string calm_wait_text(const TimingEnvironment& env, const CalmWait& wait);

// The judgement without the test harness: `measure` runs once, or twice when the first misses and timing is asserted.
[[nodiscard]] TimingVerdict judge_timing(const TimingEnvironment& env, std::string_view what, std::string_view bound,
                                         const std::function<TimingMeasure()>& measure);

// The system's 1-minute load average: getloadavg, or on Windows the runnable threads (busy cpus plus the ready queue) averaged over a minute
// by a sampler the first ask starts and two minutes without one end; negative where there is none.
[[nodiscard]] double load_average_1min() noexcept;
// The same figure without waiting, for a line that only prints it: negative on Windows until the sampler's first sample.
[[nodiscard]] double load_average_1min_at_hand() noexcept;
// The runnable threads of the last sample: on Windows the sampler's last second, elsewhere the 1-minute figure (the kernel keeps no shorter one).
[[nodiscard]] double load_now() noexcept;
// False where the platform has no load figure (manual 01, "External platforms": LACKS LOAD_AVERAGE; Android before API 29): the lines say "load not available".
[[nodiscard]] bool load_average_available() noexcept;

// A bound the callable decides itself (several figures, a count with a time); `bound` is the text printed beside the figures.
// False only when timing is asserted and both measurements missed. The lines go through `emit`.
bool timing_holds(std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure);
bool timing_bound(std::string_view what, Bound kind, double limit, std::string_view unit, const std::function<double()>& measure);

// The text of a bound, "at most 500 us": what the figures are printed against.
[[nodiscard]] std::string bound_text(Bound kind, double limit, std::string_view unit);
[[nodiscard]] bool bound_holds(Bound kind, double value, double limit) noexcept;

}  // namespace jage::core

JAGE_FP_STRICT_END
