// source: boost2013, eastlake2026, own, manual 15 "Cells and portals"

// Cells and portals (manual 15, "Cells and portals"): the graph, each slot's cell, the camera's walk through open portals, debug view 41.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "cull_stage.hpp"
#include "shader_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/streaming/index.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr std::uint32_t kNone = 0xFFFFFFFFu;
constexpr std::uint32_t kMaxDepth = 16, kArena = 256;
constexpr float kNearAperture = 0.25f;  // the eye this close to an aperture's plane sees the cell behind it whole
constexpr float kPlanarity = 0.001f;    // an aperture's points lie this close to its plane
constexpr float kMatch = 0.001f;        // a streamed door an authored portal covers: the same points this close
constexpr float kSideProbes[] = {0.01f, 0.05f, 0.1f, 0.25f, 0.5f, 1.0f};  // how far past an authored portal its cells are looked for

using V3 = std::array<float, 3>;
V3 sub(const V3& a, const V3& b) noexcept { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
float dot(const V3& a, const V3& b) noexcept { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
V3 cross(const V3& a, const V3& b) noexcept { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
V3 v3(const schema::Vec3& v) noexcept { return {v.x, v.y, v.z}; }
std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept { return (h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))) * 0x100000001B3ull; }

// an oriented box: local = axes * (p - centre), inside where every |local| <= half
struct Cell {
    std::uint64_t id = 0;
    std::array<float, 9> axes{1, 0, 0, 0, 1, 0, 0, 0, 1};
    V3 centre{}, half{}, lo{}, hi{};
    bool shown = false;  // a refused portal names it: never hidden
    bool operator==(const Cell&) const = default;
};
V3 local_of(const Cell& c, const V3& p) noexcept {
    const V3 d = sub(p, c.centre);
    return {c.axes[0] * d[0] + c.axes[1] * d[1] + c.axes[2] * d[2], c.axes[3] * d[0] + c.axes[4] * d[1] + c.axes[5] * d[2], c.axes[6] * d[0] + c.axes[7] * d[1] + c.axes[8] * d[2]};
}
bool holds(const Cell& c, const V3& p) noexcept {
    const V3 q = local_of(c, p);
    return std::fabs(q[0]) <= c.half[0] && std::fabs(q[1]) <= c.half[1] && std::fabs(q[2]) <= c.half[2];
}
bool holds_box(const Cell& c, const float lo[3], const float hi[3]) noexcept {
    for (std::uint32_t k = 0; k < 8; ++k)
        if (!holds(c, {(k & 1) != 0 ? hi[0] : lo[0], (k & 2) != 0 ? hi[1] : lo[1], (k & 4) != 0 ? hi[2] : lo[2]})) return false;
    return true;
}
bool meets_box(const Cell& c, const float lo[3], const float hi[3]) noexcept {
    for (int k = 0; k < 3; ++k) if (hi[k] < c.lo[static_cast<std::size_t>(k)] || lo[k] > c.hi[static_cast<std::size_t>(k)]) return false;
    return true;
}
// the world box of an oriented box from its local-to-world linear part (columns) and centre
void bound(Cell& c, const std::array<float, 9>& to_world) noexcept {
    for (int a = 0; a < 3; ++a) {
        const float e = std::fabs(to_world[static_cast<std::size_t>(a)]) * c.half[0] + std::fabs(to_world[static_cast<std::size_t>(3 + a)]) * c.half[1] + std::fabs(to_world[static_cast<std::size_t>(6 + a)]) * c.half[2];
        c.lo[static_cast<std::size_t>(a)] = c.centre[static_cast<std::size_t>(a)] - e;
        c.hi[static_cast<std::size_t>(a)] = c.centre[static_cast<std::size_t>(a)] + e;
    }
}

struct Portal {
    std::uint32_t a = kNone, b = kNone, count = 0;  // a node of a cell, or kNone for the outside
    std::array<V3, OcclusionGraph::kMaxPoints> points{};
    V3 normal{};       // from a toward b
    float offset = 0;  // the plane: dot(normal, p) + offset
    bool open = true;
    bool authored = false, sunlight_passes = true;
    std::uint64_t entity = 0;
    bool operator==(const Portal&) const = default;
};
// The plane of a convex planar polygon; false with the reason otherwise.
bool polygon_plane(const std::array<V3, OcclusionGraph::kMaxPoints>& p, std::uint32_t n, V3& normal, float& offset, std::string& why) {
    if (n < 3 || n > OcclusionGraph::kMaxPoints) { why = std::to_string(n) + " points (3 to 8)"; return false; }
    V3 nn{0, 0, 0}, centre{0, 0, 0};
    for (std::uint32_t i = 0; i < n; ++i) {
        const V3& a = p[i];
        const V3& b = p[(i + 1) % n];
        nn[0] += (a[1] - b[1]) * (a[2] + b[2]);
        nn[1] += (a[2] - b[2]) * (a[0] + b[0]);
        nn[2] += (a[0] - b[0]) * (a[1] + b[1]);
        for (int k = 0; k < 3; ++k) centre[static_cast<std::size_t>(k)] += a[static_cast<std::size_t>(k)] / static_cast<float>(n);
    }
    const float len = std::sqrt(dot(nn, nn));
    if (!(len > 1e-9f) || !std::isfinite(len)) { why = "no area"; return false; }
    normal = {nn[0] / len, nn[1] / len, nn[2] / len};
    offset = -dot(normal, centre);
    if (!std::isfinite(offset)) { why = "invalid plane"; return false; }
    for (std::uint32_t i = 0; i < n; ++i) if (std::fabs(dot(normal, p[i]) + offset) > kPlanarity) { why = "not planar"; return false; }
    for (std::uint32_t i = 0; i < n; ++i) {
        const V3 e0 = sub(p[(i + 1) % n], p[i]), e1 = sub(p[(i + 2) % n], p[(i + 1) % n]);
        if (dot(cross(e0, e1), normal) < -1e-6f) { why = "not convex"; return false; }
    }
    return true;
}
V3 centroid(const Portal& p) noexcept {
    V3 c{0, 0, 0};
    for (std::uint32_t i = 0; i < p.count; ++i) for (int k = 0; k < 3; ++k) c[static_cast<std::size_t>(k)] += p.points[i][static_cast<std::size_t>(k)] / static_cast<float>(p.count);
    return c;
}
std::uint32_t cell_at(const std::vector<Cell>& cells, const V3& p, bool& ambiguous) noexcept {
    std::uint32_t at = kNone;
    for (std::uint32_t i = 0; i < cells.size(); ++i) if (holds(cells[i], p)) {
        if (at != kNone) { ambiguous = true; break; }
        at = i;
    }
    return at;
}
// the same opening: as many points, each within kMatch of one of the other's
bool same_opening(const Portal& x, const Portal& y) noexcept {
    if (x.count != y.count) return false;
    for (std::uint32_t i = 0; i < x.count; ++i) {
        bool found = false;
        for (std::uint32_t j = 0; j < y.count && !found; ++j) { const V3 d = sub(x.points[i], y.points[j]); found = dot(d, d) <= kMatch * kMatch; }
        if (!found) return false;
    }
    return true;
}

// a view rectangle in normalised device coordinates
struct Rect { float x0 = 1, y0 = 1, x1 = -1, y1 = -1; };
bool empty(const Rect& r) noexcept { return r.x0 > r.x1 || r.y0 > r.y1; }
bool contains(const Rect& outer, const Rect& inner) noexcept { return !empty(outer) && inner.x0 >= outer.x0 && inner.x1 <= outer.x1 && inner.y0 >= outer.y0 && inner.y1 <= outer.y1; }
Rect unite(const Rect& a, const Rect& b) noexcept {
    if (empty(a)) return b;
    if (empty(b)) return a;
    return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
}

using Plane = std::array<float, 4>;
Plane normalised(Plane p) noexcept {
    const float l = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    if (l > 0) for (float& v : p) v /= l;
    return p;
}
// the planes through the eye and a rectangle's edges, from the view-projection's rows (the frustum's form): left, right, bottom, top
std::array<Plane, 4> rect_planes(const Mat4& vp, const Rect& r) noexcept {
    std::array<Plane, 4> out{};
    for (int c = 0; c < 4; ++c) {
        const std::size_t k = static_cast<std::size_t>(c);
        const float x = vp.at(0, c), y = vp.at(1, c), w = vp.at(3, c);
        out[0][k] = x - r.x0 * w;
        out[1][k] = r.x1 * w - x;
        out[2][k] = y - r.y0 * w;
        out[3][k] = r.y1 * w - y;
    }
    for (Plane& p : out) p = normalised(p);
    return out;
}
float distance(const Plane& p, const V3& v) noexcept { return ((p[0] * v[0] + p[1] * v[1]) + p[2] * v[2]) + p[3]; }

// Sutherland and Hodgman: the polygon in front of every plane, at most 8 + 6 points
std::uint32_t clip(std::array<V3, 16>& poly, std::uint32_t n, const Plane* planes, std::uint32_t count) noexcept {
    std::array<V3, 16> out{};
    for (std::uint32_t k = 0; k < count && n != 0; ++k) {
        std::uint32_t m = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const V3& a = poly[i];
            const V3& b = poly[(i + 1) % n];
            const float da = distance(planes[k], a), db = distance(planes[k], b);
            if (da >= 0 && m < out.size()) out[m++] = a;
            if ((da >= 0) != (db >= 0) && m < out.size()) {
                const float t = da / (da - db);
                out[m++] = {a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t};
            }
        }
        poly = out;
        n = m;
    }
    return n;
}
}  // namespace

