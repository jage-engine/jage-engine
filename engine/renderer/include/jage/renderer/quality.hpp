#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/renderer.hpp"

// The render feature registry and change-driven resolver (manual 15, "Quality").
namespace jage::renderer {

// Where a key's state lives today.
enum class SwitchKind : std::uint8_t { Settings, FeatureList, Component, Budget, Process, Host, None };
// When a change takes effect: next frame, once its shader variant exists, once its resource exists, at the next bake, at start, at restart.
enum class ApplyClass : std::uint8_t { Frame, Variant, Resource, Bake, Start, Restart, None };
enum class CostClass : std::uint8_t { PerPixel, PerLight, PerInstance, Fixed, Memory, Cpu, None };
// Same: the off-state draws the same image (a performance mechanism); NotApplicable: a parameter without an off-state.
enum class OffStatus : std::uint8_t { Coherent, Broken, Undefined, Same, NotApplicable };
// The layer a resolved state comes from (manual 15, "Resolution order": Default, Tier, Family, Project, ProjectTier, Profile, ProfileTier, Game, Player, CommandLine, Capability and Platform).
enum class QualitySource : std::uint8_t { Default, Family, Project, EngineProfile, Profile, CommandLine, Platform, Host, Component, Process, Subsystem, Tier, ProjectTier, ProfileTier, Game, Player, Capability };

struct QualityResolution;
struct QualityState {
    std::string state;
    QualitySource source = QualitySource::Default;
    std::string reason;
};
struct QualityRequest {
    const core::json::Value* project_settings = nullptr;  // project.json "settings"; nullptr: an empty project
    const core::json::Value* profile_settings = nullptr;  // the profile's "settings"
    std::string_view profile, family, tier, platform;     // jage play's --profile, --platform-family, --tier (the quality tier); platform empty: no platform rule
    const core::json::Value* game_keys = nullptr;     // the game's keys (Quality.Set from code), over the profile tier
    const core::json::Value* player_keys = nullptr;   // the player's saved choices (graphics.json), skipped on a locked key
    const core::json::Value* command_keys = nullptr;  // --set key=value, over the player's
    const core::json::Value* command_renderer = nullptr;  // --render-setting: renderer keys of the command line, before the gate
    std::span<const std::string> locked_keys;
    const rhi::Capabilities* capabilities = nullptr;  // the capability gate, last; nullptr: no device
};
// Fills a key's state from the request and the resolved renderer object; Settings keys arrive prefilled.
using QualityStateFn = void (*)(const QualityRequest& request, const QualityResolution& resolved, QualityState& state);

struct RenderFeatureKey {
    std::string_view key;                  // "shadows.enabled"
    std::string_view subsystem = "renderer";
    std::string_view setting = {};         // the project.json renderer key it maps to 1:1; empty outside RenderSettings' JSON
    std::string_view binding = {};         // where the switch is read: "RenderSettings::shadows", "Weather.cloud_tier"
    std::string_view states = {};          // cheapest first, separated by '|'
    std::string_view off = {};             // the off-state: one of `states`, or "key=state" for a substitute
    SwitchKind sw = SwitchKind::Settings;
    ApplyClass apply = ApplyClass::Frame;
    CostClass cost = CostClass::None;
    std::string_view depends = {};         // keys that must be on, separated by ','
    std::string_view capabilities = {};    // rhi::Capabilities fields or platform needs, separated by ','
    OffStatus status = OffStatus::NotApplicable;
    std::string_view off_image = {};       // one sentence: the image in the off-state, or why there is none
    std::string_view evidence = {};        // the test or manual section that shows it
    std::string_view cost_note = {};       // the measured cost the manual states, or "none measured"
    QualityStateFn state = nullptr;
    std::string_view wrong_rule = {};      // the state follows the wrong axis today (a shader profile, a profile name): one sentence
    std::string_view feature_type = {};      // feature-list keys: the renderer feature's type
    std::string_view feature_setting = {};   // feature-list keys: the feature's setting the off-state sets; empty: off removes the feature
    bool (*set_off)(ecs::World& world, const RenderSettings& settings) = nullptr;  // component keys: the world's components to the off-state; false when none changes
    bool off_changes_sky = false;  // the off-state draws another sky: the mean band squared and no missing-light rule (manual 15, "Quality matrix")
    bool debug = false;            // a debug key: no tier picks its off-state, a coherent key stands in for it, so its broken off-state is no gap
    std::string_view under_floor = {};  // states under the tier floor, separated by '|', or "<" for every number under `off`: debug states no tier block may pick
    std::string_view apply_note = {};   // a bake, start or restart key: why a running game cannot switch it
    std::string_view group = {}, label = {}, description = {};  // Project Settings and Quality.Features
    std::string_view range = {};  // units and limits where states alone does not say them
};

// The rules JAGE_RENDER_FEATURE_KEY checks at compile time.
[[nodiscard]] constexpr bool render_feature_key_valid(const RenderFeatureKey& k) noexcept {
    if (k.key.empty() || k.key.find('.') == std::string_view::npos || k.subsystem.empty() || k.binding.empty() || k.cost_note.empty()) return false;
    if (k.sw == SwitchKind::Settings && k.setting.empty()) return false;
    if (k.sw != SwitchKind::Settings && k.sw != SwitchKind::None && k.state == nullptr) return false;
    if (k.sw != SwitchKind::None && k.states.empty()) return false;
    if (k.status != OffStatus::NotApplicable && (k.off_image.empty() || k.evidence.empty() || (k.sw != SwitchKind::None && k.off.empty()))) return false;
    return k.sw != SwitchKind::None || k.status == OffStatus::Undefined;
}
// No run-time switch, an off-state that is broken or undefined, or a state that follows the wrong rule.
[[nodiscard]] constexpr bool render_feature_key_gap(const RenderFeatureKey& k) noexcept {
    return k.sw == SwitchKind::None || (k.status == OffStatus::Broken && !k.debug) || k.status == OffStatus::Undefined || !k.wrong_rule.empty();
}
[[nodiscard]] std::string_view render_feature_key_gap_kind(const RenderFeatureKey& k) noexcept;
// A state under the key's tier floor: a debug key's off-state, or one of `under_floor` (manual 15, "Tier floors").
[[nodiscard]] bool render_feature_state_under_floor(const RenderFeatureKey& k, std::string_view state) noexcept;
[[nodiscard]] std::string_view render_feature_key_gap_reason(const RenderFeatureKey& k) noexcept;

// A static node of the registry's list: a pointer write at start, no heap.
struct RenderFeatureKeyRegistration {
    RenderFeatureKeyRegistration(const RenderFeatureKey& k) noexcept;
    const RenderFeatureKey* key;
    RenderFeatureKeyRegistration* next;
};
[[nodiscard]] std::span<const RenderFeatureKey> render_feature_keys() noexcept;  // sorted by key, made on the first call
// Both lookups also take a former name and answer the key it is now (manual 15, "Shadow levels").
[[nodiscard]] const RenderFeatureKey* find_render_feature_key(std::string_view key) noexcept;
[[nodiscard]] const RenderFeatureKey* render_feature_key_of_setting(std::string_view setting) noexcept;
// The issue for a former registry name: renamed (its value kept) or gone; empty for any other name.
[[nodiscard]] std::string former_render_feature_key_issue(std::string_view key);

struct ResolvedFeature {
    const RenderFeatureKey* key = nullptr;
    QualityState state;
    std::string active_state;
    bool restart_required = false;
};
struct QualityResolution {
    std::string tier;                                       // the quality tier the request resolves to
    bool low_base = false;
    QualitySource tier_source = QualitySource::Default;     // where it comes from: the request, the profile, the family, the profile name, the project
    RenderSettings settings;
    core::json::Value keys = core::json::Value(core::json::Object{});
    core::json::Value feature_defaults;
    core::json::Value renderer;  // the authored renderer object with resolved key overrides
    std::vector<std::pair<std::string, QualitySource>> sources;  // the layers of renderer fields and registry keys
    std::vector<ResolvedFeature> features;  // registry order
    std::vector<std::string> issues;
    std::vector<std::pair<std::string, std::string>> lacking;  // a key the capability gate turned off, and the capabilities the device lacks
    std::vector<std::pair<std::string, std::string>> uncompiled;  // a key the shader profile compiles no code for, turned off, and that profile
    std::string temporal_fallback_reason;
};
// The tier, its preset, then project, project tier, profile, profile tier, game, unlocked player keys, command line, capability gate and
// platform rule (manual 15, "Resolution order"); runs on request, never per frame.
[[nodiscard]] bool quality_value(std::string_view key, std::string_view text, core::json::Value& out, std::string& error);
[[nodiscard]] bool validate_quality_value(std::string_view key, const core::json::Value& value, std::string& error);
void apply_quality_value(QualityResolution& resolved, const RenderFeatureKey& key, const core::json::Value& value, QualitySource source);
// A key RenderSettings holds and the renderer object does not name, nullptr for what nobody asked; false for every other key.
bool apply_unnamed_value(RenderSettings& settings, std::string_view key, const core::json::Value* value);
[[nodiscard]] QualityResolution resolve_quality(const QualityRequest& request);
[[nodiscard]] QualitySource renderer_key_source(const QualityResolution& r, std::string_view setting) noexcept;
[[nodiscard]] std::string quality_source_reason(QualitySource source, const QualityRequest& request);
// A setting that is on but acts only through a renderer feature the project does not list (manual 15, "A setting without its feature").
struct UnlistedFeature {
    const RenderFeatureKey* setting = nullptr;
    std::string state;
    std::string_view type;  // the feature type the list lacks
    bool chosen = false;    // somebody set the value; else the tier's preset or the default did
    std::string list;       // the list that counts: feature_list_path
};
inline constexpr std::string_view kProjectFeatureList = "settings.renderer.features";
// The list a run takes its renderer features from: the project's own, or that of its tier, its profile or the command line, which replaces it whole.
[[nodiscard]] std::string feature_list_path(const QualityResolution& r);
[[nodiscard]] std::vector<UnlistedFeature> settings_without_feature(const QualityResolution& r);
[[nodiscard]] std::string_view unlisted_setting_name(const UnlistedFeature& u) noexcept;  // the project.json key, else the registry key
[[nodiscard]] std::string unlisted_feature_text(const UnlistedFeature& u);

[[nodiscard]] std::string_view switch_kind_name(SwitchKind k) noexcept;
[[nodiscard]] std::string_view apply_class_name(ApplyClass a) noexcept;
[[nodiscard]] std::string_view cost_class_name(CostClass c) noexcept;
[[nodiscard]] std::string_view off_status_name(OffStatus s) noexcept;
[[nodiscard]] std::string_view quality_source_name(QualitySource s) noexcept;

// The quality matrix (manual 15, "Quality matrix"): a scene builds its world on a fresh renderer and calls visit once with it.
using QualitySceneVisit = std::function<bool(ecs::World& world, const RenderSettings& scene_settings)>;
// `tier` holds the variant's settings for what a scene bakes before it visits (impostor frames, proxy budgets).
struct QualityScene {
    std::string_view name;
    std::string_view subsystem;
    std::string_view summary;
    bool (*run)(Renderer& renderer, const RenderSettings& tier, const QualitySceneVisit& visit, std::string& error) = nullptr;
    std::string_view own_keys = {};  // renderer keys the scene's content sets over the tier's (the far scene's shadow distance), separated by ','
    std::string_view features = {};  // the renderer features the scene draws with, a JSON list, where the tier's object names none
};
struct QualitySceneRegistration {
    QualitySceneRegistration(const QualityScene& s) noexcept;
    QualityScene scene;
    QualitySceneRegistration* next;
};
[[nodiscard]] std::span<const QualityScene> quality_scenes() noexcept;  // sorted by name
[[nodiscard]] const QualityScene* find_quality_scene(std::string_view name) noexcept;

// The coherent-image checks of an off-state against the full image, on what the present pass shows (each channel clamped to 0..1).
inline constexpr std::uint32_t kCoherenceTilesX = 32, kCoherenceTilesY = 18;
struct CoherenceBounds {
    double black_rise_pp = 0.5;        // pixels under 1/1024 of the full image's mean luminance, percentage points
    double mean_low = 0.8, mean_high = 1.25;  // the off image's mean luminance over the full image's
    double clip_rise_pp = 0.5;         // pixels with a channel at 1 or more, percentage points
    double lit_tile = 0.02, keep = 0.55;  // a tile above 0.02 of the mean keeps 0.55 of its luminance
    double leak = 0.1;  // a tile at lit_tile of the mean or less stays under 0.1 of the mean
    double tile_black = 0.25;          // a tile's share of black pixels rises by at most this
    double brighten = 0.25, brighten_factor = 2;  // a tile rising by more than 0.25 of the mean to more than twice its luminance leaks
    bool removes_light = false;        // the key declares that its off-state removes light: no missing-light check
};
// A key whose off-state draws the same image: every bound at the noise of one frame.
[[nodiscard]] CoherenceBounds same_image_bounds() noexcept;
// The light fold's acceptance (the mean within 0.85 to 1.15) and post.effects' (no clipped pixel more).
[[nodiscard]] CoherenceBounds fold_bounds() noexcept;
[[nodiscard]] CoherenceBounds post_effects_bounds() noexcept;
// The ambient occlusion's off-state: an occluded crease takes its whole indirect light back, so a tile may more than double; the mean bounds hold.
[[nodiscard]] CoherenceBounds occlusion_bounds() noexcept;
// A key's bounds in the matrix, the calibration and --require-pass: its decision row's own where it has one.
[[nodiscard]] CoherenceBounds coherence_bounds_of(const RenderFeatureKey& key) noexcept;
// Each rule of check_coherence, one bit each in CoherenceCheck::failed.
enum CoherenceRule : std::uint32_t {
    kRuleNonfinite = 1u, kRuleFullImage = 2u, kRuleBlack = 4u, kRuleMean = 8u, kRuleClip = 16u, kRuleMissing = 32u, kRuleLeak = 64u, kRuleTileBlack = 128u, kRuleBrighten = 256u,
};
struct CoherenceCheck {
    bool pass = false;
    std::uint32_t failed = 0;  // CoherenceRule bits
    std::size_t nonfinite = 0, nonfinite_full = 0, clipped_full = 0, clipped_off = 0;
    double mean_ratio = 1, black_rise_pp = 0, clip_rise_pp = 0, worst_kept = 1, worst_leak = 0, worst_tile_black = 0, worst_bright = 0;
    std::size_t lit_tiles = 0, missing_tiles = 0, dark_tiles = 0, leak_tiles = 0, black_tiles = 0, bright_tiles = 0;
    std::string why;
};
// Linear RGBA float images of the same size, rows top down.
[[nodiscard]] CoherenceCheck check_coherence(std::span<const float> full, std::span<const float> off, std::uint32_t width, std::uint32_t height, const CoherenceBounds& bounds);
[[nodiscard]] int quality_matrix_command(std::span<const std::string_view> args);
[[nodiscard]] int quality_change_command(std::span<const std::string_view> args);
[[nodiscard]] int shadow_command(std::span<const std::string_view> args);

// jage shadow cache (manual 15, "Sun shadow cache: debug view, CLI and MCP"): the sun cache of a quality scene still, with a crate moving or with the camera walking.
[[nodiscard]] int shadow_cache_command(std::span<const std::string_view> args);
enum class SunCacheMotion : std::uint8_t { Still, Crate, Walk };
struct SunCacheMover {
    ecs::Entity camera, crate;
    schema::Vec3 camera_at{}, crate_at{}, walk{};  // the starts, and the camera's step a frame: 1.4 m/s at 60 Hz along its view, level
};
// The scene's frame camera and its crate: the shadow-casting mesh renderer of at most 4 m a side nearest in front of the camera.
[[nodiscard]] bool sun_cache_mover(ecs::World& world, SunCacheMover& out);
// Frame k: the crate 2 mm further along x a frame (back to its start every 50 frames), the camera k steps along its walk.
void sun_cache_move(ecs::World& world, const SunCacheMover& mover, SunCacheMotion motion, std::uint32_t k);
// A quality scene's settings at a tier as `jage shadow` draws them: the tier's keys over the engine defaults, the scene's own keys from `base`.
[[nodiscard]] bool sun_cache_settings(Renderer& renderer, const QualityScene& scene, std::string_view tier, const RenderSettings& base, RenderSettings& out, std::string& error);

// The loader and its replay thread use the same snapshot, even if play changes the tier.
struct ReplaySettings {
    ReflectionsTier reflections = ReflectionsTier::Off;
    bool transparent = false;
    [[nodiscard]] std::vector<std::uint8_t> pipelines(std::span<const std::uint8_t> built, std::span<const std::uint8_t> last = {}) const;
};

// A tier or key change in a running game (manual 15, "Changing the tier without a restart"): the target warms up in a hidden
// frame after the frame it was asked in, and the frame after that renders with it, so no pipeline is built on the frame path.
struct QualityChangeStats {
    std::uint32_t requests = 0, replaced = 0, held_for_loading = 0, warms = 0, commits = 0;
    std::uint64_t warm_objects = 0;  // shader objects and pipelines the hidden frames made on the main thread
    std::uint64_t replayed = 0;      // pipelines of the targets' lists made on a job before their hidden frames
    double warm_ms = 0;              // the last hidden frame's wall time
    std::uint32_t textures_rebound = 0, texture_waits = 0;  // chains rebound at another mip limit; frames a change waited for their levels
    std::uint32_t pipeline_waits = 0;  // frames a change waited for the worker to make the pipelines of what is on screen
};
inline constexpr std::uint32_t kTierTrimFrames = 8;  // after a commit, the frame heap drops what the new tier left unused this long

class QualityChange {
public:
    QualityChange() = default;
    QualityChange(const QualityChange&) = delete;
    QualityChange& operator=(const QualityChange&) = delete;
    ~QualityChange();
    void release();  // its job, graph and target, before the device goes

