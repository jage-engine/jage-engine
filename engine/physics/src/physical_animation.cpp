#include "jolt.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/physics/joints.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/probes.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <tuple>
#include <vector>

#include "jage/animation/constraint.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/posture.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"

namespace jage::physics {
namespace {
namespace an = animation;
std::atomic<RagdollAuthority> g_authority{nullptr};

bool finite3(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

bool bound(const ecs::World& w, ecs::Entity e, ecs::Entity actor) {
    const auto* binding = w.get_read<an::RagdollBone>(e);
    return binding && binding->character.id == actor.id() && w.enabled(e) && w.has<an::RagdollDrive>(e) && w.has<RigidBody>(e);
}

// The entity whose motor moves the character: the animator's own or the nearest above it.
ecs::Entity motor_of(const ecs::World& w, ecs::Entity actor) {
    for (auto e = actor; w.alive(e); e = ecs::parent_of(w, e)) if (w.has<CharacterMotor>(e)) return e;
    return {};
}

// The entity whose Transform takes him along.
ecs::Entity moved_by(const ecs::World& w, ecs::Entity actor) {
    const auto capsule = motor_of(w, actor);
    return capsule.valid() && w.has<scene::Transform>(capsule) ? capsule : actor;
}

constexpr float kGravity = 9.81f, kDegree = 0.0174532925f;
constexpr float kKick = 0.2f;  // the share of a hit that bends the struck limb, the rest moves the whole body

// The character's mass and how high its middle stands over its base.
struct Weight { float mass = 0, height = 0; };
Weight weight_of(const ecs::World& w, ecs::Entity actor) {
    Weight sum;
    const Vec3 base = an::bone_of(scene::world_matrix(w, actor)).t;
    for (const auto ref : ecs::children_of(w, actor)) {
        const auto e = ecs::Entity::from_id(ref.id);
        if (!bound(w, e, actor)) continue;
        const auto* shape = w.get_read<Collider>(e);
        const float mass = w.get_read<RigidBody>(e)->mass;
        sum.mass += mass;
        sum.height += mass * (scene::world_matrix(w, e).transform_point(shape ? shape->center : Vec3{}).y - base.y);
    }
    sum.height = sum.mass > 0 ? sum.height / sum.mass : 0.0f;
    return sum;
}

// In the air or on its way: no step goes out from there.
bool under_way(const ecs::World& w, ecs::Entity actor) {
    constexpr float kStands = 0.3f;  // m/s
    const auto capsule = motor_of(w, actor);
    const auto* m = capsule.valid() ? w.get_read<CharacterMotor>(capsule) : nullptr;
    return m && (!m->grounded || an::length(m->planar_velocity) > kStands || an::pace_of(w, actor).control < 1);
}

// The moving body a character stands on, or left in the air.
ecs::Entity moving_floor(const ecs::World& w, ecs::Entity actor) {
    const auto capsule = motor_of(w, actor);
    const auto* m = capsule.valid() ? w.get_read<CharacterMotor>(capsule) : nullptr;
    const auto floor = ecs::Entity::from_id(m == nullptr ? 0 : m->ground.id != 0 ? m->ground.id : m->carrier.id);
    const auto* body = floor.valid() && w.alive(floor) ? w.get_read<RigidBody>(floor) : nullptr;
    return body != nullptr && body->motion != MotionType::Static ? floor : ecs::Entity{};
}
const schema::Registration floors{[] { an::set_floor_of(&moving_floor); }};

// A standing body gives way to a hit as an inverted pendulum: it comes to rest speed / sqrt(g / h) further on, over a foot set there.
void push(const ecs::World& w, ecs::Entity actor, an::PhysicalAnimation& control, Vec3 impulse, bool whole) {
    const auto body = weight_of(w, actor);
    control.lean = 0;
    if (!(body.mass > 0) || !(body.height > 0.05f)) return;
    impulse.y = 0;
    Vec3 way = an::add(control.push, an::mul(impulse, std::sqrt(body.height / kGravity) / body.mass));
    const float far = an::length(way);
    control.lean = core::detmath::atan2f(far, body.height) / kDegree;
    if (whole) control.push = way;
}
}  // namespace

void set_ragdoll_authority(RagdollAuthority fn) noexcept { g_authority.store(fn, std::memory_order_release); }

bool has_ragdoll_authority(const ecs::World& w, ecs::Entity actor) noexcept {
    const auto fn = g_authority.load(std::memory_order_acquire);
    return !fn || fn(w, actor);
}

float step_angle_of(const ecs::World& w, ecs::Entity character) noexcept {
    const auto* control = w.get_read<an::PhysicalAnimation>(character);
    return control != nullptr ? std::clamp(control->step_angle * an::balance_of(w, character).footing, 0.0f, 45.0f) : 0.0f;
}

bool apply_hit(ecs::World& w, ecs::Entity actor, std::string_view bone, Vec3 point, Vec3 impulse) {
    if (bone.empty() || !finite3(point) || !finite3(impulse) || !w.has<an::PhysicalAnimation>(actor)) return false;
    const auto children = ecs::children_of(w, actor);
    for (const auto ref : children) {
        const auto e = ecs::Entity::from_id(ref.id);
        if (!bound(w, e, actor) || schema::intern_text(w.get_read<an::RagdollBone>(e)->bone) != bone) continue;
        const auto group = w.get_read<an::RagdollDrive>(e)->group;
        for (const auto child : children) {
            const auto body = ecs::Entity::from_id(child.id);
            if (!bound(w, body, actor)) continue;
            auto& d = *w.get<an::RagdollDrive>(body);
            if (body == e || (!group.empty() && d.group == group)) d.hit_tick = 1;
        }
        auto& control = *w.get<an::PhysicalAnimation>(actor);
        const bool catches = control.step_angle > 0 || control.brace > 0, whole = catches && !control.limp && !control.rising;
        // the whole body gives way on the plane alone
        const float share = whole ? kKick : 1.0f;
        add_force_at(w, e, {impulse.x * share, impulse.y, impulse.z * share}, point, ForceMode::Impulse);
        if (catches) push(w, actor, control, impulse, whole);
        return true;
    }
    return false;
}

namespace {
struct Link {
    ecs::Entity body;
    std::size_t bone;
};

bool rested(const ecs::World& w, const std::vector<Link>& links, const an::PhysicalAnimation& control) {
    for (const auto& link : links) {
        const auto& rb = *w.get_read<RigidBody>(link.body);
        if (rb.motion != MotionType::Dynamic || (!rb.sleeping && (an::length(rb.linear_velocity) > control.rest_linear || an::length(rb.angular_velocity) > control.rest_angular))) return false;
    }
    return true;
}

void ground_root(ecs::World& w, ecs::Entity actor, Vec3 point, Vec3 start, Vec3 lying) {
    auto& tr = *w.get<scene::Transform>(actor);
    const auto parent = ecs::parent_of(w, actor);
    const auto frame = parent.valid() ? scene::world_matrix(w, parent) : an::Mat4::identity();
    tr.position = frame.inverse().transform_point(point);
    start.y = lying.y = 0;
    if (an::dot(start, start) < 1e-6f || an::dot(lying, lying) < 1e-6f) return;
    const float yaw = core::detmath::atan2f(an::cross(start, lying).y, an::dot(start, lying));
    tr.rotation = an::qmul(an::qconj(an::bone_of(frame).r), an::qaxis_angle({0, 1, 0}, yaw));
}

// The first thing under a point that is not the character itself.
bool ground_under(ecs::World& w, ecs::Entity actor, Vec3 from, float distance, Hit& ground) {
    const auto hits = raycast_all(w, from, {0, -1, 0}, distance);
    const auto capsule = motor_of(w, actor);
    const auto hit = std::find_if(hits.begin(), hits.end(), [&](const Hit& h) {
        const auto* binding = h.body.valid() ? w.get_read<an::RagdollBone>(h.body) : nullptr;
        return h.body != actor && h.body != capsule && (!binding || binding->character.id != actor.id());
    });
    if (hit == hits.end()) return false;
    ground = *hit;
    return true;
}

bool begin_rise(ecs::World& w, ecs::Entity actor, an::PhysicalAnimation& control, const an::Definition& def,
                const std::vector<Link>& links, an::Pose& model, bool authority) {
    JAGE_PROFILE_ZONE("physics.get_up", "physics");
    auto* state = w.get<an::AnimatorState>(actor);
    if (!state || def.graph.layers.empty()) return false;
    bool up = control.supine;
    Vec3 ground{}, lying{};
    std::size_t hips = 0;
    if (authority) {
        const auto bone = def.skeleton.find(control.pelvis.empty() ? "Hips" : schema::intern_text(control.pelvis));
        const auto link = std::find_if(links.begin(), links.end(), [&](const Link& l) { return l.bone == static_cast<std::size_t>(bone); });
        if (link == links.end()) {
            core::emit(core::Severity::Warning, "physics", "get-up requires a driven pelvis mapped to Hips");
            control.get_up = false;
            return false;
        }
        hips = link->bone;
        const auto pelvis = an::bone_of(scene::world_matrix(w, link->body));
        up = an::qrotate(pelvis.r, control.pelvis_forward).y >= 0;
        lying = an::qrotate(pelvis.r, control.pelvis_up);
        Hit hit;
        if (!ground_under(w, actor, an::add(pelvis.t, {0, 0.1f, 0}), control.ground_distance, hit)) {
            core::emit(core::Severity::Warning, "physics", "get-up found no ground below entity " + std::to_string(actor.index));
            control.get_up = false;
            return false;
        }
        ground = hit.point;
    }
    const auto name = schema::intern_text(up ? control.face_up : control.face_down);
    const int index = def.graph.state(def.graph.layers.front(), name);
    if (index < 0 || def.graph.layers.front().states[static_cast<std::size_t>(index)].motion < 0 || !an::play(def, *state, 0, name, 0)) {
        core::emit(core::Severity::Error, "physics", "missing get-up state or motion: " + std::string(name));
        control.get_up = false;
        return false;
    }

    const auto capsule = motor_of(w, actor), mover = moved_by(w, actor);
    if (authority) scene::lead_transform(w, mover);
    const auto before = scene::world_matrix(w, actor);
    if (authority) {
        an::Pose local, first;
        an::evaluate(def, *state, 1, false, local, 0, 1);
        def.skeleton.to_model(local, first);
        const auto held = *w.get_read<scene::Transform>(actor);
        ground_root(w, actor, ground, an::qrotate(first[hips].r, control.pelvis_up), lying);
        if (capsule.valid() && capsule != actor && w.has<scene::Transform>(capsule)) {
            // the capsule goes there and the animator keeps its place in it
            const auto parent = ecs::parent_of(w, capsule);
            const auto inside = scene::world_matrix(w, capsule).inverse() * before;
            const auto place = (parent.valid() ? scene::world_matrix(w, parent).inverse() : an::Mat4::identity()) * scene::world_matrix(w, actor) * inside.inverse();
            const auto at = an::bone_of(place);
            *w.get<scene::Transform>(actor) = held;
            auto& tr = *w.get<scene::Transform>(capsule);
            tr.position = at.t;
            tr.rotation = at.r;
        }
        if (auto* m = capsule.valid() ? w.get<CharacterMotor>(capsule) : nullptr) {
            const auto ahead = an::qrotate(w.get_read<scene::Transform>(capsule)->rotation, {0, 0, 1});
            m->yaw = core::detmath::atan2f(ahead.x, ahead.z) * 57.2957795f;
            m->planar_velocity = m->velocity = {};
            m->vertical_velocity = 0;
            m->ground = m->carrier = {};
            m->carried_velocity = {};
        }
        (void)scene::follow_transform(w, mover);
        control.supine = up;
        ++control.rise_serial;
        control.rising = true;
        control.get_up = control.limp = false;
    }
    control.applied_serial = control.rise_serial;
    control.rise_ticks = control.rest_ticks = 0;
    if (auto* matcher = w.get<an::MotionMatcher>(actor); matcher && matcher->enabled) {
        control.resume_matcher = true;
        matcher->enabled = false;
        if (auto* mm = w.get<an::MotionMatchState>(actor)) mm->active = false;
    }
    const auto to_model = scene::world_matrix(w, actor).inverse();
    const auto animated = model;
    std::size_t next = 0;
    for (std::size_t i = 0; i < model.size(); ++i) {
        if (next < links.size() && links[next].bone == i) {
            const auto body = links[next++].body;
            const auto& tr = *w.get_read<scene::Transform>(body);
            const auto current = body_state(w, body);
            const auto world = current.exists ? an::Mat4::trs(current.position, current.rotation, {1, 1, 1}) : before * scene::local_matrix(tr);
            const auto pose = an::bone_of(to_model * world);
            model[i].t = pose.t;
            model[i].r = pose.r;
        } else if (def.skeleton.parents[i] >= 0) {
            const auto parent = static_cast<std::size_t>(def.skeleton.parents[i]);
            model[i] = an::compose(model[parent], an::compose(an::inverse(animated[parent]), animated[i]));
        }
    }
    an::capture_get_up(w, actor, std::move(model));
    return an::fixed_model_pose(w, actor, model);
}

void drive_body(ecs::World& w, ecs::Entity e, const an::PhysicalAnimation& control, const an::Bone& root, const an::Bone& pose, double dt, float muscles) {
    auto& d = *w.get<an::RagdollDrive>(e);
    auto& rb = *w.get<RigidBody>(e);
    auto& tr = *w.get<scene::Transform>(e);
    const auto target = an::compose(root, pose);
    const float recovery = std::clamp(d.recovery, 0.01f, 30.0f);
    const float weight = std::clamp(d.weight, 0.0f, 1.0f);
    const bool hit = d.hit_tick && !control.limp && !control.rising;
    const float elapsed = static_cast<float>(d.hit_tick * dt);
    const float fraction = hit ? std::max(0.0f, 1 - elapsed / recovery) : 0;
    d.blend = control.limp ? 1 : control.rising ? 0 : weight + (1 - weight) * fraction;
    if (hit && d.hit_tick == 1 && elapsed >= recovery) d.blend = 1;
    d.hit_tick = fraction > 0 ? d.hit_tick + 1 : 0;
    d.powered = !control.limp && d.blend > 0 && d.strength > 0 && d.max_force > 0;
    if (d.blend > 0) {
        if (rb.motion == MotionType::Kinematic) {
            // MoveKinematic measured the last two fixed targets at the actual shape COM.
            const auto previous = body_state(w, e);
            if (previous.exists && previous.motion == MotionType::Kinematic) {
                const auto local = an::compose(an::inverse(root), {previous.position, previous.rotation, {1, 1, 1}});
                tr.position = local.t;
                tr.rotation = local.r;
                rb.linear_velocity = previous.linear_velocity;
                rb.angular_velocity = previous.angular_velocity;
            }
        } else if (!d.sampled && d.powered) {
            tr.position = pose.t;
            tr.rotation = pose.r;
        }
        rb.motion = MotionType::Dynamic;
    } else {
        rb.motion = MotionType::Kinematic;
        tr.position = pose.t;
        tr.rotation = pose.r;
        rb.linear_velocity = rb.angular_velocity = {};
        rb.sleeping = false;
    }
    d.sampled = true;
    if (!control.limp && !control.rising && finite3(target.t) && std::isfinite(an::qdot(target.r, target.r)))
        detail::table(w).motor_targets[e.id()] = {.position = target.t, .rotation = target.r, .muscles = muscles};
}

// How far a step may take it.
float reach_of(const ecs::World& w, ecs::Entity actor, float height) {
    const float angle = step_angle_of(w, actor) * kDegree;
    return height * core::detmath::sinf(angle) / core::detmath::cosf(angle);
}

// Moves a pushed character on its way, on the ground and around what stands in it.
void give_way(ecs::World& w, ecs::Entity actor, an::PhysicalAnimation& control, double dt) {
    if (control.push.x == 0 && control.push.z == 0) return;
    constexpr float kThere = 0.002f;  // metres
    const auto body = weight_of(w, actor);
    if (control.limp || control.rising || !(body.height > 0.05f)) {
        control.push = {};
        return;
    }
    const float rate = std::sqrt(kGravity / body.height), most = reach_of(w, actor, body.height);
    if (const float far = an::length(control.push); far > most) control.push = an::mul(control.push, most / far);
    const Vec3 way = an::mul(control.push, 1 - core::detmath::expf(-rate * static_cast<float>(dt)));
    const auto capsule = motor_of(w, actor), mover = moved_by(w, actor);
    scene::lead_transform(w, mover);
    Vec3 went = way;
    if (capsule.valid() && w.has<scene::Transform>(capsule)) {
        auto& m = *w.get<CharacterMotor>(capsule);
        auto& tr = *w.get<scene::Transform>(capsule);
        MoveSettings ms;
        ms.radius = m.radius;
        ms.height = m.height;
        ms.max_slope = m.max_slope;
        ms.step_height = m.step_height;
        ms.ground_snap = m.ground_snap;
        ms.skin = m.skin;
        ms.statics_only = m.statics_only;
        ms.filter.ignore = caster_of(w, capsule);
        ms.filter.ignore_below = parts_of(w, capsule);
        const auto moved = move(w, tr.position, way, ms);
        went = an::sub(moved.position, tr.position);
        tr.position = moved.position;
        const auto ground = m.ground.id != 0 ? body_state(w, ecs::Entity::from_id(m.ground.id)) : BodyState{};
        if (ground.exists) m.ground_local = an::qrotate(an::qconj(ground.rotation), an::sub(moved.position, ground.position));
    } else {
        const auto parent = ecs::parent_of(w, actor);
        auto& tr = *w.get<scene::Transform>(actor);
        const auto into = parent.valid() ? scene::world_matrix(w, parent).inverse() : an::Mat4::identity();
        tr.position = an::add(tr.position, an::sub(into.transform_point(way), into.transform_point({})));
    }
    (void)scene::follow_transform(w, mover);
    // a wall ends the way
    const bool blocked = an::dot(went, way) < 0.5f * an::dot(way, way);
    control.push = blocked ? Vec3{} : an::sub(control.push, way);
    if (an::length(control.push) < kThere) control.push = {};
}

// The bodies go at the speed the hit gave the whole character, as far as they do not yet: all of them as it lets go, the struck group while it stands.
void go_along(ecs::World& w, ecs::Entity actor, const an::PhysicalAnimation& control, const std::vector<Link>& links) {
    const auto body = weight_of(w, actor);
    if (!(body.height > 0.05f)) return;
    float far = an::length(control.push);
    const Vec3 way = an::normalize(control.push);
    // what no step can catch is still in it when it falls
    if (const float most = reach_of(w, actor, body.height); control.limp && most > 0 && far <= most) {
        const float lean = std::min(control.lean, 80.0f) * kDegree;
        far *= std::max(1.0f, body.height * core::detmath::sinf(lean) / core::detmath::cosf(lean) / most);
    }
    const float speed = far * std::sqrt(kGravity / body.height);
    for (const auto& link : links) {
        if (!control.limp && w.get_read<an::RagdollDrive>(link.body)->hit_tick != 1) continue;
        const float lacks = std::min((control.limp ? 1 - kKick : 1.0f) * speed, speed - an::dot(body_state(w, link.body).linear_velocity, way));
        if (lacks > 0) add_force(w, link.body, an::mul(way, lacks), ForceMode::VelocityChange);
    }
}

// Who falls out of a stagger falls on at its speed.
void fall_on(const ecs::World& w, ecs::Entity actor, an::PhysicalAnimation& control) {
    const Vec3 speed = an::pace_of(w, actor).push;
    const auto body = weight_of(w, actor);
    if (!control.limp || control.fall_ticks != 1 || an::dot(control.push, control.push) > 0 || an::dot(speed, speed) == 0 || !(body.height > 0.05f)) return;
    control.push = an::mul(speed, std::sqrt(body.height / kGravity));
    control.lean = core::detmath::atan2f(an::length(control.push), body.height) / kDegree;
}

// A gait catches a hit by itself, and who takes no steps does not go with it: the struck limb takes the rest.
void run_on(ecs::World& w, ecs::Entity actor, an::PhysicalAnimation& control, const std::vector<Link>& links) {
    if (control.limp || an::dot(control.push, control.push) == 0 || (control.step_angle > 0 && !under_way(w, actor))) return;
    const auto struck = [&](const Link& link) { return w.get_read<an::RagdollDrive>(link.body)->hit_tick == 1; };
    float mass = 0;
    for (const auto& link : links) if (struck(link)) mass += w.get_read<RigidBody>(link.body)->mass;
    if (!(mass > 0)) return;
    const auto body = weight_of(w, actor);
    if (!(body.height > 0.05f)) return;
    const Vec3 speed = an::mul(control.push, (1 - kKick) * std::sqrt(kGravity / body.height) * body.mass / mass);
    for (const auto& link : links) if (struck(link)) add_force(w, link.body, speed, ForceMode::VelocityChange);
    control.push = {};
}

using Role = an::FullBodyRig;

// Pushed off its balance it bends the way it goes, and its arms fly up on the other side.
void balance(ecs::World& w, ecs::Entity actor, const an::PhysicalAnimation& control, const an::Definition& def, Quat root, an::Pose& model) {
    constexpr float kBends = 24, kHolds = 0.5f, kFlings = 0.8f, kElbow = 45;  // degrees, two shares, degrees
    const float far = an::length(control.push);
    if (!(far > 0) || control.limp || control.rising || !(control.step_angle > 0)) return;
    const float most = reach_of(w, actor, weight_of(w, actor).height);
    std::array<int, Role::Count> bones{};
    Vec3 forward;
    if (!(most > 0) || !an::body_roles(w, actor, bones, forward)) return;
    const float off = std::min(1.0f, far / most);
    const auto& parents = def.skeleton.parents;
    const auto turn = [&](int bone, Quat by) {
        const auto first = static_cast<std::size_t>(bone);
        const Vec3 pivot = model[first].t;
        std::vector<bool> moves(model.size(), false);
        for (std::size_t i = first; i < model.size(); ++i) {
            if (i != first && (parents[i] < 0 || !moves[static_cast<std::size_t>(parents[i])])) continue;
            moves[i] = true;
            model[i].t = an::add(pivot, an::qrotate(by, an::sub(model[i].t, pivot)));
            model[i].r = an::qmul(by, model[i].r);
        }
    };
    const Vec3 up = an::qrotate(an::qconj(root), {0, 1, 0}), way = an::normalize(an::qrotate(an::qconj(root), control.push)), tips = an::cross(up, way);
    int spine = 0;
    for (const auto role : {Role::Spine, Role::Chest, Role::UpperChest}) spine += bones[role] >= 0;
    for (const auto role : {Role::Spine, Role::Chest, Role::UpperChest}) if (bones[role] >= 0) turn(bones[role], an::qaxis_angle(tips, off * kBends * kDegree / static_cast<float>(spine)));
    if (bones[Role::Head] >= 0) turn(bones[Role::Head], an::qaxis_angle(tips, -kHolds * off * kBends * kDegree));
    const Vec3 left = an::cross(up, forward);
    for (const auto& [arm, fore, side] : {std::tuple{Role::LeftUpperArm, Role::LeftLowerArm, 1.0f}, std::tuple{Role::RightUpperArm, Role::RightLowerArm, -1.0f}}) {
        if (bones[arm] < 0 || bones[fore] < 0) continue;
        const auto along = [&] { return an::normalize(an::sub(model[static_cast<std::size_t>(bones[fore])].t, model[static_cast<std::size_t>(bones[arm])].t)); };
        const Vec3 fling = an::normalize(an::add(an::mul(left, side), an::sub(an::mul(up, 0.1f), an::mul(way, 0.9f))));
        turn(bones[arm], an::qnlerp(Quat{}, an::qfrom_to(along(), fling), off * kFlings));
        turn(bones[fore], an::qaxis_angle(an::normalize(an::cross(along(), an::add(forward, up))), off * kElbow * kDegree));
    }
}

// The bodies of a falling character by role, as they are now and as they stand at rest.
struct Faller {
    ecs::World& w;
    const an::Pose& rest;
    std::array<ecs::Entity, Role::Count> body{};
    std::array<int, Role::Count> bones{};
    float weight = 0;  // N m: what the whole body weighs at the height of its pelvis

