// source: own, manual 15 "Capability gates"
#include <algorithm>
#include <cmath>

#include "jage/scene/components.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/scene/transform.hpp"

namespace jage::renderer {
namespace {
// What the present pass shows: each channel clamped to 0..1, Rec. 709 luminance.
double shown_luminance(const float* p) {
    const auto c = [](float v) { return std::isfinite(v) ? static_cast<double>(std::clamp(v, 0.0f, 1.0f)) : 0.0; };
    return 0.2126 * c(p[0]) + 0.7152 * c(p[1]) + 0.0722 * c(p[2]);
}
bool clipped(const float* p) { return p[0] >= 1.0f || p[1] >= 1.0f || p[2] >= 1.0f; }
}  // namespace

CoherenceBounds fold_bounds() noexcept {
    CoherenceBounds b;
    b.mean_low = 0.85;
    b.mean_high = 1.15;
    return b;
}

CoherenceBounds post_effects_bounds() noexcept {
    CoherenceBounds b;
    b.clip_rise_pp = 0;
    return b;
}

CoherenceBounds occlusion_bounds() noexcept {
    CoherenceBounds b;
    b.brighten = 0.5;  // an occluded crease gets its indirect light back: up to 0.44 of the mean in the test scene
    return b;
}

CoherenceBounds coherence_bounds_of(const RenderFeatureKey& key) noexcept {
    const std::string_view name = key.key;
    if (name == "lights.cluster_cap") return fold_bounds();
    if (name == "post.effects") return post_effects_bounds();
    if (name == "ao.ssao" || name == "ao.form") return occlusion_bounds();
    CoherenceBounds bounds = key.status == OffStatus::Same ? same_image_bounds() : CoherenceBounds{};
    if (key.off_changes_sky) {
        bounds.mean_low *= bounds.mean_low;
        bounds.mean_high *= bounds.mean_high;
        bounds.removes_light = true;
        bounds.brighten_factor = 1e9;
    }
    return bounds;
}

CoherenceBounds same_image_bounds() noexcept {
    CoherenceBounds b;
    b.black_rise_pp = 0.05;
    b.clip_rise_pp = 0.05;
    b.mean_low = 0.99;
    b.mean_high = 1.01;
    b.keep = 0.95;
    b.leak = 0.02;
    b.tile_black = 0.02;
    b.brighten = 0.02;
    b.brighten_factor = 1.05;
    return b;
}

CoherenceCheck check_coherence(std::span<const float> full, std::span<const float> off, std::uint32_t width, std::uint32_t height, const CoherenceBounds& b) {
    CoherenceCheck c;
    const std::size_t n = static_cast<std::size_t>(width) * height;
    if (width == 0 || height == 0 || width > 65536 || height > 65536 || full.size() != n * 4 || off.size() != n * 4) { c.why = "image size"; c.failed = kRuleFullImage; return c; }
    double sum_full = 0, sum_off = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const float* f = full.data() + i * 4;
        const float* o = off.data() + i * 4;
        for (int k = 0; k < 4; ++k) if (!std::isfinite(o[k])) { ++c.nonfinite; break; }
        for (int k = 0; k < 4; ++k) if (!std::isfinite(f[k])) { ++c.nonfinite_full; break; }
        sum_full += shown_luminance(f);
        sum_off += shown_luminance(o);
        if (clipped(f)) ++c.clipped_full;
        if (clipped(o)) ++c.clipped_off;
    }
    const double mean_full = sum_full / static_cast<double>(n), mean_off = sum_off / static_cast<double>(n);
    c.mean_ratio = mean_full > 0 ? mean_off / mean_full : (mean_off > 0 ? 1e9 : 1);
    const double black = mean_full / 1024.0;
    std::size_t black_full = 0, black_off = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (shown_luminance(full.data() + i * 4) < black) ++black_full;
        if (shown_luminance(off.data() + i * 4) < black) ++black_off;
    }
    const double pct = 100.0 / static_cast<double>(n);
    c.black_rise_pp = (static_cast<double>(black_off) - static_cast<double>(black_full)) * pct;
    c.clip_rise_pp = (static_cast<double>(c.clipped_off) - static_cast<double>(c.clipped_full)) * pct;
    const std::size_t tx = kCoherenceTilesX, ty = kCoherenceTilesY;
    for (std::size_t j = 0; j < ty; ++j)
        for (std::size_t i = 0; i < tx; ++i) {
            const std::size_t x0 = i * width / tx, x1 = (i + 1) * width / tx, y0 = j * height / ty, y1 = (j + 1) * height / ty;
            double tf = 0, to = 0;
            std::size_t bf = 0, bo = 0;
            for (std::size_t y = y0; y < y1; ++y)
                for (std::size_t x = x0; x < x1; ++x) {
                    const std::size_t at = (y * width + x) * 4;
                    const double lf = shown_luminance(full.data() + at), lo = shown_luminance(off.data() + at);
                    tf += lf;
                    to += lo;
                    if (lf < black) ++bf;
                    if (lo < black) ++bo;
                }
            const double count = static_cast<double>((x1 - x0) * (y1 - y0));
            if (count <= 0) continue;
            tf /= count;
            to /= count;
            const double black_share = (static_cast<double>(bo) - static_cast<double>(bf)) / count;
            c.worst_tile_black = std::max(c.worst_tile_black, black_share);
            if (black_share > b.tile_black) ++c.black_tiles;
            if (tf > b.lit_tile * mean_full) {
                ++c.lit_tiles;
                const double kept = to / tf;
                c.worst_kept = std::min(c.worst_kept, kept);
                if (kept < b.keep) ++c.missing_tiles;
                const double rise = mean_full > 0 ? (to - tf) / mean_full : 0;
                if (rise > b.brighten && to > b.brighten_factor * tf) { ++c.bright_tiles; c.worst_bright = std::max(c.worst_bright, rise); }
            } else {
                ++c.dark_tiles;
                const double rise = mean_full > 0 ? to / mean_full : 0;
                c.worst_leak = std::max(c.worst_leak, rise);
                if (rise > b.leak) ++c.leak_tiles;
            }
        }
    std::string why;
    const auto fail = [&](CoherenceRule rule, const std::string& s) { c.failed |= rule; why += why.empty() ? s : "; " + s; };
    if (c.nonfinite_full > 0 || !(mean_full > 0)) fail(kRuleFullImage, "the full image is black or holds " + std::to_string(c.nonfinite_full) + " pixels not finite");
    if (c.nonfinite > 0) fail(kRuleNonfinite, std::to_string(c.nonfinite) + " pixels not finite");
    if (c.black_rise_pp > b.black_rise_pp) fail(kRuleBlack, "black share rises by " + std::to_string(c.black_rise_pp) + " points");
    if (c.mean_ratio < b.mean_low || c.mean_ratio > b.mean_high) fail(kRuleMean, "mean luminance ratio " + std::to_string(c.mean_ratio));
    if (c.clip_rise_pp > b.clip_rise_pp) fail(kRuleClip, "clipped share rises by " + std::to_string(c.clip_rise_pp) + " points");
    if (!b.removes_light && c.missing_tiles > 0) fail(kRuleMissing, std::to_string(c.missing_tiles) + " lit tiles lose light (worst keeps " + std::to_string(c.worst_kept) + ")");
    if (c.leak_tiles > 0) fail(kRuleLeak, std::to_string(c.leak_tiles) + " dark tiles light up (worst " + std::to_string(c.worst_leak) + " of the mean)");
    if (c.bright_tiles > 0) fail(kRuleBrighten, std::to_string(c.bright_tiles) + " lit tiles more than double (worst rise " + std::to_string(c.worst_bright) + " of the mean)");
    if (c.black_tiles > 0) fail(kRuleTileBlack, std::to_string(c.black_tiles) + " tiles turn black (worst " + std::to_string(c.worst_tile_black) + " of a tile)");
    c.pass = why.empty();
    c.why = why;
    return c;
}

