// `jage script` and the headless run behind it (manual chapter 22).
#include "jage/platform/profile_recording.hpp"
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/progress.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/speech.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/abi_layout.hpp"
#include "jage/scripting/host.hpp"

namespace jage::scripting {
namespace {

std::int64_t total_bytes(JageSim* s) {
    std::int64_t n = 0;
    for (const SystemReport& r : system_reports(s)) n += r.total_bytes;
    return n;
}

std::string_view option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback = {}) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == name) return args[i + 1];
    return fallback;
}
bool flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args)
        if (a == name) return true;
    return false;
}
std::uint64_t number(std::span<const std::string_view> args, std::string_view name, std::uint64_t fallback) {
    const std::string v(option(args, name));
    return v.empty() ? fallback : std::strtoull(v.c_str(), nullptr, 10);
}

int fail(const std::string& message) {
    core::emit(core::Severity::Error, "scripting", message);
    return 1;
}

int cmd_run(std::span<const std::string_view> args) {
    RunOptions o;
    const std::string_view game = option(args, "--game");
    if (game == "cpp") o.module = find_script_file(platform::shared_library_name("jage_testgame"));
    else if (game == "cs") o.assembly = find_script_file("TestGame.dll");
    o.module = platform::absolute_path(option(args, "--module", o.module));
    o.assembly = platform::absolute_path(option(args, "--assembly", o.assembly));
    if (o.module.empty() == o.assembly.empty()) return fail("script run: one of --module <file>, --assembly <file> or --game cpp|cs");
    o.steps = number(args, "--steps", 600);
    o.hz = static_cast<std::uint32_t>(number(args, "--hz", 60));
    o.reload_at = number(args, "--reload-at", 0);
    o.reload_from = platform::absolute_path(option(args, "--reload-from"));
    o.warmup = number(args, "--warmup", 60);
    o.realtime = flag(args, "--realtime");
    if (const std::string_view gc = option(args, "--gc"); !gc.empty() && (o.gc = find_gc_profile(gc)) == nullptr) return fail("script run: " + gc_profile_missing(gc));
    const unsigned workers = static_cast<unsigned>(number(args, "--workers", 0));
    const bool started = jobs::started();
    if (!started) {
        (void)apply_gc_environment(o.gc != nullptr ? *o.gc : default_gc_profile());
        std::string diag_error;
        if (!prepare_clr_diagnostics(diag_error)) return fail("script run: " + diag_error);
        jobs::start(workers);
    }
    reset_script_faults();
    const RunResult r = run_game(o);
    if (!started) jobs::stop();
    if (!r.ok) return fail("script run: " + r.error);
    if (flag(args, "--json")) {
        std::fputs(run_json(r).c_str(), stdout);
    } else {
        std::printf("hash %016" PRIx64 " entities %" PRIu64 " steps %" PRIu64 "\n", r.hash, r.entities, r.steps);
        if (o.reload_at != 0) std::printf("reload %.3f ms, context collected: %s\n", static_cast<double>(r.reload_ns) / 1e6, r.reload_collected ? "yes" : "no");
        for (const SystemReport& s : r.systems)
            std::printf("  %-14.*s calls %" PRIu64 " managed bytes %" PRId64 "\n", static_cast<int>(s.name.size()), s.name.data(), s.calls, s.total_bytes);
    }
    // game code that threw, reported as it threw: the run is not clean (manual 22, "Faults")
    return script_faults().count != 0 ? 5 : 0;
}

