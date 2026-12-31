#include <cstdio>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/bench.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"

namespace c = jage::core;
namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace w = jage::water;

JAGE_TEST(bench, open_sea_produces_valid_record_and_refuses_unknown_tier) {
    const c::BenchScene* scene = c::find_bench_scene("water/open-sea");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    JAGE_CHECK(scene->subsystem == "water" && scene->product == "engine");
    JAGE_CHECK(scene->steps == 600 && scene->warmup == 60 && scene->width == 1280 && scene->height == 720);
    JAGE_CHECK(scene->tiers.data() == std::data(rn::kQualityTiers) && scene->tiers.size() == 4 && scene->default_tier == "high");

    // unknown tier `ultra` is refused by setup validation
    c::BenchOptions bad;
    bad.tier = "ultra";
    bad.steps = 4;
    bad.warmup = 2;
    bad.width = 320;
    bad.height = 180;
    c::BenchSetup setup;
    std::string error;
    JAGE_CHECK(!c::make_bench_setup(*scene, bad, setup, error));
    JAGE_CHECK(error.find("has the tiers") != std::string::npos);

    c::BenchOptions bad_seconds;
    bad_seconds.parameters = {{"seconds", "2.5"}};
    bad_seconds.steps = 2;
    bad_seconds.warmup = 0;
    bad_seconds.width = 320;
    bad_seconds.height = 180;
    c::json::Value bad_rec;
    JAGE_CHECK(c::run_bench_scene(*scene, bad_seconds, bad_rec, error) == c::BenchOutcome::BadInput);

    c::BenchOptions opts;
    opts.steps = 4;
    opts.warmup = 2;
    opts.width = 320;
    opts.height = 180;
    c::json::Value rec;
    const c::BenchOutcome out = c::run_bench_scene(*scene, opts, rec, error);
    if (out == c::BenchOutcome::Unsupported) {
        std::printf("    %s: skipped\n", error.c_str());
        return;
    }
    JAGE_CHECK(out == c::BenchOutcome::Ran);
    if (out != c::BenchOutcome::Ran) { std::printf("    open-sea run failed: %s\n", error.c_str()); return; }
    JAGE_CHECK(c::validate_bench_record(rec, error));
    JAGE_CHECK(rec.find("run")->find("steps")->as_int() == 4 && rec.find("run")->find("warmup")->as_int() == 2);
    JAGE_CHECK(rec.find("run")->find("width")->as_int() == 320 && rec.find("run")->find("height")->as_int() == 180);
    JAGE_CHECK(rec.find("run")->find("tier")->as_string() == "high");
    JAGE_CHECK(rec.find("parameters")->find("weather")->as_string() == "medium");
    JAGE_CHECK(rec.find("parameters")->find("seconds")->as_string() == "20");
    opts.tier = "deck";
    JAGE_CHECK(c::run_bench_scene(*scene, opts, rec, error) == c::BenchOutcome::Ran);
    JAGE_CHECK(rec.find("run")->find("tier")->as_string() == "deck");
}

JAGE_TEST(bench, the_quality_scene_open_sea_leaves_the_ocean_tier_to_the_settings) {
    std::unique_ptr<r::Device> dev = jage::test::create_native_device("water-bench-quality", false, "open-sea quality scene");
    if (!dev) return;
    const jage::jobs::ScopedStart pool;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const rn::QualityScene* qs = rn::find_quality_scene("open-sea");
    JAGE_CHECK(qs != nullptr);
    if (qs == nullptr) return;
    bool visited = false;
    const rn::QualitySceneVisit visit = [&](jage::ecs::World& world, const rn::RenderSettings& base) -> bool {
        visited = true;
        int oceans = 0;
        jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<w::Ocean>()}, {}, {}, {}, false});
        for (jage::ecs::ChunkView& chunk : q.chunks()) {
            for (w::Ocean& oc : chunk.get<w::Ocean>()) {
                ++oceans;
                JAGE_CHECK(oc.tier == w::OceanTier::Auto);
            }
        }
        JAGE_CHECK(oceans == 1);
        rn::RenderSettings s = base;
        s.width = 320;
        s.height = 180;
        s.water_weather_tier = rn::WaterWeatherTier::Low;
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
        JAGE_CHECK(w::render_stats(renderer).tier == static_cast<std::uint8_t>(w::OceanTier::Low));
        return true;
    };
    const rn::RenderSettings settings;
    JAGE_CHECK(qs->run(renderer, settings, visit, error));
    JAGE_CHECK(visited);
}
