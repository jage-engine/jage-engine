// jage build's shader census and the check of a built folder's shader pack (manual 28, "Precompiled shaders").
#include "shader_census.hpp"
#include "jage/core/platform_lacks.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
#include <csignal>
#endif
#include <cstdlib>
#include <functional>
#include <memory>
#include <set>

#include "jage/core/diagnostics.hpp"
#include "jage/core/work.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shaders/target.hpp"
#include "jage/shaders/library_filter.hpp"

namespace jage::build::detail {
namespace {

using core::json::Type;
using core::json::Value;

std::string scratch_directory(std::string_view what) {
    static std::atomic<std::uint32_t> n{0};
    return platform::join(platform::process_temp_directory(), std::to_string(n.fetch_add(1)) + "-" + std::string(what));
}

// The census's children write into it: below the project, which a build started by an MCP call hands them, not in this process's own temp folder.
std::string census_directory(std::string_view project) {
    static std::atomic<std::uint32_t> n{0};
    constexpr std::string_view kName = "census-run-";
    const std::string below = platform::join(project, "cache/build");
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(below, entries))
        for (const platform::FileInfo& e : entries) {
            if (!e.directory || e.link || !e.name.starts_with(kName)) continue;
            std::uint32_t pid = 0;
            const char* end = e.name.data() + e.name.size();
            const std::from_chars_result r = std::from_chars(e.name.data() + kName.size(), end, pid);
            if (r.ec == std::errc() && r.ptr != end && *r.ptr == '-' && !platform::process_alive(pid)) (void)platform::remove_directory(platform::join(below, e.name));  // of a build that was ended
        }
    return platform::absolute_path(platform::join(below, std::string(kName) + std::to_string(platform::current_process_id()) + "-" + std::to_string(n.fetch_add(1))));
}

std::string describe(const CensusRun& r) {
    std::string s = r.scene.empty() ? "the boot scenes" : "scene " + r.scene;
    if (!r.tier.empty()) s += " at tier " + r.tier;
    if (!r.input.empty()) s += " with " + std::string(platform::file_name(r.input));
    if (r.test_scene) s += " as the renderer's test scene";
    return s + ", " + std::to_string(r.frames) + " frames";
}

// The run's options of a player, `jage play` and a built one alike.
void run_arguments(const CensusRun& r, std::vector<std::string>& args) {
    args.insert(args.end(), {"--offscreen", "--shader-census", "--frames", std::to_string(r.frames), "--fixed-hz", "60", "--audio-device", "none"});
    if (!r.scene.empty()) args.insert(args.end(), {"--scene", r.scene});
    if (!r.tier.empty()) args.insert(args.end(), {"--tier", r.tier});
    if (!r.input.empty()) args.insert(args.end(), {"--input", r.input});
    if (r.test_scene) args.emplace_back("--test-scene");
}

std::string failure_output(const platform::ProcessResult& pr) {
    constexpr std::string_view kPass = "renderer: the full-screen program ";
    // Play lists the same error as an issue on stdout. Keep the unabridged diagnostic from stderr.
    const std::string text = pr.stderr_text.contains(kPass) ? pr.stderr_text : pr.stdout_text + pr.stderr_text;
    if (text.size() <= 2000) return text;
    const auto start = text.size() - 2000;
    std::string early;
    for (auto at = text.find(kPass); at < start; at = text.find(kPass, at + kPass.size())) {
        const auto end = text.find('\n', at);
        if (end >= start) return early + "..." + text.substr(at);
        early += text.substr(at, end - at + 1);
    }
    return early + "..." + text.substr(start);
}

// The census's variables are the child's alone: the editor and the MCP server build in process, beside threads that read the environment.
// `data` is the game's data and cache for this run alone, so no run reads the developer's preferences or another run's saves.
bool run(std::string_view program, const std::vector<std::string>& args, std::string_view cache, std::string_view data, std::string_view proven, const platform::ProcessWatch& watch, platform::ProcessResult& pr) {
    std::vector<std::string_view> views(args.begin(), args.end());
    const std::pair<std::string, std::string> environment[] = {{"JAGE_BATCH", "1"}, {"JAGE_SHADER_CACHE", std::string(cache)}, {"JAGE_GAME_DATA_DIR", std::string(data)}, {"JAGE_PROVEN_PIPELINES", std::string(proven)}};
    return platform::run_watched(platform::ProgramClass::ProjectCode, program, views, watch, pr, {}, environment);
}

// A run of the built player whose user folders (its log among them) are `home`, on every platform's variables for them; its compiled pipelines alone are this user's.
bool run_at_home(std::string_view program, const std::vector<std::string>& args, std::string_view cache, std::string_view home, std::string_view proven, const platform::ProcessWatch& watch,
                 platform::ProcessResult& pr) {
    std::vector<std::string_view> views(args.begin(), args.end());
    const std::string h(home);
    // a confined build's player reaches no cache of the user from its own home, so it keeps one there
    const std::string user_cache = platform::confined() ? std::string() : platform::absolute_path(rhi::pipeline_cache_root());
    const std::pair<std::string, std::string> environment[] = {{"JAGE_BATCH", "1"}, {"JAGE_SHADER_CACHE", std::string(cache)}, {"HOME", h},
                                                                {"XDG_DATA_HOME", platform::join(h, "data")}, {"XDG_CACHE_HOME", platform::join(h, "cache")},
                                                                {"JAGE_USER_CACHE_DIR", platform::join(h, "cache")}, {"JAGE_USER_DATA_DIR", ""}, {"JAGE_GAME_DATA_DIR", ""},
                                                                {"APPDATA", platform::join(h, "AppData/Roaming")}, {"LOCALAPPDATA", platform::join(h, "AppData/Local")},
                                                                {"JAGE_PIPELINE_CACHE", user_cache}, {"JAGE_PROVEN_PIPELINES", std::string(proven)}};
    return platform::run_watched(platform::ProgramClass::ProjectCode, program, views, watch, pr, {}, environment);
}

std::string gib(std::uint64_t bytes) {
    const std::uint64_t tenths = (bytes * 10 + (std::uint64_t{1} << 29)) >> 30;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " GiB";
}

std::string seconds(std::int64_t ms) { return std::to_string(ms / 1000) + " s"; }

void note_steps(const platform::ProcessResult& pr, ChildSteps* steps) {
    if (steps != nullptr && pr.longest_step_ms > steps->longest_ms) { steps->longest_ms = pr.longest_step_ms; steps->longest = pr.longest_step; }
}

// every file below `from` copied to the same place below `to`
void copy_tree(const std::string& from, const std::string& to) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(from, entries) || !platform::create_directories(to)) return;
    for (const platform::FileInfo& e : entries) {
        const std::string a = platform::join(from, e.name), b = platform::join(to, e.name);
        if (e.directory) { copy_tree(a, b); continue; }
        std::vector<std::uint8_t> bytes;
        if (platform::read_file(a, bytes)) (void)platform::write_file(b, bytes);
    }
}

// a Windows exit code as its NTSTATUS reads: 0xC0000005
[[maybe_unused]] std::string hex_status(std::uint32_t code) {
    constexpr char kDigits[] = "0123456789ABCDEF";
    std::string s = "0x";
    for (int shift = 28; shift >= 0; shift -= 4) s += kDigits[(code >> shift) & 0xFu];
    return s;
}