int cmd_gc(std::span<const std::string_view> args) {
    const std::string_view name = option(args, "--profile", default_gc_profile().name);
    const GcProfile* p = find_gc_profile(name);
    if (p == nullptr) return fail("script gc: " + gc_profile_missing(name));
    if (const std::string out = platform::absolute_path(option(args, "--msbuild")); !out.empty()) {
        std::string current;
        const std::string text = gc_msbuild(*p);
        if (platform::read_text(out, current) && current == text) return 0;  // unchanged: no rebuild downstream
        return platform::write_text(out, text) ? 0 : fail("script gc: cannot write " + out);
    }
    std::vector<const GcProfile*> shown{p};
    if (flag(args, "--all")) {
        shown.clear();
        for (const GcProfile& g : gc_profiles()) shown.push_back(&g);
        for (const std::string& port : platform::platform_data_keys("gc_profiles")) {
            const GcProfile* g = find_gc_profile(port);
            if (g == nullptr) return fail("script gc: " + gc_profile_missing(port));
            if (std::find(shown.begin(), shown.end(), g) == shown.end()) shown.push_back(g);
        }
    }
    for (const GcProfile* gp : shown) {
        const GcProfile& g = *gp;
        std::printf("%.*s: %.*s\n", static_cast<int>(g.name.size()), g.name.data(), static_cast<int>(g.doc.size()), g.doc.data());
        for (const auto& [k, v] : gc_runtime_properties(g)) std::printf("  %s = %s\n", k.c_str(), v.c_str());
        for (const auto& [k, v] : gc_environment(g)) std::printf("  env %s = %s\n", k.c_str(), v.c_str());
    }
    return 0;
}

// the C# test runner (Jage.Testing) runs a test assembly's fixtures; 0 passed, 1 a test failed, 2 the run could not start
int cmd_test(std::span<const std::string_view> args) {
    const auto stop = [](const std::string& message) {
        core::emit(core::Severity::Error, "scripting", "script test: " + message);
        return 2;
    };
    std::string assembly = platform::absolute_path(option(args, "--assembly"));
    // the project the tests' code loads its scenes, assets and fonts from (a project's content)
    const std::string project = platform::absolute_path(option(args, "--project"));
    const std::string_view package = option(args, "--package");
    if (assembly.empty() && project.empty()) return stop("(--assembly <file> [--project <dir>] | --project <dir> [--package <name>] [--code <release|debug>]) [--filter <text>] [--list] [--json] [--hz N] [--max-frames N] [--workers N]");
    if (flag(args, "--package") && (package.empty() || package.starts_with("--"))) return stop("--package needs the name of a package of the project's");
    if (!package.empty() && (!assembly.empty() || project.empty())) return stop("--package names a package of the project's: give it with --project and without --assembly");
    bool debug = false;
    if (std::string why; flag(args, "--code") && !read_code_choice(option(args, "--code"), debug, why)) return stop(why);
    if (flag(args, "--code") && !assembly.empty()) return stop("--code chooses how the project's tests compile: --assembly names compiled ones, which run as they are");
    if (!project.empty() && !platform::is_directory(project)) return stop("--project: no folder " + project);
    if (!project.empty()) {
        core::EnginePinCheck pin_check;
        std::string pin_error;
        if (!platform::check_project_engine_pin(project, "script test", false, pin_check, pin_error)) return stop(pin_error);
    }
    std::string error;
    // a project alone: its tests folder, or the named package's tests project, compiled with the game, then run
    if (assembly.empty()) {
        CodeBuild build;
        build.project = project;
        build.tests = package.empty();
        build.package = std::string(package);
        build.debug = debug;
        CodeResult built;
        if (!build_project_code(build, built, error)) return stop(error);
        assembly = built.test_assembly;
    }
    if (!clr_start(default_gc_profile(), error)) return stop(error);
    if (!project.empty() && !bind_project(project)) return stop("--project: this build has no engine services to bind a project");
    std::string testing;
    if (!platform::get_env("JAGE_TESTING_ASSEMBLY", testing) || testing.empty()) testing = platform::join(platform::parent_path(clr_status().runtime_assembly), "Jage.Testing.dll");
    if (!platform::exists(testing)) return stop("Jage.Testing.dll not found next to Jage.Runtime.dll (JAGE_TESTING_ASSEMBLY): " + testing);
    const std::string project_hz = std::to_string(sim::project_base_hz());
    std::string argument = "--assembly";
    argument += '\0';
    argument += assembly;
    for (const std::string_view name : {"--filter", "--hz", "--max-frames", "--project"}) {
        std::string_view value = name == "--project" ? std::string_view(project) : option(args, name);
        // the project's own rate, where it names one and the call does not
        if (name == "--hz" && value.empty() && sim::project_base_hz(0) != 0) value = project_hz;
        if (value.empty()) continue;
        argument += '\0';
        argument += name;
        argument += '\0';
        argument += value;
    }
    for (const std::string_view name : {"--list", "--json"}) {
        if (!flag(args, name)) continue;
        argument += '\0';
        argument += name;
    }
    const bool started = jobs::started();
    if (!started) {
        (void)apply_gc_environment(default_gc_profile());
        std::string diag_error;
        if (!prepare_clr_diagnostics(diag_error)) return stop(diag_error);
        jobs::start(static_cast<unsigned>(number(args, "--workers", 0)));
    }
    std::int32_t result = 2;
    // the runner steps its frames at --hz: loads finish in the frame that asks, as under jage play --fixed-hz
    const bool was_fixed = fixed_clock();
    set_fixed_clock(true);
    const std::uint64_t owner = next_migration_owner();
    const std::string_view file = platform::file_name(assembly);
    const std::string name(file.substr(0, file.size() - platform::extension(assembly).size()));
    bool called = false;
    {
        const UnitScope scope(0, name, owner);
        called = clr_call(testing, "Jage.Testing.Runner, Jage.Testing", "Run", argument, result, error);
    }
    std::int32_t clr = 0;
    bool collected = true;
    (void)retire_schema_code(owner, name, "script test", clr, collected, 10);
    end_run();
    set_fixed_clock(was_fixed);
    if (!started) jobs::stop();
    return called ? static_cast<int>(result) : stop(error);
}

