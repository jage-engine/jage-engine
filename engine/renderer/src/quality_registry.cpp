// source: own, manual 15 "Quality"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "jage/shaders/compiler.hpp"

// The registry's declarations: static nodes in two lists, no heap at start; a sorted view is made on first use (manual 15, "Quality").
namespace jage::renderer {
namespace {
using core::json::Value;

RenderFeatureKeyRegistration*& key_head() noexcept {
    static RenderFeatureKeyRegistration* head = nullptr;
    return head;
}
QualitySceneRegistration*& scene_head() noexcept {
    static QualitySceneRegistration* head = nullptr;
    return head;
}
const std::vector<RenderFeatureKey>& key_table() {
    static const std::vector<RenderFeatureKey> t = [] {
        std::vector<RenderFeatureKey> v;
        for (const RenderFeatureKeyRegistration* r = key_head(); r != nullptr; r = r->next) v.push_back(*r->key);
        std::sort(v.begin(), v.end(), [](const RenderFeatureKey& a, const RenderFeatureKey& b) { return a.key < b.key; });
        return v;
    }();
    return t;
}
const std::vector<QualityScene>& scene_table() {
    static const std::vector<QualityScene> t = [] {
        std::vector<QualityScene> v;
        for (const QualitySceneRegistration* r = scene_head(); r != nullptr; r = r->next) v.push_back(r->scene);
        std::sort(v.begin(), v.end(), [](const QualityScene& a, const QualityScene& b) { return a.name < b.name; });
        return v;
    }();
    return t;
}
}  // namespace

RenderFeatureKeyRegistration::RenderFeatureKeyRegistration(const RenderFeatureKey& k) noexcept : key(&k), next(key_head()) { key_head() = this; }
QualitySceneRegistration::QualitySceneRegistration(const QualityScene& s) noexcept : scene(s), next(scene_head()) { scene_head() = this; }

std::span<const RenderFeatureKey> render_feature_keys() noexcept { return std::span<const RenderFeatureKey>(key_table()); }

namespace {
struct FormerName {
    std::string_view name, now;
};
constexpr FormerName kFormerKeys[] = {{"shadows.cascades", "shadows.levels"}, {"shadows.cascade_border", "shadows.fade"}, {"shadows.first_cascade_doubled", {}}};
constexpr FormerName kFormerSettings[] = {{"cascades", "shadow_levels"}, {"cascade_border", "shadow_fade"}, {"pcf", "shadow_filter"}};
}  // namespace

const RenderFeatureKey* find_render_feature_key(std::string_view key) noexcept {
    for (const RenderFeatureKey& k : key_table()) if (k.key == key) return &k;
    for (const FormerName& f : kFormerKeys) if (f.name == key && !f.now.empty()) return find_render_feature_key(f.now);
    return nullptr;
}

const RenderFeatureKey* render_feature_key_of_setting(std::string_view setting) noexcept {
    for (const RenderFeatureKey& k : key_table()) if (!k.setting.empty() && k.setting == setting) return &k;
    for (const FormerName& f : kFormerSettings) if (f.name == setting) return render_feature_key_of_setting(f.now);
    return nullptr;
}

std::string former_render_feature_key_issue(std::string_view key) {
    for (const FormerName& f : kFormerKeys) {
        if (f.name != key) continue;
        if (f.now.empty()) return "quality: " + std::string(key) + " is gone: every level asks for shadows.level_resolution and the suns' half of the atlas halves the largest level first (manual 15, \"Shadow levels\")";
        return "quality: " + std::string(key) + " is now " + std::string(f.now) + " and keeps its value under it (manual 15, \"Shadow levels\")";
    }
    return {};
}

bool render_feature_state_under_floor(const RenderFeatureKey& k, std::string_view state) noexcept {
    if (state.empty() || k.off.empty()) return false;
    if (k.debug && state == k.off) return true;
    if (k.under_floor == "<") {
        const std::string text(state), floor(k.off);
        char* end = nullptr;
        const double v = std::strtod(text.c_str(), &end);
        if (end != text.c_str() + text.size()) return false;
        char* floor_end = nullptr;
        const double f = std::strtod(floor.c_str(), &floor_end);
        return floor_end == floor.c_str() + floor.size() && v < f;
    }
    std::size_t start = 0;
    while (start < k.under_floor.size()) {
        const std::size_t bar = k.under_floor.find('|', start);
        if (k.under_floor.substr(start, bar == std::string_view::npos ? std::string_view::npos : bar - start) == state) return true;
        if (bar == std::string_view::npos) break;
        start = bar + 1;
    }
    return false;
}

std::span<const QualityScene> quality_scenes() noexcept { return std::span<const QualityScene>(scene_table()); }

const QualityScene* find_quality_scene(std::string_view name) noexcept {
    for (const QualityScene& s : scene_table()) if (s.name == name) return &s;
    return nullptr;
}

QualitySource renderer_key_source(const QualityResolution& r, std::string_view setting) noexcept {
    for (const auto& [k, v] : r.sources) if (k == setting) return v;
    return QualitySource::Default;
}

std::string quality_source_reason(QualitySource source, const QualityRequest& q) {
    switch (source) {
        case QualitySource::Default: return "engine default";
        case QualitySource::Family: return "the " + std::string(q.family) + " family's default tier";
        case QualitySource::Project: return "project.json settings.renderer";
        case QualitySource::EngineProfile: return "the engine's default tier of profile " + std::string(q.profile);
        case QualitySource::Profile: return "profile " + std::string(q.profile) + " settings.renderer";
        case QualitySource::CommandLine: return "the command line (--tier, --set, --render-setting)";
        case QualitySource::Game: return "game code";
        case QualitySource::Player: return "graphics.json";
        case QualitySource::Capability: return "device capability gate";
        case QualitySource::Tier: return "the engine preset of the tier";
        case QualitySource::ProjectTier: return "the project's quality.tiers block of the tier";
        case QualitySource::ProfileTier: return "profile " + std::string(q.profile) + " quality.keys of the tier";
        case QualitySource::Platform: return "the " + std::string(q.platform) + " player takes the low tier where the tier is auto";
        case QualitySource::Host: return "set by the player host";
        case QualitySource::Component: return "a component field, per entity";
        case QualitySource::Process: return "the process's shader profile";
        case QualitySource::Subsystem: return "the owning subsystem's own rule";
    }
    return {};
}

// The renderer's keys; each maps 1:1 to a key of the project's renderer object.
namespace {
void water_tier_state(const QualityRequest&, const QualityResolution& r, QualityState& s) {
    if (s.state == "auto") s.reason += "; auto resolves to " + std::string(r.settings.low_forms ? "low (the low forms)" : "high (no low forms)");
}
void sh_state(const QualityRequest&, const QualityResolution& r, QualityState& s) {
    if (s.state == "auto") s.reason += "; auto is per vertex with the low forms, here " + std::string(r.settings.low_forms ? "per_vertex" : "per_pixel");
}
void clusters_state(const QualityRequest&, const QualityResolution& r, QualityState& s) {
    s.state = std::to_string(r.settings.cluster_x) + "x" + std::to_string(r.settings.cluster_y) + "x" + std::to_string(r.settings.cluster_z);
    s.source = QualitySource::Default;
    s.reason = "no run-time switch: fixed in RenderSettings, no project key";
}
void amortised_state(const QualityRequest&, const QualityResolution&, QualityState& s) {
    s.state = "true";
    s.source = QualitySource::Host;
    s.reason = "the player defaults to amortised baking unless the key is set; captures keep false";
}
void shader_profile_state(const QualityRequest&, const QualityResolution&, QualityState& s) {
    const std::string p = shaders::default_profile();
    s.state = p.empty() ? "default" : p;
    s.source = QualitySource::Process;
    s.reason = "process shader profile; the player selects it through the startup key shaders.profile";
}
void feature_state(const QualityResolution& r, std::string_view type, const QualityRequest& q, QualityState& s) {
    const Value* f = listed_feature(r.renderer, type);
    s.state = f == nullptr ? "absent" : feature_entry_active(*f) ? "present" : "inactive";
    s.source = f == nullptr ? QualitySource::Default : renderer_key_source(r, "features");
    s.reason = f == nullptr ? "not in the renderer's feature list" : quality_source_reason(s.source, q) + " features";
}
// aa.fxaa is read as an alias of aa.method: its state is whether the resolved method is fxaa
void fxaa_alias_state(const QualityRequest& q, const QualityResolution& r, QualityState& s) {
    s.state = r.settings.aa_method == AaMethod::Fxaa ? "true" : "false";
    s.source = renderer_key_source(r, "aa_method");
    s.reason = quality_source_reason(s.source, q) + "; an alias of aa.method, read where aa_method is absent";
}
void ssao_state(const QualityRequest& q, const QualityResolution& r, QualityState& s) { feature_state(r, "AmbientOcclusion", q, s); }
void decals_state(const QualityRequest& q, const QualityResolution& r, QualityState& s) { feature_state(r, "Decal", q, s); }
void decal_technique_state(const QualityRequest& q, const QualityResolution& r, QualityState& s) {
    const Value* f = listed_feature(r.renderer, "Decal");
    const Value* settings = f != nullptr ? f->find("settings") : nullptr;
    const Value* t = settings != nullptr ? settings->find("technique") : nullptr;
    const std::string asked = t != nullptr && t->type() == core::json::Type::String ? t->as_string() : "Automatic";
    s.state = f == nullptr ? "-" : asked;
    s.source = f == nullptr ? QualitySource::Default : renderer_key_source(r, "features");
    s.reason = f == nullptr ? "no Decal feature" : quality_source_reason(s.source, q);
    if (f != nullptr && asked == "Automatic") s.reason += "; automatic follows the tier's low forms: here " + std::string(r.settings.low_forms ? "screen space" : "dbuffer");
}
}  // namespace

JAGE_RENDER_FEATURE_KEY(.key = "aa.msaa", .setting = "msaa", .binding = "RenderSettings::msaa, capped by Camera.msaa and the device", .states = "1|2|4|8", .off = "1",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .capabilities = "sample_counts", .status = OffStatus::Coherent,
                        .off_image = "one sample: aliased edges, the same lighting",
                        .evidence = "renderer.scene cameras_of_one_and_of_two_or_eight_samples_draw_with_their_own_pipelines", .cost_note = "none measured",
                        .group = "Edges", .label = "Edge samples", .description = "More samples smooth polygon outlines when temporal smoothing is off.");
JAGE_RENDER_FEATURE_KEY(.key = "aa.method", .setting = "aa_method", .binding = "RenderSettings::aa_method; temporal uses one raster sample and the HDR scene", .states = "none|fxaa|temporal",
                        .off = "none", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .status = OffStatus::Coherent, .off_image = "no pass after the uber pass: the multisampled edges alone", .evidence = "renderer.postgpu the_stack_renders_every_effect_deterministically",
                        .cost_note = "manual 15 \"Temporal anti-aliasing cost\": 0.560 ms high, 0.416 ms low resolve plus sharpen at 1920 x 1080 on Metal",
                        .group = "Edges", .label = "Anti-aliasing", .description = "FXAA smooths one frame while Temporal also steadies edges in motion.");
JAGE_RENDER_FEATURE_KEY(.key = "aa.temporal_quality", .setting = "aa_temporal_quality", .binding = "RenderSettings::aa_temporal_quality: low or high resolve", .states = "low|high",
                        .off = "low", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "aa.method", .status = OffStatus::Coherent,
                        .off_image = "the low resolve omits the previous depth test", .evidence = "renderer.taa_history", .cost_note = "manual 15 \"Temporal anti-aliasing cost\": 0.342 ms low, 0.485 ms high resolve at 1920 x 1080 on Metal",
                        .group = "Edges", .label = "Temporal detail", .description = "Higher quality preserves fine lines as the camera moves.");
JAGE_RENDER_FEATURE_KEY(.key = "ui.world.panel_scale", .subsystem = "ui", .setting = "world_panel_scale", .binding = "RenderSettings::world_panel_scale, pixels per point on world panels", .states = "0.5|0.75|1",
                        .apply = ApplyClass::Resource, .cost = CostClass::Memory, .status = OffStatus::NotApplicable,
                        .evidence = "renderer.world_panels", .cost_note = "manual 13 World panels: half density takes a quarter of the pixels",
                        .group = "Sharpness and scale", .label = "World panel detail", .description = "Fewer pixels per point save memory and blur small text on panels.");
JAGE_RENDER_FEATURE_KEY(.key = "ui.world.panel_mips", .subsystem = "ui", .setting = "world_panel_mips", .binding = "RenderSettings::world_panel_mips, the smaller levels of texture panels", .states = "false|true",
                        .off = "false", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .status = OffStatus::Coherent,
                        .off_image = "a minified panel samples its full size bilinearly", .evidence = "services.ui_inplace", .cost_note = "manual 13 Panels in a render texture: one third more pixels on square power-of-two targets",
                        .group = "Sharpness and scale", .label = "World panel mipmaps", .description = "Smaller copies reduce shimmer on distant panels.");
JAGE_RENDER_FEATURE_KEY(.key = "ui.world.label_budget", .subsystem = "ui", .setting = "world_label_budget", .binding = "RenderSettings::world_label_budget", .states = "0|64|256|1024",
                        .off = "0", .cost = CostClass::Cpu, .status = OffStatus::Coherent,
                        .off_image = "no name plates or markers", .evidence = "renderer.world_labels", .cost_note = "manual 13 World labels: placement per candidate",
                        .group = "Sharpness and scale", .label = "World label limit", .description = "The most name plates and markers that one camera shows at once.");
JAGE_RENDER_FEATURE_KEY(.key = "ui.world.occlusion_rays", .subsystem = "ui", .setting = "world_occlusion_rays", .binding = "RenderSettings::world_occlusion_rays", .states = "0|16|32|64",
                        .off = "0", .cost = CostClass::Cpu, .status = OffStatus::Coherent,
                        .off_image = "a wall leaves labels visible", .evidence = "renderer.world_labels", .cost_note = "manual 13 World labels: one physics ray per check",
                        .group = "Sharpness and scale", .label = "World label wall checks", .description = "More checks per frame hide a label sooner when its figure goes behind a wall.");
JAGE_RENDER_FEATURE_KEY(.key = "ui.world.text_min_pixels", .subsystem = "ui", .setting = "world_text_min_pixels", .binding = "RenderSettings::world_text_min_pixels, em height at the end of the fade", .states = "12|8|6",
                        .cost = CostClass::PerInstance, .status = OffStatus::NotApplicable, .evidence = "renderer.world_text", .cost_note = "manual 13 World text: each visible page run adds one transparent draw",
                        .group = "Sharpness and scale", .label = "World text minimum size", .description = "A lower pixel limit keeps distant labels visible for longer.");
JAGE_RENDER_FEATURE_KEY(.key = "aa.sharpness", .setting = "aa_sharpness", .binding = "RenderSettings::aa_sharpness after temporal resolve", .states = "0..1",
                        .off = "0", .cost = CostClass::PerPixel, .depends = "aa.method", .status = OffStatus::Coherent,
                        .off_image = "the resolved image is presented without the sharpen pass", .evidence = "renderer.taa", .cost_note = "manual 15 \"Temporal anti-aliasing cost\": 0.075 ms at 1920 x 1080 on Metal with sharpness 0.3",
                        .group = "Edges", .label = "Temporal sharpness", .description = "Higher values bring back detail after temporal smoothing but can add halos.");
JAGE_RENDER_FEATURE_KEY(.key = "aa.specular", .setting = "specular_aa", .binding = "RenderSettings::specular_aa: two floats of the camera block the lit surfaces widen their roughness by",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "glossy surfaces that curve within a pixel keep their roughness: the same light, small highlights that flicker in motion",
                        .evidence = "renderer.specular_aa specular_aa_off_is_the_picture_before", .cost_note = "manual 15 \"Specular anti-aliasing\": none measured",
                        .group = "Edges", .label = "Highlight smoothing", .description = "Small bright highlights shimmer less when the camera moves.");
JAGE_RENDER_FEATURE_KEY(.key = "aa.fxaa", .setting = "fxaa", .binding = "RenderSettings::aa_method through the alias: true is aa.method fxaa where aa_method is absent", .states = "false|true",
                        .off = "false", .cost = CostClass::PerPixel, .depends = "post.enabled", .status = OffStatus::Coherent, .off_image = "no pass after the uber pass: the multisampled edges alone", .evidence = "renderer.postgpu the_stack_renders_every_effect_deterministically",
                        .cost_note = "none measured", .state = fxaa_alias_state,
                        .group = "Edges", .label = "FXAA alias", .description = "This older switch follows Anti-aliasing and only takes effect without a method in the same layer.");
JAGE_RENDER_FEATURE_KEY(.key = "culling.frustum", .setting = "frustum_culling", .binding = "RenderSettings::frustum_culling", .states = "true|false", .off = "false",
                        .cost = CostClass::Cpu, .status = OffStatus::Same, .off_image = "the same image; every instance is drawn",
                        .evidence = "renderer.scene an_instance_whose_sphere_meets_the_view_but_whose_box_does_not_is_culled", .cost_note = "none measured",
                        .group = "Limits", .label = "Skip objects outside the view", .description = "Objects beyond the edge of the picture disappear from the draw list while the view stays the same.");
JAGE_RENDER_FEATURE_KEY(.key = "draws.indirect", .setting = "indirect", .binding = "RenderSettings::indirect", .states = "true|false", .off = "false",
                        .cost = CostClass::Cpu, .capabilities = "indirect_draws,base_instance", .status = OffStatus::Same, .off_image = "the same image drawn with one direct draw per bucket",
                        .evidence = "renderer.batching buckets_instancing_lod_layers_and_clusters", .cost_note = "none measured",
                        .group = "Limits", .label = "Draw visible batches", .description = "The picture stays the same while large groups of objects can draw more smoothly.");
JAGE_RENDER_FEATURE_KEY(.key = "culling.stage", .setting = "cull_stage", .binding = "RenderSettings::cull_stage", .states = "cpu|gpu|auto", .off = "cpu",
                        .apply = ApplyClass::Variant, .cost = CostClass::Cpu, .depends = "draws.indirect", .capabilities = "compute_buffers", .status = OffStatus::Same,
                        .off_image = "the same image; the camera and the shadow views are culled on the job system",
                        .evidence = "renderer.cullgpu every_scene_lists_and_draws_alike_on_both_stages_at_one_and_eight_workers", .cost_note = "manual 15 \"Cull stage\"",
                        .group = "Limits", .label = "Visibility calculation", .description = "Changing where visibility is calculated can smooth movement through crowded areas.");
JAGE_RENDER_FEATURE_KEY(.key = "draws.count", .setting = "draw_count", .binding = "RenderSettings::draw_count", .states = "true|false", .off = "false",
                        .cost = CostClass::Cpu, .depends = "draws.indirect", .capabilities = "draw_count", .status = OffStatus::Same,
                        .off_image = "the same image; every key draws by itself",
                        .evidence = "renderer.cullgpu every_scene_lists_and_draws_alike_on_both_stages_at_one_and_eight_workers", .cost_note = "manual 15 \"Draw runs\"",
                        .group = "Limits", .label = "Count visible batches", .description = "Scenes with many hidden groups can scroll more smoothly without losing detail.");
JAGE_RENDER_FEATURE_KEY(.key = "culling.occlusion", .setting = "occlusion", .binding = "RenderSettings::occlusion", .states = "off|on|auto", .off = "off",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerInstance, .depends = "draws.indirect", .capabilities = "compute_buffers", .status = OffStatus::Same,
                        .off_image = "the same image; hidden draws are rasterised and rejected by the depth test",
                        .evidence = "renderer.occlusiongpu frames_are_byte_equal_with_occlusion_on_and_off_over_turns_jumps_and_movers_on_both_stages", .cost_note = "manual 15 \"Occlusion culling\"",
                        .group = "Limits", .label = "Skip hidden objects", .description = "Walls and other solid objects can hide the work of drawing things behind them.");
JAGE_RENDER_FEATURE_KEY(.key = "culling.portals", .setting = "portals", .binding = "RenderSettings::portals", .states = "off|on", .off = "off",
                        .cost = CostClass::Cpu, .status = OffStatus::Same,
                        .off_image = "the same image; the draws of cells behind closed doors are rasterised and rejected by the depth test",
                        .evidence = "renderer.portals frames_are_byte_equal_with_portals_on_and_off_where_every_cell_is_seen", .cost_note = "manual 15 \"Cells and portals\"",
                        .group = "Limits", .label = "Use doorways", .description = "Only connected spaces visible through openings need to be drawn.");
JAGE_RENDER_FEATURE_KEY(.key = "culling.occlusion_shadows", .setting = "occlusion_shadows", .binding = "RenderSettings::occlusion_shadows", .states = "off|on|auto", .off = "off",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerInstance, .depends = "culling.occlusion", .capabilities = "compute_buffers", .status = OffStatus::Same,
                        .off_image = "the same image; casters behind what the camera sees are drawn into the shadow views drawn this frame",
                        .evidence = "renderer.occlusiongpu shadow_casters_behind_what_the_camera_sees_leave_the_shadow_views_and_the_frame_stays", .cost_note = "manual 15 \"Shadow views\"",
                        .group = "Limits", .label = "Skip hidden casters", .description = "The shadow view can skip objects fully hidden from the light.");
JAGE_RENDER_FEATURE_KEY(.key = "culling.occlusion_depth_normals", .setting = "occlusion_depth_normals", .binding = "RenderSettings::occlusion_depth_normals", .states = "off|on|auto", .off = "off",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerInstance, .depends = "culling.occlusion", .capabilities = "compute_buffers", .status = OffStatus::Same,
                        .off_image = "the same image; the depth-normals prepass rasterises hidden draws and rejects them by the depth test",
                        .evidence = "renderer.occlusiongpu depth_normals_prepass_draws_only_what_the_test_left_at_one_and_four_samples", .cost_note = "manual 15 \"Depth-normals prepass\"",
                        .group = "Limits", .label = "Skip hidden surface detail", .description = "Hidden surfaces can be left out when the scene records depth and slope.");
JAGE_RENDER_FEATURE_KEY(.key = "lod.bias", .setting = "lod_bias", .binding = "RenderSettings::lod_bias with the legacy Quality.LodBias game control", .states = "float",
                        .cost = CostClass::PerInstance, .cost_note = "none measured",
                        .group = "Limits", .label = "Model detail", .description = "A higher bias keeps detailed models visible farther away.", .range = "powers of two, typically -2 to 2");
JAGE_RENDER_FEATURE_KEY(.key = "lod.triangle_budget", .setting = "triangle_budget", .binding = "RenderSettings::triangle_budget", .states = "0..2147483647", .off = "0",
                        .cost = CostClass::PerInstance, .status = OffStatus::Coherent, .off_image = "each object keeps its own level regardless of the total",
                        .evidence = "renderer.cullgpu one_price_for_the_frame_protects_large_objects_and_never_oscillates_at_rest", .cost_note = "manual 15 Triangle budget",
                        .group = "Limits", .label = "Triangle budget", .description = "A smaller budget simplifies busy views sooner and zero removes the limit.", .range = "0 to 2147483647 triangles");
JAGE_RENDER_FEATURE_KEY(.key = "lod.mesh_threshold", .setting = "mesh_lod_threshold", .binding = "RenderSettings::mesh_lod_threshold", .states = "pixels",
                        .cost = CostClass::PerInstance, .evidence = "renderer.batching levels_switch_on_the_views_lines_and_never_as_the_model_turns", .cost_note = "none measured",
                        .group = "Limits", .label = "Model error in pixels", .description = "A larger error lets the camera use simpler models sooner.", .range = "0.0009765625 to 1024 pixels");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.lod_threshold", .setting = "shadow_lod_threshold", .binding = "RenderSettings::shadow_lod_threshold", .states = "texels", .off = "0",
                        .cost = CostClass::PerInstance, .depends = "shadows.enabled", .status = OffStatus::Coherent, .off_image = "every shadow view draws the camera's mesh levels",
                        .evidence = "renderer.shadows a_far_sun_level_draws_the_coarse_mesh_and_a_near_one_the_cameras", .cost_note = "manual 15 \"The level a shadow view draws\"",
                        .group = "Shadows", .label = "Shadow mesh error", .description = "Higher values let simpler silhouettes cast shadows as they shrink on screen.", .range = "0 to 64 texels");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.lod_groups", .setting = "shadow_lod_groups", .binding = "RenderSettings::shadow_lod_groups", .states = "false|true", .off = "false",
                        .cost = CostClass::PerInstance, .depends = "shadows.enabled,shadows.lod_threshold", .status = OffStatus::Coherent, .off_image = "every shadow view draws the camera's level of a LOD group",
                        .evidence = "renderer.shadows a_far_sun_level_takes_a_groups_coarser_member_that_casts", .cost_note = "manual 15 \"The level a shadow view draws\"",
                        .group = "Shadows", .label = "Shadow detail groups", .description = "Shadow casters can switch to a simpler model independently of the visible mesh.");
