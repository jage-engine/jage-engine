#pragma once
// The shader pipeline target for a device (Capabilities::shader_code); header-only, callers link jage::shaders.
#include <vector>

#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::rhi {

// The stages of the external frame image's conversion (manual 08, "External frame images").
[[nodiscard]] std::vector<shaders::CompileRequest> external_image_requests(ShaderCode code);
[[nodiscard]] constexpr shaders::Target shader_target(ShaderCode code) noexcept {
    return shaders::target_for_code(code);
}
[[nodiscard]] inline shaders::Target shader_target(const Device& device) noexcept { return shader_target(device.capabilities().shader_code); }

}  // namespace jage::rhi
