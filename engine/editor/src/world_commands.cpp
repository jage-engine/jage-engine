#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/ecs/determinism.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value hash_json(const ecs::World& w) {
    const ecs::WorldHash h = ecs::hash_world(w);
    Object o;
    o.emplace_back("hash", Value(ecs::hash_text(h.value)));
    o.emplace_back("tick", Value(static_cast<std::int64_t>(w.tick())));
    o.emplace_back("entities", Value(static_cast<std::int64_t>(w.entity_count())));
    Array parts;
    for (const ecs::WorldHashPart& p : h.parts) {
        Object e;
        e.emplace_back("name", Value(std::string(p.name)));
        e.emplace_back("hash", Value(ecs::hash_text(p.hash)));
        parts.emplace_back(Value(std::move(e)));
    }
    o.emplace_back("parts", Value(std::move(parts)));
    return Value(std::move(o));
}

std::string busy_message() {
    return "the job pool is busy (" + std::to_string(jobs::outstanding()) + " jobs queued or running): a scenario run restarts the pool, retry when it is idle";
}

// every count range-checked before it becomes an integer
bool scenario_options(const CommandArgs& a, ecs::ScenarioOptions& o, std::string& error) {
    std::uint64_t entities = 0, workers = 0;
    if (!a.whole("seed", 1, 0, kMaxWholeArg, o.seed, error) || !a.whole("entities", 2000, 0, 100'000'000, entities, error) ||
        !a.whole("steps", 100, 0, kMaxWholeArg, o.steps, error))
        return false;
    const Value* w = a.get("workers");
    if ((w == nullptr || w->type() != core::json::Type::Array) && !a.whole("workers", 0, 0, 1024, workers, error)) return false;
    o.entities = static_cast<std::size_t>(entities);
    o.workers = static_cast<unsigned>(workers);
    return true;
}

// world.hash: the play-mode world, a baked chunk file, or a scenario after `steps` steps
CommandResult world_hash_cmd(Session& s, const CommandArgs& a) {
    const std::string given = a.str("file");
    const std::string scenario = a.str("scenario");
    if (!given.empty()) {
        std::string file, path_error;
        if (!caller_path(s, "file", given, Reach::Read, file, path_error)) return CommandResult::fail(path_error);
        platform::MappedFile mapped;
        if (!mapped.open(file)) return CommandResult::fail("cannot open " + file);
        ecs::World w;
        if (!ecs::load_baked(w, mapped.bytes())) return CommandResult::fail("not a baked chunk file of this registry: " + file);
        return CommandResult::success(hash_json(w));
    }
    if (!scenario.empty()) {
        const ecs::Scenario* sc = ecs::find_scenario(scenario);
        if (sc == nullptr) return CommandResult::fail("unknown scenario " + scenario);
        ecs::ScenarioOptions o;
        std::string error;
        if (!scenario_options(a, o, error)) return CommandResult::fail(error);
        if (!ecs::parse_phase_execution(a.str("execution", "auto"), o.execution)) return CommandResult::fail("execution: auto, inline or parallel");
        // restarts the pool at the scenario's size: only safe while nothing is queued on it
        if (jobs::outstanding() != 0) return CommandResult::fail(busy_message());
        const bool was = jobs::started();
        const unsigned previous = jobs::worker_count();
        if (was) jobs::stop();
        jobs::start(o.workers);
        Value v;
        {
            ecs::World w;
            w.set_phase_execution(o.execution);
            const std::unique_ptr<ecs::ScenarioRun> run = sc->create(w, o.seed, o.entities);
            for (std::uint64_t k = 1; k <= o.steps; ++k) ecs::step_world(w, *run, k);
            v = hash_json(w);
        }
        jobs::stop();
        if (was) jobs::start(previous);
        return CommandResult::success(std::move(v));
    }
    if (s.world() == nullptr) return CommandResult::fail("not playing: start play mode, or pass a file or a scenario");
    return CommandResult::success(hash_json(*s.world()));
}

