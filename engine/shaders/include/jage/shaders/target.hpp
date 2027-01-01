#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/core/shader_code.hpp"

namespace jage::shaders {

enum class Target : std::uint8_t {
#define JAGE_SHADER_TARGET(id, value, ...) id = value,
#define JAGE_SHADER_VARIANT JAGE_SHADER_TARGET
#include "jage/core/shader_targets.inc"
#undef JAGE_SHADER_VARIANT
#undef JAGE_SHADER_TARGET
};

struct TargetInfo {
    Target target;
    core::ShaderCode code;
    std::string_view name, file_suffix, slang_target, slang_profile, graphics, reference_suffix;
    bool native_handles, vulkan_layout, spirv_to_metal, uav_slot_offset, spirv_to_glsl_es, indexed_slots, camera_depth_reversed;
    std::string_view limitation;
};

inline constexpr TargetInfo kTargets[] = {
#define JAGE_SHADER_TARGET(id, value, code, code_value, name, suffix, slang, profile, graphics, reference, native, vulkan, cross, uav, es, indexed, reversed, limitation) \
    {Target::id, core::ShaderCode::code, name, suffix, #slang, profile, graphics, reference, native, vulkan, cross, uav, es, indexed, reversed, limitation},
#define JAGE_SHADER_VARIANT JAGE_SHADER_TARGET
#include "jage/core/shader_targets.inc"
#undef JAGE_SHADER_VARIANT
#undef JAGE_SHADER_TARGET
};

[[nodiscard]] constexpr std::span<const TargetInfo> targets() noexcept { return kTargets; }
[[nodiscard]] constexpr const TargetInfo& target_info(Target target) noexcept { return kTargets[static_cast<std::size_t>(target)]; }
[[nodiscard]] constexpr std::string_view target_name(Target target) noexcept { return target_info(target).name; }
[[nodiscard]] constexpr bool parse_target(std::string_view name, Target& out) noexcept {
    if (name == "metal-spirv") name = "metal-via-spirv";
    for (const TargetInfo& info : targets()) if (info.name == name) { out = info.target; return true; }
    return false;
}
[[nodiscard]] constexpr const TargetInfo* target_for_graphics(std::string_view graphics) noexcept {
    if (!graphics.empty()) for (const TargetInfo& info : targets()) if (info.graphics == graphics) return &info;
    return nullptr;
}
[[nodiscard]] constexpr Target target_for_code(core::ShaderCode code) noexcept {
    for (const TargetInfo& info : targets()) if (info.code == code) return info.target;
    return Target::Spirv;
}

static_assert([] {
    for (std::size_t i = 0; i < targets().size(); ++i) if (static_cast<std::size_t>(kTargets[i].target) != i) return false;
    return true;
}());

}  // namespace jage::shaders