// "exit code 3", "exit code 0xC0000005" on Windows, or "killed by signal 9 (SIGKILL)", with the peak resident memory
std::string ending(const platform::ProcessResult& pr) {
    std::string s;
    if (pr.signal != 0) {
        s = "killed by signal " + std::to_string(pr.signal);
#if !defined(_WIN32) && !defined(JAGE_PLATFORM_LACKS_SIGNALS)
        const std::pair<int, std::string_view> names[] = {{SIGHUP, "SIGHUP"}, {SIGINT, "SIGINT"}, {SIGQUIT, "SIGQUIT"}, {SIGILL, "SIGILL"}, {SIGTRAP, "SIGTRAP"},
                                                          {SIGABRT, "SIGABRT"}, {SIGFPE, "SIGFPE"}, {SIGKILL, "SIGKILL"}, {SIGBUS, "SIGBUS"}, {SIGSEGV, "SIGSEGV"},
                                                          {SIGPIPE, "SIGPIPE"}, {SIGALRM, "SIGALRM"}, {SIGTERM, "SIGTERM"}, {SIGXCPU, "SIGXCPU"}};
        for (const auto& [n, name] : names)
            if (n == pr.signal) s += " (" + std::string(name) + ")";
#endif
    } else {
        s = "exit code " + std::to_string(pr.exit_code);
#if defined(_WIN32)
        // a crash ends with an NTSTATUS error, which reads negative as an int
        if (const std::uint32_t code = static_cast<std::uint32_t>(pr.exit_code); code >= 0xC0000000u) s = "exit code " + hex_status(code);
#endif
    }
    s += ", peak resident " + std::to_string(pr.peak_resident_bytes / (1024 * 1024)) + " MiB";
#if !defined(_WIN32) && !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    // the kernel ends a process that way when its container's memory is used up
    if (const platform::MemoryAllowance memory = platform::memory_allowance(); pr.signal == SIGKILL && !pr.stalled && pr.watch_error.empty() && memory.limited()) s += " in a container that may hold " + gib(memory.limit);
#endif
    return s;
}

// How a census run that did not end with 0 went, as the message says it: `ending`, and after SIGKILL who sends it without a word.
std::string failed_text(const platform::ProcessResult& pr) {
    std::string s = (pr.signal != 0 ? "was " : "ended with ") + ending(pr);
#if !defined(_WIN32) && !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    if (pr.signal == SIGKILL) s += " (nothing of the build sent it: the system or the memory limit of its container may have ended the run)";
#endif
    return s;
}

// How a child the watch ended went: the signal on POSIX, TerminateProcess on Windows, or still there after it.
std::string ended_text(const platform::ProcessResult& pr) {
    if (pr.outlived_kill) return "still there 10 s after it was ended";
#if defined(_WIN32)
    return "ended by TerminateProcess, peak resident " + std::to_string(pr.peak_resident_bytes / (1024 * 1024)) + " MiB";
#else
    return ending(pr);
#endif
}

// "made no progress for 300 s and was ended (process 4711, 512 s after it started, ...); its last step, at 212 s, was "pipeline Lit""
std::string stall_text(const platform::ProcessResult& pr, std::int64_t stall_ms) {
    std::string s = pr.stalled ? "made no progress for " + seconds(stall_ms) + " and was ended" : "was ended because " + pr.watch_error;
    s += " (process " + std::to_string(pr.pid) + ", " + seconds(pr.ran_ms) + " after it started, " + ended_text(pr) + ")";
    if (pr.last_step.empty()) s += "; it wrote no step after it started";
    else s += "; its last step, at " + seconds(pr.last_step_ms) + ", was \"" + pr.last_step + "\"";
    return s;
}

bool watch_ended(const platform::ProcessResult& pr) { return pr.stalled || !pr.watch_error.empty(); }

// A child that had told its result and still stood a stall limit later: its files are whole, so the build goes on with them, also when the child outlives its end.
void note_ended_done(const std::string& run_name, const platform::ProcessResult& pr, std::int64_t stall_ms) {
    if (!pr.ended_done) return;
    core::emit(core::Severity::Warning, "build", run_name + " had written its results with exit code " + std::to_string(pr.exit_code) + ", still stood " + seconds(stall_ms) + " later and was ended (process " +
                                                     std::to_string(pr.pid) + ", " + seconds(pr.ran_ms) + " after it started" +
                                                     (pr.outlived_kill ? ", " + ended_text(pr) + ": it may still hold its files)" : ")"));
}

// What a child left: its command line, how it ended, its streams, and its steps beside them.
void keep_run(const std::string& folder, const std::string& name, const std::string& program, const std::vector<std::string>& args, const platform::ProcessResult& pr,
              const std::string& steps_file) {
    if (!platform::create_directories(folder)) return;
    std::string args_text;
    for (const std::string& a : args) args_text += " " + a;
    const std::string end = pr.stalled ? "ended after no step for its stall limit (" + ended_text(pr) + ")" : !pr.watch_error.empty() ? "ended because " + pr.watch_error + " (" + ended_text(pr) + ")" : ending(pr);
    (void)platform::write_text(platform::join(folder, "run" + name + ".txt"), program + args_text + "\n" + end + "\n--- stdout\n" + pr.stdout_text + "--- stderr\n" + pr.stderr_text);
    std::string steps;
    if (platform::read_text(steps_file, steps)) (void)platform::write_text(platform::join(folder, "steps" + name + ".txt"), steps);
    std::vector<std::uint8_t> bytes;
    if (!pr.stacks_file.empty() && platform::read_file(pr.stacks_file, bytes)) (void)platform::write_file(platform::join(folder, "stacks" + name + ".txt"), bytes);
    if (!pr.stacks_dump.empty() && platform::read_file(pr.stacks_dump, bytes)) (void)platform::write_file(platform::join(folder, "stacks" + name + ".dmp"), bytes);
}

// Where keep_run put the stacks of a child the watch ended, for the build's message.
std::string stacks_text(const std::string& folder, const std::string& name, const platform::ProcessResult& pr) {
    std::string s;
    if (!pr.stacks_file.empty()) s = "; the stacks of its threads are in " + platform::join(folder, "stacks" + name + ".txt");
    if (!pr.stacks_dump.empty()) s += (s.empty() ? "; its dump is " : ", its dump is ") + platform::join(folder, "stacks" + name + ".dmp");
    if (!pr.stacks_error.empty()) s += "; missing of its stacks: " + pr.stacks_error;
    return s;
}

// Calls `play` for the runs in order, `players` at a time on threads; a false answer starts no further run.
void play_runs(std::size_t from, std::size_t count, std::size_t players, const std::function<bool(std::size_t)>& play) {
    struct Queue {
        const std::function<bool(std::size_t)>& play;
        std::size_t count;
        std::atomic<std::size_t> next;
        std::atomic<bool> stop{false};
        static void work(void* self) {
            auto& q = *static_cast<Queue*>(self);
            // a run once taken plays, so every run before a failed one has its result
            while (!q.stop) {
                const std::size_t i = q.next++;
                if (i >= q.count) return;
                if (!q.play(i)) q.stop = true;
            }
        }
    } queue{play, count, from};
    std::vector<platform::ThreadHandle> threads(players - 1);
    for (platform::ThreadHandle& t : threads) if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &Queue::work, &queue, t)) break;
    Queue::work(&queue);
    for (platform::ThreadHandle& t : threads) if (t.joinable) platform::join_thread(t);
}

}  // namespace

std::size_t census_players(std::size_t runs, std::uint64_t peak_bytes, std::uint64_t memory_bytes, std::size_t threads) noexcept {
    const std::uint64_t fit = peak_bytes == 0 ? 1 : std::clamp<std::uint64_t>(memory_bytes / 2 / peak_bytes, 1, kMostCensusPlayers);
    return std::clamp<std::size_t>(threads / 4, 1, std::clamp<std::size_t>(runs, 1, static_cast<std::size_t>(fit)));
}
std::size_t census_players(std::size_t runs, std::uint64_t peak_bytes) noexcept { return census_players(runs, peak_bytes, platform::memory_allowance().bytes(), platform::usable_threads()); }

std::string allowance_text(const platform::MemoryAllowance& memory, const platform::CpuAllowance& cpus) {
    std::string s = memory.bytes() == 0 ? "an unknown amount of memory" : gib(memory.bytes()) + " of memory";
    if (memory.limited()) s += " (its container's limit" + (memory.physical != 0 ? ", the machine has " + gib(memory.physical) : std::string()) + ")";
    return s + " and " + std::to_string(platform::usable_threads(cpus)) + " of " + std::to_string(cpus.hardware) + " CPUs";
}

