// source: w3c2026, own, manual 15 "Shadow penumbra"

#include "jage/renderer/shadow_penumbra.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr double kPi = 3.14159265358979323846;
}  // namespace

bool parse_shadow_penumbra_tier(std::string_view name, ShadowPenumbraTier& out) noexcept {
    if (name == "off") { out = ShadowPenumbraTier::Off; return true; }
    if (name == "medium") { out = ShadowPenumbraTier::Medium; return true; }
    if (name == "high") { out = ShadowPenumbraTier::High; return true; }
    return false;
}

std::string_view shadow_penumbra_tier_name(ShadowPenumbraTier tier) noexcept {
    switch (tier) {
        case ShadowPenumbraTier::Off: return "off";
        case ShadowPenumbraTier::Medium: return "medium";
        case ShadowPenumbraTier::High: return "high";
    }
    return "off";
}

float shadow_penumbra_max_texels(ShadowPenumbraTier tier) noexcept {
    switch (tier) {
        case ShadowPenumbraTier::Off: return 0.0f;
        case ShadowPenumbraTier::Medium: return 8.0f;
        case ShadowPenumbraTier::High: return 12.0f;
    }
    return 0.0f;
}

std::uint32_t shadow_penumbra_guard_texels(ShadowPenumbraTier tier, float source_radius_m) noexcept {
    if (tier == ShadowPenumbraTier::Off || source_radius_m <= 0.0f) return 0u;
    return static_cast<std::uint32_t>(shadow_penumbra_max_texels(tier)) + 2u;
}

ShadowPenumbraDirectional compute_directional_penumbra(ShadowPenumbraTier tier, float source_angle_deg) noexcept {
    ShadowPenumbraDirectional out{};
    const float angle = std::clamp(source_angle_deg, 0.0f, kMaxLightSourceAngle);
    if (tier == ShadowPenumbraTier::Off || angle <= 0.0f) return out;
    out.half_tan = static_cast<float>(core::detmath::tan(static_cast<double>(angle) * (kPi / 360.0)));
    out.tier = static_cast<float>(static_cast<std::uint8_t>(tier));
    return out;
}

ShadowPenumbraLocal compute_local_penumbra(ShadowPenumbraTier tier, float source_radius_m, float texel_world) noexcept {
    ShadowPenumbraLocal out{};
    const float radius = std::clamp(source_radius_m, 0.0f, kMaxLightSourceRadius);
    if (tier == ShadowPenumbraTier::Off || radius <= 0.0f || texel_world <= 1e-7f) return out;
    out.scale = radius / texel_world;
    out.tier = static_cast<float>(static_cast<std::uint8_t>(tier));
    return out;
}
}  // namespace jage::renderer
