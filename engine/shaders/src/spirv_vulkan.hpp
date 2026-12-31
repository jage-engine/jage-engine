#pragma once
// The Vulkan binding layout pass of the Spirv target (spirv_vulkan.cpp, manual 07 "Vulkan binding layout").
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/shaders/compiler.hpp"

namespace jage::shaders {

// gPush to push constants, 1.3 selects, version and set checks; `platform_fetch`: the platform's fetch owns the heap sets.
[[nodiscard]] bool vulkan_layout(std::vector<std::uint8_t>& code, std::vector<Binding>& bindings, bool platform_fetch, std::string& diagnostics);
// Decorates a vertex module's Position output Invariant, which SPIRV-Cross writes as "invariant gl_Position;" (manual 07, "Invariant position").
void invariant_position(std::vector<std::uint8_t>& code);
// Live compute resource usage extracted from a SPIR-V compute module.
struct SpirvComputeStats {
    std::uint32_t storage_buffers = 0;
    std::uint32_t storage_images = 0;
    std::uint32_t shared_bytes = 0;
};
[[nodiscard]] SpirvComputeStats spirv_compute_stats(std::span<const std::uint32_t> words) noexcept;

}  // namespace jage::shaders
