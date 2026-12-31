#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/run.hpp"

namespace jage::sim {
namespace {

bool parse_u64(std::string_view s, std::uint64_t& v) {
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc() && p == s.data() + s.size() && !s.empty();
}

int fail(const std::string& message) {
    core::emit(core::Severity::Error, "sim", message);
    std::printf("error: %s\n", message.c_str());
    return 2;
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

struct Args {
    std::string dir, out, scenario, inputs, project, execution = "auto";
    std::uint64_t seed = 1, entities = 1000, hz = 0, steps = 1000, workers = 0, keyframe_every = 10'000, hash_every = 1, seek = 0, to = 0;
    std::int64_t epoch = 0;
    bool seek_given = false, to_given = false, strict = false, hashes = false, keep_going = false, datasets_given = false;
    std::vector<DatasetRef> datasets;
    core::json::Value params;
};

bool parse_args(std::span<const std::string_view> args, Args& a, std::string& error) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view k = args[i];
        if (k == "--strict") { a.strict = true; continue; }
        if (k == "--hashes") { a.hashes = true; continue; }
        if (k == "--continue") { a.keep_going = true; continue; }
        if (k == "--dataset") {
            if (i + 4 >= args.size()) { error = "--dataset needs <id> <version> <licence> <file>"; return false; }
            DatasetRef d;
            if (!dataset_from_file(args[i + 1], args[i + 2], args[i + 3], args[i + 4], d, error)) return false;
            a.datasets.push_back(std::move(d));
            a.datasets_given = true;
            i += 4;
            continue;
        }
        if (!k.starts_with("--")) {
            if (!a.dir.empty()) { error = "one recording directory"; return false; }
            a.dir = std::string(k);
            continue;
        }
        if (i + 1 >= args.size()) { error = std::string(k) + " needs a value"; return false; }
        const std::string_view v = args[++i];
        bool ok = true;
        if (k == "--scenario") a.scenario = std::string(v);
        else if (k == "--out") a.out = std::string(v);
        else if (k == "--inputs") a.inputs = std::string(v);
        else if (k == "--project") a.project = std::string(v);
        else if (k == "--execution") { ecs::PhaseExecution m{}; ok = ecs::parse_phase_execution(v, m); a.execution = std::string(v); }
        else if (k == "--seed") ok = parse_u64(v, a.seed);
        else if (k == "--entities") ok = parse_u64(v, a.entities);
        else if (k == "--hz") ok = parse_u64(v, a.hz) && a.hz >= 1 && a.hz <= kMaxBaseHz;
        else if (k == "--steps") ok = parse_u64(v, a.steps);
        else if (k == "--workers") ok = parse_u64(v, a.workers) && a.workers <= 1024;
        else if (k == "--keyframe-every") ok = parse_u64(v, a.keyframe_every);
        else if (k == "--hash-every") ok = parse_u64(v, a.hash_every) && a.hash_every >= 1 && a.hash_every <= 0xFFFFFFFFu;
        else if (k == "--seek") { ok = parse_u64(v, a.seek); a.seek_given = true; }
        else if (k == "--to") { ok = parse_u64(v, a.to); a.to_given = true; }
        else if (k == "--epoch") ok = parse_utc(v, a.epoch);
        else if (k == "--params") { core::json::ParseError pe; ok = core::json::parse(v, a.params, pe) && a.params.type() == core::json::Type::Object; }
        else ok = false;
        if (!ok) { error = "bad option " + std::string(k) + " " + std::string(v); return false; }
    }
    return true;
}

double seconds(std::int64_t ns) { return static_cast<double>(ns) / 1e9; }

struct TimedInput {
    std::uint64_t step = 0;
    core::json::Value input;
};

// JSON lines: {"step": k, "op": ...}; an input of step k is recorded between steps k - 1 and k, so step k applies it
bool read_inputs(const std::string& file, std::vector<TimedInput>& out, std::string& error) {
    std::string text;
    if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
    std::size_t line = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view l = std::string_view(text).substr(at, end - at);
        at = end + 1;
        ++line;
        if (l.find_first_not_of(" \t\r") == std::string_view::npos) continue;
        TimedInput in;
        core::json::ParseError pe;
        if (!core::json::parse(l, in.input, pe)) { error = file + ":" + std::to_string(line) + ": " + pe.message; return false; }
        const core::json::Value* s = in.input.type() == core::json::Type::Object ? in.input.find("step") : nullptr;
        if (s == nullptr || s->type() != core::json::Type::Int || s->as_int() < 1) { error = file + ":" + std::to_string(line) + ": step (the step that applies the input, at least 1) is missing"; return false; }
        in.step = static_cast<std::uint64_t>(s->as_int());
        out.push_back(std::move(in));
    }
    std::stable_sort(out.begin(), out.end(), [](const TimedInput& a, const TimedInput& b) { return a.step < b.step; });
    return true;
}