// world.determinism: the harness; returns the runs and the first difference
CommandResult world_determinism_cmd(Session&, const CommandArgs& a) {
    const std::string name = a.str("scenario", "ecs-churn");
    const ecs::Scenario* sc = ecs::find_scenario(name);
    if (sc == nullptr) return CommandResult::fail("unknown scenario " + name);
    if (jobs::outstanding() != 0) return CommandResult::fail(busy_message());
    ecs::DeterminismOptions o;
    std::string error;
    if (!scenario_options(a, o.scenario, error)) return CommandResult::fail(error);
    if (const Value* w = a.get("workers"); w != nullptr && w->type() == core::json::Type::Array) {
        o.workers.clear();
        for (const Value& x : w->as_array()) {
            if (!x.is_number() || !(x.as_double() >= 0) || !(x.as_double() <= 1024) || x.as_double() != static_cast<double>(static_cast<unsigned>(x.as_double())))
                return CommandResult::fail("workers: whole worker counts from 0 to 1024 (0: one per hardware thread)");
            o.workers.push_back(static_cast<unsigned>(x.as_double()));
        }
        if (o.workers.empty()) return CommandResult::fail("workers: a non-empty array of worker counts (0: one per hardware thread)");
    }
    // the second process is this executable's `world` command: the jage binary (the editor and `jage mcp`)
    if (a.num("processes", 1) >= 2) o.second_process = {platform::executable_path(), "world"};
    const ecs::DeterminismReport r = ecs::check_determinism(*sc, o);
    if (!r.error.empty()) return CommandResult::fail(r.error);
    Object out;
    out.emplace_back("scenario", Value(name));
    out.emplace_back("identical", Value(r.identical));
    Array runs;
    for (const std::string& l : r.runs) runs.emplace_back(Value(l));
    out.emplace_back("runs", Value(std::move(runs)));
    if (!r.identical) {
        out.emplace_back("reference", Value(r.reference));
        out.emplace_back("diverging", Value(r.diverging));
        out.emplace_back("step", Value(static_cast<std::int64_t>(r.step)));
        out.emplace_back("system", Value(r.system));
        out.emplace_back("component", Value(r.component));
    }
    return CommandResult::success(Value(std::move(out)));
}

double elapsed_us(std::int64_t since) { return static_cast<double>(platform::monotonic_ns() - since) / 1000.0; }

Value clock_json(const sim::Simulation& sim, const ecs::World& w) {
    Object o;
    o.emplace_back("step", Value(static_cast<std::int64_t>(sim.step())));
    o.emplace_back("utc", Value(sim::format_utc(sim.now_ns())));
    o.emplace_back("base_hz", Value(static_cast<std::int64_t>(sim.clock().base_hz)));
    o.emplace_back("entities", Value(static_cast<std::int64_t>(w.entity_count())));
    o.emplace_back("hash", Value(ecs::hash_text(ecs::world_hash(w))));
    return Value(std::move(o));
}

// world.snapshot: the play-mode world and its clock (or a scenario run of `steps` steps) into a snapshot file
CommandResult world_snapshot_cmd(Session& s, const CommandArgs& a) {
    const std::string given = a.str("file");
    if (given.empty()) return CommandResult::fail("file: where to write the snapshot");
    const std::string scenario = a.str("scenario");
    std::vector<std::uint8_t> bytes;
    std::string file, error;
    if (!caller_path(s, "file", given, Reach::Write, file, error)) return CommandResult::fail(error);
    Value v;
    std::int64_t t0 = 0;
    double capture_us = 0;
    if (!scenario.empty()) {
        std::uint64_t hz = 0, seed = 0, entities = 0, steps = 0;
        if (!a.whole("hz", sim::scenario_base_hz(scenario), 1, sim::kMaxBaseHz, hz, error) || !a.whole("seed", 1, 0, kMaxWholeArg, seed, error) ||
            !a.whole("entities", 1000, 0, 100'000'000, entities, error) || !a.whole("steps", 0, 0, kMaxWholeArg, steps, error))
            return CommandResult::fail(error);
        ecs::World w;
        sim::Simulation sim(w, static_cast<std::uint32_t>(hz));
        const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario(scenario, sim, w, seed, static_cast<std::size_t>(entities), error);
        if (d == nullptr) return CommandResult::fail(error);
        (void)sim.run(steps);
        t0 = platform::monotonic_ns();
        if (!sim::capture(sim, d.get(), bytes, error)) return CommandResult::fail(error);
        capture_us = elapsed_us(t0);
        v = clock_json(sim, w);
        v.set("scenario", Value(scenario));
    } else {
        if (s.world() == nullptr || s.simulation() == nullptr) return CommandResult::fail("not playing: start play mode, or pass a scenario");
        t0 = platform::monotonic_ns();
        if (!sim::capture(*s.simulation(), nullptr, bytes, error)) return CommandResult::fail(error);
        capture_us = elapsed_us(t0);
        v = clock_json(*s.simulation(), *s.world());
    }
    const std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::open(std::move(bytes), error);
    if (snap == nullptr) return CommandResult::fail(error);
    v.set("file", Value(file));
    v.set("bytes", Value(static_cast<std::int64_t>(snap->bytes().size())));
    v.set("capture_us", Value(capture_us));
    return answer_beside(s, a, "Write the world's snapshot", [snap, file, v = std::move(v)] {
        std::string why;
        return snap->write_file(file, why) ? CommandResult::success(v) : CommandResult::fail(why);
    });
}