std::span<const std::pair<rhi::Format, rhi::Format>> frame_formats(rhi::TargetLimits limits) noexcept {
    static constexpr std::pair<rhi::Format, rhi::Format> kVulkanCore[] = {{rhi::Format::BGRA8Unorm, rhi::Format::RGBA8Unorm}, {rhi::Format::BGRA8Srgb, rhi::Format::RGBA8Srgb}};
    if (limits != rhi::TargetLimits::None) return kVulkanCore;
    return {};
}

std::string_view article(std::string_view name) noexcept { return !name.empty() && std::string_view("aeiouAEIOU").find(name[0]) != std::string_view::npos ? "an" : "a"; }

bool census_plan(std::string_view platform, const CensusTraits& traits, std::string_view graphics, std::string_view host, bool device, CensusPlan& plan, std::string& error) {
    plan = CensusPlan::None;
    if (graphics == "none") return true;
    const std::string name(platform), a(article(platform));
    if (traits.retarget) {
        if (!device) { error = a + " " + name + " client's shader census plays on this machine's graphics device: " + rhi::no_native_device_message(); return false; }
        plan = CensusPlan::Retarget;
        return true;
    }
    if (!traits.refused.empty()) { error = a + " " + name + " client's shaders " + traits.refused; return false; }
    if (platform != host) { error = a + " " + name + " client's shaders are compiled by a census on " + name + ": build it there"; return false; }
    if (!device) { error = a + " " + name + " client needs a graphics device for its shader census: " + rhi::no_native_device_message(); return false; }
    plan = CensusPlan::Play;
    return true;
}

bool retarget_of(const CensusTraits& traits, shaders::Target& target, rhi::TargetLimits& limits, std::string& error) {
    if (!shaders::parse_target(traits.target, target)) { error = "the census retargets to an unknown shader target " + std::string(traits.target); return false; }
    limits = rhi::TargetLimits::None;
    if (!traits.limits.empty() && !rhi::parse_target_limits(traits.limits, limits)) { error = "the census plays within unknown target limits " + std::string(traits.limits); return false; }
    return true;
}

bool graphics_device_present() {
    rhi::DeviceDesc dd;
    dd.name = "jage-build-census";
    const std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    return dev != nullptr && dev->capabilities().backend != rhi::Backend::Null;
}

bool census_table(std::string_view name, std::string& error) {
    const shaders::TargetInfo* const target = shaders::target_for_graphics(rhi::backend_name(rhi::native_backend()));
    std::vector<rhi::DeviceTable> tables;
    if (target != nullptr && !rhi::engine_device_tables(target->code, tables, error)) return false;
    std::string held;
    for (const rhi::DeviceTable& t : tables) {
        if (t.capabilities.device_name == name) return true;
        held += (held.empty() ? "" : ", ") + t.capabilities.device_name;
    }
    error = "the engine has no table of a device " + std::string(name) + " for this system" + (held.empty() ? "" : ", it has " + held);
    return false;
}

bool census_runs(const Value* spec, std::string_view project, const std::vector<std::string>& other_scenes, const std::vector<std::string>& presets, std::vector<CensusRun>& runs,
                 std::vector<std::vector<std::string>>& keywords, std::string& error, std::vector<std::string>* flipped_materials) {
    runs.clear();
    keywords.clear();
    if (flipped_materials != nullptr) flipped_materials->clear();
    const platform::ResolvedRoot root{std::string(project)};
    std::uint64_t frames = 3;
    std::vector<std::string> tiers = presets;
    std::string preset_names;
    for (const std::string& t : presets) preset_names += (preset_names.empty() ? "" : ", ") + t;
    const auto known = [&](const std::string& t) { return std::find(presets.begin(), presets.end(), t) != presets.end(); };
    const auto count = [&](const Value& v, const char* what, std::uint64_t& out) {
        if (v.type() != Type::Int || v.as_int() < 1) { error = std::string("build.shader_census ") + what + " is a count of 1 or more"; return false; }
        out = static_cast<std::uint64_t>(v.as_int());
        return true;
    };
    const Value* declared = nullptr;
    std::set<std::string> skipped;
    bool scripted_only = false;
    if (spec != nullptr) {
        if (spec->type() != Type::Object) { error = "build.shader_census is an object"; return false; }
        for (const auto& [k, v] : spec->as_object()) {
            if (k == "frames") { if (!count(v, "frames", frames)) return false; }
            else if (k == "tiers") {
                tiers.clear();
                if (v.type() != Type::Array) { error = "build.shader_census tiers is a list of the profile's quality tiers (" + preset_names + ")"; return false; }
                for (const Value& t : v.as_array()) {
                    if (!known(t.as_string())) { error = "build.shader_census tiers names " + t.as_string() + ", not one of the profile's quality tiers (" + preset_names + ")"; return false; }
                    if (std::find(tiers.begin(), tiers.end(), t.as_string()) != tiers.end()) { error = "build.shader_census tiers names " + t.as_string() + " twice"; return false; }
                    tiers.push_back(t.as_string());
                }
                // the census covers every tier the build ships: a list without one would ship its variants unrequested
                for (const std::string& shipped : presets)
                    if (std::find(tiers.begin(), tiers.end(), shipped) == tiers.end()) { error = "build.shader_census tiers leaves out " + shipped + ": the census plays every quality tier the profile ships (" + preset_names + ")"; return false; }
            } else if (k == "runs") {
                if (v.type() != Type::Array) { error = "build.shader_census runs is a list"; return false; }
                declared = &v;
            } else if (k == "skip_scenes") {
                if (v.type() != Type::Array) { error = "build.shader_census skip_scenes is a list of scene names"; return false; }
                for (const Value& item : v.as_array()) {
                    if (item.type() != Type::String || item.as_string().empty()) { error = "build.shader_census skip_scenes needs a scene name"; return false; }
                    const std::string& name = item.as_string();
                    if (std::ranges::find(other_scenes, name) == other_scenes.end()) {
                        error = "build.shader_census skip_scenes names " + name + ", which is not a shipped scene with a run of its own";
                        return false;
                    }
                    if (!skipped.insert(name).second) { error = "build.shader_census skip_scenes names " + name + " twice"; return false; }
                }
            } else if (k == "scripted_only") {
                if (v.type() != Type::Bool) { error = "build.shader_census scripted_only is true or false"; return false; }
                scripted_only = v.as_bool();
            } else if (k == "keywords") {
                const char* const what = "build.shader_census keywords is a list of keyword sets, each a list of keyword names (\"!name\" switches one off)";
                if (v.type() != Type::Array) { error = what; return false; }
                for (const Value& set : v.as_array()) {
                    if (set.type() != Type::Array || set.as_array().empty()) { error = what; return false; }
                    std::vector<std::string> names;
                    for (const Value& name : set.as_array()) {
                        if (name.type() != Type::String || name.as_string().empty() || name.as_string() == "!") { error = what; return false; }
                        names.push_back(name.as_string());
                    }
                    keywords.push_back(std::move(names));
                }
            } else if (k == "flipped_materials") {
                const char* const what = "build.shader_census flipped_materials is a list of unique 16-hex-digit material asset ids";
                if (v.type() != Type::Array) { error = what; return false; }
                std::set<std::string> seen;
                for (const Value& item : v.as_array()) {
                    if (item.type() != Type::String || item.as_string().size() != 16) { error = what; return false; }
                    std::string norm;
                    norm.reserve(16);
                    for (const char ch : item.as_string()) {
                        if (ch >= '0' && ch <= '9') norm.push_back(ch);
                        else if (ch >= 'a' && ch <= 'f') norm.push_back(ch);
                        else if (ch >= 'A' && ch <= 'F') norm.push_back(static_cast<char>(ch - 'A' + 'a'));
                        else { error = what; return false; }
                    }
                    if (!seen.insert(norm).second) { error = "build.shader_census flipped_materials names " + norm + " twice"; return false; }
                }
                if (flipped_materials != nullptr) flipped_materials->assign(seen.begin(), seen.end());
            } else { error = "build.shader_census has no member " + k + " (frames, tiers, runs, skip_scenes, scripted_only, keywords, flipped_materials)"; return false; }
        }
    }
    if (tiers.empty()) tiers.emplace_back();
    if (scripted_only) {
        if (spec->find("skip_scenes") != nullptr) { error = "build.shader_census scripted_only cannot be combined with skip_scenes"; return false; }
        if (declared == nullptr || declared->as_array().empty()) { error = "build.shader_census scripted_only needs at least one entry in runs"; return false; }
    } else {
        for (const std::string& tier : tiers) runs.push_back(CensusRun{{}, tier, {}, frames, {}});
        for (const std::string& scene : other_scenes)
            if (!skipped.contains(scene))
                for (const std::string& tier : tiers) runs.push_back(CensusRun{scene, tier, {}, frames, {}});
    }
    if (declared != nullptr) {
        for (const Value& r : declared->as_array()) {
            if (r.type() != Type::Object) { error = "build.shader_census runs holds objects"; return false; }
            CensusRun run;
            run.frames = frames;
            for (const auto& [k, v] : r.as_object()) {
                if (k == "frames") { if (!count(v, "run frames", run.frames)) return false; }
                else if (k == "scene") {
                    if (v.type() != Type::String) { error = "build.shader_census run scene needs a scene name"; return false; }
                    run.scene = v.as_string();
                } else if (k == "tier") {
                    run.tier = v.as_string();
                    if (!known(run.tier)) { error = "build.shader_census run tier names " + run.tier + ", not one of the profile's quality tiers (" + preset_names + ")"; return false; }
                } else if (k == "input") {
                    std::string rel, why;
                    if (!platform::fold_relative(v.as_string(), rel, why) || rel.find(':') != std::string::npos) { error = "build.shader_census run input names " + v.as_string() + ", not a file inside the project"; return false; }
                    if (std::string checked; !root.inside(rel, checked, why)) { error = "build.shader_census run input: " + why; return false; }
                    run.input = platform::join(project, rel);
                    if (!platform::exists(run.input)) { error = "build.shader_census run input " + rel + " does not exist"; return false; }
                } else if (k == "arguments") {
                    if (v.type() != Type::Array) { error = "build.shader_census run arguments is a list of strings"; return false; }
                    for (const Value& a : v.as_array()) run.arguments.push_back(a.as_string());
                } else if (k == "test_scene") {
                    if (v.type() != Type::Bool) { error = "build.shader_census run test_scene is true or false"; return false; }
                    if (v.as_bool() && !renderer::preview_stages.find("reference")) { error = "build.shader_census runs take a project scene"; return false; }
                    run.test_scene = v.as_bool();
                } else { error = "build.shader_census run has no member " + k + " (frames, scene, tier, input, arguments, test_scene)"; return false; }
            }
            if (scripted_only && run.tier.empty()) {
                for (const std::string& tier : tiers) {
                    run.tier = tier;
                    runs.push_back(run);
                }
            } else runs.push_back(std::move(run));
        }
    }
    if (scripted_only) {
        for (const std::string& tier : tiers)
            if (std::ranges::find(runs, tier, &CensusRun::tier) == runs.end()) {
                error = "build.shader_census scripted_only leaves out " + tier + ": provide a run for each shipped tier or a run without a tier";
                return false;
            }
    }
    return true;
}

