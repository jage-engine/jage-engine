#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <string>

#include "render_commands.hpp"
#include "render_scene.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/terrain/render.hpp"
#include "jage/vegetation/render.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"

namespace jage::vegetation {
namespace rn = renderer;
using core::json::Array;
using core::json::Object;
using core::json::Value;

namespace {
using namespace view;

int occlusion_bench(rhi::Device& dev, rn::Renderer& r, std::string_view view, std::string_view tier, std::uint32_t width, std::uint32_t height, std::uint32_t frames, bool json) {
    if ((view != "open" && view != "hill" && view != "house") || (tier != "high" && tier != "medium") || !width || !height) {
        std::printf("jage vegetation bench --occlusion open|hill|house --tier high|medium [--size WxH] [--frames n] [--json]\n");
        return 2;
    }
    scene_detail::Meadow m;
    scene_detail::MeadowOptions o;
    o.occlusion_view = view;
    o.cards = o.lit = true;
    o.card_width = 0.6f;
    o.min_height = 1.0f;
    o.max_height = 3.0f;
    o.reach = 120;
    o.places = 1;
    o.lean = 0;
    std::string error;
    if (!scene_detail::build_meadow(r, o, m, error)) { std::printf("%s\n", error.c_str()); return 1; }
    rn::QualityRequest q;
    q.tier = tier;
    q.capabilities = &dev.capabilities();
    auto s = rn::resolve_quality(q).settings;
    s.width = width;
    s.height = height;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    s.shadows = false;
    m.stage.world.get<rn::Camera>(m.stage.camera)->msaa = s.msaa;
    m.cells->set_stage(StageMode::Gpu);
    const auto move = [&](std::uint32_t frame) {
        const float x = 64.0f + 0.6f * std::sin(static_cast<float>(frame) * 0.05f);
        scene_detail::aim(m.stage, {x, 4, 118}, {x, 2, 36});
    };
    std::vector<std::uint8_t> image;
    const auto draw = [&] { return r.render_to_image(m.stage.world, s, image, error); };
    s.occlusion = rn::Occlusion::Off;
    for (unsigned i = 0; i < 64; ++i) {
        if (!draw()) { std::printf("%s\n", error.c_str()); return 1; }
        if (m.cells->stats().gpu && !m.cells->stats().waiting_blocks) break;
    }
    // Rotate the baseline, the pyramid alone and the same pyramid with the block test.
    Timed runs[3];
    RenderStats counts[3];
    rn::VegetationFeedback plants;
    for (unsigned round = 0; round < 3; ++round) for (unsigned turn = 0; turn < 3; ++turn) {
        const unsigned mode = (turn + round) % 3;
        s.occlusion = mode == 0 ? rn::Occlusion::Off : rn::Occlusion::On;
        m.filter_blocks(mode == 2);
        move(0);
        if (!draw() || !draw()) { std::printf("%s\n", error.c_str()); return 1; }
        counts[mode] = m.cells->stats();
        if (mode == 2) plants = m.feedback();
        if (!counts[mode].gpu || counts[mode].waiting_blocks || (mode != 0 && !r.stats().occlusion) ||
            (mode == 2 && !counts[mode].occlusion_tested_blocks)) {
            std::printf("the scene needs a grown GPU list and a current camera pyramid\n");
            return 1;
        }
        if (!timed_frames(dev, r, m.stage.world, s, *m.cells, frames, 0, move, 1.0 / 60, runs[mode], error, true)) {
            std::printf("%s\n", error.c_str());
            return 1;
        }
    }
    const auto& c = counts[2];
    if (counts[1].instances != c.instances + c.occluded_instances || (view != "open" && c.occluded_instances == 0)) {
        std::printf("camera lists disagree or the obstruction hid no plants\n");
        return 1;
    }
    for (const auto& run : runs) if (run.frame_gpu.empty()) { std::printf("no GPU frame times\n"); return 1; }
    const double baseline = median(runs[0].frame_gpu), pyramid = median(runs[1].frame_gpu), filtered = median(runs[2].frame_gpu);
    const double probe = filtered - baseline;
    const double amortized = plants.hidden < rn::kOcclusionAutoTriangles ? probe / (1.0 + rn::kOcclusionAutoPause) : probe;
    const double mask = median(runs[2].pass_ms["vegetation-occlusion"]);
    Timed automatic;
    s.occlusion = rn::Occlusion::Auto;
    m.filter_blocks(true);
    const auto sample = std::max(frames, 3 * (rn::kOcclusionAutoPause + 1));
    if (!timed_frames(dev, r, m.stage.world, s, *m.cells, sample, 0, move, 1.0 / 60, automatic, error, true) || automatic.frame_gpu.empty()) {
        std::printf("no automatic GPU frame times %s\n", error.c_str());
        return 1;
    }
    const auto mean = [](const Timed& t) { return std::accumulate(t.frame_gpu.begin(), t.frame_gpu.end(), 0.0) / static_cast<double>(t.frame_gpu.size()); };
    const double observed = mean(automatic) - mean(runs[0]);
    const bool over = view == "open" && (amortized > 0.1 || observed > 0.1);
    Object row{{"view", Value(std::string(view))}, {"tier", Value(std::string(tier))}, {"width", whole(width)}, {"height", whole(height)},
               {"frames_per_turn", whole(frames)}, {"rounds", whole(3)}, {"candidate_triangles", whole(plants.triangles)}, {"occluded_triangles", whole(plants.hidden)},
               {"occlusion_tested_blocks", whole(c.occlusion_tested_blocks)}, {"occluded_blocks", whole(c.occluded_blocks)}, {"occluded_instances", whole(c.occluded_instances)},
               {"instances_off", whole(counts[1].instances)}, {"instances_on", whole(c.instances)}, {"baseline_gpu_ms", Value(baseline)}, {"pyramid_only_gpu_ms", Value(pyramid)},
               {"filtered_gpu_ms", Value(filtered)}, {"mask_gpu_ms", Value(mask)}, {"plant_delta_gpu_ms", Value(filtered - pyramid)}, {"probe_delta_gpu_ms", Value(probe)},
               {"amortized_delta_gpu_ms", Value(amortized)}, {"auto_eligible", Value(plants.triangles >= rn::kOcclusionAutoTriangles)},
               {"auto_active_frames", whole(automatic.active)}, {"auto_paused_frames", whole(automatic.paused)}, {"auto_delta_gpu_ms", Value(observed)},
               {"plant_slower", Value(filtered > pyramid)}, {"over_open_budget", Value(over)}};
    if (json) std::printf("%s\n", core::json::write(Value(std::move(row))).c_str());
    else std::printf("%s %s, %u/%u blocks and %llu instances hidden (%llu of %llu triangles). GPU ms off %.4f, pyramid %.4f, filtered %.4f, mask %.4f, plant delta %+.4f, probe delta %+.4f, amortized %+.4f, auto %+.4f (%u active, %u paused)%s\n",
                     std::string(tier).c_str(), std::string(view).c_str(), c.occluded_blocks, c.occlusion_tested_blocks,
                     static_cast<unsigned long long>(c.occluded_instances), static_cast<unsigned long long>(plants.hidden), static_cast<unsigned long long>(plants.triangles),
                     baseline, pyramid, filtered, mask, filtered - pyramid, probe, amortized, observed, automatic.active, automatic.paused, over ? " over budget" : "");
    return 0;
}

int bench_meadow(Args args) {
    BenchSource source;
    source.name = "meadow";
    source.prepare = [](rn::Renderer& r, bool surface, float greatest_asked, bool shadows, BenchView& view, std::string& error) {
        auto current = std::make_shared<scene_detail::Meadow>();
        auto& m = *current;
        scene_detail::MeadowOptions o;
        o.chunks = 3;
        o.lit = true;
        o.surface_tint = surface;
        o.reach = std::min(greatest_asked, 120.0f);
        o.caster_reach = shadows ? std::min(30.0f, o.reach) : 0.0f;
        if (!scene_detail::build_meadow(r, o, m, error)) return false;
        view.eye = {150, scene_detail::ground_height(m, 150, 150) + 4, 150};
        view.target = {230, scene_detail::ground_height(m, 230, 230), 230};
        view.stage = &m.stage;
        view.cells = m.cells.get();
        view.plant_reach = o.reach;
        view.resources = std::move(current);
        return true;
    };
    if (flag(args, "--occlusion")) {
        source.measure = [&](rhi::Device& dev, rn::Renderer& r, std::uint32_t w, std::uint32_t h, std::uint32_t frames, bool json) {
            return occlusion_bench(dev, r, option(args, "--occlusion", ""), option(args, "--tier", "high"), w, h, frames, json);
        };
    }
    return bench_command(args, {}, &source);
}

int draw_meadow(Args args, rn::Renderer& r, rn::RenderSettings& s, StageMode mode, float reach_m, std::uint32_t frames, bool json, const std::string& out) {
    std::string error;
    scene_detail::MeadowOptions o;
    o.chunks = std::clamp(number(args, "--chunks", 1), 1u, 3u);
    o.classes = std::clamp(number(args, "--classes", 2), 1u, 8u);
    o.plants_per_class = std::clamp(number(args, "--plants", 6), 1u, kCoverPlants);
    o.cards = flag(args, "--cards");
    o.still = flag(args, "--still");
    o.caster_reach = s.shadows ? 30.0f : 0.0f;
    scene_detail::Meadow m;
    if (!scene_detail::build_meadow(r, o, m, error)) { std::printf("%s\n", error.c_str()); return 1; }
    m.cells->set_stage(mode);
    scene_detail::look_over(m, 40, 30, 4, 64, 70);
    schema::Vec3 eye{}, target{};
    if (!option(args, "--eye", "").empty() || !option(args, "--target", "").empty()) {
        if (!vec3(option(args, "--eye", ""), eye) || !vec3(option(args, "--target", ""), target)) { std::printf("--eye and --target take x,y,z each\n"); return 2; }
        scene_detail::aim(m.stage, eye, target);
    }
    if (reach_m > 0) s.vegetation_reach = std::clamp(reach_m / o.reach, 0.25f, 1.0f);
    return report(r, m.stage.world, *m.cells, s, frames, json, out);
}

int render_meadow(Args args) { return render_cells(args, {}, &draw_meadow); }

// cells-meadow, a scene of `jage quality matrix`: the lit meadow's twelve plants in two classes with sun casters over one chunk
bool run_quality_meadow(rn::Renderer& r, const rn::RenderSettings&, const rn::QualitySceneVisit& visit, std::string& error) {
    scene_detail::Meadow m;
    scene_detail::MeadowOptions o;
    o.lit = true;
    o.caster_reach = 30;
    if (!scene_detail::build_meadow(r, o, m, error)) return false;
    scene_detail::look_over(m, 40, 30, 4, 64, 70);
    if (rn::Camera* c = m.stage.world.get<rn::Camera>(m.stage.camera)) c->clear_color = {0.45f, 0.62f, 0.85f, 1};
    return visit(m.stage.world, scene_detail::check_settings(320, 180));
}

// vegetation/draw: twelve plants in two classes draw two count draws for the camera from the stage's lists, where a GPU exists
bool probe_draw() {
    std::string error;
    std::unique_ptr<rhi::Device> dev = device(error);
    if (dev == nullptr) return true;
    rn::Renderer r(*dev);
    scene_detail::Meadow m;
    scene_detail::MeadowOptions o;
    if (!r.init(error) || !scene_detail::build_meadow(r, o, m, error)) { core::emit(core::Severity::Error, "vegetation", "vegetation/draw: " + error); return false; }
    scene_detail::look_over(m, 40, 30, 4, 64, 70);
    rn::RenderSettings s = scene_detail::check_settings(96, 54);
    s.shadows = false;
    s.depth_normals_prepass = false;
    std::vector<std::uint8_t> px;
    const bool ok = r.render_to_image(m.stage.world, s, px, error);
    const RenderStats& v = m.cells->stats();
    if (!ok || r.stats().vegetation_draws != 2 || v.instances == 0 || r.stats().vegetation_commands < 2) {
        core::emit(core::Severity::Error, "vegetation", "vegetation/draw: " + std::to_string(r.stats().vegetation_draws) + " draws, " + std::to_string(v.instances) + " instances, " + std::to_string(r.stats().vegetation_commands) + " commands" + (error.empty() ? "" : ": " + error));
        return false;
    }
    return true;
}

}  // namespace
}  // namespace jage::vegetation