JAGE_RENDER_FEATURE_KEY(.key = "lod.cross_fade", .setting = "lod_cross_fade", .binding = "RenderSettings::lod_cross_fade", .states = "false|true", .off = "false",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .status = OffStatus::Coherent, .off_image = "LODs switch with a pop",
                        .evidence = "renderer.lodfade band_and_animated_cross_fades_dither_complementary_lods", .cost_note = "none measured",
                        .group = "Limits", .label = "Blend model changes", .description = "A brief overlap softens the jump between two levels of detail.");
JAGE_RENDER_FEATURE_KEY(.key = "lod.arrival_fade", .setting = "lod_arrival_fade", .binding = "RenderSettings::lod_arrival_fade", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .depends = "lod.cross_fade", .status = OffStatus::Coherent, .off_image = "a finer level replaces the coarse one in a single frame",
                        .evidence = "renderer.cullgpu a_near_group_keeps_its_coarse_level_until_the_fine_one_arrives", .cost_note = "two levels during the group's fade",
                        .group = "Limits", .label = "Blend loaded models", .description = "A sharper model fades in when it finishes loading.");
JAGE_RENDER_FEATURE_KEY(.key = "lod.dither", .setting = "lod_dither", .binding = "RenderSettings::lod_dither_blue_noise", .states = "bayer|blue_noise",
                        .cost_note = "none measured",
                        .group = "Limits", .label = "Fade pattern", .description = "The pattern changes how fine the speckles look during a model change.");