bool closed_by_boxes(const schema::Vec3& at, std::span<const RoomBox> boxes) {
    const auto hit = [&](const schema::Vec3& d) {
        for (const RoomBox& b : boxes) {
            const schema::Vec3 lo = b.to_local.transform_point(at);
            const schema::Vec4 ld = b.to_local.transform({d.x, d.y, d.z, 0});
            const float oo[3] = {lo.x, lo.y, lo.z}, dd[3] = {ld.x, ld.y, ld.z}, mn[3] = {b.lo.x, b.lo.y, b.lo.z}, mx[3] = {b.hi.x, b.hi.y, b.hi.z};
            const bool inside = oo[0] >= mn[0] && oo[0] <= mx[0] && oo[1] >= mn[1] && oo[1] <= mx[1] && oo[2] >= mn[2] && oo[2] <= mx[2];
            if (inside) {
                // a mesh holding the point: a room merged into one mesh walls it at the exit, a terrain or a sky dome does not
                const float longest = std::max({b.world_size.x, b.world_size.y, b.world_size.z}), shortest = std::min({b.world_size.x, b.world_size.y, b.world_size.z});
                if (longest > static_cast<float>(kRoomMeshMax) || shortest < static_cast<float>(kRoomMeshMin)) continue;
                double exit = kRoomReach;
                for (int a = 0; a < 3; ++a)
                    if (std::fabs(dd[a]) >= 1e-12f) exit = std::min(exit, ((dd[a] > 0 ? static_cast<double>(mx[a]) : static_cast<double>(mn[a])) - static_cast<double>(oo[a])) / static_cast<double>(dd[a]));
                if (exit < kRoomReach) return true;
                continue;
            }
            double t0 = 0, t1 = kRoomReach;  // d is a unit vector: the parameter is world metres in the box's space as well
            bool through = true;
            for (int a = 0; a < 3 && through; ++a) {
                if (std::fabs(dd[a]) < 1e-12f) { through = oo[a] >= mn[a] && oo[a] <= mx[a]; continue; }
                double ta = (static_cast<double>(mn[a]) - static_cast<double>(oo[a])) / static_cast<double>(dd[a]), tb = (static_cast<double>(mx[a]) - static_cast<double>(oo[a])) / static_cast<double>(dd[a]);
                if (ta > tb) std::swap(ta, tb);
                t0 = std::max(t0, ta);
                t1 = std::min(t1, tb);
                through = t0 <= t1;
            }
            if (through) return true;
        }
        return false;
    };
    for (int x = -1; x <= 1; ++x)
        for (int y = -1; y <= 1; ++y)
            for (int z = -1; z <= 1; ++z) {
                if (x == 0 && y == 0 && z == 0) continue;
                const float n = 1.0f / std::sqrt(static_cast<float>(x * x + y * y + z * z));
                if (!hit({static_cast<float>(x) * n, static_cast<float>(y) * n, static_cast<float>(z) * n})) return false;
            }
    return true;
}

