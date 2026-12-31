#include "jage/character/first_person.hpp"
#include "jage/character/pace.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

#include "jage/animation/animator.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"

using jage::character::AirPhase;
using jage::character::CharacterUse;
using jage::character::FirstPerson;
using jage::character::UseOutcome;
using jage::character::UseTarget;

template <> struct jage::schema::EnumTraits<AirPhase> {
    static constexpr std::string_view name = "AirPhase";
    static inline const ::jage::schema::EnumEntry entries[] = {{"Ground", 0}, {"Jump", 1}, {"Fall", 2}, {"Land", 3}};
};

JAGE_ENUM(UseOutcome, {"None", 0}, {"Activated", 1}, {"Locked", 2}, {"Blocked", 3}, {"OutOfRange", 4});

JAGE_COMPONENT_IMPL(FirstPerson, 1) {
    b.doc("first-person and hybrid character controller on CharacterMotor with look, zoom and target use (manual 35)");
    JAGE_FIELD(eye_height).min(0.1).doc("standing eye height in metres above the capsule feet");
    JAGE_FIELD(crouch_height).min(0).doc("crouched capsule height in metres, at least the diameter");
    JAGE_FIELD(crouch_speed).min(0).doc("crouched speed in metres per second, capped at walk speed");
    JAGE_FIELD(pitch_limit).range(1, 89).doc("maximum absolute vertical look pitch in degrees");
    JAGE_FIELD(use_range).min(0).doc("maximum interaction distance from the eye in metres, zero disables use");
    JAGE_FIELD(use_layers).doc("physics collider layers tested by look and line-of-sight queries");
    JAGE_FIELD(follow_distance).min(0).doc("remembered follow distance in metres when toggling out of first-person");
    JAGE_FIELD(crossover_distance).min(0).doc("hybrid camera distance at or below which first-person view is active");
    JAGE_FIELD(min_distance).min(0).doc("minimum hybrid zoom distance in metres");
    JAGE_FIELD(max_distance).min(0).doc("maximum hybrid zoom distance in metres");
    JAGE_FIELD(zoom_speed).min(0).doc("metres of camera distance changed per zoom wheel step");
    JAGE_FIELD(yaw).predicted().owner_only().period(360).doc("world look heading in degrees about +Y, 0 along +Z");
    JAGE_FIELD(pitch).predicted().owner_only().range(-89, 89).doc("vertical look angle in degrees, positive looks up");
    JAGE_FIELD(view_distance).predicted().owner_only().min(0).doc("active hybrid camera distance in metres");
    JAGE_FIELD(crouched).read_only().predicted().doc("the capsule is short, including under a low ceiling");
    JAGE_FIELD(gait).read_only().predicted().doc("0 idle, 1 walk, 2 run, 3 sprint");
    JAGE_FIELD(air).read_only().predicted().doc("ground, rising, falling or first tick after landing");
    JAGE_FIELD(landings).read_only().predicted().doc("landings counted modulo 256");
    JAGE_FIELD(height).read_only().predicted().doc("active swept capsule height in metres");
    JAGE_FIELD(velocity).read_only().predicted().doc("resolved world motion in metres per second excluding support travel");
    JAGE_FIELD(first_person).read_only().predicted().owner_only().doc("true when view_distance sits at or below crossover_distance");
    JAGE_FIELD(carrier).read_only().predicted().owner_only().doc("ground carrier entity tracked for rotational yaw carry");
    JAGE_FIELD(carrier_yaw).read_only().predicted().owner_only().period(360).doc("last observed world yaw of the ground carrier in degrees");
    JAGE_FIELD(carrier_yaw_offset).read_only().predicted().owner_only().period(360).doc("accumulated heading carry from rotating ground supports in degrees");
    JAGE_FIELD(focus_target).read_only().predicted().owner_only().doc("UseTarget currently under the crosshair and within range");
    JAGE_FIELD(focus_distance).read_only().predicted().owner_only().doc("distance in metres from the eye to focus_target");
    JAGE_FIELD(last_used).read_only().predicted().doc("most recent UseTarget activated by this character");
    JAGE_FIELD(last_outcome).read_only().predicted().owner_only().doc("outcome of the most recent use press");
    JAGE_FIELD(use_count).read_only().predicted().doc("total successful activations performed by this character");
}