JAGE_RENDER_FEATURE_KEY(.key = "lod.cross_fade_duration", .setting = "lod_cross_fade_duration", .binding = "RenderSettings::lod_cross_fade_duration", .states = "seconds",
                        .cost_note = "none measured",
                        .group = "Limits", .label = "Blend time", .description = "A longer fade makes the change between two models more gradual.", .range = "0 seconds or more");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.enabled", .setting = "shadows", .binding = "RenderSettings::shadows", .states = "false|true", .off = "false",
                        .cost = CostClass::PerLight, .status = OffStatus::Broken,
                        .off_image = "no shadow pass and no substitute: the sun lights closed rooms and local lights reach through walls",
                        .evidence = "renderer.quality_calibration lamp-room shadows.enabled (expected fail)",
                        .cost_note = "manual 15 \"Shadow stability and holes\": shadow passes 0.280 ms (PCF 1), 0.381 ms (PCF 3)", .debug = true,
                        .group = "Shadows", .label = "Shadows", .description = "Objects cast shadows onto the ground and each other.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.sun", .setting = "sun_shadows", .binding = "RenderSettings::sun_shadows", .states = "floor|levels", .off = "floor",
                        .cost = CostClass::PerInstance, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "every tier's floor: two levels of 512 texels with the narrow filter over the shadow distance, fading over its last tenth; a coarser sun shadow, closed rooms stay dark",
                        .evidence = "renderer.coherent_off shadows.sun; renderer.memory the_sun_floor_keeps_two_levels_and_a_local_atlas_of_0_folds",
                        .cost_note = "manual 15 \"Tier floors\"",
                        .group = "Shadows", .label = "Sun shadows", .description = "Levels keep nearby shadows detailed while the floor uses a simpler sun shadow.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.atlas", .setting = "shadow_atlas", .binding = "RenderSettings::shadow_atlas (the cap; the texture follows the views)",
                        .states = "1024|2048|4096|8192", .off = "2048", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .depends = "shadows.enabled",
                        .capabilities = "max_texture_size", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 2048: sun levels of 512 to 1024 texels; an exhausted atlas lets a further sun draw unshadowed; spot and point lights have their own atlas (shadows.local_atlas)",
                        .evidence = "renderer.coherent_off shadows.atlas; renderer.quality_calibration lamp-room shadows.atlas 1024 (passes: the room's two shadow levels at 512)",
                        .cost_note = "manual 26 \"Memory of a built player\": 2048 instead of 4096 saves 131 to 135 MiB", .under_floor = "<",
                        .group = "Shadows", .label = "Shadow map size", .description = "A larger shared map keeps shadows sharper when many lights compete for space.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.local_resolution", .setting = "local_shadow_resolution",
                        .binding = "RenderSettings::local_shadow_resolution, the largest spot or point face (high 1024, medium 512, low 256); each light's size on screen picks a power of two from 64 up to it",
                        .states = "16|32|64|128|256|512|1024", .off = "256", .apply = ApplyClass::Resource, .cost = CostClass::PerLight, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 256: a lamp near the camera gets faces of 256 texels, the tier's tent in them, a softer and coarser edge; every lamp keeps its shadow",
                        .evidence = "renderer.shadows each_tiers_local_shadows_hold_its_face_cap_update_budget_and_moving_interval; renderer.coherent_off and the calibration at 320 x 180 draw the same image (faces there are under 256)",
                        .cost_note = "manual 15 \"Local light shadow scene\"", .under_floor = "<",
                        .group = "Shadows", .label = "Lamp shadow size", .description = "More pixels per lamp sharpen the outlines of nearby shadows.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.local_atlas", .setting = "local_shadow_atlas",
                        .binding = "RenderSettings::local_shadow_atlas, the cap of the local atlas's side (high and medium 2048, low 1024; the texture follows the tiles); past it the smallest lights on screen shrink to 16 texels before one folds",
                        .states = "0|256|512|1024|2048|4096", .off = "1024", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .depends = "shadows.enabled,lights.fold",
                        .capabilities = "max_texture_size", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 1024 (4 MiB): many lamps shrink their faces sooner, none loses its shadow before all are at 16 texels; under it 0 gives no tile and every spot and point light folds into its clusters' ambient term, lamp-room-dense keeps 0.76 of its mean",
                        .evidence = "renderer.coherent_off shadows.local_atlas; renderer.quality_calibration lamp-room-dense shadows.local_atlas 0 (expected fail)",
                        .cost_note = "manual 15 \"Local light shadow scene\"", .under_floor = "<",
                        .group = "Shadows", .label = "Lamp shadow space", .description = "More space lets more lamps keep their shadows at once.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.local_cache", .setting = "local_shadow_cache", .binding = "RenderSettings::local_shadow_cache", .states = "false|true",
                        .cost = CostClass::PerLight, .depends = "shadows.enabled", .cost_note = "manual 15 \"Local light shadow scene\"",
                        .group = "Shadows", .label = "Reuse lamp shadows", .description = "Unchanged lamp shadows keep their last image between frames.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.sun_cache", .setting = "sun_shadow_cache", .binding = "RenderSettings::sun_shadow_cache", .states = "false|true",
                        .cost = CostClass::PerLight, .depends = "shadows.enabled", .cost_note = "manual 15 \"Sun shadow cache\"",
                        .group = "Shadows", .label = "Reuse sun shadows", .description = "Still parts of the scene keep their sun shadows between updates.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.sun_update", .setting = "sun_shadow_update",
                        .binding = "RenderSettings::sun_shadow_update: sun level k (0 to 3, from the camera out) draws its moving tile every max(1, n >> (3 - k)) frames (high 1: every level every frame; medium 4: 1, 1, 2, 4; low 8: 1, 2, 4, 8), a light with fewer levels the first of these; another count rounds down to 1, 2, 4 or 8; static redraws never wait; an indirect draw whose world, bounds or commands change draws the moving tiles it reaches every frame",
                        .states = "1|2|4|8", .off = "8", .cost = CostClass::PerLight, .depends = "shadows.enabled,shadows.sun_cache", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 8: a moving caster's shadow in level 1 shows it up to 1 frame late (with four levels, levels 1, 2 and 3 up to 1, 3 and 7); within the first level it is current, and a blend never shows a caster at two ages",
                        .evidence = "renderer.coherent_off shadows.sun_update; renderer.shadows the_moving_tiles_draw_at_their_levels_intervals_on_each_tier",
                        .cost_note = "manual 15 \"Sun shadow cache\"",
                        .group = "Shadows", .label = "Sun update interval", .description = "Longer intervals can make moving sun shadows advance in steps.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.local_moving_interval", .setting = "local_shadow_moving_interval",
                        .binding = "RenderSettings::local_shadow_moving_interval, the moving layers drawn every n-th frame (high and medium 1, low 2)",
                        .states = "1..8", .off = "2", .cost = CostClass::PerLight, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 2: a moving caster's shadow under a lamp follows it every second frame",
                        .evidence = "renderer.coherent_off shadows.local_moving_interval; renderer.shadows the_moving_layer_draws_every_n_th_frame",
                        .cost_note = "manual 15 \"Local light shadow scene\"", .under_floor = "3|4|5|6|7|8",
                        .group = "Shadows", .label = "Moving lamp interval", .description = "Shorter intervals keep shadows closer to moving lamps.", .range = "1 to 8 frames");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.local_update", .setting = "local_shadow_update_texels",
                        .binding = "RenderSettings::local_shadow_update_texels, texels a frame redrawn for lights whose casters at rest changed (high 8 Mi, medium 2 Mi, low 1 Mi; on high and low it is at least the atlas cap's area, so there it never limits); tiles without content always draw",
                        .states = "texels", .off = "1048576", .cost = CostClass::PerLight, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 1 Mi texels: under a 2048 atlas many lamps changed at once take turns over more frames; under the low tier's 1024 atlas it never limits; a new or resized tile still draws at once",
                        .evidence = "renderer.coherent_off shadows.local_update; renderer.shadows the_update_budget_spreads_redraws_and_every_light_takes_its_turn",
                        .cost_note = "manual 15 \"Local light shadow scene\"", .under_floor = "<",
                        .group = "Shadows", .label = "Lamp shadow updates", .description = "Updating more shadows at once helps them follow motion in a busy room.", .range = "0 to 4294967295 texels per frame");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.levels", .setting = "shadow_levels", .binding = "RenderSettings::shadow_levels", .states = "1|2|3|4", .off = "2",
                        .cost = CostClass::PerInstance, .depends = "shadows.enabled", .status = OffStatus::Coherent, .off_image = "the tier floor of two levels: a coarser sun shadow; one level loses the near shadows of the far scene",
                        .evidence = "renderer.coherent_off shadows.levels; matrix hlod shadows.levels 1 (the tile check does not see the coarser single level)", .cost_note = "none measured", .under_floor = "<",
                        .group = "Shadows", .label = "Sun shadow levels", .description = "More levels preserve nearby detail as shadows stretch into the distance.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.level_ends", .setting = "shadow_level_ends", .binding = "RenderSettings::shadow_level_ends",
                        .states = "auto or an object with metres or shares (one to three increasing inner ends)", .cost = CostClass::PerInstance,
                        .depends = "shadows.enabled,shadows.levels,shadows.distance", .cost_note = "manual 15 \"Shadow levels\" (same atlas cap)",
                        .group = "Shadows", .label = "Sun level boundaries", .description = "Choose where sun shadows lose detail using increasing distances or shares of the shadow range.", .range = "auto or {\"metres\":[8,25,60]} or {\"shares\":[0.1,0.25]}");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.level_resolution", .setting = "shadow_level_resolution", .binding = "RenderSettings::shadow_level_resolution (each level asks for it; the suns' half of the atlas halves the largest first)",
                        .states = "128|256|512|1024|2048|4096|8192", .off = "512", .cost = CostClass::Memory, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "the tier floor: every level at 512 texels, level 0 at 31 mm; a coarser sun shadow, the same stability", .evidence = "renderer.coherent_off shadows.level_resolution; renderer.shadows every_tier_keeps_its_levels_still_and_its_shadows_whole_at_its_level_resolution",
                        .cost_note = "none measured", .under_floor = "<",
                        .group = "Shadows", .label = "Sun level size", .description = "More pixels per level make sun shadow edges finer.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.distance", .setting = "shadow_distance", .binding = "RenderSettings::shadow_distance", .states = "metres",
                        .cost = CostClass::PerInstance, .depends = "shadows.enabled", .cost_note = "none measured",
                        .group = "Shadows", .label = "Shadow distance", .description = "Beyond this distance in metres the sun casts no shadows.", .range = "0 metres or more");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.fade", .setting = "shadow_fade", .binding = "RenderSettings::shadow_fade", .states = "0..1", .cost_note = "none measured",
                        .group = "Shadows", .label = "Shadow fade", .description = "A wider fade makes changes in shadow detail less abrupt.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.filter", .setting = "shadow_filter", .binding = "RenderSettings::shadow_filter, the softness; a light's own quality wins", .states = "0|1|2|3", .off = "0",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "hard shadow edges", .evidence = "renderer.shadows the_filter_is_the_lights_urp_quality_and_the_level_bias_one_texel",
                        .cost_note = "manual 15 \"Shadow stability and holes\": shadow passes 0.280 ms (PCF 1), 0.381 ms (PCF 3)",
                        .group = "Shadows", .label = "Shadow smoothing", .description = "More filtering softens the steps along a shadow edge.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.straight_edges", .setting = "shadow_straight_edges",
                        .binding = "RenderSettings::shadow_straight_edges: from the 5x5 tent up a penumbra follows the straight edge through the shadow map's texel staircase, by lit variants of their own; false: the plain tent", .states = "false|true",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "shadows.enabled,shadows.filter", .cost_note = "manual 15 \"Straight shadow edges\"",
                        .group = "Shadows", .label = "Straight shadow edges", .description = "Filtering along straight edges helps long shadows keep a clean outline.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.penumbra", .setting = "shadow_penumbra", .binding = "RenderSettings::shadow_penumbra: variable shadow penumbra from light source angle and radius per tier",
                        .states = "off|medium|high", .off = "off", .cost = CostClass::PerPixel, .depends = "shadows.enabled", .capabilities = "storage_buffers_graphics", .status = OffStatus::Coherent,
                        .off_image = "fixed-width shadow filter without contact hardening",
                        .evidence = "renderer.shadows penumbra_analytic_width_matches_disc_across_distances_and_levels",
                        .cost_note = "manual 15 \"Shadow penumbra\"",
                        .group = "Shadows", .label = "Soft shadows", .description = "Shadows grow softer as the gap between the object and its shadow grows.");
JAGE_RENDER_FEATURE_KEY(.key = "skin.scatter", .setting = "skin_scatter",
                        .binding = "RenderSettings::skin_scatter: screen-space Burley scattering or pre-integrated lookup (manual 15, \"Skin shading\")",
                        .states = "lookup|medium|high", .off = "lookup", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel,
                        .capabilities = "hdr_targets", .status = OffStatus::Coherent,
                        .off_image = "pre-integrated lookup in forward-opaque: no split targets, no scatter pass; lobes and transmission stay",
                        .evidence = "renderer.coherent_off skin.scatter (skin-head); renderer.skingpu low_tier_and_deck_draw_skin_in_lookup_form_without_split_passes", .cost_note = "manual 15 \"Skin shading\"" ,
                        .group = "Light", .label = "Soft skin lighting", .description = "Scattered light softens the transition from sunlight to shade on skin.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.contact", .setting = "contact_shadows", .binding = "RenderSettings::contact_shadows: short screen-space depth march per tier",
                        .states = "off|medium|high", .off = "off", .cost = CostClass::PerPixel, .capabilities = "hdr_targets", .status = OffStatus::Coherent,
                        .off_image = "shadow maps alone: no screen-space contact shadow pass runs and small foot contacts rely on the shadow map",
                        .evidence = "renderer.contactshadows", .cost_note = "manual 15 \"Contact shadows\"",
                        .group = "Shadows", .label = "Contact shadows", .description = "Short shadows anchor small objects and feet to nearby surfaces.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.contact_length", .setting = "contact_shadow_length", .binding = "RenderSettings::contact_shadow_length: march reach in metres",
                        .states = "0.02..2.0 metres", .cost = CostClass::PerPixel, .depends = "shadows.contact", .cost_note = "manual 15 \"Contact shadows\"",
                        .group = "Shadows", .label = "Contact shadow length", .description = "Longer rays extend fine shadows farther from the object.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.contact_thickness", .setting = "contact_shadow_thickness", .binding = "RenderSettings::contact_shadow_thickness: thickness band in metres",
                        .states = "0.005..0.5 metres", .cost = CostClass::PerPixel, .depends = "shadows.contact", .cost_note = "manual 15 \"Contact shadows\"",
                        .group = "Shadows", .label = "Contact shadow thickness", .description = "A larger thickness fills gaps but can leave a dark fringe around an object.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.contact_temporal", .setting = "contact_shadows_temporal", .binding = "RenderSettings::contact_shadows_temporal: temporal reprojection and clamp",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "shadows.contact", .status = OffStatus::Coherent,
                        .off_image = "single-frame jittered contact shadows without temporal accumulation", .evidence = "renderer.contactshadows", .cost_note = "manual 15 \"Contact shadows\"",
                        .group = "Shadows", .label = "Smooth contact shadows", .description = "Blending recent frames reduces shimmer in fine shadows.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.sun_visibility", .setting = "sun_visibility", .binding = "RenderSettings::sun_visibility: the main light's shadow resolved once per pixel behind the prepass",
                        .states = "false|true", .cost = CostClass::PerPixel, .depends = "prepass.depth_normals", .capabilities = "hdr_targets", .cost_note = "manual 15",
                        .group = "Shadows", .label = "Share sun shade", .description = "Surfaces at the same pixel can reuse the same sun shadow.");
JAGE_RENDER_FEATURE_KEY(.key = "prepass.depth_normals", .setting = "depth_normals_prepass", .binding = "RenderSettings::depth_normals_prepass: default on in medium and high, off in low",
                        .states = "false|true", .off = "false", .cost = CostClass::PerInstance, .status = OffStatus::Coherent,
                        .off_image = "the depth-normals prepass runs only when a feature asks for it", .evidence = "renderer.contactshadows", .cost_note = "manual 15 \"Depth\"",
                        .group = "Limits", .label = "Depth and normals", .description = "Effects can use the distance and slope of visible surfaces to shade fine detail.");
JAGE_RENDER_FEATURE_KEY(.key = "prepass.fills_depth", .setting = "prepass_depth", .binding = "RenderSettings::prepass_depth: the prepass's own depth buffer forced for a cost measurement",
                        .states = "true|false", .cost = CostClass::PerPixel, .depends = "prepass.depth_normals", .cost_note = "manual 15 \"Depth\": a cost-measurement switch",
                        .group = "Limits", .label = "Keep surface depth", .description = "Reusing the first depth image helps avoid shading hidden surfaces.");
JAGE_RENDER_FEATURE_KEY(.key = "prepass.depth_equal", .setting = "depth_equal", .binding = "RenderSettings::depth_equal: cutouts and solids shade against a depth written before them; false shades them in draw order",
                        .states = "true|false", .cost = CostClass::PerPixel, .cost_note = "manual 15 \"Cutouts shaded once\"",
                        .group = "Limits", .label = "Match surface depth", .description = "Only surfaces at the recorded depth receive colour in the next pass.");
JAGE_RENDER_FEATURE_KEY(.key = "post.effects", .setting = "post_effects", .binding = "RenderSettings::post_effects", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .depends = "post.enabled", .status = OffStatus::Coherent,
                        .off_image = "depth of field, motion blur, Panini, bloom, lens flare and film grain go; exposure, tonemap, grading, vignette, chromatic aberration and lens distortion stay",
                        .evidence = "renderer.quality_calibration hdr-scene post.effects (expected pass)", .cost_note = "none measured",
                        .group = "Post", .label = "Camera effects", .description = "Bright areas glow and moving objects blur where a volume asks for these effects.");
JAGE_RENDER_FEATURE_KEY(.key = "post.enabled", .setting = "post", .binding = "RenderSettings::post and Camera.post_processing", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .status = OffStatus::Broken,
                        .off_image = "the effects go and with them the grading LUT and its tonemapper: the present pass clamps the HDR frame, highlights clip",
                        .evidence = "renderer.quality_calibration hdr-scene post.enabled (expected fail)", .cost_note = "none measured", .debug = true,
                        .group = "Post", .label = "Post-processing", .description = "The final pass applies the colour grade and camera effects to the scene.");
JAGE_RENDER_FEATURE_KEY(.key = "post.grading", .setting = "grading", .binding = "RenderSettings::grading_hdr", .states = "ldr|hdr", .cost = CostClass::PerPixel,
                        .depends = "post.enabled", .cost_note = "none measured",
                        .group = "Post", .label = "Colour grading range", .description = "HDR grading adjusts bright highlights before they fit the display.");
