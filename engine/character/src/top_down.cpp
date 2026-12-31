#include "jage/character/top_down.hpp"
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
using jage::character::TopDown;
using jage::character::UseOutcome;
using jage::character::UseTarget;

template <> struct jage::schema::EnumTraits<AirPhase> {
    static constexpr std::string_view name = "AirPhase";
    static inline const ::jage::schema::EnumEntry entries[] = {{"Ground", 0}, {"Jump", 1}, {"Fall", 2}, {"Land", 3}};
};

template <> struct jage::schema::EnumTraits<UseOutcome> {
    static constexpr std::string_view name = "UseOutcome";
    static inline const ::jage::schema::EnumEntry entries[] = {
        {"None", 0}, {"Activated", 1}, {"Locked", 2}, {"Blocked", 3}, {"OutOfRange", 4}};
};

JAGE_COMPONENT_IMPL(TopDown, 1) {
    b.doc("top-down character controller on CharacterMotor with ground-relative input and target use (manual 35)");
    JAGE_FIELD(camera_yaw).predicted().owner_only().period(360).doc("active overhead camera azimuth in degrees");
    JAGE_FIELD(camera_pitch).range(15, 89).doc("overhead camera pitch above horizontal in degrees");
    JAGE_FIELD(camera_distance).predicted().owner_only().min(1).doc("active overhead camera distance in metres");
    JAGE_FIELD(min_distance).min(1).doc("minimum overhead zoom distance in metres");
    JAGE_FIELD(max_distance).min(1).doc("maximum overhead zoom distance in metres");
    JAGE_FIELD(zoom_speed).min(0).doc("metres of camera distance changed per wheel step");
    JAGE_FIELD(arrival_radius).min(0.02).doc("distance in metres at which click-to-move stops");
    JAGE_FIELD(use_range).min(0).doc("maximum interaction distance in metres, zero disables use");
    JAGE_FIELD(use_layers).doc("physics collider layers tested for interaction line of sight");
    JAGE_FIELD(approach_on_use).doc("walk into range of a selected target before activating it");
    JAGE_FIELD(has_destination).read_only().predicted().owner_only().doc("true while steering towards destination");
    JAGE_FIELD(destination).read_only().predicted().owner_only().doc("active click-to-move goal in the world's coordinates (as WorldPosition.ecef)");
    JAGE_FIELD(pending_use).read_only().predicted().owner_only().doc("target queued for activation upon arrival");
    JAGE_FIELD(gait).read_only().predicted().doc("0 idle, 1 walk, 2 run, 3 sprint");
    JAGE_FIELD(air).read_only().predicted().doc("ground, rising, falling or first tick after landing");
    JAGE_FIELD(landings).read_only().predicted().doc("landings counted modulo 256");
    JAGE_FIELD(velocity).read_only().predicted().doc("resolved world motion in metres per second excluding support travel");
    JAGE_FIELD(stall_time).read_only().predicted().owner_only().min(0).doc("seconds click-to-move made negligible progress");
    JAGE_FIELD(carrier).read_only().predicted().owner_only().doc("ground carrier entity tracked for click-to-move goal carry");
    JAGE_FIELD(carrier_pos).read_only().predicted().owner_only().doc("last observed position of carrier in the world's coordinates");
    JAGE_FIELD(focus_target).read_only().predicted().owner_only().doc("selected or nearest unobstructed UseTarget within range");
    JAGE_FIELD(focus_distance).read_only().predicted().owner_only().doc("distance in metres to focus_target");
    JAGE_FIELD(last_used).read_only().predicted().doc("most recent UseTarget activated by this character");
    JAGE_FIELD(last_outcome).read_only().predicted().doc("outcome of the latest interaction attempt");
    JAGE_FIELD(use_count).read_only().predicted().doc("successful target activations by this character");
}