struct Renderer::PortalState {
    // set_occlusion_graph's graph: its world, the cells and portals, the refused portals
    std::uint64_t graph_world = 0;
    bool has_graph = false;
    std::vector<Cell> graph_cells;
    std::vector<Portal> graph_portals;
    // the authored components of the world last extracted
    std::uint64_t world = 0, cell_signature = 0, portal_signature = 0;
    bool extracted = false;
    std::vector<Cell> authored_cells;
    struct Authored { std::uint64_t entity = 0; std::uint32_t count = 0; std::array<V3, OcclusionGraph::kMaxPoints> points{}; bool open = true, sunlight_passes = true; };
    std::vector<Authored> authored_portals;
    bool dirty = true, sunlight_dirty = true, invalid_cell = false, invalid_portal = false, invalid_graph = false;
    std::set<std::uint64_t> breached;
    std::vector<bool> sunlit;
    // the merged graph in world space; per node (the cells, then the outside) its portals
    std::vector<Cell> cells;
    std::vector<Portal> portals;
    std::vector<std::vector<std::uint32_t>> node_portals;
    void flood() {
        const auto outside = static_cast<std::uint32_t>(cells.size());
        sunlit.assign(cells.size() + 1, false);
        std::vector<std::uint32_t> queue{outside};
        sunlit[outside] = true;
        for (std::size_t i = 0; i < queue.size(); ++i) {
            for (const auto index : node_portals[queue[i]]) {
                const Portal& p = portals[index];
                if (!p.open || !p.sunlight_passes) continue;
                const auto a = p.a == kNone ? outside : p.a, b = p.b == kNone ? outside : p.b;
                const auto next = queue[i] == a ? b : a;
                if (sunlit[next]) continue;
                sunlit[next] = true;
                queue.push_back(next);
            }
        }
        sunlight_dirty = false;
    }
    // the render-space copy and its serial: a new serial gives every slot its cell again
    schema::Vec3 origin{};
    bool placed = false, portals_placed = false;
    std::vector<Cell> rcells;
    std::vector<Portal> rportals;
    std::uint64_t serial = 0;
    // the last walk: per node its state and rectangle, the view it used
    std::vector<std::uint32_t> states;
    std::vector<Rect> rects;
    Mat4 view_projection;
    std::set<std::uint64_t> warned;
    // the entities whose portal the last merge refused: each is named once while it stays refused
    std::set<std::uint64_t> refused;
    PostProgram* view = nullptr;
    std::uint32_t view_slot = 0;
    bool view_failed = false;
};
void Renderer::PortalStateFree::operator()(PortalState* s) const noexcept { delete s; }

