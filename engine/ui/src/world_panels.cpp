#include "jage/ui/world_panels.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/profiler.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/transform.hpp"

namespace jage::ui {
namespace {
struct Axis { double x, y, z; };
Axis cross(Axis a, Axis b) { return {a.y*b.z - a.z*b.y, a.z*b.x - a.x*b.z, a.x*b.y - a.y*b.x}; }
double dot(Axis a, Axis b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
Axis axis(const float* v) { return {static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2])}; }
}  // namespace

bool panel_layout(const WorldPanel& p, std::uint32_t& width, std::uint32_t& height) noexcept {
    const float w = p.size.x * p.pixels_per_metre, h = p.size.y * p.pixels_per_metre;
    if (!(p.pixels_per_metre >= 16 && p.pixels_per_metre <= 4096 && w > 0 && h > 0 && w <= 4096 && h <= 4096)) return false;
    width = std::max(1u, static_cast<std::uint32_t>(w + 0.5f));
    height = std::max(1u, static_cast<std::uint32_t>(h + 0.5f));
    return true;
}

bool place_panel(PanelSurface& s, const renderer::ExtractedCamera& camera, schema::Vec3 origin) noexcept {
    const auto& p = s.panel;
    if (!p.enabled || !camera.valid || !(p.layers & camera.camera.layers) || !panel_layout(p, s.width, s.height)) return false;
    auto& m = s.pose.m;
    const auto& c = camera.world.m;
    const float x = c[12] - (m[12] - origin.x), y = c[13] - (m[13] - origin.y), z = c[14] - (m[14] - origin.z);
    const float d2 = x*x + y*y + z*z;
    if (!std::isfinite(d2) || (p.max_distance > 0 && d2 > p.max_distance*p.max_distance)) return false;
    const double z_scale = dot(axis(m + 8), axis(m + 8));
    if (!(z_scale > 0) || !std::isfinite(z_scale) || !std::isfinite(p.pivot.x + p.pivot.y)) return false;
    const auto normal = cross(axis(m), axis(m + 4));
    const double area = dot(normal, normal);
    if (!(area > 0) || !std::isfinite(area)) return false;
    if (p.facing == WorldFacing::Fixed) return true;
    const auto scale = [](const float* v) { return static_cast<float>(std::sqrt(dot(axis(v), axis(v)))); };
    const float sx = scale(m), sy = scale(m + 4);
    if (p.facing == WorldFacing::Billboard) {
        for (int i = 0; i < 3; ++i) {
            m[i] = c[i] * sx;
            m[4 + i] = c[4 + i] * sy;
            m[8 + i] = c[8 + i];
        }
    } else {
        const float dx = camera.camera.orthographic ? c[8] : x, dz = camera.camera.orthographic ? c[10] : z;
        const float n = std::sqrt(dx*dx + dz*dz);
        const float sn = n > 0 ? dx/n : 0, cs = n > 0 ? dz/n : 1;
        m[0] = sx*cs; m[1] = 0; m[2] = -sx*sn;
        m[4] = 0; m[5] = sy; m[6] = 0;
        m[8] = sn; m[9] = 0; m[10] = cs;
    }
    return true;
}

