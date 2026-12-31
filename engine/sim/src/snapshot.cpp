// Snapshots of a simulation and `jage world snapshot|restore|fork`.
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"

namespace jage::sim {

bool capture(const Simulation& sim, const ScenarioData* scenario, std::vector<std::uint8_t>& out, std::string& error) {
    return capture(sim, scenario, sim.state(), out, error);
}

bool capture(const Simulation& sim, const ScenarioData* scenario, const TimeState& time, std::vector<std::uint8_t>& out, std::string& error) {
    JAGE_PROFILE_ZONE("sim-snapshot-capture", "sim");
    std::vector<ecs::SnapshotSection> sections;
    sections.push_back(ecs::SnapshotSection{ecs::kWorldSection, ecs::kWorldSectionVersion, {}});
    if (!ecs::capture_world(sim.world(), sections.back().bytes, error)) return false;
    sections.push_back(ecs::SnapshotSection{kTimeSection, 1, encode_time_state(time)});
    if (scenario != nullptr) {
        ecs::SnapshotSection s{kScenarioSection, 1, {}};
        const auto n = static_cast<std::uint32_t>(scenario->scenario.size());
        s.bytes.resize(4 + n + 16);
        std::memcpy(s.bytes.data(), &n, 4);
        std::memcpy(s.bytes.data() + 4, scenario->scenario.data(), n);
        std::memcpy(s.bytes.data() + 4 + n, &scenario->seed, 8);
        std::memcpy(s.bytes.data() + 12 + n, &scenario->entities, 8);
        sections.push_back(std::move(s));
        ecs::SnapshotSection state{kScenarioStateSection, 1, {}};
        scenario->save_state(state.bytes);
        sections.push_back(std::move(state));
        if (!scenario->params.is_null()) {
            const std::string text = core::json::write(scenario->params);
            sections.push_back(ecs::SnapshotSection{kScenarioParamsSection, 1, std::vector<std::uint8_t>(text.begin(), text.end())});
        }
    }
    if (!ecs::capture_sections(sim.world(), sections, error)) return false;
    out = ecs::build_snapshot(sections);
    return true;
}

bool snapshot_scenario(const ecs::Snapshot& s, SnapshotScenario& out, std::string& error) {
    if (!s.has(kScenarioSection)) { error = "snapshot: it names no scenario"; return false; }
    const std::span<const std::uint8_t> b = s.section(kScenarioSection);
    std::uint32_t n = 0;
    if (s.section_version(kScenarioSection) != 1 || b.size() < 4) { error = "snapshot: malformed scenario section"; return false; }
    std::memcpy(&n, b.data(), 4);
    if (b.size() != 4 + static_cast<std::size_t>(n) + 16) { error = "snapshot: malformed scenario section"; return false; }
    out.name.assign(reinterpret_cast<const char*>(b.data() + 4), n);
    std::memcpy(&out.seed, b.data() + 4 + n, 8);
    std::memcpy(&out.entities, b.data() + 12 + n, 8);
    out.params = core::json::Value();
    if (s.has(kScenarioParamsSection)) {
        const std::span<const std::uint8_t> p = s.section(kScenarioParamsSection);
        core::json::ParseError pe;
        if (s.section_version(kScenarioParamsSection) != 1 || !core::json::parse(std::string_view(reinterpret_cast<const char*>(p.data()), p.size()), out.params, pe) ||
            out.params.type() != core::json::Type::Object) {
            error = "snapshot: malformed scenario parameter section";
            return false;
        }
    }
    return true;
}

bool snapshot_time(const ecs::Snapshot& s, TimeState& out, std::string& error) {
    if (!s.has(kTimeSection)) { error = "snapshot: no time state"; return false; }
    if (s.section_version(kTimeSection) != 1) { error = "snapshot: time section version " + std::to_string(s.section_version(kTimeSection)) + " is not 1"; return false; }
    std::string why;
    if (!decode_time_state(s.section(kTimeSection), out, why)) { error = "snapshot: time state: " + why; return false; }
    return true;
}

bool restore(const std::shared_ptr<const ecs::Snapshot>& s, Simulation& sim, ScenarioData* scenario, std::string& error, const RestoreOptions& o) {
    JAGE_PROFILE_ZONE("sim-snapshot-restore", "sim");
    if (s == nullptr) { error = "snapshot: none"; return false; }
    TimeState ts;
    if (!snapshot_time(*s, ts, error)) return false;
    if (!sim.systems().empty() && ts.base_hz != sim.clock().base_hz) {
        error = "snapshot: its base rate " + std::to_string(ts.base_hz) + " Hz differs from this simulation's " + std::to_string(sim.clock().base_hz) + " Hz, which its systems' periods are built on";
        return false;
    }
    // All or nothing: the scenario state first, then the world; a refused world puts the previous state back.
    std::vector<std::uint8_t> previous;
    if (scenario != nullptr && o.reseed && !scenario->can_reseed()) {
        error = "snapshot: scenario " + scenario->scenario + " cannot be reseeded in place";
        return false;
    }
    if (scenario != nullptr) {
        scenario->save_state(previous);
        if (!scenario->load_state(s->section(kScenarioStateSection), error)) { error = "snapshot: scenario state: " + error; return false; }
    }
    if (!(o.fork ? ecs::fork(sim.world(), s, error) : ecs::restore(sim.world(), *s, error))) {
        std::string ignored;
        if (scenario != nullptr) (void)scenario->load_state(previous, ignored);
        return false;
    }
    // after the state and the world, which carry the snapshot's streams and status
    if (scenario != nullptr && o.reseed && !scenario->reseed(o.seed, error)) return false;
    return sim.restore(ts, error);
}

std::unique_ptr<ScenarioData> restore_scenario(const std::shared_ptr<const ecs::Snapshot>& s, Simulation& sim, ecs::World& w, std::string& error,
                                               const RestoreOptions& o) {
    if (s == nullptr) { error = "snapshot: none"; return nullptr; }
    if (&sim.world() != &w) { error = "restore_scenario: the Simulation steps another world"; return nullptr; }
    if (!sim.systems().empty()) { error = "restore_scenario: the Simulation has systems already (sim::restore resets a built one)"; return nullptr; }
    SnapshotScenario sc;
    TimeState ts;
    if (!snapshot_scenario(*s, sc, error) || !snapshot_time(*s, ts, error)) return nullptr;
    if (!sim.restore(ts, error)) { error = "snapshot: time state: " + error; return nullptr; }  // the base rate the systems are built on
    const std::uint64_t seed = o.reseed ? o.seed : sc.seed;
    std::unique_ptr<ScenarioData> d = create_scenario(sc.name, sim, w, seed, static_cast<std::size_t>(sc.entities), error, sc.params);
    if (d == nullptr) return nullptr;
    d->entities = sc.entities;
    RestoreOptions built = o;
    built.reseed = false;  // the scenario was built with the seed
    if (!restore(s, sim, d.get(), error, built)) return nullptr;
    return d;
}

namespace {

bool parse_u64(std::string_view s, std::uint64_t& v) {
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc() && p == s.data() + s.size() && !s.empty();
}

int fail(const std::string& message) {
    core::emit(core::Severity::Error, "sim", message);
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
    std::string file, out, scenario;
    std::uint64_t seed = 1, entities = 1000, hz = 0, steps = 0, workers = 0, forks = 8;
    std::int64_t epoch = 0;
    bool seed_given = false, hashes = false, diverge = false;
};

bool parse_args(std::span<const std::string_view> args, Args& a, std::string& error) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view k = args[i];
        if (k == "--hashes") { a.hashes = true; continue; }
        if (k == "--diverge") { a.diverge = true; continue; }
        if (!k.starts_with("--")) {
            if (!a.file.empty()) { error = "one snapshot file"; return false; }
            a.file = std::string(k);
            continue;
        }
        if (i + 1 >= args.size()) { error = std::string(k) + " needs a value"; return false; }
        const std::string_view v = args[++i];
        bool ok = true;
        if (k == "--scenario") a.scenario = std::string(v);
        else if (k == "--out") a.out = std::string(v);
        else if (k == "--seed") { ok = parse_u64(v, a.seed); a.seed_given = true; }
        else if (k == "--entities") ok = parse_u64(v, a.entities);
        else if (k == "--hz") ok = parse_u64(v, a.hz) && a.hz >= 1 && a.hz <= kMaxBaseHz;
        else if (k == "--steps") ok = parse_u64(v, a.steps);
        else if (k == "--workers") ok = parse_u64(v, a.workers) && a.workers <= 1024;
        else if (k == "--forks") ok = parse_u64(v, a.forks) && a.forks >= 1 && a.forks <= 100000;
        else if (k == "--epoch") ok = parse_utc(v, a.epoch);
        else ok = false;
        if (!ok) { error = "bad option " + std::string(k) + " " + std::string(v); return false; }
    }
    return true;
}