    [[nodiscard]] bool has(std::size_t role) const { return body[role].valid(); }
    [[nodiscard]] Quat still(std::size_t role) const { return rest[static_cast<std::size_t>(bones[role])].r; }
    [[nodiscard]] BodyState now(std::size_t role) const { return body_state(w, body[role]); }
    // from the rest pose to the world, as the bone has turned
    [[nodiscard]] Quat turned(std::size_t role) const { return an::qmul(now(role).rotation, an::qconj(still(role))); }
    // Pulls a bone's joint to `turn` from its place at rest against the bone it hangs on, `turn` in the rest pose's axes.
    void bend(std::size_t role, std::size_t on, Quat turn, float share) const {
        if (!has(role) || !has(on) || !(share > 0)) return;
        constexpr float kFull = 0.5f, kSlow = 0.12f;  // radians off at which a joint pulls with all it has, seconds it takes to get there
        const float most = share * weight, stiff = most / kFull;
        const Quat goal = an::qmul(an::qconj(still(on)), an::qmul(turn, still(role)));
        detail::table(w).motor_targets[body[role].id()] = {{}, goal, most, stiff, stiff * kSlow};
    }
};

// The shape of a body over the plane under it: how far it still has to fall.
float above(const ecs::World& w, ecs::Entity body, const BodyState& at, Vec3 point, Vec3 normal) {
    const auto* shape = w.get_read<Collider>(body);
    if (!shape) return an::dot(an::sub(at.position, point), normal);
    const Vec3 middle = an::add(at.position, an::qrotate(at.rotation, shape->center));
    return an::dot(an::sub(middle, point), normal) - 0.5f * std::min({shape->size.x, shape->size.y, shape->size.z});
}

// The rotation that lays a limb from `along` to `way` with its inner side from `inner` towards `side`.
Quat lay(Vec3 along, Vec3 inner, Vec3 way, Vec3 side) {
    const Quat swing = an::qfrom_to(along, way);
    const auto flat = [&](Vec3 v) { return an::sub(v, an::mul(way, an::dot(v, way))); };
    const Vec3 from = flat(an::qrotate(swing, inner)), to = flat(side);
    if (an::dot(from, from) < 1e-6f || an::dot(to, to) < 1e-6f) return swing;
    return an::qmul(an::qaxis_angle(way, core::detmath::atan2f(an::dot(an::cross(from, to), way), an::dot(from, to))), swing);
}

// A falling body protects itself by its joints alone: it sits or kneels down, curls away from the ground, holds its head off it and
// reaches for it with its arms; every joint gives way at its torque, and after the touch all of them let go.
void brace_fall(ecs::World& w, ecs::Entity actor, an::PhysicalAnimation& control, const an::Definition& def, const std::vector<Link>& links, float dt) {
    constexpr float kReacts = 0.03f, kTenses = 0.12f, kLetsGo = 0.5f, kLaysDown = 1.2f, kDrops = 0.4f, kOpens = 0.15f, kLies = 0.03f, kStill = 0.3f;  // six times in seconds, metres, m/s
    an::Pose rest;
    def.skeleton.to_model(def.skeleton.rest, rest);
    Faller me{w, rest};
    Vec3 forward;
    if (!an::body_roles(w, actor, me.bones, forward)) return;
    float mass = 0;
    for (const auto& link : links) {
        mass += w.get_read<RigidBody>(link.body)->mass;
        for (std::size_t role = 0; role < Role::Count; ++role) if (me.bones[role] == static_cast<int>(link.bone)) me.body[role] = link.body;
    }
    const std::size_t chest = me.has(Role::UpperChest) ? Role::UpperChest : me.has(Role::Chest) ? Role::Chest : Role::Spine;
    if (!me.has(Role::Hips) || !me.has(chest)) return;
    const auto pelvis = me.now(Role::Hips), trunk = me.now(chest);
    if (!pelvis.exists || !trunk.exists) return;
    const Vec3 up{0, 1, 0}, left = an::cross(up, forward);
    const Quat hips = me.turned(Role::Hips), upper = me.turned(chest);

    // where it falls: as the chest leaves the pelvis and as it moves; a body that sinks straight down sits down
    if (control.touch_ticks == 0) {
        constexpr float kAhead = 0.3f, kFollows = 0.25f;
        Vec3 way = an::add(an::sub(trunk.position, pelvis.position), an::mul(trunk.linear_velocity, kAhead));
        if (control.fall_ticks == 1) way = an::add(an::add(way, control.push), an::mul(an::qrotate(hips, forward), -0.05f));
        way.y = 0;
        if (const float far = an::length(way); far > 1e-3f) {
            way = an::mul(way, 1 / far);
            control.fall = control.fall_ticks == 1 ? way : an::normalize(an::lerp(control.fall, way, kFollows));
        }
    }
    Hit ground;
    const bool found = ground_under(w, actor, an::add(pelvis.position, {0, 0.1f, 0}), control.ground_distance, ground);
    const bool lies = found && above(w, me.body[chest], trunk, ground.point, ground.normal) < kLies;
    const bool still = static_cast<float>(control.fall_ticks) * dt > 1 && an::length(pelvis.linear_velocity) < kStill;
    if (control.touch_ticks > 0 || lies || still) ++control.touch_ticks;

    const float since = static_cast<float>(control.fall_ticks) * dt, tense = std::clamp((since - kReacts) / kTenses, 0.0f, 1.0f);
    // once it lies its legs drop and its arms let go, the trunk and the neck lay the head down before they do
    const float lying = static_cast<float>(control.touch_ticks) * dt, holds = std::max(0.0f, 1 - lying / kLaysDown), stands = std::max(0.0f, 1 - lying / kDrops), laid = std::min(1.0f, lying / kLaysDown);
    // it curls as its back or its face comes near the ground, and stands up straight until then
    const Vec3 tall = an::qrotate(upper, up);
    const float tilts = std::clamp(core::detmath::atan2f(an::dot(tall, control.fall), tall.y) / (20 * kDegree), 0.0f, 1.0f);
    const float curls = (1 - laid * laid * (3 - 2 * laid)) * tilts * tilts * (3 - 2 * tilts), carries = std::clamp(1 + (kLaysDown - lying) / kLetsGo, 0.0f, 1.0f);
    const float reach = tense * tense * (3 - 2 * tense);  // the legs and the trunk are tense as it stands, the arms start with the fright
    if (!(carries > 0)) return;
    me.weight = mass * kGravity * rest[static_cast<std::size_t>(me.bones[Role::Hips])].t.y * an::bone_of(scene::world_matrix(w, actor)).s.y * std::clamp(control.brace, 0.0f, 1.0f);

    // the axis it tips over stays the same in the body while it falls: how much of the fall goes to the front, the back and the side
    const Vec3 tips = an::cross(up, control.fall), axis = an::qrotate(an::qconj(hips), tips);
    const float to_front = an::dot(axis, left), front = std::max(0.0f, to_front), back = std::max(0.0f, -to_front), side = -an::dot(axis, forward);
    const auto away = [&](std::size_t from, float degrees) { return an::qaxis_angle(an::normalize(an::qrotate(an::qconj(me.turned(from)), tips)), -degrees * kDegree); };

    const std::size_t spine[]{Role::Hips, Role::Spine, Role::Chest, Role::UpperChest};
    std::size_t on = Role::Hips;
    for (const auto role : spine) {
        if (role == Role::Hips || !me.has(role)) continue;
        me.bend(role, on, away(on, curls * (14 * back + 4 * front + 8 * std::abs(side))), 0.16f * carries);
        on = role;
    }
    if (me.has(Role::Neck)) {
        me.bend(Role::Neck, on, away(on, 20 * curls), 0.1f * carries);
        on = Role::Neck;
    }
    // on the way to its face it turns the head to the side it does not fall to
    me.bend(Role::Head, on, an::qmul(an::qaxis_angle(up, (side > 0 ? -35 : 35) * front * kDegree), away(on, (me.has(Role::Neck) ? 18.0f : 36.0f) * curls)), 0.1f * carries);

    // the legs give way under the weight, they do not pull it down
    constexpr float kSinks = 0.5f;  // seconds
    const float sinks = std::min(1.0f, since / kSinks), bent = sinks * sinks * (3 - 2 * sinks);
    // once it lies the hips open, so its feet come back to the ground
    const Vec3 stands_up = an::qrotate(hips, up);
    const float leans = std::max(0.0f, core::detmath::atan2f(an::dot(stands_up, control.fall), stands_up.y)) / kDegree;
    const float hip = bent * std::max(0.0f, std::min(75.0f, 70 * back + 35 * front + 45 * std::abs(side)) - leans * back * std::min(1.0f, lying / kOpens)), knee = bent * std::min(95.0f, 85 * back + 95 * front + 75 * std::abs(side));
    constexpr std::size_t legs[2][2] = {{Role::LeftUpperLeg, Role::LeftLowerLeg}, {Role::RightUpperLeg, Role::RightLowerLeg}};
    for (const auto& leg : legs) {
        me.bend(leg[0], Role::Hips, an::qaxis_angle(left, -hip * kDegree), 0.2f * stands);
        me.bend(leg[1], leg[0], an::qaxis_angle(left, knee * kDegree), 0.16f * stands);
    }

    const float stood = rest[static_cast<std::size_t>(me.bones[Role::Hips])].t.y * an::bone_of(scene::world_matrix(w, actor)).s.y;
    const float high = found ? std::clamp((an::dot(an::sub(pelvis.position, ground.point), ground.normal) / stood - 0.8f) / 0.15f, 0.0f, 1.0f) : 0.0f;
    constexpr std::size_t arms[2][4] = {{Role::LeftShoulder, Role::LeftUpperArm, Role::LeftLowerArm, Role::LeftHand}, {Role::RightShoulder, Role::RightUpperArm, Role::RightLowerArm, Role::RightHand}};
    for (std::size_t i = 0; i < 2; ++i) {
        const auto [shoulder, arm, fore, hand] = arms[i];
        if (!me.has(arm) || !me.has(fore)) continue;
        const Vec3 outward = i == 0 ? left : an::mul(left, -1);
        const std::size_t from = me.has(shoulder) ? shoulder : chest;
        me.bend(shoulder, chest, {}, 0.12f * holds);
        // down and to where it falls; the arm on the far side comes across the front
        const float crosses = std::max(0.0f, i == 0 ? -side : side);
        const Vec3 out = an::qrotate(upper, outward), ahead = an::qrotate(upper, forward);
        Vec3 way = an::add(an::mul(control.fall, 0.45f), an::mul(up, -0.8f));
        way = an::add(way, an::add(an::mul(out, (0.7f * back + 0.25f) * (1 - crosses)), an::mul(ahead, 0.6f * crosses)));
        // they fly up before they reach down
        way = an::lerp(way, an::add(out, an::sub(an::mul(up, 0.1f), an::mul(control.fall, 0.9f))), high);
        const auto at = [&](std::size_t role) { return rest[static_cast<std::size_t>(me.bones[role])].t; };
        const Vec3 along = an::normalize(an::sub(at(fore), at(arm)));
        const Quat to_rest = an::qconj(me.turned(from));
        me.bend(arm, from, lay(along, forward, an::normalize(an::qrotate(to_rest, way)), an::qrotate(to_rest, ahead)), 0.15f * reach * holds);
        // the elbow bends to the front of the body at rest, as its hinge was built
        me.bend(fore, arm, an::qaxis_angle(an::normalize(an::cross(along, forward)), 30 * kDegree), 0.1f * reach * holds);
        me.bend(hand, fore, {}, 0.02f * holds);
    }
}

void drive_actor(ecs::World& w, ecs::Entity actor, double dt) {
    const auto def = an::definition_of(w, actor);
    an::Pose model;
    if (!def || !an::fixed_model_pose(w, actor, model)) return;
    std::vector<Link> links;
    for (const auto ref : ecs::children_of(w, actor)) {
        const auto body = ecs::Entity::from_id(ref.id);
        if (!bound(w, body, actor) || !w.has<scene::Transform>(body)) continue;
        const int bone = def->skeleton.find(schema::intern_text(w.get_read<an::RagdollBone>(body)->bone));
        if (bone >= 0) links.push_back({body, static_cast<std::size_t>(bone)});
    }
    if (links.empty()) return;
    std::sort(links.begin(), links.end(), [](const Link& a, const Link& b) { return a.bone < b.bone; });
    auto& control = *w.get<an::PhysicalAnimation>(actor);
    const bool authority = has_ragdoll_authority(w, actor);
    if (authority) {
        if (control.limp || def->graph.layers.empty()) control.rising = false;
        if (!control.limp || !rested(w, links, control)) control.rest_ticks = 0;
        else if (static_cast<float>(control.rest_ticks * dt) < control.rest_seconds) ++control.rest_ticks;
        if (control.rising) {
            ++control.rise_ticks;
            const auto& state = *w.get_read<an::AnimatorState>(actor);
            const auto info = an::current_state(*def, state, 0, {state.parameters.data(), state.parameters.size()});
            if (static_cast<float>(control.rise_ticks * dt) >= control.blend_seconds && (info.normalized_time >= 1 ||
                def->graph.state(def->graph.layers.front(), schema::intern_text(control.supine ? control.face_up : control.face_down)) != state.layers[0].state))
                control.rising = false;
        }
    }
    if ((authority && control.limp && control.get_up && static_cast<float>(control.rest_ticks * dt) >= control.rest_seconds) ||
        (!authority && control.rising && control.rise_serial != control.applied_serial)) {
        (void)begin_rise(w, actor, control, *def, links, model, authority);
    }
    if (!control.rising && control.resume_matcher) {
        if (auto* matcher = w.get<an::MotionMatcher>(actor)) matcher->enabled = true;
        control.resume_matcher = false;
    }
    if (!control.limp) control.fall_ticks = control.touch_ticks = 0;
    else ++control.fall_ticks;
    fall_on(w, actor, control);
    run_on(w, actor, control, links);
    if (an::dot(control.push, control.push) > 0 && (!control.limp || control.fall_ticks == 1)) go_along(w, actor, control, links);
    if (control.limp && control.brace > 0) brace_fall(w, actor, control, *def, links, static_cast<float>(dt));
    if (authority) give_way(w, actor, control, dt);
    const auto root = an::bone_of(scene::world_matrix(w, actor));
    balance(w, actor, control, *def, root.r, model);
    const an::MoveBalance hold = an::balance_of(w, actor);
    std::array<int, an::FullBodyRig::Count> roles;
    Vec3 forward;
    const bool weaker = !hold.own_muscles() && an::body_roles(w, actor, roles, forward);
    for (const auto& l : links) drive_body(w, l.body, control, root, model[l.bone], dt, weaker ? hold.of(an::body_part_of(def->skeleton, roles, static_cast<int>(l.bone))) : 1.0f);
}
}  // namespace

void drive_ragdolls(ecs::World& w, double dt) {
    JAGE_PROFILE_ZONE("physics.physical_animation", "physics");
    an::link_animation_components();
    if (!(dt > 0) || !std::isfinite(dt)) return;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<an::PhysicalAnimation>(), ecs::type_id<an::Animator>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r)) drive_actor(w, v.entities()[r], dt);
}

