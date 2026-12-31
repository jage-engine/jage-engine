#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/math.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"

// Screen-space contact shadows (manual 15, "Contact shadows"): thickness-aware short depth march with temporal clamping.
namespace jage::renderer {

class Renderer;
struct RenderSettings;

// Tier of screen-space contact shadows: off runs no pass, medium marches the main directional light, high adds up to four local lights.
enum class ContactShadowsTier : std::uint8_t { Off = 0, Medium = 1, High = 2 };
[[nodiscard]] bool parse_contact_shadows_tier(std::string_view name, ContactShadowsTier& out) noexcept;
[[nodiscard]] std::string_view contact_shadows_tier_name(ContactShadowsTier tier) noexcept;
[[nodiscard]] std::uint32_t contact_shadows_steps(ContactShadowsTier tier) noexcept;
[[nodiscard]] std::uint32_t contact_shadows_max_local_lights(ContactShadowsTier tier) noexcept;

inline constexpr std::uint32_t kContactShadowMaxLocalLights = 4;
inline constexpr std::uint32_t kNoContactShadow = 0xFFFFFFFFu;

// CameraData's contact shadow fields (common.slang): main texture, local texture, sampler, local light count, and local light indices.
struct ContactShadowCameraBlock {
    std::uint32_t header[4] = {kNoContactShadow, kNoContactShadow, 0u, 0u};
    std::uint32_t lights[4] = {kNoContactShadow, kNoContactShadow, kNoContactShadow, kNoContactShadow};
};
static_assert(sizeof(ContactShadowCameraBlock) == 32, "ContactShadowCameraBlock mirrors CameraData contact shadow fields");

// Constant buffer layout mirrored by ContactShadowParams in contact_shadows.slang.
// The still sums beside the histories: the main sum's 16-bit whole count as two bytes, the local sums as half floats.
inline constexpr rhi::Format kContactShadowStillFormat = rhi::Format::RG8Unorm;
inline constexpr rhi::Format kContactShadowLocalStillFormat = rhi::Format::RGBA16Float;

struct ContactShadowParameters {
    float top_left[4], x_extent[4], y_extent[4], z_extent[4];
    float cur_row0[4], cur_row1[4], cur_row3[4], view_forward[4];
    float prev_row0[4], prev_row1[4], prev_row3[4];
    float proj[4], source[4], march[4], temporal[4], main_dir[4];
    float local_pos[kContactShadowMaxLocalLights][4];
    float local_dir[kContactShadowMaxLocalLights][4];
    std::uint32_t local_info[4];
    float still[4];
};
static_assert(sizeof(ContactShadowParameters) == 416, "ContactShadowParameters mirrors ContactShadowParams in contact_shadows.slang");

class ContactShadows {
public:
    explicit ContactShadows(rhi::Device& device);
    ~ContactShadows();
    ContactShadows(const ContactShadows&) = delete;
    ContactShadows& operator=(const ContactShadows&) = delete;

    // Called during fill_camera_block before the render graph records passes: selects tier and lights, prepares textures and camera block.
    void prepare(Renderer& renderer, const RenderSettings& settings, std::span<const ExtractedLight> lights, std::uint32_t main_light,
                 const Mat4& view, const Mat4& projection, const Mat4& prev_view_projection, const Mat4& raster_projection,
                 const Mat4& prev_raster_view_projection, const ExtractedCamera& camera, std::uint64_t world_id, std::uint32_t frame_index, bool history, bool capturing, bool content_changed, bool advance = true);

    // Records march and optional temporal passes right after depth-normals prepass; appends ShaderRead uses for forward passes.
    void record(Renderer& renderer, rendergraph::Graph& graph, rendergraph::TextureId prepass_depth, rendergraph::TextureId prepass_normals,
                std::vector<rendergraph::ResourceUse>& reads);

