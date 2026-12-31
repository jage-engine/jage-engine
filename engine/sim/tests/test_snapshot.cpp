#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace sim = jage::sim;

struct SimSnapCounter {
    std::uint64_t value = 0;
};
JAGE_COMPONENT(SimSnapCounter, 1) { JAGE_FIELD(value); }

namespace {

constexpr std::int64_t kEpoch = 1'792'368'000'000'000'000;  // 2026-10-19T00:00:00Z

struct HashLog {
    std::vector<std::uint64_t> hashes;
    static void main(e::World& w, const sim::Tick&, void* user) { static_cast<HashLog*>(user)->hashes.push_back(e::world_hash(w)); }
};
sim::System hash_system(HashLog& log) {
    return sim::System{"hash-log", "test", sim::Group::LateSimulation, 0, 0, std::numeric_limits<std::int32_t>::max(), nullptr, {}, {}, nullptr, &HashLog::main, &log};
}

class Pool {
public:
    explicit Pool(unsigned workers) : was_(jage::jobs::started()), previous_(jage::jobs::worker_count()) {
        if (was_) jage::jobs::stop();
        jage::jobs::start(workers);
    }
    ~Pool() {
        jage::jobs::stop();
        if (was_) jage::jobs::start(previous_);
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
private:
    bool was_;
    unsigned previous_;
};

double us(std::int64_t ns) { return static_cast<double>(ns) / 1000.0; }

// A scenario with a host counter outside the world, written into the world by a main-thread system.
class Counting final : public sim::ScenarioData {
public:
    std::uint64_t counter = 0;
    e::Entity holder{};
    void save_state(std::vector<std::uint8_t>& out) const override {
        out.resize(8);
        std::memcpy(out.data(), &counter, 8);
    }
    bool load_state(std::span<const std::uint8_t> bytes, std::string& error) override {
        if (bytes.size() != 8) { error = "counting: 8 bytes of state expected"; return false; }
        std::memcpy(&counter, bytes.data(), 8);
        return true;
    }
    static void step(e::World& w, const sim::Tick& t, void* user) {
        auto& c = *static_cast<Counting*>(user);
        c.counter = c.counter * 6364136223846793005ULL + t.step;
        w.get<SimSnapCounter>(c.holder)->value = c.counter;
    }
};
std::unique_ptr<sim::ScenarioData> create_counting(sim::Simulation& s, e::World& w, std::uint64_t seed, std::size_t, std::string& error) {
    auto d = std::make_unique<Counting>();
    d->counter = seed;
    d->holder = w.create<SimSnapCounter>();
    if (s.add(sim::System{"count", "test", sim::Group::Simulation, 0, 0, 0, nullptr, {}, {}, nullptr, &Counting::step, d.get()}, &error) == sim::kNoSystem) return nullptr;
    return d;
}
const sim::ScenarioRegistration g_counting{sim::Scenario{"test-counting", "a main-thread counter kept outside the world", 10, &create_counting, nullptr, {}}};

std::shared_ptr<const e::Snapshot> capture(const sim::Simulation& s, const sim::ScenarioData* d) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(s, d, bytes, error));
    std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    return snap;
}

}  // namespace

JAGE_TEST(snapshot, simulation_lod_keeps_phase_and_sleep_through_a_parallel_fork) {
    const Pool pool(4);
    e::World original, forked;
    original.set_phase_execution(e::PhaseExecution::Inline);
    forked.set_phase_execution(e::PhaseExecution::Parallel);
    sim::Simulation first(original, 30, kEpoch), second(forked, 30, kEpoch);
    std::string error;
    auto data = sim::create_scenario("simulation-lod", first, original, 13, 4096, error);
    JAGE_CHECK(data != nullptr && first.run(17) == 17);
    if (!data) return;
    const auto snapshot = capture(first, data.get());
    JAGE_CHECK(snapshot != nullptr);
    if (!snapshot) return;
    sim::RestoreOptions options;
    options.fork = true;
    auto resumed = sim::restore_scenario(snapshot, second, forked, error, options);
    JAGE_CHECK(resumed != nullptr);
    if (!resumed) return;
    for (int step = 0; step < 30; ++step) {
        JAGE_CHECK(first.run(1) == 1 && second.run(1) == 1);
        JAGE_CHECK(e::world_hash(original) == e::world_hash(forked));
    }
    e::QueryDesc sleeping;
    sleeping.shared = {sim::SimulationLod{0, 0}.shared()};
    e::Query sleepers(forked, sleeping);
    JAGE_CHECK(sleepers.entity_count() == 1024);
    for (const auto& v : sleepers.chunks()) JAGE_CHECK(v.archetype->mapped_chunks() != 0);
    JAGE_CHECK(e::memory_use(forked).shared_chunks == sleepers.chunks().size());
}

