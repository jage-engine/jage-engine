#include "jage/renderer/scene_clipmap_scene.hpp"
#pragma once

#include <cstdint>
#include <string>

#include "jage/renderer/renderer.hpp"
#include "jage/renderer/scene_clipmap.hpp"

namespace jage::renderer::jage_gi_test {
inline bool settle(Renderer& renderer, ecs::World& world, RenderSettings s, std::uint32_t limit, std::uint32_t& frames, std::string& error) {
    if (renderer.device().capabilities().backend == rhi::Backend::Vulkan) {
        s.width = 32;
        s.height = 18;
        s.depth_normals_prepass = false;
        s.debug_view = 0;
        s.final_gather = FinalGather::Off;
    }
    return settle_clipmap(renderer, world, s, limit, frames, error);
}
}