void Renderer::invalidate_sun_seal(const ecs::World& world) {
    if (!portals_) portals_.reset(new PortalState);
    portals_->breached.insert(world.id());
    sun_sealed_ = false;
    if (portals_->world == world.id() && !portals_->cells.empty()) sun_history_stale_ = true;
}

void Renderer::set_occlusion_graph(const ecs::World& world, OcclusionGraph graph) {
    if (!portals_) portals_.reset(new PortalState);
    PortalState& P = *portals_;
    // the same world's shut doors: a new graph's door on the same aperture stays shut
    std::vector<Portal> shut;
    if (P.graph_world == world.id()) for (const Portal& p : P.graph_portals) if (!p.open && p.count != 0) shut.push_back(p);
    P.breached.erase(world.id());
    P.graph_world = world.id();
    P.has_graph = !graph.cells.empty() || !graph.portals.empty();
    P.graph_cells.clear();
    P.graph_portals.clear();
    for (const OcclusionGraph::Cell& g : graph.cells) {
        Cell c;
        c.id = g.id;
        const V3 lo = v3(g.lo), hi = v3(g.hi);
        for (std::size_t k = 0; k < 3; ++k) { c.centre[k] = (lo[k] + hi[k]) * 0.5f; c.half[k] = (hi[k] - lo[k]) * 0.5f; }
        if (!(c.half[0] >= 0 && c.half[1] >= 0 && c.half[2] >= 0)) {
            core::emit(core::Severity::Error, "renderer", "occlusion graph: cell " + std::to_string(P.graph_cells.size()) + " has a box with its minimum past its maximum; it is shown whole");
            c.half = {0, 0, 0};
            c.shown = true;
        }
        bound(c, {1, 0, 0, 0, 1, 0, 0, 0, 1});
        P.graph_cells.push_back(c);
    }
    const auto cells = static_cast<std::uint32_t>(P.graph_cells.size());
    for (std::size_t i = 0; i < graph.portals.size(); ++i) {
        const OcclusionGraph::Portal& g = graph.portals[i];
        Portal p;
        p.a = g.a;
        p.b = g.b;
        p.open = g.open;
        p.sunlight_passes = g.sunlight_passes;
        p.count = std::min(g.count, OcclusionGraph::kMaxPoints);
        for (std::uint32_t k = 0; k < p.count; ++k) p.points[k] = v3(g.points[k]);
        std::string why;
        if ((g.a != OcclusionGraph::kOutside && g.a >= cells) || (g.b != OcclusionGraph::kOutside && g.b >= cells)) why = "names a cell the graph does not have";
        else if (g.a == g.b) why = "joins a cell to itself";
        else if (g.count > OcclusionGraph::kMaxPoints) why = std::to_string(g.count) + " points (3 to 8)";
        else (void)polygon_plane(p.points, p.count, p.normal, p.offset, why);
        if (!why.empty()) {
            core::emit(core::Severity::Error, "renderer", "occlusion graph: portal " + std::to_string(i) + " " + why + "; the cells it names are shown whole");
            for (const std::uint32_t side : {g.a, g.b}) if (side < cells) P.graph_cells[side].shown = true;
            p.count = 0;  // kept in place so set_portal_open's numbers stay the caller's
        } else {
            // the normal from a toward b: b's cell lies in front of the plane, or a's behind it
            const V3 c = centroid(p);
            const float probe = 0.05f;
            bool flip = false;
            const V3 front{c[0] + p.normal[0] * probe, c[1] + p.normal[1] * probe, c[2] + p.normal[2] * probe};
            if (p.b != kNone) flip = !holds(P.graph_cells[p.b], front) && dot(p.normal, sub(P.graph_cells[p.b].centre, c)) < 0;
            else flip = holds(P.graph_cells[p.a], front) || dot(p.normal, sub(P.graph_cells[p.a].centre, c)) > 0;
            if (flip) { p.normal = {-p.normal[0], -p.normal[1], -p.normal[2]}; p.offset = -p.offset; }
            for (const Portal& q : shut) if (same_opening(p, q)) p.open = false;
        }
        P.graph_portals.push_back(p);
    }
    P.dirty = true;
}