// Acceptance: a restore from step 400 gives the uninterrupted run's hashes to step 1000.
JAGE_TEST(snapshot, restored_run_continues_with_the_same_hashes) {
    std::vector<std::uint64_t> reference;
    std::shared_ptr<const e::Snapshot> snap;
    sim::TimeState captured_state;
    for (const unsigned workers : {1u, 0u}) {
        const Pool pool(workers);
        e::World w;
        w.set_phase_execution(workers == 1 ? e::PhaseExecution::Inline : e::PhaseExecution::Parallel);
        sim::Simulation s(w, 100, kEpoch);
        std::string error;
        const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario("multirate", s, w, 5, 1000, error);
        JAGE_CHECK(d != nullptr);
        HashLog log;
        JAGE_CHECK(s.add(hash_system(log)) != sim::kNoSystem);
        JAGE_CHECK(s.run(400) == 400);
        // a host record between steps: it plays back at the start of step 401 in both runs
        const e::Entity added = w.commands().create<SimSnapCounter>();
        w.commands().set(added, SimSnapCounter{400});
        JAGE_CHECK(s.set_scale(3, 2));
        s.stop_at(5000);
        s.pause(true);
        const std::shared_ptr<const e::Snapshot> here = capture(s, d.get());
        if (snap == nullptr) { snap = here; captured_state = s.state(); }
        else JAGE_CHECK(here->bytes().size() == snap->bytes().size() && std::equal(here->bytes().begin(), here->bytes().end(), snap->bytes().begin()));
        JAGE_CHECK(s.run(600) == 600);
        if (reference.empty()) reference = log.hashes;
        else JAGE_CHECK(log.hashes == reference);
    }
    JAGE_CHECK(reference.size() == 1000);
    struct Mode { unsigned workers; e::PhaseExecution execution; };
    const Mode modes[] = {{1, e::PhaseExecution::Auto}, {2, e::PhaseExecution::Auto}, {0, e::PhaseExecution::Auto}, {0, e::PhaseExecution::Inline}, {2, e::PhaseExecution::Parallel}, {0, e::PhaseExecution::Parallel}};
    for (const Mode& m : modes) {
        const Pool pool(m.workers);
        e::World w;
        w.set_phase_execution(m.execution);
        sim::Simulation s(w);  // any base rate: the snapshot's clock comes first
        std::string error;
        const std::unique_ptr<sim::ScenarioData> d = sim::restore_scenario(snap, s, w, error);
        if (d == nullptr) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(d != nullptr && d->scenario == "multirate" && d->seed == 5 && d->entities == 1000);
        JAGE_CHECK(s.state() == captured_state && s.step() == 400 && w.pending_command_count() == 2);
        HashLog log;
        JAGE_CHECK(s.add(hash_system(log)) != sim::kNoSystem);
        JAGE_CHECK(s.run(600) == 600);
        const bool same = std::equal(log.hashes.begin(), log.hashes.end(), reference.begin() + 400) && log.hashes.size() == 600;
        if (!same) std::printf("    %u workers, %.*s phases: the restored run differs\n", jage::jobs::worker_count(), static_cast<int>(e::phase_execution_name(m.execution).size()), e::phase_execution_name(m.execution).data());
        JAGE_CHECK(same);
    }
    std::printf("    multirate, 1000 bodies: snapshot at step 400 (%zu bytes) continues to step 1000 with the uninterrupted run's hashes for 1, 2 and %u workers in auto, inline and parallel phases, final %s\n",
                snap->bytes().size(), std::max(1u, jage::platform::hardware_threads()), e::hash_text(reference.back()).c_str());
    // pinned: the default parameters keep multirate's bits
    JAGE_CHECK(e::hash_text(reference.back()) == "0xd20893e074ce06a3");
}

