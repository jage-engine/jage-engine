#include "jage/core/timing.hpp"

#include <stdlib.h>
#if defined(__ANDROID__)
#include <android/api-level.h>
#include <dlfcn.h>
#endif

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/platform_lacks.hpp"
#include "jage/core/probes.hpp"

namespace jage::core {
namespace {

std::string number(double v) {
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%.6g", v);
    return buffer;
}

std::string fixed(double v, int digits) {
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%.*f", digits, v);
    return buffer;
}

std::string seconds(std::int64_t ns) { return fixed(static_cast<double>(ns) / 1e9, 1) + " s"; }

std::string load_text(const TimingEnvironment& env, double load) {
    if (load < 0) return env.load_available ? "load unknown" : "load not available";
    return "load " + fixed(load, 2) + " on " + std::to_string(env.cpus) + " cpus";
}

}  // namespace

CalmWait wait_for_calm(const TimingEnvironment& env, std::int64_t most_ns) {
    const std::int64_t begin = env.now_ns();
    CalmWait out;
    out.load = env.load();
    if (out.load < 0) {
        const std::int64_t settle = env.settle_ns < most_ns ? env.settle_ns : most_ns;
        env.sleep_ns(settle);
        out.waited_ns = env.now_ns() - begin;
        return out;
    }
    const double limit = static_cast<double>(env.cpus);
    std::int64_t calm_since = -1;
    for (;;) {
        const std::int64_t now = env.now_ns();
        out.load = env.load();
        if (out.load <= limit) {
            if (calm_since < 0) calm_since = now;
            if (now - calm_since >= env.calm_hold_ns) {
                out.calm = true;
                out.waited_ns = now - begin;
                return out;
            }
        } else {
            calm_since = -1;
        }
        if (now - begin >= most_ns) {
            out.waited_ns = now - begin;
            return out;
        }
        env.sleep_ns(env.poll_ns);
    }
}

std::string calm_wait_text(const TimingEnvironment& env, const CalmWait& wait) {
    return "waited " + seconds(wait.waited_ns) + ", " + (wait.calm ? "calm at " : "not calm at ") + load_text(env, wait.load);
}

TimingEnvironment machine_timing() {
    static std::atomic<std::int64_t> waited{0};
    TimingEnvironment env;
    env.process_waited_ns = &waited;
    env.asserted = timing_asserted();
    env.load = [] { return load_average_1min(); };
    env.report_load = [] { return load_average_1min_at_hand(); };
    env.load_available = load_average_available();
    env.cpus = std::thread::hardware_concurrency() > 0 ? std::thread::hardware_concurrency() : 1;
    env.now_ns = [] { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    env.sleep_ns = [](std::int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); };
    env.print = [](std::string_view line) { emit(Severity::Info, "timing", line); };
    return env;
}

#if defined(JAGE_PLATFORM_LACKS_LOAD_AVERAGE)
bool load_average_available() noexcept { return false; }
double load_average_1min_at_hand() noexcept { return -1.0; }
double load_average_1min() noexcept { return -1.0; }
double load_now() noexcept { return -1.0; }
#elif defined(__ANDROID__)
namespace {
using GetLoadAvgFn = int (*)(double[], int);
GetLoadAvgFn android_getloadavg() noexcept {
    static const GetLoadAvgFn fn = android_get_device_api_level() >= 29
        ? reinterpret_cast<GetLoadAvgFn>(::dlsym(RTLD_DEFAULT, "getloadavg"))
        : nullptr;
    return fn;
}
}  // namespace
bool load_average_available() noexcept { return android_getloadavg() != nullptr; }
double load_average_1min_at_hand() noexcept {
    const GetLoadAvgFn fn = android_getloadavg();
    double load[3] = {};
    return fn != nullptr && fn(load, 3) >= 1 ? load[0] : -1.0;
}
double load_average_1min() noexcept { return load_average_1min_at_hand(); }
double load_now() noexcept { return load_average_1min_at_hand(); }
#else
bool load_average_available() noexcept { return true; }
#if !defined(_WIN32)
double load_average_1min_at_hand() noexcept {
    double load[3] = {};
    return ::getloadavg(load, 3) >= 1 ? load[0] : -1.0;
}
double load_average_1min() noexcept { return load_average_1min_at_hand(); }
double load_now() noexcept { return load_average_1min_at_hand(); }
#endif
#endif

bool bound_holds(Bound kind, double value, double limit) noexcept {
    switch (kind) {
        case Bound::AtMost: return value <= limit;
        case Bound::Below: return value < limit;
        case Bound::AtLeast: return value >= limit;
        case Bound::Above: return value > limit;
    }
    return false;
}

std::string bound_text(Bound kind, double limit, std::string_view unit) {
    static constexpr const char* words[] = {"at most ", "below ", "at least ", "above "};
    std::string out = words[static_cast<int>(kind)] + number(limit);
    if (!unit.empty()) out += " " + std::string(unit);
    return out;
}

TimingVerdict judge_timing(const TimingEnvironment& env, std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure) {
    TimingVerdict v;
    const std::string head = "timing " + std::string(what) + ": ";
    const auto report = [&](const std::string& line) { env.print(line); };
    const auto env_load = [&] { return env.report_load ? env.report_load() : env.load ? env.load() : -1.0; };
    const TimingMeasure first = measure();
    v.held_first = first.held;
    const std::string tail = std::string(bound) + ", " + load_text(env, env_load());
    if (first.held) {
        report(head + first.figures + " (" + tail + "): held");
        return v;
    }
    if (!env.asserted) {
        report(head + first.figures + " (" + tail + "): over the bound, reported only (JAGE_TIMING_ASSERT=0)");
        return v;
    }
    std::int64_t most = env.calm_wait_ns;
    if (env.process_waited_ns != nullptr) {
        const std::int64_t left = env.process_wait_cap_ns - env.process_waited_ns->load();
        if (left < most) most = left > 0 ? left : 0;
    }
    v.remeasured = true;
    if (most <= 0) {
        v.capped = true;
        report(head + first.figures + " (" + tail + "): over the bound, this process has waited its " + seconds(env.process_wait_cap_ns) + " for a calm machine: measuring again at once");
    } else {
        report(head + first.figures + " (" + tail + "): over the bound, waiting for a calm machine");
        const CalmWait calm = wait_for_calm(env, most);
        v.calm = calm.calm;
        v.waited_ns = calm.waited_ns;
        if (env.process_waited_ns != nullptr) env.process_waited_ns->fetch_add(calm.waited_ns);
        report(head + calm_wait_text(env, calm) + ", measuring again");
    }
    const TimingMeasure second = measure();
    v.held_second = second.held;
    v.failed = !second.held;
    report(head + "second measurement " + second.figures + " (" + std::string(bound) + ", " + load_text(env, env_load()) + "): " + (second.held ? "held" : "over the bound again"));
    return v;
}

bool timing_holds(std::string_view what, std::string_view bound, const std::function<TimingMeasure()>& measure) {
    return !judge_timing(machine_timing(), what, bound, measure).failed;
}

bool timing_bound(std::string_view what, Bound kind, double limit, std::string_view unit, const std::function<double()>& measure) {
    const std::string text = bound_text(kind, limit, unit);
    return timing_holds(what, text, [&] {
        const double value = measure();
        return TimingMeasure{bound_holds(kind, value, limit), number(value) + (unit.empty() ? "" : " " + std::string(unit))};
    });
}

}  // namespace jage::core
