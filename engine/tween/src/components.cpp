#include "jage/tween/components.hpp"

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"

// the schema macros specialise jage::schema traits, so they live at global scope on aliases
using TweenClock = jage::tween::TweenClock;
using TweenSpec = jage::tween::TweenSpec;
using TweenPosition = jage::tween::TweenPosition;
using TweenPositionSpec = jage::tween::TweenPositionSpec;
using TweenScale = jage::tween::TweenScale;
using TweenScaleSpec = jage::tween::TweenScaleSpec;
using TweenRotation = jage::tween::TweenRotation;
using TweenRotationSpec = jage::tween::TweenRotationSpec;
using TweenChannelTrack = jage::tween::TweenChannelTrack;
using TweenChannels = jage::tween::TweenChannels;
using TweenChannelSpecs = jage::tween::TweenChannelSpecs;
using TweenFieldTrack = jage::tween::TweenFieldTrack;
using TweenFields = jage::tween::TweenFields;
using TweenFieldSpecs = jage::tween::TweenFieldSpecs;
using TweenEventRecord = jage::tween::TweenEventRecord;
using TweenEvents = jage::tween::TweenEvents;
using TweenGroupTimeScale = jage::tween::TweenGroupTimeScale;
using TweenDelayTrack = jage::tween::TweenDelayTrack;
using TweenDelays = jage::tween::TweenDelays;
using TweenSettings = jage::tween::TweenSettings;
using TweenProbeValue = jage::tween::TweenProbeValue;
using TweenWorldSpace = jage::tween::TweenWorldSpace;
using TweenWorldDriver = jage::tween::TweenWorldDriver;
using TweenRequest = jage::tween::TweenRequest;