// The grading strip has N cubed texels (manual 15, "Grading strip").
JAGE_RENDER_FEATURE_KEY(.key = "post.lut_size", .setting = "lut_size", .binding = "RenderSettings::lut_size", .states = "16..65", .cost = CostClass::Fixed,
                        .depends = "post.enabled", .cost_note = "none measured",
                        .group = "Post", .label = "Grade precision", .description = "A larger colour table makes fine changes in a strong grade smoother.", .range = "16 to 65 colours per side");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.traced", .setting = "reflections", .binding = "RenderSettings::reflections: a ray a texel over the glossy lobe, at half or full resolution",
                        .states = "off|half|full", .off = "off", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .capabilities = "compute,storage_textures,bindless_tables,hdr_targets", .status = OffStatus::Coherent,
                        .off_image = "the probes and the sky alone: no pass runs, no texture exists, the prepass and the depth pyramid run only for others", .evidence = "renderer.reflections off_is_the_picture_without_the_method",
                        .cost_note = "manual 15 \"Traced reflections\"",
                        .group = "Reflections", .label = "Traced reflections", .description = "Shiny surfaces pick up nearby objects in finer detail at full resolution.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.world", .setting = "reflections_world", .binding = "RenderSettings::reflections_world: a ray the screen loses goes on through the scene clipmap",
                        .states = "false|true", .off = "false", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "reflections.traced", .status = OffStatus::Coherent,
                        .off_image = "what the screen does not show comes from the probes and the sky", .evidence = "renderer.reflections an_object_behind_the_camera_shows_in_metal",
                        .cost_note = "manual 15 \"Traced reflections\"",
                        .group = "Reflections", .label = "Off-screen reflections", .description = "Objects outside the picture can still appear in a reflection.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.transparent", .setting = "reflections_transparent", .binding = "RenderSettings::reflections_transparent: the nearest transparent surface traces a mirror ray, the water's lost rays go on through the scene clipmap",
                        .states = "false|true", .off = "false", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "reflections.traced", .status = OffStatus::Coherent,
                        .off_image = "transparent surfaces reflect the probes and the sky, the water what its screen pass finds", .evidence = "renderer.reflections a_pane_mirrors_what_stands_behind_the_camera",
                        .cost_note = "manual 15 \"Traced reflections\"",
                        .group = "Reflections", .label = "Transparent surfaces", .description = "Reflections appear on transparent surfaces such as glass.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.roughness", .setting = "reflections_roughness", .binding = "RenderSettings::reflections_roughness: the roughest lobe traced",
                        .states = "0..1", .cost = CostClass::PerPixel, .depends = "reflections.traced", .cost_note = "manual 15 \"Traced reflections\"",
                        .group = "Reflections", .label = "Roughness limit", .description = "A higher limit lets duller surfaces show traced reflections.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.strength", .setting = "reflections_strength", .binding = "RenderSettings::reflections_strength", .states = "0..1", .depends = "reflections.traced", .cost_note = "none: a factor",
                        .group = "Reflections", .label = "Reflection strength", .description = "A stronger trace shows more of the reflected scene.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.distance", .setting = "reflections_distance", .binding = "RenderSettings::reflections_distance: the longest ray on the screen",
                        .states = "1..1000 metres", .cost = CostClass::PerPixel, .depends = "reflections.traced", .cost_note = "manual 15 \"Traced reflections\"",
                        .group = "Reflections", .label = "Reflection reach", .description = "Longer rays bring more distant objects into view on shiny surfaces.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.thickness", .setting = "reflections_thickness", .binding = "RenderSettings::reflections_thickness: a surface's thickness on the screen",
                        .states = "0.01..10 metres", .depends = "reflections.traced", .cost_note = "none: a tolerance",
                        .group = "Reflections", .label = "Reflection thickness", .description = "Higher thickness hides gaps in thin objects but can stretch reflected edges.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.blending", .setting = "reflection_probe_blending", .binding = "RenderSettings::reflection_probe_blending",
                        .states = "false|true", .off = "false", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "one probe per renderer: hard probe borders", .evidence = "renderer.probes ordering_weights_box_projection_and_choice",
                        .cost_note = "none measured",
                        .group = "Reflections", .label = "Blend probes", .description = "Reflections change gradually as you walk from one probe to the next.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.box_projection", .setting = "reflection_probe_box_projection", .binding = "RenderSettings::reflection_probe_box_projection",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "probe reflections without parallax correction", .evidence = "renderer.probegpu box_projection_with_and_without_rotation",
                        .cost_note = "none measured",
                        .group = "Reflections", .label = "Fit reflections to rooms", .description = "Reflected walls stay closer to their real positions as the camera moves.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.rotation", .setting = "reflection_probe_rotation", .binding = "RenderSettings::reflection_probe_rotation",
                        .states = "false|true", .cost_note = "none measured",
                        .group = "Reflections", .label = "Rotate probes", .description = "Rotated probes turn the reflected surroundings with the room.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.planar", .setting = "planar_probes", .binding = "RenderSettings::planar_probes: the placed mirrors drawn a frame, the most important, then the nearest",
                        .states = "0..4", .off = "0", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "reflections.blending", .status = OffStatus::Coherent,
                        .off_image = "a mirror's surfaces read the other probes and the sky", .evidence = "renderer.planar a_floor_mirrors_the_scene",
                        .cost_note = "manual 15 \"Planar reflection probes\"",
                        .group = "Reflections", .label = "Flat mirrors", .description = "Raise the limit to see more live reflections in flat mirrors at once.", .range = "0 to 4 mirrors");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.planar_resolution", .setting = "planar_probe_max_resolution", .binding = "RenderSettings::planar_probe_max_resolution",
                        .states = "64..2048", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "reflections.planar", .cost_note = "manual 15 \"Planar reflection probes\"",
                        .group = "Reflections", .label = "Mirror resolution", .description = "A larger mirror image keeps small reflected details sharp.", .range = "64 to 2048 pixels");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.max_probes", .setting = "max_reflection_probes", .binding = "RenderSettings::max_reflection_probes", .states = "0..64",
                        .off = "1", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .status = OffStatus::Coherent,
                        .off_image = "the tier floor of one visible probe, the most important; a probe past the cap draws with the nearest kept probe's capture through its own box; with none a closed room reflects the sky",
                        .evidence = "renderer.coherent_off reflections.max_probes (probe-room, two probes); renderer.quality_calibration probe-room reflections.max_probes 0 (expected fail)",
                        .cost_note = "manual 15 \"Tier floors\"", .under_floor = "<",
                        .group = "Reflections", .label = "Reflection probes", .description = "More probes let adjacent spaces keep distinct reflections.", .range = "0 to 64 probes");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.max_resolution", .setting = "reflection_probe_max_resolution", .binding = "RenderSettings::reflection_probe_max_resolution",
                        .states = "16..2048", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .cost_note = "none measured",
                        .group = "Reflections", .label = "Probe resolution", .description = "Higher resolution keeps small highlights in captured reflections.", .range = "16 to 2048 pixels");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.atlas_max", .setting = "reflection_probe_atlas_max", .binding = "RenderSettings::reflection_probe_atlas_max",
                        .states = "0 (device)..16384", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .capabilities = "max_texture_size", .cost_note = "none measured",
                        .group = "Reflections", .label = "Probe texture size", .description = "A larger shared texture leaves more room for detailed reflections.", .range = "0 to 16384 pixels, 0 uses the device limit");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.atlas_format", .setting = "reflection_probe_atlas_format", .binding = "RenderSettings::reflection_probe_atlas_rgba16f",
                        .states = "rg11b10|rgba16f", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .cost_note = "none measured",
                        .group = "Reflections", .label = "Probe colour precision", .description = "Higher precision preserves subtle changes in bright reflected colours.");
JAGE_RENDER_FEATURE_KEY(.key = "reflections.every_frame", .setting = "reflection_probe_every_frame", .binding = "RenderSettings::reflection_probe_every_frame",
                        .states = "false|true", .off = "false", .cost = CostClass::Fixed, .status = OffStatus::Coherent,
                        .off_image = "an every-frame probe refreshes once on awake, with one warning", .evidence = "manual 15 \"Low profile\"",
                        .cost_note = "none measured",
                        .group = "Reflections", .label = "Refresh moving reflections", .description = "Probes set to update every frame can follow moving objects.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.hdr", .setting = "scene_hdr", .binding = "RenderSettings::scene_hdr: RGBA16Float scene target when true, RGBA8Srgb LDR forward form when false", .states = "true|false",
                        .off = "false", .apply = ApplyClass::Variant, .cost = CostClass::Memory, .capabilities = "hdr_targets", .status = OffStatus::Coherent,
                        .off_image = "RGBA8Srgb scene target with exposure and the display transform applied in the forward pass; scene-referred effects (bloom, lens flare, auto-exposure metering) do not run and reflections clamp above 1",
                        .evidence = "renderer.floor floor_ldr_forward_form_and_quality_gating", .cost_note = "halves scene colour target bytes",
                        .group = "Post", .label = "High dynamic range", .description = "Bright lamps retain more colour and detail before the final grade.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.depth_texture", .setting = "requires_depth_texture", .binding = "RenderSettings::requires_depth_texture", .states = "false|true",
                        .off = "false", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "soft particles and depth readers draw without the depth read: hard intersections", .evidence = "manual 31 \"Measured cost\"",
                        .cost_note = "manual 31 \"Measured cost\": about 0.6 ms per camera; manual 15 \"Particles\", paragraph \"Camera copies\": Mac mini low-profile Metal proxy, scale 0.75, +0.099 ms GPU including the forward split, copy-depth pass 0.018 ms median",
                        .group = "Limits", .label = "Camera depth copy", .description = "Soft particles can fade where they meet the ground.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.opaque_texture", .setting = "requires_opaque_texture", .binding = "RenderSettings::requires_opaque_texture", .states = "false|true",
                        .off = "false", .cost = CostClass::PerPixel, .status = OffStatus::Coherent, .off_image = "distortion draws without the opaque read",
                        .evidence = "manual 15 \"Particles\", paragraph \"Camera copies\"", .cost_note = "Mac mini low-profile Metal proxy, scale 0.75, +0.047 ms GPU after depth is on; copy-color-bilinear pass 0.013 ms median",
                        .group = "Limits", .label = "Background copy", .description = "Transparent materials can refract the solid scene behind them.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.opaque_downsampling", .setting = "opaque_downsampling", .binding = "RenderSettings::opaque_downsampling",
                        .states = "4x_box|4x_bilinear|2x_bilinear|none", .cost = CostClass::Memory, .depends = "scene.opaque_texture", .cost_note = "Mac mini, Metal, 1080p: copy-color-bilinear pass 0.029 ms, none has no pass; none holds 12 MB more",
                        .group = "Sharpness and scale", .label = "Background copy size", .description = "A smaller copy softens the background seen through distortion.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.ambient_eval", .setting = "sh_evaluation", .binding = "RenderSettings::sh_evaluation", .states = "per_vertex|mixed|per_pixel|auto",
                        .off = "per_vertex", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "the ambient probe per vertex: smoother ambient on large triangles", .evidence = "renderer.lit specialised_variants_and_the_lighting_forms",
                        .cost_note = "manual 15 \"On a phone\" (the low keys together)", .state = &sh_state,
                        .group = "Light", .label = "Ambient light detail", .description = "Calculating ambient light at each pixel keeps shading smooth across large triangles.");
JAGE_RENDER_FEATURE_KEY(.key = "lights.additional", .setting = "additional_lights", .binding = "RenderSettings::additional_lights", .states = "disabled|per_vertex|per_pixel",
                        .off = "disabled", .apply = ApplyClass::Variant, .cost = CostClass::PerLight, .depends = "lights.fold", .status = OffStatus::Broken,
                        .off_image = "every light but the main one folds into its clusters' ambient term: lamps smaller than a cluster lose their pools (lamp-room keeps 0.68 of its mean); per vertex loses every pool smaller than a triangle (0.008); lights.cluster_cap is the tiers' lever",
                        .evidence = "renderer.quality_calibration lamp-room lights.additional disabled (expected fail); test-scene (pass folded)", .cost_note = "manual 15 \"On a phone\" (the low keys together)",
                        .debug = true, .under_floor = "per_vertex",
                        .group = "Light", .label = "Extra lights", .description = "Per-pixel lights reveal small highlights that can disappear with vertex lighting.");
JAGE_RENDER_FEATURE_KEY(.key = "lights.cluster_cap", .setting = "max_lights_per_cluster", .binding = "RenderSettings::max_lights_per_cluster", .states = "1..64",
                        .off = "8", .cost = CostClass::PerLight, .depends = "lights.fold", .status = OffStatus::Coherent,
                        .off_image = "a cluster over the cap keeps its most important lights; the others fold into its ambient term",
                        .evidence = "renderer.quality_calibration lamp-room-dense lights.cluster_cap at tier low (pass with the fold, fail without)", .cost_note = "manual 15 \"On a phone\" (the low keys together)",
                        .group = "Light", .label = "Lights per region", .description = "A higher limit keeps more individual lights visible in a crowded area.", .range = "1 to 64 lights");
JAGE_RENDER_FEATURE_KEY(.key = "lights.fold", .setting = "light_fold", .binding = "RenderSettings::light_fold", .states = "false|true", .off = "false",
                        .cost = CostClass::PerLight, .status = OffStatus::Broken,
                        .off_image = "a light the cap, Disabled or a lost atlas tile drops gives no light: the image before the fold",
                        .evidence = "renderer.quality_calibration lamp-room-dense lights.cluster_cap with light_fold false (expected fail)", .cost_note = "manual 15 \"Light fold\"", .debug = true,
                        .group = "Light", .label = "Combine excess lights", .description = "Excess lights contribute a soft glow instead of vanishing at the limit.");
JAGE_RENDER_FEATURE_KEY(.key = "lights.clusters", .binding = "RenderSettings::cluster_x, cluster_y, cluster_z", .states = "16x9x24", .sw = SwitchKind::None,
                        .apply = ApplyClass::None, .cost = CostClass::PerLight, .status = OffStatus::Undefined,
                        .off_image = "no lever: the cluster grid is fixed at 16 x 9 x 24 and no project or profile key sets it", .evidence = "renderer.hpp RenderSettings",
                        .cost_note = "none measured", .state = &clusters_state, .apply_note = "no switch: the grid is fixed and no key sets it");
JAGE_RENDER_FEATURE_KEY(.key = "lights.record_caps", .binding = "common.slang kMaxLightRecords 1024; shadow-view records unbounded (a storage buffer)", .sw = SwitchKind::None,
                        .apply = ApplyClass::None, .cost = CostClass::Memory, .status = OffStatus::Undefined,
                        .off_image = "lights past 1024 records are dropped: missing light, no lever; every shadow view keeps its record (a storage buffer in every profile)", .evidence = "common.slang; renderer.shadows the_low_profile_gives_every_view_past_512_its_record_and_every_lamp_its_shadow",
                        .cost_note = "none measured", .apply_note = "no switch: shader constants, the same in every tier");