void print_differences(const Replay& r) {
    if (r.differences().empty()) { std::printf("versions: identical to the recording\n"); return; }
    for (const VersionDifference& d : r.differences())
        std::printf("version difference: %s: recorded %s, now %s\n", d.what.c_str(), d.recorded.c_str(), d.current.c_str());
}

struct HashPrinter final : StepObserver {
    StepObserver* inner = nullptr;
    void before_step(Simulation& s, std::uint64_t k) override { inner->before_step(s, k); }
    void after_step(Simulation& s, std::uint64_t k) override {
        inner->after_step(s, k);
        std::printf("step %llu %s\n", static_cast<unsigned long long>(k), ecs::hash_text(ecs::world_hash(s.world())).c_str());
    }
};

std::atomic<RunProjectBinder> g_project_binder{nullptr};

// --project binds its folder as the script services' project before anything runs; empty without --project
std::string run_project(const Args& a, std::string& error) {
    if (a.project.empty()) return {};
    if (!platform::exists(platform::join(a.project, "project.json"))) { error = "--project: no project.json in " + a.project; return {}; }
    const RunProjectBinder binder = run_project_binder();
    if (binder == nullptr) { error = "--project: this build binds no project (it carries no script services)"; return {}; }
    std::string folder = platform::normalize(a.project);
    binder(folder);
    return folder;
}

int run_record(const Args& a) {
    if (a.scenario.empty() || a.out.empty()) return fail("run record: --scenario <name> and --out <dir> are required");
    std::vector<TimedInput> inputs;
    std::string error;
    const std::string project = run_project(a, error);
    if (!error.empty()) return fail("run record: " + error);
    if (!a.inputs.empty() && !read_inputs(a.inputs, inputs, error)) return fail("run record: " + error);
    ScenarioRecording q;
    q.scenario = a.scenario;
    q.seed = a.seed;
    q.entities = a.entities;
    q.steps = a.steps;
    q.hz = static_cast<std::uint32_t>(a.hz);
    q.epoch_ns = a.epoch;
    q.params = a.params;
    (void)ecs::parse_phase_execution(a.execution, q.execution);
    q.options.keyframe_every = a.keyframe_every;
    q.options.hash_every = static_cast<std::uint32_t>(a.hash_every);
    q.options.datasets = a.datasets;
    for (TimedInput& in : inputs) q.inputs.emplace_back(in.step, std::move(in.input));
    const Pool pool(static_cast<unsigned>(a.workers));
    Recording r;
    const std::int64_t t0 = platform::monotonic_ns();
    if (!record_scenario(q, r, error)) return fail("run record: " + error);
    const std::int64_t t1 = platform::monotonic_ns();
    if (!write_recording(a.out, r, error)) return fail("run record: " + error);
    const RunManifest& m = r.manifest;
    std::size_t keyframe_bytes = 0;
    for (const KeyframeRef& k : m.keyframes) keyframe_bytes += static_cast<std::size_t>(k.bytes);
    std::printf("recorded %s steps %llu to %llu inputs %llu log %llu bytes (%.2f per step) keyframes %zu (%zu bytes) final hash %s\n", m.scenario.c_str(),
                static_cast<unsigned long long>(m.first_step), static_cast<unsigned long long>(m.last_step), static_cast<unsigned long long>(m.input_steps),
                static_cast<unsigned long long>(m.log_bytes), m.last_step > m.first_step ? static_cast<double>(m.log_bytes) / static_cast<double>(m.last_step - m.first_step) : 0.0,
                m.keyframes.size(), keyframe_bytes, ecs::hash_text(m.final_hash).c_str());
    std::printf("record wall time %.3f s (%.0f steps per second, not stored in the recording)\n", seconds(t1 - t0),
                t1 > t0 ? static_cast<double>(m.last_step - m.first_step) / seconds(t1 - t0) : 0.0);
    if (!project.empty()) std::printf("project: %s\n", project.c_str());
    return 0;
}

std::unique_ptr<Replay> open_replay(const Args& a, std::string& error) {
    Recording r;
    if (!read_recording(a.dir, r, error)) return nullptr;
    ReplayOptions o;
    o.strict = a.strict;
    o.stop_on_divergence = !a.keep_going;
    if (a.datasets_given) o.host_datasets = &a.datasets;
    return Replay::open(std::move(r), o, error);
}

