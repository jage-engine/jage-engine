// `jage test-scene`: every registered probe in turn under a time limit, a flushed line before and after each, and the JSON report.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/deadline.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

using core::Severity;

constexpr double kDefaultProbeTimeoutS = 600;
constexpr double kMaxProbeTimeoutS = 86400;
constexpr int kExitProbeTimedOut = 3;
constexpr double kMaxStallS = 60;

struct TestSceneOptions {
    std::string report;
    std::string_view subsystem;
    std::string build_profile = "desktop";
    double timeout_s = kDefaultProbeTimeoutS;
};

// The run's state, shared with the deadline's thread under `mutex`.
struct TestSceneRun {
    std::mutex mutex;
    std::string probes_json;  // the finished probes' objects, each ending in ",\n"
    int ran = 0;
    int failed = 0;
    int not_drawn = 0;
    int skipped = 0;
    std::uint64_t current = 0;  // the running probe's deadline token, 0 between probes
    core::Probe probe{};        // the running probe
    std::string report;
    std::string build_profile = "desktop";
    std::string backend;
    double timeout_s = 0;
};

std::string json_escape(std::string_view s) {
    std::string r;
    for (const char c : s) {
        if (c == '"' || c == '\\') r += '\\';
        r += c;
    }
    return r;
}

int usage_error(std::string_view message) {
    core::emit(Severity::Error, "platform", "test-scene: " + std::string(message));
    return 2;
}

// 0 when the arguments are a run, 2 (usage) otherwise.
int parse_test_scene(std::span<const std::string_view> args, TestSceneOptions& out) {
    bool headless = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--headless") {
            headless = true;
            continue;
        }
        if (a != "--report" && a != "--subsystem" && a != "--profile" && a != "--probe-timeout") return usage_error("unknown argument " + std::string(a));
        if (i + 1 == args.size()) return usage_error(std::string(a) + " needs a value");
        const std::string_view value = args[++i];
        if (a == "--report") {
            out.report = std::string(value);
        } else if (a == "--subsystem") {
            out.subsystem = value;
        } else if (a == "--profile") {
            if (value.empty()) return usage_error("--profile takes a non-empty profile name");
            for (const char ch : value) {
                const auto u = static_cast<unsigned char>(ch);
                if (u <= 0x20u || u == 0x7Fu || ch == '"' || ch == '\\' || ch == '/')
                    return usage_error("--profile contains an invalid character");
            }
            out.build_profile = std::string(value);
        } else {
            double s = 0;
            if (!core::json::read_number(value, s) || s < 0 || s > kMaxProbeTimeoutS)
                return usage_error("--probe-timeout takes the seconds one probe may run, from 0 (no limit) to 86400");
            out.timeout_s = s;
        }
    }
    if (!headless) return usage_error("only --headless exists until the editor profile has a window");
    return 0;
}

std::string probe_json(const core::Probe& p, bool ok, std::int64_t ns, bool timed_out, std::span<const core::ProbeMetric> metrics = {}, std::string_view not_drawn = {}, std::string_view skipped = {}) {
    std::string out = "    {\"subsystem\": \"" + json_escape(p.subsystem) + "\", \"name\": \"" + json_escape(p.name) + "\", \"ok\": " + (ok ? "true" : "false") +
                      ", \"ns\": " + std::to_string(ns) + (timed_out ? ", \"timed_out\": true" : "");
    if (!not_drawn.empty()) out += ", \"not_drawn\": \"" + json_escape(not_drawn) + "\"";
    if (!skipped.empty()) out += ", \"skipped\": \"" + json_escape(skipped) + "\"";
    if (!metrics.empty()) {
        out += ", \"detail\": {";
        for (std::size_t i = 0; i < metrics.size(); ++i) {
            if (i != 0) out += ", ";
            out += "\"" + json_escape(metrics[i].key) + "\": ";
            if (metrics[i].is_text) out += "\"" + json_escape(metrics[i].text) + "\"";
            else out += std::to_string(metrics[i].value);
        }
        out += "}";
    }
    out += "},\n";
    return out;
}

constexpr std::string_view host_platform_name() noexcept {
#if defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#elif defined(__ANDROID__)
    return "android";
#else
    return "linux";
#endif
}

