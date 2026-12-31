#pragma once
#include <cstdint>
#include <string_view>

// Traced reflections search the screen first, then the scene clipmap (manual 15, "Traced reflections").
namespace jage::renderer {

// Half halves both axes. Full keeps every pixel but shares a ray per 2 x 2 from roughness 0.45.
enum class ReflectionsTier : std::uint8_t { Off = 0, Half = 1, Full = 2 };
[[nodiscard]] constexpr std::string_view reflections_tier_name(ReflectionsTier tier) noexcept {
    return tier == ReflectionsTier::Full ? "full" : tier == ReflectionsTier::Half ? "half" : "off";
}
[[nodiscard]] constexpr bool parse_reflections_tier(std::string_view name, ReflectionsTier& out) noexcept {
    for (const ReflectionsTier t : {ReflectionsTier::Off, ReflectionsTier::Half, ReflectionsTier::Full}) if (name == reflections_tier_name(t)) { out = t; return true; }
    return false;
}
// Debug views over the lit image: the light the rays brought, where each ray ended, the frames each texel gathered.
inline constexpr std::uint32_t kReflectionLightDebugView = 46, kReflectionSourceDebugView = 47, kReflectionHistoryDebugView = 48;
[[nodiscard]] constexpr bool is_reflection_view(std::uint32_t view) noexcept { return view >= kReflectionLightDebugView && view <= kReflectionHistoryDebugView; }

struct ReflectionStats {
    ReflectionsTier tier = ReflectionsTier::Off;  // what ran this frame
    std::string_view reason = "off";              // why it did not, else what a ray meets: "screen" or "screen and clipmap"
    std::uint32_t width = 0, height = 0;          // the trace's size
    bool history = false;                         // the frame read the last one's result
    std::uint64_t gpu_bytes = 0;                  // the kept textures of this camera, the lit history's among them
};

}  // namespace jage::renderer
