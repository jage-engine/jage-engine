// The character motor (manual 35, "Character motor"): the rules a character goes, falls and turns by, on JAGE's movement sweeps.
#include "jolt.hpp"
#include "mesh_reads.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"

using Gait = jage::physics::Gait;
using MotorFacing = jage::physics::MotorFacing;
using CharacterMotor = jage::physics::CharacterMotor;
using MotorInput = jage::physics::MotorInput;
JAGE_ENUM(Gait, {"Idle", 0}, {"Walk", 1}, {"Run", 2}, {"Sprint", 3});
JAGE_ENUM(MotorFacing, {"Velocity", 0}, {"Wish", 1});
JAGE_COMPONENT_IMPL(CharacterMotor, 3) {
    b.doc("a character moved by sweeps; its Transform position is the capsule's lowest point (manual 35)");
    b.enableable();
    JAGE_FIELD(gravity).min(0).doc("m/s2, downwards");
    JAGE_FIELD(jump_height).min(0).doc("metres a jump rises");
    JAGE_FIELD(walk_speed).min(0).doc("m/s");
    JAGE_FIELD(run_speed).min(0).doc("m/s");
    JAGE_FIELD(sprint_speed).min(0).doc("m/s");
    JAGE_FIELD(acceleration).min(0).doc("m/s2 towards the wanted planar velocity, on the ground and in the air");
    JAGE_FIELD(braking).min(0).doc("m/s2 while the input asks for nothing or for less than the speed it has, zero brakes with acceleration");
    JAGE_FIELD(reversal).min(0).doc("m/s2 while the wanted velocity points against the one it has, more than 90 degrees apart, zero turns round with acceleration");
    JAGE_FIELD(turn_speed).min(0).doc("degrees per second the facing turns towards what `facing` names");
    JAGE_FIELD(max_fall_speed).min(0).doc("m/s in the world, off a rising carrier too");
    JAGE_FIELD(max_carrier_speed).min(0).doc("m/s; a carrier that moved faster in a step was put elsewhere: the character goes along and keeps none of it when it leaves, 0 keeps no carrier's motion");
    JAGE_FIELD(step_height).min(0).doc("metres of a step it climbs");
    JAGE_FIELD(max_slope).range(0, 89).doc("degrees a walkable floor may tilt");
    JAGE_FIELD(ground_snap).min(0).doc("metres it follows the ground down while grounded");
    JAGE_FIELD(air_snap).min(0).doc("metres above the ground at which a fall lands");
    JAGE_FIELD(radius).min(0.01).doc("capsule radius, metres: half the breadth over the shoulders and room for the arms");
    JAGE_FIELD(height).min(0.02).doc("capsule height, metres: as tall as the figure it carries; the default is the engine's base figure");
    JAGE_FIELD(skin).min(0.0001).doc("the gap it keeps to every surface");
    JAGE_FIELD(mass).min(0).doc("kg; a lighter dynamic body that flies into it moves it by its share of both masses and is pushed out itself, a heavier one pushes it like a wall; 0: every body does");
    JAGE_FIELD(statics_only).doc("sweeps against static colliders alone");
    JAGE_FIELD(drawn_on_ground).doc("draws the object and what hangs below it lower by `skin`, so its feet stand on the ground; off for a model that is lowered by hand");
    JAGE_FIELD(facing).doc("Velocity turns the character the way it goes, so a turn out of a run waits for the end of the brake; Wish the way the input asks for, from the first step and at most 90 degrees in one");
    JAGE_FIELD(planar_velocity).read_only().predicted().owner_only().doc("m/s on the horizontal plane");
    JAGE_FIELD(vertical_velocity).read_only().predicted().owner_only().doc("m/s, up positive");
    JAGE_FIELD(grounded).read_only().predicted().owner_only().doc("standing on a walkable floor");
    JAGE_FIELD(pinched).read_only().doc("caught between opposing colliders it does not fit between: it keeps its footing and overlaps the rest; a game decides on pinch_body and pinch_depth");
    JAGE_FIELD(pinch_floor).read_only().doc("pinched: the floor holding it");
    JAGE_FIELD(pinch_body).read_only().doc("pinched: the body it overlaps deepest (a ceiling, a door, another character's body)");
    JAGE_FIELD(pinch_depth).read_only().doc("pinched: how deep it overlaps that body, metres");
    JAGE_FIELD(ground_normal).read_only().predicted().owner_only().doc("the floor's normal");
    JAGE_FIELD(ground).read_only().predicted().doc("the body it stands on; every client receives it to draw a rider on its carrier (manual 27)");
    JAGE_FIELD(ground_local).read_only().predicted().owner_only().doc("its position in the ground body's space");
    JAGE_FIELD(velocity).read_only().doc("m/s over the last step");
    JAGE_FIELD(yaw).predicted().owner_only().period(360).doc("facing in degrees about +y");
    JAGE_FIELD(ground_material).read_only().predicted().owner_only().doc("the physics material it stands on: the ground collider's, the static record's or the terrain quad's");
    JAGE_FIELD(ground_terrain).read_only().predicted().owner_only().doc("it stands on terrain; the terrain's materials under it blend by the quads around it");
    JAGE_FIELD(landings).read_only().predicted().owner_only().doc("rises by one each step grounded turns true");
    JAGE_FIELD(land_speed).read_only().predicted().owner_only().doc("m/s downwards at the last landing");
    JAGE_FIELD(carrier).read_only().predicted().doc("in the air: the moving body it left, whose motion it keeps until it lands; every client receives it to draw a rider in its carrier's frame (manual 27)");
    JAGE_FIELD(carried_velocity).read_only().predicted().owner_only().doc("m/s in the world it keeps from the carrier it left; on other ground until that ran out at `acceleration`");
}
// Version 1 stood 1.9063746 m high where nothing said otherwise.
JAGE_MIGRATION(CharacterMotor, 1)(jage::core::json::Value& v) {
    if (v.find("height") == nullptr) v.set("height", jage::core::json::Value(static_cast<double>(1.9063746f)));
}
// Up to version 2 the picture stood the skin above the ground, and a model may be lowered by hand for it.
JAGE_MIGRATION(CharacterMotor, 2)(jage::core::json::Value& v) {
    if (v.find("drawn_on_ground") == nullptr) v.set("drawn_on_ground", jage::core::json::Value(false));
}
JAGE_STRUCT_IMPL(MotorInput, 1) {
    b.doc("one step's input of a character motor");
    JAGE_FIELD(x).range(-1, 1).doc("towards the heading's left: +1 moves along +X at yaw 0, so a stick pushed right sends -1 (manual 35)");
    JAGE_FIELD(y).range(-1, 1).doc("stick forward");
    JAGE_FIELD(yaw).doc("the camera's yaw the stick is relative to, degrees");
    JAGE_FIELD(gait).doc("Idle, Walk, Run or Sprint");
    JAGE_FIELD(jump).doc("jump when grounded");
    JAGE_FIELD(speed_bonus).doc("speed times (1 + bonus)");
    JAGE_FIELD(jump_bonus).doc("jump velocity times sqrt(1 + bonus)");
    JAGE_FIELD(turn_side).range(-1, 1).doc("the way round a turn of more than 90 degrees takes, as the side of the take that shows it: above 0 the yaw rises, below 0 it falls, 0 takes the shorter way");
}