double micros(std::int64_t ns) { return static_cast<double>(ns) / 1000.0; }

int world_snapshot(const Args& a) {
    if (a.scenario.empty() || a.out.empty()) return fail("world snapshot: --scenario <name> and --out <file> are required");
    const Pool pool(static_cast<unsigned>(a.workers));
    ecs::World w;
    Simulation sim(w, a.hz != 0 ? static_cast<std::uint32_t>(a.hz) : scenario_base_hz(a.scenario), a.epoch);
    std::string error;
    const std::unique_ptr<ScenarioData> data = create_scenario(a.scenario, sim, w, a.seed, static_cast<std::size_t>(a.entities), error);
    if (data == nullptr) return fail("world snapshot: " + error);
    (void)sim.run(a.steps);
    std::vector<std::uint8_t> bytes;
    const std::int64_t t0 = platform::monotonic_ns();
    if (!capture(sim, data.get(), bytes, error)) return fail("world snapshot: " + error);
    const std::int64_t t1 = platform::monotonic_ns();
    std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::open(std::move(bytes), error);
    if (snap == nullptr || !snap->write_file(a.out, error)) return fail("world snapshot: " + error);
    std::printf("snapshot %s step %llu utc %s entities %zu hash %s bytes %zu capture %.1f us\n", a.scenario.c_str(), static_cast<unsigned long long>(sim.step()),
                format_utc(sim.now_ns()).c_str(), w.entity_count(), ecs::hash_text(ecs::world_hash(w)).c_str(), snap->bytes().size(), micros(t1 - t0));
    return 0;
}

