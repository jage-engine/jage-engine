#include "playback.hpp"

#include <algorithm>
#include <cmath>

#include "jage/character/camera.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/probes.hpp"
#include "jage/renderer/extract.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer::detail {
namespace {
using View = renderer::ViewOverride;
using schema::Vec3;
using schema::Vec3d;
using scene::Mat4;

Vec3d point(const Mat4& world, Vec3d local) {
    const auto at = [&](unsigned i) { return static_cast<double>(world.m[i]); };
    return {at(0) * local.x + at(4) * local.y + at(8) * local.z + at(12),
            at(1) * local.x + at(5) * local.y + at(9) * local.z + at(13),
            at(2) * local.x + at(6) * local.y + at(10) * local.z + at(14)};
}

Vec3d offset(Vec3d p, Vec3d d, double weight) {
    return {p.x + weight * d.x, p.y + weight * d.y, p.z + weight * d.z};
}

void dolly(World& world, const Stage& stage, const CameraDolly& settings, View& view) {
    const auto entity = Entity::from_id(settings.spline.id);
    if (!world.alive(entity)) return;
    const auto* curve = spline::curve_of(world, entity);
    const auto* table = spline::frames_of(world, entity);
    if (!curve || !table || curve->empty()) return;
    const auto frame = spline::frame_at(*curve, *table, settings.distance);
    const auto base = stage.world_matrix(entity);
    auto local = offset(frame.position, frame.binormal, static_cast<double>(settings.offset.x));
    local = offset(local, frame.normal, static_cast<double>(settings.offset.y));
    local = offset(local, frame.tangent, static_cast<double>(settings.offset.z));
    view.position = point(base, local);
    if (settings.orient == DollyOrientation::None) return;
    const auto q = settings.orient == DollyOrientation::Tangent ? spline::tangent_quat(frame.tangent) : spline::frame_quat(frame);
    const auto rotation = renderer::rotation_of(base);
    if (rotation.x == 0 && rotation.y == 0 && rotation.z == 0 && rotation.w == 1) view.rotation = q;
    else view.rotation = renderer::rotation_of(Mat4::rotation(rotation) * Mat4::rotation(q));
}

void look(const World& world, const Stage& stage, const CameraLookAt& aim, View& view) {
    auto target = aim.point;
    const auto entity = Entity::from_id(aim.target.id);
    if (world.alive(entity)) target = point(stage.world_matrix(entity), {});
    const Vec3 direction{static_cast<float>(target.x - view.position.x) + aim.offset.x,
                         static_cast<float>(target.y - view.position.y) + aim.offset.y,
                         static_cast<float>(target.z - view.position.z) + aim.offset.z};
    if (scene::length(direction) < 1e-7f) return;
    auto up = aim.up;
    if (scene::length(scene::cross(direction, up)) < 1e-7f)
        up = std::abs(direction.y) > std::abs(direction.x) ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    view.rotation = renderer::rotation_of(Mat4::look_at({}, direction, up).inverse_rigid());
}

float noise(std::uint32_t seed, std::uint32_t lane, double seconds, float frequency) {
    const double x = seconds * static_cast<double>(frequency);
    if (!(x >= 0 && x < 18446744073709551616.0)) return 0;
    const auto sample = [seed, lane](std::uint64_t at) {
        auto word = seed ^ (lane * 0x9e3779b9u) ^ static_cast<std::uint32_t>(at) ^ static_cast<std::uint32_t>(at >> 32);
        word = (word ^ (word >> 16)) * 0x7feb352du;
        word = (word ^ (word >> 15)) * 0x846ca68bu;
        return static_cast<float>((word ^ (word >> 16)) >> 8) * (1.0f / 8388608.0f) - 1;
    };
    const auto index = static_cast<std::uint64_t>(x);
    const float t = static_cast<float>(x - static_cast<double>(index));
    const auto a = sample(index);
    return a + (sample(index + 1) - a) * (t * t * (3 - 2 * t));
}

void shake(const CameraNoise& source, Time time, View& view) {
    const auto sample = [&](std::uint32_t lane, Vec3 amplitude, Vec3 frequency) {
        const double seconds = static_cast<double>(time) / 1e9;
        return Vec3{amplitude.x * noise(source.seed, lane, seconds, frequency.x),
                    amplitude.y * noise(source.seed, lane + 1, seconds, frequency.y),
                    amplitude.z * noise(source.seed, lane + 2, seconds, frequency.z)};
    };
    const auto shift = renderer::rotate(view.rotation, sample(1, source.position_amplitude, source.position_frequency));
    view.position.x += static_cast<double>(shift.x);
    view.position.y += static_cast<double>(shift.y);
    view.position.z += static_cast<double>(shift.z);
    const auto angle = sample(4, source.rotation_amplitude, source.rotation_frequency);
    if (angle.x != 0 || angle.y != 0 || angle.z != 0) {
        const auto turn = renderer::quat_from_euler_degrees(angle.x, angle.y, angle.z);
        view.rotation = renderer::rotation_of(Mat4::rotation(view.rotation) * Mat4::rotation(turn));
    }
}

float progress(Time at, Time duration, tween::Ease ease = tween::Ease::Linear) {
    if (duration <= 0 || at >= duration) return 1;
    if (at <= 0) return 0;
    return std::clamp(static_cast<float>(tween::evaluate(ease, static_cast<double>(at) / static_cast<double>(duration))), 0.0f, 1.0f);
}

// The curve in metres between two distances; from or to a key of 0, which is the volume's, the other key's distance by its share.
void keyed_focus(const tween::KeyTrack& track, Time at, View& view) {
    view.focus_distance = static_cast<float>(tween::sample(track, at).v[0]);
    const auto keys = track.keys();
    const auto right = std::upper_bound(keys.begin(), keys.end(), at, [](Time time, const tween::TrackKey& key) { return time < key.time_ns; });
    if (right == keys.begin() || right == keys.end()) return;
    const auto& from = *(right - 1);
    const double before = from.value.v[0], after = right->value.v[0];
    if (from.step || (before > 0) == (after > 0)) return;
    const float share = progress(at - from.time_ns, right->time_ns - from.time_ns, from.ease);
    view.focus_distance = static_cast<float>(before > 0 ? before : after);
    view.focus_weight = before > 0 ? 1 - share : share;
}

View sample_view(World& world, const Stage& stage, Entity entity, Time time, const Shot* shot, float aspect,
                 bool* occluded = nullptr, View* raw = nullptr, const View* previous = nullptr,
                 float weight = 1) {
    const auto* lens = world.get_read<VirtualCamera>(entity);
    if (!lens) return {};
    View view;
    const auto matrix = stage.world_matrix(entity);
    view.position = point(matrix, {});
    view.rotation = renderer::rotation_of(matrix);
    if (const auto* rail = world.get_read<CameraDolly>(entity)) dolly(world, stage, *rail, view);
    if (const auto* target = world.get_read<CameraLookAt>(entity)) look(world, stage, *target, view);
    view.fov = lens->fov;
    view.near_plane = lens->near_plane;
    view.far_plane = lens->far_plane;
    view.focus_distance = lens->focus_distance;
    view.roll = lens->roll;
    if (shot) {
        const auto at = time - shot->begin + shot->offset;
        if (!shot->fov.keys().empty()) view.fov = static_cast<float>(tween::sample(shot->fov, at).v[0]);
        if (!shot->focus.keys().empty()) keyed_focus(shot->focus, at, view);
        if (!shot->roll.keys().empty()) view.roll = static_cast<float>(tween::sample(shot->roll, at).v[0]);
    }
    view.active = view.fov > 0 && view.fov < 180 && view.near_plane > 0 && view.far_plane > view.near_plane;
    if (view.active) {
        character::CameraContext context{world, [](const void* user, Entity target) {
            return static_cast<const Stage*>(user)->world_matrix(target);
        }, &stage, aspect, previous, weight};
        const auto sample = character::sample_camera(context, entity, view);
        if (occluded) {
            *occluded = sample.occluded;
            if (!*occluded && !world.has<character::CameraDeoccluder>(entity)) {
                const auto* state = world.get_read<character::CameraState>(entity);
                if (state && state->clear_shot) {
                    character::CameraDeoccluder ray;
                    ray.radius = 0.05f;
                    *occluded = !character::camera_clear(context, sample, ray);
                }
            }
        }
        view = sample.view;
    }
    if (raw) *raw = view;
    if (const auto* jitter = world.get_read<CameraNoise>(entity)) shake(*jitter, time, view);
    return view;
}

View mix(View a, View b, float weight) {
    if (weight <= 0) return a;
    if (weight >= 1) return b;
    const auto lerp = [weight](auto x, auto y) { return x + (y - x) * static_cast<decltype(x)>(weight); };
    View v;
    v.position = {lerp(a.position.x, b.position.x), lerp(a.position.y, b.position.y), lerp(a.position.z, b.position.z)};
    v.rotation = tween::blend_rotation(a.rotation, b.rotation, weight);
    v.fov = lerp(a.fov, b.fov);
    v.near_plane = lerp(a.near_plane, b.near_plane);
    v.far_plane = lerp(a.far_plane, b.far_plane);
    // over 1 / focus, with which the blur grows; what a camera leaves to the volume is the weight that is missing
    const auto weight_of = [](const View& x) { return x.focus_distance > 0 ? x.focus_weight : 0.0f; };
    const auto weighted = [](const View& x) { return x.focus_distance > 0 ? x.focus_weight / x.focus_distance : 0.0f; };
    if (const float share = lerp(weight_of(a), weight_of(b)); share > 0) {
        v.focus_distance = share / lerp(weighted(a), weighted(b));
        v.focus_weight = share;
    }
    v.roll = lerp(a.roll, b.roll);
    v.active = true;
    return v;
}

View from_game(const Stage& stage, const renderer::ExtractedCamera& camera) {
    View v;
    const auto world = camera.entity ? stage.world_matrix(Entity::from_id(camera.entity)) : camera.world;
    v.position = point(world, {});
    v.rotation = renderer::rotation_of(world);
    v.fov = camera.camera.fov;
    v.near_plane = camera.camera.near_plane;
    v.far_plane = camera.camera.far_plane;
    return v;
}

}  // namespace

