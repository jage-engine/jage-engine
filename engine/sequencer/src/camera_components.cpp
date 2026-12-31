#include "jage/sequencer/camera.hpp"

using VirtualCamera = jage::sequencer::VirtualCamera;
using CameraDolly = jage::sequencer::CameraDolly;
using CameraLookAt = jage::sequencer::CameraLookAt;
using CameraNoise = jage::sequencer::CameraNoise;
using DollyOrientation = jage::sequencer::DollyOrientation;

JAGE_ENUM(DollyOrientation, {"None", 0}, {"Tangent", 1}, {"Frame", 2});

JAGE_SCHEMA_IMPL(VirtualCamera, 1, true) {
    JAGE_FIELD(priority).doc("highest enabled priority wins outside a shot");
    JAGE_FIELD(fov).doc("vertical field of view in degrees");
    JAGE_FIELD(near_plane).doc("near clipping plane in metres");
    JAGE_FIELD(far_plane).doc("far clipping plane in metres");
    JAGE_FIELD(focus_distance).doc("focus distance in metres, zero uses the volume");
    JAGE_FIELD(roll).doc("roll about the viewing axis in degrees");
}
JAGE_SCHEMA_IMPL(CameraDolly, 1, true) {
    JAGE_FIELD(spline).doc("entity carrying the spline");
    JAGE_FIELD(distance).doc("metres along the curve");
    JAGE_FIELD(orient).doc("retain rotation, face the tangent or follow the transported frame");
    JAGE_FIELD(offset).doc("offset in the transported frame in metres");
}
JAGE_SCHEMA_IMPL(CameraLookAt, 1, true) {
    JAGE_FIELD(target).doc("presented target entity, empty uses point");
    JAGE_FIELD(point).doc("world point in metres");
    JAGE_FIELD(offset).doc("world offset from the target in metres");
    JAGE_FIELD(up).doc("world up direction");
}
JAGE_SCHEMA_IMPL(CameraNoise, 1, true) {
    JAGE_FIELD(position_amplitude).doc("maximum displacement in camera space in metres");
    JAGE_FIELD(position_frequency).doc("position noise samples per second on each axis");
    JAGE_FIELD(rotation_amplitude).doc("maximum local rotation in degrees per axis");
    JAGE_FIELD(rotation_frequency).doc("rotation noise samples per second on each axis");
    JAGE_FIELD(seed).doc("repeatable noise seed");
}