JAGE_RENDER_FEATURE_KEY(.key = "gi.final_gather", .setting = "final_gather", .binding = "RenderSettings::final_gather",
                        .states = "off|medium|high", .off = "off", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel,
                        .depends = "gi.scene_clipmap,gi.bounce,prepass.depth_normals", .capabilities = "compute,storage_textures,bindless_tables",
                        .status = OffStatus::Coherent, .off_image = "opaque surfaces use the clipmap alone",
                        .evidence = "renderer.gigpu final_gather_medium_uses_one_sample_and_falls_back_at_four", .cost_note = "manual 15 Final gather",
                        .group = "Light", .label = "Bounced light detail", .description = "Nearby colours spread onto surfaces and small corners darken when bounced light and depth normals are on.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.final_gather_distance", .setting = "final_gather_distance", .binding = "RenderSettings::final_gather_distance",
                        .states = "0.5..64", .cost = CostClass::PerPixel, .depends = "gi.final_gather", .cost_note = "manual 15 Final gather",
                        .group = "Light", .label = "Light reach", .description = "Longer rays bring colour from more distant surfaces into the shade.", .range = "0.5 to 64 metres");
JAGE_RENDER_FEATURE_KEY(.key = "gi.final_gather_thickness", .setting = "final_gather_thickness", .binding = "RenderSettings::final_gather_thickness",
                        .states = "0.02..2", .cost = CostClass::PerPixel, .depends = "gi.final_gather", .cost_note = "manual 15 Final gather",
                        .group = "Light", .label = "Surface thickness", .description = "A larger thickness closes light leaks through thin walls but can darken gaps.", .range = "0.02 to 2 metres");
JAGE_RENDER_FEATURE_KEY(.key = "gi.final_gather_temporal", .setting = "final_gather_temporal", .binding = "RenderSettings::final_gather_temporal",
                        .states = "false|true", .cost = CostClass::PerPixel, .depends = "gi.final_gather", .cost_note = "manual 15 Final gather",
                        .group = "Light", .label = "Smooth indirect light", .description = "Combining recent frames reduces grain in shaded areas as the camera moves.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.final_gather_split", .setting = "final_gather_split", .binding = "RenderSettings::final_gather_split",
                        .states = "false|true", .cost = CostClass::PerPixel, .depends = "gi.final_gather", .cost_note = "manual 15 Final gather",
                        .group = "Light", .label = "Split-screen lighting", .description = "Players in split screen can see the same fine shading as a single camera.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.final_gather_samples", .setting = "final_gather_samples", .binding = "RenderSettings::final_gather_samples",
                        .states = "1|2|4|8", .cost = CostClass::PerPixel, .depends = "gi.final_gather", .cost_note = "manual 15 Final gather",
                        .group = "Light", .label = "Edge sample limit", .description = "Above this edge sample count the scene keeps the broader bounced light alone.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.sky_visibility", .setting = "sky_visibility", .binding = "RenderSettings::sky_visibility, read the scene clipmap sky once per visible pixel",
                        .states = "false|true", .off = "false", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "gi.scene_clipmap", .capabilities = "hdr_targets,bindless_tables",
                        .cost_note = "8 bytes per pixel, manual 15, Shared visibility",
                        .group = "Light", .label = "Sky light detail", .description = "Sampling the sky above each pixel gives covered areas sharper shade.");
JAGE_RENDER_FEATURE_KEY(.key = "shadows.local_visibility", .setting = "local_visibility", .binding = "RenderSettings::local_visibility, resolve up to four local shadows per pixel",
                        .states = "false|true", .off = "false", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "shadows.enabled", .capabilities = "hdr_targets,bindless_tables",
                        .cost_note = "4 bytes per pixel, manual 15, Shared visibility",
                        .group = "Shadows", .label = "Share lamp shade", .description = "Surfaces at the same pixel can reuse nearby lamp shadows.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.bounce", .setting = "gi_bounce", .binding = "RenderSettings::gi_bounce: cell bounce per pixel or at vertices that evaluate the ambient probe",
                        .states = "off|vertex|pixel", .off = "off", .apply = ApplyClass::Resource, .cost = CostClass::Fixed, .depends = "gi.scene_clipmap", .capabilities = "compute,storage_textures,bindless_tables",
                        .status = OffStatus::Coherent, .off_image = "the clipmap's sky visibility alone: no light pass runs, no light pipeline or texture exists, debug view 17 shows sky light and emission",
                        .evidence = "renderer.clipmapgpu the_light_passes_run_only_with_gi_bounce_pixel_and_leave_the_digest",
                        .cost_note = "manual 15 \"Scene clipmap\": the light passes 0.61 ms low, 1.94 ms medium, 3.36 ms high a frame while walks are owed, 0 once settled (Mac mini M5 Pro); GPU bytes beyond off 4.00 MiB low, 13.50 MiB medium, 32.00 MiB high",
                        .group = "Light", .label = "Bounced light", .description = "In scenes with dynamic GI, light reflected by nearby surfaces brightens shaded areas.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.enabled", .setting = "impostors", .binding = "RenderSettings::impostors", .states = "true|false", .off = "false",
                        .cost = CostClass::PerInstance, .status = OffStatus::Coherent, .off_image = "the last mesh LOD draws where an impostor would, at a higher cost",
                        .evidence = "renderer.impostorgpu the_impostor_matches_its_mesh_at_distance", .cost_note = "none measured",
                        .group = "Limits", .label = "Distant stand-ins", .description = "Distant models can turn into lightweight pictures of the same object.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.blend", .setting = "impostor_blend", .binding = "RenderSettings::impostor_blend", .states = "false|true", .off = "false",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "impostors.enabled", .status = OffStatus::Coherent,
                        .off_image = "the nearest frame: a step when the view turns", .evidence = "renderer.impostorgpu the_low_profile_draws_the_reduced_nearest_frame_variant",
                        .cost_note = "none measured",
                        .group = "Limits", .label = "Blend viewing angles", .description = "Distant objects turn smoothly as the camera moves around them.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.parallax", .setting = "impostor_parallax", .binding = "RenderSettings::impostor_parallax", .states = "false|true", .off = "false",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "impostors.enabled", .status = OffStatus::Coherent,
                        .off_image = "no parallax step: flatter impostors", .evidence = "renderer.impostorgpu the_low_profile_draws_the_reduced_nearest_frame_variant",
                        .cost_note = "none measured",
                        .group = "Limits", .label = "Depth in stand-ins", .description = "Fine details on distant objects shift with the viewing angle.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.march_steps", .setting = "impostor_march_steps", .binding = "RenderSettings::impostor_march_steps", .states = "0..32", .off = "0",
                        .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "impostors.enabled", .status = OffStatus::Coherent,
                        .off_image = "0 falls back to the single parallax step (or flat card when impostor_parallax is false)",
                        .evidence = "renderer.impostorgpu a_marched_impostor_holds_the_meshs_silhouette_between_frames; renderer.coherent_off impostors.march_steps",
                        .cost_note = "manual 15 \"Impostors\"",
                        .group = "Limits", .label = "Depth search steps", .description = "More depth samples keep overlapping details aligned in distant objects.", .range = "0 to 32 steps");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.transmission", .setting = "impostor_transmission", .binding = "RenderSettings::impostor_transmission", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .depends = "impostors.enabled", .status = OffStatus::Coherent,
                        .off_image = "backlit crowns shade without thin-surface transmission",
                        .evidence = "renderer.impostorgpu a_backlit_crown_glows_as_its_mesh",
                        .cost_note = "manual 15 \"Impostors\"",
                        .group = "Limits", .label = "Light through stand-ins", .description = "Backlit leaves stay bright when trees switch to stand-ins.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.wind", .setting = "impostor_wind", .binding = "RenderSettings::impostor_wind", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .depends = "impostors.enabled", .status = OffStatus::Coherent,
                        .off_image = "impostors stay in their rest pose without wind lean",
                        .evidence = "renderer.impostorgpu a_swaying_impostor_keeps_its_silhouette_and_depth_inside_the_quad; renderer.coherent_off impostors.wind",
                        .cost_note = "manual 15 \"Impostors\"",
                        .group = "Limits", .label = "Wind in stand-ins", .description = "Distant foliage sways with nearby trees.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.cross_fade", .setting = "impostor_cross_fade", .binding = "RenderSettings::impostor_cross_fade", .states = "false|true",
                        .off = "false", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "impostors.enabled,lod.cross_fade", .status = OffStatus::Coherent,
                        .off_image = "the mesh switches to its impostor with a pop", .evidence = "manual 15 \"Impostors\"", .cost_note = "none measured",
                        .group = "Limits", .label = "Blend into stand-ins", .description = "A gradual fade hides the switch from a solid mesh to its picture.");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.frames", .setting = "impostor_frames", .binding = "RenderSettings::impostor_frames", .states = "2..32", .apply = ApplyClass::Bake,
                        .cost = CostClass::Memory, .cost_note = "manual 15 \"Impostors\" (bake times)", .apply_note = "the impostor atlases are baked (jage impostor bake): a running game keeps them; the next bake takes the value",
                        .group = "Limits", .label = "Baked viewing angles", .description = "More baked views keep the silhouette steadier as you walk around an object.", .range = "2 to 32 views");
JAGE_RENDER_FEATURE_KEY(.key = "impostors.frame_size", .setting = "impostor_frame_size", .binding = "RenderSettings::impostor_frame_size", .states = "16..1024",
                        .apply = ApplyClass::Bake, .cost = CostClass::Memory, .cost_note = "manual 15 \"Impostors\" (bake times)", .apply_note = "the impostor atlases are baked (jage impostor bake): a running game keeps them; the next bake takes the value",
                        .group = "Limits", .label = "Baked picture size", .description = "A larger power of two preserves fine detail in each baked view.", .range = "16 to 1024 pixels, powers of two");
JAGE_RENDER_FEATURE_KEY(.key = "hlod.enabled", .setting = "hlod", .binding = "RenderSettings::hlod", .states = "true|false", .off = "false", .cost = CostClass::PerInstance,
                        .status = OffStatus::Coherent, .off_image = "every cell draws its sources: the same scene at a higher cost",
                        .evidence = "renderer.hlodgpu at_the_switch_distance_the_proxies_look_like_their_sources",
                        .cost_note = "manual 15 \"Far-field proxies\" (CPU and GPU on and off, three views)",
                        .group = "Limits", .label = "Group distant objects", .description = "Distant groups can appear as a single simplified model.");
JAGE_RENDER_FEATURE_KEY(.key = "hlod.switch_distance", .setting = "hlod_switch_distance", .binding = "RenderSettings::hlod_switch_distance", .states = "metres",
                        .cost = CostClass::PerInstance, .depends = "hlod.enabled", .cost_note = "none measured",
                        .group = "Limits", .label = "Group distance", .description = "Beyond this distance groups of objects can switch to a shared model.", .range = "1 to 1000000 metres");
JAGE_RENDER_FEATURE_KEY(.key = "hlod.fade_width", .setting = "hlod_fade_width", .binding = "RenderSettings::hlod_fade_width", .states = "0..1", .depends = "hlod.enabled",
                        .cost_note = "none measured",
                        .group = "Limits", .label = "Group fade", .description = "A wider transition hides the change to a grouped model.");
JAGE_RENDER_FEATURE_KEY(.key = "hlod.cell_size", .setting = "hlod_cell_size", .binding = "RenderSettings::hlod_cell_size", .states = "metres", .apply = ApplyClass::Bake,
                        .cost_note = "none measured", .apply_note = "the far-field proxies are baked (jage hlod bake): a running game keeps them; the next bake takes the value",
                        .group = "Limits", .label = "Group area", .description = "Larger cells combine more distant objects into a single model.", .range = "1 to 65536 metres");
JAGE_RENDER_FEATURE_KEY(.key = "hlod.triangle_budget", .setting = "hlod_triangle_budget", .binding = "RenderSettings::hlod_triangle_budget", .states = "12..4194304",
                        .apply = ApplyClass::Bake, .cost = CostClass::PerInstance, .cost_note = "none measured", .apply_note = "the far-field proxies are baked (jage hlod bake): a running game keeps them; the next bake takes the value",
                        .group = "Limits", .label = "Group triangle budget", .description = "More triangles preserve finer silhouettes in a distant group.", .range = "12 to 4194304 triangles");
JAGE_RENDER_FEATURE_KEY(.key = "textures.anisotropy", .setting = "anisotropic_filtering", .binding = "RenderSettings::anisotropic_filtering over each texture's level",
                        .states = "disable|enable|force", .off = "disable", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "trilinear filtering: blurrier ground at grazing angles", .evidence = "manual 15 \"Texture samplers\"", .cost_note = "manual 15 \"Texture samplers\" (forward pass, three scenes)",
                        .group = "Sharpness and scale", .label = "Textures at an angle", .description = "Roads and floors keep their detail farther into the distance.");
JAGE_RENDER_FEATURE_KEY(.key = "textures.mip_limit", .setting = "texture_mip_limit", .binding = "RenderSettings::texture_mip_limit through TextureStore::set_mip_limit at bind and stage_mip_limit in a running game",
                        .states = "0..4", .off = "1", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .status = OffStatus::Coherent,
                        .off_image = "a 2D or array texture with a mip chain starts at its second mip, down to a top of 4 texels: 25 to 39 percent of the bytes remain (manual 15), softer texels up close; single-level, cube, volume and staged textures keep their size",
                        .evidence = "renderer.coherent_off textures.mip_limit; renderer.runtime the_mip_limit_leaves_out_the_top_mips_at_bind, a_running_mip_limit_rebinds_bound_chains_in_place_and_brings_their_levels_back", .cost_note = "manual 15 \"Density and memory levers\"",
                        .group = "Sharpness and scale", .label = "Texture detail limit", .description = "Skipping larger texture levels makes close surfaces look softer.", .range = "0 to 4 levels");
JAGE_RENDER_FEATURE_KEY(.key = "vegetation.density", .setting = "vegetation_density", .binding = "RenderSettings::vegetation_density over the vegetation cells' keep tables",
                        .states = "0.25..1", .off = "0.5", .cost = CostClass::PerInstance, .status = OffStatus::Coherent,
                        .off_image = "the density past 24 m from the camera, all within 12 m, a smoothstep between: half the far cells' places by their rank, the same ones every frame; a plant crossing the band shrinks out",
                        .evidence = "renderer.coherent_off vegetation.density (cells-meadow); vegetation.render the_lever_halves_the_cells_and_low_draws_its_forms", .cost_note = "manual 15 \"Density and memory levers\"",
                        .group = "Limits", .label = "Plant density", .description = "Higher density fills gaps between grass and small plants.");
JAGE_RENDER_FEATURE_KEY(.key = "vegetation.cells", .subsystem = "vegetation", .setting = "vegetation_cells", .binding = "RenderSettings::vegetation_cells: the vegetation cells' source grows, culls and draws nothing",
                        .states = "false|true", .off = "false", .cost = CostClass::PerInstance, .status = OffStatus::Coherent,
                        .off_image = "the world without its vegetation cells: the bare terrain under the same light, placed plants and trees unchanged",
                        .evidence = "renderer.coherent_off vegetation.cells (cells-meadow)", .cost_note = "manual 48 \"Quality keys\"",
                        .group = "Limits", .label = "Group plants by area", .description = "Plants outside the view can be skipped a whole patch at a time.");