// Scenario state outside the world travels in the snapshot; a reset of a built simulation keeps its systems; refusals.
JAGE_TEST(snapshot, scenario_state_reset_and_refusals) {
    e::World w;
    sim::Simulation s(w, 10, kEpoch);
    std::string error;
    const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario("test-counting", s, w, 9, 0, error);
    JAGE_CHECK(d != nullptr);
    (void)s.run(50);
    const std::shared_ptr<const e::Snapshot> snap = capture(s, d.get());
    const std::uint64_t counter_at_50 = static_cast<Counting*>(d.get())->counter;
    (void)s.run(50);
    const std::uint64_t end = e::world_hash(w);
    // a new run of the scenario continues from the counter in the snapshot
    e::World w2;
    sim::Simulation s2(w2);
    std::unique_ptr<sim::ScenarioData> d2 = sim::restore_scenario(snap, s2, w2, error);
    JAGE_CHECK(d2 != nullptr && static_cast<Counting*>(d2.get())->counter == counter_at_50);
    (void)s2.run(50);
    JAGE_CHECK(e::world_hash(w2) == end);
    // the reset path: back to step 50 with the systems kept, twice
    for (int round = 0; round < 2; ++round) {
        JAGE_CHECK(sim::restore(snap, s2, d2.get(), error));
        JAGE_CHECK(s2.step() == 50);
        (void)s2.run(50);
        JAGE_CHECK(e::world_hash(w2) == end);
    }
    // all or nothing: a refused scenario state or a damaged world section changes nothing
    {
        (void)s2.run(7);
        const std::uint64_t hash_before = e::world_hash(w2);
        const std::uint64_t step_before = s2.step();
        const std::uint64_t counter_before = static_cast<Counting*>(d2.get())->counter;
        auto section = [&](std::uint32_t tag) {
            const std::span<const std::uint8_t> b = snap->section(tag);
            return e::SnapshotSection{tag, snap->section_version(tag), std::vector<std::uint8_t>(b.begin(), b.end())};
        };
        e::SnapshotSection world = section(e::kWorldSection);
        const e::SnapshotSection time = section(sim::kTimeSection), scen = section(sim::kScenarioSection);
        e::SnapshotSection state = section(sim::kScenarioStateSection);
        const e::SnapshotSection bad_state[] = {world, time, scen, e::SnapshotSection{sim::kScenarioStateSection, 1, {1, 2, 3}}};
        const std::shared_ptr<const e::Snapshot> s_bad_state = e::Snapshot::open(e::build_snapshot(bad_state), error);
        JAGE_CHECK(!sim::restore(s_bad_state, s2, d2.get(), error) && error.find("scenario state") != std::string::npos);
        JAGE_CHECK(e::world_hash(w2) == hash_before && s2.step() == step_before && static_cast<Counting*>(d2.get())->counter == counter_before);
        world.bytes.resize(world.bytes.size() / 2);  // a truncated world with a valid, different counter
        const std::uint64_t other = 12345;
        std::memcpy(state.bytes.data(), &other, 8);
        const e::SnapshotSection bad_world[] = {world, time, scen, state};
        const std::shared_ptr<const e::Snapshot> s_bad_world = e::Snapshot::open(e::build_snapshot(bad_world), error);
        JAGE_CHECK(!sim::restore(s_bad_world, s2, d2.get(), error) && error.find("truncated") != std::string::npos);
        JAGE_CHECK(e::world_hash(w2) == hash_before && s2.step() == step_before && static_cast<Counting*>(d2.get())->counter == counter_before);
    }
    // refusals: a Simulation with systems at another base rate, a scenario without state handed bytes, a snapshot without a clock
    e::World w3;
    sim::Simulation s3(w3, 20, kEpoch);
    const std::unique_ptr<sim::ScenarioData> d3 = sim::create_scenario("test-counting", s3, w3, 1, 0, error);
    JAGE_CHECK(d3 != nullptr);
    const std::uint64_t before = e::world_hash(w3);
    JAGE_CHECK(!sim::restore(snap, s3, d3.get(), error) && error.find("base rate") != std::string::npos && e::world_hash(w3) == before);
    sim::ScenarioData plain;
    std::vector<std::uint8_t> stray{1, 2, 3};
    JAGE_CHECK(!plain.load_state(stray, error) && error.find("holds no state") != std::string::npos);
    std::vector<std::uint8_t> world_only;
    JAGE_CHECK(e::capture(w, world_only, error));
    const std::shared_ptr<const e::Snapshot> no_clock = e::Snapshot::open(world_only, error);
    JAGE_CHECK(!sim::restore(no_clock, s2, d2.get(), error) && error.find("no time state") != std::string::npos);
    sim::SnapshotScenario sc;
    JAGE_CHECK(!sim::snapshot_scenario(*no_clock, sc, error) && sim::snapshot_scenario(*snap, sc, error) && sc.name == "test-counting" && sc.seed == 9);
    e::World w4;
    sim::Simulation s4(w4);
    JAGE_CHECK(sim::restore_scenario(no_clock, s4, w4, error) == nullptr && error.find("names no scenario") != std::string::npos);
}

