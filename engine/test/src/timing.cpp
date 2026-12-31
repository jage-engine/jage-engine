#include "jage/test/timing.hpp"

#include <cstdio>
#include <string>

#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace jage::test {
namespace {

std::string number(double v) {
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%.6g", v);
    return buffer;
}

}  // namespace

TimingEnvironment machine_timing() {
    TimingEnvironment env = core::machine_timing();
    env.print = [](std::string_view line) { std::printf("    %.*s\n", static_cast<int>(line.size()), line.data()); };
    return env;
}

bool timing_holds(const TimingEnvironment& env, std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure, std::source_location where) {
    const TimingVerdict v = judge_timing(env, what, bound, measure);
    if (v.failed) check(false, "timing bound of " + std::string(what) + " (" + std::string(bound) + ") missed in two measurements", where);
    return !v.failed;
}

bool timing_holds(std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure, std::source_location where) {
    return timing_holds(machine_timing(), what, bound, measure, where);
}

bool timing_bound(const TimingEnvironment& env, std::string_view what, Bound kind, double limit, std::string_view unit, const std::function<double()>& measure, std::source_location where) {
    const std::string text = bound_text(kind, limit, unit);
    return timing_holds(env, what, text, [&] {
        const double value = measure();
        return TimingMeasure{bound_holds(kind, value, limit), number(value) + (unit.empty() ? "" : " " + std::string(unit))};
    }, where);
}

bool timing_bound(std::string_view what, Bound kind, double limit, std::string_view unit, const std::function<double()>& measure, std::source_location where) {
    return timing_bound(machine_timing(), what, kind, limit, unit, measure, where);
}

bool hang_guard(std::string_view what, double value, double limit, std::string_view unit, std::source_location where) {
    const TimingEnvironment env = machine_timing();
    const bool held = value < limit;
    const double load = core::load_average_1min_at_hand();
    env.print("guard " + std::string(what) + ": " + number(value) + " " + std::string(unit) + " (below " + number(limit) + " " + std::string(unit) + ", " +
              (load < 0 ? std::string(env.load_available ? "load unknown" : "load not available") : "load " + number(load) + " on " + std::to_string(env.cpus) + " cpus") + "): " + (held ? "held" : "over the guard"));
    if (!held) check(false, "guard of " + std::string(what) + " (below " + number(limit) + " " + std::string(unit) + ")", where);
    return held;
}

HangDeadline::HangDeadline(double seconds) noexcept : until_ns_(platform::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9)) {}

bool HangDeadline::open() const noexcept { return platform::monotonic_ns() < until_ns_; }

}  // namespace jage::test
