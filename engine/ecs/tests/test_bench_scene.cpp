#include <string>
#include <vector>

#include "jage/core/bench.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/test/test.hpp"

namespace c = jage::core;
namespace e = jage::ecs;

JAGE_TEST(bench_scene, ecs_scenario_hashes_the_same_world_in_two_runs) {
    const c::BenchScene* scene = c::find_bench_scene("ecs/scenario");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    JAGE_CHECK(scene->subsystem == "ecs" && scene->product == "engine");
    JAGE_CHECK(scene->steps == 600 && scene->warmup == 60 && scene->width == 0 && scene->height == 0);
    JAGE_CHECK(scene->tiers.empty());

    c::BenchOptions opts;
    opts.parameters = {{"scenario", "ecs-integrate"}, {"entities", "2000"}, {"seed", "7"}, {"workers", "2"}};
    opts.steps = 20;
    opts.warmup = 5;

    c::json::Value first, second;
    std::string error;
    JAGE_CHECK(c::run_bench_scene(*scene, opts, first, error) == c::BenchOutcome::Ran);
    JAGE_CHECK(c::validate_bench_record(first, error));
    JAGE_CHECK(c::run_bench_scene(*scene, opts, second, error) == c::BenchOutcome::Ran);
    JAGE_CHECK(c::validate_bench_record(second, error));

    const std::string hash1 = first.find("results")->find("world_hash")->as_string();
    const std::string hash2 = second.find("results")->find("world_hash")->as_string();
    JAGE_CHECK(hash1.size() == 18 && hash1.starts_with("0x") && hash1 == hash2);
    JAGE_CHECK(first.find("run")->find("surface")->as_string() == "none");
    JAGE_CHECK(first.find("machine")->find("backend")->as_string() == "none");
    JAGE_CHECK(first.find("conditions")->find("device_memory") != nullptr && first.find("conditions")->find("device_memory")->as_string() == "no_device");
    JAGE_CHECK(first.find("metrics")->find("memory")->find("device_bytes") == nullptr);
    const c::json::Value& parts = *first.find("metrics")->find("memory")->find("parts");
    JAGE_CHECK(parts.find("owned_chunks") != nullptr && parts.find("owned_chunks")->as_int() > 0);
    JAGE_CHECK(parts.find("tables") != nullptr);
    JAGE_CHECK(first.find("facts")->find("workers")->as_int() == 2);

    // hash matches ecs::run_scenario over warmup + steps ticks
    const e::Scenario* scenario = e::find_scenario("ecs-integrate");
    JAGE_CHECK(scenario != nullptr);
    e::ScenarioOptions so;
    so.seed = 7;
    so.entities = 2000;
    so.steps = 25;
    so.workers = 2;
    const std::vector<std::uint64_t> hashes = e::run_scenario(*scenario, so);
    JAGE_CHECK(!hashes.empty() && e::hash_text(hashes.back()) == hash1);

    // unknown scenario is refused
    c::BenchOptions bad;
    bad.parameters = {{"scenario", "no-such-scenario"}};
    bad.steps = 2;
    bad.warmup = 0;
    c::json::Value rec;
    JAGE_CHECK(c::run_bench_scene(*scene, bad, rec, error) == c::BenchOutcome::BadInput);
    JAGE_CHECK(error.find("no-such-scenario") != std::string::npos);
}

JAGE_TEST(bench_scene, a_value_out_of_range_is_bad_input_and_names_the_scene_once) {
    const c::BenchScene* scene = c::find_bench_scene("ecs/scenario");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    c::BenchOptions bad;
    bad.parameters = {{"entities", "0"}};
    bad.steps = 2;
    bad.warmup = 0;
    c::json::Value rec;
    std::string error;
    JAGE_CHECK(c::run_bench_scene(*scene, bad, rec, error) == c::BenchOutcome::BadInput);
    JAGE_CHECK(error == "ecs/scenario: entities is 1 to 10000000");

    c::BenchOptions unknown;
    unknown.parameters = {{"scenario", "no-such-scenario"}};
    unknown.steps = 2;
    unknown.warmup = 0;
    JAGE_CHECK(c::run_bench_scene(*scene, unknown, rec, error) == c::BenchOutcome::BadInput);
}