namespace jage::character {
namespace {

using physics::CharacterMotor;
using physics::Collider;
using physics::Hit;
using physics::QueryFilter;
using schema::Vec3;
using schema::Vec3d;

constexpr float kDegrees = 57.29577951308232f;
constexpr float kRadians = 0.017453292519943295f;
constexpr float kMaxStallSeconds = 0.25f;

float finite_or(float v, float fallback) noexcept { return std::isfinite(v) ? v : fallback; }

bool finite_vec(const Vec3d& v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

float wrap_degrees(float deg) noexcept {
    if (!std::isfinite(deg)) return 0.0f;
    float r = std::fmod(deg, 360.0f);
    if (r < 0.0f) r += 360.0f;
    return r;
}

void fit_capsule_collider(ecs::World& world, ecs::Entity entity, const CharacterMotor& motor) {
    const auto* c = world.get_read<Collider>(entity);
    if (!c) return;
    const float diameter = 2 * motor.radius;
    const float height = motor.height;
    if (c->shape == physics::ShapeKind::Capsule && c->size.x == diameter && c->size.y == height && c->size.z == diameter &&
        c->center.x == 0 && c->center.y == height * 0.5f && c->center.z == 0 && c->rotation.x == 0 && c->rotation.y == 0 &&
        c->rotation.z == 0 && c->rotation.w == 1) return;
    auto& out = *world.get<Collider>(entity);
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
    const auto fx = make_top_down_fixture(w);
    physics::sync(w);
    auto& tr = *w.get<scene::Transform>(fx.character);
    auto& motor = *w.get<CharacterMotor>(fx.character);
    auto& td = *w.get<TopDown>(fx.character);
    TopDownControl in{};
    in.use = true;
    in.selected_target = {fx.target.id()};
    in.target_requested = true;
    CharacterUse ev{};
    step_top_down(w, fx.character, tr, motor, td, &in, {}, 1.0f / 60.0f, &ev);
    const auto* target = w.get_read<UseTarget>(fx.target);
    const bool ok = motor.grounded && td.use_count == 1 && td.last_used.id == fx.target.id() &&
                    ev.outcome == UseOutcome::Activated && target && target->uses == 1;
    physics::release(w);
    return ok;
}
JAGE_TEST_SCENE_PROBE("top-down", "character", &probe);

}  // namespace

UseHit find_top_down_target(ecs::World& world, ecs::Entity actor, schema::Vec3 origin, float range,
                            std::uint16_t layers, ecs::Entity preferred, bool* saw_blocked,
                            bool* saw_out_of_range, ecs::Query* target_query) {
    if (saw_blocked) *saw_blocked = false;
    if (saw_out_of_range) *saw_out_of_range = false;
    if (!(range > 0) || !std::isfinite(range)) return {};

    QueryFilter filter;
    filter.layers = layers;
    filter.ignore = actor.valid() ? physics::body_of(world, actor) : ecs::Entity{};
    filter.ignore_below = physics::parts_of(world, actor);
    filter.statics = true;
    filter.kinematics = true;
    filter.dynamics = true;
    filter.triggers = false;

    const auto check_one = [&](ecs::Entity e, const UseTarget& t, float& out_dist) -> bool {
        if (!t.enabled || e == actor) return false;
        const float limit = std::min(range, std::max(0.0f, finite_or(t.range, 0.0f)));
        if (!(limit > 0)) return false;
        const Vec3 focus = scene::world_matrix(world, e).transform_point(t.offset);
        const Vec3 delta{focus.x - origin.x, focus.y - origin.y, focus.z - origin.z};
        const float dist = scene::length(delta);
        if (dist > limit) {
            if (saw_out_of_range) *saw_out_of_range = true;
            return false;
        }
        if (t.line_of_sight && dist > 1e-4f) {
            const Vec3 to{delta.x / dist, delta.y / dist, delta.z / dist};
            Hit los;
            if (physics::raycast(world, origin, to, dist, los, filter) &&
                !entity_matches_target(world, los.entity, e) &&
                !entity_matches_target(world, los.body, e)) {
                if (saw_blocked) *saw_blocked = true;
                return false;
            }
        }
        out_dist = dist;
        return true;
    };

    if (preferred.valid()) {
        if (!world.alive(preferred) || !world.enabled(preferred)) return {};
        const auto* t = world.get_read<UseTarget>(preferred);
        if (!t) return {};
        float dist = 0.0f;
        if (check_one(preferred, *t, dist)) return {preferred, dist};
        return {};
    }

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
            float dist = 0.0f;
            if (!check_one(e, rows[i], dist)) continue;
            if (!found || dist < best.distance || (dist == best.distance && e.id() < best.entity.id())) {
                best = {e, dist};
                found = true;
            }
        }
    });
    return best;
}

