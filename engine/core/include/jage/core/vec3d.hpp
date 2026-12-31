#pragma once
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// Double-precision vector and quaternion: ECEF world positions and orientations (manual 03).
struct Vec3d { double x = 0, y = 0, z = 0; };
struct Quatd { double x = 0, y = 0, z = 0, w = 1; };

}  // namespace jage::core

JAGE_FP_STRICT_END
