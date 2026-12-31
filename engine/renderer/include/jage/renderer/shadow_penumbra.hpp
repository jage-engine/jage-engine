#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/ecs/ecs.hpp"
#include "jage/schema/types.hpp"

// Variable shadow penumbra driven by Light::source_angle (directional) and Light::source_radius (point and spot).
namespace jage::renderer {

class Renderer;

enum class ShadowPenumbraTier : std::uint8_t { Off = 0, Medium = 1, High = 2 };

inline constexpr std::uint32_t kShadowPenumbraDebugView = 28;
inline constexpr float kMaxLightSourceAngle = 15.0f;
inline constexpr float kMaxLightSourceRadius = 10.0f;
inline constexpr float kLocalShadowNear = 0.05f;

[[nodiscard]] bool parse_shadow_penumbra_tier(std::string_view name, ShadowPenumbraTier& out) noexcept;
[[nodiscard]] std::string_view shadow_penumbra_tier_name(ShadowPenumbraTier tier) noexcept;
[[nodiscard]] float shadow_penumbra_max_texels(ShadowPenumbraTier tier) noexcept;
[[nodiscard]] std::uint32_t shadow_penumbra_guard_texels(ShadowPenumbraTier tier, float source_radius_m) noexcept;

// Directional penumbra values packed into LightData::spot.y (half_tan) and LightData::position_range.w (tier).
struct ShadowPenumbraDirectional {
    float half_tan = 0.0f;
    float tier = 0.0f;
};

// Local (point and spot) penumbra values packed into ShadowData::params.y (scale) and ShadowData::params.w (tier).
struct ShadowPenumbraLocal {
    float scale = 0.0f;
    float tier = 0.0f;
};

[[nodiscard]] ShadowPenumbraDirectional compute_directional_penumbra(ShadowPenumbraTier tier, float source_angle_deg) noexcept;
[[nodiscard]] ShadowPenumbraLocal compute_local_penumbra(ShadowPenumbraTier tier, float source_radius_m, float texel_world) noexcept;
}  // namespace jage::renderer