namespace jage::physics {
namespace {

using namespace detail;

constexpr float kPutElsewhere = 0.5f;  // metres

struct Probe { bool hit = false; float gap = 0; Vec3 normal{0, 1, 0}; ecs::Entity body{}; std::uint64_t material = 0; bool terrain = false; };

double dbl(float v) { return static_cast<double>(v); }

// Where the motor's positions live: a Transform's, relative to the origin, or a WorldPosition's doubles in a flat world.
struct LocalPlace {
    using Pos = Vec3;
    using Moved = MoveResult;
    using Touch = Hit;
    static BodyState state(ecs::World& w, ecs::Entity e) { return body_state(w, e); }
    static Vec3 velocity(ecs::World& w, ecs::Entity e, Pos at) { return velocity_at(w, e, at); }
    static bool put(ecs::World& w, ecs::Entity e, Vec3 local, Pos& at) { return put_elsewhere(w, e, local, at); }
    static Pos plus(Pos p, JPH::Vec3 d) { return from_jolt(to_jolt(p) + d); }
    static Pos above(Pos p, float a, float b) { return {p.x, p.y + a + b, p.z}; }
    static Vec3 between(Pos to, Pos from) { return {to.x - from.x, to.y - from.y, to.z - from.z}; }
    static Moved move(ecs::World& w, Pos p, Vec3 d, const MoveSettings& ms, LightBodies& light) { return motor_move(w, p, d, ms, light); }
    static Moved carry(ecs::World& w, Pos p, Vec3 d, const MoveSettings& ms) { return detail::carry(w, p, d, ms); }
    static bool sweep_down(ecs::World& w, const QueryShape& s, Pos from, float length, Touch& h, const QueryFilter& f, LightBodies& light) { return motor_ground(w, s, from, length, h, f, light); }
    static Vec3 push(ecs::World& w, ecs::Entity who, Pos p, Vec3 velocity, const MoveSettings& ms, const LightBodies& light) { return push_light(w, who, p, velocity, ms, light); }
    static std::uint64_t material(ecs::World& w, const Touch& h) { return material_of(w, h).material; }
    static bool terrain(ecs::World& w, const Touch& h) { return is_terrain_hit(w, h); }
    static bool finite(Pos p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
};
struct WorldPlace {
    using Pos = Vec3d;
    using Moved = MoveResultWorld;
    using Touch = HitWorld;
    static BodyStateWorld state(ecs::World& w, ecs::Entity e) { return body_state_world(w, e); }
    static Vec3 velocity(ecs::World& w, ecs::Entity e, Pos at) { return velocity_at_world(w, e, at); }
    static bool put(ecs::World& w, ecs::Entity e, Vec3 local, Pos& at) { return put_elsewhere_world(w, e, local, at); }
    static Pos plus(Pos p, JPH::Vec3 d) { return {p.x + dbl(d.GetX()), p.y + dbl(d.GetY()), p.z + dbl(d.GetZ())}; }
    static Pos above(Pos p, float a, float b) { return {p.x, p.y + dbl(a + b), p.z}; }
    static Vec3 between(Pos to, Pos from) { return {static_cast<float>(to.x - from.x), static_cast<float>(to.y - from.y), static_cast<float>(to.z - from.z)}; }
    static Moved move(ecs::World& w, Pos p, Vec3 d, const MoveSettings& ms, LightBodies& light) { return motor_move_world(w, p, d, ms, light); }
    static Moved carry(ecs::World& w, Pos p, Vec3 d, const MoveSettings& ms) { return carry_world(w, p, d, ms); }
    static bool sweep_down(ecs::World& w, const QueryShape& s, Pos from, float length, Touch& h, const QueryFilter& f, LightBodies& light) { return motor_ground_world(w, s, from, dbl(length), h, f, light); }
    static Vec3 push(ecs::World& w, ecs::Entity who, Pos p, Vec3 velocity, const MoveSettings& ms, const LightBodies& light) { return push_light_world(w, who, p, velocity, ms, light); }
    static std::uint64_t material(ecs::World& w, const Touch& h) { return material_of_world(w, h).material; }
    static bool terrain(ecs::World& w, const Touch& h) { return terrain_hit_world(w, h); }
    static bool finite(Pos p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
};

JPH::Vec3 move_towards(JPH::Vec3 from, JPH::Vec3 to, float max_delta) {
    const JPH::Vec3 d = to - from;
    const float len = d.Length();
    return len <= max_delta || len == 0 ? to : from + d / len * max_delta;
}

// A non-finite input is no input; the stick stays within its square, the yaw within a turn, a bonus within -1 to 99.
MotorInput bounded(const MotorInput& input) noexcept {
    const auto finite_or_zero = [](float v) { return std::isfinite(v) ? v : 0.0f; };
    MotorInput in = input;
    in.x = std::clamp(finite_or_zero(input.x), -1.0f, 1.0f);
    in.y = std::clamp(finite_or_zero(input.y), -1.0f, 1.0f);
    in.yaw = std::fmod(finite_or_zero(input.yaw), 360.0f);
    in.speed_bonus = std::clamp(finite_or_zero(input.speed_bonus), -1.0f, 99.0f);
    in.jump_bonus = std::clamp(finite_or_zero(input.jump_bonus), -1.0f, 99.0f);
    in.turn_side = std::clamp(finite_or_zero(input.turn_side), -1.0f, 1.0f);
    in.control = std::clamp(finite_or_zero(input.control), 0.0f, 1.0f);
    in.push = {finite_or_zero(input.push.x), 0, finite_or_zero(input.push.z)};
    return in;
}

float wrap(float degrees) {
    while (degrees > 180) degrees -= 360;
    while (degrees < -180) degrees += 360;
    return degrees;
}

}  // namespace

Vec3 motor_wish(const CharacterMotor& m, const MotorInput& input) noexcept {
    const MotorInput in = bounded(input);
    const float speed = (in.gait == Gait::Walk ? m.walk_speed : in.gait == Gait::Sprint ? m.sprint_speed : in.gait == Gait::Idle ? 0.0f : m.run_speed) * (1 + in.speed_bonus);
    const float yaw = JPH::DegreesToRadians(in.yaw);
    const JPH::Vec3 stick(in.x, 0, in.y);
    JPH::Vec3 wish(stick.GetX() * JPH::Cos(yaw) + stick.GetZ() * JPH::Sin(yaw), 0, -stick.GetX() * JPH::Sin(yaw) + stick.GetZ() * JPH::Cos(yaw));
    if (wish.LengthSq() > 1) wish = wish.Normalized();
    return from_jolt(wish * (speed * in.control));
}

float motor_rate(const CharacterMotor& m, Vec3 planar, Vec3 wish) noexcept {
    const JPH::Vec3 has = to_jolt(planar), wants = to_jolt(wish);
    const float along = has.Dot(wants), had = has.LengthSq(), asked = wants.LengthSq();
    // a corner at a right angle and a change of direction at one speed are neither, whatever the last bit says
    const float own = along < 0 && along * along > 1e-4f * had * asked ? m.reversal : asked < 0.999f * had ? m.braking : 0;
    return own > 0 ? own : m.acceleration;
}

Vec3 motor_steer(const CharacterMotor& m, Vec3 planar, Vec3 wish, float dt) noexcept {
    return from_jolt(move_towards(to_jolt(planar), to_jolt(wish), motor_rate(m, planar, wish) * dt));
}

float motor_turn(const CharacterMotor& m, float yaw, Vec3 planar, Vec3 wish, float dt, float side) noexcept {
    const bool asked = m.facing == MotorFacing::Wish;
    const Vec3 towards = asked ? wish : planar;
    if (!(to_jolt(towards).LengthSq() > 0.01f)) return yaw;
    float diff = wrap(JPH::RadiansToDegrees(JPH::ATan2(towards.x, towards.z)) - yaw);
    if (diff * side < 0 && std::abs(diff) > 90) diff += side > 0 ? 360.0f : -360.0f;
    constexpr float kMost = 90;  // a frame between two steps knows the way round
    const float turn = asked ? std::min(m.turn_speed * dt, kMost) : m.turn_speed * dt;
    return wrap(yaw + std::clamp(diff, -turn, turn));
}

namespace {

// One step from `pos`, moved along; false when it left the finite numbers and the character stays where it stood. `plane` holds it in XY.
template <class Place>
bool step_from(ecs::World& world, ecs::Entity character, typename Place::Pos& pos, CharacterMotor* m, const MotorInput& in, float dt, const Body2D* plane = nullptr) {
    using Pos = typename Place::Pos;
    using Moved = typename Place::Moved;
    MoveSettings ms;
    ms.radius = m->radius;
    ms.height = std::max(m->height, 2 * m->radius);  // a capsule is no lower than its ball
    ms.max_slope = m->max_slope;
    ms.step_height = m->step_height;
    ms.ground_snap = 0;
    ms.skin = m->skin;
    ms.iterations = 4;
    ms.statics_only = m->statics_only;
    ms.filter.ignore = caster_of(world, character);
    ms.filter.ignore_below = parts_of(world, character);
    // what it stood on or left hangs below it now: it carries that and is not carried by it
    if (hangs_below(world, m->ground.id, ms.filter.ignore_below)) m->ground = {};
    if (hangs_below(world, m->carrier.id, ms.filter.ignore_below)) {
        m->carrier = {};
        m->carried_velocity = {};
    }
    const float min_floor = JPH::Cos(JPH::DegreesToRadians(m->max_slope));
    const JPH::Vec3 up = JPH::Vec3::sAxisY();
    if (plane) {
        ms.filter.plane_2d = ms.filter.motor_2d = true;
        ms.filter.foot_y = static_cast<float>(pos.y);
        ms.filter.pass_one_way = plane->drop_through;
    }
    Moved pinch;
    LightBodies light{.mass = m->mass, .ground = m->ground.id != 0 ? m->ground.id : m->carrier.id, .floor = min_floor, .met = false};
    float vy = m->vertical_velocity;
    const bool was_standing = m->grounded;
    JPH::Vec3 ground_velocity = JPH::Vec3::sZero();        // the ground's under it, by its last step
    float lifted = 0;                                      // the carry's speed upwards
    JPH::Vec3 kept = to_jolt(m->carried_velocity);
    if (plane) kept.SetZ(0);
    ecs::Entity left = m->carrier.id != 0 ? ecs::Entity::from_id(m->carrier.id) : ecs::Entity{};
    // the ground of the last step carries the character, through the ground (pushed out, it would slide down a leaning deck) and what pinches it
    if (m->ground.id != 0) {
        const ecs::Entity carrier = ecs::Entity::from_id(m->ground.id);
        const auto g = Place::state(world, carrier);
        if (g.exists) {
            const Pos now = Place::plus(g.position, to_jolt(g.rotation) * to_jolt(m->ground_local));
            const Vec3 carry = Place::between(now, pos);
            MoveSettings carried = ms;
            carried.filter.ignore_also = carrier;
            // further than the ground goes in a second, and further than the game put the ground: the game put the character there
            const auto apart = [&](Pos on) { return to_jolt(Place::between(on, pos)).Length() > kPutElsewhere + to_jolt(Place::velocity(world, carrier, now)).Length(); };
            Pos stood{};
            if (apart(now) && (!Place::put(world, carrier, m->ground_local, stood) || apart(stood))) {
                m->ground = {};
                kept = JPH::Vec3::sZero();
                left = {};
            } else {
                if (carry.x != 0 || carry.y != 0 || carry.z != 0) pos = Place::carry(world, pos, carry, carried).position;
                const JPH::Vec3 v = to_jolt(carry) / dt;
                lifted = v.GetY();
                if (keeps_motion(*m, v.Length())) ground_velocity = v;
            }
        }
    } else if (!was_standing && kept != JPH::Vec3::sZero()) {
        // in the air the carrier's motion goes on in place of its carry; what else it meets on the way stops it
        MoveSettings carried = ms;
        carried.filter.ignore_also = left;
        carried.filter.rise_2d = kept.GetY();
        const Moved r = Place::carry(world, pos, from_jolt(kept * dt), carried);
        const Vec3 went = Place::between(r.position, pos);
        if (r.hits > 0) kept = JPH::Vec3(went.x / dt, r.ceiling ? 0.0f : kept.GetY(), went.z / dt);
        if (r.ceiling) vy = std::min(vy, 0.0f);
        pos = r.position;
    }
    // what it brought along runs out against the ground it stands on
    JPH::Vec3 slip = JPH::Vec3::sZero();
    if (was_standing && kept != JPH::Vec3::sZero()) {
        slip = kept - ground_velocity;
        slip.SetY(0);
    }
    float rise = was_standing ? 0.0f : kept.GetY();
    bool elsewhere = false;                                // landed on something else than the carrier it left
    // its fall towards a body: its own on the carrier it left, the carrier's added on everything else
    const auto fall = [&](float v, ecs::Entity on) { return left.valid() && on == left ? v : v + rise; };
    const auto land = [&](ecs::Entity on) {
        if (left.valid() && on == left) return;
        rise = 0;
        elsewhere = true;
    };
    if (plane) pos.z = 0;
    const Pos before = pos;
    const float lift = m->step_height + 0.15f;
    auto probe = [&](Pos at, float snap) {
        Probe p;
        QueryShape capsule;
        capsule.kind = QueryShapeKind::Capsule;
        capsule.size = {2 * m->radius, ms.height, 2 * m->radius};
        typename Place::Touch h;
        QueryFilter f = ms.filter;
        if (m->statics_only) { f.kinematics = false; f.dynamics = false; }
        if (!Place::sweep_down(world, capsule, Place::above(at, lift, ms.height * 0.5f), lift + snap + 0.1f, h, f, light)) return p;
        p.hit = true;
        p.gap = static_cast<float>(h.distance) - lift;
        p.normal = h.normal;
        p.body = h.body;
        p.material = Place::material(world, h);
        p.terrain = Place::terrain(world, h);
        return p;
    };
    const Vec3 wish = motor_wish(*m, in);
    JPH::Vec3 planar = to_jolt(m->planar_velocity);
    if (plane) planar.SetZ(0);
    bool grounded = m->grounded, move_grounded = m->grounded;
    JPH::Vec3 normal = to_jolt(m->ground_normal);
    ecs::Entity ground = m->ground.id != 0 ? ecs::Entity::from_id(m->ground.id) : ecs::Entity{};
    const ecs::Entity stood_on = ground;
    std::uint64_t ground_material = m->ground_material.id;
    bool ground_terrain = m->ground_terrain;
    float land_speed = m->land_speed;
    bool jump = in.jump;
    float remaining = std::min(dt, 0.25f);
    while (remaining > 1e-7f) {
        const float sdt = std::min(remaining, kMotorSubStep);
        remaining -= sdt;
        if (plane) {
            ms.filter.foot_y = static_cast<float>(pos.y);
            ms.filter.rise_2d = vy + (was_standing ? lifted : rise);
            if (plane->drop_through) move_grounded = false;
        }
        const bool was_grounded = grounded;
        const float vy_before = vy;
        const Probe p = probe(pos, was_grounded ? m->ground_snap : m->air_snap);
        grounded = fall(vy, p.hit ? p.body : ground) <= 0 && (move_grounded || (p.hit && p.gap < (was_grounded ? m->ground_snap : m->air_snap)));
        const bool landed_first = grounded && !was_grounded;
        if (landed_first) {
            land_speed = std::max(0.0f, -fall(vy_before, p.body));
            land(p.body);
        }
        if (grounded) {
            vy = -2;
            if (p.hit) { normal = to_jolt(p.normal); ground = p.body; ground_material = p.material; ground_terrain = p.terrain; }
            if (jump) { vy = std::sqrt(2 * m->gravity * m->jump_height) * std::sqrt(1 + in.jump_bonus); grounded = false; jump = false; }
        }
        planar = to_jolt(motor_steer(*m, from_jolt(planar), wish, sdt));
        slip = move_towards(slip, JPH::Vec3::sZero(), m->acceleration * sdt);
        const JPH::Vec3 drive = planar + slip + to_jolt(in.push);
        JPH::Vec3 along = drive;
        if (grounded) {
            const JPH::Vec3 projected = drive - normal * drive.Dot(normal);
            along = projected.NormalizedOr(JPH::Vec3::sZero()) * drive.Length();
        }
        // the exact ballistic step with the terminal speed: the arc does not depend on the step length
        const float g = std::max(m->gravity, 1e-6f);
        const float most = std::max(0.0f, m->max_fall_speed + rise);  // against the carrier's motion, for its limit in the world
        const float t = std::min(sdt, std::max(0.0f, (vy + most) / g));
        const float dy = vy * t - 0.5f * g * t * t - most * (sdt - t);
        vy = std::max(-most, vy - g * sdt);
        const float vy_fall = vy;
        if (plane) ms.filter.rise_2d = std::max(ms.filter.rise_2d, dy / sdt + (was_standing ? lifted : rise));
        const Moved r = Place::move(world, pos, from_jolt(along * sdt + up * dy), ms, light);
        pos = r.position;
        if (plane) pos.z = 0;
        if (r.pinched) pinch = r;
        move_grounded = r.grounded;
        grounded = r.grounded && fall(vy, r.ground) <= 0;
        if (grounded) vy = std::min(vy, 0.0f);
        if (r.grounded) { normal = to_jolt(r.ground_normal); ground = r.ground; ground_material = r.ground_material; ground_terrain = r.ground_terrain; }
        if (r.ceiling && vy > 0) vy = 0;
        if (std::min(vy, vy + rise) <= 0) {
            const float snap = was_grounded ? m->ground_snap : m->air_snap;
            const Probe s = probe(pos, snap);
            if (s.hit && s.gap >= -0.08f && s.gap <= snap && fall(vy, s.body) <= 0) {
                // set down nearer than the skin without touching, it comes up to the skin; a fall ends there, give or take a cast's tolerance
                const bool low = !was_grounded && s.gap < m->skin - JPH::cDefaultCollisionTolerance;
                const Moved snapped = Place::move(world, pos, {0, low ? m->skin - s.gap : -(std::max(0.0f, s.gap) + 0.015f), 0}, ms, light);
                pos = snapped.position;
                if (snapped.pinched) pinch = snapped;
                grounded = true;
                normal = to_jolt(s.normal);
                ground = s.body;
                ground_material = s.material;
                ground_terrain = s.terrain;
                vy = -2;
            }
        }
        if (grounded && !was_grounded && !landed_first) {
            land_speed = std::max(0.0f, -fall(vy_fall, ground));
            land(ground);
        }
        if (!grounded) { ground = {}; ground_material = 0; ground_terrain = false; }
    }
    // what is lighter and flew into it goes back out, and takes it along by its share
    const JPH::Vec3 moving = to_jolt(Place::between(pos, before)) / dt + (was_standing ? ground_velocity : kept);
    JPH::Vec3 share = to_jolt(Place::push(world, character, pos, from_jolt(moving), ms, light));
    if (grounded) share.SetY(0);
    if (plane) share.SetZ(0);
    if (share != JPH::Vec3::sZero()) pos = Place::move(world, pos, from_jolt(share), ms, light).position;
    // a step that left the finite numbers (a bonus beyond any speed) stops the character where it stood
    if (!Place::finite(pos) || !std::isfinite(vy) || !std::isfinite(planar.GetX()) || !std::isfinite(planar.GetZ()) || !LocalPlace::finite(from_jolt(kept))) {
        m->planar_velocity = {};
        m->carrier = {};
        m->carried_velocity = {};
        m->vertical_velocity = 0;
        m->velocity = {};
        return false;
    }
    const float inv = 1 / dt;
    const Vec3 went = Place::between(pos, before);
    m->velocity = {went.x * inv, went.y * inv, went.z * inv};
    m->planar_velocity = from_jolt(planar);
    m->vertical_velocity = vy;
    m->grounded = grounded;
    // the last of the step's moves that was pinched
    m->pinched = pinch.pinched;
    m->pinch_floor = {pinch.pinch_floor.valid() ? pinch.pinch_floor.id() : 0};
    m->pinch_body = {pinch.pinch_body.valid() ? pinch.pinch_body.id() : 0};
    m->pinch_depth = pinch.pinch_depth;
    m->ground_normal = from_jolt(normal);
    m->ground = {ground.valid() ? ground.id() : 0};
    m->ground_material = {ground_material};
    m->ground_terrain = ground_terrain;
    if (grounded && !was_standing) {
        ++m->landings;
        m->land_speed = land_speed;
    }
    // off the body it stood on, into the air or onto another, it goes on as that one went and as it slid
    if (was_standing) {
        kept = !grounded || ground != stood_on || slip != JPH::Vec3::sZero() ? ground_velocity + slip : JPH::Vec3::sZero();
        left = ground_velocity != JPH::Vec3::sZero() ? stood_on : ecs::Entity{};
    } else {
        kept.SetY(rise);
        if (elsewhere) left = {};
    }
    if (grounded) {
        kept.SetY(0);
        left = {};
    }
    m->carrier = {left.valid() ? left.id() : 0};
    m->carried_velocity = from_jolt(kept);
    m->ground_local = {};
    if (ground.valid()) {
        const auto g = Place::state(world, ground);
        if (g.exists) m->ground_local = from_jolt(to_jolt(g.rotation).Conjugated() * to_jolt(Place::between(pos, g.position)));
        else m->ground = {};
    }
    if (plane) {
        m->velocity.z = m->ground_local.z = m->ground_normal.z = m->carried_velocity.z = 0;
        return true;
    }
    m->yaw = motor_turn(*m, m->yaw, from_jolt(planar), wish, dt, in.turn_side);
    return true;
}

}  // namespace

bool motor_step(ecs::World& world, ecs::Entity character, const MotorInput& input, float dt) {
    scene::Transform* tr = world.get<scene::Transform>(character);
    CharacterMotor* m = world.get<CharacterMotor>(character);
    if (tr == nullptr || m == nullptr || !world.component_enabled(character, ecs::type_id<CharacterMotor>())) return false;
    return motor_step(world, character, *tr, *m, input, dt);
}

bool motor_step(ecs::World& world, ecs::Entity character, scene::Transform& transform, CharacterMotor& motor, const MotorInput& input, float dt) {
    JAGE_PROFILE_ZONE("physics.motor", "physics");
    if (!(dt > 0)) return false;
    if (detail::mesh_waits.load(std::memory_order_acquire) != 0 && detail::awaiting_collider(world)) return true;
    const auto* plane = world.get_read<Body2D>(character);
    MotorInput in = bounded(input);
    if (plane) in.y = in.yaw = 0;
    const OriginFrame frame(world);
    const auto facing = [&] { return JPH::Quat::sRotation(JPH::Vec3::sAxisY(), JPH::DegreesToRadians(motor.yaw)); };
    scene::WorldPosition* wp = !world.has<ecs::Parent>(character) ? world.get<scene::WorldPosition>(character) : nullptr;
    const bool level = frame.turned() || plane != nullptr;  // Geodetic: the motor walks in the origin's level frame and the doubles follow, as a planar one's do
    if (plane != nullptr) {
        // the depth and the sprite's rotation are the game's
        Vec3 pos{transform.position.x, transform.position.y, 0};
        if (!step_from<LocalPlace>(world, character, pos, &motor, in, dt, plane)) return true;
        transform.position.x = pos.x;
        transform.position.y = pos.y;
    } else if (wp != nullptr && !level) {
        Vec3d pos = wp->ecef;
        if (!step_from<WorldPlace>(world, character, pos, &motor, in, dt)) return true;
        wp->ecef = pos;
        wp->rotation = from_jolt_d(facing());
        transform.position = frame.pos_to_local(pos);
    } else {
        Vec3 pos = transform.position;
        if (!step_from<LocalPlace>(world, character, pos, &motor, in, dt)) return true;
        transform.position = pos;
    }
    if (plane == nullptr) transform.rotation = from_jolt(facing());
    if (wp != nullptr && level && frame.names_world()) {
        wp->ecef = from_jolt_r(frame.pos_to_world(transform.position));
        wp->rotation = frame.active ? scene::to_world_rotation(frame.origin, wp->ecef, transform.rotation) : from_jolt_d(to_jolt(transform.rotation));
    }
    return true;
}

}  // namespace jage::physics