int report(const Replay& r, const std::string& what) {
    if (r.diverged()) {
        std::printf("%s: diverged at step %llu: recorded %s, replayed %s (%llu steps matched before)\n", what.c_str(), static_cast<unsigned long long>(r.divergence().step),
                    ecs::hash_text(r.divergence().recorded).c_str(), ecs::hash_text(r.divergence().replayed).c_str(), static_cast<unsigned long long>(r.checked_steps()));
        return 1;
    }
    return 0;
}

int run_replay(const Args& a, bool verify) {
    if (a.dir.empty()) return fail("run " + std::string(verify ? "verify" : "replay") + ": a recording directory");
    std::string error;
    const std::string project = run_project(a, error);
    if (!error.empty()) return fail("run " + std::string(verify ? "verify" : "replay") + ": " + error);
    if (!project.empty()) std::printf("project: %s\n", project.c_str());
    std::unique_ptr<Replay> rp = open_replay(a, error);
    if (rp == nullptr) return fail("run: " + error);
    const RunManifest& m = rp->manifest();
    std::printf("recording %s seed %llu steps %llu to %llu at %u Hz, inputs on %llu steps, %zu keyframes, engine %s\n", m.scenario.empty() ? "(host systems)" : m.scenario.c_str(),
                static_cast<unsigned long long>(m.seed), static_cast<unsigned long long>(m.first_step), static_cast<unsigned long long>(m.last_step), m.base_hz,
                static_cast<unsigned long long>(m.input_steps), m.keyframes.size(), m.engine_version.c_str());
    print_differences(*rp);
    if (!m.host_datasets.empty() && !a.datasets_given)
        std::printf("host datasets: %zu recorded, not compared (name them with --dataset <id> <version> <licence> <file>)\n", m.host_datasets.size());
    const std::size_t build_differences = rp->differences().size();
    const Pool pool(static_cast<unsigned>(a.workers));
    if (!rp->build(error)) return fail("run: " + error);
    // the scenario's datasets are known once it is built: their differences, still before the first step
    for (std::size_t i = build_differences; i < rp->differences().size(); ++i) {
        const VersionDifference& d = rp->differences()[i];
        std::printf("version difference: %s: recorded %s, now %s\n", d.what.c_str(), d.recorded.c_str(), d.current.c_str());
    }
    ecs::PhaseExecution exec{};
    (void)ecs::parse_phase_execution(a.execution, exec);
    rp->world()->set_phase_execution(exec);
    HashPrinter printer;
    if (a.hashes) {
        printer.inner = rp.get();
        rp->simulation()->set_observer(&printer);
    }
    const std::int64_t t0 = platform::monotonic_ns();
    if (!verify && a.seek_given) {
        if (!rp->seek(a.seek, error)) return fail("run replay: " + error);
        std::uint64_t recorded = 0;
        const bool has = rp->log().hash_at(a.seek, recorded) || (a.seek == m.first_step && (recorded = m.start_hash, true));
        std::printf("seek %llu hash %s recorded %s\n", static_cast<unsigned long long>(rp->simulation()->step()), ecs::hash_text(ecs::world_hash(*rp->world())).c_str(),
                    has ? ecs::hash_text(recorded).c_str() : "(none at this step)");
        if (!a.to_given) {
            if (rp->simulation()->observer() == &printer) rp->simulation()->set_observer(rp.get());
            return report(*rp, "replay");
        }
    }
    const std::uint64_t to = !verify && a.to_given ? std::min(a.to, m.last_step) : m.last_step;
    if (to > rp->simulation()->step()) {
        rp->simulation()->stop_at(0);
        (void)rp->simulation()->run_until(to);
        rp->simulation()->stop_at(m.last_step);
    }
    const std::int64_t t1 = platform::monotonic_ns();
    if (rp->simulation()->observer() == &printer) rp->simulation()->set_observer(rp.get());
    const std::uint64_t final_hash = ecs::world_hash(*rp->world());
    std::printf("replayed to step %llu hash %s: %llu checked steps matched, inputs applied on %llu steps, %.3f s\n", static_cast<unsigned long long>(rp->simulation()->step()),
                ecs::hash_text(final_hash).c_str(), static_cast<unsigned long long>(rp->checked_steps()), static_cast<unsigned long long>(rp->applied_inputs()), seconds(t1 - t0));
    if (const int r = report(*rp, verify ? "verify" : "replay"); r != 0) return r;
    if (rp->simulation()->step() == m.last_step && final_hash != m.final_hash) {
        std::printf("%s: the final world hash %s differs from the recorded %s\n", verify ? "verify" : "replay", ecs::hash_text(final_hash).c_str(), ecs::hash_text(m.final_hash).c_str());
        return 1;
    }
    if (verify) {
        if (rp->simulation()->step() != m.last_step) { std::printf("verify: stopped at step %llu\n", static_cast<unsigned long long>(rp->simulation()->step())); return 1; }
        std::printf("verified: %llu steps, %llu hashes, %zu keyframes, final hash %s\n", static_cast<unsigned long long>(m.last_step - m.first_step),
                    static_cast<unsigned long long>(rp->checked_steps()), m.keyframes.size(), ecs::hash_text(m.final_hash).c_str());
    } else {
        std::printf("identical to the recording\n");
    }
    return 0;
}