    void ask_shaders(Renderer& renderer) const;
    void census_pipelines(Renderer& renderer, const RenderSettings& settings);
    void census(Renderer& renderer, const RenderSettings& settings);
    [[nodiscard]] bool sun_contact() const noexcept { return active_ && params_.main_dir[3] != 0.0f; }
    void reset_history() noexcept;
    void release();

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] ContactShadowsTier tier() const noexcept { return active_ ? tier_ : ContactShadowsTier::Off; }
    [[nodiscard]] std::uint32_t local_light_count() const noexcept { return active_ ? local_count_ : 0u; }
    [[nodiscard]] std::uint32_t still_frames() const noexcept { return active_ && temporal_ ? 16u : 1u; }
    [[nodiscard]] const ContactShadowCameraBlock& camera_block() const noexcept JAGE_LIFETIMEBOUND { return camera_block_; }

private:
    void ensure_textures(std::uint32_t width, std::uint32_t height, bool need_local, bool history, bool still);
    void release_local();

    rhi::Device& device_;
    ContactShadowCameraBlock camera_block_{};
    ContactShadowParameters params_{};
    ContactShadowsTier tier_ = ContactShadowsTier::Off;
    std::uint32_t local_count_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    bool active_ = false;
    bool temporal_ = false;
    bool use_history_ = false;
    bool camera_moved_ = false;
    bool converged_ = false;
    bool is_history_camera_ = false;
    bool reference_ = false;  // a reference-offset frame: reads the frame camera's last history into the secondary targets, advances nothing
    float last_temporal_[4] = {0, 0, 0, 0};  // the frame camera's last temporal parameters, which a reference frame reads
    float last_still_[4] = {1, 0, 0, 0};       // the frame camera's last still parameters, which a reference frame reads
    bool last_use_history_ = false, last_converged_ = false, last_same_local_ = false;
    std::uint64_t frame_world_ = 0;
    std::uint32_t frame_index_ = 0;

    // Ping-pong persistent targets for the frame camera (main: RG16Float, local: RGBA8Unorm).
    rhi::TextureHandle main_tex_[2];
    rhi::ResourceState main_state_[2] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
    rhi::TextureHandle local_tex_[2];
    rhi::ResourceState local_state_[2] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
    rhi::TextureHandle still_tex_[2];        // the still run's sum beside each main slot
    rhi::ResourceState still_state_[2] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
    rhi::TextureHandle still_local_tex_[2];  // the still run's sum beside each local slot
    rhi::ResourceState still_local_state_[2] = {rhi::ResourceState::Undefined, rhi::ResourceState::Undefined};
    // Secondary camera scratch targets (no history, never disturbs the frame camera's history).
    rhi::TextureHandle secondary_main_, secondary_local_;
    rhi::ResourceState secondary_main_state_ = rhi::ResourceState::Undefined, secondary_local_state_ = rhi::ResourceState::Undefined;
    std::uint32_t tex_width_ = 0, tex_height_ = 0;
    std::uint32_t sec_width_ = 0, sec_height_ = 0;
    std::uint32_t write_slot_ = 0;
    bool history_valid_ = false;
    bool local_history_valid_ = false;
    std::uint32_t history_frame_ = 0;
    std::uint64_t history_world_ = 0;
    std::uint64_t history_camera_ = 0;
    std::uint32_t history_phase_ = 0;  // the frame camera's frames since its history began, the phase its frames march at
    std::uint32_t still_count_ = 0;  // samples the still run took, kStillSamples once it holds
    std::uint32_t still_history_ = 0;  // the moving history's frames when the still run began
    float still_shown_ = 0.0f;         // the moving history's weight in the still run's last shown frame
    bool cycle_sum_ = false;           // the still targets hold the moving frames' own blend of the current 16-phase cycle
    std::uint32_t last_phase_ = 0;   // the phase the frame camera's last frame marched at, which a reference frame marches at
    std::array<std::uint32_t, kContactShadowMaxLocalLights> prev_local_lights_{kNoContactShadow, kNoContactShadow, kNoContactShadow, kNoContactShadow};
    std::uint32_t prev_local_count_ = 0;
    float prev_main_dir_[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float prev_local_pos_[kContactShadowMaxLocalLights][4] = {};
    float prev_local_dir_[kContactShadowMaxLocalLights][4] = {};
    float prev_march_[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ContactShadowsTier prev_tier_ = ContactShadowsTier::Off;
    struct Programs;
    std::unique_ptr<Programs> programs_;
};
}  // namespace jage::renderer