bool Renderer::set_portal_open(const ecs::World& world, std::uint32_t portal, bool open) {
    if (!portals_ || portals_->graph_world != world.id() || portal >= portals_->graph_portals.size()) return false;
    PortalState& P = *portals_;
    if (P.graph_portals[portal].open == open) return true;
    P.sunlight_dirty = true;
    P.graph_portals[portal].open = open;
    // the merged lists hold the streamed portals first, in order, unless an authored portal covers one
    for (Portal& p : P.portals)
        if (!p.authored && p.entity == portal) { p.open = open; for (Portal& q : P.rportals) if (!q.authored && q.entity == portal) q.open = open; }
    return true;
}

void Renderer::portals_extract(ecs::World& world, const RenderSettings& settings) {
    if (!portals_) portals_.reset(new PortalState);
    PortalState& P = *portals_;
    if (settings.portals == Portals::Off) return;
    if (P.world != world.id() || !P.extracted) { P.world = world.id(); P.extracted = true; P.sunlight_dirty = true; P.cell_signature = P.portal_signature = ~0ull; P.dirty = true; }
    // the authored components: read again when a chunk of them changed, moved, came or went
    ecs::Query cq(world, ecs::QueryDesc{{ecs::type_id<OcclusionCell>(), ecs::type_id<scene::LocalToWorld>()}, {}, {}, {}, false});
    std::uint64_t cs = 0x51u;
    for (ecs::ChunkView& v : cq.chunks()) cs = mix(mix(mix(mix(mix(cs, v.chunk_serial()), v.count), v.write_stamp(ecs::type_id<OcclusionCell>())), v.write_stamp(ecs::type_id<scene::LocalToWorld>())), v.enabled_stamp());
    if (cs != P.cell_signature) {
        P.cell_signature = cs;
        P.authored_cells.clear();
        P.invalid_cell = false;
        for (ecs::ChunkView& v : cq.chunks()) {
            const std::span<const OcclusionCell> cells = v.get_read<OcclusionCell>();
            const std::span<const scene::LocalToWorld> m = v.get_read<scene::LocalToWorld>();
            const std::span<const ecs::Entity> ents = v.entities();
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (!v.enabled(row)) { P.invalid_cell = true; continue; }
                const scene::Mat4& w = m[row].value;
                Cell c;
                c.id = ents[row].id();
                c.centre = {w.at(0, 3), w.at(1, 3), w.at(2, 3)};
                const auto half = cells[row].half_extents;
                if (!(half.x > 0 && half.y > 0 && half.z > 0)) P.invalid_cell = true;
                c.half = {std::fabs(cells[row].half_extents.x), std::fabs(cells[row].half_extents.y), std::fabs(cells[row].half_extents.z)};
                // world to local: the inverse of the linear part, scale and shear included
                const std::array<float, 9> to_world{w.at(0, 0), w.at(1, 0), w.at(2, 0), w.at(0, 1), w.at(1, 1), w.at(2, 1), w.at(0, 2), w.at(1, 2), w.at(2, 2)};
                const V3 c0{to_world[0], to_world[1], to_world[2]}, c1{to_world[3], to_world[4], to_world[5]}, c2{to_world[6], to_world[7], to_world[8]};
                const float det = dot(c0, cross(c1, c2));
                if (!(std::fabs(det) > 1e-12f) || !std::isfinite(det)) { P.invalid_cell = true; continue; }
                const V3 r0 = cross(c1, c2), r1 = cross(c2, c0), r2 = cross(c0, c1);
                for (std::size_t k = 0; k < 3; ++k) { c.axes[k] = r0[k] / det; c.axes[3 + k] = r1[k] / det; c.axes[6 + k] = r2[k] / det; }
                bound(c, to_world);
                P.authored_cells.push_back(c);
            }
        }
        P.dirty = true;
    }
    ecs::Query pq(world, ecs::QueryDesc{{ecs::type_id<OcclusionPortal>(), ecs::type_id<scene::LocalToWorld>()}, {}, {}, {}, false});
    std::uint64_t ps = 0x52u;
    for (ecs::ChunkView& v : pq.chunks()) ps = mix(mix(mix(mix(mix(ps, v.chunk_serial()), v.count), v.write_stamp(ecs::type_id<OcclusionPortal>())), v.write_stamp(ecs::type_id<scene::LocalToWorld>())), v.enabled_stamp());
    if (ps != P.portal_signature) {
        P.portal_signature = ps;
        P.authored_portals.clear();
        P.invalid_portal = false;
        for (ecs::ChunkView& v : pq.chunks()) {
            const std::span<const OcclusionPortal> portals = v.get_read<OcclusionPortal>();
            const std::span<const scene::LocalToWorld> m = v.get_read<scene::LocalToWorld>();
            const std::span<const ecs::Entity> ents = v.entities();
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (!v.enabled(row)) { P.invalid_portal = true; continue; }
                const scene::Mat4& w = m[row].value;
                const OcclusionPortal& op = portals[row];
                PortalState::Authored a;
                a.entity = ents[row].id();
                a.open = op.open;
                a.sunlight_passes = op.sunlight_passes;
                std::array<schema::Vec2, OcclusionGraph::kMaxPoints> local{};
                std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(op.points.size(), OcclusionGraph::kMaxPoints + 1));
                if (n == 2) {
                    const schema::Vec2 p0 = op.points[0], p1 = op.points[1];
                    local[0] = {p0.x, p0.y}; local[1] = {p1.x, p0.y}; local[2] = {p1.x, p1.y}; local[3] = {p0.x, p1.y};
                    n = 4;
                } else {
                    for (std::uint32_t k = 0; k < std::min(n, OcclusionGraph::kMaxPoints); ++k) local[k] = op.points[k];
                }
                a.count = n;
                for (std::uint32_t k = 0; k < std::min(n, OcclusionGraph::kMaxPoints); ++k) {
                    const float x = local[k].x, y = local[k].y;
                    a.points[k] = {w.at(0, 0) * x + w.at(0, 1) * y + w.at(0, 3), w.at(1, 0) * x + w.at(1, 1) * y + w.at(1, 3), w.at(2, 0) * x + w.at(2, 1) * y + w.at(2, 3)};
                }
                P.authored_portals.push_back(a);
            }
        }
        P.dirty = true;
    }
    if (P.dirty) {
        P.dirty = false;
        std::vector<Cell> cells;
        std::vector<Portal> portals;
        const bool streamed = P.has_graph && P.graph_world == world.id();
        if (streamed) cells = P.graph_cells;
        cells.insert(cells.end(), P.authored_cells.begin(), P.authored_cells.end());
        bool ambiguous = false;
        std::vector<Portal> authored;
        std::set<std::uint64_t> refused;
        for (const PortalState::Authored& a : P.authored_portals) {
            Portal p;
            p.authored = true;
            p.entity = a.entity;
            p.open = a.open;
            p.sunlight_passes = a.sunlight_passes;
            p.count = std::min(a.count, OcclusionGraph::kMaxPoints);
            p.points = a.points;
            std::string why;
            if (a.count > OcclusionGraph::kMaxPoints) why = std::to_string(a.count) + " points (2 to 8)";
            else if (polygon_plane(p.points, p.count, p.normal, p.offset, why)) {
                // its cells: the first cell a little past each side of its plane
                const V3 c = centroid(p);
                std::uint32_t front = kNone, back = kNone;
                for (const float t : kSideProbes) {
                    if (front == kNone) front = cell_at(cells, {c[0] + p.normal[0] * t, c[1] + p.normal[1] * t, c[2] + p.normal[2] * t}, ambiguous);
                    if (back == kNone) back = cell_at(cells, {c[0] - p.normal[0] * t, c[1] - p.normal[1] * t, c[2] - p.normal[2] * t}, ambiguous);
                }
                if (front == back) why = front == kNone ? "has no cell on either side within 1 m" : "has the same cell on both sides";
                p.a = back;
                p.b = front;
            }
            if (!why.empty()) {
                refused.insert(a.entity);
                if (!P.refused.contains(a.entity)) core::emit(core::Severity::Error, "renderer", "OcclusionPortal of entity " + std::to_string(a.entity) + " " + why + "; the cells beside it are shown whole");
                const V3 c = centroid(p);
                for (const float t : {-0.25f, 0.25f}) if (const std::uint32_t at = cell_at(cells, {c[0] + p.normal[0] * t, c[1] + p.normal[1] * t, c[2] + p.normal[2] * t}, ambiguous); at != kNone) cells[at].shown = true;
                continue;
            }
            authored.push_back(p);
        }
        P.refused = std::move(refused);
        if (streamed) {
            for (std::uint32_t i = 0; i < P.graph_portals.size(); ++i) {
                Portal p = P.graph_portals[i];
                if (p.count == 0) continue;
                // an authored portal on a streamed door's opening is that door: the component's state governs it
                if (std::any_of(authored.begin(), authored.end(), [&](const Portal& q) { return same_opening(p, q); })) continue;
                p.entity = i;
                portals.push_back(p);
            }
        }
        portals.insert(portals.end(), authored.begin(), authored.end());
        const bool cells_changed = cells != P.cells;
        if (cells_changed || portals != P.portals) P.sunlight_dirty = true;
        P.invalid_graph = ambiguous || P.invalid_cell || P.invalid_portal || !P.refused.empty();
        if (streamed) for (const Portal& p : P.graph_portals) if (!p.count) P.invalid_graph = true;
        for (const Cell& c : cells) {
            if (c.shown) P.invalid_graph = true;
            for (std::size_t k = 0; k < 3; ++k)
                if (!(c.half[k] > 0) || !std::isfinite(c.lo[k]) || !std::isfinite(c.hi[k])) P.invalid_graph = true;
        }
        P.node_portals.assign(cells.size() + 1, {});
        const auto outside = static_cast<std::uint32_t>(cells.size());
        for (std::uint32_t i = 0; i < portals.size(); ++i) {
            P.node_portals[portals[i].a == kNone ? outside : portals[i].a].push_back(i);
            P.node_portals[portals[i].b == kNone ? outside : portals[i].b].push_back(i);
        }
        // a door's state or a moved portal leaves every slot's cell; another cell set gives each slot its cell again
        if (cells_changed) P.placed = false;
        P.cells = std::move(cells);
        P.portals = std::move(portals);
        P.portals_placed = false;
    }
    const V3 o{render_origin_.x, render_origin_.y, render_origin_.z};
    if (!P.placed || P.origin.x != render_origin_.x || P.origin.y != render_origin_.y || P.origin.z != render_origin_.z) {
        P.origin = render_origin_;
        P.rcells = P.cells;
        for (Cell& c : P.rcells) { c.centre = sub(c.centre, o); c.lo = sub(c.lo, o); c.hi = sub(c.hi, o); }
        P.placed = true;
        P.portals_placed = false;
        ++P.serial;
    }
    if (!P.portals_placed) {
        P.rportals = P.portals;
        for (Portal& p : P.rportals) { for (std::uint32_t k = 0; k < p.count; ++k) p.points[k] = sub(p.points[k], o); p.offset += dot(p.normal, o); }
        P.portals_placed = true;
    }
}