std::string report_json(const TestSceneRun& r) {
    std::string probes = r.probes_json;
    if (!probes.empty()) probes.erase(probes.size() - 2, 1);  // the last object's comma
    const std::string backend_line = r.backend.empty() ? std::string() : ("\n  \"backend\": \"" + json_escape(r.backend) + "\",");
    return "{\n  \"profile\": \"" + std::string(core::profile_name()) + "\",\n  \"build_profile\": \"" + json_escape(r.build_profile) +
           "\",\n  \"platform\": \"" + std::string(host_platform_name()) + "\"," + backend_line + "\n  \"engine\": \"" + json_escape(core::version_string()) +
           "\",\n  \"commit\": \"" + json_escape(core::build_commit()) + "\",\n  \"probes\": [\n" + probes + "  ],\n  \"ran\": " +
           std::to_string(r.ran) + ",\n  \"failed\": " + std::to_string(r.failed) + ",\n  \"not_drawn\": " + std::to_string(r.not_drawn) + ",\n  \"skipped\": " + std::to_string(r.skipped) + "\n}\n";
}

// "  ok   renderer/water 1.84 s", flushed at once so a run that is ended shows how far it came.
void print_probe_line(std::string_view tag, const core::Probe& p, const std::int64_t* ns, std::string_view reason = {}) {
    if (ns == nullptr) {
        std::printf("  %-4.*s %.*s/%.*s\n", static_cast<int>(tag.size()), tag.data(), static_cast<int>(p.subsystem.size()), p.subsystem.data(),
                    static_cast<int>(p.name.size()), p.name.data());
    } else {
        const long long centis = static_cast<long long>(*ns / 10'000'000);
        std::printf("  %-4.*s %.*s/%.*s %lld.%02lld s%s%.*s\n", static_cast<int>(tag.size()), tag.data(), static_cast<int>(p.subsystem.size()),
                    p.subsystem.data(), static_cast<int>(p.name.size()), p.name.data(), centis / 100, centis % 100,
                    reason.empty() ? "" : ": ", static_cast<int>(reason.size()), reason.data());
    }
    std::fflush(stdout);
}

// "229 probes, 0 failed", with ", 57 not drawn" and ", 5 skipped" when some were.
std::string summary(const TestSceneRun& r) {
    return std::to_string(r.ran) + " probes, " + std::to_string(r.failed) + " failed" + (r.not_drawn == 0 ? std::string() : ", " + std::to_string(r.not_drawn) + " not drawn") +
           (r.skipped == 0 ? std::string() : ", " + std::to_string(r.skipped) + " skipped");
}

// The deadline's thread: the probe cannot be unwound, so the run ends here, the report first and the diagnostic sink last.
void probe_timed_out(std::uint64_t token, std::int64_t ns, void* user) {
    auto& r = *static_cast<TestSceneRun*>(user);
    const std::lock_guard lock(r.mutex);
    if (token != r.current) return;  // the probe returned and printed its result before this expiry took the lock
    const core::Probe p = r.probe;
    r.probes_json += probe_json(p, false, ns, true);
    ++r.ran;
    ++r.failed;
    const bool written = r.report.empty() || write_text(r.report, report_json(r));
    print_probe_line("TIME", p, &ns);
    std::printf("%s, 1 over its time limit\n", summary(r).c_str());
    std::fflush(stdout);
    const std::string what = "test-scene: probe " + std::string(p.subsystem) + "/" + std::string(p.name) + " passed its time limit of " +
                             core::json::shortest_number(r.timeout_s) + " s";
    // a host whose sink only queues (Python, the editor) would end without a word: one line on the process's stderr names the probe
    std::fprintf(stderr, "%s; the process ends with exit 3\n", what.c_str());
    std::fflush(stderr);
    if (!written) core::emit(Severity::Error, "platform", "test-scene: cannot write the report");
    core::emit(Severity::Error, "platform", what);
    exit_now(kExitProbeTimedOut);
}

