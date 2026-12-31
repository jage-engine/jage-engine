// The link table of a world: NavLink rows and the door links of the resident chunks, resolved on every profile's mesh (manual 47, "Links").
#include <algorithm>
#include <cmath>

#include "world_impl.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/index.hpp"

using NavLinkKind = jage::navigation::NavLinkKind;
using NavLinkTraverse = jage::navigation::NavLinkTraverse;
using NavPathLink = jage::navigation::NavPathLink;
using NavLink = jage::navigation::NavLink;
using NavLinkEntered = jage::navigation::NavLinkEntered;
using NavLinkLeft = jage::navigation::NavLinkLeft;

JAGE_ENUM(NavLinkKind, {"Jump", 0}, {"Ladder", 1}, {"Teleport", 2}, {"Custom", 3});
JAGE_ENUM(NavLinkTraverse, {"Auto", 0}, {"Script", 1});
JAGE_STRUCT_IMPL(NavPathLink, 1) {
    JAGE_FIELD(from).doc("the stable id of the polygon the link leaves");
    JAGE_FIELD(to).doc("the stable id of the polygon the link reaches");
    JAGE_FIELD(start).range(-1e7, 1e7).doc("where the path enters the link");
    JAGE_FIELD(end).range(-1e7, 1e7).doc("where the path leaves the link");
    JAGE_FIELD(link).doc("the NavLink entity; none for a door link");
    JAGE_FIELD(corner).doc("the path corner the link is entered at; the next corner is where it is left");
    JAGE_FIELD(kind).doc("Jump, Ladder, Teleport or Custom (a door link)");
    JAGE_FIELD(traverse).doc("Auto: navigation carries the agent; Script: the game does and calls complete_link");
}
JAGE_COMPONENT_IMPL(NavLink, 1) {
    b.doc("a link the search may take between two points of the navigation mesh: a row of the link table, resolved again when the tiles under its ends change (manual 47, \"Links\")");
    JAGE_FIELD(start).range(-1e7, 1e7).doc("the start in the entity's space (world space without a Transform)");
    JAGE_FIELD(end).range(-1e7, 1e7).doc("the end in the entity's space (world space without a Transform)");
    JAGE_FIELD(width).range(0, 1000).doc("metres across, perpendicular to start and end in xz: a path enters it at the point of its width nearest the way it comes; 0: a point");
    JAGE_FIELD(cost).range(-1, 1000000).doc("what taking it costs a search; below 0: the distance between its ends times its area's cost");
    JAGE_FIELD(bidirectional).doc("taken from either end; otherwise from start to end only");
    JAGE_FIELD(area).range(1, 63).doc("its area: a query whose area mask leaves it out does not take it, and its cost per metre when cost is below 0");
    JAGE_FIELD(kind).doc("Jump (a parabola), Ladder (a straight climb), Teleport (at once) or Custom (straight, at the agent's speed)");
    JAGE_FIELD(enabled).doc("a disabled link is not in the link table");
    JAGE_FIELD(traverse).doc("Auto: navigation carries the agent over it; Script: the game does and calls Nav.CompleteLink");
}
JAGE_EVENT_IMPL(NavLinkEntered, 1) {
    b.doc("an agent entered a link: its entity, the link (none for a door link), kind, traversal and ends");
    JAGE_FIELD(entity);
    JAGE_FIELD(link);
    JAGE_FIELD(kind);
    JAGE_FIELD(traverse);
    JAGE_FIELD(start);
    JAGE_FIELD(end);
}
JAGE_EVENT_IMPL(NavLinkLeft, 1) {
    b.doc("an agent left a link at its end: its entity, the link (none for a door link) and kind");
    JAGE_FIELD(entity);
    JAGE_FIELD(link);
    JAGE_FIELD(kind);
    JAGE_FIELD(end);
}

