#pragma once
#include "jage/schema/schema.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer {

struct VirtualCamera {
    std::int32_t priority = 0;
    float fov = 60;
    float near_plane = 0.1f;
    float far_plane = 1000;
    float focus_distance = 0;
    float roll = 0;
};

enum class DollyOrientation : std::uint8_t { None, Tangent, Frame };

struct CameraDolly {
    schema::EntityRef spline{};
    double distance = 0;
    DollyOrientation orient = DollyOrientation::Frame;
    schema::Vec3 offset{};
};

struct CameraLookAt {
    schema::EntityRef target{};
    schema::Vec3d point{};
    schema::Vec3 offset{};
    schema::Vec3 up{0, 1, 0};
};

struct CameraNoise {
    schema::Vec3 position_amplitude{};
    schema::Vec3 position_frequency{1, 1, 1};
    schema::Vec3 rotation_amplitude{};
    schema::Vec3 rotation_frequency{1, 1, 1};
    std::uint32_t seed = 0;
};

}  // namespace jage::sequencer

JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::VirtualCamera, "VirtualCamera");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::CameraDolly, "CameraDolly");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::CameraLookAt, "CameraLookAt");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::CameraNoise, "CameraNoise");
JAGE_FP_STRICT_END