// The snapshot of a file, read beside the frames of a window; `rest` goes on with it.
CommandResult snapshot_first(Session& s, const CommandArgs& a, const std::string& file, CommandResult (*rest)(Session&, const CommandArgs&, const std::shared_ptr<const ecs::Snapshot>&)) {
    const auto read = std::make_shared<std::shared_ptr<const ecs::Snapshot>>();
    return answer_beside(s, a, "Read the world's snapshot", [read, file] {
        std::string why;
        *read = ecs::Snapshot::read_file(file, why);
        return *read != nullptr ? CommandResult::success() : CommandResult::fail(why);
    }, [read, a, rest](Session& to, CommandResult r) { return r.ok ? rest(to, a, *read) : r; });
}

// world.restore: a snapshot file into the play-mode world, or into a new run of its scenario
CommandResult world_restored(Session& s, const CommandArgs& a, const std::shared_ptr<const ecs::Snapshot>& snap) {
    std::string error;
    std::uint64_t steps = 0;
    sim::RestoreOptions o;
    if (!a.whole("steps", 0, 0, kMaxWholeArg, steps, error) || !a.whole("seed", 0, 0, kMaxWholeArg, o.seed, error)) return CommandResult::fail(error);
    o.reseed = a.get("seed") != nullptr;
    if (s.world() != nullptr && s.simulation() != nullptr) {
        if (steps > 0)
            if (std::string why = mcp_code_refusal("world.restore", "with steps runs the game, which is project code"); !why.empty()) return CommandResult::refusal(std::move(why));
        // play mode keeps its own systems: the world and the clock come from the snapshot
        const bool paused = s.paused();
        const std::int64_t t0 = platform::monotonic_ns();
        if (!sim::restore(snap, *s.simulation(), nullptr, error, o)) return CommandResult::fail(error);
        if (paused && !s.project_code_open()) s.pause(true);  // the snapshot of a running game resumes none
        const double restore_us = elapsed_us(t0);
        (void)s.simulation()->run(steps);
        s.touch("play");
        Value v = clock_json(*s.simulation(), *s.world());
        v.set("restore_us", Value(restore_us));
        v.set("into", Value("play"));
        return CommandResult::success(std::move(v));
    }
    ecs::World w;
    sim::Simulation sim(w);
    std::unique_ptr<sim::ScenarioData> d;
    const std::int64_t t0 = platform::monotonic_ns();
    if (snap->has(sim::kScenarioSection)) {
        d = sim::restore_scenario(snap, sim, w, error, o);
        if (d == nullptr) return CommandResult::fail(error);
    } else if (!sim::restore(snap, sim, nullptr, error, o)) {
        return CommandResult::fail(error);
    }
    const double restore_us = elapsed_us(t0);
    const std::string restored_hash = ecs::hash_text(ecs::world_hash(w));
    sim.set_pace(sim::Pace::Unbounded);
    sim.pause(false);
    sim.stop_at(0);
    (void)sim.run(steps);
    Value v = clock_json(sim, w);
    v.set("restored_hash", Value(restored_hash));
    v.set("restore_us", Value(restore_us));
    if (d != nullptr) v.set("scenario", Value(d->scenario));
    return CommandResult::success(std::move(v));
}
CommandResult world_restore_cmd(Session& s, const CommandArgs& a) {
    std::string file = a.str("file"), error;
    if (const std::string given = file; !given.empty() && !caller_path(s, "file", given, Reach::Read, file, error)) return CommandResult::fail(error);
    std::uint64_t steps = 0;
    if (s.world() != nullptr && a.whole("steps", 0, 0, kMaxWholeArg, steps, error) && steps > 0)
        if (std::string why = mcp_code_refusal("world.restore", "with steps runs the game, which is project code"); !why.empty()) return CommandResult::refusal(std::move(why));
    return snapshot_first(s, a, file, &world_restored);
}