namespace jage::navigation {
namespace detail {
namespace {

Vec3 turn(schema::Quat q, Vec3 v) {
    const Vec3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return Vec3{v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z), v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}

Vec3 place(const scene::Transform* t, Vec3 p) {
    if (t == nullptr) return p;
    const Vec3 r = turn(t->rotation, Vec3{p.x * t->scale.x, p.y * t->scale.y, p.z * t->scale.z});
    return Vec3{t->position.x + r.x, t->position.y + r.y, t->position.z + r.z};
}

Vec3 apply(const scene::Mat4& m, Vec3 p) {
    return Vec3{m.at(0, 0) * p.x + m.at(0, 1) * p.y + m.at(0, 2) * p.z + m.at(0, 3), m.at(1, 0) * p.x + m.at(1, 1) * p.y + m.at(1, 2) * p.z + m.at(1, 3),
                m.at(2, 0) * p.x + m.at(2, 1) * p.y + m.at(2, 2) * p.z + m.at(2, 3)};
}

template <typename T> std::uint64_t mix(std::uint64_t h, const T& v) noexcept { return core::xxh64(&v, sizeof v, h); }
std::uint64_t mix(std::uint64_t h, Vec3 v) noexcept {
    const float f[] = {v.x, v.y, v.z};
    return core::xxh64(f, sizeof f, h);
}

void stack_of(const streaming::WorldIndex& index, std::uint32_t chunk, std::uint32_t* out) {
    const std::uint32_t base = index.is_graph(chunk) ? (chunk - index.grid_chunk_count() + 1) * kLayersPerStack : 0;
    out[0] = base;
    out[1] = base + kLayersPerStack;
}

}  // namespace

void door_links(const NavWorld& w, const NavProfile& profile, std::vector<LinkDesc>& out) {
    if (w.index == nullptr) return;
    const streaming::WorldIndex& index = *w.index;
    const std::span<const streaming::PortalRecord> portals = index.portals();
    const float spacing = 2 * profile.radius;
    std::vector<Vec3> points;
    for (std::size_t i = 0; i < portals.size(); ++i) {
        const streaming::PortalRecord& p = portals[i];
        if (p.kind != static_cast<std::uint16_t>(streaming::PortalKind::Door) || !w.unit_tiles.contains(p.from) || !w.unit_tiles.contains(p.to)) continue;
        if (index.is_graph(p.from) && p.from - index.grid_chunk_count() >= kMaxGraphChunks) continue;
        if (index.is_graph(p.to) && p.to - index.grid_chunk_count() >= kMaxGraphChunks) continue;
        const std::span<const float> local = index.portal_vertices(p);
        const schema::Quat q{p.rotation[0], p.rotation[1], p.rotation[2], p.rotation[3]};
        points.clear();
        for (std::size_t k = 0; k + 1 < local.size(); k += 2) {
            const Vec3 r = turn(q, Vec3{local[k], local[k + 1], 0});
            points.push_back(Vec3{p.position[0] + r.x, p.position[1] + r.y, p.position[2] + r.z});
        }
        if (points.empty()) continue;
        // the floor edge: the longest edge whose two ends lie at the lowest height, else the lowest point
        float lowest = points[0].y;
        for (const Vec3& v : points) lowest = std::min(lowest, v.y);
        Vec3 from{}, to{};
        float longest = -1;
        for (std::size_t k = 0; k < points.size(); ++k) {
            const Vec3 a = points[k], b = points[(k + 1) % points.size()];
            if (a.y - lowest > 0.01f || b.y - lowest > 0.01f) continue;
            const float len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y) + (b.z - a.z) * (b.z - a.z));
            if (len > longest) { longest = len; from = a; to = b; }
        }
        if (longest < 0) {
            for (const Vec3& v : points)
                if (v.y == lowest) { from = to = v; break; }
            longest = 0;
        }
        const std::uint32_t count = spacing > 0 ? std::max(1u, static_cast<std::uint32_t>(std::min(longest / spacing, 4096.0f))) : 1u;
        for (std::uint32_t j = 0; j < count; ++j) {
            const float t = (static_cast<float>(j) + 0.5f) / static_cast<float>(count);
            LinkDesc d;
            d.start = d.end = Vec3{from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t, from.z + (to.z - from.z) * t};
            d.cost = 0;
            d.kind = NavLinkKind::Custom;
            d.traverse = NavLinkTraverse::Auto;
            d.bidirectional = true;
            d.ordinal = (static_cast<std::uint64_t>(i) << 20) | j;
            stack_of(index, p.from, d.start_layers);
            stack_of(index, p.to, d.end_layers);
            out.push_back(d);
        }
    }
}

