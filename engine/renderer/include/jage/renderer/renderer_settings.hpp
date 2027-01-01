#pragma once
#include <cstdint>
#include <optional>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::scene { class Document; struct LeftOutFiles; }

// The project's renderer description (URP's pipeline asset plus renderer data): the `renderer` object of project.json.
namespace jage::renderer {

using FeatureFactory = std::function<std::unique_ptr<RendererFeature>(const core::json::Value& desc, std::string_view project_folder, std::string& error)>;
void register_feature_type(std::string_view type, FeatureFactory factory);
[[nodiscard]] std::vector<std::string> feature_types();
// The name a listed feature type goes by today: a former name reads as its new one.
[[nodiscard]] std::string_view feature_type_name(std::string_view listed) noexcept;
// Whether an entry of the list names `type`, under either name, and whether it draws ("active" is not false).
[[nodiscard]] bool is_feature_entry(const core::json::Value& entry, std::string_view type) noexcept;
[[nodiscard]] bool feature_entry_active(const core::json::Value& entry) noexcept;
// The entry of a renderer object's feature list with this type: the first that draws, else the first; nullptr without one.
[[nodiscard]] const core::json::Value* listed_feature(const core::json::Value& renderer JAGE_LIFETIMEBOUND, std::string_view type) noexcept;
[[nodiscard]] std::unique_ptr<RendererFeature> make_feature(const core::json::Value& desc, std::string_view project_folder, std::string& error);

// The display transform's names in project.json and on the command line: none, neutral, aces, filmic, agx.
[[nodiscard]] bool parse_display_transform(std::string_view name, TonemappingMode& out) noexcept;
[[nodiscard]] std::string_view display_transform_name(TonemappingMode mode) noexcept;
[[nodiscard]] bool parse_shadow_level_ends(const core::json::Value& value, ShadowLevelEnds& ends);
[[nodiscard]] const core::json::Value* selected_quality_level(const core::json::Value& settings JAGE_LIFETIMEBOUND);
// Reads the known keys into `settings`; unknown keys are reported in `issues`, never ignored silently.
void render_settings_from_json(const core::json::Value& renderer, RenderSettings& settings, std::vector<std::string>& issues);
// The same four counters in RenderStats and the player's end report.
template<class Stats>
void append_occlusion_counts(core::json::Object& out, const Stats& stats) {
    const auto put = [&](const char* name, std::uint64_t count) { out.emplace_back(name, core::json::Value(static_cast<std::int64_t>(count))); };
    put("occlusion_tested", stats.occlusion_tested);
    put("occlusion_culled", stats.occlusion_culled);
    put("occlusion_tested_triangles", stats.occlusion_tested_triangles);
    put("occlusion_culled_triangles", stats.occlusion_culled_triangles);
}

template<class Stats>
[[nodiscard]] std::string occlusion_counts_text(const Stats& stats) {
    return "Occlusion: " + std::to_string(stats.occlusion_tested) + " entries tested, " + std::to_string(stats.occlusion_culled) +
           " hidden, " + std::to_string(stats.occlusion_tested_triangles) + " triangles tested, " + std::to_string(stats.occlusion_culled_triangles) + " hidden";
}

// A frame's instance store and cull counters as JSON (manual 15, "Instance store"): `jage hlod scene`, `viewport.culling`, Jage.Rendering.RendererDebug.Stats in C#.
[[nodiscard]] core::json::Value store_stats_json(const RenderStats& stats);
void append_triangle_stats(core::json::Object& out, const RenderStats& stats);
// The frame's occlusion counters (RenderStats::occlusion_*): the counts of a frame the GPU finished.
[[nodiscard]] core::json::Value occlusion_stats_json(const RenderStats& stats);
[[nodiscard]] core::json::Value portal_stats_json(const RenderStats& stats);  // the portal walk's counters (manual 15, "Cells and portals")
[[nodiscard]] core::json::Value render_settings_to_json(const RenderSettings& settings);
// The last frame's sun shadow levels (manual 15, "Shadow levels"): per directional light each level's centre, radius, texel, tile, atlas share and record,
// and the texel a point at a distance from the camera reads; `jage shadow levels` and the editor's viewport.shadow_levels.
[[nodiscard]] core::json::Value shadow_levels_json(const Renderer& renderer, double at = 0, double strut_mm = 0);
// Quality tiers (manual 15, "Quality tiers"): the engine's four presets over renderer keys; a project adds or overrides tiers.
inline constexpr std::string_view kQualityTiers[] = {"low", "deck", "medium", "high"};
// The engine's preset of a tier; empty for other names.
[[nodiscard]] core::json::Value quality_preset(std::string_view tier);
// The engine's default tier of a profile name and a family: low for mobile or low, deck for deck, else high.
[[nodiscard]] std::string_view engine_default_tier(std::string_view profile, std::string_view family) noexcept;
// Where a resolved tier comes from, highest first.
enum class TierSource : std::uint8_t { Request, Profile, Family, ProfileName, Project, Engine };
struct QualityTier {
    std::string name = "high";
    TierSource source = TierSource::Engine;
};
// The request (jage play --tier), the profile's quality.default, the family's tier, the profile name's, the project's quality.default, else high.
[[nodiscard]] QualityTier resolve_quality_tier(const core::json::Value& project_settings, const core::json::Value* profile_settings, std::string_view profile_name,
                                               std::string_view family, std::string_view requested = {});
// Whether the project's or the profile's quality.default names a tier: the presets' reflection keys hold only then (manual 15, "Quality tiers").
[[nodiscard]] bool names_quality_tier(const core::json::Value& project_settings, const core::json::Value* profile_settings);
// The tiers a profile offers, which the census plays: the profile's quality.tiers, else the engine's and then the project's own names.
[[nodiscard]] std::vector<std::string> quality_tier_names(const core::json::Value& project_settings, const core::json::Value* profile_settings);
// The quality blocks' errors: unknown members, tiers and bases.
[[nodiscard]] std::vector<std::string> quality_issues(const core::json::Value& project_settings, const core::json::Value* profile_settings);
// Keys of an older project file the renderer and tier blocks still read, each with the keys that replace it: warnings, not errors.
[[nodiscard]] std::vector<std::string> quality_notes(const core::json::Value& project_settings, const core::json::Value* profile_settings = nullptr);
// The renderer layers of a tier, lowest first: the engine preset, project.json renderer, the project's tier block, the profile's renderer, its tier keys.
enum class RendererLayer : std::uint8_t { Tier, Project, ProjectTier, Profile, ProfileTier };
struct RendererLayerKeys {
    RendererLayer layer = RendererLayer::Tier;
    core::json::Value keys;
};
[[nodiscard]] std::vector<RendererLayerKeys> renderer_layers(const core::json::Value& project_settings, const core::json::Value* profile_settings, std::string_view tier);
// The preset of a profile's engine default tier in a project that names none: without its reflection keys.
[[nodiscard]] core::json::Value renderer_profile_defaults(std::string_view profile);
// The preset of a family's engine default tier ("mobile": low) in a project that names none; an empty object for the others.
[[nodiscard]] core::json::Value renderer_family_defaults(std::string_view family);
// The `renderer` object of a profile at the resolved tier: the layers of renderer_layers merged in order.
[[nodiscard]] core::json::Value project_renderer_json(const core::json::Value& project_settings, const core::json::Value* profile_settings, std::string_view profile_name = {},
                                                      std::string_view family = {}, std::string_view tier = {});
// The tier preset's keys in force for a profile: each one neither the project's nor the profile's renderer object sets, in the preset's order.
[[nodiscard]] std::vector<std::pair<std::string, core::json::Value>> tier_defaults_applied(const core::json::Value& project_settings, const core::json::Value* profile_settings,
                                                                                         std::string_view tier);
// Settings only, keeping features owned by the view.
void apply_renderer_settings(Renderer& renderer, const core::json::Value& renderer_json, RenderSettings& settings, std::vector<std::string>& issues);
// Settings and features of a renderer object: replaces the renderer's features with the listed ones.
[[nodiscard]] bool apply_renderer_json(Renderer& renderer, const core::json::Value& renderer_json, std::string_view project_folder, RenderSettings& settings, std::vector<std::string>& issues);
// Scans project.json renderer.stencil, all material assets and shader graphs under project_folder/assets (streamed cells included),
// and the scenes and prefabs for a SpriteMask or a sprite with a mask interaction.
[[nodiscard]] bool project_uses_stencil(std::string_view project_folder, const core::json::Value* project_settings = nullptr);
// The same answer without the files a build leaves out.
[[nodiscard]] bool project_uses_stencil(std::string_view project_folder, const core::json::Value* project_settings, const scene::LeftOutFiles& left_out);
// The asks of project_uses_stencil that read a file; one whose files' sizes and times are unchanged reads none.
[[nodiscard]] std::uint64_t project_stencil_scans() noexcept;
// The files those scans read: a file whose size and time (and its graph's) are those of the last answer is not read again.
[[nodiscard]] std::uint64_t project_stencil_reads() noexcept;
// The last scan's answer for the folder, else nullopt with the scan started on background jobs, one at a time per folder (inline in a
// pool of one thread and without a pool); true as soon as a file that is through asks for stencil. `anew` lists the files again whatever the last scan said.
[[nodiscard]] std::optional<bool> project_uses_stencil_async(std::string_view project_folder, const core::json::Value* project_settings = nullptr, bool anew = false);
// Every scan job queued so far ends before its next file, without an answer: a quit or a project that closes waits for one file at most. None writes below the project once this returned.
void stop_stencil_scans() noexcept;
// A test's fault: while on, the scan jobs of project_uses_stencil_async wait before each file.
void hold_stencil_jobs(bool on) noexcept;
// The process's answers forgotten, as at a new process's start: the next ask takes <project>/cache/stencil-scan.json's per file.
void forget_project_stencil_scans() noexcept;
// A document with a SpriteMask or a SpriteRenderer whose mask interaction is not None (the editor turns stencil on for it).
[[nodiscard]] bool document_uses_sprite_masks(const scene::Document& doc);

struct FeatureRegistration { FeatureRegistration(std::string_view type, FeatureFactory f) { register_feature_type(type, std::move(f)); } };

}  // namespace jage::renderer

#define JAGE_RENDERER_FEATURE_CONCAT2(a, b) a##b
#define JAGE_RENDERER_FEATURE_CONCAT(a, b) JAGE_RENDERER_FEATURE_CONCAT2(a, b)
// JAGE_RENDERER_FEATURE("Outline", [](const jage::core::json::Value& d, std::string_view folder, std::string& e) { ... });
#define JAGE_RENDERER_FEATURE(type, factory) static const ::jage::renderer::FeatureRegistration JAGE_RENDERER_FEATURE_CONCAT(jage_renderer_feature_, __LINE__){type, factory}