int cmd_test_scene(std::span<const std::string_view> args) {
    TestSceneOptions opts;
    if (const int usage = parse_test_scene(args, opts); usage != 0) return usage;
    TestSceneRun run;
    run.report = opts.report;
    run.build_profile = opts.build_profile;
    run.timeout_s = opts.timeout_s;
    const std::int64_t limit_ns = opts.timeout_s > 0 ? std::max<std::int64_t>(1, static_cast<std::int64_t>(opts.timeout_s * 1e9)) : 0;
    {
        Deadline deadline(&probe_timed_out, &run);
        bool warned = false;
        for (const core::Probe& p : core::probes()) {
            if (!opts.subsystem.empty() && p.subsystem != opts.subsystem) continue;
            std::uint64_t token = 0;
            {
                const std::lock_guard lock(run.mutex);
                print_probe_line("run", p, nullptr);
                token = limit_ns > 0 ? deadline.arm(limit_ns) : 0;
                run.current = token;
                run.probe = p;
            }
            if (limit_ns > 0 && token == 0 && !warned) {
                core::emit(Severity::Warning, "platform", "test-scene: no deadline thread, the probes run without a time limit");
                warned = true;
            }
            const core::ProbeRun result = core::run_probe(p);
            {
                const std::lock_guard lock(run.mutex);
                run.current = 0;
                for (const core::ProbeMetric& m : result.metrics) {
                    if (m.key == "backend" && m.is_text && !m.text.empty()) run.backend = m.text;
                }
                const bool drawn = result.not_drawn.empty(), held = result.skipped.empty();
                run.probes_json += probe_json(p, result.ok && drawn && held, result.ns, false, result.metrics, result.not_drawn, drawn ? std::string_view(result.skipped) : std::string_view());
                ++run.ran;
                if (!result.ok) ++run.failed;
                else if (!drawn) ++run.not_drawn;
                else if (!held) ++run.skipped;
                print_probe_line(!result.ok ? "FAIL" : !drawn ? "NOT DRAWN" : held ? "ok" : "SKIPPED", p, &result.ns, drawn ? result.skipped : result.not_drawn);
            }
            deadline.disarm(token);
        }
    }
    if (!run.report.empty() && !write_text(run.report, report_json(run))) {
        core::emit(Severity::Error, "platform", "test-scene: cannot write the report");
        return 1;
    }
    if (run.ran == 0) core::emit(Severity::Error, "platform", "test-scene: no probe ran");
    std::printf("%s\n", summary(run).c_str());
    const bool lacks_device = run.not_drawn != 0 && graphics_device_declared();
    if (lacks_device) core::emit(Severity::Error, "platform", "test-scene: " + std::to_string(run.not_drawn) + " of " + std::to_string(run.ran) + " probes got no graphics device on a machine that has one: each NOT DRAWN line says why");
    return (run.ran == 0 || run.failed != 0 || lacks_device) ? 1 : 0;
}

struct Expiries {
    std::atomic<int> count{0};
    std::atomic<std::uint64_t> last{0};
};

void count_expiry(std::uint64_t token, std::int64_t, void* user) {
    auto& e = *static_cast<Expiries*>(user);
    e.last.store(token);
    e.count.fetch_add(1);
}

// The deadline expires once with its token past the limit, never once disarmed in time; JAGE_TEST_SCENE_STALL_S then stalls, for cli.test_scene_timeout.
bool probe_deadline() {
    constexpr std::int64_t kLimitNs = 2'000'000;
    Expiries late, early;
    std::uint64_t late_token = 0, early_token = 0;
    {
        Deadline d(&count_expiry, &late);
        late_token = d.arm(kLimitNs);
        for (int waited_ms = 0; late_token != 0 && late.count.load() == 0 && waited_ms < 10'000; ++waited_ms) sleep_ns(1'000'000);
        sleep_ns(2 * kLimitNs);
        d.disarm(late_token);
    }
    bool fresh_tokens = false;
    {
        Deadline d(&count_expiry, &early);
        early_token = d.arm(10'000'000'000);
        d.disarm(early_token);
        const std::uint64_t again = d.arm(10'000'000'000);
        d.disarm(again);
        fresh_tokens = early_token != 0 && again > early_token;
    }
    const bool ok = late_token != 0 && late.count.load() == 1 && late.last.load() == late_token && fresh_tokens && early.count.load() == 0;
    if (!ok) core::emit(Severity::Error, "platform", "deadline: a limit that passed did not expire exactly once with its token, or a disarmed one expired");
    std::string stall;
    double stall_s = 0;
    if (get_env("JAGE_TEST_SCENE_STALL_S", stall) && core::json::read_number(stall, stall_s) && stall_s > 0)
        sleep_ns(static_cast<std::int64_t>(std::min(stall_s, kMaxStallS) * 1e9));
    return ok;
}

}  // namespace
}  // namespace jage::platform

JAGE_COMMAND("test-scene", "platform",
             "run the full-feature test scene: a flushed line before and after each probe, each probe under --probe-timeout seconds (default 600, 0 for "
             "none); exit 1: a probe failed, or one got no graphics device (NOT DRAWN) on a machine declared to have one; a probe whose test data an installed engine does not hold is SKIPPED and no failure; exit 3: a probe passed its time limit, and the process ends with its report written, also an MCP server or a Python session that runs it",
             "--headless [--report <file>] [--subsystem <name>] [--profile <name>] [--probe-timeout <seconds>]", &jage::platform::cmd_test_scene, None,
             {.values = "subsystem profile probe-timeout", .paths = "report", .flags = "headless"});
JAGE_TEST_SCENE_PROBE("deadline", "platform", &jage::platform::probe_deadline);
