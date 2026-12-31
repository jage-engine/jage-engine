#pragma once
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene {

struct Camera2D {
    std::uint32_t reference_width = 640, reference_height = 360;
    float pixels_per_unit = 16;
    bool integer_scale = true, pixel_snap = true;
    schema::EntityRef target{};
    schema::Vec2 offset{};
    schema::Vec4 margins{};
    float half_life = 0;
};

struct Parallax2D {
    schema::Vec2 factor{1, 1};
    schema::Vec2 origin{};
};

[[nodiscard]] schema::Vec2 follow_camera_2d(const Camera2D& camera, schema::Vec2 position, schema::Vec2 target, double dt) noexcept;
void update_cameras_2d(ecs::World& world, double dt);

}  // namespace jage::scene

JAGE_SCHEMA_TRAITS_NAMED(jage::scene::Camera2D, "Camera2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::Parallax2D, "Parallax2D");

JAGE_FP_STRICT_END