std::string census_text(const std::vector<CensusRun>& runs, const std::vector<std::vector<std::string>>& keywords, std::span<const std::string> flipped_materials) {
    std::string s = "jage-shader-census 2\n";
    for (const CensusRun& r : runs) {
        s += r.scene + "\t" + r.tier + "\t" + std::to_string(r.frames) + "\t" + r.input + (r.test_scene ? "\ttest-scene" : "");
        for (const std::string& a : r.arguments) s += "\t" + a;
        s += "\n";
    }
    for (const std::vector<std::string>& set : keywords) {
        s += "keywords";
        for (const std::string& k : set) s += "\t" + k;
        s += "\n";
    }
    if (!flipped_materials.empty()) {
        std::vector<std::string> sorted(flipped_materials.begin(), flipped_materials.end());
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
        s += "flipped_materials";
        for (const std::string& id : sorted) s += "\t" + id;
        s += "\n";
    }
    return s;
}

bool parse_max_pipelines_per_tier(const core::json::Value* build_settings, std::uint64_t& out, std::string& error) {
    out = kDefaultMaxPipelinesPerTier;
    if (build_settings == nullptr || build_settings->type() != core::json::Type::Object) return true;
    const core::json::Value* v = build_settings->find("max_pipelines_per_tier");
    if (v == nullptr) return true;
    if (v->type() != core::json::Type::Int || v->as_int() < 1) {
        error = "build.max_pipelines_per_tier is an integer of 1 or more";
        return false;
    }
    out = static_cast<std::uint64_t>(v->as_int());
    return true;
}

std::vector<std::pair<std::string, std::uint64_t>> pipeline_groups(std::string_view forms) {
    std::map<std::string, std::uint64_t> counts;
    for (std::size_t b = 0; b < forms.size();) {
        const std::size_t e = std::min(forms.find('\n', b), forms.size());
        const std::string_view line = forms.substr(b, e - b);
        b = e + 1;
        const std::size_t pass = line.find('\t'), reason = pass == std::string_view::npos ? pass : line.find('\t', pass + 1);
        const std::size_t rest = reason == std::string_view::npos ? reason : line.find('\t', reason + 1);
        if (rest == std::string_view::npos) continue;
        std::string group = std::string(line.substr(0, pass)) + ", " + std::string(line.substr(pass + 1, reason - pass - 1));
        if (rest != reason + 1) group.append(", ").append(line.substr(reason + 1, rest - reason - 1));
        ++counts[group];
    }
    std::vector<std::pair<std::string, std::uint64_t>> out(counts.begin(), counts.end());
    std::ranges::stable_sort(out, std::ranges::greater{}, &std::pair<std::string, std::uint64_t>::second);
    return out;
}

std::string tier_list_file(std::string_view lists, std::string_view tier) { return std::string(lists) + "-" + std::string(tier) + ".txt"; }

namespace {
// ". Most of them: 640 Lit, opaque, under decals; 80 Lit, shadow. Every one is in <file>"
std::string most_of(std::string_view forms, const std::string& file) {
    std::string s;
    std::size_t shown = 0;
    for (const auto& [group, count] : pipeline_groups(forms)) {
        if (++shown > 6) break;
        s += (s.empty() ? ". Most of them: " : "; ") + std::to_string(count) + " " + group;
    }
    return s + ". Every one is in " + file;
}

std::string tier_list_text(const std::string& tier, std::string_view forms, std::span<const std::uint8_t> list) {
    const auto groups = pipeline_groups(forms);
    std::uint64_t asked = 0;
    for (const auto& [group, count] : groups) asked += count;
    std::string s = "Pipelines of the quality tier " + tier + ": " + (list.empty() ? "not listed, the build stopped before" : std::to_string(rhi::pipeline_list_size(list))) + "\n\nThe project's materials ask for " + std::to_string(asked) + ":\n";
    for (const auto& [group, count] : groups) s += std::to_string(count) + "  " + group + "\n";
    s += "\nEach of those (shader, pass, reason, form):\n" + std::string(forms);
    if (list.empty()) return s;
    s += "\nThe whole list, the engine's own among them:\n";
    std::vector<std::string> lines;
    for (const rhi::ListedPipeline& p : rhi::describe_pipeline_list(list)) lines.push_back(rhi::listed_pipeline_line(p));
    std::ranges::sort(lines);
    for (const std::string& l : lines) s += l + "\n";
    return s;
}
}  // namespace

bool check_tier_pipeline_ceiling(const std::vector<TierPipelineCount>& tiers, std::uint64_t ceiling, std::string& error, std::string_view lists) {
    for (const TierPipelineCount& t : tiers) {
        if (t.pipelines > ceiling) {
            error = "shader census tier " + t.tier + " listed " + std::to_string(t.pipelines) + " pipelines (" +
                    std::to_string(t.bytes) + " bytes), above build.max_pipelines_per_tier (" + std::to_string(ceiling) + ")";
            const std::string file = tier_list_file(lists, t.tier);
            if (std::string listed; !lists.empty() && platform::read_text(file, listed)) error += most_of(listed, file);
            return false;
        }
    }
    return true;
}

