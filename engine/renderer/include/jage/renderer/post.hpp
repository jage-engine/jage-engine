#pragma once
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

// The post-processing volume stack (URP's volume system); profile assets are `volumes/<name>.volume.json`.
namespace jage::renderer {

struct VolumeProfileTag { static constexpr std::string_view name = "volume-profile"; };

struct Volume {
    bool global = true;
    float weight = 1;
    float priority = 0;
    float blend_distance = 0;                 // local volumes: metres outside the box over which the weight fades
    schema::Vec3 extents{5, 5, 5};            // local volumes: half size of the box in local space
    schema::AssetRef<VolumeProfileTag> profile{};
};

// A parameter overrides only when its volume says so (URP's overrideState); blending lerps by the volume's weight.
template <typename T> struct Param { T value{}; bool override = false; };

// Neutral: Khronos PBR Neutral; Filmic: Hable's curve with the Tonemapping parameters; AgX: JAGE's AgX form (manual 15, "Tonemapping")
enum class TonemappingMode : std::uint8_t { None, Neutral, ACES, Filmic, AgX };
enum class FilmGrainType : std::uint8_t { Thin1, Thin2, Medium1, Medium2, Medium3, Medium4, Medium5, Medium6, Large01, Large02, Custom };  // Custom: the profile's texture
enum class DepthOfFieldMode : std::uint8_t { Off, Gaussian, Bokeh };
enum class MotionBlurQuality : std::uint8_t { Low, Medium, High };
enum class MotionBlurMode : std::uint8_t { CameraOnly, CameraAndObjects };
enum class BloomDownscale : std::uint8_t { Half, Quarter };
enum class BloomFilter : std::uint8_t { Gaussian, Dual, Kawase };
enum class LensFlareResolution : std::uint8_t { Full = 1, Half = 2, Quarter = 4, Eighth = 8 };  // the divisor of the frame's size

// The Filmic parameters and defaults are Hable's ("Filmic Tonemapping Operators", 2010).
struct Tonemapping {
    Param<TonemappingMode> mode;
    Param<float> shoulder_strength{0.15f}, linear_strength{0.5f}, linear_angle{0.1f}, toe_strength{0.2f}, toe_numerator{0.02f}, toe_denominator{0.3f}, white_point{11.2f}, exposure_bias{2.0f};
};
// JAGE defaults match the starting values expected by migrated volume profiles.
// Textures take a project path ("textures/dirt.png") or an asset reference ("guid:<32 hex>").
struct Bloom { Param<std::string> dirt_texture; Param<float> threshold{0.9f}, intensity{0}, scatter{0.7f}, clamp{65472}, dirt_intensity{0}; Param<schema::Color> tint{{1, 1, 1, 1}}; Param<bool> high_quality_filtering{false}; Param<BloomFilter> filter{BloomFilter::Gaussian}; Param<BloomDownscale> downscale{BloomDownscale::Half}; Param<int> max_iterations{6}; };
struct ColorAdjustments { Param<float> post_exposure{0}, contrast{0}, hue_shift{0}, saturation{0}; Param<schema::Color> color_filter{{1, 1, 1, 1}}; };
struct Vignette { Param<schema::Color> color{{0, 0, 0, 1}}; Param<schema::Vec2> center{{0.5f, 0.5f}}; Param<float> intensity{0}, smoothness{0.2f}; Param<bool> rounded{false}; };
struct ChromaticAberration { Param<float> intensity{0}; };
struct FilmGrain { Param<FilmGrainType> type{FilmGrainType::Thin1}; Param<float> intensity{0}, response{0.8f}; Param<std::string> texture; };
struct LensDistortion { Param<float> intensity{0}, x_multiplier{1}, y_multiplier{1}, scale{1}; Param<schema::Vec2> center{{0.5f, 0.5f}}; };
struct WhiteBalance { Param<float> temperature{0}, tint{0}; };
struct ShadowsMidtonesHighlights { Param<schema::Vec4> shadows{{1, 1, 1, 0}}, midtones{{1, 1, 1, 0}}, highlights{{1, 1, 1, 0}}; Param<float> shadows_start{0}, shadows_end{0.3f}, highlights_start{0.55f}, highlights_end{1}; };
struct LiftGammaGain { Param<schema::Vec4> lift{{1, 1, 1, 0}}, gamma{{1, 1, 1, 0}}, gain{{1, 1, 1, 0}}; };
struct SplitToning { Param<schema::Color> shadows{{0.5f, 0.5f, 0.5f, 1}}, highlights{{0.5f, 0.5f, 0.5f, 1}}; Param<float> balance{0}; };
struct ChannelMixer { Param<float> red_out_red{100}, red_out_green{0}, red_out_blue{0}, green_out_red{0}, green_out_green{100}, green_out_blue{0}, blue_out_red{0}, blue_out_green{0}, blue_out_blue{100}; };
struct Curve { std::vector<CurveKey> keys; bool override = false; [[nodiscard]] float evaluate(float t) const noexcept; };
struct ColorCurves { Curve master, red, green, blue, hue_vs_hue, hue_vs_sat, sat_vs_sat, lum_vs_sat; };
struct DepthOfField { Param<DepthOfFieldMode> mode{DepthOfFieldMode::Off}; Param<float> gaussian_start{10}, gaussian_end{30}, gaussian_max_radius{1}, focus_distance{10}, aperture{5.6f}, focal_length{50}; Param<bool> high_quality_sampling{false}; Param<int> blade_count{5}; Param<float> blade_curvature{1}, blade_rotation{0}; };
struct MotionBlur { Param<MotionBlurMode> mode{MotionBlurMode::CameraOnly}; Param<MotionBlurQuality> quality{MotionBlurQuality::Low}; Param<float> intensity{0}, clamp{0.05f}; };
struct ColorLookup { Param<std::string> texture; Param<float> contribution{0}; };  // user LUT strip, height = sqrt(width)
struct ScreenSpaceLensFlare {
    Param<float> intensity{0}; Param<schema::Color> tint{{1, 1, 1, 1}}; Param<int> bloom_mip{1};
    Param<float> first_intensity{1}, secondary_intensity{1}, warped_intensity{1}; Param<schema::Vec2> warped_scale{{1, 1}};
    Param<int> samples{1}; Param<float> sample_dimmer{0.5f}, vignette{1}, starting_position{1.25f}, scale{1.5f};
    Param<float> streaks_intensity{0}, streaks_length{0.5f}, streaks_orientation{0}, streaks_threshold{0.25f};
    Param<LensFlareResolution> resolution{LensFlareResolution::Quarter}; Param<float> chromatic_aberration{0.5f};
};
struct PaniniProjection { Param<float> distance{0}, crop_to_fit{1}; };
// Auto exposure's metering (manual 15, "Auto exposure"): limits in EV100, adaptation time constants in seconds, the histogram's percentile window.
struct Exposure {
    Param<float> compensation{0}, min_ev100{-2}, max_ev100{17}, adapt_brighter{0.4f}, adapt_darker{1.5f}, low_percent{40}, high_percent{90}, sky_weight{1};
};

// The AmbientOcclusion feature's factors per volume (manual 15, "Ambient occlusion"): its intensity and radius times these.
struct AmbientOcclusionVolume { Param<float> intensity{1}, radius{1}; };
// Factors on the traced reflections' strength and roughness limit (manual 15, "Traced reflections")
struct ReflectionsVolume { Param<float> strength{1}, roughness{1}; };

// Volume overrides use the effect names of migrated profiles.
struct PostSettings {
    Tonemapping tonemapping; Bloom bloom; ColorAdjustments color_adjustments; Vignette vignette; ChromaticAberration chromatic_aberration;
    FilmGrain film_grain; LensDistortion lens_distortion; WhiteBalance white_balance; ShadowsMidtonesHighlights shadows_midtones_highlights;
    LiftGammaGain lift_gamma_gain; SplitToning split_toning; ChannelMixer channel_mixer; ColorCurves color_curves; DepthOfField depth_of_field;
    MotionBlur motion_blur; PaniniProjection panini_projection; ColorLookup color_lookup; ScreenSpaceLensFlare lens_flare; Exposure exposure; AmbientOcclusionVolume ambient_occlusion; ReflectionsVolume reflections;
    [[nodiscard]] bool lens_flare_active() const noexcept { return lens_flare.intensity.value > 0; }
    [[nodiscard]] bool bloom_active() const noexcept { return bloom.intensity.value > 0; }
    [[nodiscard]] bool grading_active() const noexcept;   // any colour grading override or a tonemapper
    [[nodiscard]] bool uber_active() const noexcept;      // anything the final pass applies
    [[nodiscard]] bool dof_active() const noexcept { return depth_of_field.mode.value != DepthOfFieldMode::Off; }
    [[nodiscard]] bool motion_blur_active() const noexcept { return motion_blur.intensity.value > 0; }
};

// A profile: the same effect list with per-parameter override flags (the asset form).
struct VolumeProfile {
    std::string name;
    PostSettings settings;
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
};

// Blends `profile` into `stack` with `weight` (0..1): overridden parameters lerp, the rest stay.
void blend_profile(PostSettings& stack, const VolumeProfile& profile, float weight);

// The weight of a volume at `position` (world): 1 for global volumes, the box falloff for local ones.
[[nodiscard]] float volume_weight(const Volume& volume, const Mat4& volume_world, const schema::Vec3& position);

// Per frame: every Volume in the world sorted by priority, blended at the camera position.
struct VolumeStackStats { std::uint32_t volumes = 0, applied = 0; };
class VolumeStack {
public:
    void bind_profile(std::uint64_t asset_id, const VolumeProfile& profile) { profiles_[asset_id] = profile; missing_warned_.erase(asset_id); given_[asset_id] = ++given_serial_; }
    // A profile read off the frame since `given_serial()` was `since`: one bound meanwhile is newer and stays; false then.
    bool bind_read_profile(std::uint64_t asset_id, const VolumeProfile& profile, std::uint64_t since) {
        if (const auto it = given_.find(asset_id); it != given_.end() && it->second > since) return false;
        profiles_[asset_id] = profile;
        missing_warned_.erase(asset_id);
        return true;
    }
    [[nodiscard]] std::uint64_t given_serial() const noexcept { return given_serial_; }
    [[nodiscard]] const VolumeProfile* profile(std::uint64_t asset_id) const JAGE_LIFETIMEBOUND { const auto it = profiles_.find(asset_id); return it == profiles_.end() ? nullptr : &it->second; }
    bool unbind_profile(std::uint64_t asset_id) { missing_warned_.erase(asset_id); return profiles_.erase(asset_id) != 0; }
    [[nodiscard]] const std::map<std::uint64_t, VolumeProfile>& profiles() const noexcept JAGE_LIFETIMEBOUND { return profiles_; }
    // `loading(entity id)`: the entity waits for its assets, so an unbound profile of its Volume gives no Warning yet.
    // `unbound` takes the unbound profile ids of the enabled volumes instead of a Warning: the caller binds them or calls warn_unbound.
    [[nodiscard]] PostSettings evaluate(ecs::World& world, const schema::Vec3& camera_position, VolumeStackStats* stats = nullptr,
                                        const std::function<bool(std::uint64_t)>& loading = {}, std::vector<std::uint64_t>* unbound = nullptr) const;
    // The Warning that a Volume's profile is not bound, once per id until it is bound.
    void warn_unbound(std::uint64_t asset_id) const;
private:
    std::map<std::uint64_t, VolumeProfile> profiles_;
    mutable std::set<std::uint64_t> missing_warned_;  // a Volume's profile id that is not bound, named once
    std::map<std::uint64_t, std::uint64_t> given_;    // bind_profile's calls by profile
    std::uint64_t given_serial_ = 0;
};

void link_post_components() noexcept;

}  // namespace jage::renderer

JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Volume, "Volume");