// An in-place restore with a seed equals a new run of the snapshot built with that seed, in place and as a fork; a scenario that cannot reseed refuses.
JAGE_TEST(snapshot, restore_reseeds_in_place) {
    constexpr std::uint64_t kSeed = 5, kOther = 9;
    constexpr std::uint64_t kSteps = 60;
    std::string error;
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario("multirate", s, w, kSeed, 100, error);
    JAGE_CHECK(d != nullptr);
    const std::shared_ptr<const e::Snapshot> start = capture(s, d.get());

    e::World built_world;
    sim::Simulation built(built_world);
    sim::RestoreOptions reseeded;
    reseeded.reseed = true;
    reseeded.seed = kOther;
    const std::unique_ptr<sim::ScenarioData> built_data = sim::restore_scenario(start, built, built_world, error, reseeded);
    JAGE_CHECK(built_data != nullptr);
    (void)built.run(kSteps);
    const std::uint64_t expected = e::world_hash(built_world);
    (void)s.run(kSteps);
    JAGE_CHECK(e::world_hash(w) != expected);
    for (const bool fork : {false, true}) {
        sim::RestoreOptions o;
        o.fork = fork;
        o.reseed = true;
        o.seed = kOther;
        JAGE_CHECK(sim::restore(start, s, d.get(), error, o));
        JAGE_CHECK(d->seed == kOther && s.step() == 0);
        (void)s.run(kSteps);
        JAGE_CHECK(e::world_hash(w) == expected);
        sim::RestoreOptions back;
        back.fork = fork;
        JAGE_CHECK(sim::restore(start, s, d.get(), error, back));
        JAGE_CHECK(d->seed == kOther);  // without a seed the scenario keeps the one it has
    }
    // the seed is captured into the next snapshot
    sim::SnapshotScenario captured;
    JAGE_CHECK(sim::snapshot_scenario(*capture(s, d.get()), captured, error) && captured.seed == kOther);

    // a scenario without reseed support refuses and changes nothing
    e::World cw;
    sim::Simulation cs(cw, 10, kEpoch);
    const std::unique_ptr<sim::ScenarioData> cd = sim::create_scenario("test-counting", cs, cw, 3, 0, error);
    JAGE_CHECK(cd != nullptr);
    const std::shared_ptr<const e::Snapshot> csnap = capture(cs, cd.get());
    (void)cs.run(5);
    const std::uint64_t hash_before = e::world_hash(cw);
    sim::RestoreOptions o;
    o.reseed = true;
    o.seed = 4;
    JAGE_CHECK(!sim::restore(csnap, cs, cd.get(), error, o) && error.find("cannot be reseeded") != std::string::npos);
    JAGE_CHECK(e::world_hash(cw) == hash_before && cs.step() == 5 && cd->seed == 3);
}

