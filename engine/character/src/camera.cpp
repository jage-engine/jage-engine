#include "jage/character/camera.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/third_person.hpp"
#include "jage/character/top_down.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"

namespace jage::character {
namespace {

using schema::Vec3;
using schema::Vec3d;

constexpr double kRadians = 3.14159265358979323846 / 180.0;

scene::Mat4 matrix(const CameraContext& context, ecs::Entity entity) {
    return context.presented_matrix ? context.presented_matrix(context.user, entity)
                                    : scene::world_matrix(context.world, entity);
}

Vec3d position(const scene::Mat4& world) {
    return {static_cast<double>(world.m[12]), static_cast<double>(world.m[13]), static_cast<double>(world.m[14])};
}

Vec3 vector(Vec3d a, Vec3d b) {
    return {static_cast<float>(b.x - a.x), static_cast<float>(b.y - a.y), static_cast<float>(b.z - a.z)};
}

Vec3d shift(Vec3d p, Vec3 d, double distance) {
    return {p.x + static_cast<double>(d.x) * distance, p.y + static_cast<double>(d.y) * distance,
            p.z + static_cast<double>(d.z) * distance};
}

Vec3 direction(const renderer::ViewOverride& view) {
    return renderer::rotate(view.rotation, {0, 0, -1});
}

void aim_at(renderer::ViewOverride& view, Vec3d target) {
    const Vec3 delta = vector(view.position, target);
    if (scene::length(delta) < 1e-6f) return;
    Vec3 up{0, 1, 0};
    if (scene::length(scene::cross(delta, up)) < 1e-6f) up = {1, 0, 0};
    view.rotation = renderer::rotation_of(scene::Mat4::look_at({}, delta, up).inverse_rigid());
}

bool sweep(const CameraContext& context, Vec3d from, Vec3d to, ecs::Entity ignored, const CameraDeoccluder& settings,
           physics::Hit& hit, Vec3& unit) {
    if (!(settings.radius > 0) || !std::isfinite(settings.radius)) return false;
    const Vec3 span = vector(from, to);
    const float length = scene::length(span);
    if (!(length > 1e-4f) || !std::isfinite(length)) return false;
    unit = {span.x / length, span.y / length, span.z / length};
    physics::QueryShape sphere;
    sphere.kind = physics::QueryShapeKind::Sphere;
    sphere.size = {2 * settings.radius, 2 * settings.radius, 2 * settings.radius};
    physics::QueryFilter filter;
    filter.layers = settings.layers;
    filter.ignore = ignored;
    filter.ignore_below = physics::parts_of_target(context.world, ignored);
    filter.kinematics = settings.kinematics;
    filter.dynamics = false;
    return physics::sweep(context.world, sphere,
                          {static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)},
                          unit, length, hit, filter);
}

// moves `eye` to the target's side of what lies between; true when it had to, or when the aim itself touches a collider
bool deocclude(const CameraContext& context, const CameraSample& sample, const CameraDeoccluder& settings, Vec3d& eye) {
    physics::Hit hit;
    Vec3 unit{};
    if (!sweep(context, sample.aim, eye, sample.target, settings, hit, unit)) return false;
    const double skin = static_cast<double>(std::max(0.0f, settings.skin));
    if (hit.distance > 0) {
        eye = shift(sample.aim, unit, std::max(0.0, static_cast<double>(hit.distance) - skin));
        return true;
    }
    // the boom starts from the highest clear point between the target's origin and the aim
    if (!context.world.alive(sample.target)) {
        eye = sample.aim;
        return true;
    }
    Vec3d from = position(matrix(context, sample.target));
    physics::Hit rise;
    Vec3 up{};
    if (sweep(context, from, sample.aim, sample.target, settings, rise, up)) {
        if (!(rise.distance > 0)) {
            eye = sample.aim;
            return true;
        }
        from = shift(from, up, std::max(0.0, static_cast<double>(rise.distance) - skin));
    }
    if (sweep(context, from, eye, sample.target, settings, hit, unit))
        eye = shift(from, unit, std::max(0.0, static_cast<double>(hit.distance) - skin));
    return true;
}

void confine(const CameraContext& context, ecs::Entity camera, renderer::ViewOverride& view) {
    const auto* confiner = context.world.get_read<CameraConfiner>(camera);
    if (!confiner) return;
    const auto volume = ecs::Entity::from_id(confiner->volume.id);
    if (!context.world.alive(volume)) return;
    const auto* bounds = context.world.get_read<CameraBounds>(volume);
    if (!bounds) return;
    const auto world = matrix(context, volume);
    const auto local = world.inverse().transform_point({static_cast<float>(view.position.x),
                                                        static_cast<float>(view.position.y),
                                                        static_cast<float>(view.position.z)});
    const Vec3 inside{std::clamp(local.x, std::min(bounds->min.x, bounds->max.x), std::max(bounds->min.x, bounds->max.x)),
                      std::clamp(local.y, std::min(bounds->min.y, bounds->max.y), std::max(bounds->min.y, bounds->max.y)),
                      std::clamp(local.z, std::min(bounds->min.z, bounds->max.z), std::max(bounds->min.z, bounds->max.z))};
    const auto pinned = world.transform_point(inside);
    view.position = {static_cast<double>(pinned.x), static_cast<double>(pinned.y), static_cast<double>(pinned.z)};
}

// What a member shows: the sphere at its offset, else a figure from feet to head as two spheres, else the sphere at its origin.
// A figure's height is its motor's, in metres of the world whatever the scale, which a crouch and a crossing leave alone.
struct Framed {
    Vec3d at[2];
    double radius = 0;
    int count = 0;
};
Framed framed(const CameraContext& context, const CameraGroupMember& member, ecs::Entity entity) {
    const scene::Mat4 world = matrix(context, entity);
    const auto placed = [&](Vec3 local) {
        const Vec3 p = world.transform_point(local);
        return Vec3d{static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)};
    };
    Framed out;
    out.radius = std::max(0.0, static_cast<double>(member.radius));
    const bool set = member.offset.x != 0 || member.offset.y != 0 || member.offset.z != 0;
    const auto* motor = set ? nullptr : context.world.get_read<physics::CharacterMotor>(entity);
    const double up_x = static_cast<double>(world.m[4]), up_y = static_cast<double>(world.m[5]), up_z = static_cast<double>(world.m[6]);
    const double up = std::sqrt(up_x * up_x + up_y * up_y + up_z * up_z);
    if (motor != nullptr && motor->height > 0 && up > 1e-9) {
        out.radius = std::max(out.radius, static_cast<double>(motor->radius));
        const double height = static_cast<double>(motor->height), end = std::min(out.radius, height * 0.5);
        const Vec3d feet = position(world);
        const auto along = [&](double metres) { return Vec3d{feet.x + up_x / up * metres, feet.y + up_y / up * metres, feet.z + up_z / up * metres}; };
        out.at[0] = along(end);
        out.at[1] = along(height - end);
        out.count = 2;
    } else {
        out.at[0] = set ? placed(member.offset) : position(world);
        out.count = 1;
    }
    return out;
}

