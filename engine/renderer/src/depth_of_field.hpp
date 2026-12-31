#pragma once
// source: demers2004, own, manual 15 "Depth of field"
// What the shaders of the depth of field read (post_dof.slang; manual 15, "Depth of field").
#include <algorithm>
#include <cstdint>

#include "jage/renderer/post.hpp"

namespace jage::renderer {

struct DofPush { std::uint32_t source, depth, sampler, coc; float texel[4]; float params[4]; float params2[4]; };

// The lens over a picture of `height` pixels, for a pass that draws a target of target_width by target_height; the caller sets the textures.
[[nodiscard]] inline DofPush dof_push(const DepthOfField& dof, std::uint32_t height, std::uint32_t target_width, std::uint32_t target_height) noexcept {
    DofPush d{};
    d.texel[0] = 1.0f / static_cast<float>(target_width); d.texel[1] = 1.0f / static_cast<float>(target_height);
    const bool bokeh = dof.mode.value == DepthOfFieldMode::Bokeh;
    if (bokeh) {
        constexpr float kFrame = 0.024f;     // metres: the height of a 36 x 24 mm frame
        constexpr float kLargest = 0.05f;    // the largest radius over the picture's height
        const float focal = dof.focal_length.value / 1000.0f;
        const float focus = std::clamp(dof.focus_distance.value, focal + 0.001f, 1e6f);  // a camera may focus at infinity
        const float aperture = focal / std::max(dof.aperture.value, 0.1f);
        const float diameter = aperture * focal / (focus - focal);  // metres on the frame, of a point at infinity
        const bool round = dof.blade_curvature.value >= 1.0f;
        d.texel[3] = static_cast<float>(height / 2) * kLargest;
        d.params[0] = focus; d.params[1] = 0.5f * diameter / kFrame / kLargest;
        d.params[2] = round ? 8.0f : static_cast<float>(std::clamp(dof.blade_count.value, 3, 9));
    } else {
        d.texel[3] = dof.gaussian_max_radius.value * 4;
        d.params[0] = dof.gaussian_start.value; d.params[1] = dof.gaussian_end.value;
    }
    d.params2[0] = bokeh ? 2.0f : 1.0f; d.params2[1] = dof.high_quality_sampling.value ? 1.0f : 0.0f;
    d.params2[2] = std::clamp(dof.blade_curvature.value, 0.0f, 1.0f); d.params2[3] = dof.blade_rotation.value * 3.14159265f / 180;
    return d;
}

}  // namespace jage::renderer
