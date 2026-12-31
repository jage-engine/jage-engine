#include "jage/character/third_person.hpp"
#include "jage/character/pace.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <memory>
#include <string_view>

#include "jage/animation/animator.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"

using jage::character::AirPhase;
using jage::character::MovePhase;
using jage::character::ThirdPerson;
using jage::character::ThirdPersonInput;
using jage::character::TraversalKind;

JAGE_ENUM(AirPhase, {"Ground", 0}, {"Jump", 1}, {"Fall", 2}, {"Land", 3});
JAGE_ENUM(MovePhase, {"Stand", 0}, {"Start", 1}, {"Go", 2}, {"Turn", 3}, {"Stop", 4}, {"TurnInPlace", 5}, {"Land", 6});
JAGE_ENUM(TraversalKind, {"None", 0}, {"Ledge", 1}, {"Vault", 2}, {"Mantle", 3}, {"Climb", 4}, {"Region", 5});

JAGE_COMPONENT_IMPL(ThirdPersonInput, 1) {
    b.doc("held stance requests sampled alongside CharacterCommand");
    JAGE_FIELD(crouch).doc("request the short capsule");
    JAGE_FIELD(armed).doc("face the view heading while moving independently");
}
JAGE_COMPONENT_IMPL(ThirdPerson, 1) {
    b.doc("third-person controller on a CharacterMotor with CharacterCommand and ThirdPersonInput (manual 35)");
    JAGE_FIELD(crouch_height).min(0).doc("crouched capsule height in metres, at least the diameter");
    JAGE_FIELD(crouch_speed).min(0).doc("crouched speed in metres per second, capped at walk speed, as a crouch volume's own is");
    JAGE_FIELD(reach).range(0, 3).doc("metres ahead to look for traversal on a forward jump, zero disables it");
    JAGE_FIELD(vault_height).range(0, 3).doc("maximum low vault or ledge rise in metres");
    JAGE_FIELD(mantle_height).range(0, 3).doc("maximum mantle rise in metres");
    JAGE_FIELD(climb_height).range(0, 3).doc("maximum traversable rise in metres");
    JAGE_FIELD(climb_speed).range(0, 100).doc("metres per second on a climb volume that names no speed of its own");
    JAGE_FIELD(movement_tags).doc("motion matcher tags for ordinary movement, zero leaves tag selection to the game");
    JAGE_FIELD(crouch_tags).doc("tags while crouched, zero inherits the gait's or movement_tags");
    JAGE_FIELD(armed_tags).doc("tags while armed and upright, zero inherits the gait's or movement_tags");
    JAGE_FIELD(air_tags).doc("tags from take-off to the end of the tick it lands in, before every other, zero keeps those of the ground");
    JAGE_FIELD(walk_tags).doc("tags while it moves at a walk, zero inherits movement_tags");
    JAGE_FIELD(run_tags).doc("tags while it moves at a run, zero inherits movement_tags");
    JAGE_FIELD(sprint_tags).doc("tags while it moves at a sprint, zero inherits movement_tags");
    JAGE_FIELD(start_tags).doc("the kind of a start, asked for beside the gait's tags when it starts below start_speed; a row with it is chosen at no other time, and for one gait alone where it has the gait's tag too; a start that plays goes on to its end; upright, zero asks for none");
    JAGE_FIELD(turn_tags).doc("the kind of a turn, asked for beside the gait's tags while the velocity and the wanted one are more than 45 degrees apart, before start_tags; its rows are chosen as those of start_tags; a turn that plays goes on until it is round; upright, zero asks for none");
    JAGE_FIELD(stop_tags).doc("the kind of a stop, asked for while it still moves by more than 0.5 m/s and no movement is asked for, for the gait it last went in; the gait's own rows are out then, unless it has no stop that goes the same way; a stop that plays goes on to its end; upright, zero asks for none");
    JAGE_FIELD(turn_in_place_tags).doc("the kind of a turn on the spot, asked for while the body stands and owes the capsule's facing, with what the view turns in the next half second, 22.5 degrees or more; it turns the drawn body and plays to its end, and another one is chosen where it leaves more than 90 degrees over; needs turn_limit; upright, zero asks for none");
    JAGE_FIELD(land_tags).doc("the kind of a landing, asked for in the tick of the ground contact beside the gait's tags, without a wish beside movement_tags too; it plays to its end unless a movement begins, ends or turns by more than 45 degrees; zero asks for none");
    JAGE_FIELD(heavy_land_tags).doc("the kind of a hard landing, asked for in place of land_tags where the ground contact comes at heavy_land_speed or faster; zero in either field: land_tags for every landing");
    JAGE_FIELD(heavy_land_speed).min(0).doc("m/s downwards at the ground contact from which a landing is a hard one; a fall of h metres ends at the root of 2 * gravity * h");
    JAGE_FIELD(fall_tags).doc("tags in place of air_tags from the tick in which the body falls; zero: air_tags for the whole flight");
    JAGE_FIELD(start_speed).min(0).doc("metres per second from which no start is chosen any more, zero sets no bound");
    JAGE_FIELD(turn_limit).range(0, 180).doc("degrees the drawn body may stand off the capsule's facing while a take turns it, zero draws it as the capsule faces, 180 sets no limit; needs CapsuleMotion and an Animator that applies root motion");
    JAGE_FIELD(turn_return).range(0, 10).doc("seconds in which the drawn body goes back to the capsule's facing");
    JAGE_FIELD(plant_feet).doc("enable FootLock and FootPlacement while supported");
    JAGE_FIELD(match_trajectory).doc("write the way the motor will go into MotionMatcher.trajectory, clear to let the game supply it");
    JAGE_FIELD(armed).read_only().predicted().doc("armed animation and view-facing stance");
    JAGE_FIELD(crouched).read_only().predicted().doc("the capsule is short, including under a low ceiling");
    JAGE_FIELD(gait).read_only().predicted().doc("0 idle, 1 walk, 2 run, 3 sprint");
    JAGE_FIELD(last_gait).read_only().predicted().doc("the gait of the last tick that asked for movement");
    JAGE_FIELD(air).read_only().predicted().doc("ground, rising, falling or first tick after landing");
    JAGE_FIELD(landings).read_only().predicted().doc("landings counted modulo 256, so an observer sees each one between two snapshots");
    JAGE_FIELD(landed_hard).read_only().predicted().doc("the last ground contact came at heavy_land_speed or faster, so the landing asks for heavy_land_tags with everyone who sees it");
    JAGE_FIELD(land_reaction).doc("a movement modifier a landing puts on the figure, the way it goes: its parts say from which strength it staggers or falls");
    JAGE_FIELD(land_from).range(0, 100).doc("m/s downwards at the ground contact that are strength 0; a fall of h metres comes at sqrt(2 g h)");
    JAGE_FIELD(land_to).range(0, 100).doc("m/s downwards at the ground contact that are strength 1");
    JAGE_FIELD(settles).read_only().predicted().doc("the character was placed and has found no ground yet: it counts as standing until it falls faster than 1.5 m/s");
    JAGE_FIELD(height).read_only().predicted().doc("swept capsule height this tick in metres: standing, crouched or tucked in a crossing");
    JAGE_FIELD(velocity).read_only().predicted().doc("resolved world motion in metres per second excluding support travel");
    JAGE_FIELD(planar).read_only().predicted().doc("the motor's own velocity in the plane after this tick, m/s in the world; zero while no motor step moves it");
    JAGE_FIELD(wish).read_only().predicted().doc("the velocity in the plane this tick's input asks the motor for, m/s in the world");
    JAGE_FIELD(turn).read_only().predicted().doc("degrees per second the view turns the armed body, smoothed over 0.1 s");
    JAGE_FIELD(wish_turn).read_only().predicted().doc("degrees per second an unarmed body's wish goes on turning at, as under a view that turns with the stick held; 0 while it has not turned one way for 0.3 s");
    JAGE_FIELD(wish_turns).read_only().predicted().owner_only().doc("degrees per second the wish turned at in each of the last four spans of 0.075 s, newest first: wish_turn comes from them");
    JAGE_FIELD(wish_turning).read_only().predicted().owner_only().doc("degrees the wish turned in the span that runs, its seconds so far, and those since the wish last turned");
    JAGE_FIELD(body_turn).read_only().predicted().interpolated().period(360).doc("degrees the drawn body stands turned from the capsule's facing");
    JAGE_FIELD(move).read_only().predicted().doc("Stand, Start out of standing, Go, Turn while the velocity still points elsewhere than the wish, Stop while it moves without one, TurnInPlace while it stands and turns by a take of turn_in_place_tags, or Land while a take of land_tags plays");
    JAGE_FIELD(taken).read_only().predicted().doc("a start or a turn of start_tags, turn_tags or turn_in_place_tags plays for the direction it was chosen for: no other one is offered to the search");
    JAGE_FIELD(taken_for).read_only().predicted().doc("degrees, the wanted heading the start or the turn was chosen for, against the view while armed; one more than 45 degrees away offers them anew");
    JAGE_FIELD(traversal).read_only().predicted().doc("current traversal, chosen from the measured obstacle; Region while it holds on to a climb volume");
    JAGE_FIELD(phase).read_only().predicted().doc("normalised traversal clip time; on a climb volume above 0 until the stick that took hold is let go; 0.5 without a traversal while the stick is still pushed towards the wall it left");
    JAGE_FIELD(start).read_only().predicted().owner_only().doc("contact position at the face where the rise begins, in the world's coordinates (as WorldPosition.ecef)");
    JAGE_FIELD(destination).read_only().predicted().owner_only().doc("supported landing at the measured height, in the world's coordinates; after a climb the way to the wall it left, a direction in them");
    JAGE_FIELD(crest).read_only().predicted().owner_only().doc("metres the crossing rises above its start");
}


