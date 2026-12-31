#pragma once

#include "jage/renderer/components.hpp"

namespace jage::renderer {
struct Light2D {
    LightKind kind = LightKind::Point;
    schema::Color color{1, 1, 1, 1};
    float intensity = 1, range = 6, height = 1;
    schema::Vec2 direction{0, -1};
    float cone = 60, softness = 0.1f;
    std::uint32_t layers = 0xffffffffu;
    bool shadows = true;
};

struct Occluder2D {
    schema::Vec2 a{-0.5f, 0}, b{0.5f, 0};
    std::uint32_t layers = 0xffffffffu;
};
}  // namespace jage::renderer
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Light2D, "Light2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Occluder2D, "Occluder2D");