Brain::Brain(World& world) : cameras(world, [] {
    ecs::QueryDesc desc;
    desc.all.push_back(ecs::type_id<VirtualCamera>());
    return desc;
}()) {}

renderer::ViewOverride Brain::view(World& world, const Stage& stage, const renderer::ExtractedCamera& gameplay,
                                   float aspect, bool frame, std::span<const std::shared_ptr<Playback>> plays, bool consume) {
    auto& output = outputs[frame ? 0 : gameplay.entity];
    const Playback* owner = nullptr;
    float letterbox_aspect = 0, bars = 0;
    for (const auto& play : plays) {
        if (!play->started) continue;
        const auto& shots = play->shots;
        if (!shots.clips.empty()) {
            const bool blending = shots.skipped && shots.since_skip < shots.skip_blend;
            const bool held = !shots.skipped && shots.clips.back().hold;
            if (play->state != State::Finished || blending || held) owner = play.get();
        }
        if (frame && play->state != State::Finished && shots.aspect > 0) {
            letterbox_aspect = shots.aspect;
            bars = std::min(progress(play->position, shots.fade_in), progress(play->duration - play->position, shots.fade_out));
        }
    }
    View result;
    Entity selected{};
    Time begin = -1;
    bool smooth = false, release = false;
    if (owner && frame) {
        const auto& shots = owner->shots;
        const Time time = shots.skipped ? shots.skipped_ns : owner->position;
        const Shot* first = nullptr;
        const Shot* second = nullptr;
        for (const auto& shot : shots.clips) {
            if (shot.begin > time) break;
            const bool hold = shot.hold || owner->state == State::Held;
            if (time >= shot.end && !(hold && shot.end == owner->duration)) continue;
            if (!world.alive(shot.entity) || !world.enabled(shot.entity)) continue;
            first = second;
            second = &shot;
        }
        if (second) {
            begin = second->begin;
            selected = second->entity;
            result = sample_view(world, stage, selected, time, second, aspect);
            if (first) {
                const auto weight = progress(time - begin, first->end - begin, second->ease);
                result = mix(sample_view(world, stage, first->entity, time, first, aspect), result, weight);
                smooth = true;
            }
            float weight = progress(time, shots.blend_in, shots.ease);
            if (shots.skipped) {
                if (shots.outgoing.active) {
                    result = shots.outgoing;
                    weight = 1;
                }
                weight *= 1 - progress(shots.since_skip, shots.skip_blend, shots.ease);
                release = shots.skip_blend > 0;
            } else if (shots.blend_out > 0) {
                weight *= 1 - progress(time - (owner->duration - shots.blend_out), shots.blend_out, shots.ease);
                release = owner->duration - time <= shots.blend_out;
            }
            if (weight < 1) result = mix(from_game(stage, gameplay), result, weight);
            smooth |= shots.blend_in > 0 && time <= shots.blend_in;
            result.listener_camera = shots.listener && result.active;
        }
        release |= owner->notified && (shots.skipped ? shots.skip_blend > 0 : shots.blend_out > 0);
    } else {
        for (const auto& play : plays) {
            if (play->handle.serial != output.last_handle) continue;
            const auto& shots = play->shots;
            release = shots.skipped ? shots.skip_blend > 0 : shots.blend_out > 0;
        }
        std::int32_t priority = INT32_MIN;
        int state_rank = -1, shot_rank = -1;
        View selected_raw{};
        cameras.each_chunk([&](ecs::ChunkView& chunk) {
            const auto entries = chunk.get_read<VirtualCamera>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                const auto e = chunk.entities()[i];
                if (stage.hidden(e)) continue;
                const bool bound = std::any_of(plays.begin(), plays.end(), [e](const auto& play) {
                    const auto& clips = play->shots.clips;
                    return std::any_of(clips.begin(), clips.end(), [e](const Shot& shot) { return shot.entity == e; });
                });
                if (bound) continue;
                const auto* rig = world.get_read<character::CameraRig>(e);
                const auto output_id = rig ? rig->output.id : 0;
                if (frame ? (output_id != 0 && output_id != gameplay.entity) : output_id != gameplay.entity) continue;
                const auto* tag = world.get_read<character::CameraState>(e);
                const auto name = tag ? tag->name : schema::StringId{};
                if (!name.empty() && name != camera_state) continue;
                const int match = !name.empty() ? 1 : 0;
                const auto value = entries[i].priority;
                bool occluded = false;
                View candidate_raw{};
                const View candidate = sample_view(world, stage, e, elapsed, nullptr, aspect, &occluded, &candidate_raw);
                if (!candidate.active) continue;
                const int shot = tag && tag->clear_shot ? (occluded ? 0 : 2) : 1;
                if (selected.valid() && (match < state_rank ||
                    (match == state_rank && (shot < shot_rank ||
                    (shot == shot_rank && (value < priority || (value == priority && selected.id() <= e.id()))))))) continue;
                state_rank = match;
                shot_rank = shot;
                priority = value;
                selected = e;
                result = candidate;
                selected_raw = candidate_raw;
            }
        });
        const auto candidate_id = selected.valid() ? selected.id() : 0;
        const auto* rig = world.get_read<character::CameraRig>(selected);
        const float damping = rig ? rig->damping : 0;
        if (result.active && std::isfinite(damping) && damping > 0 &&
            output.damp_camera == candidate_id && output.damped.active) {
            float weight = 1;
            if (elapsed == output.damp_at) weight = 0;
            else if (elapsed > output.damp_at) {
                const double seconds = static_cast<double>(elapsed - output.damp_at) / 1e9;
                weight = static_cast<float>(1.0 - core::detmath::exp2(-seconds / static_cast<double>(damping)));
            }
            result = sample_view(world, stage, selected, elapsed, nullptr, aspect, nullptr,
                                 &selected_raw, &output.damped, weight);
        }
        if (consume) {
            output.damped = selected_raw;
            output.damp_at = elapsed;
            output.damp_camera = candidate_id;
        }
        Time duration = output.blend_duration;
        Time start = output.blend_at;
        View outgoing = output.blend_from;
        std::uint64_t outgoing_camera = output.blend_from_camera;
        if (candidate_id != output.last_camera) {
            const auto* blend = world.get_read<character::CameraBlend>(selected.valid() ? selected : Entity::from_id(output.last_camera));
            const float seconds = blend && std::isfinite(blend->duration) ? std::clamp(blend->duration, 0.0f, 10.0f) : 0;
            duration = static_cast<Time>(static_cast<double>(seconds) * 1e9);
            start = elapsed;
            outgoing = output.displayed.active ? output.displayed : from_game(stage, gameplay);
            outgoing_camera = output.last_camera;
            if (!output.displayed.active) outgoing.active = gameplay.valid;
            if (consume) {
                output.blend_duration = duration;
                output.blend_at = start;
                output.blend_from = outgoing;
                output.blend_from_camera = outgoing_camera;
            }
        }
        if (duration > 0 && elapsed - start < duration) {
            const float weight = progress(elapsed - start, duration);
            result = mix(outgoing, selected.valid() ? result : from_game(stage, gameplay), weight);
            character::CameraContext blend_context{world, [](const void* user, Entity target) {
                return static_cast<const Stage*>(user)->world_matrix(target);
            }, &stage, aspect};
            character::guard_camera_blend(blend_context, selected, Entity::from_id(outgoing_camera), result);
            smooth = true;
        }
    }
    if (result.active) {
        const auto* receiver = world.get_read<character::CameraImpulse>(selected);
        const float gain = receiver ? std::max(0.0f, receiver->gain) : 0.0f;
        if (gain > 0) for (const Impact& impact : impacts) {
            if (impact.camera != selected || elapsed < impact.begin || elapsed - impact.begin >= impact.duration) continue;
            const double seconds = static_cast<double>(elapsed - impact.begin) / 1e9;
            const float remaining = 1 - static_cast<float>(elapsed - impact.begin) / static_cast<float>(impact.duration);
            const float envelope = gain * remaining * remaining;
            const Vec3 position{impact.translation.x * noise(impact.seed, 11, seconds, 20) * envelope,
                                impact.translation.y * noise(impact.seed, 12, seconds, 20) * envelope,
                                impact.translation.z * noise(impact.seed, 13, seconds, 20) * envelope};
            const auto displacement = renderer::rotate(result.rotation, position);
            result.position.x += static_cast<double>(displacement.x);
            result.position.y += static_cast<double>(displacement.y);
            result.position.z += static_cast<double>(displacement.z);
            const Vec3 angle{impact.rotation.x * noise(impact.seed, 14, seconds, 20) * envelope,
                             impact.rotation.y * noise(impact.seed, 15, seconds, 20) * envelope,
                             impact.rotation.z * noise(impact.seed, 16, seconds, 20) * envelope};
            if (angle.x != 0 || angle.y != 0 || angle.z != 0)
                result.rotation = renderer::rotation_of(Mat4::rotation(result.rotation) *
                                  Mat4::rotation(renderer::quat_from_euler_degrees(angle.x, angle.y, angle.z)));
        }
    }
    const auto id = selected.id();
    const auto handle = result.active && owner && frame ? owner->handle.serial : 0;
    if (!id) begin = -1;
    const bool change = id != output.last_camera || handle != output.last_handle || begin != output.last_begin;
    result.cut = change && !smooth && !(id == 0 && (release || output.returning));
    if (consume) {
        if (owner && frame) output.damp_camera = 0;
        output.displayed = result;
        output.last_camera = id;
        output.last_handle = handle;
        output.last_begin = begin;
        output.returning = release;
    }
    result.aspect = letterbox_aspect;
    result.letterbox = bars;
    return result;
}

namespace {
bool camera_probe() {
    World world;
    const auto camera = world.create<scene::Transform, VirtualCamera>();
    world.get<scene::Transform>(camera)->position.x = 7;
    world.get<VirtualCamera>(camera)->fov = 43;
    (void)scene::TransformSystem{}.update(world);
    auto& stage = Stage::of(world);
    stage.advance(0, 0);
    renderer::ExtractedCamera base;
    base.camera.layers = 5;
    const auto view = stage.view(base);
    renderer::apply_view(base, view);
    return view.active && view.cut && base.world.m[12] == 7 && base.camera.layers == 5 && base.camera.fov == 43;
}
JAGE_TEST_SCENE_PROBE("camera", "sequencer", camera_probe);
}  // namespace

}  // namespace jage::sequencer::detail
JAGE_FP_STRICT_END