// world.fork: `forks` copy-on-write worlds from a snapshot, each `steps` long; `diverge`: seed + i
CommandResult world_forked(Session&, const CommandArgs& a, const std::shared_ptr<const ecs::Snapshot>& snap) {
    std::string error;
    std::uint64_t forks_n = 8;
    if (!a.whole("forks", 8, 1, 100000, forks_n, error)) return CommandResult::fail(error);
    const auto n = static_cast<double>(forks_n);
    std::uint64_t steps = 0;
    if (!a.whole("steps", 0, 0, kMaxWholeArg, steps, error)) return CommandResult::fail(error);
    const bool scenario = snap->has(sim::kScenarioSection);
    sim::SnapshotScenario sc;
    if (scenario && !sim::snapshot_scenario(*snap, sc, error)) return CommandResult::fail(error);
    struct Fork {
        ecs::World w;
        std::unique_ptr<sim::Simulation> sim;
        std::unique_ptr<sim::ScenarioData> d;
    };
    std::vector<std::unique_ptr<Fork>> forks;
    const std::int64_t t0 = platform::monotonic_ns();
    for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) {
        auto f = std::make_unique<Fork>();
        f->sim = std::make_unique<sim::Simulation>(f->w);
        sim::RestoreOptions o;
        o.fork = true;
        o.reseed = a.flag("diverge");
        o.seed = sc.seed + i;
        if (scenario) f->d = sim::restore_scenario(snap, *f->sim, f->w, error, o);
        if (scenario ? f->d == nullptr : !sim::restore(snap, *f->sim, nullptr, error, o)) return CommandResult::fail(error);
        forks.push_back(std::move(f));
    }
    const double fork_us = elapsed_us(t0) / n;
    const ecs::WorldMemory m = ecs::memory_use(forks[0]->w);
    std::set<std::uint64_t> distinct;
    for (const std::unique_ptr<Fork>& f : forks) {
        f->sim->set_pace(sim::Pace::Unbounded);
        f->sim->pause(false);
        f->sim->stop_at(0);
        (void)f->sim->run(steps);
        distinct.insert(ecs::world_hash(f->w));
    }
    Value v = clock_json(*forks[0]->sim, forks[0]->w);
    v.set("forks", Value(static_cast<std::int64_t>(forks.size())));
    v.set("snapshot_bytes", Value(static_cast<std::int64_t>(snap->bytes().size())));
    v.set("fork_us", Value(fork_us));
    v.set("table_bytes", Value(static_cast<std::int64_t>(m.table_bytes)));
    v.set("shared_chunk_bytes", Value(static_cast<std::int64_t>(m.shared_chunk_bytes)));
    v.set("slab_committed_bytes", Value(static_cast<std::int64_t>(m.slab_committed_bytes)));
    v.set("slab_reserved_bytes", Value(static_cast<std::int64_t>(m.slab_reserved_bytes)));
    v.set("distinct_hashes", Value(static_cast<std::int64_t>(distinct.size())));
    if (scenario) v.set("scenario", Value(sc.name));
    return CommandResult::success(std::move(v));
}
CommandResult world_fork_cmd(Session& s, const CommandArgs& a) {
    std::string error;
    if (const std::string given = a.str("file"); !given.empty()) {
        std::string file;
        return caller_path(s, "file", given, Reach::Read, file, error) ? snapshot_first(s, a, file, &world_forked) : CommandResult::fail(error);
    }
    if (s.world() == nullptr || s.simulation() == nullptr) return CommandResult::fail("not playing: start play mode, or pass a snapshot file");
    std::vector<std::uint8_t> bytes;
    if (!sim::capture(*s.simulation(), nullptr, bytes, error)) return CommandResult::fail(error);
    const std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::open(std::move(bytes), error);
    return snap != nullptr ? world_forked(s, a, snap) : CommandResult::fail(error);
}