JAGE_RENDER_FEATURE_KEY(.key = "vegetation.reach", .subsystem = "vegetation", .setting = "vegetation_reach", .binding = "RenderSettings::vegetation_reach times every plant's reach, full distance and caster reach",
                        .states = "0.25..1", .cost = CostClass::PerInstance, .depends = "vegetation.cells", .cost_note = "manual 48 \"Quality keys\"",
                        .group = "Limits", .label = "Plant distance", .description = "A longer reach keeps small plants visible farther away.");
JAGE_RENDER_FEATURE_KEY(.key = "vegetation.shadows", .subsystem = "vegetation", .setting = "vegetation_shadows", .binding = "RenderSettings::vegetation_shadows: the caster list of the vegetation cells",
                        .states = "false|true", .off = "false", .cost = CostClass::PerLight, .depends = "vegetation.cells,shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "the cells cast no sun shadow; contact shadows from the prepass still darken the ground under them",
                        .evidence = "vegetation.render casters_reach_the_moving_tiles_with_nothing_else_moving (the switch draws no caster)", .cost_note = "manual 48 \"Quality keys\"",
                        .group = "Shadows", .label = "Plant shadows", .description = "Grass and other plants cast shadows on the ground.");
JAGE_RENDER_FEATURE_KEY(.key = "vegetation.shadow_sway", .subsystem = "vegetation", .setting = "vegetation_shadow_sway",
                        .binding = "RenderSettings::vegetation_shadow_sway: the texels of a sun level a swaying plant's tip may stand from its shadow in the level's kept tile",
                        .states = "1..8", .cost = CostClass::PerLight, .depends = "vegetation.shadows,shadows.sun_cache", .cost_note = "manual 48 \"Quality keys\"",
                        .group = "Shadows", .label = "Plant shadow movement", .description = "Smaller values keep shadows closer to swaying plants.", .range = "1 to 8 shadow texels");
JAGE_RENDER_FEATURE_KEY(.key = "vegetation.stage", .subsystem = "vegetation", .setting = "vegetation_stage", .binding = "RenderSettings::vegetation_stage under VegetationRenderer::set_stage",
                        .states = "cpu|gpu|auto", .off = "cpu", .apply = ApplyClass::Variant, .cost = CostClass::Cpu, .depends = "vegetation.cells", .capabilities = "compute_buffers", .status = OffStatus::Same,
                        .off_image = "the same image; the cells grow and cull on the job system",
                        .evidence = "vegetation.cullgpu both_stages_list_alike", .cost_note = "manual 48 \"GPU stage\"",
                        .group = "Limits", .label = "Plant visibility", .description = "Changing how plants are culled can smooth movement through dense grass.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.rain_density", .subsystem = "weather", .setting = "rain_density", .binding = "RenderSettings::rain_density times the drops of the rain amount",
                        .states = "0.25..1", .off = "0.5", .cost = CostClass::PerPixel, .depends = "weather.tier", .status = OffStatus::Coherent,
                        .off_image = "half the drops around the camera, each brighter; the medium's fog unchanged",
                        .evidence = "renderer.coherent_off weather.rain_density (rain-stage); weather.render.rain", .cost_note = "manual 15 \"Density and memory levers\"",
                        .group = "Limits", .label = "Rain density", .description = "Higher density adds more visible streaks to the rain.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.rain_drops", .subsystem = "weather", .setting = "rain_drops", .binding = "RenderSettings::rain_drops: the drops in the air while it rains",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.tier", .status = OffStatus::Coherent,
                        .off_image = "no drop in the air; the rain's haze stays",
                        .evidence = "weather.render.rain_drops; renderer.coherent_off weather.rain_drops (rain-stage)", .cost_note = "none measured (manual 38 \"Rain\")",
                        .group = "Limits", .label = "Raindrops", .description = "Falling drops streak across the view.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.rain_impacts", .subsystem = "weather", .setting = "rain_impacts", .binding = "RenderSettings::rain_impacts: the splashes, decals and rings where the rain ends",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.tier,weather.overhead_map", .status = OffStatus::Coherent,
                        .off_image = "the drops end without a splash, no decal on the ground, no ring on water",
                        .evidence = "weather.render.rain_impacts; renderer.coherent_off weather.rain_impacts (rain-stage)", .cost_note = "none measured (manual 38 \"Rain impacts\")",
                        .group = "Limits", .label = "Rain splashes", .description = "Drops splash when they strike a surface.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.rain_decals", .subsystem = "weather", .setting = "rain_decals", .binding = "RenderSettings::rain_decals: the ripples and wet spots the impacts leave on dry ground",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.rain_impacts", .status = OffStatus::Coherent,
                        .off_image = "the splashes alone; the ground keeps no mark of a drop",
                        .evidence = "weather.render.rain_impacts", .cost_note = "none measured (manual 38 \"Rain impacts\")",
                        .group = "Limits", .label = "Rain marks", .description = "Drops leave small marks where they hit.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.wetness", .subsystem = "weather", .setting = "rain_wetness", .binding = "RenderSettings::rain_wetness: the wet surfaces and puddles a Wetness of the world leaves",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.tier,weather.overhead_map", .status = OffStatus::Coherent,
                        .off_image = "every surface dry, its forward fragments the dry ones; the rain still falls and splashes",
                        .evidence = "weather.render.wetness; renderer.coherent_off weather.wetness (rain-stage)", .cost_note = "none measured (manual 38 \"Wetness\")",
                        .group = "Limits", .label = "Wet surfaces", .description = "Rain darkens surfaces and gives them a wet shine.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.overhead_map", .subsystem = "weather", .setting = "overhead_map", .binding = "RenderSettings::overhead_map: the depth map from above, drawn while it rains, the ground is wet or snow lies",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "shadows.enabled", .status = OffStatus::Coherent,
                        .off_image = "rain falls, wets and snow lies under roofs too",
                        .evidence = "weather.render.roof; renderer.coherent_off weather.overhead_map (rain-stage)", .cost_note = "none measured (manual 15 \"The map from above\")",
                        .group = "Limits", .label = "Rain cover", .description = "Roofs and overhangs shelter the ground from rain.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_march_divisor", .subsystem = "weather", .setting = "cloud_march_divisor",
                        .binding = "RenderSettings::cloud_march_divisor: pixels per march texel along each axis; 0 the tier's 2 at High, 4 at Medium and Low; 1 under clouds_full_resolution",
                        .states = "8|4|2|0", .off = "4", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the quarter-resolution march, Medium's and Low's own: the clouds of the half march on a still camera; where the history cannot reproject, texels show for up to 16 frames",
                        .evidence = "weather.render.cloud_tiers the_march_keys_override_the_tiers_resolution_and_steps; manual 38 \"Quality tiers\" (the stills of frame 600)",
                        .cost_note = "manual 38 \"Quality tiers\": the march at quarter against half resolution, Medium's against High's", .off_changes_sky = true, .under_floor = "8",
                        .group = "Limits", .label = "Cloud sampling scale", .description = "Smaller divisions preserve more detail in the shapes of clouds.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_march_steps", .subsystem = "weather", .setting = "cloud_march_steps",
                        .binding = "RenderSettings::cloud_march_steps: the most steps a march ray takes, 8 to 128, its fine steps stretching so the steps left reach the march's end; 0 the tier's 128, 96 or 64",
                        .states = "0..128", .off = "24", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "at most 24 steps a ray: the fine steps stretch through deep clouds; against Medium's 96 no sky pixel 10 percent off at 256 x 144",
                        .evidence = "weather.render.cloud_tiers the_march_keys_override_the_tiers_resolution_and_steps; manual 38 \"Quality tiers\" (the stills of frame 600)",
                        .cost_note = "manual 38 \"The march\": the adaptive march's cost per view, High 128 steps", .off_changes_sky = true,
                        .under_floor = "8|9|10|11|12|13|14|15|16|17|18|19|20|21|22|23",
                        .group = "Limits", .label = "Cloud depth samples", .description = "More samples smooth the layers of a cloud and zero uses the tier choice.", .range = "0 or 8 to 128 steps");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_history_divisor", .subsystem = "weather", .setting = "cloud_history_divisor",
                        .binding = "RenderSettings::cloud_history_divisor: pixels per history texel along each axis, capped at the march's; 0 and 1 the full resolution",
                        .states = "2|1|0", .off = "2", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the history at half resolution, read with four depth-checked taps: silhouettes a little softer, the silver rim a little weaker, a little more shimmer on a still sky",
                        .evidence = "weather.render.cloud_history a_half_resolution_history_keeps_the_clouds_of_the_full_one; manual 38 \"Accumulation\"",
                        .cost_note = "manual 38 \"Accumulation\": the history pass at a quarter of the texels, the composite's four taps", .off_changes_sky = true,
                        .group = "Limits", .label = "Cloud history scale", .description = "Finer past images keep the edges of moving clouds clearer.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.clouds_full_resolution", .subsystem = "weather", .setting = "clouds_full_resolution",
                        .binding = "RenderSettings::clouds_full_resolution: the march at every pixel at every tier, over both divisors (captures and films)",
                        .states = "false|true", .off = "false", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the tier's march resolution: a held still converges to almost the same picture, a moving camera keeps fewer samples a pixel",
                        .evidence = "weather.render.cloud_tiers the_tier_picks_the_clouds_and_their_resolution; manual 38 \"Quality tiers\"",
                        .cost_note = "manual 38 \"Quality tiers\": every pixel marched, four times the half resolution's texels", .off_changes_sky = true,
                        .group = "Limits", .label = "Full-size clouds", .description = "Drawing every pixel sharpens clouds against the horizon.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.light_shafts", .subsystem = "weather", .setting = "light_shafts",
                        .binding = "RenderSettings::light_shafts: sun visibility through clouds and scene shadows in the Weather's fog at Medium and High",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.tier", .capabilities = "compute,storage_textures",
                        .status = OffStatus::Coherent, .off_image = "the same medium without shafts through cloud gaps, canopies or girders",
                        .evidence = "weather.render.light_shafts a_low_sun_reaches_the_air_in_a_gap_with_or_without_shadow_levels", .cost_note = "manual 38 \"Light shafts\"",
                        .group = "Light", .label = "Light shafts", .description = "Shafts of sunlight appear through breaks in the clouds.");
JAGE_RENDER_FEATURE_KEY(.key = "fog.local_lights", .setting = "fog_lights",
                        .binding = "RenderSettings::fog_lights: point and spot lights shine in the fog behind their shadows, a froxel volume at the profile's water and weather tiers Medium and High; auto in the Weather's volumetric fog only",
                        .states = "off|on|auto", .off = "off", .cost = CostClass::PerPixel, .depends = "water.tier,lights.additional", .capabilities = "compute,storage_textures",
                        .status = OffStatus::Coherent, .off_image = "the same fog without the lamps' beams and halos; surfaces keep their light",
                        .evidence = "renderer.foglights a_wall_blocks_the_beam_and_off_is_the_fog_of_before", .cost_note = "manual 15 \"Lights in the fog\"",
                        .group = "Light", .label = "Lights in fog", .description = "Nearby lamps and spotlights illuminate the mist around them.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_detail", .subsystem = "weather", .setting = "cloud_detail",
                        .binding = "RenderSettings::cloud_detail: the volumetric clouds' detail noise erodes their edges and bases along a curl at Medium and High",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the shape noise alone: smoother edges and bases, the same cover and light", .evidence = "weather.render.cloud_detail; weather.render.cloud_switch",
                        .cost_note = "manual 38 \"Detail\"", .off_changes_sky = true,
                        .group = "Limits", .label = "Small cloud shapes", .description = "Fine variations break up smooth cloud edges.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_near", .subsystem = "weather", .setting = "cloud_near",
                        .binding = "RenderSettings::cloud_near: the first 200 m of each ray in finer steps while the camera is within 200 m of the clouds' shell",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "inside or at the deck the march's own steps from the camera: coarser wisps up close", .evidence = "weather.render.cloud_fly; weather.render.cloud_switch",
                        .cost_note = "manual 38 \"Flying through\"", .off_changes_sky = true,
                        .group = "Limits", .label = "Nearby clouds", .description = "Low clouds add depth above the camera.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_alto", .subsystem = "weather", .setting = "cloud_alto",
                        .binding = "RenderSettings::cloud_alto: the alto shell from 4200 to 5000 m over a stratiform deck at Medium and High",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "no middle layer: above a closed deck the open sky", .evidence = "weather.render.cloud_layers",
                        .cost_note = "manual 38 \"The alto shell and the cirrus\"", .off_changes_sky = true,
                        .group = "Limits", .label = "Middle clouds", .description = "A middle layer adds clouds above the low banks.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_cirrus", .subsystem = "weather", .setting = "cloud_cirrus",
                        .binding = "RenderSettings::cloud_cirrus: the cirrus as a thin volume from 8700 to 9300 m at High; off or below High the sky's 2D cirrus",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the sky's 2D cirrus streaks, flat from above", .evidence = "weather.render.cloud_layers",
                        .cost_note = "manual 38 \"The alto shell and the cirrus\"", .off_changes_sky = true,
                        .group = "Limits", .label = "High clouds", .description = "Thin streaks appear high in the sky.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_far_deck", .subsystem = "weather", .setting = "cloud_far_deck",
                        .binding = "RenderSettings::cloud_far_deck: the weather map continues past the march's fade at 30 km as a lit layer to the horizon",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the clouds end where the march fades: a closed deck seen from above opens towards the horizon", .evidence = "weather.render.deck_closed",
                        .cost_note = "manual 38 \"The far deck\"", .off_changes_sky = true,
                        .group = "Limits", .label = "Distant clouds", .description = "A distant layer fills the sky near the horizon.");
JAGE_RENDER_FEATURE_KEY(.key = "weather.cloud_shadows", .subsystem = "weather", .setting = "cloud_shadows",
                        .binding = "RenderSettings::cloud_shadows: the clouds' shadow map over the main light, the layer tier's included, and at Medium and High the volumetric clouds' sky deck in the environment bake",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "weather.clouds", .status = OffStatus::Coherent,
                        .off_image = "the sun dimmed evenly by the weather's cover in place of shadows that drift over the ground; the bake sees the cloud layer",
                        .evidence = "weather.render.cloud_shadow", .cost_note = "manual 38 \"Cloud shadows\"", .off_changes_sky = true,
                        .group = "Shadows", .label = "Cloud shadows", .description = "Passing clouds cast broad moving patches of shade.");
JAGE_RENDER_FEATURE_KEY(.key = "render.scale", .setting = "render_scale", .binding = "RenderSettings::render_scale: the frame camera's targets at that share of its rect, upscaled in the last pass",
                        .states = "0.5..1", .off = "0.5", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "the scene at half the frame's size, upscaled: softer edges and texture detail, the same light; the screen panels and a camera image stay native",
                        .evidence = "renderer.coherent_off render.scale; renderer.runtime a_scaled_frame_renders_its_targets_at_the_scale_and_upscales_into_the_target", .cost_note = "manual 15 \"Render scale\"",
                        .group = "Sharpness and scale", .label = "Render scale", .description = "A lower scale draws fewer pixels and softens the picture when no upscaler sets the size.", .range = "0.5 to 1 of display size");
