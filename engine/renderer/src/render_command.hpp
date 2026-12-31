// source: own, manual 15 "Test scene and references"
#pragma once
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

struct RenderInput {
    std::span<const std::string_view> args;
    Renderer& renderer;
    rhi::Device& device;
    ecs::World& world;
    RenderSettings& settings;
    std::vector<std::uint8_t>& pixels;
    std::string& error;
    const std::string& platform_profile;
    const std::string& volume_profile;
    const std::string& out;
};

using RenderSource = int (*)(RenderInput input);
int render_image(std::span<const std::string_view> args, RenderSource source);
int upscaler_info(std::span<const std::string_view> args);

}  // namespace jage::renderer
