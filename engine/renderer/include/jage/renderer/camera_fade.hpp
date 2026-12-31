#pragma once

#include <span>
#include <vector>

#include "jage/ecs/ecs.hpp"

namespace jage::renderer {
struct ExtractedInstance;

struct CameraFade {
    float height = 1.8f;
    float hidden = 0.3f;
    float visible = 1;
};

void camera_fades(ecs::World& world, schema::Vec3 eye, std::span<ExtractedInstance> instances,
                  std::span<const std::uint32_t> indices, std::vector<std::uint32_t>& changed);
}  // namespace jage::renderer

JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::CameraFade, "CameraFade");