// Solve in the two transformed axes so a sheared parent and a drag beyond the bezel both work.
bool project_on_world_panel(const PanelSurface& s, const renderer::Ray& ray, WorldPanelHit& hit) noexcept {
    const auto& m = s.pose.m;
    const Axis a = axis(m), b = axis(m + 4), normal = cross(a, b);
    const Axis d{static_cast<double>(ray.direction.x), static_cast<double>(ray.direction.y), static_cast<double>(ray.direction.z)};
    const Axis off{static_cast<double>(ray.origin.x) - static_cast<double>(m[12]), static_cast<double>(ray.origin.y) - static_cast<double>(m[13]), static_cast<double>(ray.origin.z) - static_cast<double>(m[14])};
    const double denom = dot(normal, d), area = dot(normal, normal), length2 = dot(d, d);
    if (!(denom*denom > 1e-18*area*length2)) return false;
    const double t = -dot(off, normal) / denom;
    if (!(t >= 0)) return false;
    const Axis q{off.x + d.x*t, off.y + d.y*t, off.z + d.z*t};
    const double u = static_cast<double>(s.panel.pivot.x) + dot(cross(q, b), normal) / (area*static_cast<double>(s.panel.size.x));
    const double v = static_cast<double>(s.panel.pivot.y) - dot(cross(a, q), normal) / (area*static_cast<double>(s.panel.size.y));
    const float x = static_cast<float>(u*s.width), y = static_cast<float>(v*s.height);
    const float dist = static_cast<float>(t*std::sqrt(length2));
    if (!std::isfinite(dist) || !std::isfinite(x) || !std::isfinite(y)) return false;
    hit = {s.entity, dist, x, y, ray.at(static_cast<float>(t)), false};
    return true;
}

bool pick_world_panel(ecs::World& world, std::span<const PanelSurface> panels, const renderer::Ray& ray,
                      float max_distance, WorldPanelHit& out) {
    JAGE_PROFILE_ZONE("ui.world.pick", "ui");
    out = {};
    const PanelSurface* nearest = nullptr;
    for (const auto& s : panels) {
        const auto& p = s.panel;
        if (!p.interactive || !p.enabled) continue;
        const auto& m = s.pose.m;
        const Axis d{static_cast<double>(ray.direction.x), static_cast<double>(ray.direction.y), static_cast<double>(ray.direction.z)};
        if (!p.double_sided && dot(cross(axis(m), axis(m + 4)), d) >= 0) continue;
        WorldPanelHit h;
        if (!project_on_world_panel(s, ray, h) || h.x < 0 || h.y < 0 || h.x > static_cast<float>(s.width) || h.y > static_cast<float>(s.height)) continue;
        if ((max_distance > 0 && h.distance > max_distance) || (p.interact_distance > 0 && h.distance > p.interact_distance)) continue;
        if (nearest && (h.distance > out.distance || (h.distance == out.distance && h.entity.id() >= out.entity.id()))) continue;
        nearest = &s;
        out = h;
    }
    if (!nearest) return false;
    if (nearest->panel.line_of_sight && out.distance > 0) {
        physics::QueryFilter filter;
        filter.layers = nearest->panel.blocking_layers;
        filter.ignore = physics::caster_of(world, out.entity);
        filter.ignore_also = out.entity;
        physics::Hit wall;
        const auto& o = ray.origin;
        const auto& dir = ray.direction;
        const float k = 1 / std::hypot(dir.x, dir.y, dir.z);
        out.blocked = physics::raycast(world, o, {dir.x * k, dir.y * k, dir.z * k}, out.distance, wall, filter) && wall.distance < out.distance;
    }
    return !out.blocked;
}

PanelView::PanelView(ecs::World& world)
    : world_(world), query_(world, ecs::QueryDesc{{ecs::type_id<WorldPanel>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false}) {}

void PanelView::gather_panels(const renderer::ExtractedCamera& camera, bool before_frame) {
    surfaces_.clear();
    const bool simulated = !before_frame && scene::transforms_scheduled(world_);
    for (auto& chunk : query_.chunks()) {
        const auto values = chunk.get_read<WorldPanel>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            if (!chunk.enabled(i)) continue;
            const auto e = chunk.entities()[i];
            PanelSurface s{e, values[i], simulated ? scene::world_of(world_, e) : scene::world_matrix(world_, e)};
            if (place_panel(s, camera)) surfaces_.push_back(s);
        }
    }
}

const PanelSurface* PanelView::find(ecs::Entity entity) const noexcept {
    for (const auto& s : surfaces_) if (s.entity == entity) return &s;
    return nullptr;
}
}  // namespace jage::ui