namespace {
bool probe_physical_animation() {
    ecs::World w;
    const auto actor = w.create<scene::Transform, animation::PhysicalAnimation>();
    const auto body = w.create<scene::Transform, Collider, RigidBody, animation::RagdollDrive, animation::RagdollBone>();
    if (!ecs::set_parent(w, body, actor)) return false;
    *w.get<animation::RagdollBone>(body) = {{actor.id()}, schema::intern("pelvis")};
    w.get<RigidBody>(body)->mass = 5;
    auto& d = *w.get<animation::RagdollDrive>(body);
    d.weight = 1;
    const animation::Bone target{{0, 1, 0}, {}, {1, 1, 1}};
    constexpr float dt = 1.0f / 60;
    if (!apply_hit(w, actor, "pelvis", {0, 1, 0}, {8, 0, 0})) return false;
    float peak = 0;
    for (int i = 0; i < 60; ++i) {
        drive_body(w, body, *w.get_read<animation::PhysicalAnimation>(actor), {}, target, static_cast<double>(dt), 1);
        step(w, dt);
        peak = std::max(peak, w.get_read<scene::Transform>(body)->position.x);
    }
    const auto at = w.get_read<scene::Transform>(body)->position;
    const bool back = peak > 0.001f && animation::length(animation::sub(at, target.t)) < 0.01f && d.hit_tick == 0;
    // a hit it cannot stand moves it on as far as a step may catch
    auto& control = *w.get<animation::PhysicalAnimation>(actor);
    control.step_angle = 20;
    if (!apply_hit(w, actor, "pelvis", {0, 1, 0}, {8, 0, 0})) return false;
    for (int i = 0; i < 180; ++i) give_way(w, actor, control, static_cast<double>(dt));
    return back && control.lean > 20 && std::abs(w.get_read<scene::Transform>(actor)->position.x - 0.364f) < 0.02f;
}
}  // namespace
}  // namespace jage::physics

JAGE_TEST_SCENE_PROBE("physical-animation", "physics", &jage::physics::probe_physical_animation);