// a project's C# compiled with the engine's own SDK; the result is one JSON object
int cmd_build(std::span<const std::string_view> args) {
    CodeBuild build;
    std::string_view trace_token;
    core::Progress progress(core::Progress::progress_requested(args));
    const auto refuse = [&](const std::string& message) { return progress.on() ? progress.refuse(message) : fail(message); };
    // a usage error begins no record: under --progress its text with exit 2 (manual 02, "Progress records")
    const auto usage_error = [&](const std::string& message) {
        if (!progress.on()) return fail(message);
        std::printf("%s\n", message.c_str());
        return 2;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--progress") continue;
        if (a == "--tests") build.tests = true;
        else if (a == "--editor") build.editor = true;
        else if (a == "--package") {
            if (i + 1 == args.size() || args[i + 1].starts_with("--")) return usage_error("script build: --package needs the name of a package of the project's");
            build.package = std::string(args[++i]);
        }
        else if (a == "--profile-child" && i + 1 < args.size()) {
            trace_token = args[++i];
            if (trace_token.empty() || trace_token.size() > 19 || trace_token.find_first_not_of("0123456789") != std::string_view::npos)
                return usage_error("script build: invalid profiler token");
        }
        else if (a == "--code") {
            if (std::string why; !read_code_choice(i + 1 < args.size() ? args[i + 1] : std::string_view(), build.debug, why)) return usage_error("script build: " + why);
            ++i;
        }
        else if (a == "--force") build.force = true;
        else if (a == "--server") build.server = true;
        else if (a == "--platform") {
            if (i + 1 == args.size() || args[i + 1].starts_with("--")) return usage_error("script build: --platform needs the target OS: macos, windows or linux");
            if (std::string os_error; !check_target_os(args[i + 1], os_error)) return usage_error("script build: --platform: " + os_error);
            build.target_os = std::string(args[++i]);
        }
        else if (a == "--project" && i + 1 < args.size()) build.project = std::string(args[++i]);
        else if (a == "--csproj" && i + 1 < args.size()) build.csproj = std::string(args[++i]);
        else if (!a.starts_with("--") && build.project.empty()) build.project = std::string(a);
        else return usage_error("script build: unknown argument " + std::string(a));
    }
    if (build.project.empty() == build.csproj.empty() || (!build.package.empty() && (build.project.empty() || build.tests)) || (build.editor && (build.project.empty() || !build.package.empty() || build.server)))
        return usage_error("script build: (<project> | --project <dir>) [--tests | --package <name>] [--editor] [--code <release|debug>] [--force] [--server] [--platform <macos|windows|linux>] [--progress] | --csproj <file> [--code <release|debug>] [--server] [--platform <macos|windows|linux>] [--progress]");
    if (!build.project.empty()) {
        core::EnginePinCheck pin_check;
        std::string pin_error;
        if (!platform::check_project_engine_pin(build.project, "script build", false, pin_check, pin_error)) return refuse(pin_error);
    }
    // the compiler reports no fractions, so each step names what runs until the next
    if (!progress.step(build.csproj.empty() ? "checking the game's code" : "compiling " + std::string(platform::file_name(platform::absolute_path(build.csproj))), 0, 0)) return 1;
    build.step = [&progress](std::string_view name) { (void)progress.step(std::string(name), 0, 0); };

    CodeResult r;
    std::string error;
    platform::ProfileRecorder child;
    const bool tracing = !trace_token.empty() && child.start(build.project, true, trace_token, 16ull << 20);
    const auto started = core::now();
    const bool built = build_project_code(build, r, error);
    if (tracing) {
        core::profile_point(core::TraceKind::Step, !built ? "C# check failed" : r.built ? "Build C#" : "Check C#, nothing to build",
                            "Scripting", 0, started, core::now());
        child.finish(built ? platform::RecordingEnd::Complete : platform::RecordingEnd::Failed);
    }
    if (!built) return refuse("script build: " + error);
    // who reads the progress goes on with the game's code and shows the fault beside it
    if (!r.editor_error.empty() && !progress.on()) return refuse("script build: the game's code is built, the editor code is not: " + r.editor_error);
    core::json::Object o;
    if (build.package.empty()) o.emplace_back("assembly", core::json::Value(r.assembly));
    if (build.tests || !build.package.empty()) o.emplace_back("tests", core::json::Value(r.test_assembly));
    if (!r.editor_assembly.empty()) o.emplace_back("editor", core::json::Value(r.editor_assembly));
    if (!r.editor_error.empty()) o.emplace_back("editor_error", core::json::Value(r.editor_error));
    o.emplace_back("code", core::json::Value(build.debug ? "debug" : "release"));
    o.emplace_back("built", core::json::Value(r.built));
    if (!r.notes.empty()) o.emplace_back("notes", core::json::Value(core::json::Array(r.notes.begin(), r.notes.end())));
    if (build.csproj.empty()) {
        o.emplace_back("inputs", core::json::Value(r.inputs.empty() ? std::string("untrusted") : r.inputs));
        o.emplace_back("content", core::json::Value(r.content));
        o.emplace_back("sources", core::json::Value(r.sources.empty() ? std::string("untrusted") : r.sources));
        if (!r.server_sources.empty()) o.emplace_back("server_sources", core::json::Value(r.server_sources));
    }
    o.emplace_back("seconds", core::json::Value(r.seconds));
    if (build.csproj.empty()) {
        core::json::Object check{{"walk_s", core::json::Value(r.check.walk_s)}, {"contents_s", core::json::Value(r.check.contents_s)}, {"lists_s", core::json::Value(r.check.lists_s)},
                                 {"lock_s", core::json::Value(r.check.lock_s)}, {"files", core::json::Value(static_cast<std::int64_t>(r.check.files))},
                                 {"read", core::json::Value(static_cast<std::int64_t>(r.check.read))}};
        o.emplace_back("check", core::json::Value(std::move(check)));
    }
    if (progress.on()) return progress.succeed(core::json::Value(std::move(o)));
    std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    return 0;
}

