// source: own, manual 15 "Light on the sprite plane"
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>

#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/light2d.hpp"
#include "jage/scene/transform.hpp"

namespace jage::renderer {
struct SpriteLightCounts { std::uint32_t lights = 0, edges = 0; };

inline SpriteLightCounts append_sprite_lights(ecs::World& world, schema::Vec3 origin, std::vector<float>& records) {
    SpriteLightCounts counts;
    ecs::Query lights(world, ecs::QueryDesc{{ecs::type_id<Light2D>()}, {}, {}, {}, false});
    if (lights.chunks().empty()) return counts;
    JAGE_PROFILE_ZONE("sprite.lighting", "renderer");
    const auto visit = [&]<class T>(ecs::Query& query, auto emit) {
        for (auto chunk : query.chunks()) {
            const auto items = chunk.get_read<T>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                if (records.size() >= 1024 * 16) return;
                const auto transform = scene::world_matrix(world, chunk.entities()[i]);
                emit(items[i], transform);
            }
        }
    };
    visit.template operator()<Light2D>(lights, [&](const Light2D& l, const scene::Mat4& t) {
        if (!(l.intensity > 0) || !(l.range > 0) || !l.layers) return;
        const float dx = l.direction.x * t.m[0] + l.direction.y * t.m[4];
        const float dy = l.direction.x * t.m[1] + l.direction.y * t.m[5];
        const float len = std::sqrt(dx * dx + dy * dy);
        const float half_angle = std::clamp(l.cone, 1.0f, 179.0f) * 0.00872664626f;
        records.insert(records.end(), {t.m[12] - origin.x, t.m[13] - origin.y, std::max(l.height, 0.001f), l.range,
            len > 0 ? dx / len : 0.0f, len > 0 ? dy / len : -1.0f, std::max(0.0f, l.softness), static_cast<float>(l.kind),
            l.color.r, l.color.g, l.color.b, l.intensity,
            std::cos(half_angle), std::cos(half_angle * 0.8f), std::bit_cast<float>(l.layers), l.shadows ? 1.0f : 0.0f});
        ++counts.lights;
    });
    if (!counts.lights) return counts;
    ecs::Query edges(world, ecs::QueryDesc{{ecs::type_id<Occluder2D>()}, {}, {}, {}, false});
    visit.template operator()<Occluder2D>(edges, [&](const Occluder2D& edge, const scene::Mat4& t) {
        const auto a = t.transform_point({edge.a.x, edge.a.y, 0}), b = t.transform_point({edge.b.x, edge.b.y, 0});
        if ((a.x == b.x && a.y == b.y) || !edge.layers) return;
        records.insert(records.end(), {a.x - origin.x, a.y - origin.y, b.x - origin.x, b.y - origin.y,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, std::bit_cast<float>(edge.layers), 0});
        ++counts.edges;
    });
    core::counter("sprite-lights", "renderer", counts.lights);
    core::counter("sprite-edges", "renderer", counts.edges);
    return counts;
}
}  // namespace jage::renderer