int world_restore(const Args& a) {
    if (a.file.empty()) return fail("world restore: a snapshot file");
    std::string error;
    const std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::read_file(a.file, error);
    if (snap == nullptr) return fail("world restore: " + error);
    const Pool pool(static_cast<unsigned>(a.workers));
    ecs::World w;
    Simulation sim(w);
    std::unique_ptr<ScenarioData> data;
    RestoreOptions o;
    o.reseed = a.seed_given;
    o.seed = a.seed;
    const std::int64_t t0 = platform::monotonic_ns();
    if (snap->has(kScenarioSection)) {
        data = restore_scenario(snap, sim, w, error, o);
        if (data == nullptr) return fail("world restore: " + error);
    } else if (!restore(snap, sim, nullptr, error, o)) {
        return fail("world restore: " + error);
    }
    const std::int64_t t1 = platform::monotonic_ns();
    sim.set_pace(Pace::Unbounded);
    sim.pause(false);
    sim.stop_at(0);
    std::printf("restored %s step %llu utc %s entities %zu hash %s restore %.1f us\n", data != nullptr ? data->scenario.c_str() : "(world)",
                static_cast<unsigned long long>(sim.step()), format_utc(sim.now_ns()).c_str(), w.entity_count(), ecs::hash_text(ecs::world_hash(w)).c_str(), micros(t1 - t0));
    if (a.hashes) (void)sim.add(hash_printer());
    const std::uint64_t errors_before = core::diagnostic_counts().error;
    (void)sim.run(a.steps);
    std::printf("step %llu hash %s entities %zu\n", static_cast<unsigned long long>(sim.step()), ecs::hash_text(ecs::world_hash(w)).c_str(), w.entity_count());
    if (core::diagnostic_counts().error != errors_before) return fail("world restore: the scenario emitted Error diagnostics");
    return 0;
}