void refresh_links(ecs::World& world, NavWorld& w, bool force) {
    if (w.meshes.empty()) return;
    if (w.link_rows == nullptr) w.link_rows = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<NavLink>()}, {}, {}, {}, false});
    const MeshFrame mf = mesh_frame(world);
    std::vector<LinkDesc>& rows = w.link_descs;
    rows.clear();
    for (ecs::ChunkView& v : w.link_rows->chunks()) {
        const std::span<const NavLink> links = v.get_read<NavLink>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r) || !links[r].enabled) continue;
            const ecs::Entity e = v.entities()[r];
            const NavLink& l = links[r];
            const scene::Transform* t = world.get_read<scene::Transform>(e);
            const ecs::StableId* stable = world.get_read<ecs::StableId>(e);
            const ecs::Entity parent = ecs::parent_of(world, e);
            LinkDesc d;
            d.start = place(t, l.start);
            d.end = place(t, l.end);
            if (parent.valid()) {
                const scene::Mat4 m = scene::world_matrix(world, parent);
                d.start = apply(m, d.start);
                d.end = apply(m, d.end);
            }
            if (mf.shifted && (t != nullptr || parent.valid())) {
                d.start = mf.to_mesh_point(d.start);
                d.end = mf.to_mesh_point(d.end);
            }
            d.width = l.width;
            d.cost = l.cost;
            d.area = static_cast<std::uint8_t>(std::clamp<std::uint32_t>(l.area, 1, 63));
            d.kind = l.kind;
            d.traverse = l.traverse;
            d.bidirectional = l.bidirectional;
            d.stable = stable != nullptr ? stable->value : 0;
            d.entity = e.id();
            rows.push_back(d);
        }
    }
    std::sort(rows.begin(), rows.end(), [](const LinkDesc& a, const LinkDesc& b) { return a.stable != b.stable ? a.stable < b.stable : a.entity < b.entity; });
    std::uint64_t key = mix(core::fnv1a64("jage-nav-links"), static_cast<std::uint64_t>(rows.size()));
    for (const LinkDesc& d : rows) {
        key = mix(mix(key, d.start), d.end);
        const float f[] = {d.width, d.cost};
        key = core::xxh64(f, sizeof f, key);
        const std::uint32_t flags = (std::uint32_t{d.area} << 24) | (static_cast<std::uint32_t>(d.kind) << 16) | (static_cast<std::uint32_t>(d.traverse) << 8) | (d.bidirectional ? 1u : 0u);
        key = mix(mix(mix(key, flags), d.stable), d.entity);
    }
    if (!force && w.links_valid && key == w.links_key) return;
    w.links_key = key;
    w.links_valid = true;
    std::vector<LinkDesc> all;
    std::vector<std::uint64_t> off;
    std::set<std::uint64_t> still_off;
    for (std::uint32_t p = 0; p < w.meshes.size(); ++p) {
        all = rows;
        door_links(w, w.meshes[p]->profile(), all);
        off.clear();
        w.meshes[p]->set_links(all, &off);
        for (const std::uint64_t e : off)
            if (still_off.insert(e).second && !w.warned_links.contains(e))
                core::emit(core::Severity::Warning, "navigation", "link entity " + std::to_string(e) + ": an end lies off the mesh of profile " + std::to_string(p) +
                                                                    " (no polygon within its snap box over a resident tile); the link is inactive until it resolves (manual 47, \"Links\")");
    }
    w.warned_links = std::move(still_off);
}

}  // namespace detail

std::vector<NavLinkEntered> links_entered(const ecs::World& world) {
    const detail::NavWorld* w = detail::find_world(world);
    return w != nullptr ? w->entered : std::vector<NavLinkEntered>{};
}

std::vector<NavLinkLeft> links_left(const ecs::World& world) {
    const detail::NavWorld* w = detail::find_world(world);
    return w != nullptr ? w->left : std::vector<NavLinkLeft>{};
}

}  // namespace jage::navigation
