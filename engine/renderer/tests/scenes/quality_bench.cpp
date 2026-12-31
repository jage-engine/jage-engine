#include "jage/renderer/bench.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quality_matrix.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"

namespace jage::renderer {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
using core::BenchOutcome;
using core::BenchParameter;
using core::BenchSession;
using core::json::Value;

BenchOutcome run_quality_bench(BenchSession& session, const void*, std::string& error) {
    const std::string_view scene_name = session.text("scene");
    const QualityScene* qs = find_quality_scene(scene_name);
    if (qs == nullptr) {
        error = "no quality scene " + std::string(scene_name);
        return BenchOutcome::BadInput;
    }
    const jobs::ScopedStart pool;
    BenchOutcome outcome = BenchOutcome::Failed;
    std::unique_ptr<r::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer rnd(*dev);
    if (!rnd.init(error)) return BenchOutcome::Failed;
    const Value json = quality_variant_json(*qs, quality_preset(session.setup().tier));
    RenderSettings tier;
    std::vector<std::string> issues;
    render_settings_from_json(json, tier, issues);
    if (!issues.empty()) { error = issues.front(); return BenchOutcome::Failed; }

    bool visited = false;
    BenchOutcome visit_outcome = BenchOutcome::Failed;
    const QualitySceneVisit visit = [&](ecs::World& w, const RenderSettings& base) -> bool {
        std::vector<std::string> v_issues;
        RenderSettings s = quality_visit_settings(rnd, json, {}, base, session.setup().width, session.setup().height, true, v_issues);
        if (!v_issues.empty()) { error = v_issues.front(); return false; }
        if (!apply_upscaler_bench_params(session, s, error)) return false;
        visited = true;
        visit_outcome = run_bench_frames(session, *dev, rnd, w, s, {}, error);
        return visit_outcome == BenchOutcome::Ran;
    };
    rnd.textures().set_mip_limit(tier.texture_mip_limit);
    if (!qs->run(rnd, tier, visit, error))
        return visit_outcome == BenchOutcome::Unsupported ? BenchOutcome::Unsupported : BenchOutcome::Failed;
    if (!visited) { error = "the quality scene " + std::string(qs->name) + " rendered nothing"; return BenchOutcome::Failed; }
    return visit_outcome;
}

constexpr BenchParameter kQualityParams[] = {
    {"scene", "test-scene", "registered quality scene name"},
    {"upscaler", "none", "none, fsr, xess, or bicubic-fsr and bicubic-xess: the bicubic upscale at that backend's render scale of the mode"},
    {"upscaler_mode", "quality", "native_aa, quality, balanced, performance or ultra_performance"},
};

}  // namespace

}  // namespace jage::renderer

JAGE_BENCH_SCENE({
    .name = "renderer/quality",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "any registered quality scene rendered at a quality tier",
    .steps = 600,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = jage::renderer::kQualityTiers,
    .default_tier = "high",
    .parameters = jage::renderer::kQualityParams,
    .run = &jage::renderer::run_quality_bench,
});