// A slot's cell: the one cell its box lies wholly in, the outside where it meets none, else none (drawn whatever the walk says).
std::uint32_t Renderer::portal_room(const float lo[3], const float hi[3]) const noexcept {
    if (!portals_ || portals_->rcells.empty()) return cull::kRoomNone;
    const std::vector<Cell>& cells = portals_->rcells;
    for (std::size_t i = 0; i < 3; ++i) if (!std::isfinite(lo[i]) || !std::isfinite(hi[i]) || lo[i] > hi[i]) return cull::kRoomNone;
    std::uint32_t in = kNone;
    bool meets = false;
    for (std::uint32_t i = 0; i < cells.size(); ++i) {
        if (!meets_box(cells[i], lo, hi)) continue;
        meets = true;
        if (!holds_box(cells[i], lo, hi)) return cull::kRoomNone;
        if (in != kNone) return cull::kRoomNone;
        in = i;
    }
    if (in != kNone) return in;
    return meets ? cull::kRoomNone : cull::kRoomOutside;
}

std::uint64_t Renderer::portal_serial() const noexcept { return portals_ ? portals_->serial : 0; }

// The walk (manual 15, "Cells and portals"): from the eye's cell through the open portals facing it, the view narrowed to each
// aperture's rectangle; the frame words take per node its state and the planes of the union of the rectangles it was reached through.
void Renderer::portal_walk(const RenderSettings& settings, const Mat4& vp, std::vector<std::uint32_t>& frame) {
    sun_sealed_ = false;
    frame[cull::kFRooms] = 0;
    frame[cull::kFRoomsAt] = static_cast<std::uint32_t>(frame.size());
    if (!portals_) return;
    PortalState& P = *portals_;
    const auto cells = static_cast<std::uint32_t>(P.rcells.size());
    stats_.portal_cells = cells;
    stats_.portal_portals = static_cast<std::uint32_t>(P.rportals.size());
    stats_.portal_portals_open = static_cast<std::uint32_t>(std::count_if(P.rportals.begin(), P.rportals.end(), [](const Portal& p) { return p.open; }));
    P.states.assign(cells + 1, cull::kRoomWhole);
    P.rects.assign(cells + 1, Rect{});
    P.view_projection = vp;
    if (settings.portals == Portals::Off || cells == 0 || capturing_ || camera_.camera.orthographic) { stats_.portal_cells_visible = cells; return; }
    const core::ScopedZone zone("portal-walk", "renderer");
    const std::int64_t start = platform::monotonic_ns();
    if (P.sunlight_dirty) {
        P.flood();
        sun_history_stale_ = true;
    }
    const V3 eye{cull::fw(frame.data(), cull::kFEye), cull::fw(frame.data(), cull::kFEye + 1), cull::fw(frame.data(), cull::kFEye + 2)};
    const std::uint32_t outside = cells;
    std::uint32_t at_eye = outside;
    bool sealed = frame_world_ && frame_world_->id() == P.world && !settings.freeze_culling && !P.invalid_graph && !P.breached.contains(P.world) && cull_->uncertain_rooms == 0;
    for (std::uint32_t i = 0; i < cells; ++i) if (holds(P.rcells[i], eye)) {
        if (at_eye != outside) { sealed = false; break; }
        at_eye = i;
    }
    if (sealed && at_eye != outside) {
        for (const float v : vp.m) if (!std::isfinite(v)) sealed = false;
        const ecs::QueryDesc missing{{}, {ecs::type_id<scene::LocalToWorld>()}, {ecs::type_id<OcclusionCell>(), ecs::type_id<OcclusionPortal>()}, {}, true};
        if (ecs::Query(*frame_world_, missing).any()) sealed = false;
    }
    const auto checked = platform::monotonic_ns();
    std::fill(P.states.begin(), P.states.end(), cull::kRoomHidden);
    P.states[at_eye] = cull::kRoomWhole;
    Plane near_plane{}, far_plane{};
    for (int c = 0; c < 4; ++c) { near_plane[static_cast<std::size_t>(c)] = vp.at(2, c); far_plane[static_cast<std::size_t>(c)] = vp.at(3, c) - vp.at(2, c); }
    near_plane = normalised(near_plane);
    far_plane = normalised(far_plane);
    struct Step { std::uint32_t node; Rect rect; std::uint32_t depth; };
    std::array<Step, kArena + 1> stack{};
    std::uint32_t top = 0, steps = 0;
    bool overflow = false;
    stack[top++] = {at_eye, Rect{-1, -1, 1, 1}, 0};
    std::vector<Rect> entered(P.rportals.size() * 2);  // per portal and direction the union of the rectangles it was entered with
    while (top > 0 && !overflow) {
        const Step s = stack[--top];
        const std::array<Plane, 4> sides = rect_planes(vp, s.rect);
        const Plane planes[6] = {sides[0], sides[1], sides[2], sides[3], near_plane, far_plane};
        for (const std::uint32_t pi : P.node_portals[s.node]) {
            const Portal& p = P.rportals[pi];
            const float distance_to_eye = dot(p.normal, eye) + p.offset;
            if (!(std::fabs(distance_to_eye) > kNearAperture)) sealed = false;
            if (!p.open) continue;
            const std::uint32_t a = p.a == kNone ? outside : p.a, b = p.b == kNone ? outside : p.b;
            const bool forward = a == s.node;
            const std::uint32_t to = forward ? b : a;
            // the eye on the side it walks from, or in the aperture's plane
            const float side = (forward ? 1.0f : -1.0f) * distance_to_eye;
            if (side >= kNearAperture) continue;
            const bool doorway = std::fabs(side) < kNearAperture;
            Rect next = s.rect;
            if (!doorway) {
                std::array<V3, 16> poly{};
                for (std::uint32_t k = 0; k < p.count; ++k) poly[k] = p.points[k];
                const std::uint32_t n = clip(poly, p.count, planes, 6);
                if (n == 0) continue;
                Rect r;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const V3& q = poly[k];
                    const float x = ((vp.at(0, 0) * q[0] + vp.at(0, 1) * q[1]) + vp.at(0, 2) * q[2]) + vp.at(0, 3);
                    const float y = ((vp.at(1, 0) * q[0] + vp.at(1, 1) * q[1]) + vp.at(1, 2) * q[2]) + vp.at(1, 3);
                    const float w = std::max(((vp.at(3, 0) * q[0] + vp.at(3, 1) * q[1]) + vp.at(3, 2) * q[2]) + vp.at(3, 3), 1e-6f);
                    r = unite(r, Rect{x / w, y / w, x / w, y / w});
                }
                next = {std::max(r.x0, s.rect.x0), std::max(r.y0, s.rect.y0), std::min(r.x1, s.rect.x1), std::min(r.y1, s.rect.y1)};
                if (empty(next)) continue;
            }
            Rect& used = entered[static_cast<std::size_t>(pi) * 2 + (forward ? 0u : 1u)];
            if (contains(used, next)) continue;
            used = unite(used, next);
            next = used;
            if (++steps > kArena || s.depth + 1 > kMaxDepth || top >= kArena) { overflow = true; break; }
            if (doorway) P.states[to] = cull::kRoomWhole;
            else if (P.states[to] != cull::kRoomWhole) { P.states[to] = cull::kRoomThrough; P.rects[to] = unite(P.rects[to], next); }
            stack[top++] = {to, next, s.depth + 1};
        }
    }
    const std::uint64_t camera = camera_.entity;
    if (overflow) {
        std::fill(P.states.begin(), P.states.end(), cull::kRoomWhole);
        if (P.warned.insert(camera).second) core::emit(core::Severity::Warning, "renderer", "portal walk: more than " + std::to_string(kMaxDepth) + " portals deep or " + std::to_string(kArena) + " steps from the eye; every cell is shown whole");
    } else {
        P.warned.erase(camera);
    }
    for (std::uint32_t i = 0; i < cells; ++i) if (P.rcells[i].shown && P.states[i] == cull::kRoomHidden) P.states[i] = cull::kRoomWhole;
    frame[cull::kFRooms] = cells + 1;
    frame.resize(frame.size() + static_cast<std::size_t>(cells + 1) * cull::kRoomWords, 0u);
    const auto finalise = platform::monotonic_ns();
    std::uint32_t visible = 0;
    for (std::uint32_t i = 0; i <= cells; ++i) {
        const std::uint32_t at = frame[cull::kFRoomsAt] + i * cull::kRoomWords;
        frame[at] = P.states[i];
        if (P.states[i] != cull::kRoomHidden && P.sunlit[i]) sealed = false;
        if (i < cells && P.states[i] != cull::kRoomHidden) ++visible;
        if (P.states[i] != cull::kRoomThrough) continue;
        const std::array<Plane, 4> planes = rect_planes(vp, P.rects[i]);
        for (std::uint32_t k = 0; k < 4; ++k) for (std::uint32_t c = 0; c < 4; ++c) frame[at + 1 + k * 4 + c] = std::bit_cast<std::uint32_t>(planes[k][c]);
    }
    sun_sealed_ = sealed && !overflow && at_eye != outside;
    const auto end = platform::monotonic_ns();
    stats_.portal_sun_us = static_cast<double>((checked - start) + (end - finalise)) * 1e-3;
    stats_.portal_cells_visible = visible;
    stats_.portal_walk_steps = steps;
    stats_.portal_walk_overflow = overflow;
    stats_.portal_walk_us = static_cast<double>(platform::monotonic_ns() - start) * 1e-3;
}