std::int64_t child_stall_ms() {
    std::string text;
    if (platform::get_env("JAGE_BUILD_STALL_SECONDS", text)) {
        const long long v = std::atoll(text.c_str());
        if (v >= 1 && v <= 3600 && std::to_string(v) == text) return static_cast<std::int64_t>(v) * 1000;
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
            core::emit(core::Severity::Warning, "build", "JAGE_BUILD_STALL_SECONDS is \"" + text + "\", not a whole number of seconds from 1 to 3600: census and check children are ended after " +
                                                            std::to_string(kDefaultChildStallMs / 1000) + " s without a step");
    }
    return kDefaultChildStallMs;
}

std::string engine_made_pipelines() {
    std::string file;
    if (!platform::get_env("JAGE_PROVEN_PIPELINES", file) || file.empty()) file = platform::join(shaders::shipped_directory(), std::string(shaders::kMadePipelinesFile));
    return platform::exists(file) ? platform::absolute_path(file) : std::string();
}

void CensusRequest::add(const std::string& answer, const std::string& request) {
    if (line.empty() || (answer == "ok" && status != "ok")) {
        line = request;
        status = answer;
        aliases.clear();
    } else if (answer == status && line != request) {
        // which place of the engine asks first may change from run to run
        const std::string asked = shaders::request_without_site(request);
        const auto same = [&asked](const std::string& known) { return shaders::request_without_site(known) == asked; };
        if (!same(line) && std::ranges::none_of(aliases, same)) aliases.push_back(request);
    }
}

bool run_census(std::string_view project, std::string_view profile, const std::vector<std::string>& assemblies, const std::vector<std::string>& modules, const std::vector<CensusRun>& runs,
                std::string_view cache, std::map<std::string, CensusRequest>& requests, std::vector<std::uint8_t>& pipelines, std::string& error, rhi::TargetLimits limits,
                std::string_view family, std::vector<assets::GlyphUse>* glyphs, std::vector<TierPipelineCount>* tier_pipelines, ChildSteps* steps, std::span<const std::string> left_out,
                shaders::MadePipelines* made, bool list_only, std::string_view table, std::uint64_t ceiling, std::string_view lists) {
    const std::string proven = engine_made_pipelines();
    const std::string jage = platform::executable_path();
    const std::string dir = census_directory(project);
    if (!platform::create_directories(dir) || !platform::create_directories(cache)) { error = "cannot create " + dir + " and " + std::string(cache); return false; }
    // what this build leaves out: the runs neither load nor list it
    const std::string left_out_file = left_out.empty() ? std::string() : platform::join(dir, "left-out.json");
    if (!left_out.empty() && !platform::write_text(left_out_file, core::json::write_line(core::json::Value(core::json::Array(left_out.begin(), left_out.end()))) + "\n")) { error = "cannot write " + left_out_file; return false; }
    // a record of an earlier failed census goes with this one
    const std::string record = platform::join(project, "cache/build/census-failed");
    (void)platform::remove_directory(record);
    const std::int64_t stall_ms = child_stall_ms();
    bool ok = true;
    std::map<std::string, std::vector<std::uint8_t>> per_tier;
    std::map<std::string, std::string> tier_forms;
    core::Work work("Compile the shaders");
    work.step({}, 0, runs.size());
    std::atomic<std::uint64_t> finished{0};
    struct Played {
        std::string log, list, glyph_file, steps_file;
        std::vector<std::string> args;
        platform::ProcessResult pr;
        bool started = false;
    };
    std::vector<Played> played(runs.size());
    const auto child = [&](Played& p, const CensusRun& r, const std::string& n, bool forms_only) {
        p.log = platform::join(dir, "requests-" + n + ".txt");
        // every pipeline the run makes beside every shader it asks: the player's start or its loader makes each before its first frame (manual 26)
        p.list = platform::join(dir, "pipelines-" + n + ".list");
        // and every glyph its UI drew, for the glyph stage's recorded list (manual 28, "Glyph pages")
        p.glyph_file = platform::join(dir, "glyphs-" + n + ".list");
        p.steps_file = platform::join(dir, "steps-" + n + ".txt");
        p.args = {"play", std::string(project), "--profile", std::string(profile), "--shader-requests", p.log, "--pipeline-list", p.list, "--glyph-list", p.glyph_file};
        if (!left_out_file.empty()) p.args.insert(p.args.end(), {"--left-out", left_out_file});
        run_arguments(r, p.args);
        if (forms_only) p.args.emplace_back("--forms-only");
        if (list_only) p.args.emplace_back("--list-only");
        if (ceiling != 0) p.args.insert(p.args.end(), {"--pipeline-ceiling", std::to_string(ceiling)});
        if (!table.empty()) p.args.insert(p.args.end(), {"--device-table", std::string(table)});
        if (limits != rhi::TargetLimits::None) p.args.insert(p.args.end(), {"--target-limits", std::string(rhi::target_limits_name(limits))});
        if (!family.empty()) p.args.insert(p.args.end(), {"--platform-family", std::string(family)});
        for (const std::string& a : assemblies) p.args.insert(p.args.end(), {"--assembly", a});
        for (const std::string& m : modules) p.args.insert(p.args.end(), {"--module", m});
        if (!r.arguments.empty()) {
            p.args.emplace_back("--");
            p.args.insert(p.args.end(), r.arguments.begin(), r.arguments.end());
        }
        p.started = run(jage, p.args, cache, platform::join(dir, "game-data-" + n), proven, platform::ProcessWatch{p.steps_file, stall_ms, platform::join(dir, "stacks-" + n + ".txt")}, p.pr);
        return p.started && !watch_ended(p.pr) && p.pr.exit_code == 0;
    };
    const auto over_ceiling = [&](const std::string& tier, std::uint64_t asked, const std::string& forms) {
        error = "the materials of the quality tier " + tier + " ask for " + std::to_string(asked) + " pipelines, above build.max_pipelines_per_tier (" + std::to_string(ceiling) + "): the build stopped before it compiled their shaders";
        const std::string file = tier_list_file(lists, tier);
        if (!lists.empty() && platform::write_text(file, tier_list_text(tier, forms, {}))) error += most_of(forms, file);
        ok = false;
    };
    // every tier names what its materials ask for before any run compiles a shader; a run that fails here says so in its own turn below
    if (ceiling != 0) {
        std::vector<CensusRun> tiers;
        for (const CensusRun& r : runs)
            if (std::ranges::none_of(tiers, [&](const CensusRun& t) { return t.tier == r.tier; })) tiers.push_back(CensusRun{{}, r.tier, {}, 1, {}});
        std::vector<Played> named(tiers.size());
        const auto name = [&](std::size_t i) { (void)child(named[i], tiers[i], "forms-" + std::to_string(i), true); return true; };
        if (!tiers.empty() && name(0) && tiers.size() > 1) play_runs(1, tiers.size(), census_players(tiers.size() - 1, named[0].pr.peak_resident_bytes), name);
        std::uint64_t most = 0;
        std::string most_tier, most_forms;
        for (std::size_t i = 0; i < tiers.size(); ++i) {
            std::string forms;
            if (!platform::read_text(named[i].list + ".forms", forms)) continue;
            if (const auto asked = static_cast<std::uint64_t>(std::ranges::count(forms, '\n')); asked > ceiling && asked > most) {
                most = asked;
                most_tier = tiers[i].tier.empty() ? std::string("default") : tiers[i].tier;
                most_forms = std::move(forms);
            }
        }
        if (most != 0) {
            over_ceiling(most_tier, most, most_forms);
            (void)platform::remove_directory(dir);
            return false;
        }
    }
    const auto play = [&](std::size_t i) {
        const bool played_well = child(played[i], runs[i], std::to_string(i), false);
        work.advance(++finished);
        return played_well;
    };
    // the first run alone compiles what the others ask as well
    if (!runs.empty() && play(0) && runs.size() > 1) {
        const std::size_t players = census_players(runs.size() - 1, played[0].pr.peak_resident_bytes);
        if (steps != nullptr) steps->players = players;
        play_runs(1, runs.size(), players, play);
    }
    for (std::size_t i = 0; i < runs.size() && ok; ++i) {
        const std::vector<std::string>& args = played[i].args;
        const platform::ProcessResult& pr = played[i].pr;
        const std::string &log = played[i].log, &list = played[i].list, &glyph_file = played[i].glyph_file, &steps_file = played[i].steps_file;
        if (!played[i].started) { error = "the shader census cannot start " + jage; ok = false; break; }
        note_steps(pr, steps);
        const std::string run_name = "the shader census run " + std::to_string(i + 1) + " of " + std::to_string(runs.size()) + " (" + describe(runs[i]) + ")";
        const std::string kept = "; its output and steps are kept in " + record + " (run-" + std::to_string(i + 1) + ".txt, steps-" + std::to_string(i + 1) + ".txt)";
        if (watch_ended(pr)) {
            keep_run(record, "-" + std::to_string(i + 1), jage, args, pr, steps_file);
            error = run_name + " " + stall_text(pr, stall_ms) + kept + stacks_text(record, "-" + std::to_string(i + 1), pr);
            ok = false;
            break;
        }
        note_ended_done(run_name, pr, stall_ms);
        const std::string tier_name = runs[i].tier.empty() ? std::string("default") : runs[i].tier;
        std::string forms;
        if (platform::read_text(list + ".forms", forms)) {
            std::string& of_tier = tier_forms[tier_name];
            if (of_tier.empty()) of_tier = forms;
            else if (of_tier != forms) {
                std::set<std::string_view> known;
                const auto lines = [](std::string_view text, auto&& each) { for (std::size_t b = 0, e = 0; b < text.size(); b = e + 1) { e = std::min(text.find('\n', b), text.size()); each(text.substr(b, e - b)); } };
                const std::string held = of_tier;
                lines(held, [&](std::string_view l) { known.insert(l); });
                lines(forms, [&](std::string_view l) { if (!known.contains(l)) of_tier.append(l).append("\n"); });
            }
        }
        if (const auto asked = static_cast<std::uint64_t>(std::ranges::count(forms, '\n')); ceiling != 0 && asked > ceiling && pr.exit_code != 0) {
            over_ceiling(tier_name, asked, forms);
            break;
        }
        if (pr.exit_code != 0) {
            keep_run(record, "-" + std::to_string(i + 1), jage, args, pr, steps_file);
            error = "the shader census run of " + describe(runs[i]) + " " + failed_text(pr) + kept + ":\n" + failure_output(pr);
            ok = false;
            break;
        }
        std::string text;
        if (!platform::read_text(log, text)) { error = "the shader census run of " + describe(runs[i]) + " wrote no request log"; ok = false; break; }
        std::vector<std::uint8_t> listed;
        if (!platform::read_file(list, listed)) { error = "the shader census run of " + describe(runs[i]) + " wrote no pipeline list"; ok = false; break; }
        pipelines = rhi::merge_pipeline_lists(pipelines, listed);
        // without it the check makes them again
        if (made != nullptr) (void)shaders::read_made_pipelines(list + ".made", *made);
        if (std::string note; i == 0 && steps != nullptr && platform::read_text(list + ".sets", note)) steps->sets = note.substr(0, note.find('\n'));
        per_tier[tier_name] = rhi::merge_pipeline_lists(per_tier[tier_name], listed);
        if (glyphs != nullptr) {
            std::vector<std::uint8_t> bytes;
            std::vector<assets::GlyphUse> drawn;
            std::string why;
            if (!platform::read_file(glyph_file, bytes) || !assets::read_glyph_list(bytes, drawn, why)) { error = "the shader census run of " + describe(runs[i]) + " wrote no glyph list" + (why.empty() ? std::string() : ": " + why); ok = false; break; }
            *glyphs = assets::merge_glyph_lists(*glyphs, drawn);
        }
        for (std::size_t b = 0; b < text.size();) {
            std::size_t e = text.find('\n', b);
            if (e == std::string::npos) e = text.size();
            const std::string_view l(text.data() + b, e - b);
            b = e + 1;
            const std::size_t t1 = l.find('\t'), t2 = t1 == std::string_view::npos ? t1 : l.find('\t', t1 + 1);
            if (t2 == std::string_view::npos) continue;
            CensusRequest& r = requests[std::string(l.substr(0, t1))];
            const std::string status(l.substr(t1 + 1, t2 - t1 - 1));
            r.add(status, std::string(l.substr(t2 + 1)));
        }
    }
    if (ok)
        for (const auto& [tier, list_bytes] : per_tier) pipelines = rhi::pipeline_list_with_tier(pipelines, tier, list_bytes);
    if (ok && tier_pipelines != nullptr) {
        tier_pipelines->clear();
        for (const auto& [tier, list_bytes] : per_tier) {
            tier_pipelines->push_back(TierPipelineCount{tier, rhi::pipeline_list_size(list_bytes), list_bytes.size()});
        }
    }
    if (ok && !lists.empty())
        for (const auto& [tier, list_bytes] : per_tier)
            if (const std::string file = tier_list_file(lists, tier); !platform::write_text(file, tier_list_text(tier, tier_forms[tier], list_bytes))) core::emit(core::Severity::Warning, "build", "cannot write " + file);
    (void)platform::remove_directory(dir);
    return ok;
}

