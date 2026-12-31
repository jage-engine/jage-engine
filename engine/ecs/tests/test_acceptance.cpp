// The ECS acceptance targets, asserted: 100 000 structural changes played back, a 512 m cell mapped, the MMO scene hashed over 1 000 runs.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

// Timing bounds hold on the CI hosts in optimised builds; a sanitizer build and JAGE_TIMING_ASSERT=0 report the times only.
// Both bounds time single-threaded work in the calling thread's CPU time: its cost, whatever else the host runs.
#ifdef JAGE_ECS_TEST_SANITIZED
constexpr bool kTimedBuild = false;
#else
constexpr bool kTimedBuild = true;
#endif
static bool timed() { return kTimedBuild && jage::test::timing_asserted(); }
static bool timed_build() { return kTimedBuild; }

struct SpawnPos { s::Vec3 v{}; };
JAGE_COMPONENT(SpawnPos, 1) { b.internal(); JAGE_FIELD(v); }
struct SpawnVel { s::Vec3 v{}; };
JAGE_COMPONENT(SpawnVel, 1) { b.internal(); JAGE_FIELD(v); }

// A placement of a world cell: local transform, world matrix, render keys and bounds (the renderer's and scene's sizes).
struct CellLocal { s::Vec3 position{}; s::Quat rotation{}; s::Vec3 scale{1, 1, 1}; };
JAGE_COMPONENT(CellLocal, 1) { b.internal(); JAGE_FIELD(position); JAGE_FIELD(rotation); JAGE_FIELD(scale); }
struct CellWorld { float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; };
JAGE_COMPONENT(CellWorld, 1) { b.internal(); JAGE_FIELD(m); }
struct CellRender { std::uint64_t mesh = 0, material = 0; std::uint32_t layers = 1, flags = 0; };
JAGE_COMPONENT(CellRender, 1) { b.internal(); JAGE_FIELD(mesh); JAGE_FIELD(material); JAGE_FIELD(layers); JAGE_FIELD(flags); }
struct CellBounds { s::Vec3 center{}; s::Vec3 extents{}; };
JAGE_COMPONENT(CellBounds, 1) { b.internal(); JAGE_FIELD(center); JAGE_FIELD(extents); }
struct CellMesh { std::uint64_t key = 0; };
JAGE_COMPONENT(CellMesh, 1) { b.internal(); JAGE_FIELD(key); }

namespace {

double best_of(int rounds, auto&& run) {
    double best = 1e30;
    for (int i = 0; i < rounds; ++i) best = std::min(best, run());
    return best;
}

// `placements` placements over 12 meshes (shared values, so 12 archetypes as the render batching splits them); one in eight is a child of the one before.
std::vector<std::uint8_t> bake_cell(std::size_t placements) {
    e::World w;
    const e::TypeId types[] = {e::type_id<CellLocal>(), e::type_id<CellWorld>(), e::type_id<CellRender>(), e::type_id<CellBounds>(), e::type_id<e::StableId>()};
    e::Entity previous{};
    for (std::size_t i = 0; i < placements; ++i) {
        const e::Entity x = w.create(types);
        w.get<CellLocal>(x)->position = {static_cast<float>(i % 23) * 22.0f, 0.0f, static_cast<float>(i / 23) * 22.0f};
        w.get<CellRender>(x)->mesh = 1 + i % 12;
        w.get<e::StableId>(x)->value = 0xCE11000000000000ULL + i;
        w.set_shared(x, e::SharedValue{e::type_id<CellMesh>(), 1 + i % 12});
        if (i % 8 == 1) (void)e::set_parent(w, x, previous);
        previous = x;
    }
    return e::bake(w);
}

}  // namespace

// 100 000 structural changes (creates with two components) played back from command buffers under 5 ms; with a value set each, printed.
JAGE_TEST(acceptance, playback_of_100000_structural_changes_within_5_ms) {
    constexpr std::size_t n = 100000;
    const auto playback_ms = [&](bool with_set) {
        return best_of(timed() ? 15 : 1, [&] {
            e::World w;
            for (std::size_t i = 0; i < n; ++i) {
                const e::Entity ph = w.commands().create<SpawnPos, SpawnVel>();
                if (with_set) w.commands().set(ph, SpawnVel{{1.0f, 0.5f, 0.25f}});
            }
            const auto t0 = jage::platform::thread_cpu_ns();
            w.playback();
            const auto t1 = jage::platform::thread_cpu_ns();
            JAGE_CHECK(w.entity_count() == n && (!with_set || w.get_read<SpawnVel>(e::Entity{static_cast<std::uint32_t>(n - 1), 1})->v.y == 0.5f));
            return static_cast<double>(t1 - t0) / 1e6;
        });
    };
    const auto measure = [&] {
        const double creates = playback_ms(false), with_sets = playback_ms(true);
        std::printf("    acceptance: 100000 creates with two components played back in %.3f ms, with a set each (200000 commands) %.3f ms (CPU time, best of 15, target 5 ms)\n", creates, with_sets);
        return creates;
    };
    if (timed_build()) jage::test::timing_bound("ecs.acceptance playback of 100000 creates", jage::test::Bound::Below, 5.0, "ms of CPU time (best of 15)", measure);
    else (void)measure();
}

