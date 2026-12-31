// The follow camera (manual 35, "Follow camera"): behind the target's heading, sprung, level, kept in front of walls.
#include "step.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <span>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

using FollowCamera = jage::physics::FollowCamera;
JAGE_COMPONENT_IMPL(FollowCamera, 1) {
    b.doc("a camera that trails its target behind the target's heading, sprung and level, in front of the walls between them (manual 35)");
    JAGE_FIELD(target).doc("the entity followed; its +z is its heading");
    JAGE_FIELD(distance).min(0).doc("m behind the target on the horizontal plane");
    JAGE_FIELD(height).doc("m above the target's origin");
    JAGE_FIELD(look_height).doc("m above the target's origin the view aims at");
    JAGE_FIELD(look_ahead).min(0).doc("s of the target body's horizontal velocity the aim leads by");
    JAGE_FIELD(position_lag).min(0).doc("s, the position spring's time constant; 0 follows rigidly");
    JAGE_FIELD(heading_lag).min(0).doc("s, the heading's time constant; 0 follows rigidly");
    JAGE_FIELD(yaw).doc("degrees about +y added to the target's heading: a game's orbit");
    JAGE_FIELD(pitch).doc("degrees added to the elevation distance and height give");
    JAGE_FIELD(min_height).doc("the camera's lowest world y");
    JAGE_FIELD(radius).min(0).doc("m, the sphere swept from the aim to the camera against static colliders; 0: no collision");
    JAGE_FIELD(collides_with).doc("bit mask of the collider layers the sweep stops at");
    JAGE_FIELD(velocity).read_only().doc("m/s of the position spring");
    JAGE_FIELD(heading).read_only().doc("degrees about +y the camera looks along, 0 along +z");
    JAGE_FIELD(settled).read_only().doc("placed once; until then the first step snaps behind the target");
}

JAGE_SYSTEM("physics.follow_camera", "physics") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(500).reads<jage::physics::RigidBody>().writes<jage::scene::Transform, FollowCamera>().doc("moves every FollowCamera behind its target after the physics step (manual 35)");
}