namespace jage::character {
namespace {

using schema::Quat;
using schema::Vec3;
using animation::add;
using animation::sub;
using animation::mul;
using animation::length;
using physics::CharacterMotor;
using physics::Hit;
using physics::QueryFilter;
constexpr float kRadians = 0.01745329252f;
constexpr std::string_view kParameters[] = {"Speed", "MoveX", "MoveZ", "Gait", "Crouched", "Armed", "AirPhase", "Traversal", "TraversalPhase", "MoveY"};
static_assert(std::size(kParameters) == std::tuple_size_v<decltype(GraphParameters::Entry::index)>);

QueryFilter filter(ecs::World& w, ecs::Entity e, bool statics) {
    QueryFilter f;
    f.ignore = physics::caster_of(w, e);
    f.ignore_below = physics::parts_of(w, e);
    f.kinematics = f.dynamics = !statics;
    return f;
}

bool clear(ecs::World& w, const QueryFilter& f, const CharacterMotor& m, float height, Vec3 from, Vec3 to) {
    const Vec3 delta = sub(to, from);
    const float distance = length(delta);
    if (distance < 1e-6f) return true;
    const physics::QueryShape capsule{physics::QueryShapeKind::Capsule, {2 * m.radius, height, 2 * m.radius}, {}};
    from.y += height * 0.5f;
    Hit hit;
    return !physics::sweep(w, capsule, from, mul(delta, 1 / distance), distance, hit, f);
}

// True when the standing capsule fits above the short one at `feet`.
bool stands(ecs::World& w, ecs::Entity e, Vec3 feet, const CharacterMotor& m, float short_height) {
    if (!(short_height < m.height)) return true;
    physics::QueryShape head;
    head.size = {2 * m.radius, 2 * m.radius, 2 * m.radius};
    Hit hit;
    return !physics::sweep(w, head, add(feet, {0, short_height - m.radius, 0}), {0, 1, 0}, m.height - short_height, hit,
                           filter(w, e, m.statics_only));
}

// A crossing from `start` over `crest` to `destination`, kept in the world's coordinates.
void set_out(const ecs::World& w, ThirdPerson& s, Vec3 start, Vec3 destination, float crest) {
    s.start = scene::to_world(w, start);
    s.destination = scene::to_world(w, destination);
    s.crest = crest - start.y;
    s.phase = 0;
}

bool measure(ecs::World& w, ecs::Entity e, Vec3 feet, Vec3 ahead, const CharacterMotor& m, ThirdPerson& s, float tuck) {
    const float limit = std::clamp(s.climb_height, 0.0f, 3.0f);
    if (!(s.reach > 0 && limit > m.step_height)) return false;
    const QueryFilter f = filter(w, e, true);
    const float radius = m.radius + m.skin;
    const Vec3 takeoff = add(feet, {0, m.step_height, 0});
    Hit face;
    if (!physics::raycast(w, takeoff, ahead, std::min(s.reach, 3.0f), face, f) ||
        animation::dot(face.normal, ahead) > -0.75f) return false;
    float top = limit + 0.25f;
    if (Hit roof; physics::raycast(w, takeoff, {0, 1, 0}, top, roof, f)) top = std::min(top, m.step_height + roof.distance - m.skin);
    const Vec3 side{ahead.z, 0, -ahead.x};
    const float walkable = core::detmath::cosf(m.max_slope * kRadians);
    const auto floor = [&](Vec3 at, Hit& h) {
        at.y = feet.y + top;
        return physics::raycast(w, at, {0, -1, 0}, top + m.ground_snap, h, f) && h.distance > 0 && h.normal.y >= walkable;
    };
    const auto point = [&](float depth) { return add(feet, mul(ahead, face.distance + depth)); };
    Hit lip;
    if (!floor(point(0.06f), lip)) return false;
    const float rise = lip.point.y - feet.y;
    if (!(rise > m.step_height && rise <= limit)) return false;
    const auto supported = [&](Vec3 at, float height, float span) {
        for (const Vec3 offset : {Vec3{}, mul(side, radius), mul(side, -radius), mul(ahead, span), mul(ahead, -span)}) {
            Hit h;
            if (!floor(add(at, offset), h) || std::abs(h.point.y - height) > 0.06f) return false;
        }
        return true;
    };
    const bool low = rise <= s.vault_height;
    TraversalKind kind = low ? TraversalKind::Ledge : rise <= s.mantle_height ? TraversalKind::Mantle : TraversalKind::Climb;
    Vec3 goal = point(radius + 0.12f);
    goal.y = lip.point.y;
    if (low) {
        Hit far;
        const Vec3 beyond = point(1.0f + radius);
        if (floor(beyond, far) && std::abs(far.point.y - feet.y) <= m.step_height &&
            supported(beyond, far.point.y, radius) && supported(point(0.12f), lip.point.y, 0.05f)) {
            goal = far.point;
            kind = TraversalKind::Vault;
        }
    }
    if (!supported(goal, goal.y, radius)) return false;
    goal.y += m.skin;
    const QueryFilter sweep = filter(w, e, m.statics_only);
    const Vec3 contact = add(feet, mul(ahead, std::max(0.0f, face.distance - radius)));
    if (Hit under; contact.x != feet.x || contact.z != feet.z) {
        if (!physics::raycast(w, add(contact, {0, m.step_height, 0}), {0, -1, 0}, m.step_height + m.ground_snap, under, sweep) ||
            !(under.distance > 0 && under.normal.y >= walkable)) return false;
    }
    const float crest = lip.point.y + std::max(m.skin, 0.14f);
    const Vec3 up{contact.x, crest, contact.z}, over{goal.x, crest, goal.z};
    if (!clear(w, sweep, m, m.height, feet, contact) || !clear(w, sweep, m, tuck, contact, up) ||
        !clear(w, sweep, m, tuck, up, over) || !clear(w, sweep, m, tuck, over, goal)) return false;
    s.traversal = kind;
    set_out(w, s, contact, goal, crest);
    return true;
}

struct Crossing {
    animation::Clip clip;
    animation::MotionWarp warp;
};

// Three root windows leave the capsule above the lip until it has crossed.
const Crossing& crossing() {
    static const Crossing instance = [] {
        Crossing c;
        c.clip.duration = 1;
        c.clip.settings.loop = false;
        c.clip.frames = 4;
        c.clip.motion = {{{}, {}}, {{0, 1, 0}, {}}, {{0, 1, 1}, {}}, {{0, 0, 1}, {}}};
        for (const auto* name : {"rise", "cross", "land"}) {
            auto& win = c.clip.warp.emplace_back();
            win.target = name;
            win.start = static_cast<float>(c.clip.warp.size() - 1) / 3;
            win.end = static_cast<float>(c.clip.warp.size()) / 3;
            for (float& v : win.min_scale) v = 0;
            for (float& v : win.max_scale) v = 8;
            animation::WarpTarget target;
            target.name = schema::intern(name);
            c.warp.targets.push_back(target);
        }
        return c;
    }();
    return instance;
}

void hold(CharacterMotor& m, ThirdPerson& s, scene::Transform& tr, Vec3 next, float dt) {
    m.velocity = mul(sub(next, tr.position), 1 / dt);
    tr.position = next;
    m.ground = {};
    m.ground_local = {};
    m.carrier = {};
    m.carried_velocity = {};
    m.vertical_velocity = 0;
    m.pinched = false;
    s.velocity = m.velocity;
}

// How far the body a character holds on to took its place since the last step.
Vec3 ride(ecs::World& w, const CharacterMotor& m, Vec3 at) {
    if (m.ground.id == 0) return {};
    const auto g = physics::body_state(w, ecs::Entity::from_id(m.ground.id));
    return g.exists ? sub(add(g.position, animation::qrotate(g.rotation, m.ground_local)), at) : Vec3{};
}

void hold_on(ecs::World& w, CharacterMotor& m, ecs::Entity body, Vec3 at) {
    m.ground = {};
    m.ground_local = {};
    if (!body.valid()) return;
    const auto g = physics::body_state(w, body);
    if (!g.exists) return;
    m.ground = {body.id()};
    m.ground_local = animation::qrotate(animation::qconj(g.rotation), sub(at, g.position));
}

// Off the body it held on to, whose last motion it keeps in the air as one it stood on.
void let_go(CharacterMotor& m, Vec3 along, float dt) {
    const Vec3 v = mul(along, 1 / dt);
    const bool moving = physics::keeps_motion(m, length(v));
    m.carrier = moving ? m.ground : schema::EntityRef{};
    m.carried_velocity = moving ? v : Vec3{};
    m.ground = {};
    m.ground_local = {};
}

bool cross(ecs::World& w, ecs::Entity e, scene::Transform& tr, CharacterMotor& m, ThirdPerson& s, float tuck, float dt) {
    const QueryFilter f = filter(w, e, m.statics_only);
    const Vec3 start = scene::to_local(w, s.start), destination = scene::to_local(w, s.destination);
    const Vec3 lead{start.x - tr.position.x, 0, start.z - tr.position.z};
    const float remaining = length(lead);
    // the way through the world's coordinates and back may cost a rounding
    if (s.phase == 0 && remaining > 1e-4f) {
        const float speed = std::clamp(length(Vec3{s.velocity.x, 0, s.velocity.z}), 1.8f, 6.0f);
        if (!(remaining < 3.5f)) return false;
        Vec3 next = remaining <= speed * dt ? start : add(tr.position, mul(lead, speed * dt / remaining));
        next.y = start.y;
        if (!clear(w, f, m, m.height, tr.position, next)) return false;
        hold(m, s, tr, next, dt);
        m.planar_velocity = {m.velocity.x, 0, m.velocity.z};
        s.air = AirPhase::Ground;
        s.height = m.height;
        return true;
    }
    const float rise = s.crest;
    const Vec3 span{destination.x - start.x, 0, destination.z - start.z};
    const float distance = length(span);
    if (!(distance > 0 && distance < 8 && rise > 0 && rise < 4)) return false;
    const Vec3 forward = mul(span, 1 / distance);
    const float duration = std::max(0.55f, std::max(distance / 1.8f, rise / 2.0f));
    const float phase = std::min(1.0f, s.phase + dt / duration);
    const Crossing& c = crossing();
    animation::MotionWarp warp = c.warp;
    const auto above = [](float y, float z) { return schema::Vec3d{0, static_cast<double>(y), static_cast<double>(z)}; };
    warp.targets[0].position = above(rise, 0);
    warp.targets[1].position = above(rise, distance);
    warp.targets[2].position = above(destination.y - start.y, distance);
    animation::WarpInput input;
    input.warp = &warp;
    const Vec3 root = animation::warped_root_motion(c.clip, 0, 0, phase, input).position;
    const Vec3 next = add(add(start, mul(forward, root.z)), {0, root.y, 0});
    if (length(sub(next, tr.position)) > dt * 7 + 0.001f || !clear(w, f, m, tuck, tr.position, next)) return false;
    hold(m, s, tr, next, dt);
    m.grounded = false;
    m.planar_velocity = {};
    s.phase = phase;
    s.air = root.y < rise && phase < 0.5f ? AirPhase::Jump : AirPhase::Fall;
    s.gait = 0;
    s.height = tuck;
    if (phase == 1) {
        s.traversal = TraversalKind::None;
        if (!stands(w, e, tr.position, m, tuck)) s.crouched = true;
    }
    return true;
}

// One step of a crossing; one that left a climb volume on a moving body goes along with that body.
bool advance(ecs::World& w, ecs::Entity e, scene::Transform& tr, CharacterMotor& m, ThirdPerson& s, float tuck, float dt) {
    const ecs::Entity on = !m.grounded && m.ground.id != 0 ? ecs::Entity::from_id(m.ground.id) : ecs::Entity{};
    if (!on.valid()) return cross(w, e, tr, m, s, tuck, dt);
    const Vec3 along = ride(w, m, tr.position);
    const auto before = tr;
    tr.position = add(tr.position, along);
    if (animation::dot(along, along) > 0) {
        const auto way = scene::to_world_direction(w, along);
        s.start = {s.start.x + way.x, s.start.y + way.y, s.start.z + way.z};
        s.destination = {s.destination.x + way.x, s.destination.y + way.y, s.destination.z + way.z};
    }
    if (cross(w, e, tr, m, s, tuck, dt)) {
        hold_on(w, m, on, tr.position);
        return true;
    }
    tr = before;
    let_go(m, along, dt);
    return false;
}

float turned(float from, float to, float most) {
    const float way = std::remainder(to - from, 360.0f);
    return std::remainder(from + std::clamp(way, -most, most), 360.0f);
}

Vec3 level(Vec3 v) { return animation::normalize({v.x, 0, v.z}); }
float axis(float v) { return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f; }

constexpr float kSettle = 1.8f;    // m/s towards the place in front of the face
constexpr float kTake = 0.1f;      // how near the face takes hold
constexpr float kHeld = 0.5f;      // ThirdPerson::phase while the stick that took hold, or that let go, is still pushed
constexpr float kDescend = 1;      // the same on the way down from the top
constexpr float kMargin = 0.01f;   // more than a box's bounds and its own axes differ by rounding

// The way from a character's middle to where it hangs in front of the face.
float gap(const VolumeBox& v, const CharacterMotor& m, Vec3 local) { return v.half.z - local.z - m.radius - m.skin; }

// The volume of `mode` that rules at the feet; a climber's reaches above the top by what taking hold up there needs.
const VolumeBox* ruling(const VolumeSet& volumes, CharacterVolumeMode mode, Vec3 feet, const CharacterMotor& m, bool holding) {
    const VolumeBox* best = nullptr;
    const float slack = holding ? 0.02f : 0.0f, over = holding ? m.radius + m.step_height + kTake : 0.0f;
    const Vec3 middle = add(feet, {0, m.radius, 0});
    volumes.around(middle, 2 * slack + over + kMargin, [&](const VolumeBox& v) {
        if (v.rule.mode != mode) return;
        const Vec3 at = inside(v, middle);
        if (std::abs(at.x) > v.half.x + slack || std::abs(at.z) > v.half.z + slack || at.y < -v.half.y - slack || at.y > v.half.y + slack + over) return;
        if (!best || rules_before(v, *best, feet)) best = &v;
    });
    return best;
}

// Where the stick points in the world; nothing for one that rests.
Vec3 wished(const physics::MotorInput& in, Quat facing) {
    const Vec3 stick{axis(in.x), 0, axis(in.y)};
    return animation::dot(stick, stick) < 0.25f ? Vec3{} : animation::qrotate(facing, animation::normalize(stick));
}

// Off the face the stick pushes it against, which takes hold of none again until it is let go or turned away.
void part(const ecs::World& w, ThirdPerson& s, const VolumeBox& v) {
    s.traversal = TraversalKind::None;
    s.phase = kHeld;
    s.destination = scene::to_world_direction(w, level(v.ahead));
}

// Takes hold of a climb volume: pushed against its face, or walked out over its top edge.
bool take_hold(ecs::World& w, ecs::Entity e, const scene::Transform& tr, const CharacterMotor& m, ThirdPerson& s,
               const physics::MotorInput& in, Quat facing, const VolumeSet& volumes, float short_height) {
    const Vec3 wish = wished(in, facing), feet = tr.position;
    if (animation::dot(wish, wish) == 0) return false;
    const VolumeBox* best = nullptr;
    bool descend = false;
    volumes.around(feet, std::max(m.radius, m.step_height) + kMargin, [&](const VolumeBox& v) {
        if (v.rule.mode != CharacterVolumeMode::Climb || v.up.y < 0.3f) return;
        const Vec3 at = inside(v, feet);
        if (std::abs(at.x) > v.half.x || std::abs(at.z) > v.half.z) return;
        const float push = animation::dot(wish, level(v.ahead)), top = v.half.y - at.y;
        const bool down = m.grounded && v.rule.exit_top && push < -0.5f && std::abs(top) <= m.step_height;
        bool up = push > 0.5f && top > m.radius + m.step_height && at.y + m.radius >= -v.half.y;
        if (up && gap(v, m, at) > kTake) {
            Hit face;
            const physics::QueryShape capsule{physics::QueryShapeKind::Capsule, {2 * m.radius, m.height, 2 * m.radius}, {}};
            up = physics::sweep(w, capsule, add(feet, {0, m.height * 0.5f + m.step_height, 0}), level(v.ahead), kTake + m.skin, face, filter(w, e, m.statics_only)) &&
                 animation::dot(face.normal, level(v.ahead)) < -0.7f;
        }
        if (!(up || down) || (best && !rules_before(v, *best, feet))) return;
        best = &v;
        descend = down;
    });
    if (!best || (s.crouched && !stands(w, e, feet, m, short_height))) return false;
    s.traversal = TraversalKind::Region;
    s.phase = descend ? kDescend : axis(in.y) > 0.5f ? 0.0f : kHeld;
    return true;
}

// The floor behind the top, within reach of the arms and with a free way onto it: set as a crossing from `at`.
bool mount(ecs::World& w, ecs::Entity e, const VolumeBox& v, Vec3 at, Vec3 local, const CharacterMotor& m, ThirdPerson& s, float tuck) {
    const Vec3 ahead = level(v.ahead), side{ahead.z, 0, -ahead.x};
    const float walkable = core::detmath::cosf(m.max_slope * kRadians), high = at.y + (v.half.y - local.y) * v.up.y + m.step_height + 0.25f;
    const QueryFilter f = filter(w, e, !v.body.valid());
    const auto floor = [&](Vec3 p, Hit& h) {
        p.y = high;
        if (!physics::raycast(w, p, {0, -1, 0}, 2 * m.step_height + 0.25f, h, f) || !(h.distance > 0 && h.normal.y >= walkable)) return false;
        const auto* body = w.alive(h.body) ? w.get_read<physics::RigidBody>(h.body) : nullptr;
        return !body || body->motion == physics::MotionType::Static || h.body == v.body;
    };
    const float radius = m.radius + m.skin;
    Hit landing;
    Vec3 goal = add(at, mul(ahead, v.half.z - local.z + radius + 0.12f));
    if (!floor(goal, landing) || landing.point.y - at.y > s.mantle_height) return false;
    goal.y = landing.point.y + m.skin;
    for (const Vec3 offset : {mul(side, radius), mul(side, -radius), mul(ahead, radius), mul(ahead, -radius)}) {
        Hit h;
        if (!floor(add(goal, offset), h) || std::abs(h.point.y - landing.point.y) > 0.06f) return false;
    }
    const float crest = std::max(landing.point.y, at.y) + std::max(m.skin, 0.14f);
    const Vec3 up{at.x, crest, at.z}, over{goal.x, crest, goal.z};
    const QueryFilter sweep = filter(w, e, m.statics_only);
    if (!clear(w, sweep, m, tuck, at, up) || !clear(w, sweep, m, tuck, up, over) || !clear(w, sweep, m, tuck, over, goal)) return false;
    s.traversal = TraversalKind::Climb;
    set_out(w, s, at, goal, crest);
    return true;
}

// One step on a climb volume; false once it let go, with the motor ready for its own step.
bool climb(ecs::World& w, ecs::Entity e, scene::Transform& tr, CharacterMotor& m, ThirdPerson& s, bool drop,
           physics::MotorInput& in, const VolumeSet& volumes, float tuck, float dt) {
    const bool jump = in.jump;
    in.jump = false;
    const Vec3 along = ride(w, m, tr.position), from = add(tr.position, along);
    const QueryFilter f = filter(w, e, m.statics_only);
    QueryFilter carried = f;
    if (m.ground.id != 0) carried.ignore_also = ecs::Entity::from_id(m.ground.id);
    const VolumeBox* v = ruling(volumes, CharacterVolumeMode::Climb, from, m, true);
    const bool leap = v && jump && v->rule.exit_jump;
    if (!v || leap || (drop && v->rule.exit_drop) || !clear(w, carried, m, m.height, tr.position, from)) {
        let_go(m, along, dt);
        m.grounded = false;
        s.traversal = TraversalKind::None;
        s.phase = 0;
        if (leap || (v && drop && v->rule.exit_drop)) part(w, s, *v);
        if (leap) {
            m.planar_velocity = mul(level(v->ahead), -m.walk_speed);
            m.vertical_velocity = std::sqrt(2 * m.gravity * m.jump_height * std::max(0.0f, 1 + (std::isfinite(in.jump_bonus) ? in.jump_bonus : 0.0f)));
        }
        return false;
    }
    Vec3 at = from, local = inside(*v, at);
    const Vec3 ahead = level(v->ahead);
    // true when something stopped it short
    const auto go = [&](Vec3 way, float distance) {
        if (!(distance > 1e-6f)) return false;
        const physics::QueryShape capsule{physics::QueryShapeKind::Capsule, {2 * m.radius, m.height, 2 * m.radius}, {}};
        Hit hit;
        const bool met = physics::sweep(w, capsule, add(at, {0, m.height * 0.5f, 0}), way, distance + m.skin, hit, f);
        const float free = met ? std::clamp(hit.distance - m.skin, 0.0f, distance) : distance;
        at = add(at, mul(way, free));
        return free < distance;
    };
    float x = axis(in.x), y = axis(in.y);
    if (s.phase == kHeld && x * x + y * y < 0.1f) s.phase = 0;
    if (s.phase > 0) x = y = 0;
    if (const float push = std::sqrt(x * x + y * y); push > 1) { x /= push; y /= push; }
    const float bonus = std::isfinite(in.speed_bonus) ? std::clamp(in.speed_bonus, -1.0f, 99.0f) : 0.0f;
    const float speed = (v->rule.speed > 0 ? v->rule.speed : s.climb_speed) * (1 + bonus), settle = kSettle * dt;
    const float top = v->half.y - local.y, out = -gap(*v, m, local);
    bool pressed = true, landed = false;
    if (s.phase == kDescend) {
        // out in front of the face, then down until the arms reach the edge
        if (out > 0.01f) {
            if (go(mul(ahead, -1), std::min(settle, out))) s.phase = kHeld;
            pressed = false;
        } else if (go(mul(v->up, -1), std::min(std::max(speed, 0.5f) * dt, v->half.y + local.y)) || top >= std::min(s.mantle_height, 2 * v->half.y)) {
            s.phase = kHeld;
        }
    } else if (y > 0) {
        if (v->rule.exit_top && mount(w, e, *v, at, local, m, s, tuck)) {
            tr.position = at;
            m.grounded = false;
            hold_on(w, m, v->body, at);
            if (advance(w, e, tr, m, s, tuck, dt)) return true;
            m.grounded = false;
            s.traversal = TraversalKind::None;
            return false;
        }
        // past an overhang by backing off
        if (go(v->up, std::min(speed * y * dt, top - m.radius))) {
            (void)go(mul(ahead, -1), std::min(settle, v->half.z + local.z));
            pressed = false;
        }
    } else if (y < 0) {
        const float most = speed * -y * dt;
        landed = go(mul(v->up, -1), v->rule.exit_bottom ? most : std::min(most, local.y + m.radius + v->half.y)) && v->rule.exit_bottom;
    }
    if (landed) {
        Hit under;
        const physics::QueryShape foot{physics::QueryShapeKind::Sphere, {2 * m.radius, 2 * m.radius, 2 * m.radius}, {}};
        landed = physics::sweep(w, foot, add(at, {0, m.radius + m.skin, 0}), {0, -1, 0}, 3 * m.skin + m.air_snap, under, f) &&
                 under.normal.y >= core::detmath::cosf(m.max_slope * kRadians);
        if (landed) {
            tr.position = at;
            m.grounded = true;
            m.vertical_velocity = 0;
            m.planar_velocity = {};
            m.carrier = {};
            m.carried_velocity = {};
            hold_on(w, m, under.body, at);
            part(w, s, *v);
            return false;
        }
    }
    if (x != 0) {
        const Vec3 way = mul(v->side, x > 0 ? 1.0f : -1.0f);
        const float room = v->half.x - (x > 0 ? local.x : -local.x), most = speed * std::abs(x) * dt;
        (void)go(way, v->rule.exit_sides ? most : std::min(most, room));
    }
    if (pressed) {
        const float left = gap(*v, m, inside(*v, at));
        if (left > 0) (void)go(ahead, std::min(settle, left));
        else if (left < -0.01f) (void)go(mul(ahead, -1), std::min(settle, -left));
    }
    tr.position = from;
    hold(m, s, tr, at, dt);
    hold_on(w, m, v->body, at);
    m.grounded = false;
    m.planar_velocity = {};
    s.crouched = s.armed = false;
    s.air = AirPhase::Ground;
    s.gait = animation::dot(s.velocity, s.velocity) > 0.001f ? 1 : 0;
    s.height = m.height;
    m.yaw = turned(m.yaw, core::detmath::atan2f(ahead.x, ahead.z) / kRadians, m.turn_speed * dt);
    tr.rotation = animation::qaxis_angle({0, 1, 0}, m.yaw * kRadians);
    return true;
}

// A Collider on the root is the swept capsule: written only when it differs.
void fit_collider(ecs::World& w, ecs::Entity e, const CharacterMotor& m, float height) {
    const auto* c = w.get_read<physics::Collider>(e);
    if (!c) return;
    const float diameter = 2 * m.radius;
    if (c->shape == physics::ShapeKind::Capsule && c->size.x == diameter && c->size.y == height && c->size.z == diameter &&
        c->center.x == 0 && c->center.y == height * 0.5f && c->center.z == 0 && c->rotation.x == 0 && c->rotation.y == 0 &&
        c->rotation.z == 0 && c->rotation.w == 1) return;
    auto& out = *w.get<physics::Collider>(e);
    out.shape = physics::ShapeKind::Capsule;
    out.size = {diameter, height, diameter};
    out.center = {0, height * 0.5f, 0};
    out.rotation = {};
}

const std::array<int, 10>& indices(GraphParameters& cache, const std::shared_ptr<const animation::Definition>& def) {
    for (const auto& entry : cache.entries)
        if (!entry.definition.owner_before(def) && !def.owner_before(entry.definition)) return entry.index;
    std::erase_if(cache.entries, [](const GraphParameters::Entry& entry) { return entry.definition.expired(); });
    auto& entry = cache.entries.emplace_back();
    entry.definition = def;
    for (std::size_t i = 0; i < entry.index.size(); ++i) entry.index[i] = animation::parameter_index(*def, kParameters[i]);
    return entry.index;
}

void feed_distance(ecs::World& w, ecs::Entity e, animation::DistanceMatch& d, Vec3 position, const ThirdPerson& s, Vec3 before, float dt) {
    const auto* m = w.get_read<CharacterMotor>(e);
    if (!m || !(dt > 0)) return;
    d.braking = (m->braking > 0 ? m->braking : m->acceleration) * animation::pace_of(w, e).acceleration;
    d.gravity = m->gravity;
    const Vec3 planar{s.velocity.x, 0, s.velocity.z};
    d.start_distance = s.gait == 0 || !(animation::dot(planar, planar) > 0.001f) ? 0 : d.start_distance + length(planar) * dt;
    const Vec3 change{(s.velocity.x - before.x) / dt, 0, (s.velocity.z - before.z) / dt};
    // every change of the slope moves the resolved velocity: the turn follows the motor's own one unless something holds the character back
    constexpr float kFollows = 0.7f;
    const Vec3 own{(m->planar_velocity.x - d.planar_velocity.x) / dt, 0, (m->planar_velocity.z - d.planar_velocity.z) / dt};
    // more than the motor can do in a tick is no brake: a component just added, a crossing that ended
    const bool jumped = length(own) > 1.5f * std::max({m->acceleration, m->braking, m->reversal});
    d.turn_acceleration = jumped || length(planar) < kFollows * length(m->planar_velocity) ? change : own;
    d.planar_velocity = m->planar_velocity;
    if (s.traversal == TraversalKind::Region) d.ground_height = 0;
    else if (s.traversal != TraversalKind::None) d.ground_height = std::max(0.0f, position.y - scene::to_local(w, s.destination).y);
    else if (s.air == AirPhase::Ground || s.air == AirPhase::Land) d.ground_height = 0;
    else if (Hit below; physics::raycast(w, add(position, {0, m->radius, 0}), {0, -1, 0}, 100, below, filter(w, e, m->statics_only)))
        d.ground_height = std::max(0.0f, position.y - (below.point.y + m->skin));
}

bool probe() {
    ecs::World w;
    const auto floor = w.create<scene::Transform, physics::Collider>();
    w.get<scene::Transform>(floor)->position.y = -0.5f;
    w.get<physics::Collider>(floor)->size = {4, 1, 4};
    const auto e = w.create<scene::Transform, CharacterMotor, ThirdPerson>();
    physics::sync(w);
    auto& s = *w.get<ThirdPerson>(e);
    step(w, e, *w.get<scene::Transform>(e), *w.get<CharacterMotor>(e), s, {true, true}, {}, 1.0f / 60);
    const bool ok = s.crouched && s.armed && w.get<CharacterMotor>(e)->grounded && s.height == s.crouch_height;
    physics::release(w);
    return ok;
}
JAGE_TEST_SCENE_PROBE("third-person", "character", &probe);

// Degrees the short way round.
float shortest(float degrees) { return std::remainder(degrees, 360.0f); }

float smoothed_turn(float turn, float rate, float dt) {
    constexpr float kOver = 0.1f;
    const float next = turn + (rate - turn) * (dt / (dt + kOver));
    return rate == 0 && std::abs(next) < 1 ? 0 : next;
}

constexpr float kStill = 0.1f, kBrakes = 0.5f, kApart = 45.1f, kTurns = 0.5f, kOwes = 22.5f, kLooks = 0.5f, kSettles = 1.5f;  // m/s below which it stands, and below which no stop is chosen any more, degrees that make a turn (a keyboard's diagonal steers), degrees of a take that turns, degrees and seconds of the view's turn that ask for a turn on the spot, m/s a placed body may fall with and still stand

float heading(Vec3 v, float still) { return length(v) > kStill ? core::detmath::atan2f(v.x, v.z) / kRadians : still; }

constexpr float kSpan = 0.075f, kPause = 0.055f;  // seconds of a span, and the pause that ends a turn, longer than between two looks at 20 a second

// Notes what the wish turned in this tick: wish_turn is the mean of the middle two of four spans, 0 until all four turned one way.
// While it turns on at `rate`, another key's jump counts as that rate and not as a look.
void note_turn(ThirdPerson& s, schema::Vec4 t, Vec3 turning, float rate, float degrees, float dt) {
    const bool key = rate != 0 && std::abs(shortest(degrees - rate * dt)) >= 30;
    const bool turns = !key && std::abs(degrees) > 0.01f;
    turning = {turning.x + (key ? rate * dt : turns ? degrees : 0), turning.y + dt, turns ? 0 : turning.z + dt};
    if (turning.z > kPause || (!turns && turning.y == dt && t.x == 0)) return;
    // a span ends in a tick that turned: so one of a view read every other tick holds whole looks
    if (turns && turning.y >= kSpan) t = {turning.x / turning.y, t.x, t.y, t.z}, turning = {};
    s.wish_turns = t, s.wish_turning = turning;
    const float over = std::min(1.0f, turning.y / kSpan), mean = (t.x + t.y + t.z + t.w - std::max({t.x, t.y, t.z, t.w}) - std::min({t.x, t.y, t.z, t.w})) / 2, way = mean < 0 ? -1.0f : 1.0f;
    float least = std::abs(mean);
    for (const float span : {turning.x / kSpan + t.x * (1 - over), t.x * over + t.y * (1 - over), t.y * over + t.z * (1 - over), t.z * over + t.w * (1 - over)}) least = std::min(least, 2 * span * way);
    s.wish_turn = std::max(0.0f, least) * way;
}

// Degrees the drawn body goes to the wish: on with its take where that brings it nearer, the shorter way where it does not.
float way_to(const animation::TurnAhead& ahead, float asked) {
    const float over = shortest(asked - ahead.degrees);
    return ahead.ends && std::abs(over) < std::abs(asked) ? ahead.degrees + over : asked;
}

// Whether the velocity comes round to the wish another way than the drawn body goes; straight back is neither side.
bool crosses(float way, float comes) {
    return way * comes < 0 && std::abs(comes) > 10 && std::abs(comes) < 179;
}

bool apart(Vec3 planar, Vec3 wish) { return length(planar) > kStill && length(wish) > kStill && std::abs(shortest(heading(wish, 0) - heading(planar, 0))) >= kApart; }

bool on_foot(const ThirdPerson& s) {
    return !s.crouched && s.traversal == TraversalKind::None && (s.air == AirPhase::Ground || s.air == AirPhase::Land);
}

bool travels(Vec3 v) { return v.x * v.x + v.z * v.z > 0.001f; }

std::uint32_t tags_of(const ThirdPerson& s, std::uint8_t gait) {
    if (s.armed && !s.crouched && s.armed_tags) return s.armed_tags;
    const std::uint32_t gaits[] = {0, s.walk_tags, s.run_tags, s.sprint_tags};
    const auto own = gaits[std::min<std::uint8_t>(gait, 3)];
    return own ? own : s.movement_tags;
}

bool stops(const ThirdPerson& s) { return on_foot(s) && s.move != MovePhase::Land && s.stop_tags != 0 && (s.air == AirPhase::Ground || !s.air_tags) && travels(s.velocity) && !(length(s.wish) > kStill); }

std::uint32_t lands_by(const ThirdPerson& s) { return s.land_tags | (s.heavy_land_speed > 0 ? s.heavy_land_tags : 0); }
// The kind the last ground contact asks for.
std::uint32_t landing_of(const ThirdPerson& s) { return s.landed_hard && s.heavy_land_tags ? s.heavy_land_tags : s.land_tags; }

std::uint32_t tags_of(const ThirdPerson& s) {
    const std::uint32_t air = s.air == AirPhase::Fall && s.fall_tags ? s.fall_tags : s.air_tags;
    const bool flies = s.traversal == TraversalKind::None && s.air != AirPhase::Ground;
    if (s.move == MovePhase::Land && on_foot(s)) return tags_of(s, s.gait) | (length(s.wish) > kStill ? 0 : s.movement_tags) | (s.taken ? 0 : landing_of(s));
    if (flies && air) return air;
    if (s.crouched && s.crouch_tags) return s.crouch_tags;
    if (stops(s)) return tags_of(s, s.last_gait) | (s.taken || !(length(s.planar) > kBrakes) ? 0 : s.stop_tags);
    const std::uint32_t own = tags_of(s, s.gait);
    if (on_foot(s)) {
        const float speed = length(s.planar);
        if (s.taken) return own;
        if (s.move == MovePhase::Turn && (!(speed > kStill) || apart(s.planar, s.wish))) return own | s.turn_tags;
        if (s.move == MovePhase::TurnInPlace) return own | s.turn_in_place_tags;
        if (s.move == MovePhase::Start && (!(s.start_speed > 0) || speed < s.start_speed)) return own | s.start_tags;
    }
    return own;
}

// A start, a turn and a stop that play go on to their end where none is chosen any more, a turn and a stop in every gait.
std::uint32_t playing_tags_of(const ThirdPerson& s) {
    if (!on_foot(s)) return 0;
    if (s.move == MovePhase::Start) return s.start_tags;
    const std::uint32_t kind = s.move == MovePhase::Turn ? s.turn_tags : s.move == MovePhase::Stop ? s.stop_tags : s.move == MovePhase::TurnInPlace ? s.turn_in_place_tags : s.move == MovePhase::Land ? lands_by(s) : 0;
    return kind ? kind | s.movement_tags | s.walk_tags | s.run_tags | s.sprint_tags | s.armed_tags : 0;
}

// What the world takes off the motor's velocity stays taken off: a wall all of it in one direction, a slope a share.
struct Held {
    Vec3 along{};
    float share = 0;
    Vec3 left_of(Vec3 v) const {
        const float in = animation::dot(v, along);
        return in > 0 ? sub(v, mul(along, in * share)) : v;
    }
};
Held held_back(Vec3 planar, Vec3 resolved, float noise) {
    const Vec3 lost = sub(planar, resolved);
    const float size = length(lost);
    if (!(size > noise)) return {};
    const Vec3 along = mul(lost, 1 / size);
    const float in = animation::dot(planar, along);
    return in > 0.99f * size ? Held{along, std::min(1.0f, size / in)} : Held{};
}

Vec3 spun(Vec3 v, float degrees) {
    double s = 0, c = 1;
    core::detmath::sincos(static_cast<double>(degrees * kRadians), s, c);
    const auto sine = static_cast<float>(s), cosine = static_cast<float>(c);
    return {v.x * cosine + v.z * sine, 0, v.z * cosine - v.x * sine};
}

// The motor's own rules tick by tick from here to the database's horizons, in the drawn body's frame; a steady run adds nothing to its velocity.
void walk_ahead(animation::MotionMatcher& matcher, const ThirdPerson& s, const CharacterMotor* m, const animation::MovePace& pace, Quat rotation, Vec3 local, float side, float dt) {
    constexpr float kFarthest = 5, kStraight = 0.01f;
    auto at = animation::pose_horizons(matcher.database.id);
    std::sort(at.begin(), at.end());
    // a turn's own take goes for where the wish points now: a swing may end in the next tick
    const bool chooses = s.move == MovePhase::Turn && s.turn_tags != 0;
    const float turn = m && s.armed ? s.turn : 0, round = m && !s.armed && !chooses ? s.wish_turn : 0;
    CharacterMotor motor = m ? *m : CharacterMotor{};
    pace_motor(motor, pace);
    const bool wishes = m && !s.armed && motor.facing == physics::MotorFacing::Wish;
    motor.facing = physics::MotorFacing::Velocity;
    const auto flat = [&](Vec3 v) {
        const Vec3 b = animation::qrotate(animation::qconj(rotation), v);
        return m ? Vec3{b.x, 0, b.z} : Vec3{};
    };
    const float tick = std::clamp(std::isfinite(dt) ? dt : 0, 1.0f / 240, 0.25f);
    const Vec3 asked = flat(s.wish);
    const float let_go = std::abs(s.body_turn) >= kApart || (s.taken && s.move == MovePhase::Stop) ? -s.body_turn : 0;  // a turn let go asks for the capsule's facing, a run for its own
    const float owed = s.move == MovePhase::TurnInPlace ? -s.body_turn : 0;
    Vec3 planar = flat(s.planar), wish = asked, gone{};
    float facing = 0, rounded = 0;
    // the tick's velocity is the mean of its sub-steps, the motor's the last one's
    const float lead = 0.5f * std::max(0.0f, tick - physics::kMotorSubStep), noise = 0.05f + physics::motor_rate(motor, planar, wish) * lead;
    const Vec3 mean = add(planar, sub(planar, physics::motor_steer(motor, planar, wish, lead)));
    const Held held = held_back(mean, {local.x, 0, local.z}, noise);
    const Vec3 now = held.left_of(planar);
    const bool steady = planar.x == wish.x && planar.z == wish.z;
    if (!steady && length(Vec3{local.x - now.x, 0, local.z - now.z}) <= noise) local = now;
    matcher.trajectory.clear();
    std::size_t next = 0;
    for (float time = 0; next < at.size(); time += tick) {
        const Vec3 from = gone, had = planar;
        const float looked = facing;
        if (s.armed) {
            facing = std::clamp(facing + turn * tick, -180.0f, 180.0f);
            if (facing != looked) wish = spun(asked, facing);
        } else if (round != 0) {
            rounded = shortest(rounded + round * tick);
            wish = spun(asked, rounded);
        }
        for (float left = tick; left > 1e-7f;) {
            const float sdt = std::min(left, physics::kMotorSubStep);
            left -= sdt;
            planar = physics::motor_steer(motor, planar, wish, sdt);
            gone = add(gone, mul(sub(held.left_of(planar), now), sdt));
        }
        if (!s.armed && m && !(wishes && !(length(wish) > kStill))) {
            const float turned_to = physics::motor_turn(motor, facing, planar, wish, tick, side);
            if (std::abs(shortest(turned_to - facing)) > kStraight) facing = turned_to;
        }
        const bool settled = (round == 0 && planar.x == had.x && planar.z == had.z && facing == looked) || time >= kFarthest;
        for (; next < at.size() && (settled || at[next] <= time + tick); ++next) {
            const float t = at[next], u = (t - time) / tick;
            // a take that turns starts with the brake: the farthest point asks for the wanted facing, the nearer ones go the way of the velocity
            const float wanted = wishes && next + 1 == at.size() ? heading(wish, let_go) : facing;
            if (owed != 0) {
                matcher.trajectory.push_back({t, {}, std::clamp(looked + (facing - looked) * u + owed * (t / std::max(at.back(), 1e-3f)), -180.0f, 180.0f)});
                continue;
            }
            const float faces = wanted == facing ? looked + shortest(facing - looked) * u : std::abs(wanted) > kStraight ? wanted : 0;
            matcher.trajectory.push_back({t, {local.x * t + (from.x + (gone.x - from.x) * u), local.z * t + (from.z + (gone.z - from.z) * u)}, faces});
        }
    }
}

MovePhase next_move(MovePhase was, bool idle, bool rested, bool spins, bool lands, float start_speed, Vec3 planar, Vec3 wish, const animation::TurnAhead& ahead) {
    const float speed = length(planar), asked = length(wish);
    if (lands && !apart(planar, wish)) return MovePhase::Land;
    if (!(asked > kStill)) {
        if (speed > kStill) return MovePhase::Stop;
        if (spins) return MovePhase::TurnInPlace;
        return was == MovePhase::Stop && ahead.ends ? was : MovePhase::Stand;
    }
    if (apart(planar, wish)) return MovePhase::Turn;
    if (idle && (speed < start_speed || (rested && (was == MovePhase::Stand || was == MovePhase::Stop)))) return MovePhase::Start;
    if (was == MovePhase::Start && (speed < asked - kStill || ahead.ends)) return was;
    if (was == MovePhase::Turn && (!(speed > kStill) || (ahead.ends && std::abs(ahead.degrees) > kTurns))) return was;
    return MovePhase::Go;
}

float gone_back(float degrees, float over, float dt) { return std::abs(degrees) > 0.01f && over > 0 ? degrees * (over / (over + dt)) : 0; }

// Degrees the root of the playing take turned in this tick.
float root_turned(const ecs::World& w, ecs::Entity e, const animation::TurnAhead& ahead) {
    const auto* root = ahead.ends ? w.get_read<animation::RootMotion>(e) : nullptr;
    if (!root) return 0;
    const Vec3 front = animation::qrotate(root->delta_rotation, {0, 0, 1});
    return core::detmath::atan2f(front.x, front.z) / kRadians;
}

// The drawn body turns as the root of its take does; what the take leaves over against the wanted direction goes back over `turn_return`.
struct Way {
    float swung = 0, along = 0;  // degrees the velocity turned in the tick, and that it points off the capsule
};
constexpr float kBehind = 179.9f;  // the body is half round from the capsule at most, or it would change sides
constexpr float kThere = 10;       // degrees off the wish that count as there
float body_turned(const ecs::World& w, ecs::Entity e, const ThirdPerson& s, const animation::TurnAhead& ahead, float take, float stood, float capsule, float left, Way way, bool eases, bool begins, bool back, bool past, float dt) {
    if (!(s.turn_limit > 0) || !w.has<animation::CapsuleMotion>(e)) return 0;
    // the take of a start, a turn or a stop that begins answers in the next tick: until then the body keeps its heading
    const float held = shortest(stood - capsule);
    float next = begins ? held : eases ? shortest(way.along + gone_back(held + way.swung - way.along, s.turn_return, dt)) : gone_back(stood, s.turn_return, dt);
    if (ahead.ends && (std::abs(ahead.degrees) > kTurns || std::abs(take) > kTurns)) {
        float over = shortest(left - take - ahead.degrees);
        if (s.move == MovePhase::TurnInPlace && s.turn != 0) {  // a view that turns on makes up for a take that goes too far
            const float rest = over + s.turn * kLooks;
            over = over * s.turn < 0 && over * rest > 0 ? rest : 0;
        }
        next = stood + take - capsule + (over - gone_back(over, s.turn_return, dt));
        // a view passes round behind a body that stands
        next = s.move == MovePhase::TurnInPlace ? shortest(next) : std::clamp(next - (s.armed ? stood - capsule - shortest(stood - capsule) : 0), -kBehind, kBehind);
    } else if (back && held * left > 0 && shortest(held + left) * left > 0) {
        next = held;  // it stands between the capsule and the wish: the capsule comes back past it
    } else if (past && std::abs(shortest(left - shortest(next - held))) > std::abs(left)) {
        next = held;  // it waits at the wish and does not go back for what comes round to it
    }
    return std::clamp(next, -s.turn_limit, s.turn_limit);
}

// The kinds follow_crossing shows for a running Traversal action.
bool by_clip(TraversalKind k) { return k == TraversalKind::Ledge || k == TraversalKind::Vault || k == TraversalKind::Mantle; }

}  // namespace

void step(ecs::World& w, ecs::Entity e, scene::Transform& tr, CharacterMotor& m, ThirdPerson& s,
          const ThirdPersonInput& asks, physics::MotorInput in, float dt, const VolumeSet& volumes) {
    JAGE_PROFILE_ZONE("character.step", "character");
    if (!(dt > 0 && dt <= 0.25f && m.height >= 2 * m.radius && m.radius > 0)) return;
    // a climb, a vault or an aim writes the Transform alone: from the doubles' place, and they follow at every way out
    scene::lead_transform(w, e);
    const struct Follow {
        ecs::World& world;
        ecs::Entity root;
        ~Follow() { (void)scene::follow_transform(world, root); }
    } follow{w, e};
    const Paced paced(w, e, m, in);
    ThirdPersonInput stance = asks;
    stance.crouch = stance.crouch && paced.can(animation::MoveAbility::Crouch);
    const bool climbs = paced.can(animation::MoveAbility::Climb);
    bool grounded = m.grounded;
    const bool aimed = s.armed;
    const float turning = s.turn, turned_on = s.wish_turn, faced = m.yaw, stood = s.body_turn, asked = heading(s.wish, faced);
    const bool idle = !(length(s.wish) > kStill), rested = !(length(s.planar) > kStill), placed = s.height == 0, took = s.taken;
    const MovePhase moved = s.move;
    const Vec3 had = s.planar;
    const schema::Vec4 turns = s.wish_turns;
    const Vec3 turning_on = s.wish_turning;
    s.move = MovePhase::Go;
    s.planar = s.wish = {};
    s.turn = 0;
    s.wish_turn = 0, s.wish_turns = {}, s.wish_turning = {};
    s.body_turn = gone_back(stood, s.turn_return, dt);
    s.taken = false;
    const float yaw = std::isfinite(in.yaw) ? std::fmod(in.yaw, 360.0f) : 0;
    in.yaw = yaw;
    const auto facing = animation::qaxis_angle({0, 1, 0}, yaw * kRadians);
    const float short_height = std::clamp(s.crouch_height, 2 * m.radius, m.height);
    const VolumeBox* low = nullptr;
    const auto* clips = w.get_read<animation::Traversal>(e);
    const bool authored = clips != nullptr && clips->enabled;
    if (authored && by_clip(s.traversal)) s.traversal = TraversalKind::None;
    if (s.traversal == TraversalKind::None && s.phase == kHeld && !(animation::dot(wished(in, facing), scene::to_local_direction(w, s.destination)) > 0.5f)) s.phase = 0;
    if (s.traversal == TraversalKind::None && s.phase != kHeld && !stance.crouch && climbs && take_hold(w, e, tr, m, s, in, facing, volumes, short_height)) in.jump = false;
    if (s.traversal == TraversalKind::Region) {
        if (climb(w, e, tr, m, s, stance.crouch, in, volumes, short_height, dt)) {
            fit_collider(w, e, m, s.height);
            return;
        }
        grounded = m.grounded;
    }
    if (s.traversal == TraversalKind::None) {
        low = ruling(volumes, CharacterVolumeMode::Crouch, tr.position, m, false);
        const bool crouch = stance.crouch || low != nullptr;
        const bool rising = s.crouched && !crouch;
        s.crouched = crouch;
        if (rising) s.crouched = !stands(w, e, tr.position, m, short_height);
        s.armed = stance.armed;
        if (!authored && climbs && wants_crossing(m, s, stance, in)) {
            const Vec3 ahead = animation::qrotate(facing, animation::normalize({in.x, 0, in.y}));
            if (measure(w, e, tr.position, ahead, m, s, short_height)) {
                m.yaw = core::detmath::atan2f(ahead.x, ahead.z) / kRadians;
                tr.rotation = animation::qaxis_angle({0, 1, 0}, m.yaw * kRadians);
            }
        }
    }
    if (s.traversal != TraversalKind::None) {
        if (advance(w, e, tr, m, s, short_height, dt)) {
            fit_collider(w, e, m, s.height);
            return;
        }
        s.traversal = TraversalKind::None;
        s.phase = 0;
        in.jump = false;
    }
    if (s.phase != kHeld) s.phase = 0;
    in.jump = in.jump && paced.can(animation::MoveAbility::Jump);
    const float full_height = m.height, walk_speed = m.walk_speed;
    if (s.crouched) {
        m.height = short_height;
        m.walk_speed = paced.crouched(low && low->rule.speed > 0 ? low->rule.speed : s.crouch_speed);
        if (in.gait != physics::Gait::Idle) in.gait = physics::Gait::Walk;
        in.jump = false;
    }
    s.wish = physics::motor_wish(m, in);
    if (!idle && !s.armed && length(s.wish) > kStill) note_turn(s, turns, turning_on, turned_on, shortest(heading(s.wish, 0) - asked), dt);
    const bool wishes = m.facing == physics::MotorFacing::Wish;
    const auto ahead = wishes || s.turn_limit > 0 || (s.start_tags | s.turn_tags | s.stop_tags | s.turn_in_place_tags | lands_by(s)) != 0 ? animation::turn_ahead(w, e) : animation::TurnAhead{};
    const float take = root_turned(w, e, ahead);
    // a run with turns meets its velocity at the wish: the capsule does not turn on beyond it, and goes with the drawn body where the velocity comes round the other way
    const bool meets = s.turn_tags != 0 && !wishes && !s.armed && length(s.wish) > kStill && length(had) > kStill;
    const float rest = meets ? shortest(heading(s.wish, 0) - faced) : 0, comes = meets ? shortest(heading(s.wish, 0) - heading(had, 0)) : 0, before = shortest(comes - rest);
    bool leads = std::abs(rest) < std::abs(comes) - kTurns;
    float goes = rest;
    if (ahead.ends && (ahead.tags & (s.start_tags | s.turn_tags)) != 0 && !s.armed && length(s.wish) > kStill) {
        // to the drawn body and on with it, which leaves a take that was chosen for another wish
        const bool called_off = took && std::abs(shortest(heading(s.wish, 0) - s.taken_for)) >= kApart;
        const float way = stood + way_to(called_off ? animation::TurnAhead{} : ahead, shortest(heading(s.wish, 0) - faced - stood));
        in.turn_side = way > 0 ? 1.0f : way < 0 ? -1.0f : 0.0f;
        // once it has left the velocity that way it goes on: a stick that trembles about straight back changes the velocity's side
        if (meets && (leads || crosses(way, comes) || (std::abs(before) > kTurns && before * way > 0))) leads = true, goes = std::clamp(stood + take, std::min(way, 0.0f), std::max(way, 0.0f));
    }
    (void)physics::motor_step(w, e, tr, m, in, dt);
    s.planar = m.planar_velocity;
    m.height = full_height;
    m.walk_speed = walk_speed;
    if (leads) {
        m.yaw = shortest(faced + std::clamp(goes, -m.turn_speed * dt, m.turn_speed * dt));
        tr.rotation = animation::qaxis_angle({0, 1, 0}, m.yaw * kRadians);
    }
    if (s.armed) {
        if (aimed) s.turn = smoothed_turn(turning, std::clamp(shortest(yaw - faced) / dt, -m.turn_speed, m.turn_speed), dt);
        m.yaw = yaw;
        tr.rotation = facing;
    }
    const float over = shortest(m.yaw - faced - stood - take - ahead.degrees);
    const bool owes = s.turn_in_place_tags != 0 && s.turn_limit > 0 && m.grounded && !s.crouched && std::abs(over + s.turn * kLooks) >= kOwes;
    // a take is chosen once the body really lags, by more where one has just turned it and the view turns on
    const bool steps = moved == MovePhase::TurnInPlace && ahead.ends && (ahead.tags & s.turn_in_place_tags) != 0;
    const bool lags = owes && std::abs(over) >= (steps && std::abs(s.turn) * kLooks >= kOwes ? kApart : kOwes);
    // no take turns it nearer to the view: it goes round with the view
    const bool stepped = moved == MovePhase::TurnInPlace && !steps && took, bare = moved == MovePhase::TurnInPlace && !steps && !took;
    const bool spins = lags || steps || (bare && owes);
    // a drop of 0.11 m to the ground it was placed over is no fall
    const bool settles = (placed || s.settles) && (m.grounded || std::abs(m.vertical_velocity) < kSettles);
    s.settles = settles && !m.grounded;
    const bool touches = m.grounded && !grounded && !settles, still_lands = moved == MovePhase::Land && m.grounded && ahead.ends && (ahead.tags & lands_by(s)) != 0 && idle == !(length(s.wish) > kStill);
    if (touches) s.landed_hard = s.heavy_land_speed > 0 && m.land_speed >= s.heavy_land_speed;
    const bool lands = (still_lands || landing_of(s) != 0) && s.movement_tags != 0 && !s.crouched && ((touches && (length(s.wish) > kStill || !(length(s.planar) > kBrakes))) || still_lands);
    s.move = next_move(moved, idle, rested, spins, lands, s.start_speed, s.planar, s.wish, ahead);
    const bool spot = s.move == MovePhase::TurnInPlace, begins = s.move == MovePhase::Start || s.move == MovePhase::Turn || spot;
    const float course = heading(s.wish, m.yaw) - (s.armed ? m.yaw : 0), wanted = s.armed ? m.yaw : course;  // an armed body's is that against the view
    // of two takes that cost the same the first one stays: left and right of a turn straight back
    const bool plays = begins && s.move == moved && (ahead.tags & (spot ? s.turn_in_place_tags : s.move == MovePhase::Turn ? s.turn_tags : s.start_tags)) != 0;
    const bool through = spot && std::abs(ahead.degrees) <= kTurns && lags;
    const bool freed = plays && (spot ? through || std::abs(std::clamp(over + ahead.degrees + s.turn * kLooks, -180.0f, 180.0f) - ahead.degrees) >= 2 * kApart : std::abs(shortest(course - s.taken_for)) >= kApart || (s.move == MovePhase::Start && s.last_gait != static_cast<std::uint8_t>(in.gait)));
    const bool anew = begins && (freed || s.move != moved || (spot && stepped) || std::abs(shortest(course - asked + (s.armed ? faced : 0))) >= kApart);
    if (anew && (freed || s.turn_limit > 0 || wishes))
        if (auto* search = w.get<animation::MotionMatchState>(e)) search->search_cooldown = 0;
    const std::uint32_t whole = s.move == MovePhase::Stop ? s.stop_tags : s.move == MovePhase::Land ? lands_by(s) : 0;  // kinds that play to their end
    s.taken = (plays && !freed) || (s.move == moved && ahead.ends && (ahead.tags & whole) != 0);
    if (!s.taken) s.taken_for = begins ? shortest(course) : 0;
    // a run goes the way of its velocity, which comes round to the wish behind the capsule
    Way way;
    if (wishes && s.move == MovePhase::Go && length(had) > kStill && length(s.planar) > kStill) {
        const float most = m.turn_speed * dt;
        way = {std::clamp(shortest(heading(s.planar, 0) - heading(had, 0)), -most, most), shortest(heading(s.planar, 0) - m.yaw)};
    }
    const bool waits = owes && !lags && !bare && (s.move == MovePhase::Stand || spot);  // it keeps its heading until it lags enough
    const bool answers = waits || (spot && anew) || (!s.armed && (anew || (s.move == MovePhase::Stop && moved != s.move)));
    const float left = freed && !spot ? take + ahead.degrees : shortest(wanted - faced - stood);  // a take out of a run that is called off leaves nothing over
    // what the body follows, the velocity or the capsule, stands or comes round to the wish past it, or behind a body that is there
    const bool by_velocity = wishes && s.move == MovePhase::Go, turns_on = s.move == MovePhase::Turn;
    const float comes_on = by_velocity ? way.swung : shortest(m.yaw - faced), still = shortest(course - m.yaw - way.along) + comes_on;
    const float off = by_velocity ? shortest(faced + stood - m.yaw - way.along) + comes_on : stood;
    const bool stays = turns_on && std::abs(comes_on) < kTurns && std::abs(left) < kApart, passes_by = comes_on * still > 0 && (comes_on * off > 0 || std::abs(left) < kThere);
    const bool past = !s.armed && length(s.wish) > kStill && (stays || ((turns_on || s.move == MovePhase::Go) && passes_by));
    s.body_turn = body_turned(w, e, s, ahead, take, stood, shortest(m.yaw - faced), left, way, !s.armed && (begins || wishes), answers, !s.armed && turns_on, past, dt);
    s.air = settles ? AirPhase::Ground : m.grounded ? (grounded ? AirPhase::Ground : AirPhase::Land) : m.vertical_velocity > 0 ? AirPhase::Jump : AirPhase::Fall;
    if (s.air == AirPhase::Land) s.landings = static_cast<std::uint8_t>(s.landings + 1);
    s.velocity = m.velocity;
    // through the standstill of a turn it does not stand: the motor's own speed is zero too, at a wall it is not
    const bool passes = animation::dot(had, s.wish) < 0 && animation::dot(s.planar, s.wish) >= 0;
    const bool turns_back = length(s.wish) > kStill && (passes || (s.move == MovePhase::Turn && !(length(s.planar) > kStill)));
    s.gait = turns_back || travels(m.velocity) ? static_cast<std::uint8_t>(in.gait) : 0;
    if (length(s.wish) > kStill) s.last_gait = static_cast<std::uint8_t>(in.gait);
    s.height = s.crouched ? short_height : full_height;
    fit_collider(w, e, m, s.height);
}

bool wants_crossing(const CharacterMotor& m, const ThirdPerson& s, const ThirdPersonInput& stance, const physics::MotorInput& in) {
    return s.traversal == TraversalKind::None && m.grounded && in.jump && !s.crouched && !stance.crouch && in.y > 0.5f && std::abs(in.x) < in.y && m.jump_height > 0 && in.jump_bonus > -1 && in.speed_bonus > -1;
}

bool start_crossing(ecs::World& w, ecs::Entity e, const ThirdPersonInput& stance, const physics::MotorInput& in) {
    const auto* clips = w.get_read<animation::Traversal>(e);
    const auto* m = w.get_read<CharacterMotor>(e);
    const auto* s = w.get_read<ThirdPerson>(e);
    if (!clips || !clips->enabled || !m || !s || !animation::pace_of(w, e).can(animation::MoveAbility::Climb) || !wants_crossing(*m, *s, stance, in)) return false;
    const float yaw = std::isfinite(in.yaw) ? std::fmod(in.yaw, 360.0f) : 0;
    const Vec3 ahead = animation::qrotate(animation::qaxis_angle({0, 1, 0}, yaw * kRadians), Vec3{in.x, 0, in.y});
    return animation::start_traversal(w, e, ahead).action != animation::TraversalAction::None;
}

bool follow_crossing(ecs::World& w, ecs::Entity e, float dt) {
    const auto* t = w.get_read<animation::TraversalState>(e);
    if (!t || !t->active || t->state < 0 || !(dt > 0)) return false;
    const auto* a = w.get_read<animation::AnimatorState>(e);
    const auto* root = w.get_read<animation::RootMotion>(e);
    const auto* tr = w.get_read<scene::Transform>(e);
    if (!a || a->layers.empty() || !root || !tr || !w.has<ThirdPerson>(e)) return false;
    const auto& layer = a->layers[0];
    auto& s = *w.get<ThirdPerson>(e);
    s.traversal = t->action == animation::TraversalAction::Step ? TraversalKind::Ledge : t->action == animation::TraversalAction::Vault ? TraversalKind::Vault : TraversalKind::Mantle;
    s.phase = std::min(1.0f, static_cast<float>(core::normalized(layer.next == t->state ? layer.next_time : layer.time)));
    s.velocity = mul(animation::qrotate(animation::qmul(tr->rotation, animation::qconj(root->delta_rotation)), mul(tr->scale, root->delta_position)), 1 / dt);
    s.planar = s.wish = {};
    s.turn = 0;
    s.wish_turn = 0, s.wish_turns = {}, s.wish_turning = {};
    s.body_turn = gone_back(s.body_turn, s.turn_return, dt);
    s.move = MovePhase::Go;
    s.taken = false;
    s.air = t->landed ? AirPhase::Fall : AirPhase::Jump;
    s.gait = 0;
    s.crouched = false;
    return true;
}

bool land_reaction(const ThirdPerson& s, const CharacterMotor& m, LandReaction& out) noexcept {
    if (s.land_reaction.id == 0 || !(s.land_to > s.land_from) || !(m.land_speed > s.land_from)) return false;
    const float yaw = m.yaw * kRadians;
    out = {s.land_reaction.id, std::min(1.0f, (m.land_speed - s.land_from) / (s.land_to - s.land_from)),
           length(m.planar_velocity) > kStill ? level(m.planar_velocity) : Vec3{core::detmath::sinf(yaw), 0, core::detmath::cosf(yaw)}};
    return true;
}

namespace {
// How far a figure goes by itself and how far a reaction moves it.
struct Moved { animation::MovePace pace{}; Vec3 own{}; bool takes = false; };
Moved moved_by(const ecs::World& w, ecs::Entity e, Vec3 velocity) {
    Moved out{.own = velocity};
    const auto* moves = w.get_read<animation::MoveModifiers>(e);
    if (moves == nullptr) return out;
    out.pace = moves->pace;
    const float speed = length(moves->pace.push);
    if (!(speed > 0)) return out;
    const Vec3 way = level(moves->pace.push);
    out.own = sub(velocity, mul(way, std::clamp(animation::dot(velocity, way), 0.0f, speed)));  // a wall takes the push away
    out.takes = !moves->takes.empty() && w.has<animation::MotionMatcher>(e);
    return out;
}
// The path the matcher gets with the rest of a stagger's way on it: evenly slower to its end.
void push_ahead(animation::MotionMatcher& matcher, const animation::MovePace& pace, Quat body) {
    const float speed = length(pace.push), left = length(pace.way);
    if (!(speed > 0) || !(left > 0)) return;
    const Vec3 way = animation::qrotate(animation::qconj(body), pace.way);
    const float seconds = 2 * left / speed;
    for (auto& point : matcher.trajectory) {
        const float rest = 1 - std::min(1.0f, point.time / seconds), gone = 1 - rest * rest;
        point.position.x += way.x * gone;
        point.position.y += way.z * gone;
    }
}
}  // namespace

void drive_animation(ecs::World& w, ecs::Entity e, const ThirdPerson& s, float dt, GraphParameters& parameters) {
    namespace an = animation;
    const bool supported = s.air == AirPhase::Ground || s.air == AirPhase::Land;
    const bool approaching = s.traversal != TraversalKind::None && s.traversal != TraversalKind::Region && s.phase == 0 && s.air == AirPhase::Ground;
    const bool plant = s.plant_feet && supported && (s.traversal == TraversalKind::None || approaching);
    if (auto* lock = w.get<an::FootLock>(e)) lock->enabled = plant;
    if (auto* feet = w.get<an::FootPlacement>(e)) feet->enabled = plant;
    const Moved moved = moved_by(w, e, s.velocity);
    // a recorded take shows the whole way; without one the clips stay the figure's own and its feet step after the body
    const Vec3 velocity = moved.takes ? s.velocity : moved.own;
    Vec3 before = velocity;
    if (auto* capsule = w.get<an::CapsuleMotion>(e)) {
        before = capsule->velocity;
        capsule->velocity = velocity;
        capsule->previous_turn = capsule->turn;
        capsule->turn = s.body_turn;
    }
    const auto* tr = w.get_read<scene::Transform>(e);
    if (!tr) return;
    if (auto* match = w.get<an::DistanceMatch>(e)) feed_distance(w, e, *match, tr->position, s, before, dt);
    // the path and the graph's directions are the drawn body's
    const Quat body = s.body_turn == 0 ? tr->rotation : an::qmul(tr->rotation, an::qaxis_angle({0, 1, 0}, s.body_turn * kRadians));
    const Vec3 local = an::qrotate(an::qconj(body), velocity), own = an::qrotate(an::qconj(body), moved.own);
    if (s.movement_tags || s.match_trajectory) {
        if (auto* matcher = w.get<an::MotionMatcher>(e)) {
            if (s.movement_tags) {
                matcher->tag_mask = tags_of(s);
                matcher->playing_tags = playing_tags_of(s);
                matcher->kind_tags = s.start_tags | s.turn_tags | s.stop_tags | s.turn_in_place_tags | lands_by(s);
                const Vec3 asked = an::qrotate(an::qconj(body), s.wish);
                const float shorter = s.move == MovePhase::Turn && !s.taken && !s.armed ? shortest(heading({asked.x, 0, asked.z}, 0)) : 0;
                // round the side the capsule goes: straight back costs the same on both
                const float left = shorter != 0 ? shortest(shorter + s.body_turn) : 0, round = shorter != 0 ? left - s.body_turn : 0;
                const float most = std::abs(left) > 90 ? 180.0f : 150.0f;  // a capsule that is nearly there does not turn back for a take of the other hand
                const float turns = std::abs(round) <= 180 + kApart ? std::clamp(round, -most, most) : std::clamp(shorter, -most, most);
                const bool turned = std::abs(turns) >= kApart;  // a body that looks the wish's way already asks by the path alone
                if (s.move == MovePhase::Turn && !s.taken && !turned) {
                    matcher->playing_tags = 0;  // the turn that was called off does not go on
                    if (s.turn_limit > 0 && !s.armed && on_foot(s)) matcher->tag_mask = tags_of(s, s.gait);  // and none begins that would turn the body on
                }
                matcher->from_start = (s.move == MovePhase::Land || s.move == MovePhase::TurnInPlace) && !s.taken;
                matcher->asked_turn = s.move == MovePhase::TurnInPlace && !s.taken ? std::clamp(s.turn * kLooks - s.body_turn, -180.0f, 180.0f) : turned ? turns : 0;
                matcher->kinds_only = s.taken ? s.move != MovePhase::Start : (stops(s) && length(s.planar) > kBrakes) || s.move == MovePhase::TurnInPlace || s.move == MovePhase::Land || turned;
            }
            // the path turns round the side of the take that is asked for or plays
            const float side = s.movement_tags && matcher->asked_turn != 0 ? matcher->asked_turn : s.taken && (s.move == MovePhase::Turn || s.move == MovePhase::Start) ? way_to(an::turn_ahead(w, e), shortest(heading(an::qrotate(an::qconj(body), s.wish), 0))) : 0;
            if (s.match_trajectory) walk_ahead(*matcher, s, w.component_enabled(e, ecs::type_id<CharacterMotor>()) ? w.get_read<CharacterMotor>(e) : nullptr, moved.pace, body, own, side, dt);
            if (s.match_trajectory && moved.takes) push_ahead(*matcher, moved.pace, body);
        }
    }
    const auto* anim = w.get_read<an::Animator>(e);
    if (!anim || !anim->enabled || anim->graph.id == 0 || !w.has<an::AnimatorState>(e)) return;
    const auto def = an::definition_of(w, e);
    if (!def) return;
    auto& state = *w.get<an::AnimatorState>(e);
    const auto& index = indices(parameters, def);
    const float values[] = {std::sqrt(local.x * local.x + local.z * local.z), local.x, local.z, static_cast<float>(s.gait),
                            s.crouched ? 1.0f : 0.0f, s.armed ? 1.0f : 0.0f, static_cast<float>(s.air),
                            static_cast<float>(s.traversal), s.traversal == TraversalKind::None && s.phase == kHeld ? 0.0f : s.phase, s.velocity.y};
    for (std::size_t i = 0; i < index.size(); ++i) (void)an::set_parameter(*def, state, index[i], values[i]);
}

void expose_root_motion(ecs::Query& controllers) {
    const auto exposes = [](const animation::Animator& a) { return !a.apply_root_motion || a.root_motion_mode == animation::RootMotionMode::Expose; };
    for (auto& chunk : controllers.chunks()) {
        const auto* animators = static_cast<const animation::Animator*>(chunk.column_read(ecs::type_id<animation::Animator>()));
        if (!animators) continue;
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            if (!chunk.enabled(i) || exposes(animators[i])) continue;
            static_cast<animation::Animator*>(chunk.column(ecs::type_id<animation::Animator>()))[i].root_motion_mode = animation::RootMotionMode::Expose;
        }
    }
}

float stance_scale(const ecs::World& w, ecs::Entity e) {
    const auto* s = w.get_read<ThirdPerson>(e);
    const auto* m = w.get_read<CharacterMotor>(e);
    if (!s || !m || s->traversal != TraversalKind::None || !(s->height > 0) || !(m->height > 0)) return 1;
    return std::clamp(s->height / m->height, 0.0f, 1.0f);
}
}  // namespace jage::character
