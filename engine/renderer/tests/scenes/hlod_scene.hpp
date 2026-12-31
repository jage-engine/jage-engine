// source: own, manual 15 "Far-field proxies"
#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/zone_table.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

struct HlodSceneRun {
    core::json::Value record;              // the session's record, set by the command after the run
    core::ZoneTable zones;                 // the session's zone table
    RenderStats last;                      // the renderer's statistics after the run
    std::vector<double> hlod_ms;           // far-field bookkeeping per step
    bool draw_count = true, occluders = false;
    Occlusion occlusion = Occlusion::Off;
    double dn_frames = 0, dn_culled = 0, dn_culled_triangles = 0;
    double shadow_test_frames = 0, shadow_tested = 0, shadow_culled = 0, shadow_tested_triangles = 0, shadow_culled_triangles = 0, froxels = 0;
    double occlusion_frames = 0, tested = 0, occluded = 0, phase_one = 0, phase_two = 0, prepass_draws = 0, tested_triangles = 0, occluded_triangles = 0, phase_one_triangles = 0, cuts = 0, visible_frozen = 0;
    double instances = 0, visible = 0, draws = 0, triangles = 0, shadow_views = 0, shadow_casters = 0, shadow_draws = 0, shadow_triangles = 0,
           store_written = 0, store_bytes = 0, frame_records = 0, list_bytes = 0;   // sums over the steps
    std::vector<double> casters_per_view;  // sums over the steps
    void reserve(std::uint32_t steps);
    void add(const RenderStats& stats, std::span<const ShadowView> views, std::span<const Bucket> buckets);
};
struct HlodSceneRequest {
    std::uint32_t debug_view = 0;
    std::string_view still;
    HlodSceneRun* run = nullptr;
    CullStage cull_stage = CullStage::Auto;
    bool draw_count = true;
    Occlusion occlusion = Occlusion::Off;
    std::uint32_t occlusion_level = 0;
    bool occluders = false;
    std::uint32_t freeze_from = 0xFFFFFFFFu;
    Occlusion occlusion_shadows = Occlusion::Auto;
    bool shadow_cache = true;  // false: the sun's and the local lights' caches off, every shadow view draws every frame
    Occlusion occlusion_depth_normals = Occlusion::Auto;
    bool depth_normals = false;  // the depth-normals prepass (off in the scene's settings)
};
[[nodiscard]] core::json::Value hlod_scene_report(const HlodSceneRun& run, bool zones);

}  // namespace jage::renderer
