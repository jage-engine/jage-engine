#pragma once

#include <cstdint>

#include "jage/character/top_down.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/schema/schema.hpp"

namespace jage::character {

enum class CameraComposer : std::uint8_t { Fixed, Follow, Orbit, Shoulder, FirstPerson, Hybrid, TopDown };

struct FreeCamera {
    bool enabled = false;
    schema::Vec3 position{};
    float yaw = 0, pitch = 0;
};

struct CameraRig {
    schema::EntityRef target{};
    schema::EntityRef output{};
    CameraComposer composer = CameraComposer::Follow;
    float distance = 4;
    float height = 2;
    float look_height = 1.5f;
    float yaw = 0;
    float pitch = 0;
    float shoulder = 0.5f;
    float damping = 0;
    float eye_height = 1.6f;
    float min_distance = 0;
    float max_distance = 12;
    float crossover_distance = 0.6f;
    float zoom_speed = 0.5f;
    bool zoom_enabled = false;
    bool follow_look = true;
};

struct CameraGroupMember {
    schema::EntityRef entity{};
    float radius = 0.5f;
    schema::Vec3 offset{};  // the framed sphere's centre in the member's own axes, scaled with it; zero frames a figure's capsule
};

struct CameraGroup {
    schema::Buffer<CameraGroupMember, 8> members{};
    float padding = 0.1f;
    float min_distance = 1;
    float max_distance = 100;
};

struct CameraDeoccluder {
    float radius = 0.2f;
    float skin = 0.05f;
    std::uint16_t layers = 0xffff;
    bool kinematics = false;
};

struct CameraBounds {
    schema::Vec3 min{-10, -10, -10};
    schema::Vec3 max{10, 10, 10};
};

struct CameraConfiner {
    schema::EntityRef volume{};
};

struct CameraBlend {
    float duration = 0;
};

struct CameraState {
    schema::StringId name{};
    bool clear_shot = false;
};

struct CameraImpulse {
    float gain = 1;
};

struct CameraContext {
    ecs::World& world;
    scene::Mat4 (*presented_matrix)(const void*, ecs::Entity) = nullptr;
    const void* user = nullptr;
    float aspect = 16.0f / 9.0f;
    const renderer::ViewOverride* previous = nullptr;
    float weight = 1;
    bool has_live_look = false;
    float live_yaw = 0;
    float live_pitch = 0;
};

struct CameraSample {
    renderer::ViewOverride view{};
    schema::Vec3d aim{};
    ecs::Entity target{};
    bool has_aim = false;
    bool occluded = false;
    bool first_person = false;
};

[[nodiscard]] CameraSample sample_camera(const CameraContext& context, ecs::Entity camera,
                                         renderer::ViewOverride base);
[[nodiscard]] bool camera_clear(const CameraContext& context, const CameraSample& sample,
                                const CameraDeoccluder& deoccluder);
[[nodiscard]] CameraComposer effective_composer(const CameraRig& rig) noexcept;
[[nodiscard]] bool is_first_person(const CameraRig& rig) noexcept;
void zoom_camera(CameraRig& rig, float wheel_steps) noexcept;
void guard_camera_blend(const CameraContext& context, ecs::Entity camera, ecs::Entity fallback_camera,
                        renderer::ViewOverride& view);
[[nodiscard]] TopDownPick pick_top_down(ecs::World& world, const renderer::ViewOverride& view, float aspect,
                                        schema::Vec2 viewport, float ground_y, ecs::Entity actor = {},
                                        float max_distance = 200.0f, std::uint16_t layers = 0xffff);

}  // namespace jage::character

JAGE_SCHEMA_TRAITS_NAMED(jage::character::FreeCamera, "FreeCamera");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraRig, "CameraRig");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraGroupMember, "CameraGroupMember");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraGroup, "CameraGroup");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraDeoccluder, "CameraDeoccluder");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraBounds, "CameraBounds");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraConfiner, "CameraConfiner");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraBlend, "CameraBlend");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraState, "CameraState");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CameraImpulse, "CameraImpulse");