JAGE_STRUCT_IMPL(TweenClock, 2) {
    b.doc("a track's hot exact clock (48 B): phase in loops (64.64), step per base step, loops, ease, loop mode, flags, axis mask and channel flags");
    JAGE_FIELD(phase).doc("whole loops played plus the fraction of the current loop; below zero while the delay runs");
    JAGE_FIELD(per_step).doc("loops per base step at the combined time scale, derived for step_hz");
    JAGE_FIELD(loops).doc("loops to play, -1 endless");
    JAGE_FIELD(step_hz).doc("the base rate per_step was derived for; 0 until the first step");
    JAGE_FIELD(ease).doc("the ease (jage tween eases)");
    JAGE_FIELD(loop).doc("0 Restart, 1 Yoyo, 2 Incremental");
    JAGE_FIELD(flags).doc("1 snap, 2 paused, 4 Euler, 8 instant, 16 active (field/channel slots), 32 reverse, 64 watched, 128 record events");
    JAGE_FIELD(axis_mask).doc("subset of 1 X, 2 Y, 4 Z for transform tracks");
    JAGE_FIELD(channel_flags).doc("1 has loop delay, 2 has end delay, 4 holding loop delay, 8 holding end delay, 16 world space");
}
JAGE_STRUCT_IMPL(TweenSpec, 1) {
    b.doc("a track's cold spec (48 B): time scales in 32.32, duration, delays, serial, tag, off_since, group and keep window");
    JAGE_FIELD(time_scale).doc("the tween's time scale times its group's, signed 32.32");
    JAGE_FIELD(own_time_scale).doc("the tween's own time scale, signed 32.32");
    JAGE_FIELD(duration).doc("seconds of one loop");
    JAGE_FIELD(delay).doc("seconds before the first loop");
    JAGE_FIELD(loop_delay).doc("seconds held between loops");
    JAGE_FIELD(end_delay).doc("seconds held at the end value before Completed");
    JAGE_FIELD(serial).doc("the start's serial: a handle names the track by it");
    JAGE_FIELD(tag).doc("the tag control by tag selects");
    JAGE_FIELD(off_since).doc("the world tick the track went off; removed keep steps later unless paused");
    JAGE_FIELD(group).doc("the group whose time scale multiplies the tween's");
    JAGE_FIELD(keep).doc("base steps an ended track stays before it is removed");
}
JAGE_COMPONENT_IMPL(TweenPosition, 1) {
    b.enableable();
    JAGE_FIELD(clock);
    JAGE_FIELD(from).doc("the position at the start of a loop");
    JAGE_FIELD(to).doc("the position at the end of a loop");
}
JAGE_COMPONENT_IMPL(TweenPositionSpec, 1) {
    JAGE_FIELD(spec).doc("cold spec companion of TweenPosition");
}
JAGE_COMPONENT_IMPL(TweenScale, 1) {
    b.enableable();
    JAGE_FIELD(clock);
    JAGE_FIELD(from).doc("the scale at the start of a loop");
    JAGE_FIELD(to).doc("the scale at the end of a loop");
}
JAGE_COMPONENT_IMPL(TweenScaleSpec, 1) {
    JAGE_FIELD(spec).doc("cold spec companion of TweenScale");
}
JAGE_COMPONENT_IMPL(TweenRotation, 1) {
    b.enableable();
    JAGE_FIELD(clock);
    JAGE_FIELD(from).doc("the rotation at the start (Euler: degrees in x, y, z)");
    JAGE_FIELD(to).doc("the rotation at the end (Euler: degrees in x, y, z)");
    JAGE_FIELD(axis).doc("the axis of the shortest turn, in the start rotation's frame");
    JAGE_FIELD(angle).doc("the turn in radians, 0 to pi");
}
JAGE_COMPONENT_IMPL(TweenRotationSpec, 1) {
    JAGE_FIELD(spec).doc("cold spec companion of TweenRotation");
}
JAGE_STRUCT_IMPL(TweenChannelTrack, 1) {
    JAGE_FIELD(clock);
    JAGE_FIELD(from).doc("the start value (x, y, z for position, scale and Euler; x, y, z, w for quaternion)");
    JAGE_FIELD(to).doc("the end value");
    JAGE_FIELD(axis).doc("the axis of the shortest turn for quaternion rotation");
    JAGE_FIELD(angle).doc("the turn in radians, 0 to pi");
    JAGE_FIELD(lane).read_only().doc("0 Position, 1 Rotation, 2 Scale");
}
JAGE_COMPONENT_IMPL(TweenChannels, 1) {
    b.enableable();
    JAGE_FIELD(tracks).doc("concurrent transform tracks with axis masks disjoint from the primary lane track");
}
JAGE_COMPONENT_IMPL(TweenChannelSpecs, 1) {
    JAGE_FIELD(specs).doc("cold specs companion of TweenChannels, parallel to tracks");
}
JAGE_STRUCT_IMPL(TweenFieldTrack, 1) {
    JAGE_FIELD(clock);
    JAGE_FIELD(type).read_only().doc("the component's type hash");
    JAGE_FIELD(offset).read_only().doc("the field's byte offset in the component");
    JAGE_FIELD(kind).read_only().doc("the field's schema kind");
    JAGE_FIELD(components).read_only().doc("numbers the field holds, 1 to 4");
    JAGE_FIELD(from).doc("the value at the start of a loop");
    JAGE_FIELD(to).doc("the value at the end of a loop");
}
JAGE_COMPONENT_IMPL(TweenFields, 1) {
    b.enableable();
    JAGE_FIELD(tracks).doc("tracks on reflected fields of this entity's components; a handle names one by its serial");
}
JAGE_COMPONENT_IMPL(TweenFieldSpecs, 1) {
    JAGE_FIELD(specs).doc("cold specs companion of TweenFields, parallel to tracks");
}
JAGE_STRUCT_IMPL(TweenEventRecord, 1) {
    JAGE_FIELD(tick).doc("the step the record belongs to");
    JAGE_FIELD(serial); JAGE_FIELD(loop); JAGE_FIELD(lane); JAGE_FIELD(slot);
    JAGE_FIELD(kind).doc("0 Started, 1 LoopDone, 2 Completed, 3 Killed, 4 Rewound");
}
JAGE_COMPONENT_IMPL(TweenEvents, 1) {
    JAGE_FIELD(events).doc("what this entity's tracks did in the last two steps, each record with its step");
    JAGE_FIELD(tick).read_only().doc("the step of the newest record");
}
JAGE_STRUCT_IMPL(TweenGroupTimeScale, 1) { JAGE_FIELD(time_scale).doc("signed 32.32"); JAGE_FIELD(group); }
JAGE_COMPONENT_IMPL(TweenProbeValue, 1) {
    b.internal();
    JAGE_FIELD(value);
    JAGE_FIELD(tint);
}
JAGE_COMPONENT_IMPL(TweenWorldSpace, 1) {
    b.internal();
    JAGE_FIELD(active);
}
JAGE_COMPONENT_IMPL(TweenWorldDriver, 1) {
    b.internal();
    JAGE_FIELD(active);
}
JAGE_COMPONENT_IMPL(TweenRequest, 1) {
    b.internal();
    JAGE_FIELD(entity); JAGE_FIELD(target); JAGE_FIELD(field_type); JAGE_FIELD(to); JAGE_FIELD(from_value);
    JAGE_FIELD(duration); JAGE_FIELD(delay); JAGE_FIELD(loop_delay); JAGE_FIELD(end_delay); JAGE_FIELD(time_scale); JAGE_FIELD(argument);
    JAGE_FIELD(serial); JAGE_FIELD(tag); JAGE_FIELD(field_offset); JAGE_FIELD(loops); JAGE_FIELD(ease); JAGE_FIELD(group); JAGE_FIELD(op); JAGE_FIELD(loop);
    JAGE_FIELD(flags); JAGE_FIELD(field_kind); JAGE_FIELD(field_components); JAGE_FIELD(control); JAGE_FIELD(lane); JAGE_FIELD(world_epoch); JAGE_FIELD(filter);
    JAGE_FIELD(axis_mask); JAGE_FIELD(space); JAGE_FIELD(world_slot);
}
JAGE_STRUCT_IMPL(TweenDelayTrack, 1) {
    JAGE_FIELD(clock);
    JAGE_FIELD(spec);
}
JAGE_COMPONENT_IMPL(TweenDelays, 1) {
    b.enableable();
    JAGE_FIELD(tracks).doc("standalone delayed calls stepped on the world's fixed clock");
}
JAGE_COMPONENT_IMPL(TweenSettings, 2) {
    JAGE_FIELD(keep_steps).doc("base steps an ended track stays before it is removed");
    JAGE_FIELD(world_time_scale).doc("signed 32.32 world-wide time scale applied to every track and delay");
    JAGE_FIELD(groups).doc("the time scales of the groups that are not 1, by group");
}