static bool parse_requests(const std::map<std::string, CensusRequest>& requests, std::vector<std::string>& hexes,
                           std::vector<shaders::CompileRequest>& parsed, std::string& error) {
    for (const auto& [hex, request] : requests) {
        const auto add = [&](const std::string& line) {
            shaders::CompileRequest req;
            if (!shaders::parse_request_line(line, req)) { error = "the shader census recorded an unreadable request: " + line; return false; }
            hexes.push_back(hex);
            parsed.push_back(std::move(req));
            return true;
        };
        if (!add(request.line)) return false;
        for (const auto& alias : request.aliases) if (!add(alias)) return false;
    }
    return true;
}

bool retarget_requests(const std::map<std::string, CensusRequest>& requests, std::string_view project, std::string_view cache, shaders::Target target,
                       std::map<std::string, CensusRequest>& out, std::map<std::uint64_t, rhi::RetargetedShader>& listed, std::string& error, std::string_view census_cache) {
    out.clear();
    listed.clear();
    struct Scope {
        std::string cache = shaders::cache_directory();
        ~Scope() { shaders::set_cache_directory(cache); }
    } restore;
    shaders::set_cache_directory(census_cache.empty() ? cache : census_cache);
    const shaders::ProjectRootScope root_scope(project);
    std::vector<std::string> hexes;
    std::vector<shaders::CompileRequest> parsed;
    hexes.reserve(requests.size());
    parsed.reserve(requests.size());
    // The host's binding model can add an entire pass family that the target never requests.
    const std::string library = platform::join(shaders::engine_library_path(), "/"), renderer_dir = platform::join(library, "renderer");
    std::string excluded_clipmaps, excluded_depth_resolve;
    // the host lights a rain's drops in compute passes and draws them with vsDrops; on a device of texture slots vsMain does both
    const bool slots = shaders::slots_only(target);
    const std::string rain = platform::join(platform::join(library, "weather"), "rain.slang"), rain_order = platform::join(platform::join(library, "weather"), "rain_order.slang");
    std::vector<std::size_t> host_drops;
    if (target == shaders::Target::Wgsl) {
        rhi::Capabilities caps;
        rhi::apply_class_capabilities(caps, rhi::DeviceClass::WebGpu, {});
        if (!renderer::scene_clipmap_capable(caps)) excluded_clipmaps = platform::join(renderer_dir, "scene_clipmap_");
        if (!renderer::msaa_depth_resolve_capable(caps)) excluded_depth_resolve = platform::join(renderer_dir, "depth_resolve.slang");
    }
    std::vector<std::string> all_hexes;
    std::vector<shaders::CompileRequest> all;
    if (!parse_requests(requests, all_hexes, all, error)) return false;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const shaders::CompileRequest& req = all[i];
        if (req.source_path.starts_with(library) && !shaders::library_source_for_target(target, std::string_view(req.source_path).substr(library.size()))) continue;
        if (!excluded_clipmaps.empty() && req.source_path.starts_with(excluded_clipmaps)) continue;
        if (!excluded_depth_resolve.empty() && req.source_path == excluded_depth_resolve && req.entry == "fsResolveLinearDepth") continue;
        if (slots && (req.source_path == rain_order || (req.source_path == rain && (req.entry == "csFind" || req.entry == "csDrops")))) continue;
        if (slots && req.source_path == rain && req.entry == "vsDrops") host_drops.push_back(parsed.size());
        hexes.push_back(std::move(all_hexes[i]));
        parsed.push_back(std::move(all[i]));
    }
    const bool all_same_target = std::all_of(parsed.begin(), parsed.end(), [target](const auto& req) { return req.target == target; });
    const jobs::ScopedStart own_jobs;
    const shaders::BatchScope batch_scope;
    // the census's own target first: a request whose sources changed since the census asks under another key, so the census runs again
    const std::vector<shaders::CompileResult> asked_results = shaders::compile_batch(parsed);
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        const std::uint64_t asked = asked_results[i].key;
        if (shaders::key_hex(asked) != hexes[i]) { error = "the shader census asked for " + std::string(platform::file_name(parsed[i].source_path)) + " " + parsed[i].entry + " under the key " + hexes[i] + " and the build compiles it under " + shaders::key_hex(asked); return false; }
    }
    std::vector<shaders::CompileResult> retargeted_results;
    if (!all_same_target) {
        for (shaders::CompileRequest& req : parsed) {
            req.target = target;
            if (slots) std::erase(req.defines, "JAGE_BLENDED=1");  // the low forms ask the material
        }
        for (const std::size_t i : host_drops) parsed[i].entry = "vsMain";
        shaders::set_cache_directory(cache);
        retargeted_results = shaders::compile_batch(parsed);
    }
    const std::vector<shaders::CompileResult>& final_results = all_same_target ? asked_results : retargeted_results;
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        const shaders::CompileResult& r = final_results[i];
        out[shaders::key_hex(r.key)].add(r.ok ? "ok" : "failed", shaders::request_line(parsed[i]));
        if (std::ranges::find(host_drops, i) != host_drops.end()) continue;  // the host's pipeline draws strips with a depth target
        rhi::RetargetedShader s;
        s.key = r.key;
        for (const shaders::Binding& b : r.bindings) {
            rhi::BindingKind kind = rhi::BindingKind::StorageBuffer;
            switch (b.kind) {
                case shaders::BindingKind::ConstantBuffer: kind = rhi::BindingKind::ConstantBuffer; break;
                case shaders::BindingKind::Texture: kind = rhi::BindingKind::Texture; break;
                case shaders::BindingKind::Sampler: kind = rhi::BindingKind::Sampler; break;
                case shaders::BindingKind::StorageTexture: kind = rhi::BindingKind::StorageTexture; break;
                case shaders::BindingKind::PushConstant: kind = rhi::BindingKind::PushConstants; break;
                case shaders::BindingKind::StorageBuffer: case shaders::BindingKind::Unknown: break;
            }
            s.bindings.push_back(rhi::RetargetedShader::Binding{b.name, kind, b.set, b.slot, b.size, b.writable});
        }
        for (std::size_t k = 0; k < 3 && k < r.threadgroup.size(); ++k) s.threadgroup[k] = r.threadgroup[k];
        listed[std::strtoull(hexes[i].c_str(), nullptr, 16)] = std::move(s);
    }
    return true;
}