JAGE_RENDER_FEATURE_KEY(.key = "render.scale_filter", .setting = "render_scale_filter", .binding = "RenderSettings::render_scale_filter: the upscale of a scaled frame (present.slang)",
                        .states = "bilinear|bicubic", .off = "bilinear", .cost = CostClass::PerPixel, .depends = "render.scale", .status = OffStatus::Coherent,
                        .off_image = "one bilinear tap: a softer upscale; at scale 1 the same image", .evidence = "renderer.coherent_off render.scale_filter; renderer.runtime a_scaled_frame_renders_its_targets_at_the_scale_and_upscales_into_the_target",
                        .cost_note = "manual 15 \"Render scale\"",
                        .group = "Sharpness and scale", .label = "Scaling filter", .description = "Bicubic scaling keeps more edge detail when enlarging the picture.");
JAGE_RENDER_FEATURE_KEY(.key = "render.mip_bias", .setting = "mip_bias", .binding = "RenderSettings::mip_bias: the levels the materials' texture reads lose; auto from the render scale, the anti-aliasing and the upscaler",
                        .states = "auto|-2..0", .off = "0", .cost = CostClass::PerPixel, .depends = "render.scale,aa.method,render.upscaler", .status = OffStatus::Coherent,
                        .off_image = "the render size's own levels: softer textures under a scale or the temporal method, else the same image",
                        .evidence = "renderer.mip_bias a_reduced_scale_and_the_temporal_method_read_finer_levels_on_every_material_path", .cost_note = "manual 15 \"Mip bias\"",
                        .group = "Sharpness and scale", .label = "Texture bias", .description = "A more negative bias brings out fine textures but can cause shimmer.", .range = "auto or -2 to 0 texture levels");
JAGE_RENDER_FEATURE_KEY(.key = "render.upscaler", .setting = "upscaler", .binding = "RenderSettings::upscaler: FSR 3.1 or XeSS in the temporal resolve's slot, its mode setting the render scale; the chain falls back xess, fsr, none",
                        .states = "none|fsr|xess", .off = "none", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .capabilities = "compute,storage_textures,hdr_targets", .status = OffStatus::Coherent,
                        .off_image = "no upscaler: the frame at render.scale with the bicubic upscale and the anti-aliasing of aa.method",
                        .evidence = "renderer.upscaler the_fallback_chain_names_each_refusal; renderer.upscaler_gpu fsr_upscales_a_scaled_frame_against_its_reference", .cost_note = "manual 15 \"Upscalers\"",
                        .group = "Sharpness and scale", .label = "Upscaler", .description = "Reconstructing detail from earlier frames keeps a smaller image clear in motion.");
JAGE_RENDER_FEATURE_KEY(.key = "render.upscaler_mode", .setting = "upscaler_mode", .binding = "RenderSettings::upscaler_mode: the render scale of an active upscaler, from its vendor's table (FSR 1.5 to 3, XeSS 1.7 to 3, native_aa 1)",
                        .states = "ultra_performance|performance|balanced|quality|native_aa", .off = "ultra_performance", .apply = ApplyClass::Resource, .cost = CostClass::PerPixel, .depends = "render.upscaler",
                        .status = OffStatus::Coherent, .off_image = "a third of the display's size a side, upscaled: softer texture detail, the same light",
                        .evidence = "renderer.upscaler every_mode_maps_to_its_vendors_scale", .cost_note = "manual 15 \"Upscalers\"",
                        .group = "Sharpness and scale", .label = "Upscaler mode", .description = "Quality draws more detail while Performance draws fewer pixels per frame.");
JAGE_RENDER_FEATURE_KEY(.key = "water.tier", .setting = "water_weather_tier", .binding = "RenderSettings::water_weather_tier, under Ocean.tier and Weather.tier",
                        .states = "low|medium|high|auto", .off = "low", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "the low tier: the probe for the screen reflection, the small grid, the cloud layer",
                        .evidence = "water.tiers.setting, water.tiers.fallback, weather.render.cloud_tiers", .cost_note = "manual 37 \"Cost per tier\"",
                        .state = &water_tier_state, .off_changes_sky = true,
                        .group = "Limits", .label = "Water quality", .description = "Higher quality preserves more detail in waves and spray.");
JAGE_RENDER_FEATURE_KEY(.key = "water.wet_banks", .subsystem = "water", .setting = "water_wet_banks", .binding = "RenderSettings::water_wet_banks: the wet strip a lake, a river or the sea leaves on what touches it",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "soil, stones and stems dry down to the waterline; the build lists no wet form of a surface for the water, so a project sets it for a tier and not in play",
                        .evidence = "water.render.banks a_tier_without_wet_banks_draws_every_surface_dry", .cost_note = "manual 37 \"Wet banks\"",
                        .group = "Light", .label = "Wet banks", .description = "The ground looks damp along the waterline.");
JAGE_RENDER_FEATURE_KEY(.key = "water.surface_detail", .subsystem = "water", .setting = "water_surface_detail",
                        .binding = "RenderSettings::water_surface_detail after the tier (resolve_water_surface_detail): auto is low at tier Low, else full",
                        .states = "low|full|auto", .off = "low", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "the flow field read at the vertices and the wake as one level, no flow foam: the low tier's surface under the tier's own reflection",
                        .evidence = "water.render.surface_detail the_default_keeps_each_tier_and_low_detail_reads_the_vertices; manual 37 \"Surface detail\"",
                        .cost_note = "manual 37 \"Surface detail\": the cost table at Medium, full against low detail with a flow field and twelve tracks",
                        .group = "Limits", .label = "Water surface", .description = "Full detail brings out smaller ripples and highlights.");
JAGE_RENDER_FEATURE_KEY(.key = "environment.amortised", .binding = "RenderSettings::environment_amortised", .states = "false|true", .off = "false", .sw = SwitchKind::Host,
                        .cost = CostClass::Fixed, .status = OffStatus::Same, .off_image = "the same environment, baked within one frame",
                        .evidence = "renderer.environment an_amortised_bake_switches_whole_after_its_stages_without_a_wait",
                        .cost_note = "manual 15 \"The bake, the shading and the skybox pass\"", .state = &amortised_state);
JAGE_RENDER_FEATURE_KEY(.key = "shaders.profile", .binding = "shaders::default_profile() (process)", .states = "low|default", .off = "low", .sw = SwitchKind::Process,
                        .apply = ApplyClass::Restart, .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "the constant-buffer bindless table and the low variants", .evidence = "renderer.scene the_low_profile_renders_the_references_through_the_constant_buffer_table",
                        .cost_note = "manual 15 \"Low-profile lit path\"", .state = &shader_profile_state, .apply_note = "the process picks its bindless table and its pipelines' variants once, and a build ships one shader pack per profile: a restart");
JAGE_RENDER_FEATURE_KEY(.key = "ao.ssao", .binding = "the AmbientOcclusion renderer feature, which makes GTAO up to ao.form", .states = "absent|inactive|present", .off = "absent",
                        .sw = SwitchKind::FeatureList, .cost = CostClass::PerPixel, .status = OffStatus::Coherent, .off_image = "the materials' own occlusion stays; creases take their indirect light back",
                        .evidence = "renderer.aogpu off_records_no_prepass_no_pyramid_and_draws_the_image_without_the_feature; renderer.quality_calibration test-scene ao.ssao (expected pass)",
                        .cost_note = "manual 15 \"Ambient occlusion\": 1.371 ms full, 1.091 ms half, 0 off at 1920 x 1080 (Metal, M5 Pro, room)", .state = &ssao_state, .feature_type = "AmbientOcclusion");
JAGE_RENDER_FEATURE_KEY(.key = "ao.form", .setting = "ambient_occlusion", .binding = "RenderSettings::ambient_occlusion, the AmbientOcclusion feature's form at most", .states = "off|half|full",
                        .off = "off", .cost = CostClass::PerPixel, .depends = "ao.ssao", .status = OffStatus::Coherent,
                        .off_image = "material occlusion alone: no depth-normals prepass, no pyramid, no horizon search; creases take their indirect light back",
                        .evidence = "renderer.aogpu zero_intensity_and_the_form_off_pay_nothing_and_still_frames_follow_the_form; renderer.quality_calibration test-scene ao.form off (expected pass)",
                        .cost_note = "manual 15 \"Ambient occlusion\": 1.371 ms full, 1.091 ms half, 0 off at 1920 x 1080 (Metal, M5 Pro, room)",
                        .group = "Light", .label = "Ambient occlusion", .description = "Creases and places where surfaces meet look darker and more grounded.");
JAGE_RENDER_FEATURE_KEY(.key = "ao.thickness", .setting = "ao_thickness", .binding = "RenderSettings::ao_thickness in metres at 3 m", .states = "positive metres",
                        .cost = CostClass::PerPixel, .depends = "ao.form", .evidence = "renderer.quality occlusion_thickness_is_positive_on_every_tier",
                        .cost_note = "manual 15 Ambient occlusion, same samples and attachments for every value",
                        .group = "Light", .label = "Occluder thickness", .description = "Smaller values let more light reach the ground behind grass and railings. Measured in metres at a distance of 3 m.");
JAGE_RENDER_FEATURE_KEY(.key = "gi.scene_clipmap", .setting = "scene_clipmap", .binding = "RenderSettings::scene_clipmap: the scene clipmap and the sky light it shadows", .states = "off|low|medium|high",
                        .off = "low", .apply = ApplyClass::Resource, .cost = CostClass::Fixed, .capabilities = "compute,storage_textures,bindless_tables", .status = OffStatus::Coherent,
                        .off_image = "the tier floor low: 64 voxels a level side, 32 rays a cell, a refresh every 2048 frames, the same 12.5 cm voxel of level 0, so the thinnest wall that holds is the same and closed rooms stay dark",
                        .evidence = "renderer.clipmapgpu walls_of_2_to_25_cm_keep_the_sky_out_on_every_level, a_closed_room_sees_no_sky_on_any_level_and_the_ground_outside_all_of_it; off: a visibility of 1, the sky lights closed rooms (manual 15 \"Scene clipmap\")",
                        .cost_note = "manual 15 \"Scene clipmap\": GPU 6.25 MiB low, 54.00 MiB high; worst frame walking 0.75 ms low, 1.42 ms medium, 1.39 ms high", .under_floor = "off",
                        .group = "Light", .label = "Light grid", .description = "A finer grid around the camera keeps more detail in shade and reflected light when dynamic lighting is on.");
JAGE_RENDER_FEATURE_KEY(.key = "exposure.auto", .setting = "auto_exposure", .binding = "RenderSettings::auto_exposure over a camera in Auto", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .status = OffStatus::Broken,
                        .off_image = "no exposure pass runs and an Auto camera keeps its own EV100: a dark room stays dark",
                        .evidence = "renderer.exposuregpu auto_exposure_off_records_no_pass_and_a_dark_room_stays_dark",
                        .cost_note = "manual 15 \"Exposure acceptance scenes\": the three passes 0.040 ms desktop, 0.024 ms low at 1920 x 1080, 0 off", .debug = true,
                        .group = "Post", .label = "Automatic exposure", .description = "The camera adapts to brightness as you walk between shade and sunlight.");
JAGE_RENDER_FEATURE_KEY(.key = "exposure.metering", .setting = "exposure_metering", .binding = "RenderSettings::exposure_metering: compute histogram or fragment log-luminance mean", .states = "histogram|mean", .off = "mean",
                        .cost = CostClass::PerPixel, .depends = "exposure.auto", .capabilities = "compute_buffers", .status = OffStatus::Coherent,
                        .off_image = "log-luminance fragment downsample to one texel without percentile clipping",
                        .evidence = "renderer.floor floor_mean_exposure_converges_without_compute", .cost_note = "none measured",
                        .group = "Post", .label = "Light metering", .description = "A histogram can keep a few bright pixels from darkening the entire view.");
JAGE_RENDER_FEATURE_KEY(.key = "exposure.metering_stride", .setting = "exposure_metering_stride", .binding = "RenderSettings::exposure_metering_stride", .states = "16..1", .off = "4",
                        .cost = CostClass::PerPixel, .depends = "exposure.auto", .status = OffStatus::Coherent,
                        .off_image = "the tier floor 4: every fourth pixel along x and y metered, the low profile's exposure",
                        .evidence = "renderer.exposure the_histogram_window_meters_its_percentiles_and_adaptation_follows_its_time_constants; manual 15 \"Exposure acceptance scenes\" (the low profile at stride 4)",
                        .cost_note = "manual 15 \"Exposure acceptance scenes\": the histogram 0.033 ms at stride 2, 0.015 ms at 4 at 1920 x 1080",
                        .under_floor = "5|6|7|8|9|10|11|12|13|14|15|16",
                        .group = "Post", .label = "Metering step", .description = "A smaller step samples more of the picture when choosing exposure.", .range = "1 to 16 pixels");
JAGE_RENDER_FEATURE_KEY(.key = "display.output", .setting = "output_mode", .binding = "RenderSettings::output_mode at swapchain creation", .states = "sdr|hdr10|scrgb",
                        .cost = CostClass::PerPixel, .cost_note = "one final display pass for HDR",
                        .group = "Post", .label = "Display output", .description = "An HDR display can show brighter highlights when the output matches it.");
JAGE_RENDER_FEATURE_KEY(.key = "display.paper_white", .setting = "paper_white", .binding = "RenderSettings::paper_white in nits", .states = "80..500",
                        .cost = CostClass::PerPixel, .cost_note = "scale in the final display pass",
                        .group = "Post", .label = "Paper white", .description = "This brightness sets how white surfaces look beside bright HDR highlights.", .range = "80 to 500 nits");
JAGE_RENDER_FEATURE_KEY(.key = "post.display_transform", .setting = "display_transform", .binding = "RenderSettings::display_transform, under a volume's Tonemapping.mode", .states = "none|neutral|aces|filmic|agx",
                        .cost = CostClass::PerPixel, .depends = "post.enabled", .cost_note = "none measured: one curve inside the grading LUT",
                        .group = "Post", .label = "Tone mapping", .description = "The curve determines how bright highlights roll into white.");
JAGE_RENDER_FEATURE_KEY(.key = "shaders.time_period", .setting = "shader_time_period", .binding = "RenderSettings::shader_time_period: the seconds _Time wraps at", .states = "seconds",
                        .cost_note = "none measured: a constant of the camera block",
                        .group = "Limits", .label = "Animation loop length", .description = "This interval in seconds sets when repeating material animations wrap around.", .range = "more than 0 seconds");
