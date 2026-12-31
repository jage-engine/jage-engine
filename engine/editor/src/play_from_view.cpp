// Play at the Scene view's camera: the pose the game may read, and the main camera or its character placed there (manual 14, "Play").
#include <algorithm>
#include <cmath>
#include <optional>

#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::editor {
namespace {
schema::Quat mul(const schema::Quat& a, const schema::Quat& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
schema::Quat turned(float yaw, float pitch) noexcept {
    const float sy = std::sin(-yaw / 2), cy = std::cos(-yaw / 2), sp = std::sin(pitch / 2), cp = std::cos(pitch / 2);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}
constexpr float kEyeHeight = 1.7f;     // the camera over a point on the ground
constexpr float kFloorLift = 0.6f;     // a floor no higher than this over the terrain lies on it
constexpr float kGroundReach = 10000;  // how far below the start ground counts, metres

// The camera the player looks through: the main one, else the screen camera drawn last.
ecs::Entity game_camera(ecs::World& world) {
    ecs::Entity camera = renderer::main_camera(world);
    if (camera.valid()) return camera;
    for (const renderer::CameraEntry& c : renderer::cameras_in_render_order(world)) if (c.camera.target_texture.id == 0) camera = c.entity;
    return camera;
}
// The entity a start moves: the character the camera belongs to, else the camera.
ecs::Entity moved_by_start(const ecs::World& world, ecs::Entity camera) {
    ecs::Entity moved = camera;
    for (ecs::Entity up = ecs::parent_of(world, camera); up.valid(); up = ecs::parent_of(world, up))
        if (world.has<scene::Transform>(up) && (world.has<physics::CharacterMotor>(up) || world.has<streaming::StreamingSource>(up))) moved = up;
    return moved;
}
Camera start_view(const PlayStart& from) {
    Camera view = from.view;
    if (from.point) {
        view.x = from.point->x;
        view.y = from.point->y + kEyeHeight;
        view.z = from.point->z;
        view.pitch = 0;
    }
    return view;
}
scene::Mat4 world_of(const ecs::World& world, ecs::Entity e) {
    const auto* m = world.get_read<scene::LocalToWorld>(e);
    return m != nullptr ? m->value : scene::Mat4::identity();
}
void move_to(ecs::World& world, ecs::Entity e, schema::Vec3 position) {
    const ecs::Entity parent = ecs::parent_of(world, e);
    world.get<scene::Transform>(e)->position = parent.valid() ? world_of(world, parent).inverse().transform_point(position) : position;
    (void)scene::follow_transform(world, e);
    world.advance_tick();
    scene::TransformSystem{}.update(world);
}
// How far the lowest point of its body lies below an entity's origin; a character's motor stands on the origin.
float foot_of(const ecs::World& world, ecs::Entity e) {
    const auto* c = world.get_read<physics::Collider>(e);
    if (c == nullptr || world.has<physics::CharacterMotor>(e)) return 0;
    const bool ball = c->shape == physics::ShapeKind::Sphere;
    return std::max(0.0f, ((ball ? c->size.x : c->size.y) / 2 - c->center.y) * world.get_read<scene::Transform>(e)->scale.y);
}
}  // namespace

schema::Quat camera_rotation(const Camera& c) noexcept { return turned(c.yaw, c.pitch); }

void place_play_start(ecs::World& world, const PlayStart& from) {
    const Camera view = start_view(from);
    const schema::Vec3 at{view.x, view.y, view.z};
    const schema::Quat look = turned(view.yaw, view.pitch);
    scripting::bindings::set_start_pose(scripting::bindings::StartPose{at, look, view.fov, view.yaw, std::nullopt});
    const ecs::Entity camera = game_camera(world);
    if (!camera.valid() || !world.has<scene::Transform>(camera)) return;
    scene::TransformSystem{}.update(world);
    // a character goes along, upright, below the pose, its camera at the pose's height
    const ecs::Entity moved = moved_by_start(world, camera);
    schema::Vec3 position = at;
    schema::Quat rotation = look;
    if (moved != camera) {
        rotation = turned(view.yaw, 0);
        const schema::Vec3 eye = world_of(world, camera).transform_point({0, 0, 0});
        const schema::Vec3 below = world_of(world, moved).inverse().transform_point(eye);
        position.y -= below.y * world.get_read<scene::Transform>(moved)->scale.y;
    }
    schema::Quat above{0, 0, 0, 1};
    for (ecs::Entity up = ecs::parent_of(world, moved); up.valid(); up = ecs::parent_of(world, up))
        if (const auto* t = world.get_read<scene::Transform>(up)) above = mul(t->rotation, above);
    world.get<scene::Transform>(moved)->rotation = mul({-above.x, -above.y, -above.z, above.w}, rotation);
    move_to(world, moved, position);
}

bool ground_play_start(ecs::World& world, const PlayStart& from) {
    Camera view = start_view(from);
    const ecs::Entity camera = game_camera(world);
    const bool placed = camera.valid() && world.has<scene::Transform>(camera);
    const ecs::Entity moved = placed ? moved_by_start(world, camera) : ecs::Entity{};
    const bool walks = placed && moved != camera;
    const auto belongs = [&](ecs::Entity e) {
        for (; e.valid(); e = ecs::parent_of(world, e)) if (e == moved) return true;
        return false;
    };
    std::optional<schema::Vec3> ground;
    schema::Vec3 normal{0, 1, 0};
    const auto look_down = [&](schema::Vec3 start, float reach) {
        physics::QueryFilter filter;
        filter.dynamics = false;
        for (const physics::Hit& h : physics::raycast_all(world, start, {0, -1, 0}, reach, filter)) {
            if (belongs(h.entity)) continue;
            ground = h.point;
            normal = h.normal;
            return;
        }
    };
    physics::sync(world);
    if (from.point) {
        // the point itself was clicked: a ceiling above it is no ground, and it holds without a collider
        look_down({from.point->x, from.point->y + 0.3f, from.point->z}, 0.6f);
        if (!ground) ground = from.point;
    } else {
        look_down({view.x, view.y, view.z}, kGroundReach);
        if (!ground) {
            // under the terrain: up onto it; without one a character goes onto the nearest surface above, a camera alone stays
            bool terrain = false;
            physics::QueryFilter filter;
            filter.dynamics = false;
            for (const physics::Hit& h : physics::raycast_all(world, {view.x, view.y + kGroundReach, view.z}, {0, -1, 0}, kGroundReach, filter)) {
                const bool height_field = physics::is_terrain_hit(world, h);
                if (belongs(h.entity) || h.normal.y <= 0 || ((terrain || !walks) && !height_field)) continue;
                terrain = height_field;
                if (terrain && ground && ground->y - h.point.y <= kFloorLift) continue;  // a floor that lies on the terrain is what one stands on
                ground = h.point;
                normal = h.normal;
            }
            if (ground) view.y = ground->y + kEyeHeight;
        }
    }
    scripting::bindings::set_start_pose(scripting::bindings::StartPose{{view.x, view.y, view.z}, turned(view.yaw, view.pitch), view.fov, view.yaw, ground});
    if (!ground) {
        // a camera alone may hang in the air, a character or a streamed world wants ground
        ecs::Query sources(world, ecs::QueryDesc{{ecs::type_id<streaming::StreamingSource>()}, {}, {}, {}, false});
        return !walks && !sources.any();
    }
    if (!placed) return true;
    if (moved == camera) {
        const schema::Vec3 eye = world_of(world, camera).transform_point({0, 0, 0});
        if (!from.point && view.y != from.view.y) move_to(world, camera, {eye.x, view.y, eye.z});
        return true;
    }
    // a round foot on a slope touches it beside its lowest point
    const auto* motor = world.get_read<physics::CharacterMotor>(moved);
    const float round = motor != nullptr ? motor->radius : 0;
    const float lift = normal.y > 0.2f ? std::min(round, round * (1 / normal.y - 1)) : 0;
    const schema::Vec3 stands = world_of(world, moved).transform_point({0, 0, 0});
    move_to(world, moved, {stands.x, ground->y + foot_of(world, moved) + lift, stands.z});
    physics::sync(world);
    return true;
}
}  // namespace jage::editor
