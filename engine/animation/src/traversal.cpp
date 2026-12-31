// Traversal (manual chapter 32, "Traversal"): ledge and obstacle queries, the step, vault or mantle decision and its action.
#include "jage/animation/traversal.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/loop_time.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

using TraversalAction = jage::animation::TraversalAction;
using TraversalRefusal = jage::animation::TraversalRefusal;
using TraversalAnchor = jage::animation::TraversalAnchor;
using TraversalEventKind = jage::animation::TraversalEventKind;
using TraversalTarget = jage::animation::TraversalTarget;
using Traversal = jage::animation::Traversal;
using TraversalEvent = jage::animation::TraversalEvent;
using TraversalState = jage::animation::TraversalState;
using TraversalHold = jage::animation::TraversalHold;

JAGE_ENUM(TraversalAction, {"None", 0}, {"Step", 1}, {"Vault", 2}, {"Mantle", 3});
JAGE_ENUM(TraversalRefusal, {"None", 0}, {"NoObstacle", 1}, {"NotFacing", 2}, {"NotWalkable", 3}, {"TooLow", 4}, {"TooHigh", 5}, {"LowCeiling", 6}, {"Blocked", 7},
          {"NoLanding", 8}, {"NoRoom", 9}, {"OutOfReach", 10}, {"NoClip", 11}, {"Busy", 12}, {"Disabled", 13});
JAGE_ENUM(TraversalAnchor, {"Edge", 0}, {"Landing", 1});
JAGE_ENUM(TraversalEventKind, {"Started", 0}, {"Landed", 1}, {"Refused", 2}, {"Cancelled", 3}, {"Finished", 4});

JAGE_STRUCT_IMPL(TraversalTarget, 1) {
    JAGE_FIELD(action).doc("the action whose clip has the warp window");
    JAGE_FIELD(name).doc("the warp window's target name");
    JAGE_FIELD(anchor).doc("Edge: the near edge on the top; Landing: the ground behind a vaulted obstacle");
    JAGE_FIELD(offset).range(-10, 10).doc("metres in the edge's frame: x left, y up, z across the edge onto the top");
}
JAGE_COMPONENT_IMPL(Traversal, 1) {
    b.doc("a character's traversal settings: what its queries look for and the height bands of step, vault and mantle (manual 32)");
    JAGE_FIELD(enabled);
    JAGE_FIELD(reach).range(0.1, 10).doc("metres from the capsule's axis the face ray looks ahead");
    JAGE_FIELD(probe_height).range(0, 2).doc("the face ray's height above the feet");
    JAGE_FIELD(facing).range(0, 1).doc("the cosine of the largest angle between the look direction and the face's inward normal");
    JAGE_FIELD(max_slope).range(0, 89).doc("degrees a top or a landing may tilt and still be stood on");
    JAGE_FIELD(flatness).range(0, 1).doc("metres the top's samples may differ from its rise");
    JAGE_FIELD(stand_depth).range(0, 5).doc("metres of top beyond the edge a step or a mantle needs");
    JAGE_FIELD(step_min).range(0, 10).doc("the lowest top a step takes; lower is walked");
    JAGE_FIELD(step_max).range(0, 10);
    JAGE_FIELD(vault_min).range(0, 10);
    JAGE_FIELD(vault_max).range(0, 10);
    JAGE_FIELD(vault_depth).range(0, 10).doc("the deepest obstacle a vault crosses");
    JAGE_FIELD(landing_distance).range(0, 10).doc("metres behind a vaulted obstacle the landing is looked for");
    JAGE_FIELD(landing_drop).range(0, 10).doc("the landing lies within this height of the feet");
    JAGE_FIELD(mantle_min).range(0, 10);
    JAGE_FIELD(mantle_max).range(0, 10).doc("the highest top a mantle takes; higher is refused TooHigh");
    JAGE_FIELD(fade).range(0, 2).doc("seconds of the cross fade into the action's state");
    JAGE_FIELD(vault_clearance).range(0, 10).doc("free height over a vaulted top the body needs to cross it bent");
    JAGE_FIELD(step_state).doc("the animator state of a step; empty: Step");
    JAGE_FIELD(vault_state).doc("the animator state of a vault; empty: Vault");
    JAGE_FIELD(mantle_state).doc("the animator state of a mantle; empty: Mantle");
    JAGE_FIELD(radius).range(0, 5).doc("the capsule's radius; 0: the mover's CharacterMotor, else 0.28");
    JAGE_FIELD(height).range(0, 10).doc("the capsule's height; 0: the mover's CharacterMotor, else 1.8");
    JAGE_FIELD(statics_only).doc("the queries see static colliders alone");
    JAGE_FIELD(layers).doc("the physics layers the queries hit");
    JAGE_FIELD(targets).doc("the warp targets of the actions' clips in the edge's frame; empty: the defaults");
}
JAGE_STRUCT_IMPL(TraversalEvent, 1) {
    JAGE_FIELD(kind).doc("Started, Landed (the last warp target reached), Refused, Cancelled, Finished (the capsule handed back)");
    JAGE_FIELD(action);
    JAGE_FIELD(refusal);
}
JAGE_COMPONENT_IMPL(TraversalState, 1) {
    b.doc("the running traversal action, written by start_traversal and the traversal systems (manual 32)");
    JAGE_FIELD(action).predicted().read_only();
    JAGE_FIELD(active).predicted().read_only().doc("an action runs: the clip's root motion moves the capsule whatever the animator's apply_root_motion says");
    JAGE_FIELD(landed).predicted().owner_only().read_only().doc("the action's last warp target landed");
    JAGE_FIELD(body).predicted().owner_only().read_only().doc("the obstacle's body, whose end cancels the action; none: a streamed static block, or one that is no ghost after a rollback");
    JAGE_FIELD(carried).predicted().owner_only().read_only().doc("the body moves and carries the edge, the landing and the facing in its frame; off: they are in the world's coordinates, as a WorldPosition");
    JAGE_FIELD(stable_id).predicted().owner_only().read_only().doc("a static block's record");
    JAGE_FIELD(edge).predicted().owner_only().read_only().doc("the near edge on the top");
    JAGE_FIELD(landing).predicted().owner_only().read_only().doc("the landing behind a vaulted obstacle");
    JAGE_FIELD(facing).predicted().owner_only().read_only();
    JAGE_FIELD(final_target).predicted().owner_only().read_only().doc("the warp target whose landing is the action's");
    JAGE_FIELD(state).predicted().owner_only().read_only().doc("the action's state in layer 0; -1 on a remote character, which its snapshots move");
    JAGE_FIELD(motor).predicted().owner_only().read_only().doc("the capsule's CharacterMotor was on at the start and comes back on at the end");
    JAGE_FIELD(tick).predicted().owner_only().read_only().doc("the animator's tick before the last animation tick");
    JAGE_FIELD(place).predicted().owner_only().read_only().doc("where the action left the capsule, in the world's coordinates");
    JAGE_FIELD(mover).predicted().owner_only().read_only().doc("the capsule the action moves; none: the animator's own entity");
    JAGE_FIELD(phase).predicted().owner_only().read_only().doc("the furthest fraction of the clip reached");
    JAGE_FIELD(still).predicted().owner_only().read_only().doc("ticks since the clip got further; 120 end the action");
    JAGE_FIELD(refusal).predicted().owner_only().read_only().doc("the last refusal");
    JAGE_FIELD(events).predicted().owner_only().read_only().doc("the traversal events of the last tick");
}
JAGE_COMPONENT_IMPL(TraversalHold, 1) {
    b.doc("on a capsule whose animator is another entity: the traversal action that holds its CharacterMotor off; without that action the motor comes back on (manual 32)");
    JAGE_FIELD(animator).predicted().owner_only().read_only().doc("the animator whose action it is");
    JAGE_FIELD(held).predicted().owner_only().read_only().doc("an action holds the motor off");
}
JAGE_SYSTEM("animation.traversal", "animation") {
    s.group(jage::schema::SystemGroup::Predicted).order(-1100).writes<jage::animation::TraversalState, jage::animation::TraversalHold, jage::animation::MotionWarp, jage::physics::CharacterMotor>()
        .reads<jage::animation::Traversal, jage::animation::AnimatorState, jage::animation::PhysicalAnimation, jage::scene::Transform, jage::scene::WorldPosition, jage::scene::SceneOrigin>()
        .doc("before the animation tick: clears the traversal events, carries a running action's warp targets with the obstacle's body, cancels an action whose obstacle or character is gone and turns on the motor of a capsule whose action is gone with its animator");
}
JAGE_SYSTEM("animation.traversal_move", "animation") {
    s.group(jage::schema::SystemGroup::Predicted).order(-900).writes<jage::animation::TraversalState, jage::animation::TraversalHold, jage::animation::MotionWarp, jage::physics::CharacterMotor, jage::scene::Transform, jage::scene::WorldPosition>()
        .reads<jage::animation::RootMotion, jage::animation::AnimatorState, jage::scene::SceneOrigin>()
        .doc("after the animation tick: moves the capsule by a running action's root motion, reports the landing and hands the capsule back to its CharacterMotor");
}

