#pragma once

#include <limits>

namespace jage::assets {

// Keep overflow visible to the importer's named repairs.
inline float model_float(double v) {
    if (v > static_cast<double>(std::numeric_limits<float>::max())) return std::numeric_limits<float>::infinity();
    if (v < -static_cast<double>(std::numeric_limits<float>::max())) return -std::numeric_limits<float>::infinity();
    return static_cast<float>(v);
}

}  // namespace jage::assets