JAGE_TEST_SCENE_PROBE("draw", "vegetation", &jage::vegetation::probe_draw);
JAGE_QUALITY_SCENE("cells-meadow", "vegetation", "the vegetation cells' meadow: twelve lit plants in two classes with sun casters on one chunk of terrain under the sun", &jage::vegetation::run_quality_meadow, "shadow_distance");

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"vegetation", "render", "[--size <WxH>] [--frames <n>] [--eye <x,y,z>] [--target <x,y,z>] [--stage auto|cpu|gpu] [--tint surface|layer_mean] [--reach <m>] [--layers <table>] [--chunks <n>] [--classes <n>] [--plants <n>] [--cards] [--still] [--no-shadows] [--out <png>] [--json]", &jage::vegetation::render_meadow,
                                                                    {.values = "chunks classes plants", .flags = "cards"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"vegetation", "bench", "--occlusion open|hill|house --tier high|medium [--size <WxH>] [--frames <n>] [--json] | bench [--reach <m,...>] [--tint surface,layer_mean] [--stage auto|cpu|gpu] [--size <WxH>] [--frames <n>] [--eye <x,y,z>] [--target <x,y,z>] [--layers <table>] [--wind <m/s>] [--gustiness <0..1>] [--still] [--no-shadows] [--no-casters] [--no-prepass] [--json]", &jage::vegetation::bench_meadow,
                                                                    {.values = "occlusion tier"}});
