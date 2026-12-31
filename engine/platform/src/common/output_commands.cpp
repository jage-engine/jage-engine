// `jage docs` and `jage profile`, the core commands that write files.
#include <span>
#include <charconv>
#include <cstdio>
#include "jage/core/json.hpp"
#include "jage/platform/profile_recording.hpp"
#include <string>
#include <string_view>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/output_commands.hpp"

namespace jage::platform {
namespace {

std::string_view option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == name) return args[i + 1];
    return fallback;
}

// every registered docs section, deterministic so CI can diff it
int cmd_docs(std::span<const std::string_view> args) {
    const std::string dir(option(args, "--out", "docs/api"));
    for (const auto& section : core::docs_sections()) {
        std::string body;
        section.fn(body);
        OutputFile f;
        if (!f.open(dir + "/" + std::string(section.file)) || !f.write(body)) {
            core::emit(core::Severity::Error, "core", "docs: cannot write an output file");
            return 1;
        }
    }
    return 0;
}

int cmd_profile(std::span<const std::string_view> args) {
    if (!args.empty() && args.front() == "compare") {
        if (args.size() != 3 && args.size() != 5) return 2;
        std::int64_t allowed = 0;
        if (args.size() == 5) {
            if (args[3] != "--allow-ns" || args[4].empty()) return 2;
            const auto* last = args[4].data() + args[4].size();
            const auto parsed = std::from_chars(args[4].data(),last,allowed);
            if (parsed.ec != std::errc{} || parsed.ptr != last || allowed < 0) return 2;
        }
        Recording baseline, current;
        std::string error;
        if (!read_recording(args[1],baseline,error) || !read_recording(args[2],current,error)) {
            core::emit(core::Severity::Error,"core",error);
            return 2;
        }
        const auto comparison = compare_recordings(baseline,current,allowed);
        core::json::Array steps;
        for (const auto& step : comparison.steps)
            steps.emplace_back(core::json::Object{{"name",step.name},{"baseline_ns",step.before},{"current_ns",step.after},
                {"delta_ns",step.before < 0 || step.after < 0 ? core::json::Value() : core::json::Value(step.after-step.before)}});
        core::command_result(core::json::write(core::json::Object{{"verdict",comparison.verdict()},{"steps",std::move(steps)}}) + "\n");
        return !comparison.valid ? 2 : comparison.slower ? 1 : 0;
    }
    if (save_profile(option(args, "--out", "profile.txt"))) return 0;
    core::emit(core::Severity::Error, "core", "profile: cannot write the capture");
    return 1;
}

}  // namespace

// a capture of the profiler rings as text the CI compares against budgets
bool save_profile(std::string_view path) {
    const core::ProfilerConsumer consumer;
    const auto cap = core::capture();
    std::string text = "frame " + std::to_string(cap.frame) + " threads " + std::to_string(cap.threads) + " zones " + std::to_string(cap.zones.size()) + "\n";
    for (const auto& z : cap.zones) text += core::format_zone(z) + "\n";
    for (const auto& c : cap.counters)
        text += "counter " + std::to_string(c.thread) + " " + std::to_string(c.frame) + " " + std::string(c.subsystem) + " " + std::string(c.name) + " " +
                std::to_string(static_cast<long long>(c.value)) + "\n";
    OutputFile f;
    return f.open(path) && f.write(text);
}

void link_output_commands() noexcept {}
}  // namespace jage::platform

JAGE_COMMAND("docs", "core", "generate the reference docs of every registered section", "--out <dir>", &jage::platform::cmd_docs, None,
             {.paths = "out"});
JAGE_COMMAND("profile", "core", "write a profiler capture or compare step durations", "--out <file> | compare <baseline> <current> [--allow-ns <n>]", &jage::platform::cmd_profile, None,
             {.values = "allow-ns", .paths = "out", .start = [](auto a) -> std::size_t { return a[0] == "compare" ? 3 : 0; }});