JAGE_RENDER_FEATURE_KEY(.key = "scene.forward_targets", .setting = "forward_targets", .binding = "RenderSettings::forward_targets: the velocity and linear depth targets forced for a cost measurement",
                        .states = "auto|depth|motion", .cost = CostClass::Memory, .cost_note = "none measured: a cost-measurement switch (manual 15 \"Depth\")",
                        .group = "Limits", .label = "Surface buffers", .description = "Motion data helps effects follow moving objects more accurately.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.forward_split", .setting = "forward_split", .binding = "RenderSettings::forward_split: the split forward pass forced for a cost measurement",
                        .states = "auto|always", .cost = CostClass::PerPixel, .cost_note = "none measured: a cost-measurement switch (manual 15 \"Depth\")",
                        .group = "Limits", .label = "Separate surface passes", .description = "Bright and dark surfaces keep the same colours when drawn separately.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.linear_depth_resolve", .setting = "linear_depth_resolve", .binding = "RenderSettings::linear_depth_resolve: multisampled linear depth resolve (nearest, farthest or sample 0)",
                        .states = "nearest|farthest|sample0", .cost = CostClass::PerPixel, .cost_note = "none measured: one fullscreen resolve pass when MSAA is on and a pass reads linear depth (manual 15 \"Depth\")",
                        .group = "Edges", .label = "Depth at edges", .description = "The chosen depth sample affects where soft surfaces meet solid edges.");
JAGE_RENDER_FEATURE_KEY(.key = "scene.metal_quad_guard", .setting = "metal_quad_guard", .binding = "RenderSettings::metal_quad_guard: Metal per-triangle quad guard for reference, test, compare and replay runs",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "Metal shares 2x2 quads across indexed triangle edges; reference and test runs turn it on",
                        .evidence = "renderer.shadergraphrender opaque_graph_derivatives_match_between_indexed_and_unindexed_meshes",
                        .cost_note = "manual 15 \"Opaque graph stages without a discard\": +1.0% to +5.1% forward GPU p50 on dense meshes on Mac mini M5 Pro",
                        .group = "Edges", .label = "Edge protection", .description = "Extra coverage along edges helps prevent small gaps in shading.");
JAGE_RENDER_FEATURE_KEY(.key = "sky.night", .setting = "sky_night", .binding = "RenderSettings::sky_night: the physical sky's stars, Milky Way and airglow", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .status = OffStatus::Coherent, .off_image = "no star, Milky Way or airglow; the moon and its light stay",
                        .evidence = "weather.render.night_stars the_stars_are_the_catalogues_through_the_air_and_never_through_clouds_or_ground", .cost_note = "none measured (manual 38 \"The night sky\")",
                        .off_changes_sky = true,
                        .group = "Light", .label = "Night sky", .description = "Stars and the bright band of the galaxy appear after dark.");
JAGE_RENDER_FEATURE_KEY(.key = "sky.gpu_tables", .setting = "sky_gpu_tables", .binding = "RenderSettings::sky_gpu_tables: the sky-view tables on the GPU where the device writes RGBA32F", .states = "false|true",
                        .off = "false", .cost = CostClass::Cpu, .capabilities = "compute,storage_textures", .status = OffStatus::Coherent,
                        .off_image = "the CPU builds the sky-view table when its key changes: the same sky within 0.06 percent at the worst texel",
                        .evidence = "weather.render.gpu_tables the_gpu_table_is_the_cpus_for_the_same_inputs", .cost_note = "none measured (manual 38 \"The table's cadence\")",
                        .group = "Light", .label = "Sky colour tables", .description = "Sky colours can follow the moving sun more smoothly.");
JAGE_RENDER_FEATURE_KEY(.key = "sky.table_prefetch", .setting = "sky_table_prefetch", .binding = "RenderSettings::sky_table_prefetch: a transition's next stairs' tables built on a worker ahead", .states = "false|true",
                        .off = "false", .cost = CostClass::Cpu, .status = OffStatus::Same, .off_image = "the same sky; a stair's tables build in the frame that reaches it",
                        .evidence = "weather.render.gpu_tables a_transition_finds_its_stairs_built_ahead", .cost_note = "manual 38 \"The table's cadence\": a stair's tables about 100 ms on one worker",
                        .group = "Light", .label = "Prepare sky changes", .description = "Preparing the next sky early helps the light change smoothly through dusk.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.enabled", .subsystem = "terrain", .setting = "terrain", .binding = "RenderSettings::terrain", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .status = OffStatus::Broken, .off_image = "the terrain draws nothing and costs nothing: the world shows without its ground",
                        .evidence = "terrain.render.off off_draws_nothing_lod_off_draws_the_coarsest_nodes_and_shadows_off_casts_none", .cost_note = "none measured (manual 15 \"Terrain\")", .debug = true,
                        .group = "Limits", .label = "Ground", .description = "The landscape appears beneath the scene.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.lod", .subsystem = "terrain", .setting = "terrain_lod", .binding = "RenderSettings::terrain_lod", .states = "false|true", .off = "false",
                        .cost = CostClass::PerInstance, .depends = "terrain.enabled", .status = OffStatus::Coherent,
                        .off_image = "every chunk draws its coarsest node whole, unmorphed: a coarser ground near the camera, no border to crack",
                        .evidence = "terrain.render.off off_draws_nothing_lod_off_draws_the_coarsest_nodes_and_shadows_off_casts_none", .cost_note = "none measured (manual 15 \"Terrain\")",
                        .group = "Limits", .label = "Distant ground detail", .description = "Distant ground can use a simpler shape.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.shadows", .subsystem = "terrain", .setting = "terrain_shadows", .binding = "RenderSettings::terrain_shadows", .states = "false|true", .off = "false",
                        .cost = CostClass::PerInstance, .depends = "terrain.enabled,shadows.enabled", .status = OffStatus::Broken,
                        .off_image = "the terrain receives shadows and casts none: a ridge leaves the valley behind it in the sun",
                        .evidence = "terrain.render.off off_draws_nothing_lod_off_draws_the_coarsest_nodes_and_shadows_off_casts_none", .cost_note = "none measured (manual 15 \"Terrain\")", .debug = true,
                        .group = "Shadows", .label = "Ground shadows", .description = "Hills and ridges cast shadows across the landscape.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.lod_distance", .subsystem = "terrain", .setting = "terrain_lod_distance", .binding = "RenderSettings::terrain_lod_distance: metres level 0 reaches, level L twice L - 1",
                        .states = "8..65536 metres", .cost = CostClass::PerInstance, .depends = "terrain.lod", .cost_note = "none measured (manual 15 \"Terrain\")",
                        .group = "Limits", .label = "Ground detail distance", .description = "Keep the detailed ground shape out to at least this distance.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.layers", .subsystem = "terrain", .setting = "terrain_layers", .binding = "RenderSettings::terrain_layers", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .depends = "terrain.enabled", .status = OffStatus::Coherent,
                        .off_image = "the colour map near too (the material's one colour without one): no surface or layer read, the heights' normals lit",
                        .evidence = "terrain.render.material_off layers_off_show_the_colour_map_and_normal_maps_off_light_the_heights_normals", .cost_note = "none measured (manual 42 \"Layers\")",
                        .group = "Limits", .label = "Ground layers", .description = "Painted layers give paths and slopes their distinct colours.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.normal_maps", .subsystem = "terrain", .setting = "terrain_normal_maps", .binding = "RenderSettings::terrain_normal_maps", .states = "false|true", .off = "false",
                        .cost = CostClass::PerPixel, .depends = "terrain.layers", .status = OffStatus::Coherent, .off_image = "the heights' normals: no normal array read, flatter close-up relief",
                        .evidence = "terrain.render.material_off layers_off_show_the_colour_map_and_normal_maps_off_light_the_heights_normals", .cost_note = "none measured (manual 42 \"Layers\")",
                        .group = "Limits", .label = "Ground bumps", .description = "Light picks out fine bumps in the ground.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.mask_maps", .subsystem = "terrain", .setting = "terrain_mask_maps", .binding = "RenderSettings::terrain_mask_maps into TerrainMaterial::mask_maps when a terrain is created",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "terrain.layers", .status = OffStatus::Coherent,
                        .off_image = "the layers' own metallic and smoothness, no layer occlusion, the bilinear blend: soft seams where the height blend set stones above sand",
                        .evidence = "terrain.render.height_blend", .cost_note = "manual 42 \"Measured: mask maps\"",
                        .group = "Limits", .label = "Ground material masks", .description = "Painted patches can vary in shine and surface detail.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.stochastic", .subsystem = "terrain", .setting = "terrain_stochastic",
                        .binding = "RenderSettings::terrain_stochastic per frame (selects the plain or stochastic terrain material pair); TerrainMaterial::stochastic_sampling omits the stochastic variant at creation",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "terrain.layers", .status = OffStatus::Coherent,
                        .off_image = "plain layer tiling, identical bit for bit to a table without stochastic sampling",
                        .evidence = "terrain.render.material_off", .cost_note = "manual 15 \"Stochastic sampling\", manual 42 \"Material\"",
                        .group = "Limits", .label = "Break up ground patterns", .description = "Varying texture placement makes repeated tiles harder to spot.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.relief", .subsystem = "terrain", .setting = "terrain_relief", .binding = "RenderSettings::terrain_relief per frame; a terrain without a layer depth and without a ground patch has none",
                        .states = "false|true", .off = "false", .cost = CostClass::PerPixel, .depends = "terrain.layers,terrain.lod", .status = OffStatus::Coherent,
                        .off_image = "the layers lie flat on the terrain's own heights and the ground patches lie flat on them: the picture of a table without depths",
                        .evidence = "terrain.render.relief", .cost_note = "manual 42 \"Relief\"",
                        .group = "Limits", .label = "Ground relief", .description = "Stones and grooves appear to rise above the painted ground.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.relief_distance", .subsystem = "terrain", .setting = "terrain_relief_distance", .binding = "RenderSettings::terrain_relief_distance: metres where the relief has faded into the flat ground",
                        .states = "4..48 metres", .cost = CostClass::PerPixel, .depends = "terrain.relief", .cost_note = "manual 42 \"Relief\"",
                        .group = "Limits", .label = "Relief distance", .description = "A longer reach keeps raised detail visible farther away.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.relief_detail", .subsystem = "terrain", .setting = "terrain_relief_detail", .binding = "RenderSettings::terrain_relief_detail: steps a pixel takes through the ground's finer heights near the camera, half of them towards the sun; 1: no step, the layers join by their heights",
                        .states = "0..16 steps", .off = "0", .cost = CostClass::PerPixel, .depends = "terrain.layers,terrain.lod", .status = OffStatus::Coherent,
                        .off_image = "stones and cracks smaller than the relief's points are flat images of their normal maps", .evidence = "terrain.render.relief", .cost_note = "manual 42 \"Relief\"",
                        .group = "Limits", .label = "Relief samples", .description = "Extra steps refine the edges of raised ground detail.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.relief_step", .subsystem = "terrain", .setting = "terrain_relief_step", .binding = "RenderSettings::terrain_relief_step: metres between the relief's points at the camera",
                        .states = "0.008..0.25 metres", .cost = CostClass::PerInstance, .depends = "terrain.relief", .cost_note = "manual 42 \"Relief\"",
                        .group = "Limits", .label = "Relief spacing", .description = "Shorter steps pick up narrower ridges and grooves.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.colour_distance", .subsystem = "terrain", .setting = "terrain_colour_distance", .binding = "RenderSettings::terrain_colour_distance: metres where the colour map has replaced the layers",
                        .states = "16..1000000 metres", .cost = CostClass::PerPixel, .depends = "terrain.layers", .cost_note = "none measured (manual 42 \"Layers\")",
                        .group = "Limits", .label = "Ground colour distance", .description = "Detailed terrain colours remain visible farther from the camera.");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.layer_size", .subsystem = "terrain", .setting = "terrain_layer_size", .binding = "RenderSettings::terrain_layer_size into TerrainMaterial::layer_size when a terrain is created",
                        .states = "0 (the layers' own)..4096", .apply = ApplyClass::Resource, .cost = CostClass::Memory, .depends = "terrain.layers",
                        .cost_note = "manual 42: 219 layers of a large-world game 86 135 328 bytes at 384 texels, 2 701 584 at 96",
                        .apply_note = "the layer arrays are made when a terrain is created and kept for its life: a terrain created after the change takes the value",
                        .group = "Sharpness and scale", .label = "Ground texture size", .description = "Smaller layers soften the ground texture near the camera.", .range = "0 to 4096 pixels, 0 keeps the original size");
JAGE_RENDER_FEATURE_KEY(.key = "terrain.sample", .subsystem = "terrain", .setting = "terrain_sample", .binding = "RenderSettings::terrain_sample",
                        .states = "off|colour|full", .off = "off", .cost = CostClass::PerPixel, .depends = "terrain.enabled", .status = OffStatus::Coherent,
                        .off_image = "a mesh graph that samples the terrain reads no terrain: Terrain 0, its own surface down to the ground",
                        .evidence = "terrain.render.sample_at", .cost_note = "manual 42: Mac mini desktop 1080p full 0.254 ns/sample (0.20x terrain), colour 0.106, reach 0.071; deck 1280x800 colour 0.170, reach 0.199, full 0.408; block 2 496 B (0.34 to 0.38 us CPU)",
                        .group = "Limits", .label = "Ground sampling", .description = "Objects touching the ground can pick up its colour and surface detail.");
JAGE_RENDER_FEATURE_KEY(.key = "decals.enabled", .binding = "the Decal renderer feature", .states = "absent|inactive|present", .off = "absent", .sw = SwitchKind::FeatureList,
                        .cost = CostClass::PerPixel, .status = OffStatus::Coherent, .off_image = "no decals; the rest of the image is unchanged",
                        .evidence = "renderer.decalsgpu the_feature_without_decals_leaves_the_test_scene_byte_identical", .cost_note = "manual 15 \"Decal cost\"",
                        .state = &decals_state, .feature_type = "Decal");
JAGE_RENDER_FEATURE_KEY(.key = "decals.technique", .binding = "the Decal feature's technique", .states = "ScreenSpace|DBuffer|Automatic", .off = "ScreenSpace",
                        .sw = SwitchKind::FeatureList, .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .depends = "decals.enabled", .status = OffStatus::Coherent,
                        .off_image = "screen space decals shade a full decal as the dbuffer does",
                        .evidence = "renderer.decalsgpu both_techniques_shade_a_full_decal_alike_and_the_low_profile_takes_both", .cost_note = "manual 15 \"Decal cost\"",
                        .state = &decal_technique_state, .feature_type = "Decal", .feature_setting = "technique",
                        .group = "Post", .label = "Decal lighting", .description = "The projection method changes how paint and marks pick up surface lighting.");
JAGE_RENDER_FEATURE_KEY(.key = "quality.low_forms", .setting = "low_forms", .binding = "RenderSettings::low_forms, set by the low tier's preset and by a low shader profile; terrain LOD distance defaults to 48 m unless explicitly set",
                        .states = "true|false", .off = "true", .apply = ApplyClass::Variant, .cost = CostClass::PerPixel, .status = OffStatus::Coherent,
                        .off_image = "the low tier's automatic forms: SH per vertex, screen-space decals, water and weather Low where Auto, built-in sprites without the soft fade, terrain LOD distance 48 m unless set",
                        .evidence = "renderer.quality low_forms_take_the_low_terrain_lod_without_overriding_an_explicit_distance", .cost_note = "manual 15 \"Low forms on a small integrated Radeon\"",
                        .off_changes_sky = true,
                        .group = "Limits", .label = "Simpler effects", .description = "Simpler versions of effects save work but can lose detail in motion.");

}  // namespace jage::renderer