std::vector<CensusForm> gles_census_forms(const rhi::GraphicsPacks& packs) {
    const auto lists = [&packs](rhi::DeviceClass c) { return std::ranges::find(packs.classes, c) != packs.classes.end(); };
    std::vector<CensusForm> forms;
    if (lists(rhi::DeviceClass::Gl31) || lists(rhi::DeviceClass::Gl30)) forms.push_back(CensusForm{shaders::Target::GlslEs, "cache/pipelines-gles.list"});
    if (lists(rhi::DeviceClass::Gl32)) forms.push_back(CensusForm{shaders::Target::GlslEsIndexed, "cache/pipelines-gles-indexed.list"});
    return forms;
}

bool form_entries(const std::map<std::string, CensusRequest>& requests, std::span<const std::uint8_t> pipelines, std::span<const CensusForm> forms, rhi::TargetLimits limits,
                  std::string_view project, std::string_view cache, bool development, std::vector<FormOutput>& out, std::vector<ShaderEntry>& entries, std::vector<std::string>& warnings,
                  std::string& error, const StageLibraries* libraries, std::vector<std::uint8_t>* key_inputs, std::string_view census_cache,
                  std::vector<std::uint8_t>* request_index) {
    out.clear();
    std::map<std::string, CensusRequest> merged;
    for (const CensusForm& form : forms) {
        std::map<std::string, CensusRequest> retargeted;
        std::map<std::uint64_t, rhi::RetargetedShader> listed;
        if (!retarget_requests(requests, project, cache, form.target, retargeted, listed, error, census_cache)) return false;
        FormOutput made;
        made.pipelines = rhi::retarget_pipeline_list(pipelines, [&listed](std::uint64_t k) { const auto it = listed.find(k); return it != listed.end() ? &it->second : nullptr; }, frame_formats(limits));
        made.entries = retargeted.size();
        out.push_back(std::move(made));
        // derivation keys hash the target, so two forms never name one entry
        merged.merge(retargeted);
    }
    return census_entries(merged, project, cache, development, entries, warnings, error, libraries, key_inputs, census_cache, request_index);
}

bool census_entries(const std::map<std::string, CensusRequest>& requests, std::string_view project, std::string_view cache, bool development, std::vector<ShaderEntry>& entries,
                    std::vector<std::string>& warnings, std::string& error, const StageLibraries* stage_libraries, std::vector<std::uint8_t>* key_inputs, std::string_view census_cache,
                    std::vector<std::uint8_t>* request_index) {
    entries.clear();
    if (key_inputs != nullptr) key_inputs->clear();
    std::vector<shaders::CompileResult> compiled;
    std::vector<std::string> names;
    // the request lines name project shaders by "project:", and the compiles go through the build's own cache
    struct Scope {
        std::string cache = shaders::cache_directory();
        ~Scope() { shaders::set_cache_directory(cache); }
    } restore;
    shaders::set_cache_directory(cache);
    const shaders::ProjectRootScope root_scope(project);
    std::vector<std::string> hexes;
    std::vector<shaders::CompileRequest> parsed;
    hexes.reserve(requests.size());
    parsed.reserve(requests.size());
    if (request_index != nullptr) request_index->clear();
    if (!parse_requests(requests, hexes, parsed, error)) return false;
    std::vector<shaders::CompileResult> results;
    {
        const jobs::ScopedStart own_jobs;
        results = shaders::compile_batch(parsed);
    }
    std::string failures;
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        const shaders::CompileRequest& req = parsed[i];
        const shaders::CompileResult& r = results[i];
        const std::string key = shaders::key_hex(r.key), name = std::string(platform::file_name(req.source_path)) + " " + req.entry;
        // the built player asks under the census's key: an entry under another one would never answer
        if (key != hexes[i]) { error = "the shader census asked for " + name + " under the key " + hexes[i] + " and the build compiles it under " + key + ": the request line does not carry everything the key reads"; return false; }
        if (i != 0 && key == hexes[i - 1]) continue;
        if (!r.ok) {
            if (!development) { failures += "\n  " + name + ": " + r.diagnostics; continue; }
            warnings.push_back("the shader " + name + " the game asks for does not compile: " + r.diagnostics);
        }
        // a development build ships a failed compile as the build's answer, without the host's paths, so the game reports it as the editor does
        entries.push_back(ShaderEntry{"cache/shaders/" + key + ".bin", r.ok ? std::vector<std::uint8_t>{} : shaders::failed_entry(name + " (" + std::string(shaders::target_name(req.target)) + ") did not compile when the game was built")});
        compiled.push_back(r);
        names.push_back(name);
    }
    if (!failures.empty()) { error = "the game asks for shaders that do not compile (a development build ships them as failed entries):" + failures; return false; }
    if (request_index != nullptr && !development && !entries.empty()) {
        std::vector<shaders::PackedRequest> rows;
        rows.reserve(parsed.size());
        for (std::size_t i = 0; i < parsed.size(); ++i) rows.push_back({parsed[i], results[i].key});
        if (!shaders::make_request_index(rows, *request_index, error, census_cache)) return false;
    }
    // a shader ships as the native library the exporter's step made from it (a Metal library), so no player compiles it
    if (stage_libraries != nullptr) {
        std::vector<std::size_t> which;
        std::vector<std::span<const std::uint8_t>> sources;
        std::vector<std::string> source_names;
        for (std::size_t i = 0; i < compiled.size(); ++i)
            if (compiled[i].ok) {
                which.push_back(i);
                sources.emplace_back(compiled[i].code);
                source_names.push_back(names[i]);
            }
        std::vector<std::vector<std::uint8_t>> libraries;
        if (!(*stage_libraries)(sources, source_names, cache, libraries, error)) return false;
        for (std::size_t n = 0; n < which.size(); ++n) compiled[which[n]].code = std::move(libraries[n]);
    }
    for (std::size_t i = 0; i < compiled.size(); ++i)
        if (compiled[i].ok) entries[i].bytes = shaders::compiled_entry(compiled[i]);
    // each entry's key inputs, which a player that misses a key compares against its own
    if (key_inputs != nullptr && !entries.empty()) {
        std::vector<shaders::KeyInputs> records;
        for (const shaders::CompileRequest& req : parsed) {
            shaders::KeyInputs k;
            std::string unread;
            if (shaders::key_inputs(req, k, unread)) records.push_back(std::move(k));
        }
        *key_inputs = shaders::key_inputs_file(std::move(records));
    }
    std::sort(entries.begin(), entries.end(), [](const ShaderEntry& a, const ShaderEntry& b) { return a.path < b.path; });
    return true;
}