void frame_group(const CameraContext& context, ecs::Entity camera, CameraSample& sample, const CameraRig* rig) {
    const auto* group = context.world.get_read<CameraGroup>(camera);
    if (!group || group->members.empty() || !(context.aspect > 0)) return;
    Vec3d center{};
    std::size_t count = 0;
    for (const CameraGroupMember& member : group->members) {
        const auto entity = ecs::Entity::from_id(member.entity.id);
        if (!context.world.alive(entity)) continue;
        const Framed body = framed(context, member, entity);
        const double share = 1.0 / body.count;
        for (int k = 0; k < body.count; ++k) {
            center.x += body.at[k].x * share; center.y += body.at[k].y * share; center.z += body.at[k].z * share;
        }
        ++count;
    }
    if (!count) return;
    center.x /= static_cast<double>(count);
    center.y /= static_cast<double>(count);
    center.z /= static_cast<double>(count);
    const Vec3 forward = direction(sample.view);
    const Vec3 right = renderer::rotate(sample.view.rotation, {1, 0, 0});
    const Vec3 up = renderer::rotate(sample.view.rotation, {0, 1, 0});
    const double tan_half = core::detmath::tan(static_cast<double>(sample.view.fov) * kRadians * 0.5);
    const double inside = 1.0 - 2.0 * std::clamp(static_cast<double>(group->padding), 0.0, 0.45);
    if (!(tan_half > 0) || !(inside > 0)) return;
    double distance = rig ? static_cast<double>(std::max(0.0f, rig->distance)) : 0;
    for (const CameraGroupMember& member : group->members) {
        const auto entity = ecs::Entity::from_id(member.entity.id);
        if (!context.world.alive(entity)) continue;
        const Framed body = framed(context, member, entity);
        const double radius = body.radius;
        for (int k = 0; k < body.count; ++k) {
            const Vec3 span = vector(center, body.at[k]);
            const double depth = static_cast<double>(span.x) * static_cast<double>(forward.x) + static_cast<double>(span.y) * static_cast<double>(forward.y) + static_cast<double>(span.z) * static_cast<double>(forward.z);
            const double x = std::abs(static_cast<double>(span.x) * static_cast<double>(right.x) + static_cast<double>(span.y) * static_cast<double>(right.y) + static_cast<double>(span.z) * static_cast<double>(right.z));
            const double y = std::abs(static_cast<double>(span.x) * static_cast<double>(up.x) + static_cast<double>(span.y) * static_cast<double>(up.y) + static_cast<double>(span.z) * static_cast<double>(up.z));
            distance = std::max({distance, (x + radius) / (tan_half * static_cast<double>(context.aspect) * inside) - depth,
                                 (y + radius) / (tan_half * inside) - depth,
                                 static_cast<double>(sample.view.near_plane) + radius - depth});
        }
    }
    distance = std::clamp(distance, static_cast<double>(std::max(0.0f, group->min_distance)),
                          static_cast<double>(std::max(group->min_distance, group->max_distance)));
    sample.aim = center;
    sample.has_aim = true;
    sample.view.position = shift(center, forward, -distance);
    aim_at(sample.view, center);
}

