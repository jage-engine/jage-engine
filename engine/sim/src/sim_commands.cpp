// `jage sim`: the time domain headless, one clock per invocation driven by a sequence of actions.
#include <charconv>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"

namespace jage::sim {
namespace {

constexpr const char* kUsage =
    "sim [--scenario <name>] [--seed <n>] [--entities <n>] [--hz <base rate>] [--epoch <UTC>] [--workers <n>] [--execution auto|inline|parallel] [--hashes] <action>...\n"
    "  actions: run <n> | step [n] | pause | resume | until <step|UTC> | frames <n> [fps] | scale <x|a/b> | pace realtime|unbounded |\n"
    "           stop-at <step|UTC> | hash | status   (the pace starts unbounded)\n"
    "  sim scenarios";

bool parse_u64(std::string_view s, std::uint64_t& v) {
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc() && p == s.data() + s.size() && !s.empty();
}

// a step number or a UTC time into a step of `c`
bool parse_point(std::string_view s, const Clock& c, std::uint64_t& step) {
    if (parse_u64(s, step)) return true;
    std::int64_t utc = 0;
    if (!parse_utc(s, utc)) return false;
    step = c.step_at_or_after(utc);
    return true;
}

struct HashPrinter {
    static void main(ecs::World& w, const Tick& t, void*) { std::printf("step %llu %s\n", static_cast<unsigned long long>(t.step), ecs::hash_text(ecs::world_hash(w)).c_str()); }
};

JAGE_SYSTEM("print-hash", "sim") {
    s.internal();
    s.group(Group::LateSimulation).order(std::numeric_limits<std::int32_t>::max()).doc("prints the world hash after every step (the --hashes option)");
}

void print_status(const Simulation& sim, ecs::World& w) {
    const Clock& c = sim.clock();
    std::printf("step %llu utc %s base %u Hz pace %.*s scale %u/%u %s hash %s entities %zu\n", static_cast<unsigned long long>(c.step),
                format_utc(c.now_ns()).c_str(), c.base_hz, static_cast<int>(pace_name(sim.pace()).size()), pace_name(sim.pace()).data(), sim.scale_num(),
                sim.scale_den(), sim.paused() ? "paused" : "running", ecs::hash_text(ecs::world_hash(w)).c_str(), w.entity_count());
}

class Pool {
public:
    explicit Pool(unsigned workers) : was_(jobs::started()), previous_(jobs::worker_count()) {
        if (was_) jobs::stop();
        jobs::start(workers);
    }
    ~Pool() {
        jobs::stop();
        if (was_) jobs::start(previous_);
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
private:
    bool was_;
    unsigned previous_;
};

int fail(const std::string& message) {
    core::emit(core::Severity::Error, "sim", message);
    return 2;
}

int cmd_sim(std::span<const std::string_view> args) {
    if (!args.empty() && !args.front().starts_with('-')) {
        const auto* action = core::find_command("sim-" + std::string(args.front()));
        if (action && action->subsystem == "sim" && action->code == core::CodeUse::None)
            return core::run_command(*action, args.subspan(1));
    }
    if (!args.empty() && args[0] == "scenarios") {
        for (const Scenario& s : scenarios()) {
            std::printf("%-16.*s %u Hz  %.*s\n", static_cast<int>(s.name.size()), s.name.data(), s.base_hz, static_cast<int>(s.summary.size()), s.summary.data());
            if (!s.params_doc.empty()) std::printf("%-16s parameters: %.*s\n", "", static_cast<int>(s.params_doc.size()), s.params_doc.data());
        }
        for (const ecs::Scenario& s : ecs::scenarios())
            std::printf("%-16.*s (ECS, every system each step)  %.*s\n", static_cast<int>(s.name.size()), s.name.data(), static_cast<int>(s.summary.size()), s.summary.data());
        return 0;
    }
    std::string scenario = "multirate";
    std::uint64_t seed = 1, entities = 1000, hz = 0, workers = 0;
    std::int64_t epoch = 0;
    bool hashes = false;
    ecs::PhaseExecution execution = ecs::PhaseExecution::Auto;
    std::size_t i = 0;
    for (; i < args.size() && args[i].starts_with("--"); ++i) {
        const std::string_view a = args[i];
        if (a == "--hashes") { hashes = true; continue; }
        if (i + 1 >= args.size()) return fail(std::string("sim: ") + std::string(a) + " needs a value\n" + kUsage);
        const std::string_view v = args[++i];
        bool ok = true;
        if (a == "--scenario") scenario = std::string(v);
        else if (a == "--seed") ok = parse_u64(v, seed);
        else if (a == "--entities") ok = parse_u64(v, entities);
        else if (a == "--hz") ok = parse_u64(v, hz) && hz >= 1 && hz <= kMaxBaseHz;
        else if (a == "--workers") ok = parse_u64(v, workers) && workers <= 1024;
        else if (a == "--epoch") ok = parse_utc(v, epoch);
        else if (a == "--execution") ok = ecs::parse_phase_execution(v, execution);
        else ok = false;
        if (!ok) return fail(std::string("sim: bad option ") + std::string(a) + " " + std::string(v) + "\n" + kUsage);
    }
    const Pool pool(static_cast<unsigned>(workers));
    ecs::World w;
    w.set_phase_execution(execution);
    Simulation sim(w, hz != 0 ? static_cast<std::uint32_t>(hz) : scenario_base_hz(scenario), epoch);
    std::string error;
    const std::unique_ptr<ScenarioData> data = create_scenario(scenario, sim, w, seed, static_cast<std::size_t>(entities), error);
    if (data == nullptr) return fail("sim: " + error);
    sim.set_pace(Pace::Unbounded);  // headless: as fast as possible until `pace realtime`
    if (hashes) (void)sim.add(hash_printer());
    const std::uint64_t errors_before = core::diagnostic_counts().error;
    for (; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool has_value = i + 1 < args.size();
        std::uint64_t n = 0;
        if (a == "run") {
            if (!has_value || !parse_u64(args[i + 1], n)) return fail("sim: run <steps>");
            ++i;
            const std::int64_t t0 = platform::monotonic_ns();
            if (sim.pace() == Pace::RealTime) {
                const PacedResult r = sim.run_paced(n);
                std::printf("run %llu steps in real time at %u/%u: late mean %lld ns, p99 %lld ns, max %lld ns, %llu slips%s\n", static_cast<unsigned long long>(r.steps),
                            sim.scale_num(), sim.scale_den(), static_cast<long long>(r.mean_late_ns), static_cast<long long>(r.p99_late_ns), static_cast<long long>(r.max_late_ns),
                            static_cast<unsigned long long>(r.slips), r.stopped ? ", stopped" : "");
            } else {
                const std::uint64_t done = sim.run(n);
                const double seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
                std::printf("run %llu steps unbounded in %.3f s (%.0f steps per second)%s\n", static_cast<unsigned long long>(done), seconds,
                            seconds > 0 ? static_cast<double>(done) / seconds : 0.0, sim.paused() && done < n ? ", stopped" : "");
            }
        } else if (a == "step") {
            n = 1;
            if (has_value && parse_u64(args[i + 1], n)) ++i;
            sim.pause(true);
            std::uint64_t done = 0;
            for (std::uint64_t k = 0; k < n; ++k) done += sim.step_once();
            std::printf("step %llu\n", static_cast<unsigned long long>(done));
        } else if (a == "pause" || a == "resume") {
            sim.pause(a == "pause");
            std::printf("%s at step %llu\n", a == "pause" ? "paused" : "resumed", static_cast<unsigned long long>(sim.step()));
        } else if (a == "until" || a == "stop-at") {
            if (!has_value || !parse_point(args[i + 1], sim.clock(), n)) return fail("sim: " + std::string(a) + " <step|YYYY-MM-DDTHH:MM:SSZ>");
            ++i;
            if (a == "stop-at") {
                // a point the clock has reached (a UTC time at or before the epoch is step 0) stops now
                if (n <= sim.step()) { sim.pause(true); std::printf("stop at step %llu: reached, paused at %llu\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(sim.step())); }
                else { sim.stop_at(n); std::printf("stop at step %llu\n", static_cast<unsigned long long>(n)); }
                continue;
            }
            const std::uint64_t done = sim.pace() == Pace::RealTime ? sim.run_paced(n > sim.step() ? n - sim.step() : 0).steps : sim.run_until(n);
            std::printf("until step %llu: ran %llu\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(done));
        } else if (a == "frames") {
            if (!has_value || !parse_u64(args[i + 1], n)) return fail("sim: frames <count> [fps]");
            ++i;
            std::uint64_t fps = 60;
            if (i + 1 < args.size() && parse_u64(args[i + 1], fps)) ++i;
            if (fps == 0 || fps > std::numeric_limits<std::uint32_t>::max()) return fail("sim: frames: fps must be 1 to 4294967295");
            std::uint64_t steps = 0, behind = 0;
            // captured frames: a step due within a real nanosecond after a frame's floored end is the frame's at every scale
            const std::uint32_t before = sim.capture_framerate();
            sim.set_capture_framerate(static_cast<std::uint32_t>(fps));
            for (std::uint64_t f = 0; f < n; ++f) {
                const FrameResult r = sim.frame(0);
                steps += r.steps;
                behind += r.behind ? 1 : 0;
            }
            sim.set_capture_framerate(before);
            std::printf("frames %llu at %llu fps: %llu steps, %llu behind, alpha %.6f\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(fps),
                        static_cast<unsigned long long>(steps), static_cast<unsigned long long>(behind), sim.alpha());
        } else if (a == "scale") {
            std::uint32_t num = 1, den = 1;
            if (!has_value || !parse_scale(args[i + 1], num, den) || !sim.set_scale(num, den)) return fail("sim: scale <x|a/b> (1 to 1000000)");
            ++i;
        } else if (a == "pace") {
            if (!has_value || (args[i + 1] != "realtime" && args[i + 1] != "unbounded")) return fail("sim: pace realtime|unbounded");
            sim.set_pace(args[i + 1] == "unbounded" ? Pace::Unbounded : Pace::RealTime);
            ++i;
        } else if (a == "hash") {
            std::printf("hash %s\n", ecs::hash_text(ecs::world_hash(w)).c_str());
        } else if (a == "status") {
            print_status(sim, w);
        } else {
            return fail("sim: unknown action " + std::string(a) + "\n" + kUsage);
        }
    }
    print_status(sim, w);
    std::printf("phases %.*s: %llu inline, %llu on %u workers\n", static_cast<int>(ecs::phase_execution_name(execution).size()), ecs::phase_execution_name(execution).data(),
                static_cast<unsigned long long>(w.phase_stats().inline_phases), static_cast<unsigned long long>(w.phase_stats().parallel_phases), jobs::worker_count());
    for (const SystemInfo& s : sim.systems()) {
        std::printf("  %-12.*s %-15.*s %7u Hz  period %u  phase %u  runs %llu\n", static_cast<int>(s.name.size()), s.name.data(), static_cast<int>(group_name(s.group).size()),
                    group_name(s.group).data(), s.hz == 0 ? sim.clock().base_hz : s.hz, s.period, s.phase, static_cast<unsigned long long>(s.runs));
        if (s.simulation_lod)
            std::printf("    LOD rows updated %llu skipped %llu\n", static_cast<unsigned long long>(s.selected_rows), static_cast<unsigned long long>(s.skipped_rows));
    }
    if (core::diagnostic_counts().error != errors_before) return fail("sim: the scenario emitted Error diagnostics");
    return 0;
}

}  // namespace

System hash_printer() {
    System s = declared("print-hash");
    s.main = &HashPrinter::main;
    return s;
}

}  // namespace jage::sim

JAGE_COMMAND("sim", "sim",
             "run a scenario on the time domain's clock headless: run, single steps, pause and resume, run until a step or UTC time, real-time frames with a scale, unbounded fast-forward",
             "[--scenario <name>] [--seed <n>] [--entities <n>] [--hz <n>] [--epoch <UTC>] [--workers <n>] [--execution auto|inline|parallel] [--hashes] run <n> | step [n] | pause | resume | until <step|UTC> | frames <n> [fps] | scale <x|a/b> | pace realtime|unbounded | stop-at <step|UTC> | hash | status | scenarios",
             &jage::sim::cmd_sim, None,
             {.values = "scenario seed entities hz epoch workers execution", .flags = "hashes"});
