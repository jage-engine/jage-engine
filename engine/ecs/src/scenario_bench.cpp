#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/bench.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::ecs {
namespace {

using core::BenchOutcome;
using core::BenchParameter;
using core::BenchSession;
using core::json::Value;

constexpr BenchParameter kScenarioParams[] = {
    {"scenario", "ecs-integrate", "registered determinism scenario name"},
    {"entities", "100000", "entity count"},
    {"seed", "1", "scenario seed"},
    {"workers", "0", "job worker count (0: all hardware threads)"},
};

BenchOutcome run_scenario_bench(BenchSession& session, const void*, std::string& error) {
    const std::string_view scenario_name = session.text("scenario");
    const Scenario* scenario = find_scenario(scenario_name);
    if (scenario == nullptr || scenario->create == nullptr) {
        error = "no scenario " + std::string(scenario_name);
        return BenchOutcome::BadInput;
    }
    std::int64_t entities = 0, seed = 0, workers = 0;
    if (!session.integer("entities", 1, 10000000, entities, error) ||
        !session.integer("seed", 0, std::numeric_limits<std::int64_t>::max(), seed, error) ||
        !session.integer("workers", 0, 256, workers, error)) {
        return BenchOutcome::BadInput;
    }

    const jobs::ScopedStart pool(static_cast<unsigned>(workers));
    session.backend("none", "", false, BenchSession::Surface::None);

    World world;
    const std::unique_ptr<ScenarioRun> run = scenario->create(world, static_cast<std::uint64_t>(seed), static_cast<std::size_t>(entities));
    if (!run) {
        error = "scenario " + std::string(scenario_name) + " did not create a run";
        return BenchOutcome::Failed;
    }
    session.loaded();

    while (session.begin_step()) {
        const std::uint64_t step = session.step() + 1;
        step_world(world, *run, step);
        session.end_step();
        session.counter("entities", static_cast<std::int64_t>(world.entity_count()));
    }

    const WorldMemory mem = memory_use(world);
    session.memory_part("owned_chunks", mem.owned_chunk_bytes);
    session.memory_part("shared_chunks", mem.shared_chunk_bytes);
    session.memory_part("tables", mem.table_bytes);
    session.memory_part("slab_committed", mem.slab_committed_bytes);
    session.result("world_hash", hash_text(world_hash(world)));
    session.fact("workers", Value(static_cast<std::int64_t>(jobs::worker_count())));
    session.fact("chunks", Value(static_cast<std::int64_t>(mem.chunks)));
    return BenchOutcome::Ran;
}

}  // namespace
}  // namespace jage::ecs

JAGE_BENCH_SCENE({
    .name = "ecs/scenario",
    .subsystem = "ecs",
    .product = "engine",
    .summary = "any registered ECS determinism scenario stepped headless",
    .steps = 600,
    .warmup = 60,
    .width = 0,
    .height = 0,
    .tiers = {},
    .parameters = jage::ecs::kScenarioParams,
    .run = &jage::ecs::run_scenario_bench,
});