static const jage::schema::Registration jage_tween_registration{[] {
    jage::ecs::imply_component(jage::ecs::type_id<TweenPosition>(), jage::ecs::type_id<TweenPositionSpec>());
    jage::ecs::imply_component(jage::ecs::type_id<TweenRotation>(), jage::ecs::type_id<TweenRotationSpec>());
    jage::ecs::imply_component(jage::ecs::type_id<TweenScale>(), jage::ecs::type_id<TweenScaleSpec>());
    jage::ecs::imply_component(jage::ecs::type_id<TweenChannels>(), jage::ecs::type_id<TweenChannelSpecs>());
    jage::ecs::imply_component(jage::ecs::type_id<TweenFields>(), jage::ecs::type_id<TweenFieldSpecs>());
    jage::ecs::on_world_playback(&jage::tween::detail::apply_requests);
    jage::ecs::on_world_destroy(&jage::tween::detail::on_world_destroyed);
    jage::sim::register_world_systems([](jage::sim::Simulation& s) -> std::shared_ptr<void> {
        std::string error;
        std::shared_ptr<jage::tween::detail::State> st = jage::tween::detail::attach_systems(s, &error);
        if (!st) jage::core::emit(jage::core::Severity::Error, "tween", "the tween systems do not attach: " + error);
        return st;
    });
}};