int cmd_abi(std::span<const std::string_view>) {
    std::printf("abi version %u layout %016" PRIx64 " functions %zu structs %zu\n", JAGE_ABI_VERSION, kAbiLayout, abi_functions().size(), abi_structs().size());
    return 0;
}

int cmd_script(std::span<const std::string_view> args) {
    if (args.empty()) return fail("script: run | build | test | gc | abi");
    const std::span<const std::string_view> rest = args.subspan(1);
    if (args[0] == "run") return cmd_run(rest);
    if (args[0] == "build") return cmd_build(rest);
    if (args[0] == "gc") return cmd_gc(rest);
    if (args[0] == "abi") return cmd_abi(rest);
    if (args[0] == "test") return cmd_test(rest);
    return fail("script: unknown subcommand " + std::string(args[0]));
}

}  // namespace

std::string run_json(const RunResult& r) {
    char b[1024];
    std::snprintf(b, sizeof b,
                  "{\"hash\": \"%016" PRIx64 "\", \"entities\": %" PRIu64 ", \"steps\": %" PRIu64 ", \"reload_ns\": %" PRId64 ", \"reload_collected\": %s"
                  ", \"steady_managed_bytes\": %" PRId64 ", \"gc_gen0\": %" PRIu64 ", \"gc_gen1\": %" PRIu64 ", \"gc_gen2\": %" PRIu64 ", \"gc_max_pause_ns\": %" PRId64
                  ", \"gc_total_pause_ns\": %" PRId64 ", \"gc_pauses_over_1ms\": %" PRIu64 ", \"managed_allocated_bytes\": %" PRId64 ", \"heap_start\": %" PRId64 ", \"heap_mid\": %" PRId64
                  ", \"heap_end\": %" PRId64 ", \"heap_max\": %" PRId64 ", \"gc_server\": %" PRId64 ", \"gc_limit\": %" PRId64 ", \"wall_ns\": %" PRId64
                  ", \"script_memory_held\": %" PRIu64 ", \"script_memory_left\": %" PRIu64 "}\n",
                  r.hash, r.entities, r.steps, r.reload_ns, r.reload_collected ? "true" : "false", r.steady_managed_bytes, r.gc.gen0, r.gc.gen1, r.gc.gen2,
                  r.gc.max_pause_ns, r.gc.total_pause_ns, r.gc.pauses_over_1ms, r.gc.allocated_bytes, r.heap_start, r.heap_mid, r.heap_end, r.gc.heap_max, r.gc_server, r.gc_limit, r.wall_ns,
                  r.script_memory_held, r.script_memory_left);
    return b;
}