    // A resolved target, its settings whole and its renderer object as start-up applies it; a job makes the pipelines first, the last request wins.
    // `beside`: the renderer's worker makes what is on screen while that job runs, for a short list; without it the job goes first.
    void request(QualityResolution asked, std::string project_folder = {}, std::vector<std::uint8_t> pipeline_list = {}, bool beside = false);
    // Renderer keys over the running settings, features only when listed.
    void request(core::json::Value renderer_json, std::string project_folder = {}, std::vector<std::uint8_t> pipeline_list = {});
    // What the request draws with at the running frame's size, before the renderer's low forms and the caller's own fields.
    [[nodiscard]] RenderSettings asked_settings(const RenderSettings& current, std::vector<std::string>& issues) const;
    void cancel(Renderer* renderer = nullptr);  // cancels an uncommitted request, parks any replay and unstages texture mip limits
    // The settings this frame renders with: once the warmed target as the hidden frame resolved it, else `current` unchanged.
    [[nodiscard]] RenderSettings frame_settings(const RenderSettings& current);
    // The frame's own fields over a tier's settings (size, time, the caller's start-up and per-frame keys): the hidden frame's.
    using FrameOf = std::function<RenderSettings(const RenderSettings&)>;
    // After a frame, unless loading: the target's features and one hidden frame under it; `frame_open`: the caller's device frame
    // is open and the hidden frame ends it (`frame_ended()`); `graph`: the caller's idle frame graph, whose heap keeps the targets.
    bool after_frame(Renderer& renderer, ecs::World& world, const RenderSettings& current, bool loading, std::string& error, bool frame_open = false,
                     rendergraph::Graph* graph = nullptr, const FrameOf& frame_of = {});
    void set_blocking(bool wait) noexcept { blocking_ = wait; }  // fixed-step runs: the frame that starts the replay ends it, the one that needs the upscale pass makes it
    // Without a list of its passes made ahead: the hidden frame asks the worker for those it lacks, as a frame of play does, and they come after it.
    void set_passes_later(bool later) noexcept { passes_later_ = later; }
    [[nodiscard]] bool frame_ended() const noexcept { return frame_ended_; }  // the last after_frame ended the device frame
    [[nodiscard]] const std::vector<std::string>& issues() const noexcept { return issues_; }  // the target's keys start-up would report
    [[nodiscard]] bool pending() const noexcept { return state_ != State::Idle; }
    [[nodiscard]] bool replays() const noexcept;  // its list is on the job: what is made for later stands back
    [[nodiscard]] bool committed() const noexcept { return committed_; }  // this frame is the first under the target
    [[nodiscard]] const QualityChangeStats& stats() const noexcept { return stats_; }

private:
    enum class State : std::uint8_t { Idle, Requested, Replaying, Warmed } state_ = State::Idle;
    void park_replay();
    void reap_parked();
    void release_hidden_frame();
    RenderSettings target_;
    std::optional<RenderSettings> asked_;  // the target as the renderer's worker is asked for it
    std::vector<std::string> issues_;
    bool blocking_ = false, frame_ended_ = false, beside_ = false, passes_later_ = false;
    struct Parked { std::unique_ptr<jobs::Counter> done; std::shared_ptr<std::atomic<std::uint64_t>> made; };
    std::vector<Parked> parked_;  // superseded replays, cancelled, waited for only when they are done or at release
    rendergraph::Graph* warm_graph_ = nullptr;
    core::json::Value json_;
    std::string folder_;
    std::optional<RenderSettings> resolved_;  // a resolved target's settings; none: renderer keys over the running ones
    bool textures_staged_ = false;
    bool mip_staged_ = false;
    std::uint32_t committed_mip_limit_ = 0;
    bool committed_ = false;
    QualityChangeStats stats_;
    std::shared_ptr<const std::vector<std::uint8_t>> list_;
    std::shared_ptr<std::atomic<bool>> cancel_;
    std::shared_ptr<std::atomic<std::uint64_t>> replayed_;
    std::unique_ptr<jobs::Counter> replay_done_;
    rhi::Device* device_ = nullptr;
    std::unique_ptr<rendergraph::Graph> graph_;  // owned only when the caller provides no graph
    rhi::TextureHandle target_tex_;
    std::uint32_t target_w_ = 0, target_h_ = 0;
};

// A closed room without a reflection probe: a camera or local light every one of 26 rays from which meets a renderer's box within
// kRoomReach metres, that no probe box holds; its glossy surfaces reflect the sky. Reads the renderer's last frame.
inline constexpr double kRoomReach = 100;
inline constexpr double kRoomMeshMax = 40, kRoomMeshMin = 2;  // a mesh holding the point is its room when its sides lie between (metres)
// A renderer's mesh box in its own space, the inverse of its world matrix, and its sides in world metres.
struct RoomBox { Mat4 to_local; schema::Vec3 lo, hi, world_size; };
// Every one of the 26 unit rays from `at` meets a box within kRoomReach: a box holding `at` counts when it is room-sized, at its exit.
[[nodiscard]] bool closed_by_boxes(const schema::Vec3& at, std::span<const RoomBox> boxes);
struct ProbelessRoom {
    schema::Vec3 at;
    std::string what;  // "camera <entity>" or "light <entity>"
};
[[nodiscard]] std::vector<ProbelessRoom> probe_less_rooms(Renderer& renderer, const ecs::World& world);

[[nodiscard]] core::json::Value quality_report_json(const QualityResolution& r, const QualityRequest& request);
[[nodiscard]] std::string quality_report_text(const QualityResolution& r, const QualityRequest& request);
void quality_docs(std::string& out);

}  // namespace jage::renderer