float target_stance_scale(const ecs::World& world, ecs::Entity target) noexcept {
    if (world.has<FirstPerson>(target)) return first_person_stance_scale(world, target);
    return stance_scale(world, target);
}

Vec3d clamp_head(const CameraContext& context, ecs::Entity target, Vec3d origin, Vec3d pivot,
                 const CameraDeoccluder* deoccluder, bool& occluded) {
    if (!deoccluder) return pivot;
    const double span = pivot.y - origin.y;
    const double start_y = std::min(span, std::max(static_cast<double>(deoccluder->radius), 0.4));
    if (!(span > start_y + 1e-4)) return pivot;
    const Vec3d chest{origin.x, origin.y + start_y, origin.z};
    physics::Hit hit;
    Vec3 unit{};
    if (!sweep(context, chest, pivot, target, *deoccluder, hit, unit)) return pivot;
    occluded = true;
    const double skin = static_cast<double>(std::max(0.0f, deoccluder->skin));
    return shift(chest, unit, std::max(0.0, static_cast<double>(hit.distance) - skin));
}

}  // namespace

CameraComposer effective_composer(const CameraRig& rig) noexcept {
    if (rig.composer == CameraComposer::FirstPerson) return CameraComposer::FirstPerson;
    if (rig.composer == CameraComposer::Hybrid) {
        const float limit = std::isfinite(rig.crossover_distance) ? std::max(0.0f, rig.crossover_distance) : 0.0f;
        const float dist = std::isfinite(rig.distance) ? std::max(0.0f, rig.distance) : 0.0f;
        return dist <= limit ? CameraComposer::FirstPerson : CameraComposer::Orbit;
    }
    return rig.composer;
}

bool is_first_person(const CameraRig& rig) noexcept {
    return effective_composer(rig) == CameraComposer::FirstPerson;
}