int world_fork(const Args& a) {
    if (a.file.empty()) return fail("world fork: a snapshot file");
    std::string error;
    const std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::read_file(a.file, error);
    if (snap == nullptr) return fail("world fork: " + error);
    SnapshotScenario sc;
    if (!snapshot_scenario(*snap, sc, error)) return fail("world fork: " + error);
    const Pool pool(static_cast<unsigned>(a.workers));
    struct Fork {
        ecs::World w;
        std::unique_ptr<Simulation> sim;
        std::unique_ptr<ScenarioData> data;
    };
    std::vector<std::unique_ptr<Fork>> forks;
    std::int64_t build_ns = 0;
    for (std::uint64_t i = 0; i < a.forks; ++i) {
        auto f = std::make_unique<Fork>();
        f->sim = std::make_unique<Simulation>(f->w);
        RestoreOptions o;
        o.fork = true;
        o.reseed = a.diverge;
        o.seed = sc.seed + i;
        const std::int64_t t0 = platform::monotonic_ns();
        f->data = restore_scenario(snap, *f->sim, f->w, error, o);
        build_ns += platform::monotonic_ns() - t0;
        if (f->data == nullptr) return fail("world fork: " + error);
        forks.push_back(std::move(f));
    }
    // the reset path of a built fork: the world and the clock back to the snapshot, systems kept
    std::int64_t reset_ns = 0;
    for (const std::unique_ptr<Fork>& f : forks) {
        RestoreOptions o;
        o.fork = true;
        const std::int64_t t0 = platform::monotonic_ns();
        if (!restore(snap, *f->sim, f->data.get(), error, o)) return fail("world fork: " + error);
        reset_ns += platform::monotonic_ns() - t0;
    }
    ecs::WorldMemory mem = ecs::memory_use(forks[0]->w);
    std::size_t committed = 0, reserved = 0;
    for (const std::unique_ptr<Fork>& f : forks) {
        const ecs::WorldMemory m = ecs::memory_use(f->w);
        committed += m.slab_committed_bytes;
        reserved += m.slab_reserved_bytes;
    }
    std::printf("slabs of all %zu forks: %zu bytes committed of %zu reserved\n", forks.size(), committed, reserved);
    std::printf("fork %zu worlds of %zu entities from %zu bytes: build (scenario setup and fork) %.1f us, reset %.1f us per fork; per fork %zu table bytes, %zu chunk bytes owned, %zu shared in %zu chunks\n",
                forks.size(), forks[0]->w.entity_count(), snap->bytes().size(), micros(build_ns) / static_cast<double>(forks.size()), micros(reset_ns) / static_cast<double>(forks.size()),
                mem.table_bytes, mem.owned_chunk_bytes, mem.shared_chunk_bytes, mem.chunks);
    std::set<std::uint64_t> distinct;
    const std::uint64_t errors_before = core::diagnostic_counts().error;
    for (const std::unique_ptr<Fork>& f : forks) {
        f->sim->set_pace(Pace::Unbounded);
        f->sim->pause(false);
        f->sim->stop_at(0);
        (void)f->sim->run(a.steps);
        distinct.insert(ecs::world_hash(f->w));
    }
    std::printf("after %llu steps: %zu distinct hashes over %zu forks (%s), first %s\n", static_cast<unsigned long long>(a.steps), distinct.size(), forks.size(),
                a.diverge ? "seed + fork index" : "the snapshot's seed", ecs::hash_text(ecs::world_hash(forks[0]->w)).c_str());
    if (core::diagnostic_counts().error != errors_before) return fail("world fork: the scenario emitted Error diagnostics");
    return 0;
}

int world_extension(std::string_view sub, std::span<const std::string_view> args) {
    Args a;
    std::string error;
    if (!parse_args(args, a, error)) return fail("world " + std::string(sub) + ": " + error);
    if (sub == "snapshot") return world_snapshot(a);
    if (sub == "restore") return world_restore(a);
    if (sub == "fork") return world_fork(a);
    return fail("world: unknown subcommand " + std::string(sub));
}

struct InstallExtension {
    InstallExtension() noexcept { ecs::set_world_command_extension(&world_extension); }
};
const InstallExtension g_install;

JAGE_SYSTEM("probe-log", "sim") {
    s.internal();
    s.group(Group::LateSimulation).order(std::numeric_limits<std::int32_t>::max()).doc("snapshot probe: logs the world hash after every step");
}

// test-scene probe: a restore at step 150 continues with the uninterrupted run's hashes
bool probe_snapshot() {
    std::vector<std::uint64_t> reference, resumed;
    struct Log {
        std::vector<std::uint64_t>* out;
        static void main(ecs::World& w, const Tick&, void* user) { static_cast<Log*>(user)->out->push_back(ecs::world_hash(w)); }
    };
    std::vector<std::uint8_t> bytes;
    std::string error;
    {
        ecs::World w;
        Simulation sim(w, 100);
        const std::unique_ptr<ScenarioData> d = create_scenario("multirate", sim, w, 3, 300, error);
        if (d == nullptr) return false;
        (void)sim.run(150);
        if (!capture(sim, d.get(), bytes, error)) return false;
        Log log{&reference};
        System logger = declared("probe-log");
        logger.main = &Log::main;
        logger.user = &log;
        (void)sim.add(logger);
        (void)sim.run(150);
    }
    const std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::open(std::move(bytes), error);
    if (snap == nullptr) return false;
    ecs::World w;
    Simulation sim(w);
    const std::unique_ptr<ScenarioData> d = restore_scenario(snap, sim, w, error);
    if (d == nullptr) return false;
    Log log{&resumed};
    System logger = declared("probe-log");
    logger.main = &Log::main;
    logger.user = &log;
    (void)sim.add(logger);
    (void)sim.run(150);
    return reference.size() == 150 && reference == resumed;
}

}  // namespace
}  // namespace jage::sim

JAGE_TEST_SCENE_PROBE("snapshot-continues", "sim", &jage::sim::probe_snapshot);