OcclusionGraph world_index_occlusion_graph(const streaming::WorldIndex& index) {
    OcclusionGraph g;
    std::vector<std::uint32_t> cell_of(index.chunk_count(), OcclusionGraph::kOutside);
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        if (!index.is_graph(c)) continue;
        const streaming::ChunkRecord& r = index.record(c);
        cell_of[c] = static_cast<std::uint32_t>(g.cells.size());
        g.cells.push_back({c, {r.min[0], r.min[1], r.min[2]}, {r.max[0], r.max[1], r.max[2]}});
    }
    for (const streaming::PortalRecord& p : index.portals()) {
        if (p.kind != static_cast<std::uint16_t>(streaming::PortalKind::Door)) continue;
        OcclusionGraph::Portal q;
        q.a = p.from < cell_of.size() ? cell_of[p.from] : OcclusionGraph::kOutside;
        q.b = p.to < cell_of.size() ? cell_of[p.to] : OcclusionGraph::kOutside;
        const std::span<const float> v = index.portal_vertices(p);
        q.count = static_cast<std::uint32_t>(v.size() / 2);
        const schema::Quat rot{p.rotation[0], p.rotation[1], p.rotation[2], p.rotation[3]};
        for (std::uint32_t k = 0; k < std::min(q.count, OcclusionGraph::kMaxPoints); ++k) {
            const schema::Vec3 w = rotate(rot, schema::Vec3{v[k * 2], v[k * 2 + 1], 0});
            q.points[k] = {w.x + p.position[0], w.y + p.position[1], w.z + p.position[2]};
        }
        g.portals.push_back(q);
    }
    return g;
}