void zoom_camera(CameraRig& rig, float wheel_steps) noexcept {
    if (!rig.zoom_enabled || !std::isfinite(wheel_steps) || wheel_steps == 0.0f) return;
    const float speed = std::isfinite(rig.zoom_speed) ? std::max(0.0f, rig.zoom_speed) : 0.0f;
    const float lo = std::isfinite(rig.min_distance) ? std::max(0.0f, rig.min_distance) : 0.0f;
    const float hi = std::isfinite(rig.max_distance) ? std::max(lo, rig.max_distance) : lo;
    const float current = std::isfinite(rig.distance) ? rig.distance : lo;
    rig.distance = std::clamp(current - wheel_steps * speed, lo, hi);
}

CameraSample sample_camera(const CameraContext& context, ecs::Entity camera, renderer::ViewOverride base) {
    JAGE_PROFILE_ZONE("camera.rig", "character");
    CameraSample sample;
    sample.view = base;
    if (const auto* flight = context.world.get_read<FreeCamera>(camera); flight && flight->enabled) {
        const auto p = flight->position;
        sample.view.position = {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)};
        confine(context, camera, sample.view);
        const double yaw = static_cast<double>(flight->yaw) * kRadians;
        const double pitch = static_cast<double>(std::clamp(flight->pitch, -89.0f, 89.0f)) * kRadians;
        const double horizontal = core::detmath::cos(pitch);
        const auto eye = sample.view.position;
        aim_at(sample.view, {eye.x + core::detmath::sin(yaw) * horizontal, eye.y + core::detmath::sin(pitch),
                             eye.z + core::detmath::cos(yaw) * horizontal});
        return sample;
    }
    const auto* rig = context.world.get_read<CameraRig>(camera);
    Vec3 fp_look_dir{0, 0, 1};
    if (rig) {
        const auto target = ecs::Entity::from_id(rig->target.id);
        if (context.world.alive(target)) {
            sample.target = target;
            const auto target_world = matrix(context, target);
            const Vec3d origin = position(target_world);
            const float scale = target_stance_scale(context.world, target);
            const bool is_hybrid_or_fp =
                rig->composer == CameraComposer::FirstPerson || rig->composer == CameraComposer::Hybrid;
            if (is_hybrid_or_fp) {
                CameraRig resolved = *rig;
                if (const auto* fp = context.world.get_read<FirstPerson>(target); fp && rig->follow_look) {
                    resolved.yaw = fp->yaw;
                    resolved.pitch = -fp->pitch;
                    resolved.eye_height = fp->eye_height;
                    if (rig->composer == CameraComposer::Hybrid) {
                        resolved.distance = fp->view_distance;
                        resolved.crossover_distance = fp->crossover_distance;
                    }
                }
                if (rig->follow_look && context.has_live_look) {
                    if (std::isfinite(context.live_yaw)) resolved.yaw = context.live_yaw;
                    if (std::isfinite(context.live_pitch)) resolved.pitch = -std::clamp(context.live_pitch, -89.0f, 89.0f);
                }
                const float base_eye = resolved.eye_height > 0 ? resolved.eye_height : resolved.look_height;
                const double eye_y = static_cast<double>(base_eye * scale);
                Vec3d pivot{origin.x, origin.y + eye_y, origin.z};
                const double heading = static_cast<double>(resolved.yaw) * kRadians;
                const double elevation = std::clamp(static_cast<double>(resolved.pitch) * kRadians,
                                                    -1.5533430342749532, 1.5533430342749532);
                const double look_pitch = -elevation;
                const double ch = core::detmath::cos(look_pitch);
                fp_look_dir = {static_cast<float>(core::detmath::sin(heading) * ch),
                               static_cast<float>(core::detmath::sin(look_pitch)),
                               static_cast<float>(core::detmath::cos(heading) * ch)};
                if (effective_composer(resolved) == CameraComposer::FirstPerson) {
                    sample.first_person = true;
                    const auto* deoccluder = context.world.get_read<CameraDeoccluder>(camera);
                    pivot = clamp_head(context, target, origin, pivot, deoccluder, sample.occluded);
                    sample.view.position = pivot;
                    sample.has_aim = false;
                    aim_at(sample.view, shift(pivot, fp_look_dir, 1.0));
                } else {
                    const double reach = std::max(0.0, static_cast<double>(resolved.distance));
                    sample.aim = pivot;
                    sample.has_aim = true;
                    sample.view.position = shift(pivot, fp_look_dir, -reach);
                    aim_at(sample.view, sample.aim);
                }
            } else if (rig->composer == CameraComposer::TopDown) {
                float td_yaw = rig->yaw;
                float td_pitch = rig->pitch > 0 ? rig->pitch : 55.0f;
                float td_dist = rig->distance > 0 ? rig->distance : 12.0f;
                if (const auto* td = context.world.get_read<TopDown>(target); td && rig->follow_look) {
                    td_yaw = td->camera_yaw;
                    td_pitch = td->camera_pitch;
                    td_dist = td->camera_distance;
                }
                const double heading = static_cast<double>(td_yaw) * kRadians;
                const double elevation = std::clamp(static_cast<double>(td_pitch) * kRadians,
                                                    0.2617993877991494, 1.5533430342749532);
                const double reach = std::max(1.0, static_cast<double>(td_dist));
                const double horizontal = reach * core::detmath::cos(elevation);
                const double vertical = reach * core::detmath::sin(elevation);
                sample.aim = {origin.x, origin.y + static_cast<double>(rig->look_height), origin.z};
                sample.has_aim = true;
                sample.view.position = {sample.aim.x - core::detmath::sin(heading) * horizontal,
                                        sample.aim.y + vertical,
                                        sample.aim.z - core::detmath::cos(heading) * horizontal};
                aim_at(sample.view, sample.aim);
            } else {
                sample.aim = {origin.x, origin.y + static_cast<double>(rig->look_height * scale), origin.z};
                sample.has_aim = true;
                if (rig->composer != CameraComposer::Fixed) {
                    const double heading = rig->composer == CameraComposer::Orbit
                        ? static_cast<double>(rig->yaw) * kRadians
                        : core::detmath::atan2(static_cast<double>(target_world.m[8]), static_cast<double>(target_world.m[10])) +
                              static_cast<double>(rig->yaw) * kRadians;
                    const double elevation = std::clamp(static_cast<double>(rig->pitch) * kRadians,
                                                        -1.3962634015954636, 1.4835298641951802);
                    const double reach = std::max(0.0, static_cast<double>(rig->distance));
                    const double horizontal = reach * core::detmath::cos(elevation);
                    const double lateral = rig->composer == CameraComposer::Shoulder ? static_cast<double>(rig->shoulder) : 0;
                    const double right_x = -core::detmath::cos(heading), right_z = core::detmath::sin(heading);
                    sample.view.position = {origin.x - core::detmath::sin(heading) * horizontal + right_x * lateral,
                                            origin.y + static_cast<double>(rig->height) + core::detmath::sin(elevation) * reach,
                                            origin.z - core::detmath::cos(heading) * horizontal + right_z * lateral};
                    sample.aim.x += right_x * lateral;
                    sample.aim.z += right_z * lateral;
                }
                aim_at(sample.view, sample.aim);
            }
        }
    }
    frame_group(context, camera, sample, rig);
    if (!sample.first_person && context.previous && context.previous->active) {
        const double weight = static_cast<double>(std::clamp(context.weight, 0.0f, 1.0f));
        sample.view.position.x = context.previous->position.x + (sample.view.position.x - context.previous->position.x) * weight;
        sample.view.position.y = context.previous->position.y + (sample.view.position.y - context.previous->position.y) * weight;
        sample.view.position.z = context.previous->position.z + (sample.view.position.z - context.previous->position.z) * weight;
    }
    confine(context, camera, sample.view);
    if (sample.has_aim) {
        if (const auto* deoccluder = context.world.get_read<CameraDeoccluder>(camera)) {
            Vec3d eye = sample.view.position;
            if (deocclude(context, sample, *deoccluder, eye)) {
                sample.occluded = true;
                sample.view.position = eye;
            }
        }
    }
    confine(context, camera, sample.view);
    if (sample.has_aim) aim_at(sample.view, sample.aim);
    else if (sample.first_person) aim_at(sample.view, shift(sample.view.position, fp_look_dir, 1.0));
    return sample;
}