JAGE_COMPONENT_IMPL(UseTarget, 1) {
    b.doc("deterministic target entity a first-person or top-down character can aim at and use (manual 35)");
    JAGE_FIELD(range).min(0).doc("maximum activation range in metres");
    JAGE_FIELD(enabled).doc("disabled targets are skipped by focus and use");
    JAGE_FIELD(locked).doc("locked targets stay focusable but refuse activation with Locked");
    JAGE_FIELD(line_of_sight).doc("require an unobstructed physics ray from the eye to the target");
    JAGE_FIELD(offset).doc("local aim point offset from the target origin in metres");
    JAGE_FIELD(uses).read_only().predicted().doc("count of successful activations");
    JAGE_FIELD(last_actor).read_only().predicted().doc("last character entity that activated this target");
}

JAGE_EVENT_IMPL(CharacterUse, 1) {
    b.doc("emitted when a character presses use on a target (manual 35)");
    JAGE_FIELD(actor).doc("character entity performing the use action");
    JAGE_FIELD(target).doc("focused target entity, empty when none was in focus");
    JAGE_FIELD(outcome).doc("Activated, Locked, Blocked, OutOfRange or None");
}

namespace jage::character {
namespace {

using physics::CharacterMotor;
using physics::Hit;
using physics::QueryFilter;
using schema::Quat;
using schema::Vec3;

constexpr float kRadians = 0.01745329252f;
constexpr float kDegrees = 57.2957795131f;
constexpr float kUseConeCos = 0.9659258263f;

float finite_or(float value, float fallback) noexcept {
    return std::isfinite(value) ? value : fallback;
}

float wrap_degrees(float degrees) noexcept {
    if (!std::isfinite(degrees)) return 0.0f;
    float wrapped = static_cast<float>(core::detmath::fmod(static_cast<double>(degrees), 360.0));
    if (wrapped >= 180.0f) wrapped -= 360.0f;
    if (wrapped < -180.0f) wrapped += 360.0f;
    return wrapped;
}

float quat_yaw_degrees(Quat q) noexcept {
    const float fx = 2.0f * (q.x * q.z + q.w * q.y);
    const float fz = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
    return wrap_degrees(core::detmath::atan2f(fx, fz) * kDegrees);
}

QueryFilter movement_filter(ecs::World& w, ecs::Entity e, bool statics) {
    QueryFilter f;
    f.ignore = physics::body_of(w, e);
    f.ignore_below = physics::parts_of(w, e);
    f.kinematics = f.dynamics = !statics;
    return f;
}

bool stands_clear(ecs::World& w, ecs::Entity e, Vec3 feet, const CharacterMotor& m, float short_height) {
    const float gain = m.height - short_height;
    if (gain <= 1e-4f) return true;
    const physics::QueryShape capsule{physics::QueryShapeKind::Capsule, {2 * m.radius, short_height, 2 * m.radius}, {}};
    Vec3 origin = feet;
    origin.y += short_height * 0.5f;
    Hit hit;
    return !physics::sweep(w, capsule, origin, {0, 1, 0}, gain + m.skin, hit, movement_filter(w, e, m.statics_only));
}

void fit_capsule_collider(ecs::World& w, ecs::Entity e, const CharacterMotor& m, float height) {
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

bool entity_matches_target(ecs::World& w, ecs::Entity hit_entity, ecs::Entity target) {
    return hit_entity.valid() && (hit_entity == target || (w.alive(hit_entity) && physics::body_of(w, hit_entity) == target));
}

bool probe() {
    ecs::World w;
    const auto fx = make_first_person_fixture(w);
    physics::sync(w);
    auto& tr = *w.get<scene::Transform>(fx.character);
    auto& motor = *w.get<CharacterMotor>(fx.character);
    auto& fp = *w.get<FirstPerson>(fx.character);
    FirstPersonControl in{};
    in.use = true;
    CharacterUse ev{};
    step_first_person(w, fx.character, tr, motor, fp, &in, {}, 1.0f / 60.0f, &ev);
    const auto* target = w.get_read<UseTarget>(fx.target);
    const bool ok = motor.grounded && fp.first_person && fp.use_count == 1 &&
                    fp.last_used.id == fx.target.id() && ev.outcome == UseOutcome::Activated &&
                    target && target->uses == 1;
    physics::release(w);
    return ok;
}
JAGE_TEST_SCENE_PROBE("first-person", "character", &probe);

}  // namespace

schema::Vec3 aim_direction(float yaw_degrees, float pitch_degrees) noexcept {
    const float yaw = wrap_degrees(yaw_degrees) * kRadians;
    const float pitch = std::clamp(finite_or(pitch_degrees, 0.0f), -89.0f, 89.0f) * kRadians;
    const float horiz = core::detmath::cosf(pitch);
    return {core::detmath::sinf(yaw) * horiz, core::detmath::sinf(pitch), core::detmath::cosf(yaw) * horiz};
}

schema::Vec3 eye_position(const scene::Transform& transform, const physics::CharacterMotor& motor,
                          const FirstPerson& state) noexcept {
    const float standing = motor.height > 0 ? motor.height : physics::kFigureHeight;
    const float active_h = state.height > 0 ? state.height : (state.crouched ? state.crouch_height : standing);
    const float scale = std::clamp(active_h / standing, 0.0f, 1.0f);
    const float eye = std::max(0.1f, finite_or(state.eye_height, 1.6f));
    return {transform.position.x, transform.position.y + eye * scale, transform.position.z};
}

float first_person_stance_scale(const ecs::World& world, ecs::Entity entity) noexcept {
    const auto* fp = world.get_read<FirstPerson>(entity);
    const auto* m = world.get_read<CharacterMotor>(entity);
    if (!fp || !m || !(m->height > 0)) return 1.0f;
    const float active_h = fp->height > 0 ? fp->height : (fp->crouched ? fp->crouch_height : m->height);
    return std::clamp(active_h / m->height, 0.0f, 1.0f);
}

UseHit find_use_target(ecs::World& world, ecs::Entity actor, schema::Vec3 eye, schema::Vec3 direction,
                       float range, std::uint16_t layers, bool* saw_blocked, bool* saw_out_of_range,
                       ecs::Query* target_query) {
    if (saw_blocked) *saw_blocked = false;
    if (saw_out_of_range) *saw_out_of_range = false;
    if (!(range > 0) || !std::isfinite(range)) return {};
    const float dir_len = scene::length(direction);
    if (!(dir_len > 1e-6f) || !std::isfinite(dir_len)) return {};
    const Vec3 dir{direction.x / dir_len, direction.y / dir_len, direction.z / dir_len};

    QueryFilter filter;
    filter.layers = layers;
    filter.ignore = physics::body_of(world, actor);
    filter.ignore_below = physics::parts_of(world, actor);
    filter.statics = true;
    filter.kinematics = true;
    filter.dynamics = true;
    filter.triggers = false;

    // Direct ray along the crosshair hits collider-backed targets first.
    Hit primary;
    if (physics::raycast(world, eye, dir, range, primary, filter)) {
        for (const ecs::Entity cand : {primary.entity, primary.body}) {
            if (!cand.valid() || cand == actor || !world.alive(cand) || !world.enabled(cand)) continue;
            const auto* target = world.get_read<UseTarget>(cand);
            if (!target || !target->enabled) continue;
            const float limit = std::min(range, std::max(0.0f, finite_or(target->range, 0.0f)));
            if (primary.distance <= limit) return {cand, primary.distance};
            if (saw_out_of_range) *saw_out_of_range = true;
        }
    }

    // Deterministic cone search over enabled targets with line-of-sight check.
    UseHit best{};
    bool found = false;
    std::optional<ecs::Query> local_query;
    ecs::Query* targets = target_query;
    if (!targets) {
        local_query.emplace(world, ecs::QueryDesc{{ecs::type_id<scene::Transform>(), ecs::type_id<UseTarget>()}, {}, {}, {}, false});
        targets = &*local_query;
    }
    targets->each_chunk([&](ecs::ChunkView& chunk) {
        const auto rows = chunk.get_read<UseTarget>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            if (!chunk.enabled(i)) continue;
            const ecs::Entity e = chunk.entities()[i];
            if (e == actor) continue;
            const UseTarget& t = rows[i];
            if (!t.enabled) continue;
            const float limit = std::min(range, std::max(0.0f, finite_or(t.range, 0.0f)));
            if (!(limit > 0)) continue;
            const Vec3 focus = scene::world_matrix(world, e).transform_point(t.offset);
            const Vec3 delta{focus.x - eye.x, focus.y - eye.y, focus.z - eye.z};
            const float dist = scene::length(delta);
            if (!std::isfinite(dist)) continue;
            Vec3 to_target = dir;
            if (dist > 1e-5f) {
                to_target = {delta.x / dist, delta.y / dist, delta.z / dist};
                const float align = to_target.x * dir.x + to_target.y * dir.y + to_target.z * dir.z;
                if (align < kUseConeCos) continue;
            }
            if (dist > limit) {
                if (saw_out_of_range) *saw_out_of_range = true;
                continue;
            }
            if (t.line_of_sight && dist > 1e-4f) {
                Hit los;
                if (physics::raycast(world, eye, to_target, dist, los, filter) &&
                    !entity_matches_target(world, los.entity, e) && !entity_matches_target(world, los.body, e) &&
                    los.distance < dist - 0.02f) {
                    if (saw_blocked) *saw_blocked = true;
                    continue;
                }
            }
            if (!found || dist < best.distance || (dist == best.distance && e.id() < best.entity.id())) {
                best = {e, dist};
                found = true;
            }
        }
    });
    return best;
}

void step_first_person(ecs::World& world, ecs::Entity entity, scene::Transform& transform,
                       physics::CharacterMotor& motor, FirstPerson& state, const FirstPersonControl* fp_input,
                       physics::MotorInput input, float dt, CharacterUse* event, bool authoritative,
                       ecs::Query* target_query) {
    JAGE_PROFILE_ZONE("character.first_person", "character");
    if (!(dt > 0 && dt <= 0.25f && motor.height >= 2 * motor.radius && motor.radius > 0)) return;
    const bool grounded_before = motor.grounded;

    // Carry horizontal look yaw when standing on a rotating kinematic carrier.
    float carrier_delta = 0.0f;
    if (motor.ground.id != 0) {
        const ecs::Entity ground_entity = ecs::Entity::from_id(motor.ground.id);
        const physics::BodyState g = physics::body_state(world, ground_entity);
        if (g.exists) {
            const float current_yaw = quat_yaw_degrees(g.rotation);
            if (state.carrier.id == motor.ground.id) carrier_delta = wrap_degrees(current_yaw - state.carrier_yaw);
            state.carrier = motor.ground;
            state.carrier_yaw = current_yaw;
        } else {
            state.carrier = {};
            state.carrier_yaw = 0.0f;
        }
    } else {
        state.carrier = {};
        state.carrier_yaw = 0.0f;
    }

    const float pitch_limit = std::clamp(finite_or(state.pitch_limit, 85.0f), 1.0f, 89.0f);
    const float min_d = std::max(0.0f, finite_or(state.min_distance, 0.0f));
    const float max_d = std::max(min_d, finite_or(state.max_distance, 12.0f));
    const float cross_d = std::clamp(finite_or(state.crossover_distance, 0.6f), 0.0f, max_d);
    state.view_distance = std::clamp(finite_or(state.view_distance, 0.0f), min_d, max_d);
    state.follow_distance = std::clamp(finite_or(state.follow_distance, 4.0f),
                                       std::min(max_d, std::max(min_d, cross_d + 0.1f)), max_d);

    state.carrier_yaw_offset = wrap_degrees(finite_or(state.carrier_yaw_offset, 0.0f) + carrier_delta);
    const FirstPersonControl fp_in = fp_input ? *fp_input : FirstPersonControl{};
    if (fp_input) {
        const float base_yaw = std::isfinite(fp_in.yaw) ? fp_in.yaw : (state.yaw - state.carrier_yaw_offset);
        state.yaw = wrap_degrees(base_yaw + state.carrier_yaw_offset);
        const float req_pitch = std::isfinite(fp_in.pitch) ? fp_in.pitch : state.pitch;
        state.pitch = std::clamp(req_pitch, -pitch_limit, pitch_limit);
        if (std::isfinite(fp_in.view_distance) && fp_in.view_distance >= 0.0f) {
            state.view_distance = std::clamp(fp_in.view_distance, min_d, max_d);
            if (state.view_distance > cross_d) state.follow_distance = state.view_distance;
        }
        if (fp_in.toggle_view) {
            if (state.view_distance <= cross_d) {
                state.view_distance = state.follow_distance;
            } else {
                state.follow_distance = state.view_distance;
                state.view_distance = std::min(min_d, cross_d);
            }
        }
    } else {
        const float base_yaw = std::isfinite(input.yaw) ? input.yaw : (state.yaw - state.carrier_yaw_offset);
        state.yaw = wrap_degrees(base_yaw + state.carrier_yaw_offset);
        state.pitch = std::clamp(finite_or(state.pitch, 0.0f), -pitch_limit, pitch_limit);
    }
    state.first_person = state.view_distance <= cross_d;

    const float short_height = std::clamp(finite_or(state.crouch_height, 1.15f), 2 * motor.radius, motor.height);
    const Paced paced(world, entity, motor, input);
    const bool crouch = fp_in.crouch && paced.can(animation::MoveAbility::Crouch), rising = state.crouched && !crouch;
    state.crouched = crouch;
    input.jump = input.jump && paced.can(animation::MoveAbility::Jump);
    if (rising && !stands_clear(world, entity, transform.position, motor, short_height)) state.crouched = true;

    input.yaw = state.yaw;
    const float full_height = motor.height;
    const float full_walk = motor.walk_speed;
    if (state.crouched) {
        motor.height = short_height;
        motor.walk_speed = paced.crouched(finite_or(state.crouch_speed, 1.5f));
        if (input.gait != physics::Gait::Idle) input.gait = physics::Gait::Walk;
        input.jump = false;
    }
    (void)physics::motor_step(world, entity, transform, motor, input, dt);
    motor.height = full_height;
    motor.walk_speed = full_walk;

    motor.yaw = state.yaw;
    transform.rotation = animation::qaxis_angle({0, 1, 0}, state.yaw * kRadians);
    (void)scene::follow_transform(world, entity);

    if (motor.ground.id != 0) {
        const physics::BodyState g = physics::body_state(world, ecs::Entity::from_id(motor.ground.id));
        if (g.exists) {
            state.carrier = motor.ground;
            state.carrier_yaw = quat_yaw_degrees(g.rotation);
        }
    } else {
        state.carrier = {};
        state.carrier_yaw = 0.0f;
    }

    state.air = motor.grounded ? (grounded_before ? AirPhase::Ground : AirPhase::Land)
                               : (motor.vertical_velocity > 0 ? AirPhase::Jump : AirPhase::Fall);
    if (state.air == AirPhase::Land) state.landings = static_cast<std::uint8_t>(state.landings + 1);
    state.velocity = motor.velocity;
    state.gait = motor.velocity.x * motor.velocity.x + motor.velocity.z * motor.velocity.z > 0.001f
                     ? static_cast<std::uint8_t>(input.gait)
                     : 0;
    state.height = state.crouched ? short_height : full_height;
    fit_capsule_collider(world, entity, motor, state.height);

    // Evaluate look focus and rising-edge use action from the post-move eye pose.
    const Vec3 eye = eye_position(transform, motor, state);
    const Vec3 dir = aim_direction(state.yaw, state.pitch);
    bool saw_blocked = false;
    bool saw_out_of_range = false;
    const UseHit focus = find_use_target(world, entity, eye, dir, state.use_range, state.use_layers,
                                         &saw_blocked, &saw_out_of_range, target_query);
    state.focus_target = {focus.entity.valid() ? focus.entity.id() : 0};
    state.focus_distance = focus.entity.valid() ? focus.distance : 0.0f;

    if (fp_in.use) {
        UseOutcome outcome = UseOutcome::None;
        ecs::Entity target_entity{};
        if (focus.entity.valid()) {
            target_entity = focus.entity;
            auto* target = world.get<UseTarget>(focus.entity);
            if (target && target->enabled) {
                if (target->locked) {
                    outcome = UseOutcome::Locked;
                } else {
                    if (authoritative) {
                        ++target->uses;
                        target->last_actor = {entity.id()};
                    }
                    state.last_used = {focus.entity.id()};
                    ++state.use_count;
                    outcome = UseOutcome::Activated;
                }
            }
        } else if (saw_blocked) {
            outcome = UseOutcome::Blocked;
        } else if (saw_out_of_range) {
            outcome = UseOutcome::OutOfRange;
        }
        state.last_outcome = outcome;
        if (event) {
            event->actor = {entity.id()};
            event->target = {target_entity.valid() ? target_entity.id() : 0};
            event->outcome = outcome;
        }
    }
}

FirstPersonFixture make_first_person_fixture(ecs::World& world) {
    FirstPersonFixture fx{};
    fx.floor = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(fx.floor)->position = {0, -0.5f, 0};
    world.get<physics::Collider>(fx.floor)->size = {40, 1, 40};

    fx.platform = world.create<scene::Transform, physics::Collider, physics::RigidBody>();
    world.get<scene::Transform>(fx.platform)->position = {6, 0.25f, 0};
    world.get<physics::Collider>(fx.platform)->size = {4, 0.5f, 4};
    world.get<physics::RigidBody>(fx.platform)->motion = physics::MotionType::Kinematic;

    fx.wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(fx.wall)->position = {0, 1.5f, -0.8f};
    world.get<physics::Collider>(fx.wall)->size = {6, 3, 0.4f};

    fx.target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(fx.target)->position = {0, 1.5f, 2.0f};
    world.get<physics::Collider>(fx.target)->size = {0.6f, 0.6f, 0.6f};
    world.get<UseTarget>(fx.target)->range = 3.0f;

    fx.blocked_target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(fx.blocked_target)->position = {0, 1.5f, -2.0f};
    world.get<physics::Collider>(fx.blocked_target)->size = {0.6f, 0.6f, 0.6f};
    world.get<UseTarget>(fx.blocked_target)->range = 3.0f;

    fx.locked_target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(fx.locked_target)->position = {2.0f, 1.5f, 0};
    world.get<physics::Collider>(fx.locked_target)->size = {0.6f, 0.6f, 0.6f};
    auto* locked = world.get<UseTarget>(fx.locked_target);
    locked->range = 3.0f;
    locked->locked = true;

    fx.character = world.create<scene::Transform, CharacterMotor, physics::Collider, FirstPerson>();
    if (const auto* cmd_type = schema::find_type("CharacterCommand")) (void)world.add(fx.character, cmd_type->hash);
    if (const auto* fpi_type = schema::find_type("FirstPersonInput")) (void)world.add(fx.character, fpi_type->hash);
    world.get<CharacterMotor>(fx.character)->statics_only = false;
    auto* fp = world.get<FirstPerson>(fx.character);
    fp->view_distance = 0.0f;
    fp->follow_distance = 4.0f;
    fp->crossover_distance = 0.6f;
    return fx;
}

}  // namespace jage::character