std::string find_script_file(std::string_view file) {
    std::string dir;
    if (platform::get_env("JAGE_SCRIPTING_DIR", dir) && platform::exists(platform::join(dir, file))) return platform::join(dir, file);
    const std::string exe = platform::executable_directory();
    for (const char* d : {"../scripting", "scripting", "../csharp/bin", "csharp", "../../scripting", "../../csharp/bin", "../../../scripting", "../../../csharp/bin"}) {
        const std::string p = platform::normalize(platform::join(platform::join(exe, d), file));
        if (platform::exists(p)) return p;
    }
    return {};
}

RunResult run_game(const RunOptions& o) {
    RunResult r;
    const core::Nanoseconds t0 = core::now();
    ecs::World world;
    sim::Simulation sim(world, o.hz);
    sim.set_pace(o.realtime ? sim::Pace::RealTime : sim::Pace::Unbounded);
    struct RunEnd { ~RunEnd() { end_run(); } };
    const RunEnd run_end{};  // after the game left, before its world goes
    ScriptHost host(world, sim);
    std::string error;
    const bool loaded = o.static_entry != nullptr ? host.load_static(o.static_name, o.static_entry, o.static_exit, error)
                        : !o.module.empty()       ? host.load_module(o.module, error)
                                                  : host.load_assembly(o.assembly, error, o.gc);
    if (!loaded) {
        r.error = error;
        return r;
    }
    const std::uint32_t unit = host.units().front().id;
    std::int64_t base = 0;
    for (std::uint64_t step = 1; step <= o.steps; ++step) {
        if (step == o.reload_at) {
            if (!o.reload_from.empty()) {
                std::vector<std::uint8_t> bytes;
                if (!platform::read_file(o.reload_from, bytes) || !platform::write_file(host.unit(unit)->path, bytes)) {
                    r.error = "cannot copy " + o.reload_from;
                    return r;
                }
            }
            if (!host.reload(unit, error)) {
                r.error = error;
                return r;
            }
            r.reload_ns = host.unit(unit)->last_reload_ns;
            r.reload_collected = host.unit(unit)->last_unload_collected;
        }
        if (step == o.warmup + 1) {
            if (managed_attached()) r.heap_start = managed_control(JAGE_CONTROL_COLLECT);
            base = total_bytes(host.sim());
            reset_gc_totals();
            if (o.restart_workers_after_warmup != 0) {
                jobs::stop();
                jobs::start(o.restart_workers_after_warmup);
                world.command_barrier();
                world.set_phase_execution(ecs::PhaseExecution::Parallel);
            }
        }
        if (step == o.warmup + 1 + (o.steps - o.warmup) / 2 && r.heap_start >= 0) r.heap_mid = managed_control(JAGE_CONTROL_COLLECT);
        // no window loop turns the main run loop that Apple's speech events arrive on
        if (platform::speech::speaking()) (void)platform::speech::wait(0);
        if (o.realtime) (void)sim.run_paced(1);
        else sim.run(1);
        // the engine services' frame (scene loads, documents); a script's Application.Quit ends the run
        api().services_frame(static_cast<float>(1.0 / o.hz));
        host.end_frame(static_cast<float>(1.0 / o.hz));
        core::mark_frame();
        if (quit_requested()) break;
    }
    r.ok = true;
    r.hash = ecs::world_hash(world);
    r.entities = world.entity_count();
    r.steps = sim.step();
    r.systems = system_reports(host.sim());
    if (o.steps > o.warmup) r.steady_managed_bytes = total_bytes(host.sim()) - base;
    r.gc = gc_totals();
    if (managed_attached() && r.heap_start >= 0) r.heap_end = managed_control(JAGE_CONTROL_COLLECT);
    if (managed_attached()) {
        r.gc_server = managed_control(JAGE_CONTROL_GC_SERVER);
        r.gc_limit = managed_control(JAGE_CONTROL_GC_LIMIT);
    }
    r.wall_ns = core::now() - t0;
    // the game's speech ends with its run
    platform::speech::shutdown();
    std::vector<platform::speech::Event> spoken;
    (void)platform::speech::poll(spoken);
    r.script_memory_held = script_memory_live_bytes();
    if (!host.unload(unit, error)) core::emit(core::Severity::Error, "scripting", error);
    r.script_memory_left = script_memory_live_bytes();
    return r;
}

}  // namespace jage::scripting

JAGE_COMMAND("script", "scripting", "run C++ modules and C# games headless, compile a project's C#, run C# tests, GC profiles, the ABI",
             "run (--module <file> | --assembly <file> | --game cpp|cs) [--steps N] [--hz N] [--workers N] [--warmup N] [--realtime] [--reload-at K [--reload-from <file>]] [--gc <profile>] [--json] | build (<project> | --project <dir>) [--tests | --package <name>] [--editor] [--code <release|debug>] [--force] [--server] [--platform <macos|windows|linux>] [--progress] | build --csproj <file> [--code <release|debug>] [--server] [--platform <macos|windows|linux>] [--progress] | test (--assembly <file> [--project <dir>] | --project <dir> [--package <name>] [--code <release|debug>]) [--filter <text>] [--list] [--json] [--hz N] [--max-frames N] [--workers N] | gc [--profile <name>] [--all] [--msbuild <file>] | abi",
             &jage::scripting::cmd_script, Runs,
             {.values = "game steps hz workers warmup reload-at gc package platform filter max-frames profile code",
              .paths = "module assembly reload-from project csproj msbuild",
              .flags = "realtime json tests force server editor progress list all"});
