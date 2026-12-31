#pragma once
#include <algorithm>
#include <cmath>

#include "jage/animation/system.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scripting::bindings {

inline float shadow_reach(ecs::World& world, float distance) {
    if (distance <= 0) return 0;
    ecs::Query lights(world, ecs::QueryDesc{{ecs::type_id<renderer::Light>()}, {}, {}, {}, false});
    for (const auto& chunk : lights.chunks()) {
        const auto entries = chunk.get_read<renderer::Light>();
        for (std::uint32_t i = 0; i < chunk.count; ++i)
            if (chunk.enabled(i) && entries[i].shadows && entries[i].shadow_strength > 0) return distance;
    }
    return 0;
}

inline animation::LodProjector animation_view(const renderer::Camera& camera, const scene::Mat4& world, float aspect, float shadows) {
    const auto view = renderer::camera_view(world);
    const auto projection = renderer::camera_projection(camera, aspect);
    const auto frustum = renderer::Frustum::from(projection * view);
    const float scale = std::abs(projection.m[5]) * std::clamp(camera.viewport.w, 0.0f, 1.0f);
    return [view, frustum, scale, shadows, ortho = camera.orthographic](schema::Vec3 center, float radius) {
        const auto p = view.transform_point(center);
        const float height = radius * scale / (ortho ? 1.0f : std::max(-p.z, 0.001f));
        const float distance = animation::length(p);
        const bool visible = frustum.contains_sphere(center, radius);
        return animation::LodProjection{distance, visible ? height : 0, visible, shadows > 0 && distance <= shadows + radius};
    };
}

}  // namespace jage::scripting::bindings

JAGE_FP_STRICT_END
