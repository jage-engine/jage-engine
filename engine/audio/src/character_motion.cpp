#include "character_motion.hpp"

#include <algorithm>
#include <cmath>

#include "jage/replication/components.hpp"
#include "jage/scene/transform.hpp"

namespace jage::audio {
namespace {
constexpr float kTeleport = 100;  // m/s: a faster move is a teleport, no movement
constexpr float kRising = 1;      // m/s: rising faster than a step or a ramp lets go of the ground at the landing distance
}  // namespace

CharacterMotion CharacterFollower::look(ecs::World& world, ecs::Entity entity, const physics::CharacterMotor* motor, Vec3 at, double seconds) {
    CharacterMotion m;
    m.motor = motor != nullptr;
    const std::uint64_t ground = motor != nullptr ? motor->ground.id : 0;
    const scene::LocalToWorld* carrier = ground != 0 && world.alive(ecs::Entity::from_id(ground)) ? world.get_read<scene::LocalToWorld>(ecs::Entity::from_id(ground)) : nullptr;
    const float dt = static_cast<float>(seconds);
    if (seen_) {
        const Vec3 from = carrier != nullptr && ground == ground_ ? carrier->value.transform_point(on_ground_) : last_;
        const float dx = at.x - from.x, dz = at.z - from.z;
        m.moved = std::sqrt(dx * dx + dz * dz);
        if (dt > 0) { m.planar = m.moved / dt; m.vertical = (at.y - from.y) / dt; }
        if (!(m.moved < kTeleport) || !(m.planar < kTeleport) || !(std::fabs(m.vertical) < kTeleport)) m.moved = m.planar = m.vertical = 0;
    }
    if (motor != nullptr) {
        m.followed = world.has<replication::NetGhost>(entity) && !world.has<replication::Simulated>(entity);
        if (m.followed) probe(world, entity, *motor, at, m);
        else {
            m.grounded = motor->grounded;
            m.planar = std::sqrt(motor->planar_velocity.x * motor->planar_velocity.x + motor->planar_velocity.z * motor->planar_velocity.z);
            m.vertical = motor->vertical_velocity;
            m.landings = motor->landings;
            m.land_speed = motor->land_speed;
        }
    }
    last_ = at;
    ground_ = carrier != nullptr ? ground : 0;
    if (carrier != nullptr) on_ground_ = carrier->value.inverse().transform_point(at);
    seen_ = true;
    return m;
}

void CharacterFollower::probe(ecs::World& world, ecs::Entity entity, const physics::CharacterMotor& motor, Vec3 at, CharacterMotion& m) {
    // the motor's own look at the floor: its capsule swept down from above a step
    const float lift = motor.step_height + 0.15f;
    physics::QueryShape capsule;
    capsule.kind = physics::QueryShapeKind::Capsule;
    capsule.size = {2 * motor.radius, motor.height, 2 * motor.radius};
    physics::QueryFilter filter;
    filter.ignore = physics::caster_of(world, entity);
    filter.ignore_below = physics::parts_of(world, entity);
    physics::Hit hit;
    const float reach = std::max(motor.ground_snap, motor.air_snap);
    const bool floor = physics::sweep(world, capsule, {at.x, at.y + lift + motor.height * 0.5f, at.z}, {0, -1, 0}, lift + reach, hit, filter);
    const float snap = grounded_ && m.vertical <= kRising ? motor.ground_snap : motor.air_snap;
    m.grounded = floor && hit.distance - lift <= snap;
    if (!m.grounded) fall_ = std::max(grounded_ ? 0.0f : fall_, -m.vertical);
    else if (!grounded_ && seen_) {
        land_speed_ = std::max(fall_, -m.vertical);
        ++landings_;
    }
    grounded_ = m.grounded;
    m.landings = landings_;
    m.land_speed = land_speed_;
}

}  // namespace jage::audio