// JAGE_QUALITY_SCENE("lamp-room", "renderer", "a closed room ...", &run[, "own,keys"]): a scene of `jage quality matrix`, by name.
#define JAGE_QUALITY_SCENE(name, subsystem, summary, ...)                                                         \
    static const ::jage::renderer::QualitySceneRegistration JAGE_RENDER_FEATURE_KEY_CONCAT(jage_quality_scene_, __LINE__){ \
        ::jage::renderer::QualityScene{name, subsystem, summary, __VA_ARGS__}}

#define JAGE_RENDER_FEATURE_KEY_CONCAT2(a, b) a##b
#define JAGE_RENDER_FEATURE_KEY_CONCAT(a, b) JAGE_RENDER_FEATURE_KEY_CONCAT2(a, b)
// JAGE_RENDER_FEATURE_KEY(.key = "decals.pool", .setting = "decal_pool", ...): one registered key, its descriptor checked at compile time.
#define JAGE_RENDER_FEATURE_KEY(...)                                                                                                          \
    static constexpr ::jage::renderer::RenderFeatureKey JAGE_RENDER_FEATURE_KEY_CONCAT(jage_rfk_desc_, __LINE__){__VA_ARGS__};            \
    static_assert(::jage::renderer::render_feature_key_valid(JAGE_RENDER_FEATURE_KEY_CONCAT(jage_rfk_desc_, __LINE__)), "render feature key"); \
    static const ::jage::renderer::RenderFeatureKeyRegistration JAGE_RENDER_FEATURE_KEY_CONCAT(jage_rfk_, __LINE__){                        \
        JAGE_RENDER_FEATURE_KEY_CONCAT(jage_rfk_desc_, __LINE__)}