constexpr CommandParam kWorldHash[] = {
    {"file", "string", "a baked chunk file to load and hash", false},
    {"scenario", "string", "a determinism scenario to run and hash (jage world scenarios lists them)", false},
    {"steps", "number", "scenario steps (default 100)", false},
    {"seed", "number", "scenario seed (default 1)", false},
    {"entities", "number", "scenario entities (default 2000)", false},
    {"workers", "number", "job workers for the scenario (0: one per hardware thread)", false},
    {"execution", "string", "how the scenario's phases run: auto (default), inline or parallel; the hash is the same", false}};
constexpr CommandParam kWorldDeterminism[] = {
    {"scenario", "string", "the scenario (default ecs-churn)", false},
    {"steps", "number", "steps per run (default 100)", false},
    {"seed", "number", "seed (default 1)", false},
    {"entities", "number", "entities (default 2000)", false},
    {"workers", "array", "worker counts, one run each with every phase on the pool (default [1, 2, 4, 8, 0], 0: one per hardware thread); one more run has every phase inline", false},
    {"processes", "number", "2 adds a run in a second jage process (default 1)", false}};
constexpr CommandParam kWorldSnapshot[] = {
    {"file", "string", "the snapshot file to write", true},
    {"scenario", "string", "capture a run of this scenario instead of the play-mode world", false},
    {"steps", "number", "scenario steps before the capture (default 0)", false},
    {"seed", "number", "scenario seed (default 1)", false},
    {"entities", "number", "scenario entities (default 1000)", false},
    {"hz", "number", "base rate (default: the scenario's)", false}};
constexpr CommandParam kWorldRestore[] = {
    {"file", "string", "the snapshot file", true},
    {"steps", "number", "steps to run after the restore (default 0)", false},
    {"seed", "number", "build the scenario's systems with this seed instead of the stored one", false}};
constexpr CommandParam kWorldFork[] = {
    {"file", "string", "the snapshot file (default: the play-mode world and clock)", false},
    {"forks", "number", "worlds to fork (default 8)", false},
    {"steps", "number", "steps each fork runs (default 0)", false},
    {"diverge", "bool", "fork i builds its scenario's systems with the stored seed + i", false}};
}  // namespace

void link_world_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("world.hash", "World Hash", "Play", "", "hashes the play-mode world (or a baked chunk file, or a scenario after N steps): the value and every part (tick, entities, layout, each component, commands)", kWorldHash, &world_hash_cmd, false, false, false, None);
JAGE_EDITOR_COMMAND("world.determinism", "Check Determinism", "Play", "", "runs a scenario with several worker counts, inline and in a second process and reports the first step, system and component that differ", kWorldDeterminism, &world_determinism_cmd, false, false, false, Runs);
JAGE_EDITOR_COMMAND("world.snapshot", "Save World Snapshot", "Play", "", "captures the play-mode world and clock (or a scenario run) into a snapshot file that restores bit-identically: entities, chunks, change versions, pending commands, the clock", kWorldSnapshot, &world_snapshot_cmd, false, false, false, None);
JAGE_EDITOR_COMMAND("world.restore", "Restore World Snapshot", "Play", "", "restores a snapshot file into the play-mode world and clock (or, not playing, into a new run of its scenario that continues for steps) and returns the hash", kWorldRestore, &world_restore_cmd, false, false, false, None);
JAGE_EDITOR_COMMAND("world.fork", "Fork World Snapshot", "Play", "", "forks a snapshot (a file or the play-mode world) into many copy-on-write worlds, runs each for steps (diverging seeds on request) and reports fork time, memory and distinct hashes", kWorldFork, &world_fork_cmd, false, false, false, Runs);
