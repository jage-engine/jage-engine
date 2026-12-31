// source: own, manual 15 "Upscalers"
#pragma once
#include "jage/renderer/upscaler.hpp"

namespace jage::renderer {

void describe_upscalers(const rhi::Capabilities& caps, UpscalerBackend backend, UpscalerMode mode,
                        std::uint32_t width, std::uint32_t height, bool json);

}  // namespace jage::renderer