// Acceptance: 1000 forks of a 10 000-entity world alive at once (100 under a sanitizer); the same seed continues identically.
JAGE_TEST(snapshot, thousand_forks_of_ten_thousand_entities) {
    const Pool pool(1);  // forks step one after the other here
    constexpr std::size_t kEntities = 10'000;
    const std::size_t kForks = jage::test::sanitized() ? 100 : 1000;
    std::string error;
    std::vector<std::uint64_t> reference;
    std::shared_ptr<const e::Snapshot> snap;
    std::int64_t capture_ns = 0;
    {
        e::World w;
        sim::Simulation s(w, 100, kEpoch);
        const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario("multirate", s, w, 21, kEntities, error);
        JAGE_CHECK(d != nullptr);
        (void)s.run(100);
        std::vector<std::uint8_t> bytes;
        const std::int64_t t0 = jage::platform::monotonic_ns();
        JAGE_CHECK(sim::capture(s, d.get(), bytes, error));
        capture_ns = jage::platform::monotonic_ns() - t0;
        snap = e::Snapshot::open(std::move(bytes), error);
        (void)s.run(20);
        reference.push_back(e::world_hash(w));
    }
    struct Fork {
        e::World w;
        std::unique_ptr<sim::Simulation> s;
        std::unique_ptr<sim::ScenarioData> d;
    };
    std::vector<std::unique_ptr<Fork>> forks;
    forks.reserve(kForks);
    std::int64_t build_ns = 0;
    for (std::size_t i = 0; i < kForks; ++i) {
        auto f = std::make_unique<Fork>();
        f->s = std::make_unique<sim::Simulation>(f->w);
        sim::RestoreOptions o;
        o.fork = true;
        o.reseed = i % 2 == 1;  // odd forks draw from other streams
        o.seed = 1000 + i;
        const std::int64_t t0 = jage::platform::monotonic_ns();
        f->d = sim::restore_scenario(snap, *f->s, f->w, error, o);
        build_ns += jage::platform::monotonic_ns() - t0;
        JAGE_CHECK(f->d != nullptr);
        forks.push_back(std::move(f));
    }
    // the reset path (an RL episode start): world, clock and scenario state back to the snapshot, systems kept
    std::int64_t reset_ns = 0, restore_ns = 0;
    for (const std::unique_ptr<Fork>& f : forks) {
        sim::RestoreOptions o;
        o.fork = true;
        const std::int64_t t0 = jage::platform::monotonic_ns();
        JAGE_CHECK(sim::restore(snap, *f->s, f->d.get(), error, o));
        reset_ns += jage::platform::monotonic_ns() - t0;
    }
    for (std::size_t i = 0; i < 10; ++i) {
        const std::int64_t t0 = jage::platform::monotonic_ns();
        JAGE_CHECK(sim::restore(snap, *forks[i]->s, forks[i]->d.get(), error));  // a copying restore, for comparison
        restore_ns += jage::platform::monotonic_ns() - t0;
    }
    const e::WorldMemory m = e::memory_use(forks[10]->w);
    JAGE_CHECK(m.chunks == m.shared_chunks && m.owned_chunk_bytes == 0);
    std::set<std::uint64_t> diverged;
    bool same = true;
    for (std::size_t i = 0; i < 40; ++i) {
        Fork& f = *forks[i];
        (void)f.s->run(20);
        if (i % 2 == 0) same = same && e::world_hash(f.w) == reference[0];
        else diverged.insert(e::world_hash(f.w));
    }
    JAGE_CHECK(same && diverged.size() == 20 && !diverged.contains(reference[0]));
    const e::WorldMemory stepped = e::memory_use(forks[0]->w);
    std::printf("    %zu forks of %zu entities alive in one process; snapshot %zu bytes, capture %.0f us, copying restore %.0f us, fork into a new run %.0f us "
                "(scenario setup included), reset of a built fork %.0f us; a fork holds %zu table bytes and maps %zu chunk bytes of the snapshot (%zu chunks); "
                "after 20 steps it owns %zu chunk bytes; same-seed forks continue identically, %zu reseeded forks diverge\n",
                forks.size(), forks[0]->w.entity_count(), snap->bytes().size(), us(capture_ns), us(restore_ns) / 10.0, us(build_ns) / static_cast<double>(kForks),
                us(reset_ns) / static_cast<double>(kForks), m.table_bytes, m.shared_chunk_bytes, m.chunks, stepped.owned_chunk_bytes, diverged.size());
    // teardown: a fork that never wrote is destroyed without copying the chunks it maps
    const std::size_t idle = forks.size() - 40;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    forks.resize(40);
    const std::int64_t teardown_ns = jage::platform::monotonic_ns() - t0;
    std::printf("    teardown of %zu forks that never wrote: %.1f us per fork\n", idle, us(teardown_ns) / static_cast<double>(idle));
}