namespace jage::animation {
namespace {

namespace ph = physics;

constexpr Vec3 kUp{0, 1, 0};
constexpr float kPi = 3.14159265f;
constexpr float kStep = 0.05f;        // metres between the top's samples
constexpr float kSkin = 0.02f;        // the sweeps' lift off the ground and the top
constexpr double kMoved = 0.5;        // metres between two ticks that others may move the capsule before the action ends
constexpr std::uint16_t kStill = 120;  // ticks a clip may stand still before the action ends

struct DefaultTarget { TraversalAction action; const char* name; TraversalAnchor anchor; Vec3 offset; };
constexpr DefaultTarget kDefaults[] = {
    {TraversalAction::Step, "step", TraversalAnchor::Edge, {0, 0, 0.35f}},
    {TraversalAction::Vault, "vault_plant", TraversalAnchor::Edge, {0, -0.7f, -0.2f}},
    {TraversalAction::Vault, "vault_top", TraversalAnchor::Edge, {0, 0.15f, 0.15f}},
    {TraversalAction::Vault, "vault_land", TraversalAnchor::Landing, {0, 0, 0}},
    {TraversalAction::Mantle, "ledge_reach", TraversalAnchor::Edge, {0, -0.6f, -0.2f}},
    {TraversalAction::Mantle, "ledge", TraversalAnchor::Edge, {0, 0, 0.1f}},
};

Vec3 flat(Vec3 v) { return {v.x, 0, v.z}; }
Quat yaw_facing(Vec3 d) { return qaxis_angle(kUp, static_cast<float>(core::detmath::atan2(static_cast<double>(d.x), static_cast<double>(d.z)))); }
float yaw_degrees(Quat q) {
    const Vec3 f = qrotate(q, Vec3{0, 0, 1});
    return static_cast<float>(core::detmath::atan2(static_cast<double>(f.x), static_cast<double>(f.z))) * 180.0f / kPi;
}

bool same_solid(const ph::Hit& a, const ph::Hit& b) { return a.body.id() == b.body.id() && a.stable_id == b.stable_id && a.chunk == b.chunk; }

struct Probe {
    ecs::World& world;
    ph::QueryFilter filter;
    bool ray(Vec3 o, Vec3 d, float len, ph::Hit& h) const { return ph::raycast(world, o, d, len, h, filter); }
    // the first hit of a downward column on the face's solid; `inside`: the column starts inside it
    bool top(Vec3 o, float len, const ph::Hit& face, ph::Hit& out, bool& inside) const {
        inside = false;
        const std::vector<ph::Hit> hits = ph::raycast_all(world, o, Vec3{0, -1, 0}, len, filter);
        for (const ph::Hit& h : hits) {
            if (!same_solid(h, face)) continue;
            if (h.distance <= 1e-4f) { inside = true; return false; }
            out = h;
            return true;
        }
        return false;
    }
    bool capsule(Vec3 centre, Vec3 dir, float len, float radius, float height) const {
        ph::QueryShape s;
        s.kind = ph::QueryShapeKind::Capsule;
        s.size = {2 * radius, height, 2 * radius};
        ph::Hit h;
        return len > 0 && ph::sweep(world, s, centre, dir, len, h, filter);
    }
};

void defaults(TraversalAction action, std::span<TraversalTarget> out, std::size_t& n) {
    for (const DefaultTarget& d : kDefaults) {
        if (d.action != action || n >= out.size()) continue;
        out[n++] = TraversalTarget{d.action, schema::intern(d.name), d.anchor, d.offset};
    }
}

std::string_view state_name(const Traversal& t, TraversalAction a) {
    const schema::StringId id = a == TraversalAction::Step ? t.step_state : a == TraversalAction::Vault ? t.vault_state : t.mantle_state;
    if (!id.empty()) return schema::intern_text(id);
    return a == TraversalAction::Step ? "Step" : a == TraversalAction::Vault ? "Vault" : "Mantle";
}

void place_targets(const Traversal& t, TraversalFind& f) {
    std::array<TraversalTarget, 8> rows{};
    const std::size_t n = traversal_targets(t, f.action, rows);
    const Quat facing = yaw_facing(f.direction);
    f.target_count = 0;
    for (std::size_t i = 0; i < n && f.target_count < f.targets.size(); ++i) {
        const Vec3 base = rows[i].anchor == TraversalAnchor::Landing ? f.landing : f.edge;
        f.targets[f.target_count++] = TraversalPoint{rows[i].name, add(base, qrotate(facing, rows[i].offset)), facing};
    }
}

TraversalFind refuse(TraversalFind f, TraversalRefusal r) {
    f.action = TraversalAction::None;
    f.refusal = r;
    f.target_count = 0;
    return f;
}

TraversalFind find_core(ecs::World& world, const Traversal& t, const TraversalQuery& q) {
    TraversalFind f;
    Probe p{world, {}};
    p.filter.layers = t.layers;
    p.filter.ignore = q.ignore;
    p.filter.ignore_below = q.ignore_below;
    if (t.statics_only) { p.filter.kinematics = false; p.filter.dynamics = false; }
    const Vec3 look = flat(q.forward);
    if (length(look) < 1e-6f) return refuse(f, TraversalRefusal::NoObstacle);
    const Vec3 fwd = normalize(look);
    const Vec3 origin = add(q.feet, mul(kUp, t.probe_height));
    ph::Hit face;
    if (!p.ray(origin, fwd, t.reach, face)) return refuse(f, TraversalRefusal::NoObstacle);
    f.hit = true;
    f.face_point = face.point;
    f.face_normal = face.normal;
    f.obstacle = face.entity;
    f.body = face.body;
    f.stable_id = face.stable_id;
    const Vec3 nh = flat(face.normal);
    if (length(nh) < 0.3f) return refuse(f, TraversalRefusal::NotFacing);
    const Vec3 inward = mul(normalize(nh), -1.0f);
    f.direction = inward;
    if (dot(inward, fwd) < t.facing) return refuse(f, TraversalRefusal::NotFacing);
    // the face below the look ray at the feet' height: the edge lies ahead, the action faces the face
    const Vec3 base = add(q.feet, mul(fwd, dot(sub(face.point, origin), fwd)));
    f.face_distance = dot(sub(base, q.feet), inward);
    const Vec3 left = qrotate(yaw_facing(inward), Vec3{1, 0, 0});
    const float column = t.mantle_max + 0.3f;
    const float drop = column + t.probe_height + 0.2f;
    // the top: downward columns across the obstacle from just past the face, on the face's solid
    const float march = std::max(t.stand_depth, t.vault_depth + 0.1f);
    const int count = core::saturate_cast<int>(std::ceil(march / kStep)) + 1;
    std::vector<ph::Hit> tops;
    float rise = -1e9f;
    int left_at = -1;
    for (int i = 0; i < count; ++i) {
        const float x = 0.02f + kStep * static_cast<float>(i);
        const Vec3 o = add(add(base, mul(inward, x)), mul(kUp, column));
        ph::Hit top;
        bool inside = false;
        if (!p.top(o, drop, face, top, inside)) {
            if (inside) { f.height = column; return refuse(f, TraversalRefusal::TooHigh); }
            left_at = i;
            break;
        }
        // a drop below the rise leaves the top too: a floor of the same body (one mesh for a whole level)
        if (!tops.empty() && top.point.y < rise - std::max(t.step_min, t.flatness)) { left_at = i; break; }
        tops.push_back(top);
        rise = std::max(rise, top.point.y);
    }
    if (tops.empty()) return refuse(f, TraversalRefusal::NoObstacle);
    std::size_t edge_sample = 0;
    while (edge_sample + 1 < tops.size() && tops[edge_sample].point.y < rise - t.flatness) ++edge_sample;
    const ph::Hit& lip = tops[edge_sample];
    const float lip_x = edge_sample == 0 ? 0.0f : 0.02f + kStep * static_cast<float>(edge_sample);
    f.edge = add(base, mul(inward, lip_x));
    f.edge.y = lip.point.y;
    f.top_normal = lip.normal;
    f.height = lip.point.y - q.feet.y;
    if (left_at >= 0) {
        const float x_out = 0.02f + kStep * static_cast<float>(left_at);
        const float back = x_out + 0.2f;
        const Vec3 from = add(add(base, mul(kUp, std::max(t.probe_height, f.height * 0.5f))), mul(inward, back));
        ph::Hit far;
        f.depth = x_out;
        if (p.ray(from, mul(inward, -1.0f), back, far) && same_solid(far, face) && dot(far.normal, inward) > 0.5f) f.depth = back - far.distance;
    }
    if (f.height > t.mantle_max) return refuse(f, TraversalRefusal::TooHigh);
    if (f.height < t.step_min) return refuse(f, TraversalRefusal::TooLow);
    const float walkable = static_cast<float>(core::detmath::cos(static_cast<double>(t.max_slope * kPi / 180.0f)));
    if (f.top_normal.y < walkable) return refuse(f, TraversalRefusal::NotWalkable);
    // free height above the top where the character stands on it (or crosses it)
    auto clearance_at = [&](Vec3 at) {
        ph::Hit h;
        const float cap = 2 * q.height;
        return p.ray(add(at, mul(kUp, 0.01f)), kUp, cap, h) ? h.distance + 0.01f : cap;
    };
    const bool thin = left_at >= 0 && f.depth <= t.vault_depth;
    const Vec3 c0 = add(q.feet, mul(kUp, q.height * 0.5f + kSkin));
    const float lift = f.height + kSkin + 0.01f;
    if (thin && f.height >= t.vault_min && f.height <= t.vault_max) {
        // the body crosses the top bent: a capsule of vault_clearance, the full one only on the landing
        const float bent = std::max(2 * q.radius + 0.01f, std::min(t.vault_clearance, q.height));
        f.clearance = clearance_at(add(f.edge, mul(inward, f.depth * 0.5f)));
        if (f.clearance < bent + kSkin) return refuse(f, TraversalRefusal::LowCeiling);
        const Vec3 spot = add(base, mul(inward, f.depth + t.landing_distance));
        const float from_y = q.feet.y + f.height + 0.3f;
        ph::Hit ground;
        const Vec3 o{spot.x, from_y, spot.z};
        if (!p.ray(o, Vec3{0, -1, 0}, from_y - q.feet.y + t.landing_drop, ground) || ground.normal.y < walkable || std::abs(ground.point.y - q.feet.y) > t.landing_drop)
            return refuse(f, TraversalRefusal::NoLanding);
        for (const Vec3 rim : {left, mul(left, -1.0f), inward, mul(inward, -1.0f)}) {
            ph::Hit h;
            const Vec3 ro = add(o, mul(rim, q.radius));
            if (!p.ray(ro, Vec3{0, -1, 0}, from_y - q.feet.y + t.landing_drop, h) || h.normal.y < walkable || std::abs(h.point.y - ground.point.y) > t.flatness)
                return refuse(f, TraversalRefusal::NoLanding);
        }
        f.landing_found = true;
        f.landing = ground.point;
        if (clearance_at(f.landing) < q.height + kSkin) return refuse(f, TraversalRefusal::LowCeiling);
        const Vec3 low = add(q.feet, mul(kUp, bent * 0.5f + kSkin));
        if (p.capsule(low, kUp, lift, q.radius, bent)) return refuse(f, TraversalRefusal::LowCeiling);
        const Vec3 high = add(low, mul(kUp, lift));
        const Vec3 over{f.landing.x, high.y, f.landing.z};
        const float across = length(flat(sub(over, high)));
        if (p.capsule(high, normalize(flat(sub(over, high))), across, q.radius, bent)) return refuse(f, TraversalRefusal::Blocked);
        if (p.capsule(over, Vec3{0, -1, 0}, over.y - (f.landing.y + bent * 0.5f + kSkin), q.radius, bent)) return refuse(f, TraversalRefusal::Blocked);
        f.action = TraversalAction::Vault;
        f.refusal = TraversalRefusal::None;
        place_targets(t, f);
        return f;
    }
    // a step or a mantle stands on the top: its samples over the stand depth and beside the stand point
    const std::size_t needed = core::saturate_cast<std::size_t>(std::ceil(t.stand_depth / kStep));
    if (tops.size() - edge_sample < needed) return refuse(f, thin && f.height >= t.vault_min && f.height <= t.vault_max ? TraversalRefusal::NoLanding : TraversalRefusal::NoRoom);
    for (std::size_t i = edge_sample; i < edge_sample + needed; ++i)
        if (std::abs(tops[i].point.y - lip.point.y) > t.flatness || tops[i].normal.y < walkable) return refuse(f, TraversalRefusal::NoRoom);
    const Vec3 stand = add(f.edge, mul(inward, t.stand_depth * 0.5f));
    for (const float side : {-1.0f, 1.0f}) {
        const Vec3 o = add(add(stand, mul(left, side * q.radius)), Vec3{0, column - f.height, 0});
        ph::Hit h;
        bool inside = false;
        if (!p.top(o, drop, face, h, inside) || std::abs(h.point.y - lip.point.y) > t.flatness) return refuse(f, TraversalRefusal::NoRoom);
    }
    if (f.height <= t.step_max) f.action = TraversalAction::Step;
    else if (f.height >= t.mantle_min) f.action = TraversalAction::Mantle;
    else return refuse(f, TraversalRefusal::TooLow);
    f.clearance = clearance_at(stand);
    if (f.clearance < q.height + kSkin) return refuse(f, TraversalRefusal::LowCeiling);
    if (p.capsule(c0, kUp, lift, q.radius, q.height)) return refuse(f, TraversalRefusal::LowCeiling);
    const Vec3 high = add(c0, mul(kUp, lift));
    const Vec3 way = flat(sub(stand, q.feet));
    if (p.capsule(high, normalize(way), length(way), q.radius, q.height)) return refuse(f, TraversalRefusal::Blocked);
    f.refusal = TraversalRefusal::None;
    place_targets(t, f);
    return f;
}

ecs::Entity mover_of(ecs::World& w, ecs::Entity animator) {
    const MotionWarp* mw = w.get_read<MotionWarp>(animator);
    if (mw != nullptr && mw->mover.id != 0) {
        const ecs::Entity m = ecs::Entity::from_id(mw->mover.id);
        if (w.alive(m)) return m;
    }
    return animator;
}

// The origin the mover's Transform is relative to; none under a parent.
const scene::SceneOrigin* origin_of(const ecs::World& w, ecs::Entity mover) { return w.has<ecs::Parent>(mover) ? nullptr : scene::find_scene_origin(w); }

ecs::Entity capsule_of(ecs::Entity animator, const TraversalState& s) { return s.mover.id != 0 ? ecs::Entity::from_id(s.mover.id) : animator; }

int state_index(const Definition& d, std::string_view name) {
    if (d.graph.layers.empty()) return -1;
    const auto& states = d.graph.layers[0].states;
    for (std::size_t i = 0; i < states.size(); ++i) if (states[i].name == name) return static_cast<int>(i);
    return -1;
}
const Clip* clip_of_state(const Definition& d, int state) {
    if (state < 0 || d.graph.layers.empty() || static_cast<std::size_t>(state) >= d.graph.layers[0].states.size()) return nullptr;
    const int motion = d.graph.layers[0].states[static_cast<std::size_t>(state)].motion;
    if (motion < 0 || static_cast<std::size_t>(motion) >= d.motion_clip.size()) return nullptr;
    const int c = d.motion_clip[static_cast<std::size_t>(motion)];
    return c >= 0 && static_cast<std::size_t>(c) < d.clips.size() ? &d.clips[static_cast<std::size_t>(c)] : nullptr;
}

float axis_of(Vec3 v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }

// The warp windows of the clip from the mover's placement, as the warp will take them; the first refusal, or the final target.
enum class Windows : std::uint8_t { Fit, Refused, None };
Windows check_windows(const Clip& clip, TraversalFind& f, const scene::Transform& mover, schema::StringId& final_target) {
    Vec3 position = mover.position;
    Quat rotation = mover.rotation;
    const auto unscaled = [&](Vec3 v) { return Vec3{mover.scale.x != 0 ? v.x / mover.scale.x : v.x, mover.scale.y != 0 ? v.y / mover.scale.y : v.y, mover.scale.z != 0 ? v.z / mover.scale.z : v.z}; };
    std::vector<const WarpWindow*> windows;
    for (const WarpWindow& w : clip.warp) windows.push_back(&w);
    std::stable_sort(windows.begin(), windows.end(), [](const WarpWindow* a, const WarpWindow* b) { return a->start < b->start; });
    float cursor = 0, last_end = -1;
    for (const WarpWindow* w : windows) {
        const RootDelta before = root_motion(clip, cursor, w->start);
        position = add(position, qrotate(rotation, mul(mover.scale, before.position)));
        rotation = qnormalize(qmul(rotation, before.rotation));
        const std::uint64_t name = core::fnv1a64(w->target);
        const TraversalPoint* target = nullptr;
        for (std::uint32_t i = 0; i < f.target_count; ++i) if (f.targets[i].name.hash == name) target = &f.targets[i];
        const float end = std::min(w->end, clip.duration);
        const RootDelta rest = root_motion(clip, w->start, end);
        if (target == nullptr) {
            position = add(position, qrotate(rotation, mul(mover.scale, rest.position)));
            rotation = qnormalize(qmul(rotation, rest.rotation));
            cursor = end;
            continue;
        }
        const Vec3 want = unscaled(qrotate(qconj(rotation), sub(target->position, position)));
        for (int i = 0; i < 3; ++i) {
            const float c = axis_of(rest.position, i), need = axis_of(want, i);
            if (std::abs(c) >= 0.1f) {
                const float s = need / c;
                if (!(s >= w->min_scale[i] - 1e-4f && s <= w->max_scale[i] + 1e-4f)) { f.axis = static_cast<std::uint8_t>(i); f.asked = s; return Windows::Refused; }
            } else if (!(std::abs(need - c) <= w->max_offset + 1e-5f)) { f.axis = static_cast<std::uint8_t>(i); f.asked = need - c; return Windows::Refused; }
        }
        const Vec3 fa = qrotate(qconj(rotation), qrotate(target->rotation, Vec3{0, 0, 1}));
        const Vec3 fb = qrotate(rest.rotation, Vec3{0, 0, 1});
        float turn = static_cast<float>(core::detmath::atan2(static_cast<double>(fa.x), static_cast<double>(fa.z)) - core::detmath::atan2(static_cast<double>(fb.x), static_cast<double>(fb.z)));
        if (turn > kPi) turn -= 2 * kPi;
        if (turn < -kPi) turn += 2 * kPi;
        if (!(std::abs(turn) <= w->max_turn * kPi / 180.0f + 1e-5f)) { f.axis = 3; f.asked = turn * 180.0f / kPi; return Windows::Refused; }
        position = target->position;
        rotation = target->rotation;
        cursor = end;
        if (end > last_end) { last_end = end; final_target = target->name; }
    }
    return last_end >= 0 ? Windows::Fit : Windows::None;
}

struct Placement { Vec3 position{}; Quat rotation{}; bool valid = false, moves = false; };
Placement body_pose(ecs::World& w, schema::EntityRef body) {
    Placement p;
    if (body.id == 0) return p;
    const ecs::Entity e = ecs::Entity::from_id(body.id);
    const ph::BodyState s = ph::body_state(w, e);
    if (!s.exists) return p;
    p.position = s.position;
    p.rotation = s.rotation;
    p.valid = true;
    p.moves = s.motion != ph::MotionType::Static;
    return p;
}
Vec3 to_local(const Placement& p, Vec3 v) { return qrotate(qconj(p.rotation), sub(v, p.position)); }
Vec3 to_world(const Placement& p, Vec3 v) { return add(p.position, qrotate(p.rotation, v)); }

void push_event(TraversalState& s, TraversalEventKind kind, TraversalAction action, TraversalRefusal refusal) {
    if (s.events.size() < 8) s.events.push_back(TraversalEvent{kind, action, refusal});
}

// The action's targets in the world from the state's edge and landing, carried by the body's pose.
void write_targets(ecs::World& w, ecs::Entity animator, const Traversal& t, const TraversalState& s, bool activate) {
    MotionWarp* mw = w.get<MotionWarp>(animator);
    if (mw == nullptr) return;
    const Placement pose = s.carried ? body_pose(w, s.body) : Placement{};
    if (s.carried && !pose.valid) return;  // the targets stay where the snapshot has them
    const scene::SceneOrigin* origin = origin_of(w, capsule_of(animator, s));
    const scene::SceneOrigin* kept = s.carried ? nullptr : origin;
    const scene::Transform at_edge = scene::to_local(kept, {s.edge, s.facing}), at_landing = scene::to_local(kept, {s.landing, s.facing});
    const Vec3 edge = s.carried ? to_world(pose, at_edge.position) : at_edge.position, landing = s.carried ? to_world(pose, at_landing.position) : at_landing.position;
    const Quat facing = s.carried ? qnormalize(qmul(pose.rotation, at_edge.rotation)) : at_edge.rotation;
    std::array<TraversalTarget, 8> rows{};
    const std::size_t n = traversal_targets(t, s.action, rows);
    for (std::size_t i = 0; i < n; ++i) {
        WarpTarget* target = nullptr;
        for (WarpTarget& x : mw->targets) if (x.name == rows[i].name) target = &x;
        if (target == nullptr) {
            if (!activate) continue;
            WarpTarget fresh;
            fresh.name = rows[i].name;
            mw->targets.push_back(fresh);
            target = &mw->targets[mw->targets.size() - 1];
        }
        const scene::WorldPosition place = scene::to_world(origin, add(rows[i].anchor == TraversalAnchor::Landing ? landing : edge, qrotate(facing, rows[i].offset)), facing);
        target->position = place.ecef;
        target->rotation = place.rotation;
        if (activate) {
            target->active = true;
            target->result = WarpResult::None;
            target->clip = -1;
            target->window = -1;
        }
    }
}

// The horizontal m/s the action's clip has where the action ends, for a capsule at `tr`.
Vec3 leaving_velocity(ecs::World& w, ecs::Entity animator, const TraversalState& s, const scene::Transform& tr) {
    const auto d = definition_of(w, animator);
    const Animator* a = w.get_read<Animator>(animator);
    const AnimatorState* as = w.get_read<AnimatorState>(animator);
    const Traversal* t = w.get_read<Traversal>(animator);
    // a controller swapped in the meantime has another state under that number, or none
    const Clip* clip = d && t != nullptr && state_index(*d, state_name(*t, s.action)) == s.state ? clip_of_state(*d, s.state) : nullptr;
    if (clip == nullptr || a == nullptr || as == nullptr) return {};
    const State& state = d->graph.layers[0].states[static_cast<std::size_t>(s.state)];
    float rate = a->speed * state.speed * clip->settings.speed;
    if (state.speed_param >= 0 && static_cast<std::size_t>(state.speed_param) < as->parameters.size()) rate *= as->parameters[static_cast<std::size_t>(state.speed_param)];
    const float end = std::min(s.phase, 1.0f) * clip->duration, span = std::min(end, 1.0f / 30);
    if (!(span > 0)) return {};
    const RootDelta last = root_motion(*clip, end - span, end);
    return flat(qrotate(qmul(tr.rotation, qconj(last.rotation)), mul(tr.scale, mul(last.position, rate / span))));
}

// The capsule stands or falls by its motor again; on the ground under its feet, which carries it from its first step on, once it landed.
void motor_on(ecs::World& w, ecs::Entity capsule, bool landed, Vec3 velocity = {}) {
    if (!w.alive(capsule) || !w.has<ph::CharacterMotor>(capsule)) return;
    w.set_component_enabled(capsule, ecs::type_id<ph::CharacterMotor>(), true);
    ph::CharacterMotor* m = w.get<ph::CharacterMotor>(capsule);
    const scene::Transform* tr = w.get_read<scene::Transform>(capsule);
    m->planar_velocity = velocity;
    m->vertical_velocity = 0;
    m->velocity = velocity;
    m->grounded = landed;
    m->ground = {};
    m->ground_local = {};
    m->carrier = {};
    m->carried_velocity = {};
    m->ground_normal = Vec3{0, 1, 0};
    if (tr == nullptr) return;
    m->yaw = yaw_degrees(tr->rotation);
    if (!landed) return;
    ph::Hit floor;
    ph::QueryFilter filter;
    filter.ignore = ph::caster_of(w, capsule);
    filter.ignore_below = ph::parts_of(w, capsule);
    if (!ph::raycast(w, add(tr->position, mul(kUp, 0.1f)), Vec3{0, -1, 0}, 0.1f + m->ground_snap, floor, filter)) return;
    const schema::EntityRef body{floor.body.id()};
    if (const Placement pose = body_pose(w, body); pose.valid) {
        m->ground = body;
        m->ground_local = to_local(pose, tr->position);
    }
}

void hand_back(ecs::World& w, ecs::Entity animator, TraversalState& s, const Traversal* t, bool landed) {
    if (MotionWarp* mw = w.get<MotionWarp>(animator); mw != nullptr && t != nullptr) {
        std::array<TraversalTarget, 8> rows{};
        const std::size_t n = traversal_targets(*t, s.action, rows);
        std::size_t kept = 0;
        for (std::size_t k = 0; k < mw->targets.size(); ++k) {
            const WarpTarget x = mw->targets[k];
            bool ours = false;
            for (std::size_t i = 0; i < n; ++i) ours = ours || x.name == rows[i].name;
            if (!ours) mw->targets[kept++] = x;
        }
        mw->targets.resize(kept);
    }
    const ecs::Entity capsule = capsule_of(animator, s);
    const scene::Transform* at = landed && w.alive(capsule) ? w.get_read<scene::Transform>(capsule) : nullptr;
    if (s.motor) motor_on(w, capsule, landed, at != nullptr ? leaving_velocity(w, animator, s, *at) : Vec3{});
    if (w.alive(capsule) && w.has<TraversalHold>(capsule)) *w.get<TraversalHold>(capsule) = {};
    push_event(s, landed ? TraversalEventKind::Finished : TraversalEventKind::Cancelled, s.action, TraversalRefusal::None);
    s.active = false;
}

// The entities whose state `wanted` takes, a disabled entity's too, and to `held` the capsules under a hold; idle rows are only read.
template <typename Wanted>
std::span<const ecs::Entity> states_of(ecs::World& w, Wanted&& wanted, std::vector<ecs::Entity>* held = nullptr) {
    thread_local std::vector<ecs::Entity> out;
    out.clear();
    // a world without a traversing character builds no query
    const auto carries = [](const auto& a) { return a->column_index(ecs::type_id<TraversalState>()) >= 0 || a->column_index(ecs::type_id<TraversalHold>()) >= 0; };
    if (std::ranges::none_of(w.archetypes(), carries)) return out;
    ecs::Query q(w, ecs::QueryDesc{{}, {}, {ecs::type_id<TraversalState>(), ecs::type_id<TraversalHold>()}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const auto* states = static_cast<const TraversalState*>(v.column_read(ecs::type_id<TraversalState>()));
        const auto* holds = static_cast<const TraversalHold*>(v.column_read(ecs::type_id<TraversalHold>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (states != nullptr && wanted(states[i])) out.push_back(v.entities()[i]);
            if (holds != nullptr && held != nullptr && holds[i].held) held->push_back(v.entities()[i]);
        }
    }
    return out;
}
bool driven(const TraversalState& s) { return s.active && s.state >= 0; }

// The hold on `capsule` belongs to a running action that moves it.
bool holds(ecs::World& w, ecs::Entity capsule, const TraversalHold& h) {
    const ecs::Entity animator = ecs::Entity::from_id(h.animator.id);
    if (!h.held || h.animator.id == 0 || !w.alive(animator)) return false;
    const TraversalState* s = w.get_read<TraversalState>(animator);
    return s != nullptr && driven(*s) && capsule_of(animator, *s) == capsule;
}

// Names the action on a capsule that is another entity.
void hold_motor(ecs::World& w, ecs::Entity animator, const TraversalState& s) {
    const ecs::Entity capsule = capsule_of(animator, s);
    const TraversalHold* h = w.alive(capsule) ? w.get_read<TraversalHold>(capsule) : nullptr;
    const TraversalHold now = capsule != animator && s.motor ? TraversalHold{{animator.id()}, true} : TraversalHold{};
    if (h != nullptr && (h->held != now.held || h->animator.id != now.animator.id)) *w.get<TraversalHold>(capsule) = now;
}

// The body that carries the action is what the capsule stands on meanwhile, so an observer sees it on that body.
void ride(ecs::World& w, ecs::Entity capsule, const TraversalState& s) {
    ph::CharacterMotor* m = w.get<ph::CharacterMotor>(capsule);
    const scene::Transform* tr = w.get_read<scene::Transform>(capsule);
    if (m == nullptr || !s.motor) return;
    const Placement pose = s.carried ? body_pose(w, s.body) : Placement{};
    m->ground = pose.valid && tr != nullptr ? s.body : schema::EntityRef{};
    m->ground_local = pose.valid && tr != nullptr ? to_local(pose, tr->position) : Vec3{};
}

// Others moved the capsule since the action's last step.
bool displaced(const ecs::World& w, ecs::Entity mover, const schema::Vec3d& place) {
    schema::Vec3d at;
    if (!scene::place_of(w, mover, at)) return true;
    const double x = at.x - place.x, y = at.y - place.y, z = at.z - place.z;
    return x * x + y * y + z * z > kMoved * kMoved;
}

// The character can go on with an action: its animator on, its body not limp.
bool able(ecs::World& w, ecs::Entity animator) {
    const Animator* a = w.get_read<Animator>(animator);
    const PhysicalAnimation* body = w.get_read<PhysicalAnimation>(animator);
    return a != nullptr && a->enabled && w.enabled(animator) && (body == nullptr || !(body->limp || body->rising));
}

}  // namespace

std::string_view traversal_action_name(TraversalAction a) noexcept {
    switch (a) {
    case TraversalAction::Step: return "Step";
    case TraversalAction::Vault: return "Vault";
    case TraversalAction::Mantle: return "Mantle";
    default: return "None";
    }
}
std::string_view traversal_refusal_name(TraversalRefusal r) noexcept {
    constexpr std::string_view names[] = {"None", "NoObstacle", "NotFacing", "NotWalkable", "TooLow", "TooHigh", "LowCeiling", "Blocked", "NoLanding", "NoRoom", "OutOfReach", "NoClip", "Busy", "Disabled"};
    const auto i = static_cast<std::size_t>(r);
    return i < std::size(names) ? names[i] : "None";
}

std::size_t traversal_targets(const Traversal& t, TraversalAction action, std::span<TraversalTarget> out) {
    std::size_t n = 0;
    for (const TraversalTarget& row : t.targets) if (row.action == action && n < out.size()) out[n++] = row;
    if (n == 0) defaults(action, out, n);
    return n;
}

TraversalQuery traversal_query(ecs::World& w, ecs::Entity animator, const Traversal& t, Vec3 forward) {
    TraversalQuery q;
    const ecs::Entity mover = mover_of(w, animator);
    if (const scene::Transform* tr = w.get_read<scene::Transform>(mover)) q.feet = tr->position;
    q.forward = forward;
    const ph::CharacterMotor* m = w.get_read<ph::CharacterMotor>(mover);
    q.radius = t.radius > 0 ? t.radius : m != nullptr ? m->radius : 0.28f;
    q.height = t.height > 0 ? t.height : m != nullptr ? m->height : 1.8f;
    q.ignore = ph::caster_of(w, mover);
    q.ignore_below = ph::parts_of(w, mover);
    return q;
}

TraversalFind find_traversal(ecs::World& world, const Traversal& settings, const TraversalQuery& query) {
    JAGE_PROFILE_ZONE("animation.traversal_find", "animation");
    return find_core(world, settings, query);
}

TraversalFind find_traversal(ecs::World& world, ecs::Entity animator, Vec3 forward) {
    TraversalFind f;
    const Traversal* t = world.get_read<Traversal>(animator);
    if (t == nullptr || !t->enabled) return refuse(f, TraversalRefusal::Disabled);
    f = find_traversal(world, *t, traversal_query(world, animator, *t, forward));
    if (f.action == TraversalAction::None || !world.has<Animator>(animator)) return f;
    const std::shared_ptr<const Definition> d = definition_of(world, animator);
    const Clip* clip = d ? clip_of_state(*d, state_index(*d, state_name(*t, f.action))) : nullptr;
    if (clip == nullptr) return refuse(f, TraversalRefusal::NoClip);
    const scene::Transform* mover = world.get_read<scene::Transform>(mover_of(world, animator));
    schema::StringId final_target;
    const Windows w = check_windows(*clip, f, mover != nullptr ? *mover : scene::Transform{}, final_target);
    if (w == Windows::None) return refuse(f, TraversalRefusal::NoClip);
    if (w == Windows::Refused) return refuse(f, TraversalRefusal::OutOfReach);
    return f;
}

TraversalFind start_traversal(ecs::World& world, ecs::Entity animator, Vec3 forward) {
    TraversalFind f;
    if (!world.has<Traversal>(animator) || !able(world, animator)) return refuse(f, TraversalRefusal::Disabled);
    // every component first: an add moves the entity's row and the rows of others
    for (const ecs::TypeId type : {ecs::type_id<TraversalState>(), ecs::type_id<MotionWarp>()})
        if (!world.has(animator, type) && (!world.add(animator, type) || !world.has(animator, type))) return refuse(f, TraversalRefusal::Disabled);
    if (place_state(world, animator) == nullptr) return refuse(f, TraversalRefusal::Disabled);
    const ecs::Entity mover = mover_of(world, animator);
    if (mover != animator && !world.has<TraversalHold>(mover) && !world.add(mover, ecs::type_id<TraversalHold>())) return refuse(f, TraversalRefusal::Disabled);
    const Traversal t = *world.get_read<Traversal>(animator);
    const TraversalHold hold = world.has<TraversalHold>(mover) ? *world.get_read<TraversalHold>(mover) : TraversalHold{};
    if (TraversalState* s = world.get<TraversalState>(animator); s->active || holds(world, mover, hold)) {
        push_event(*s, TraversalEventKind::Refused, TraversalAction::None, TraversalRefusal::Busy);
        s->refusal = TraversalRefusal::Busy;
        return refuse(f, TraversalRefusal::Busy);
    }
    f = find_traversal(world, animator, forward);
    if (f.action == TraversalAction::None) {
        TraversalState* s = world.get<TraversalState>(animator);
        push_event(*s, TraversalEventKind::Refused, TraversalAction::None, f.refusal);
        s->refusal = f.refusal;
        return f;
    }
    const std::shared_ptr<const Definition> d = definition_of(world, animator);
    const int state = d ? state_index(*d, state_name(t, f.action)) : -1;
    const Clip* clip = d ? clip_of_state(*d, state) : nullptr;
    if (clip == nullptr) return refuse(f, TraversalRefusal::NoClip);
    const scene::Transform* at = world.get_read<scene::Transform>(mover);
    schema::StringId final_target;
    TraversalFind again = f;
    (void)check_windows(*clip, again, at != nullptr ? *at : scene::Transform{}, final_target);
    TraversalState* s = world.get<TraversalState>(animator);
    const Placement pose = body_pose(world, schema::EntityRef{f.body.id()});
    s->action = f.action;
    s->active = true;
    s->landed = false;
    s->body = pose.valid ? schema::EntityRef{f.body.id()} : schema::EntityRef{};
    s->stable_id = f.stable_id;
    s->carried = pose.moves;
    const Quat facing = yaw_facing(f.direction);
    const scene::SceneOrigin* kept = s->carried ? nullptr : origin_of(world, mover);
    const scene::WorldPosition edge = scene::to_world(kept, s->carried ? to_local(pose, f.edge) : f.edge, s->carried ? qnormalize(qmul(qconj(pose.rotation), facing)) : facing);
    s->edge = edge.ecef;
    s->facing = edge.rotation;
    // without a landing the point is no place, and mapped it would differ between two origins
    s->landing = f.landing_found ? scene::to_world(kept, s->carried ? to_local(pose, f.landing) : f.landing, facing).ecef : schema::Vec3d{};
    s->final_target = final_target;
    s->state = static_cast<std::int16_t>(state);
    // a motor another action left off counts as on
    s->motor = hold.held || world.component_enabled(mover, ecs::type_id<ph::CharacterMotor>());
    s->mover = mover != animator ? schema::EntityRef{mover.id()} : schema::EntityRef{};
    s->phase = 0;
    s->still = 0;
    if (!scene::place_of(world, mover, s->place)) s->place = {};
    s->refusal = TraversalRefusal::None;
    write_targets(world, animator, t, *s, true);
    AnimatorState* as = world.get<AnimatorState>(animator);
    if (as->graph != d->graph_id || as->layers.size() != d->graph.layers.size()) reset(*d, *as);
    const std::string name(state_name(t, f.action));
    const bool fading = t.fade > 0 && !as->layers.empty() && as->layers[0].state >= 0 && as->layers[0].state != state;
    if (fading) (void)cross_fade(*d, *as, 0, name, t.fade, true);
    else (void)play(*d, *as, 0, name, 0);
    s->tick = as->tick;
    ride(world, mover, *s);
    if (s->motor) world.set_component_enabled(mover, ecs::type_id<ph::CharacterMotor>(), false);
    hold_motor(world, animator, *s);
    push_event(*s, TraversalEventKind::Started, f.action, TraversalRefusal::None);
    return f;
}

bool traversal_active(const ecs::World& world, ecs::Entity animator) {
    const TraversalState* s = world.get_read<TraversalState>(animator);
    return s != nullptr && s->active;
}
bool root_motion_on(const ecs::World& world, ecs::Entity animator, const Animator& a) { return a.apply_root_motion || traversal_active(world, animator); }

bool cancel_traversal(ecs::World& world, ecs::Entity animator) {
    TraversalState* s = world.get<TraversalState>(animator);
    if (s == nullptr || !driven(*s)) return false;
    hand_back(world, animator, *s, world.get_read<Traversal>(animator), false);
    return true;
}

void traversal_before_tick(ecs::World& world) {
    JAGE_PROFILE_ZONE("animation.traversal", "animation");
    thread_local std::vector<ecs::Entity> held;
    held.clear();
    for (const ecs::Entity e : states_of(world, [](const TraversalState& s) { return driven(s) || !s.events.empty(); }, &held)) {
        TraversalState* s = world.get<TraversalState>(e);
        s->events.clear();
        if (!driven(*s)) continue;
        const Traversal* t = world.get_read<Traversal>(e);
        const AnimatorState* as = world.get_read<AnimatorState>(e);
        const ecs::Entity mover = mover_of(world, e);
        const scene::Transform* at = world.get_read<scene::Transform>(mover);
        const bool obstacle = s->body.id == 0 || body_pose(world, s->body).valid;
        if (t == nullptr || as == nullptr || at == nullptr || mover != capsule_of(e, *s) || !obstacle || !able(world, e) || displaced(world, mover, s->place)) { hand_back(world, e, *s, t, false); continue; }
        s->tick = as->tick;
        write_targets(world, e, *t, *s, false);
        hold_motor(world, e, *s);
    }
    for (const ecs::Entity capsule : held) {
        const TraversalHold& h = *world.get_read<TraversalHold>(capsule);
        if (!h.held || holds(world, capsule, h)) continue;
        *world.get<TraversalHold>(capsule) = {};
        motor_on(world, capsule, false);
    }
}

void traversal_after_tick(ecs::World& world) {
    JAGE_PROFILE_ZONE("animation.traversal_move", "animation");
    for (const ecs::Entity e : states_of(world, driven)) {
        TraversalState* s = world.get<TraversalState>(e);
        const AnimatorState* as = world.get_read<AnimatorState>(e);
        // an animator that did not tick left its last delta behind
        if (as == nullptr || as->layers.empty() || as->tick == s->tick) { hand_back(world, e, *s, world.get_read<Traversal>(e), false); continue; }
        const RootMotion* r = world.get_read<RootMotion>(e);
        const ecs::Entity mover = capsule_of(e, *s);
        if (scene::Transform* tr = world.alive(mover) ? world.get<scene::Transform>(mover) : nullptr; r != nullptr && tr != nullptr) {
            scene::lead_transform(world, mover);
            tr->position = add(tr->position, qrotate(tr->rotation, mul(tr->scale, r->delta_position)));
            tr->rotation = qnormalize(qmul(tr->rotation, r->delta_rotation));
            (void)scene::follow_transform(world, mover);
            (void)scene::place_of(world, mover, s->place);
            if (s->carried) ride(world, mover, *s);
        }
        const MotionWarp* mw = world.get_read<MotionWarp>(e);
        const WarpTarget* last = nullptr;
        if (mw != nullptr) for (const WarpTarget& x : mw->targets) if (x.name == s->final_target) last = &x;
        if (last != nullptr && last->result == WarpResult::Landed && !s->landed) {
            s->landed = true;
            push_event(*s, TraversalEventKind::Landed, s->action, TraversalRefusal::None);
        }
        if (last != nullptr && (last->result == WarpResult::Interrupted || last->result == WarpResult::RefusedScale || last->result == WarpResult::RefusedOffset || last->result == WarpResult::RefusedTurn)) {
            hand_back(world, e, *s, world.get_read<Traversal>(e), false);
            continue;
        }
        const AnimatorLayerState& l = as->layers[0];
        const bool in_state = l.state == s->state || l.next == s->state;
        const bool done = l.state == s->state && l.next < 0 && core::normalized(l.time) >= 1.0;
        const float phase = static_cast<float>(core::normalized(l.next == s->state ? l.next_time : l.time));
        s->still = phase > s->phase ? std::uint16_t{0} : static_cast<std::uint16_t>(s->still + 1);
        s->phase = std::max(s->phase, phase);
        if (!in_state || done) hand_back(world, e, *s, world.get_read<Traversal>(e), s->landed);
        else if (s->still >= kStill) hand_back(world, e, *s, world.get_read<Traversal>(e), false);
    }
}

void traversal_lines(const TraversalQuery& q, const TraversalFind& f, std::vector<Vec3>& lines) {
    const Vec3 fwd = length(flat(q.forward)) > 1e-6f ? normalize(flat(q.forward)) : Vec3{0, 0, 1};
    const Vec3 origin = add(q.feet, mul(kUp, 0.1f));
    auto seg = [&](Vec3 a, Vec3 b) { lines.push_back(a); lines.push_back(b); };
    auto cross_at = [&](Vec3 c, float s) {
        seg(sub(c, Vec3{s, 0, 0}), add(c, Vec3{s, 0, 0}));
        seg(sub(c, Vec3{0, s, 0}), add(c, Vec3{0, s, 0}));
        seg(sub(c, Vec3{0, 0, s}), add(c, Vec3{0, 0, s}));
    };
    seg(origin, f.hit ? f.face_point : add(origin, mul(fwd, 1.2f)));
    if (!f.hit) return;
    seg(f.face_point, add(f.face_point, mul(f.face_normal, 0.3f)));
    cross_at(f.edge, 0.08f);
    seg(f.edge, add(f.edge, mul(f.top_normal, 0.3f)));
    if (f.clearance > 0) seg(f.edge, add(f.edge, mul(kUp, f.clearance)));
    if (f.landing_found) cross_at(f.landing, 0.08f);
    for (std::uint32_t i = 0; i < f.target_count; ++i) {
        const TraversalPoint& p = f.targets[i];
        cross_at(p.position, 0.04f);
        seg(p.position, add(p.position, mul(qrotate(p.rotation, Vec3{0, 0, 1}), 0.2f)));
    }
}

void link_traversal_components() noexcept {}

namespace {
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    sim::System before = sim::declared("animation.traversal");
    before.main = [](ecs::World& w, const sim::Tick&, void*) { traversal_before_tick(w); };
    sim::System after = sim::declared("animation.traversal_move");
    after.main = [](ecs::World& w, const sim::Tick&, void*) { traversal_after_tick(w); };
    std::string error;
    if (simulation.add(std::move(before), &error) == sim::kNoSystem || simulation.add(std::move(after), &error) == sim::kNoSystem) {
        core::emit(core::Severity::Error, "animation", "the traversal systems do not attach: " + error);
    }
    return nullptr;
}
const bool g_registered = [] { sim::register_world_systems(&attach); return true; }();
}  // namespace

}  // namespace jage::animation