std::vector<Renderer::PortalCellView> Renderer::portal_cells() const {
    std::vector<PortalCellView> out;
    if (!portals_) return out;
    const PortalState& P = *portals_;
    for (std::uint32_t i = 0; i < P.rcells.size(); ++i) {
        const Cell& c = P.rcells[i];
        PortalCellView v;
        for (std::size_t k = 0; k < 3; ++k) {
            v.to_local[k * 4] = c.axes[k * 3]; v.to_local[k * 4 + 1] = c.axes[k * 3 + 1]; v.to_local[k * 4 + 2] = c.axes[k * 3 + 2];
            v.to_local[k * 4 + 3] = -(c.axes[k * 3] * c.centre[0] + c.axes[k * 3 + 1] * c.centre[1] + c.axes[k * 3 + 2] * c.centre[2]);
        }
        v.half = c.half;
        v.state = i < P.states.size() ? P.states[i] : cull::kRoomWhole;
        v.id = c.id;
        v.sunlit = P.sunlight_dirty || P.invalid_graph || P.sunlit[i];
        out.push_back(v);
    }
    return out;
}

std::vector<Renderer::PortalView> Renderer::portal_list() const {
    std::vector<PortalView> out;
    if (!portals_) return out;
    for (const Portal& p : portals_->rportals) {
        PortalView v;
        v.a = p.a; v.b = p.b; v.count = p.count; v.open = p.open; v.sunlight_passes = p.sunlight_passes;
        for (std::uint32_t k = 0; k < p.count; ++k) v.points[k] = {p.points[k][0], p.points[k][1], p.points[k][2]};
        out.push_back(v);
    }
    return out;
}