int cmd_run(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("run")).c_str(), stdout); return 2; }
    const std::string_view sub = args[0];
    Args a;
    std::string error;
    if (!parse_args(args.subspan(1), a, error)) return fail("run " + std::string(sub) + ": " + error);
    if (sub == "record") return run_record(a);
    if (sub == "replay") return run_replay(a, false);
    if (sub == "verify") return run_replay(a, true);
    return fail("run: unknown subcommand " + std::string(sub) + "\n" + core::usage_text(*core::find_command("run")));
}

bool probe_record_replay() {
    ecs::World w;
    Simulation sim(w, 100);
    std::string error;
    const std::unique_ptr<ScenarioData> d = create_scenario("multirate", sim, w, 11, 200, error);
    if (d == nullptr) return false;
    RecordOptions o;
    o.keyframe_every = 100;
    std::unique_ptr<Recorder> rec = Recorder::start(sim, d.get(), o, error);
    if (rec == nullptr) return false;
    for (std::uint64_t k = 1; k <= 300; ++k) {
        if (k % 40 == 0) {
            core::json::Value in;
            core::json::ParseError pe;
            if (!core::json::parse(R"({"op": "create", "components": {"MultirateBody": {"px": 1.5, "vx": -0.25}, "MultirateDrive": {}, "MultirateReading": {}, "MultirateAge": {"lifespan": 9}}})", in, pe) ||
                !record_input(w, in, error))
                return false;
        }
        if (k % 25 == 0) {
            core::json::Value in;
            core::json::ParseError pe;
            if (!core::json::parse(R"({"op": "set", "entity": "3:1", "component": "MultirateBody", "value": {"px": 4, "py": -2, "vx": 0.5, "vy": 0.5}})", in, pe) || !record_input(w, in, error)) return false;
        }
        (void)sim.step_once();
    }
    Recording r;
    if (!rec->finish(r, error) || r.manifest.input_steps != 18) return false;
    std::unique_ptr<Replay> rp = Replay::open(std::move(r), ReplayOptions{}, error);
    if (rp == nullptr || !rp->build(error)) return false;
    (void)rp->run_to_end();
    if (rp->diverged() || rp->checked_steps() != 300 || ecs::world_hash(*rp->world()) != rp->manifest().final_hash) return false;
    std::uint64_t recorded = 0;
    return rp->seek(250, error) && rp->log().hash_at(250, recorded) && ecs::world_hash(*rp->world()) == recorded && !rp->diverged();
}

}  // namespace

void set_run_project_binder(RunProjectBinder binder) noexcept { g_project_binder.store(binder, std::memory_order_release); }
RunProjectBinder run_project_binder() noexcept { return g_project_binder.load(std::memory_order_acquire); }

}  // namespace jage::sim

JAGE_COMMAND("run", "sim", "record, replay and verify simulation runs: manifest, input log and keyframes",
             "record --scenario <name> --out <dir> [--steps <n>] [--seed <n>] [--entities <n>] [--hz <base rate>] [--epoch <UTC>] [--workers <n>] [--params <JSON "
             "object>] [--execution auto|inline|parallel] [--keyframe-every <n>] [--hash-every <n>] [--inputs <file.jsonl>] [--project <dir>] [--dataset <id> <version> <licence> "
             "<file>]... | replay <dir> [--project <dir>] [--seek <step>] [--to <step>] [--workers <n>] [--execution auto|inline|parallel] [--strict] [--hashes] "
             "[--continue] [--dataset <id> <version> <licence> <file>]... | verify <dir> [--project <dir>] [--workers <n>] [--execution auto|inline|parallel] "
             "[--strict] [--dataset <id> <version> <licence> <file>]...",
             &jage::sim::cmd_run, Runs,
             {.values = "scenario steps seed entities hz epoch workers params execution keyframe-every hash-every seek to",
              .paths = "out inputs project",
              .flags = "strict hashes continue",
              .group = {"dataset", 3, 1}});
JAGE_TEST_SCENE_PROBE("record-replay", "sim", &jage::sim::probe_record_replay);