// `jage world snapshot|restore|fork`: the CLI's snapshot restores in another process to the in-process continuation.
JAGE_TEST(snapshot, cli) {
    const std::string exe = jage::platform::executable_path();
    const jage::test::TempDir dir_tmp_1("simsnap", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(jage::platform::create_directories(dir));
    const std::string file = jage::platform::join(dir, "multirate.sfsnap");
    jage::platform::ProcessResult out;
    const std::string_view snap_args[] = {"world", "snapshot", "--scenario", "multirate", "--entities", "300", "--seed", "4", "--steps", "150", "--out", file};
    JAGE_CHECK(jage::test::run_process(exe, snap_args, out) && out.stdout_text.find("snapshot multirate step 150") == 0);
    std::uint64_t expected_150 = 0, expected_250 = 0;
    {
        e::World w;
        sim::Simulation s(w, 100);
        std::string error;
        const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario("multirate", s, w, 4, 300, error);
        (void)s.run(150);
        expected_150 = e::world_hash(w);
        (void)s.run(100);
        expected_250 = e::world_hash(w);
    }
    JAGE_CHECK(out.stdout_text.find("hash " + e::hash_text(expected_150)) != std::string::npos);
    const std::string_view restore_args[] = {"world", "restore", file, "--steps", "100", "--workers", "3"};
    JAGE_CHECK(jage::test::run_process(exe, restore_args, out));
    JAGE_CHECK(out.stdout_text.find("restored multirate step 150") == 0 && out.stdout_text.find("step 250 hash " + e::hash_text(expected_250)) != std::string::npos);
    const std::string_view hash_args[] = {"world", "hash", file};
    JAGE_CHECK(jage::test::run_process(exe, hash_args, out) && out.stdout_text.find("world-hash " + e::hash_text(expected_150)) == 0);
    const std::string_view fork_args[] = {"world", "fork", file, "--forks", "6", "--steps", "40", "--diverge"};
    JAGE_CHECK(jage::test::run_process(exe, fork_args, out) && out.stdout_text.find("6 distinct hashes over 6 forks") != std::string::npos);
    const std::string_view same_args[] = {"world", "fork", file, "--forks", "4", "--steps", "100"};
    JAGE_CHECK(jage::test::run_process(exe, same_args, out) && out.stdout_text.find("1 distinct hashes over 4 forks") != std::string::npos &&
               out.stdout_text.find("first " + e::hash_text(expected_250)) != std::string::npos);
    // refusals: a missing file, a damaged one, missing options
    const std::string bad = jage::platform::join(dir, "bad.sfsnap");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(file, bytes));
    bytes[bytes.size() / 2] ^= 0x40;
    JAGE_CHECK(jage::platform::write_file(bad, bytes));
    const std::string_view damaged[] = {"world", "restore", bad};
    JAGE_CHECK(jage::test::run_process(exe, damaged, out, 2) && out.stdout_text.find("restored") == std::string::npos);
    const std::string_view missing[] = {"world", "snapshot", "--scenario", "multirate"};
    JAGE_CHECK(jage::test::run_process(exe, missing, out, 2));
    (void)jage::platform::remove_directory(dir);
}
