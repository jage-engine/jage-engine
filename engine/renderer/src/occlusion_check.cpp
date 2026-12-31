// source: own, manual 15 "Cells and portals"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/bench.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/occlusion_check.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"

namespace jage::renderer {

bool read_flight_keys(const core::json::Value& script, std::vector<FlightKey>& out, std::string& error) {
    out.clear();
    if (script.type() != core::json::Type::Array) { error = "the flight is not a JSON array of steps"; return false; }
    for (const core::json::Value& v : script.as_array()) {
        const core::json::Value* c = v.find("camera");
        if (c == nullptr) continue;
        const core::json::Value* f = v.find("frame");
        if (f == nullptr || !f->is_number() || f->as_double() < 0) { error = "a camera step without a frame"; return false; }
        if (c->type() != core::json::Type::Array || c->as_array().size() != 3) { error = "the camera step at frame " + std::to_string(static_cast<std::uint64_t>(f->as_double())) + " needs [x, y, z]"; return false; }
        const core::json::Value* yaw = v.find("yaw");
        const core::json::Value* pitch = v.find("pitch");
        out.push_back({static_cast<std::uint64_t>(f->as_double()), c->as_array()[0].as_double(), c->as_array()[1].as_double(), c->as_array()[2].as_double(),
                       yaw != nullptr && yaw->is_number() ? yaw->as_double() : 0.0, pitch != nullptr && pitch->is_number() ? pitch->as_double() : 0.0});
    }
    if (out.empty()) { error = "the flight has no camera step"; return false; }
    std::stable_sort(out.begin(), out.end(), [](const FlightKey& a, const FlightKey& b) { return a.frame < b.frame; });
    return true;
}

namespace {
// The flight's pose of a frame as the player flies it (manual 26, "Camera flights"): linear between two keys.
FlightKey flight_pose(std::span<const FlightKey> keys, std::uint64_t frame) {
    const auto next = std::upper_bound(keys.begin(), keys.end(), frame, [](std::uint64_t f, const FlightKey& k) { return f < k.frame; });
    if (next == keys.begin()) return keys.front();
    FlightKey pose = *(next - 1);
    if (next != keys.end()) {
        const FlightKey& a = *(next - 1);
        const double t = static_cast<double>(frame - a.frame) / static_cast<double>(next->frame - a.frame);
        pose.x = a.x + (next->x - a.x) * t;
        pose.y = a.y + (next->y - a.y) * t;
        pose.z = a.z + (next->z - a.z) * t;
        pose.yaw = a.yaw + (next->yaw - a.yaw) * t;
        pose.pitch = a.pitch + (next->pitch - a.pitch) * t;
    }
    return pose;
}
}  // namespace

bool parse_sun_arc(std::span<const std::string_view> args, SunArc& arc) {
    if (args.size() != 4) return false;
    for (float* value : {&arc.min_height, &arc.max_height, &arc.min_heading, &arc.max_heading}) {
        const std::string text(args.front());
        if (text.empty()) return false;
        char* end = nullptr;
        *value = std::strtof(text.c_str(), &end);
        if (end != text.c_str() + text.size() || !std::isfinite(*value)) return false;
        args = args.subspan(1);
    }
    return arc.min_height >= 0 && arc.min_height <= arc.max_height && arc.max_height <= 90 &&
           arc.min_heading >= -360 && arc.min_heading <= arc.max_heading && arc.max_heading <= 720 && arc.max_heading - arc.min_heading <= 360;
}

namespace {
using Point = schema::Vec3;
Point delta(Point a, Point b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Point along(Point a, Point d, float t) { return {a.x + t * d.x, a.y + t * d.y, a.z + t * d.z}; }
std::string coordinates(Point p) { return "(" + std::to_string(p.x) + ", " + std::to_string(p.y) + ", " + std::to_string(p.z) + ")"; }

struct Wall {
    const GpuMesh* mesh;
    Mat4 to_local;

    bool blocks(Point from, Point sun) const {
        const auto o = to_local.transform_point(from);
        const auto ray = to_local.transform({sun.x, sun.y, sun.z, 0});
        const Point d{ray.x, ray.y, ray.z};
        float enter = 0, leave = 1e30f;
        const auto slab = [&](float p, float v, float low, float high) {
            if (v == 0) return p >= low && p <= high;
            const float a = (low - p) / v, b = (high - p) / v;
            enter = std::max(enter, std::min(a, b));
            leave = std::min(leave, std::max(a, b));
            return enter <= leave;
        };
        const auto lo = mesh->bounds_min, hi = mesh->bounds_max;
        if (!slab(o.x, d.x, lo.x, hi.x) || !slab(o.y, d.y, lo.y, hi.y) || !slab(o.z, d.z, lo.z, hi.z)) return false;
        const auto& g = *mesh->geometry;
        const auto vertex = [&](std::size_t i) {
            const auto at = static_cast<std::size_t>(g.indices[i]) * 3;
            return Point{g.positions[at], g.positions[at + 1], g.positions[at + 2]};
        };
        for (std::size_t i = 0; i + 2 < g.indices.size(); i += 3) {
            if (std::max({g.indices[i], g.indices[i + 1], g.indices[i + 2]}) >= g.positions.size() / 3) continue;
            const auto a = vertex(i), e = delta(vertex(i + 1), a), f = delta(vertex(i + 2), a);
            const auto h = cross(d, f), s = delta(o, a), q = cross(s, e);
            const float det = dot(e, h);
            if (std::fabs(det) < 1e-10f) continue;
            const float u = dot(s, h) / det, v = dot(d, q) / det;
            if (u >= -1e-6f && v >= -1e-6f && u + v <= 1.000001f && dot(f, q) / det > 1e-5f) return true;
        }
        return false;
    }
};

std::vector<Point> sun_directions(const Renderer& renderer, const SunArc* arc) {
    std::vector<Point> out;
    if (!arc) {
        if (renderer.main_light() != 0) {
            const auto d = renderer.lights()[renderer.main_light() - 1].direction;
            out.push_back({-d.x, -d.y, -d.z});
        }
        return out;
    }
    const auto angles = [](float low, float high) {
        std::vector<float> values;
        const int steps = core::saturate_cast<int>(std::ceil(static_cast<double>(high - low) / 5.0));
        for (int i = 0; i <= steps; ++i)
            values.push_back((steps ? std::lerp(low, high, static_cast<float>(i) / static_cast<float>(steps)) : low) * (3.14159265f / 180));
        return values;
    };
    const auto headings = angles(arc->min_heading, arc->max_heading);
    for (const float h : angles(arc->min_height, arc->max_height)) for (const float a : headings)
        out.push_back({std::sin(a) * std::cos(h), std::sin(h), std::cos(a) * std::cos(h)});
    return out;
}
}  // namespace

std::string sunlight_leak(Renderer& renderer, const SunArc* arc) {
    const auto cells = renderer.portal_cells();
    if (std::none_of(cells.begin(), cells.end(), [](const auto& c) { return !c.sunlit; })) return {};
    const auto directions = sun_directions(renderer, arc);
    if (directions.empty()) return {};
    const auto portals = renderer.portal_list();
    const auto layers = renderer.main_light() != 0 ? renderer.lights()[renderer.main_light() - 1].light.layers : ~0u;
    std::vector<Wall> walls;
    for (const auto& e : renderer.extracted()) {
        if (!casts_in_lights(e) || !(e.layers & layers) || e.skinned || e.group_impostor || e.hlod_proxy) continue;
        const auto* mesh = renderer.meshes().mesh(renderer.bound_mesh(e.mesh_key));
        const auto* material = renderer.materials().record(e.material);
        if (!mesh || !mesh->geometry || !material || !has_shadow_caster_pass(material->flags) ||
            (material->flags & (kTransparent | kAlphaClip | kTerrainHoles | kShadowCastOff)) != 0) continue;
        walls.push_back({mesh, e.world.inverse()});
    }
    for (std::size_t index = 0; index < cells.size(); ++index) {
        const auto& cell = cells[index];
        if (cell.sunlit) continue;
        Mat4 local;
        for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) local.at(r, c) = cell.to_local[static_cast<std::size_t>(r * 4 + c)];
        const Mat4 world = local.inverse();
        const Point centre = world.transform_point({});
        const auto leak = [&](Point p, Point sun, const std::string& opening) {
            return "sunlight enters cell " + std::to_string(cell.id) + " at " + opening + ", direction " + coordinates(sun) +
                   ", point " + coordinates(along(p, renderer.render_origin(), 1));
        };
        const auto clear = [&](Point p, Point sun) {
            return std::none_of(walls.begin(), walls.end(), [&](const Wall& w) { return w.blocks(p, sun); });
        };
        for (std::size_t i = 0; i < portals.size(); ++i) {
            const auto& p = portals[i];
            if ((p.open && p.sunlight_passes) || (p.a != index && p.b != index)) continue;
            Point middle{};
            for (std::uint32_t j = 0; j < p.count; ++j) middle = along(middle, p.points[j], 1.0f / static_cast<float>(p.count));
            const Point normal = cross(delta(p.points[1], p.points[0]), delta(p.points[2], p.points[0]));
            for (const auto sun : directions) {
                if (dot(normal, sun) * dot(normal, delta(centre, middle)) > 0) continue;
                for (std::uint32_t j = 0; j < p.count; ++j) {
                    const auto edge = delta(p.points[(j + 1) % p.count], p.points[j]);
                    for (float t : {0.0f, 0.25f, 0.5f, 0.75f}) for (float radius : {0.0f, 0.5f, 0.95f}) {
                        const auto sample = along(middle, delta(along(p.points[j], edge, t), middle), radius);
                        if (clear(along(sample, sun, -0.01f), sun)) return leak(sample, sun, "portal " + std::to_string(i));
                    }
                }
            }
        }
        for (const auto sun : directions) {
            const auto v = local.transform({sun.x, sun.y, sun.z, 0});
            const float d[] = {v.x, v.y, v.z};
            for (std::size_t axis = 0; axis < 3; ++axis) {
                if (std::fabs(d[axis]) < 1e-7f) continue;
                const auto a = (axis + 1) % 3, b = (axis + 2) % 3;
                for (int u = -2; u <= 2; ++u) for (int w = -2; w <= 2; ++w) {
                    float q[3]{};
                    q[axis] = std::copysign(cell.half[axis], d[axis]);
                    q[a] = static_cast<float>(u) * 0.4f * cell.half[a];
                    q[b] = static_cast<float>(w) * 0.4f * cell.half[b];
                    const auto face = world.transform_point({q[0], q[1], q[2]});
                    const auto start = along(centre, delta(face, centre), 0.8f);
                    if (!clear(start, sun)) continue;
                    float travel = 1e30f;
                    std::size_t exit_axis = axis;
                    for (std::size_t k = 0; k < 3; ++k) if (std::fabs(d[k]) > 1e-7f) {
                        const float t = (std::copysign(cell.half[k], d[k]) - q[k] * 0.8f) / d[k];
                        if (t < travel) { travel = t; exit_axis = k; }
                    }
                    return leak(along(start, sun, travel), sun, "wall " + std::to_string(exit_axis));
                }
            }
        }
    }
    return {};
}

bool occlusion_check(rhi::Device& device, const OcclusionCheckLoad& load, std::span<const FlightKey> keys, std::uint32_t width, std::uint32_t height,
                     std::vector<OcclusionCheckState>& out, std::string& error, const SunArc* arc) {
    out.clear();
    if (keys.empty()) { error = "the flight has no camera step"; return false; }
    struct State { const char* name; Portals portals; Occlusion occlusion; };
    constexpr State kStates[] = {{"off", Portals::Off, Occlusion::Off}, {"portals", Portals::On, Occlusion::Off}, {"occlusion", Portals::Off, Occlusion::On}, {"both", Portals::On, Occlusion::On}};
    const std::uint64_t last = keys.back().frame;
    std::vector<std::vector<std::uint8_t>> reference;
    for (const State& st : kStates) {
        Renderer renderer(device);
        if (!renderer.init(error)) return false;
        ecs::World world;
        RenderSettings settings;
        if (!load(renderer, world, settings, error)) return false;
        settings.width = width;
        settings.height = height;
        settings.portals = st.portals;
        settings.occlusion = st.occlusion;
        const std::vector<CameraEntry> cameras = cameras_in_render_order(world);
        if (cameras.empty()) { error = "the scene has no camera to fly"; return false; }
        const ecs::Entity flown = cameras.back().entity;
        OcclusionCheckState row;
        row.name = st.name;
        std::vector<std::uint8_t> pixels;
        for (std::uint64_t f = 0; f <= last; ++f) {
            const FlightKey pose = flight_pose(keys, f);
            scene::Transform* t = world.get<scene::Transform>(flown);
            if (t == nullptr) { error = "the flown camera has no Transform"; return false; }
            t->position = {static_cast<float>(pose.x), static_cast<float>(pose.y), static_cast<float>(pose.z)};
            t->rotation = quat_from_euler_degrees(static_cast<float>(pose.pitch), static_cast<float>(pose.yaw), 0.0f);
            if (!world.has<ecs::Parent>(flown)) if (scene::LocalToWorld* l = world.get<scene::LocalToWorld>(flown)) l->value = scene::local_matrix(*t);
            world.advance_tick();
            if (!renderer.render_to_image(world, settings, pixels, error)) return false;
            if (f == 0 && st.portals == Portals::On && st.occlusion == Occlusion::Off) row.sun_leak = sunlight_leak(renderer, arc);
            const RenderStats& s = renderer.stats();
            row.portal_culled += s.portal_instances_culled;
            row.occlusion_culled += s.occlusion_culled;
            row.cells = s.portal_cells;
            row.portals = s.portal_portals;
            ++row.frames;
            if (reference.size() <= f) { reference.push_back(pixels); continue; }
            std::uint64_t apart = 0;
            const std::vector<std::uint8_t>& ref = reference[static_cast<std::size_t>(f)];
            for (std::size_t i = 0; i + 3 < pixels.size() && i + 3 < ref.size(); i += 4) if (std::memcmp(&pixels[i], &ref[i], 4) != 0) ++apart;
            if (apart == 0) continue;
            if (row.differing == 0) { row.first_frame = f; row.first_pixels = apart; }
            ++row.differing;
        }
        if (st.portals != Portals::Off || st.occlusion != Occlusion::Off) out.push_back(row);
    }
    return true;
}
}  // namespace jage::renderer
