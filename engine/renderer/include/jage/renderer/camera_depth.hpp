#pragma once

#include "jage/rhi/shader_code.hpp"
#include "jage/scene/mat4.hpp"

namespace jage::renderer {

// Camera attachments only. Distances, shadow views and public camera math keep their own coordinates.
struct CameraDepth {
    bool reversed;
    [[nodiscard]] constexpr float clear() const noexcept { return reversed ? 0.0f : 1.0f; }
    [[nodiscard]] constexpr rhi::CompareOp compare(rhi::CompareOp op) const noexcept {
        using C = rhi::CompareOp;
        if (!reversed) return op;
        switch (op) {
        case C::Less: return C::Greater;
        case C::LessEqual: return C::GreaterEqual;
        case C::Greater: return C::Less;
        case C::GreaterEqual: return C::LessEqual;
        default: return op;
        }
    }
    [[nodiscard]] constexpr rhi::CompareOp nearer() const noexcept { return compare(rhi::CompareOp::Less); }
    [[nodiscard]] constexpr rhi::CompareOp nearer_equal() const noexcept { return compare(rhi::CompareOp::LessEqual); }
    [[nodiscard]] constexpr rhi::DepthResolve farthest() const noexcept { return reversed ? rhi::DepthResolve::Minimum : rhi::DepthResolve::Farthest; }
    [[nodiscard]] constexpr bool can_resolve(const rhi::Capabilities& caps) const noexcept {
        return reversed ? caps.depth_resolve_min : caps.depth_resolve_farthest;
    }
    [[nodiscard]] constexpr float bias(float away) const noexcept { return reversed ? -away : away; }

    [[nodiscard]] scene::Mat4 projection(scene::Mat4 p, float n, float f, bool ortho) const noexcept {
        if (reversed) {
            // Form the small coefficient directly. Subtracting the rounded forward row from w loses it.
            p.m[10] = (ortho ? 1.0f : n) / (f - n);
            p.m[14] = (ortho ? f : n * f) / (f - n);
        }
        return p;
    }
    [[nodiscard]] scene::Mat4 oblique(scene::Mat4 p) const noexcept {
        if (reversed) for (int j = 0; j < 4; ++j) p.at(2, j) = p.at(3, j) - p.at(2, j);
        return p;
    }
    template<class Matrix> [[nodiscard]] static float at_distance(const Matrix& p, double distance) noexcept {
        const double z = static_cast<double>(p.at(2, 2)) * -distance + static_cast<double>(p.at(2, 3));
        const double w = static_cast<double>(p.at(3, 2)) * -distance + static_cast<double>(p.at(3, 3));
        return static_cast<float>(w != 0 ? z / w : 0.0);
    }
};

[[nodiscard]] inline CameraDepth camera_depth(const rhi::Device& device) noexcept {
    return {shaders::target_info(rhi::shader_target(device)).camera_depth_reversed};
}

}  // namespace jage::renderer