namespace jage::physics {
namespace {

namespace dm = core::detmath;
constexpr double kPi = 3.14159265358979323846;
constexpr double kMinElevation = -10.0 * kPi / 180.0, kMaxElevation = 85.0 * kPi / 180.0;

// e^-x for x >= 0 as the smooth-damp polynomial (Game Programming Gems 4, 1.10): four flops, the same bits on every platform
float decay(float x) { return 1.0f / (1.0f + x + 0.48f * x * x + 0.235f * x * x * x); }

// an angle onto -180..180 degrees, exact (IEEE remainder); a non-finite one is 0
float wrap(float degrees) { return std::isfinite(degrees) ? std::remainder(degrees, 360.0f) : 0.0f; }

std::atomic<bool> g_warned_parent{false};

// the rotation whose -z looks from `from` at `to` with no roll: yaw about +y, then pitch about the camera's x
Quat look(Vec3 from, Vec3 to, float fallback_heading) {
    const double fx = static_cast<double>(to.x - from.x), fy = static_cast<double>(to.y - from.y), fz = static_cast<double>(to.z - from.z);
    const double flat = std::sqrt(fx * fx + fz * fz);
    const double yaw = flat > 1e-6 ? dm::atan2(-fx, -fz) : (static_cast<double>(fallback_heading) * kPi / 180.0 + kPi);
    const double pitch = dm::atan2(fy, flat);
    const double cy = dm::cos(yaw * 0.5), sy = dm::sin(yaw * 0.5), cp = dm::cos(pitch * 0.5), sp = dm::sin(pitch * 0.5);
    return {static_cast<float>(cy * sp), static_cast<float>(sy * cp), static_cast<float>(-sy * sp), static_cast<float>(cy * cp)};
}

}  // namespace

bool follow_step(ecs::World& world, ecs::Entity camera, float dt) {
    JAGE_PROFILE_ZONE("physics.follow", "physics");
    scene::Transform* tr = world.get<scene::Transform>(camera);
    FollowCamera* f = world.get<FollowCamera>(camera);
    if (tr == nullptr || f == nullptr || f->target.id == 0 || dt < 0) return false;
    const ecs::Entity target = ecs::Entity::from_id(f->target.id);
    if (target == camera || !world.alive(target) || !world.has<scene::Transform>(target)) return false;
    // the camera writes world space into its Transform: a camera under a parent is refused, said once
    if (world.has<ecs::Parent>(camera)) {
        if (!g_warned_parent.exchange(true)) core::emit(core::Severity::Warning, "physics", "entity " + std::to_string(camera.index) + ": a FollowCamera under a parent does not move (a follow camera is a root entity)");
        return false;
    }
    const scene::Mat4 m = scene::world_matrix(world, target);
    const Vec3 at{m.m[12], m.m[13], m.m[14]};
    // the target's +z on the horizontal plane is its heading; its roll and pitch never reach the camera
    const double fx = static_cast<double>(m.m[8]), fz = static_cast<double>(m.m[10]);
    float wanted = wrap(f->heading - f->yaw);
    if (fx * fx + fz * fz > 1e-6) wanted = static_cast<float>(dm::atan2(fx, fz) * 180.0 / kPi);
    wanted = wrap(wanted + f->yaw);
    const float heading_follow = f->settled && f->heading_lag > 0 ? 1 - decay(dt / f->heading_lag) : 1.0f;
    f->heading = wrap(f->heading + wrap(wanted - f->heading) * heading_follow);
    // distance and height as an elevation, turned by pitch, behind the heading
    const double d = static_cast<double>(f->distance), hgt = static_cast<double>(f->height);
    const double reach = std::sqrt(d * d + hgt * hgt);
    const double elevation = std::clamp(dm::atan2(hgt, d) + static_cast<double>(f->pitch) * kPi / 180.0, kMinElevation, kMaxElevation);
    const double back = reach * dm::cos(elevation), up = reach * dm::sin(elevation);
    const double h = static_cast<double>(f->heading) * kPi / 180.0;
    const Vec3 wanted_at{at.x - static_cast<float>(dm::sin(h) * back), at.y + static_cast<float>(up), at.z - static_cast<float>(dm::cos(h) * back)};
    const BodyState body = body_state(world, target);
    const Vec3 lead = body.exists ? Vec3{body.linear_velocity.x * f->look_ahead, 0, body.linear_velocity.z * f->look_ahead} : Vec3{};
    const Vec3 aim{at.x + lead.x, at.y + f->look_height, at.z + lead.z};
    Vec3 pos = wanted_at;
    if (f->settled && f->position_lag > 0 && dt == 0) {
        pos = tr->position;  // a step of no time keeps the camera and its spring
    } else if (f->settled && f->position_lag > 0) {
        // the critically damped spring towards the wanted position (smooth damp): no overshoot, the same bits everywhere
        const float omega = 2.0f / f->position_lag, e = decay(omega * dt);
        const float cur[3] = {tr->position.x, tr->position.y, tr->position.z}, goal[3] = {wanted_at.x, wanted_at.y, wanted_at.z};
        float vel[3] = {f->velocity.x, f->velocity.y, f->velocity.z}, out[3];
        for (int i = 0; i < 3; ++i) {
            const float change = cur[i] - goal[i];
            const float temp = (vel[i] + omega * change) * dt;
            vel[i] = (vel[i] - omega * temp) * e;
            out[i] = goal[i] + (change + temp) * e;
        }
        pos = {out[0], out[1], out[2]};
        f->velocity = {vel[0], vel[1], vel[2]};
    } else {
        f->velocity = {};
    }
    // a static collider between the aim and the camera pulls the camera in front of it
    if (f->radius > 0) {
        const Vec3 span{pos.x - aim.x, pos.y - aim.y, pos.z - aim.z};
        const float len = std::sqrt(span.x * span.x + span.y * span.y + span.z * span.z);
        if (len > 1e-4f) {
            const Vec3 dir{span.x / len, span.y / len, span.z / len};
            QueryShape sphere;
            sphere.kind = QueryShapeKind::Sphere;
            sphere.size = {2 * f->radius, 2 * f->radius, 2 * f->radius};
            QueryFilter filter;
            filter.layers = f->collides_with;
            filter.kinematics = false;
            filter.dynamics = false;
            filter.ignore_below = parts_of_target(world, target);
            Hit hit;
            // a sweep that starts inside a collider (the aim in a wall or a deck) is no wall between the two
            if (sweep(world, sphere, aim, dir, len, hit, filter) && hit.distance > 0) {
                const float keep = std::max(0.0f, hit.distance);
                pos = {aim.x + dir.x * keep, aim.y + dir.y * keep, aim.z + dir.z * keep};
            }
        }
    }
    pos.y = std::max(pos.y, f->min_height);
    f->settled = true;
    tr->position = pos;
    tr->rotation = look(pos, aim, f->heading);
    return true;
}

namespace detail {

// every FollowCamera of the world, in entity id order, once per base step after physics.step
void follow_cameras(ecs::World& world, float dt) {
    std::vector<ecs::Entity> cameras;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<FollowCamera>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (v.enabled(r)) cameras.push_back(v.entities()[r]);
    }
    std::sort(cameras.begin(), cameras.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    for (const ecs::Entity c : cameras) (void)follow_step(world, c, dt);
}

void turn_follow_camera(FollowCamera& f, const scene::OriginMap& map) noexcept {
    f.velocity = map.direction(f.velocity);
    const double rad = static_cast<double>(f.heading) * (3.141592653589793 / 180.0);
    const Vec3 ahead = map.direction(Vec3{static_cast<float>(core::detmath::sin(rad)), 0, static_cast<float>(core::detmath::cos(rad))});
    f.heading = static_cast<float>(core::detmath::atan2(static_cast<double>(ahead.x), static_cast<double>(ahead.z)) * (180.0 / 3.141592653589793));
}

namespace {
// A record's follow camera read under another origin of a Geodetic world, where the axes turn with the origin.
void map_record_camera(ecs::World& world, ecs::Entity e, std::span<const ecs::TypeId> written, bool, const scene::OriginMap* map, std::vector<std::string>& names) {
    if ((map != nullptr ? map->space : scene::world_space(world)) != scene::WorldSpace::Geodetic) return;
    if (std::find(written.begin(), written.end(), ecs::type_id<FollowCamera>()) == written.end() || !world.has<FollowCamera>(e)) return;
    names.emplace_back("FollowCamera.velocity");
    names.emplace_back("FollowCamera.heading");
    if (map != nullptr) turn_follow_camera(*world.get<FollowCamera>(e), *map);
}
[[maybe_unused]] const bool g_camera_mapper = scene::add_place_mapper(&map_record_camera);
}  // namespace

}  // namespace detail

namespace {

// a box driven in a quarter circle under a follow camera in a Simulation: the camera ends behind it, level, and two runs agree
bool probe_follow() {
    link_physics_components();
    scene::Transform end[2];
    for (scene::Transform& out : end) {
        ecs::World w;
        const ecs::Entity box = w.create<scene::Transform, RigidBody, Collider>();
        w.get<RigidBody>(box)->gravity_scale = 0;
        const ecs::Entity cam = w.create<scene::Transform, FollowCamera>();
        w.get<FollowCamera>(cam)->target = {box.id()};
        {
            sim::Simulation sim(w, 30);
            for (int i = 0; i < 120; ++i) {
                const double a = 0.5 * kPi * i / 120.0;
                w.get<RigidBody>(box)->linear_velocity = {static_cast<float>(4 * dm::sin(a)), 0, static_cast<float>(4 * dm::cos(a))};
                w.get<RigidBody>(box)->angular_velocity = {0, static_cast<float>(0.5 * kPi / 4.0), 0};
                (void)sim.run(1);
            }
            out = *w.get_read<scene::Transform>(cam);
        }
        const FollowCamera& f = *w.get_read<FollowCamera>(cam);
        const scene::Transform& b = *w.get_read<scene::Transform>(box);
        const float dx = b.position.x - out.position.x, dz = b.position.z - out.position.z;
        if (!f.settled || dx * dx + dz * dz < 4 || out.position.y < b.position.y + 1) { core::emit(core::Severity::Error, "physics", "the follow camera did not trail the box"); return false; }
    }
    if (end[0].position.x != end[1].position.x || end[0].position.z != end[1].position.z || end[0].rotation.y != end[1].rotation.y) {
        core::emit(core::Severity::Error, "physics", "two runs of the follow camera differ");
        return false;
    }
    return true;
}

}  // namespace
}  // namespace jage::physics

JAGE_TEST_SCENE_PROBE("follow_camera", "physics", &jage::physics::probe_follow);