bool check_built(std::string_view executable, const std::vector<CensusRun>& runs, std::vector<std::string>& misses, std::string& error, std::string_view keep,
                 std::uint64_t* peak_resident, ChildSteps* steps, std::optional<std::uint64_t> memory_bytes, std::string_view proven) {
    misses.clear();
    if (peak_resident != nullptr) *peak_resident = 0;
    const std::string player(executable);
    // a record of an earlier failed check goes with this one
    if (!keep.empty()) (void)platform::remove_directory(keep);
    const std::string dir = scratch_directory("shader-check");
    std::string setting;
    const bool retain = platform::get_env("JAGE_KEEP_TEST_TEMP", setting) && setting == "1";
    std::set<std::string> found;
    bool ok = true;
    const std::int64_t stall_ms = child_stall_ms();
    core::Work work("Check the shaders");
    work.step({}, 0, runs.size());
    std::atomic<std::uint64_t> finished{0};
    struct Played {
        std::string home, steps_file, missing, failure;
        std::vector<std::string> args{"--batch-mode"};
        platform::ProcessResult pr;
        bool started = false;
    };
    std::vector<Played> played(runs.size());
    const auto play = [&](std::size_t i) {
        Played& p = played[i];
        const std::string own = platform::join(dir, std::to_string(i));
        p.home = platform::join(own, "home");
        const std::string cache = platform::join(own, "shaders");
        p.steps_file = platform::join(own, "steps.txt");
        run_arguments(runs[i], p.args);
        if (!runs[i].arguments.empty()) {
            p.args.emplace_back("--");
            p.args.insert(p.args.end(), runs[i].arguments.begin(), runs[i].arguments.end());
        }
        p.started = platform::create_directories(p.home) && platform::create_directories(cache) &&
                    run_at_home(player, p.args, cache, p.home, proven, platform::ProcessWatch{p.steps_file, stall_ms, keep.empty() ? std::string() : platform::join(own, "stacks.txt")}, p.pr);
        bool complete = p.started && !watch_ended(p.pr);
        if (complete) {
            const std::string file = platform::join(cache, "missing.txt");
            if (platform::exists(file) && !platform::read_text(file, p.missing)) p.failure = "cannot read " + file;
            // Keep a failed player's home until the first failure in run order has been recorded.
            complete = p.failure.empty() && ((p.pr.exit_code == 0 && p.pr.signal == 0) || !p.missing.empty());
            if (complete) {
                if (!retain && !platform::remove_directory(own) && platform::exists(own)) p.failure = "cannot remove " + own;
                std::string().swap(p.pr.stdout_text);
                std::string().swap(p.pr.stderr_text);
            }
        }
        work.advance(++finished);
        return complete && p.failure.empty();
    };
    // the first run alone: its peak says how many of the others fit
    if (!runs.empty() && play(0) && runs.size() > 1) {
        const std::size_t players = census_players(runs.size() - 1, played[0].pr.peak_resident_bytes, memory_bytes.value_or(platform::memory_allowance().bytes()), platform::usable_threads());
        if (steps != nullptr) steps->players = players;
        play_runs(1, runs.size(), players, play);
    }
    for (std::size_t i = 0; i < runs.size(); ++i) {
        const CensusRun& r = runs[i];
        const std::vector<std::string>& args = played[i].args;
        const platform::ProcessResult& pr = played[i].pr;
        const std::string &home = played[i].home, &steps_file = played[i].steps_file;
        if (!played[i].started) {
            error = "the shader check cannot start " + player;
            ok = false;
            break;
        }
        if (peak_resident != nullptr) *peak_resident = std::max(*peak_resident, pr.peak_resident_bytes);
        note_steps(pr, steps);
        if (watch_ended(pr)) {
            error = "the shader check of " + player + " playing " + describe(r) + " " + stall_text(pr, stall_ms);
            if (!keep.empty()) {
                const std::string k(keep);
                copy_tree(home, platform::join(k, "home"));
                keep_run(k, "", player, args, pr, steps_file);
                error += "; its player log, run.txt and steps.txt are kept in " + k + stacks_text(k, "", pr);
            }
            ok = false;
            break;
        }
        note_ended_done("the shader check of " + player + " playing " + describe(r), pr, stall_ms);
        if (!played[i].failure.empty()) {
            error = "the shader check of " + describe(r) + " " + played[i].failure;
            ok = false;
            break;
        }
        const std::string& text = played[i].missing;
        if (!text.empty()) {
            for (std::size_t b = 0; b < text.size();) {
                std::size_t e = text.find('\n', b);
                if (e == std::string::npos) e = text.size();
                // a shader counts once, whichever call sites asked for it
                const std::string line = text.substr(b, e - b);
                if (e > b && found.insert(shaders::request_without_site(line)).second) misses.push_back(line);
                b = e + 1;
            }
        }
        if ((pr.exit_code != 0 || pr.signal != 0) && text.empty()) {
            error = "the built player did not play " + describe(r) + " (" + ending(pr) + "):\n" + failure_output(pr);
            // its home (the player log) and what ended it stay with the failed build
            if (!keep.empty()) {
                const std::string k(keep);
                copy_tree(home, platform::join(k, "home"));
                std::string args_text;
                for (const std::string& a : args) args_text += " " + a;
                (void)platform::write_text(platform::join(k, "run.txt"), player + args_text + "\n" + ending(pr) + "\n--- stdout\n" + pr.stdout_text + "--- stderr\n" + pr.stderr_text);
                error += "\nits player log and run.txt are kept in " + k;
            }
            ok = false;
            break;
        }
    }
    if (retain) core::emit(core::Severity::Info, "build", "kept shader check files in " + dir);
    else (void)platform::remove_directory(dir);
    return ok;
}

bool read_census_pipeline_list(const std::string& file, std::vector<std::uint8_t>& out) { return platform::read_file(file, out) && rhi::is_pipeline_list(out); }

}  // namespace jage::build::detail