bool camera_clear(const CameraContext& context, const CameraSample& sample, const CameraDeoccluder& deoccluder) {
    if (!sample.has_aim) return true;
    Vec3d eye = sample.view.position;
    return !deocclude(context, sample, deoccluder, eye);
}

void guard_camera_blend(const CameraContext& context, ecs::Entity camera, ecs::Entity fallback_camera,
                        renderer::ViewOverride& view) {
    if (!view.active || !context.world.alive(camera) || !context.world.alive(fallback_camera)) return;
    const CameraRig* rig_a = context.world.get_read<CameraRig>(camera);
    const CameraRig* rig_b = context.world.get_read<CameraRig>(fallback_camera);
    if (!rig_a || !rig_b || rig_a->target.id == 0 || rig_a->target.id != rig_b->target.id) return;
    const CameraDeoccluder* deoccluder = context.world.get_read<CameraDeoccluder>(camera);
    if (!deoccluder) deoccluder = context.world.get_read<CameraDeoccluder>(fallback_camera);
    if (!deoccluder) return;
    const auto target = ecs::Entity::from_id(rig_a->target.id);
    if (!context.world.alive(target)) return;
    const Vec3d origin = position(matrix(context, target));
    const float scale = target_stance_scale(context.world, target);
    const bool fp_like = rig_a->composer == CameraComposer::FirstPerson || rig_a->composer == CameraComposer::Hybrid;
    float base_h = fp_like ? (rig_a->eye_height > 0 ? rig_a->eye_height : rig_a->look_height) : rig_a->look_height;
    if (const auto* fp = context.world.get_read<FirstPerson>(target); fp && fp_like && rig_a->follow_look) base_h = fp->eye_height;
    bool occluded = false;
    const Vec3d pivot = clamp_head(context, target, origin,
                                   {origin.x, origin.y + static_cast<double>(base_h * scale), origin.z},
                                   deoccluder, occluded);
    CameraSample sample{};
    sample.target = target;
    sample.aim = pivot;
    sample.has_aim = true;
    Vec3d eye = view.position;
    if (deocclude(context, sample, *deoccluder, eye)) view.position = eye;
}


