#include "jage/scene/camera2d.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

using Camera2D = jage::scene::Camera2D;
using Parallax2D = jage::scene::Parallax2D;

JAGE_COMPONENT_IMPL(Camera2D, 1) {
    JAGE_FIELD(reference_width).range(1, 16384).doc("horizontal pixels in the reference image");
    JAGE_FIELD(reference_height).range(1, 16384).doc("vertical pixels in the reference image");
    JAGE_FIELD(pixels_per_unit).range(0.01, 65536).doc("reference pixels per world unit");
    JAGE_FIELD(integer_scale).doc("center the largest whole multiple that fits, scaling down only for a smaller target");
    JAGE_FIELD(pixel_snap).doc("align the camera and sprite corners to reference pixels when drawing");
    JAGE_FIELD(target).doc("entity to follow in world XY at the simulation rate");
    JAGE_FIELD(offset).doc("world XY added to the target position");
    JAGE_FIELD(margins).doc("free travel left, right, down and up from center in world units");
    JAGE_FIELD(half_life).range(0, 60).doc("seconds to halve the distance outside a margin, zero follows immediately");
}

JAGE_COMPONENT_IMPL(Parallax2D, 1) {
    JAGE_FIELD(factor).doc("XY scroll rates relative to a Camera2D, zero stays on screen and one moves with the world");
    JAGE_FIELD(origin).doc("world XY camera position at which the layer has no shift");
}

JAGE_SYSTEM("camera-follow-2d", "scene") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(999'999'999)
        .reads<Camera2D, jage::scene::Transform, jage::scene::AffineTransform, jage::ecs::Parent>()
        .writes<jage::scene::Transform>().doc("Follow 2D camera targets before composing world transforms");
}

namespace jage::scene {

schema::Vec2 follow_camera_2d(const Camera2D& camera, schema::Vec2 position, schema::Vec2 target, double dt) noexcept {
    if (!(dt > 0) || !std::isfinite(dt)) return position;
    const auto& m = camera.margins;
    const double alpha = camera.half_life > 0 ? 1 - core::detmath::exp2(-dt / static_cast<double>(camera.half_life)) : 1;
    const auto advance = [alpha](float p, float t, float lo, float hi) {
        const double delta = static_cast<double>(t) - static_cast<double>(p);
        const double outside = delta - std::clamp(delta, -std::max(0.0, static_cast<double>(lo)), std::max(0.0, static_cast<double>(hi)));
        return static_cast<float>(static_cast<double>(p) + outside * alpha);
    };
    return {advance(position.x, target.x + camera.offset.x, m.x, m.y), advance(position.y, target.y + camera.offset.y, m.z, m.w)};
}

void update_cameras_2d(ecs::World& world, double dt) {
    ecs::Query query(world, ecs::QueryDesc{{ecs::type_id<Camera2D>(), ecs::type_id<Transform>()}, {ecs::type_id<AffineTransform>()}, {}, {}, false});
    const auto chunks = query.chunks();
    if (chunks.empty()) return;
    JAGE_PROFILE_ZONE("camera-follow-2d", "scene");
    struct Move { ecs::Entity entity; schema::Vec3 position; };
    std::vector<Move> moves;
    for (const auto& chunk : chunks) {
        const auto cameras = chunk.get_read<Camera2D>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const Camera2D& camera = cameras[i];
            if (!chunk.enabled(i) || camera.target.id == 0) continue;
            const ecs::Entity entity = chunk.entities()[i], target = ecs::Entity::from_id(camera.target.id);
            if (entity == target || !world.alive(target) || !world.enabled(target)) continue;
            if (!world.get_read<Transform>(target) && !world.get_read<AffineTransform>(target)) continue;
            const Mat4 from = world_matrix(world, entity), to = world_matrix(world, target);
            const auto next = follow_camera_2d(camera, {from.m[12], from.m[13]}, {to.m[12], to.m[13]}, dt);
            if (next.x == from.m[12] && next.y == from.m[13]) continue;
            schema::Vec3 p{next.x, next.y, from.m[14]};
            const ecs::Entity parent = ecs::parent_of(world, entity);
            if (parent.valid()) p = world_matrix(world, parent).inverse().transform_point(p);
            if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) moves.push_back({entity, p});
        }
    }
    for (const Move& move : moves) world.get<Transform>(move.entity)->position = move.position;
}

}  // namespace jage::scene