// A 512 m world cell, about 220 placements on average and eight times that for the largest, maps into live chunks under 1 ms without disk IO.
JAGE_TEST(acceptance, a_512_m_cell_maps_into_live_chunks_within_1_ms) {
    for (const std::size_t placements : {std::size_t{220}, std::size_t{1760}}) {
        const std::vector<std::uint8_t> bytes = bake_cell(placements);
        std::size_t mapped = 0;
        const auto measure = [&] {
            const double ms = best_of(timed() ? 15 : 1, [&] {
                e::World w;
                std::vector<e::Entity> created;
                created.reserve(placements);
                const auto t0 = jage::platform::thread_cpu_ns();
                const bool ok = e::load_baked(w, bytes, &created);
                const auto t1 = jage::platform::thread_cpu_ns();
                JAGE_CHECK(ok && created.size() == placements && e::find_stable(w, 0xCE11000000000000ULL + placements - 1).valid());
                mapped = 0;
                for (const auto& a : w.archetypes()) mapped += a->mapped_chunks();
                return static_cast<double>(t1 - t0) / 1e6;
            });
            std::printf("    acceptance: a cell of %zu placements (%zu bytes, %zu chunks mapped in place) loaded in %.3f ms (CPU time, best of 15, target 1 ms)\n", placements, bytes.size(), mapped, ms);
            JAGE_CHECK(mapped >= 12);
            return ms;
        };
        const std::string name = "ecs.acceptance a cell of " + std::to_string(placements) + " placements";
        if (timed_build()) jage::test::timing_bound(name, jage::test::Bound::Below, 1.0, "ms of CPU time (best of 15)", measure);
        else (void)measure();
    }
}

// The MMO load test's population at 30 Hz: the hash after every tick is the same in 1 000 runs over worker counts and phase paths (52 under a sanitizer).
JAGE_TEST(neo, neo_size_scene_hashes_identically_over_1000_runs) {
    const e::Scenario* scenario = e::find_scenario("neo-load");
    JAGE_CHECK(scenario != nullptr);
    if (scenario == nullptr) return;
    e::ScenarioOptions o;
    o.seed = 0x4E30;
    o.entities = 500;  // the MMO load test: 200 clients and 300 NPCs
    o.steps = 90;      // three seconds at 30 Hz
    const unsigned workers[] = {1, 2, 4, 0};
    const int per_pool = jage::test::sanitized() ? 13 : 250;
    const e::PhaseExecution paths[] = {e::PhaseExecution::Parallel, e::PhaseExecution::Inline, e::PhaseExecution::Auto};
    std::vector<std::uint64_t> reference, hashes;
    int differing = 0, runs = 0;
    const auto t0 = jage::platform::monotonic_ns();
    for (const unsigned pool : workers) {
        jage::jobs::start(pool);
        for (int k = 0; k < per_pool; ++k, ++runs) {
            e::World w;
            w.set_phase_execution(paths[k % 3]);
            const std::unique_ptr<e::ScenarioRun> run = scenario->create(w, o.seed, o.entities);
            hashes.assign(1, e::world_hash(w));
            for (std::uint64_t step = 1; step <= o.steps; ++step) {
                e::step_world(w, *run, step);
                hashes.push_back(e::world_hash(w));
            }
            if (runs == 0) reference = hashes;
            else if (hashes != reference) ++differing;
        }
        jage::jobs::stop();
    }
    const double seconds = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e9;
    // the scene churns: projectiles come and go and agents die and respawn
    std::size_t peak = 0;
    {
        jage::jobs::start(1);
        e::World w;
        const std::unique_ptr<e::ScenarioRun> run = scenario->create(w, o.seed, o.entities);
        for (std::uint64_t k = 1; k <= o.steps; ++k) { e::step_world(w, *run, k); peak = std::max(peak, w.entity_count()); }
        jage::jobs::stop();
    }
    std::printf("    neo: %d runs of 500 agents over 90 ticks in %.1f s, up to %zu entities, final hash %s\n", runs, seconds, peak, e::hash_text(reference.back()).c_str());
    JAGE_CHECK(runs == 4 * per_pool && differing == 0 && reference.size() == 91 && peak > 520);
    JAGE_CHECK(reference.back() == 0x1c284101661ffd80ULL);  // the same on arm64 macOS and x86-64 Linux; drift on any profile fails
}