std::vector<ProbelessRoom> probe_less_rooms(Renderer& renderer, const ecs::World& world) {
    struct Point { schema::Vec3 at; std::string what; };
    std::vector<Point> points;
    const auto collect = [&](ecs::TypeId type, std::string_view what) {
        ecs::Query q(const_cast<ecs::World&>(world), ecs::QueryDesc{{type}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) {
            const std::span<const ecs::Entity> ents = v.entities();
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (!v.enabled(row)) continue;
                if (type == ecs::type_id<Light>() && v.get_read<Light>()[row].kind == LightKind::Directional) continue;
                points.push_back({scene::world_of(world, ents[row]).transform_point({0, 0, 0}), std::string(what) + " " + std::to_string(ents[row].id())});
            }
        }
    };
    collect(ecs::type_id<Camera>(), "camera");
    collect(ecs::type_id<Light>(), "light");
    struct ProbeBox { Mat4 to_local; schema::Vec3 centre, extents; };
    std::vector<ProbeBox> probe_boxes;
    ecs::Query pq(const_cast<ecs::World&>(world), ecs::QueryDesc{{ecs::type_id<ReflectionProbe>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : pq.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const ReflectionProbe> ps = v.get_read<ReflectionProbe>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            // the probe's box in the probe's own space: turned and scaled with it
            // a baked probe without its cube lights nothing: a realtime one captures on its own
            if (ps[row].type != ReflectionProbeType::Realtime && !renderer.reflection_probe_captured(ents[row].id())) continue;
            probe_boxes.push_back({scene::world_of(world, ents[row]).inverse(), ps[row].box_offset, {std::fabs(ps[row].box_size.x) / 2, std::fabs(ps[row].box_size.y) / 2, std::fabs(ps[row].box_size.z) / 2}});
        }
    }
    // each renderer as its mesh's box in its own space: a turned wall stays a wall
    std::vector<RoomBox> boxes;
    for (const ExtractedInstance& e : renderer.extracted()) {
        const GpuMesh* mesh = renderer.meshes().mesh(renderer.bound_mesh(e.mesh_key));
        if (mesh == nullptr) continue;
        const auto side = [&](int c, float extent) { return extent * std::sqrt(e.world.m[c * 4] * e.world.m[c * 4] + e.world.m[c * 4 + 1] * e.world.m[c * 4 + 1] + e.world.m[c * 4 + 2] * e.world.m[c * 4 + 2]); };
        const schema::Vec3 size{side(0, mesh->bounds_max.x - mesh->bounds_min.x), side(1, mesh->bounds_max.y - mesh->bounds_min.y), side(2, mesh->bounds_max.z - mesh->bounds_min.z)};
        boxes.push_back({e.world.inverse(), mesh->bounds_min, mesh->bounds_max, size});
    }
    std::vector<ProbelessRoom> out;
    for (const Point& p : points) {
        if (!closed_by_boxes(p.at, boxes)) continue;
        bool covered = false;
        for (const ProbeBox& b : probe_boxes) {
            const schema::Vec3 l = b.to_local.transform_point(p.at);
            covered = covered || (std::fabs(l.x - b.centre.x) <= b.extents.x && std::fabs(l.y - b.centre.y) <= b.extents.y && std::fabs(l.z - b.centre.z) <= b.extents.z);
        }
        if (!covered) out.push_back({p.at, p.what});
    }
    return out;
}

}  // namespace jage::renderer