TopDownPick pick_top_down(ecs::World& world, const renderer::ViewOverride& view, float aspect,
                          schema::Vec2 viewport, float ground_y, ecs::Entity actor,
                          float max_distance, std::uint16_t layers) {
    TopDownPick out{};
    if (!view.active || !(aspect > 0) || !(max_distance > 0) || !std::isfinite(max_distance)) return out;
    renderer::ExtractedCamera extracted{};
    renderer::apply_view(extracted, view);
    const renderer::Ray ray = renderer::viewport_point_to_ray(extracted.camera, extracted.world, aspect, viewport);

    physics::QueryFilter filter;
    filter.layers = layers;
    filter.ignore = actor.valid() ? physics::body_of(world, actor) : ecs::Entity{};
    filter.ignore_below = physics::parts_of(world, actor);
    filter.statics = true;
    filter.kinematics = true;
    filter.dynamics = true;
    filter.triggers = false;

    physics::Hit hit;
    if (physics::raycast(world, ray.origin, ray.direction, max_distance, hit, filter)) {
        out.ground_point = hit.point;
        out.world_point = scene::to_world(world, out.ground_point);
        out.has_ground = true;
        for (const ecs::Entity cand : {hit.entity, hit.body}) {
            if (!cand.valid() || cand == actor || !world.alive(cand) || !world.enabled(cand)) continue;
            if (const auto* target = world.get_read<UseTarget>(cand); target && target->enabled) {
                out.target = cand;
                return out;
            }
        }
        return out;
    }
    if (std::fabs(ray.direction.y) > 1e-5f) {
        const float t = (ground_y - ray.origin.y) / ray.direction.y;
        if (t >= 0.0f && t <= max_distance) {
            out.ground_point = ray.at(t);
            out.world_point = scene::to_world(world, out.ground_point);
            out.has_ground = true;
        }
    }
    return out;
}

}  // namespace jage::character
