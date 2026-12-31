#include "jage/character/camera.hpp"

using jage::character::FreeCamera;
JAGE_COMPONENT_IMPL(FreeCamera, 1) {
    b.doc("detached flight pose on a virtual camera, disable to resume its rig");
    JAGE_FIELD(enabled).doc("sample the independent pose");
    JAGE_FIELD(position).doc("world eye position");
    JAGE_FIELD(yaw).doc("heading in degrees from positive Z about world up");
    JAGE_FIELD(pitch).range(-89, 89).doc("degrees above the horizontal");
}

using CameraComposer = jage::character::CameraComposer;
using CameraRig = jage::character::CameraRig;
using CameraGroupMember = jage::character::CameraGroupMember;
using CameraGroup = jage::character::CameraGroup;
using CameraDeoccluder = jage::character::CameraDeoccluder;
using CameraBounds = jage::character::CameraBounds;
using CameraConfiner = jage::character::CameraConfiner;
using CameraBlend = jage::character::CameraBlend;
using CameraState = jage::character::CameraState;
using CameraImpulse = jage::character::CameraImpulse;

JAGE_ENUM(CameraComposer, {"Fixed", 0}, {"Follow", 1}, {"Orbit", 2}, {"Shoulder", 3}, {"FirstPerson", 4}, {"Hybrid", 5}, {"TopDown", 6});

JAGE_SCHEMA_IMPL(CameraRig, 1, true) {
    JAGE_FIELD(target).doc("the presented entity framed by this camera");
    JAGE_FIELD(output).doc("screen camera this rig drives, empty for the frame camera");
    JAGE_FIELD(composer).doc("fixed, trailing, orbital, over-shoulder, first-person, hybrid or top-down composition");
    JAGE_FIELD(distance).min(0).doc("metres from the framed target");
    JAGE_FIELD(height).doc("metres above the target");
    JAGE_FIELD(look_height).doc("metres above the target to aim");
    JAGE_FIELD(yaw).doc("orbit degrees about world up");
    JAGE_FIELD(pitch).doc("orbit degrees above the horizontal plane");
    JAGE_FIELD(shoulder).doc("metres the eye and the aim move to the target's right in shoulder mode");
    JAGE_FIELD(damping).min(0).doc("seconds until half of a gameplay framing error remains");
    JAGE_FIELD(eye_height).min(0).doc("standing eye height above the target in first-person and hybrid views");
    JAGE_FIELD(min_distance).min(0).doc("minimum zoom distance in metres");
    JAGE_FIELD(max_distance).min(0).doc("maximum zoom distance in metres");
    JAGE_FIELD(crossover_distance).min(0).doc("hybrid distance at or below which effective first-person view engages");
    JAGE_FIELD(zoom_speed).min(0).doc("metres of camera distance changed per wheel step");
    JAGE_FIELD(zoom_enabled).doc("allow wheel zoom to adjust distance within min_distance and max_distance");
    JAGE_FIELD(follow_look).doc("read look yaw, pitch and hybrid distance from a target FirstPerson component");
}
JAGE_SCHEMA_IMPL(CameraGroupMember, 1, false) {
    JAGE_FIELD(entity).doc("entity to keep in the frame");
    JAGE_FIELD(radius).min(0).doc("bounding sphere radius in metres; a figure is framed from feet to head, this wide");
    JAGE_FIELD(offset).doc("centre of the sphere from the member's origin in its own axes, turned and scaled with it; not zero: the sphere alone is framed");
}
JAGE_SCHEMA_IMPL(CameraGroup, 1, true) {
    JAGE_FIELD(members).doc("members framed together");
    JAGE_FIELD(padding).range(0, 0.45).doc("share of the viewport reserved on every side");
    JAGE_FIELD(min_distance).min(0).doc("nearest group framing distance");
    JAGE_FIELD(max_distance).min(0).doc("farthest group framing distance");
}
JAGE_SCHEMA_IMPL(CameraDeoccluder, 1, true) {
    JAGE_FIELD(radius).min(0).doc("sphere radius swept from the aim to the camera");
    JAGE_FIELD(skin).min(0).doc("metres kept before a wall");
    JAGE_FIELD(layers).doc("collider layers that obstruct the view");
    JAGE_FIELD(kinematics).doc("kinematic bodies obstruct too: doors, lifts, carriers");
}
JAGE_SCHEMA_IMPL(CameraBounds, 1, true) {
    JAGE_FIELD(min).doc("minimum point of the local confining box");
    JAGE_FIELD(max).doc("maximum point of the local confining box");
}
JAGE_SCHEMA_IMPL(CameraConfiner, 1, true) {
    JAGE_FIELD(volume).doc("entity carrying CameraBounds");
}
JAGE_SCHEMA_IMPL(CameraBlend, 1, true) {
    JAGE_FIELD(duration).min(0).doc("seconds to blend into this camera on selection");
}
JAGE_SCHEMA_IMPL(CameraState, 1, true) {
    JAGE_FIELD(name).doc("game state that can select this camera, empty for fallback");
    JAGE_FIELD(clear_shot).doc("prefer an unobscured camera in this state");
}
JAGE_SCHEMA_IMPL(CameraImpulse, 1, true) {
    JAGE_FIELD(gain).min(0).doc("strength of impact impulses on this camera");
}
