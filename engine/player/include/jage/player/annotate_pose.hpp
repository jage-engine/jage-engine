#pragma once
#include <array>

namespace jage::player::annotate {

// The recorded view of an annotation: what player.hpp needs without the renderer's headers.
struct CameraPose {
    std::array<float, 3> eye = {0, 0, 0};
    std::array<float, 3> forward = {0, 0, -1};
    std::array<float, 3> up = {0, 1, 0};
    float vfov = 60.0f;
    float near_plane = 0.1f;
    float far_plane = 1000.0f;
    bool orthographic = false;
    float ortho_size = 5.0f;
    float aspect = 16.0f / 9.0f;
    float exposure_ev100 = 15.0f;
    bool post_processing = true;
};

}  // namespace jage::player::annotate