void step_top_down(ecs::World& world, ecs::Entity entity, scene::Transform& transform,
                   physics::CharacterMotor& motor, TopDown& state, const TopDownControl* td_input,
                   physics::MotorInput input, float dt, CharacterUse* event, bool authoritative,
                   ecs::Query* target_query) {
    JAGE_PROFILE_ZONE("character.top_down", "character");
    if (!(dt > 0 && dt <= 0.25f && motor.height >= 2 * motor.radius && motor.radius > 0)) return;
    const bool grounded_before = motor.grounded;

    // Carry click-to-move destination with a moving ground support.
    Vec3 carrier_delta{};
    if (motor.ground.id != 0 && state.carrier.id == motor.ground.id) {
        const physics::BodyStateWorld g = physics::body_state_world(world, ecs::Entity::from_id(motor.ground.id));
        if (g.exists && finite_vec(g.position) && finite_vec(state.carrier_pos)) {
            const Vec3d moved{g.position.x - state.carrier_pos.x, g.position.y - state.carrier_pos.y, g.position.z - state.carrier_pos.z};
            carrier_delta = scene::to_local_direction(world, moved);
            if (state.has_destination) {
                state.destination.x += moved.x;
                state.destination.y += moved.y;
                state.destination.z += moved.z;
            }
        }
    }

    const float min_d = std::max(1.0f, finite_or(state.min_distance, 4.0f));
    const float max_d = std::max(min_d, finite_or(state.max_distance, 24.0f));
    const float arrive = std::max(0.02f, finite_or(state.arrival_radius, 0.15f));
    state.camera_pitch = std::clamp(finite_or(state.camera_pitch, 55.0f), 15.0f, 89.0f);
    state.camera_distance = std::clamp(finite_or(state.camera_distance, 12.0f), min_d, max_d);

    const TopDownControl td_in = td_input ? *td_input : TopDownControl{};
    if (td_input) {
        state.camera_yaw = wrap_degrees(finite_or(td_in.camera_yaw, state.camera_yaw));
        if (std::isfinite(td_in.camera_distance) && td_in.camera_distance >= 0.0f) {
            state.camera_distance = std::clamp(td_in.camera_distance, min_d, max_d);
        }
    } else {
        state.camera_yaw = wrap_degrees(finite_or(input.yaw, state.camera_yaw));
    }

    const bool stick_active =
        (std::isfinite(input.x) && std::abs(input.x) > 1e-4f) ||
        (std::isfinite(input.y) && std::abs(input.y) > 1e-4f);
    if (td_in.cancel || stick_active) {
        state.has_destination = false;
        state.pending_use = {};
        state.stall_time = 0.0;
    }

    if (td_in.move_to && finite_vec(td_in.target_point)) {
        state.has_destination = true;
        state.destination = td_in.target_point;
        state.pending_use = {};
        state.stall_time = 0.0;
    }

    const ecs::Entity preferred = td_in.selected_target.id != 0 ? ecs::Entity::from_id(td_in.selected_target.id) : ecs::Entity{};
    if (td_in.use && state.approach_on_use && preferred.valid() && world.alive(preferred) && world.enabled(preferred)) {
        if (const auto* t = world.get_read<UseTarget>(preferred); t && t->enabled) {
            const Vec3 chest{transform.position.x, transform.position.y + motor.height * 0.5f, transform.position.z};
            const Vec3 focus = scene::world_matrix(world, preferred).transform_point(t->offset);
            const float dist = scene::length({focus.x - chest.x, focus.y - chest.y, focus.z - chest.z});
            const float limit = std::min(std::max(0.0f, finite_or(state.use_range, 0.0f)),
                                         std::max(0.0f, finite_or(t->range, 0.0f)));
            if (dist > limit) {
                state.pending_use = {preferred.id()};
                state.has_destination = true;
                state.destination = scene::to_world(world, focus);
                state.stall_time = 0.0;
            }
        }
    }

    const Paced paced(world, entity, motor, input);
    input.jump = input.jump && paced.can(animation::MoveAbility::Jump);
    // Build ground-relative MotorInput with braking-envelope stick scaling for zero overshoot.
    if (stick_active) {
        input.yaw = state.camera_yaw;
    } else if (state.has_destination) {
        const Vec3 goal = scene::to_local(world, state.destination);
        const float dx = goal.x - transform.position.x;
        const float dz = goal.z - transform.position.z;
        const float planar_dist = core::detmath::hypotf(dx, dz);
        float stop_dist = arrive;
        if (state.pending_use.id != 0) {
            const ecs::Entity pend = ecs::Entity::from_id(state.pending_use.id);
            if (world.alive(pend) && world.has<UseTarget>(pend)) {
                const auto* t = world.get_read<UseTarget>(pend);
                const float limit = std::min(std::max(0.0f, finite_or(state.use_range, 0.0f)),
                                             std::max(0.0f, finite_or(t->range, 0.0f)));
                stop_dist = std::max(arrive, limit * 0.85f);
            }
        }
        if (planar_dist <= stop_dist) {
            state.has_destination = false;
            state.stall_time = 0.0;
            input.x = 0.0f;
            input.y = 0.0f;
            input.yaw = state.camera_yaw;
        } else {
            if (input.gait == physics::Gait::Idle) input.gait = physics::Gait::Run;
            const float gait_speed =
                (input.gait == physics::Gait::Walk ? motor.walk_speed :
                 input.gait == physics::Gait::Sprint ? motor.sprint_speed : motor.run_speed) *
                std::max(0.0f, 1.0f + finite_or(input.speed_bonus, 0.0f));
            const float decel = std::max(0.1f, finite_or(motor.braking > 0 ? motor.braking : motor.acceleration, 16.0f));
            const float brake_margin = std::max(0.0f, stop_dist - 0.12f);
            const float remain = std::max(0.0f, planar_dist - brake_margin);
            const float v_safe = std::max(
                0.0f,
                std::sqrt(2.0f * decel * remain + decel * decel * dt * dt) - decel * dt);
            input.x = 0.0f;
            input.y = gait_speed > 1e-4f ? std::clamp(v_safe / gait_speed, 0.0f, 1.0f) : 0.0f;
            input.yaw = core::detmath::atan2f(dx, dz) * kDegrees;
        }
    } else {
        input.yaw = state.camera_yaw;
    }

    const Vec3 before_pos = transform.position;
    (void)physics::motor_step(world, entity, transform, motor, input, dt);
    fit_capsule_collider(world, entity, motor);

    if (motor.ground.id != 0) {
        const physics::BodyStateWorld g = physics::body_state_world(world, ecs::Entity::from_id(motor.ground.id));
        if (g.exists && finite_vec(g.position)) {
            state.carrier = motor.ground;
            state.carrier_pos = g.position;
        }
    } else {
        state.carrier = {};
        state.carrier_pos = {};
    }

    if (state.has_destination) {
        const float rel_dx = (transform.position.x - before_pos.x) - carrier_delta.x;
        const float rel_dz = (transform.position.z - before_pos.z) - carrier_delta.z;
        const float moved = core::detmath::hypotf(rel_dx, rel_dz);
        if (moved < 0.2f * dt) {
            state.stall_time += static_cast<double>(dt);
            if (state.stall_time >= static_cast<double>(kMaxStallSeconds)) {
                state.has_destination = false;
                state.stall_time = 0.0;
            }
        } else {
            state.stall_time = 0.0;
        }
    }

    state.air = motor.grounded ? (grounded_before ? AirPhase::Ground : AirPhase::Land)
                               : (motor.vertical_velocity > 0 ? AirPhase::Jump : AirPhase::Fall);
    if (state.air == AirPhase::Land) state.landings = static_cast<std::uint8_t>(state.landings + 1);
    state.velocity = motor.velocity;
    state.gait = motor.velocity.x * motor.velocity.x + motor.velocity.z * motor.velocity.z > 0.001f
                     ? static_cast<std::uint8_t>(input.gait)
                     : 0;

    // Evaluate target focus and execute either immediate use or completed approach use.
    const Vec3 chest{transform.position.x, transform.position.y + motor.height * 0.5f, transform.position.z};
    ecs::Entity query_preferred = preferred;
    bool explicit_missing = td_in.use && td_in.target_requested && !preferred.valid();
    bool trigger_use = td_in.use && state.pending_use.id == 0;
    if (state.pending_use.id != 0) {
        const ecs::Entity pend = ecs::Entity::from_id(state.pending_use.id);
        if (!world.alive(pend) || !world.enabled(pend)) {
            state.pending_use = {};
        } else if (!state.has_destination) {
            query_preferred = pend;
            explicit_missing = false;
            trigger_use = true;
            state.pending_use = {};
        }
    }

    bool saw_blocked = false;
    bool saw_out_of_range = false;
    const UseHit focus = explicit_missing
                             ? UseHit{}
                             : find_top_down_target(world, entity, chest, state.use_range, state.use_layers,
                                                    query_preferred, &saw_blocked, &saw_out_of_range, target_query);
    state.focus_target = {focus.entity.valid() ? focus.entity.id() : 0};
    state.focus_distance = focus.entity.valid() ? focus.distance : 0.0f;

    if (trigger_use) {
        UseOutcome outcome = UseOutcome::None;
        ecs::Entity target_entity = query_preferred;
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
                    const Vec3 focus_pt = scene::world_matrix(world, focus.entity).transform_point(target->offset);
                    const float dx = focus_pt.x - transform.position.x;
                    const float dz = focus_pt.z - transform.position.z;
                    if (core::detmath::hypotf(dx, dz) > 1e-4f) {
                        motor.yaw = core::detmath::atan2f(dx, dz) * kDegrees;
                        transform.rotation = animation::qaxis_angle({0, 1, 0}, motor.yaw * kRadians);
                        (void)scene::follow_transform(world, entity);
                    }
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

TopDownFixture make_top_down_fixture(ecs::World& world) {
    TopDownFixture fx{};
    fx.floor = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(fx.floor)->position = {0, -0.5f, 0};
    world.get<physics::Collider>(fx.floor)->size = {40, 1, 40};

    fx.platform = world.create<scene::Transform, physics::Collider, physics::RigidBody>();
    world.get<scene::Transform>(fx.platform)->position = {6, 0.25f, 0};
    world.get<physics::Collider>(fx.platform)->size = {4, 0.5f, 4};
    world.get<physics::RigidBody>(fx.platform)->motion = physics::MotionType::Kinematic;

    fx.wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(fx.wall)->position = {0, 0.9f, -1.0f};
    world.get<physics::Collider>(fx.wall)->size = {4, 1.8f, 0.4f};

    fx.obstacle = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(fx.obstacle)->position = {2.0f, 1.0f, 0.0f};
    world.get<physics::Collider>(fx.obstacle)->size = {1.2f, 2.0f, 1.2f};

    fx.target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(fx.target)->position = {0, 0.8f, 2.0f};
    world.get<physics::Collider>(fx.target)->size = {0.8f, 1.6f, 0.8f};
    world.get<UseTarget>(fx.target)->range = 3.5f;

    fx.blocked_target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(fx.blocked_target)->position = {0, 0.8f, -2.0f};
    world.get<physics::Collider>(fx.blocked_target)->size = {0.8f, 1.6f, 0.8f};
    world.get<UseTarget>(fx.blocked_target)->range = 4.0f;

    fx.locked_target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(fx.locked_target)->position = {-2.0f, 0.8f, 0};
    world.get<physics::Collider>(fx.locked_target)->size = {0.8f, 1.6f, 0.8f};
    auto* locked = world.get<UseTarget>(fx.locked_target);
    locked->range = 3.5f;
    locked->locked = true;

    fx.character = world.create<scene::Transform, CharacterMotor, physics::Collider, TopDown>();
    if (const auto* cmd_type = schema::find_type("CharacterCommand")) (void)world.add(fx.character, cmd_type->hash);
    if (const auto* tdi_type = schema::find_type("TopDownInput")) (void)world.add(fx.character, tdi_type->hash);
    world.get<CharacterMotor>(fx.character)->statics_only = false;
    auto* td = world.get<TopDown>(fx.character);
    td->use_range = 3.5f;
    return fx;
}

}  // namespace jage::character
