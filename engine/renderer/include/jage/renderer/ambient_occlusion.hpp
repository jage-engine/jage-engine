#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/renderer/depth_pyramid.hpp"
#include "jage/renderer/renderer.hpp"

// Ground truth ambient occlusion (manual 15, "Ambient occlusion"): feature types "AmbientOcclusion" and "ScreenSpaceAmbientOcclusion".
namespace jage::renderer {

struct AmbientOcclusionSettings {
    float intensity = 1.0f;          // the visibility is raised to this power
    float radius = 1.0f;             // metres around a pixel that occlude it
    float falloff = 0.4f;            // the share of the radius before it over which an occluder fades out
    float max_distance = 200.0f;     // metres from the camera beyond which the occlusion fades to none over a tenth of it
    bool temporal = true;            // accumulates over frames along the camera's reprojection
    AmbientOcclusionForm max_form = AmbientOcclusionForm::Full;  // the settings' form above this one runs as this one
};

// Reads JAGE's names (intensity, radius, falloff, max_distance, temporal, max_form) and URP's SSAO names (Intensity, Radius, Falloff, Downsample).
[[nodiscard]] bool ambient_occlusion_settings_from_json(const core::json::Value& v, AmbientOcclusionSettings& out, std::string& error);
[[nodiscard]] core::json::Value ambient_occlusion_settings_to_json(const AmbientOcclusionSettings& s);
[[nodiscard]] bool parse_ambient_occlusion_form(std::string_view name, AmbientOcclusionForm& out) noexcept;
[[nodiscard]] std::string_view ambient_occlusion_form_name(AmbientOcclusionForm form) noexcept;

// The horizon search's sample budget per form: slices per pixel and steps per side (manual 15, "Ambient occlusion").
struct AmbientOcclusionBudget { std::uint32_t slices = 0, steps = 0, divider = 1; };
[[nodiscard]] AmbientOcclusionBudget ambient_occlusion_budget(AmbientOcclusionForm form) noexcept;
// The multi-bounce fit of Jimenez et al. 2016 (eq. 10): the visibility a surface of `albedo` shows.
[[nodiscard]] float ambient_occlusion_multi_bounce(float visibility, float albedo) noexcept;

class AmbientOcclusionFeature final : public RendererFeature {
public:
    explicit AmbientOcclusionFeature(AmbientOcclusionSettings s) : settings_(s), form_(s.max_form) {}
    ~AmbientOcclusionFeature() override;
    AmbientOcclusionFeature(const AmbientOcclusionFeature&) = delete;
    AmbientOcclusionFeature& operator=(const AmbientOcclusionFeature&) = delete;
    [[nodiscard]] std::string_view name() const noexcept override { return "Ambient Occlusion"; }
    [[nodiscard]] bool needs_renderers() const noexcept override { return true; }
    void rest() noexcept override { release_history(); }
    [[nodiscard]] RenderPassEvent event() const noexcept override { return RenderPassEvent::BeforeRenderingOpaques; }
    [[nodiscard]] bool requires_depth_normals() const noexcept override { return form_ != AmbientOcclusionForm::Off; }
    [[nodiscard]] bool requires_depth_pyramid() const noexcept override { return form_ != AmbientOcclusionForm::Off; }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    [[nodiscard]] std::uint32_t still_frames() const noexcept override { return settings_.temporal && form_ != AmbientOcclusionForm::Off && !orthographic_ ? 32u : 1u; }
    void prepare(Renderer& renderer, const RenderSettings& settings) override;
    void record(FeatureFrame& frame) override;
    void census(Renderer& renderer, const RenderSettings& settings, FeatureCensus& scene) override;
    [[nodiscard]] AmbientOcclusionSettings& settings() noexcept JAGE_LIFETIMEBOUND { return settings_; }
    [[nodiscard]] AmbientOcclusionForm form() const noexcept { return form_; }  // this frame's, after prepare
    [[nodiscard]] const std::string& error() const noexcept JAGE_LIFETIMEBOUND { return error_; }
    void reset_history() noexcept override { history_valid_ = false; history_phase_ = 0; }
    [[nodiscard]] bool history_used() const noexcept { return history_used_; }  // the frame camera's last frame blended its history

private:
    void release_history();
    void report(std::string_view message);  // emits a new error once
    AmbientOcclusionSettings settings_;
    AmbientOcclusionForm form_ = AmbientOcclusionForm::Off;
    std::string error_;
    rhi::Device* device_ = nullptr;
    rhi::TextureHandle history_[2];
    rhi::ResourceState history_state_[2] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
    std::uint32_t history_width_ = 0, history_height_ = 0, history_write_ = 0;
    float history_thickness_ = kAoThickness;
    bool history_valid_ = false, history_used_ = false, orthographic_ = false;
    std::uint64_t history_camera_ = 0, history_world_ = 0;
    std::uint32_t history_frame_ = 0, history_phase_ = 0;
    Renderer* programs_owner_ = nullptr;
    bool programs_texture_ = false;
    Renderer::PostProgram* programs_[5] = {};
};

// The passes' constant block (AOParams of ambient_occlusion.slang).
struct AmbientOcclusionParameters {
    float top_left[4], x_extent[4], y_extent[4], z_extent[4];
    float right[4], down[4];
    float proj[4], target[4], source[4];
    float ao[4], shape[3];
    std::uint32_t steps;
    float noise[2];
    std::uint32_t slices;
    float thickness;
    float prev_row0[4], prev_row1[4], prev_row3[4], temporal[4];
    DepthPyramidInfo pyramid;
};
// `phase` counts the frames of the history: the noise walks with it and starts over with a new history.
[[nodiscard]] AmbientOcclusionParameters ambient_occlusion_parameters(const AmbientOcclusionSettings& s, AmbientOcclusionForm form, const FeatureFrame& frame, const DepthPyramidLayout& pyramid,
                                                                      bool history, std::uint32_t phase) noexcept;

}  // namespace jage::renderer