// Debug view 41: per pixel the view ray against the cells' boxes and the portals' polygons, drawn over the lit image.
void Renderer::portals_view(rg::Graph& graph, rg::TextureId color, const RenderSettings& settings) {
    if (!portals_ || portals_->rcells.empty() || !device_.capabilities().storage_buffers_graphics) return;
    PortalState& P = *portals_;
    if (P.view == nullptr && !P.view_failed) {
        std::string error;
        P.view = fullscreen_program("portals_view.slang", "fsPortalsView", r::Format::RGBA16Float, 1, Blend::Premultiplied, error);
        if (P.view == nullptr) { P.view_failed = true; core::emit(core::Severity::Error, "renderer", "portal view: " + error); }
    }
    PostProgram* program = P.view;
    if (program == nullptr || !program_ready_off_frame(*program)) return;
    P.view_slot = program->fs->slot("gPortals");
    // header: the inverse view-projection, the counts; then per cell 16 words, per portal 32
    std::vector<std::uint32_t> words(20, 0u);
    const Mat4 inv = P.view_projection.inverse();
    for (int c = 0; c < 4; ++c) for (int rr = 0; rr < 4; ++rr) words[static_cast<std::size_t>(rr * 4 + c)] = std::bit_cast<std::uint32_t>(inv.at(rr, c));
    const auto cells = static_cast<std::uint32_t>(std::min<std::size_t>(P.rcells.size(), 256));
    const auto portals = static_cast<std::uint32_t>(std::min<std::size_t>(P.rportals.size(), 256));
    words[16] = cells;
    words[17] = portals;
    for (std::uint32_t i = 0; i < cells; ++i) {
        const Cell& c = P.rcells[i];
        for (std::size_t k = 0; k < 9; ++k) words.push_back(std::bit_cast<std::uint32_t>(c.axes[k]));
        for (std::size_t k = 0; k < 3; ++k) words.push_back(std::bit_cast<std::uint32_t>(c.centre[k]));
        for (std::size_t k = 0; k < 3; ++k) words.push_back(std::bit_cast<std::uint32_t>(c.half[k]));
        words.push_back(i < P.states.size() ? P.states[i] : cull::kRoomWhole);
    }
    for (std::uint32_t i = 0; i < portals; ++i) {
        const Portal& p = P.rportals[i];
        words.push_back(p.count);
        words.push_back(p.open ? 1u : 0u);
        for (std::size_t k = 0; k < 3; ++k) words.push_back(std::bit_cast<std::uint32_t>(p.normal[k]));
        words.push_back(std::bit_cast<std::uint32_t>(p.offset));
        for (std::uint32_t k = 0; k < OcclusionGraph::kMaxPoints; ++k) for (std::size_t c = 0; c < 3; ++c) words.push_back(std::bit_cast<std::uint32_t>(k < p.count ? p.points[k][c] : 0.0f));
        words.push_back(0u);
        words.push_back(0u);
    }
    const r::BufferHandle buffer = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4), r::BufferUsage::Storage, "portals-view");
    const std::uint32_t slot = P.view_slot;
    const std::uint32_t width = settings.width, height = settings.height;
    rg::PassDesc p;
    p.name = "portals-view";
    rg::PassAttachment a;
    a.texture = color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    const r::PipelineHandle pipeline = program->pipeline();
    p.execute = [pipeline, slot, buffer, width, height](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        ctx.list.set_pipeline(pipeline);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot, buffer, 0);
        const float push[4] = {static_cast<float>(width), static_cast<float>(height), 0, 0};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

}  // namespace jage::renderer
