// The queries: an own nearest-polygon collector, an own A* ordered by stable ids over the sorted chains and the link table, Detour's
// raycast and straight path on sorted chains, an own area-weighted sampler (manual 47, "Queries", "Links").
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "mesh_impl.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"

namespace jage::navigation {
namespace {

using detail::AreaFilter;

constexpr float kHeuristicScale = 0.999f;
constexpr int kMaxRayPolygons = 256;

struct Node {
    std::uint64_t id = 0;
    dtPolyRef ref = 0;
    std::uint32_t parent = ~0u;
    float pos[3] = {0, 0, 0};
    float cost = 0, total = 0, h = 0;
    std::uint32_t link = ~0u;  // the link it was reached by, ~0u through a portal
    std::uint8_t state = 0;  // 1 open, 2 closed
    bool expanded = false;   // was closed once, so other nodes may have it as parent
};

struct HeapItem {
    float total;
    std::uint64_t id;
    std::uint32_t node;
};
bool heap_after(const HeapItem& a, const HeapItem& b) { return a.total != b.total ? a.total > b.total : a.id > b.id; }

// Scratch per thread: the Detour query object and the search's pools, made again only for another mesh or a larger node budget.
struct Scratch {
    std::uint64_t serial = 0;
    dtNavMeshQuery* query = nullptr;
    std::vector<Node> nodes;
    std::vector<std::uint32_t> table;  // open addressing on stable id, ~0u empty
    std::vector<HeapItem> heap;
    std::vector<dtPolyRef> path;
    std::vector<std::uint32_t> path_links;
    std::vector<float> straight;
    std::vector<dtPolyRef> straight_refs;
    std::vector<float> all;                // a path's corners over its runs, three floats each
    std::vector<detail::Shortcut> active;  // the shortcuts a query may take
    std::vector<float> bounds;             // their exits' lower bounds to the goal
    std::vector<std::uint8_t> done;
    ~Scratch() {
        if (query != nullptr) dtFreeNavMeshQuery(query);
    }
};
constinit thread_local Scratch t_scratch;

dtNavMeshQuery* query_for(const Mesh::Impl& m) {
    Scratch& s = t_scratch;
    if (s.query == nullptr) s.query = dtAllocNavMeshQuery();
    if (s.serial != m.serial) {
        if (s.query == nullptr || dtStatusFailed(s.query->init(m.nav, 64))) return nullptr;
        s.serial = m.serial;
    }
    return s.query;
}

void to3(Vec3 v, float* out) { out[0] = v.x; out[1] = v.y; out[2] = v.z; }
Vec3 from3(const float* v) { return Vec3{v[0], v[1], v[2]}; }
float dist_xz(Vec3 a, Vec3 b) { return std::sqrt((b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z)); }
constexpr std::size_t kWalkSteps = 64;  // polygons a walk along the surface opens at most, as Detour's
constexpr int kEdgeLinks = 8;           // links across one edge a walk follows, as Detour's

bool finite(const float* v) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); }

Vec3 extents_of(const Mesh::Impl& m, const NavQuery& q) {
    const Vec3 e = q.extents;
    return (e.x > 0 && e.y > 0 && e.z > 0) ? e : m.profile.snap;
}

// the least (squared distance, stable id) over every polygon in the box, as Detour's findNearestPoly measures distance; with a layer range
// only the polygons of tiles on those layers. A tile the box misses is skipped: Detour clamps the box into each tile of its square.
class Nearest final : public dtPolyQuery {
public:
    Nearest(const Mesh::Impl& m, const dtNavMeshQuery& q, const float* center, const float* extents, std::uint32_t first = 0, std::uint32_t last = 0)
        : m_(m), q_(q), c_(center), first_(first), last_(last) {
        dtVsub(lo_, center, extents);
        dtVadd(hi_, center, extents);
    }
    bool fits_grid() const {
        if (!detail::point_in_distance_range(c_)) return false;
        // Match calcTileLoc's float division before Detour floors the result into a signed int.
        for (const int axis : {0, 2})
            if (!(lo_[axis] / m_.profile.tile >= -0x1p31f && hi_[axis] / m_.profile.tile < 0x1p31f)) return false;
        return true;
    }
    void process(const dtMeshTile* tile, dtPoly** polys, dtPolyRef* refs, int count) override {
        if (last_ != 0 && (static_cast<std::uint32_t>(tile->header->layer) < first_ || static_cast<std::uint32_t>(tile->header->layer) >= last_)) return;
        if (!dtOverlapBounds(lo_, hi_, tile->header->bmin, tile->header->bmax)) return;
        for (int i = 0; i < count; ++i) {
            float closest[3];
            bool over = false;
            if (dtStatusFailed(q_.closestPointOnPoly(refs[i], c_, closest, &over))) continue;
            float diff[3];
            dtVsub(diff, c_, closest);
            // Detour compares the polygon's bounds with the box: its nearest point may lie metres beside it
            if (closest[0] < lo_[0] || closest[0] > hi_[0] || closest[2] < lo_[2] || closest[2] > hi_[2]) continue;
            float d;
            if (over) {
                d = dtAbs(diff[1]) - tile->header->walkableClimb;
                d = d > 0 ? d * d : 0;
            } else {
                d = dtVlenSqr(diff);
            }
            (void)polys;
            const std::uint64_t id = m_.stable(refs[i]).value;
            if (ref == 0 || d < dist || (d == dist && id < best)) {
                ref = refs[i];
                dist = d;
                best = id;
                dtVcopy(point, closest);
            }
        }
    }
    dtPolyRef ref = 0;
    float dist = FLT_MAX;
    std::uint64_t best = 0;
    float point[3] = {0, 0, 0};

private:
    const Mesh::Impl& m_;
    const dtNavMeshQuery& q_;
    const float* c_;
    std::uint32_t first_, last_;
    float lo_[3] = {0, 0, 0}, hi_[3] = {0, 0, 0};
};

bool nearest(const Mesh::Impl& m, const dtNavMeshQuery& q, const AreaFilter& filter, const float* center, const float* extents, dtPolyRef& ref, float* point) {
    if (!finite(center) || !finite(extents)) return false;
    Nearest n(m, q, center, extents);
    if (!n.fits_grid() || dtStatusFailed(q.queryPolygons(center, extents, &filter, &n)) || n.ref == 0) return false;
    ref = n.ref;
    dtVcopy(point, n.point);
    return true;
}

std::uint32_t find_node(Scratch& s, std::uint64_t id) {
    const std::size_t mask = s.table.size() - 1;
    for (std::size_t i = static_cast<std::size_t>(id * 0x9e3779b97f4a7c15ull) & mask;; i = (i + 1) & mask) {
        if (s.table[i] == ~0u) return ~0u;
        if (s.nodes[s.table[i]].id == id) return s.table[i];
    }
}

std::uint32_t add_node(Scratch& s, std::uint64_t id, dtPolyRef ref, std::uint32_t budget) {
    if (s.nodes.size() >= budget) return ~0u;
    const std::size_t mask = s.table.size() - 1;
    std::size_t i = static_cast<std::size_t>(id * 0x9e3779b97f4a7c15ull) & mask;
    while (s.table[i] != ~0u) i = (i + 1) & mask;
    s.table[i] = static_cast<std::uint32_t>(s.nodes.size());
    Node n;
    n.id = id;
    n.ref = ref;
    s.nodes.push_back(n);
    return s.table[i];
}

}  // namespace

bool Mesh::sample(Vec3 point, const NavQuery& query, NavHit& out) const {
    const Impl& m = *impl_;
    out = NavHit{};
    if (m.tiles.empty()) return false;
    const dtNavMeshQuery* q = query_for(m);
    if (q == nullptr) return false;
    const AreaFilter filter(m, query.areas);
    float c[3], e[3], p[3];
    to3(point, c);
    to3(extents_of(m, query), e);
    dtPolyRef ref = 0;
    if (!nearest(m, *q, filter, c, e, ref, p)) return false;
    out.point = from3(p);
    out.polygon = m.stable(ref);
    return true;
}

PathResult Mesh::find_path(Vec3 from, Vec3 to, const NavQuery& query, std::span<Vec3> corners, std::span<StableId> polygons, std::span<NavPathLink> links) const {
    const Impl& m = *impl_;
    PathResult r;
    if (m.tiles.empty()) return r;
    dtNavMeshQuery* q = query_for(m);
    if (q == nullptr) return r;
    const AreaFilter filter(m, query.areas);
    float a[3], b[3], e[3], start[3], goal[3];
    to3(from, a);
    to3(to, b);
    to3(extents_of(m, query), e);
    if (!detail::point_in_distance_range(b)) return r;
    dtPolyRef start_ref = 0, goal_ref = 0;
    if (!nearest(m, *q, filter, a, e, start_ref, start)) return r;
    const bool goal_on_mesh = nearest(m, *q, filter, b, e, goal_ref, goal);
    if (!goal_on_mesh) dtVcopy(goal, b);

    Scratch& s = t_scratch;
    const std::uint32_t budget = std::clamp<std::uint32_t>(query.max_nodes != 0 ? query.max_nodes : m.max_nodes, 2, kMaxSearchNodes);
    std::size_t cap = 16;
    while (cap < static_cast<std::size_t>(budget) * 2) cap <<= 1;
    s.nodes.clear();
    s.nodes.reserve(budget);
    s.table.assign(cap, ~0u);
    s.heap.clear();
    const float hscale = m.min_cost * kHeuristicScale;
    // the shortcuts this query may take and the least each one's exit can cost to the goal, by arithmetic over their ends alone
    const float cmin = m.min_cost;
    s.active.clear();
    for (const std::uint32_t k : m.shortcuts) {
        const Impl::Link& l = m.links[k];
        if (!filter.allows(l.area)) continue;
        detail::Shortcut c;
        dtVcopy(c.a, l.a);
        dtVcopy(c.b, l.b);
        c.edge = l.edge;
        s.active.push_back(c);
    }
    const std::size_t shortcut_count = s.active.size();
    detail::shortcut_bounds(s.active, goal, cmin, s.bounds, s.done);
    const auto heuristic = [&](const float* p) {
        float h = dtVdist(p, goal) * hscale;
        for (std::size_t i = 0; i < shortcut_count; ++i) {
            const detail::Shortcut& c = s.active[i];
            const float via = (dtVdist(p, c.a) * cmin + c.edge + s.bounds[i]) * kHeuristicScale;
            if (via < h) h = via;
        }
        return h;
    };
    const std::uint32_t first = add_node(s, m.stable(start_ref).value, start_ref, budget);
    {
        Node& n = s.nodes[first];
        dtVcopy(n.pos, start);
        n.h = heuristic(start);
        n.total = n.h;
        n.state = 1;
        s.heap.push_back(HeapItem{n.total, n.id, first});
    }
    std::uint32_t best = first, reached = ~0u;
    bool out_of_nodes = false;
    const auto link_less = [](const Impl::Link& l, std::uint64_t id) { return l.from < id; };
    while (!s.heap.empty()) {
        std::pop_heap(s.heap.begin(), s.heap.end(), heap_after);
        const HeapItem item = s.heap.back();
        s.heap.pop_back();
        Node& cur = s.nodes[item.node];
        if (cur.state != 1 || cur.total != item.total) continue;
        cur.state = 2;
        cur.expanded = true;
        if (cur.ref == goal_ref && goal_on_mesh) { reached = item.node; break; }
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        m.nav->getTileAndPolyByRefUnsafe(cur.ref, &tile, &poly);
        const dtPolyRef parent_ref = cur.parent != ~0u ? s.nodes[cur.parent].ref : 0;
        const float here_cost = m.cost_of(poly->getArea());
        for (unsigned int li = poly->firstLink; li != DT_NULL_LINK; li = tile->links[li].next) {
            const dtLink& link = tile->links[li];
            const dtPolyRef nref = link.ref;
            if (nref == 0 || nref == parent_ref) continue;
            const dtMeshTile* ntile = nullptr;
            const dtPoly* npoly = nullptr;
            m.nav->getTileAndPolyByRefUnsafe(nref, &ntile, &npoly);
            if (!filter.passFilter(nref, ntile, npoly)) continue;
            const std::uint64_t nid = m.stable(nref).value;
            std::uint32_t ni = find_node(s, nid);
            bool fresh = false;
            if (ni == ~0u) {
                ni = add_node(s, nid, nref, budget);
                if (ni == ~0u) { out_of_nodes = true; continue; }
                fresh = true;
            }
            Node& cur_now = s.nodes[item.node];
            Node& nb = s.nodes[ni];
            if (fresh) {
                float l[3], rr[3];
                detail::portal_points(tile, poly, link, l, rr);
                nb.pos[0] = (l[0] + rr[0]) * 0.5f;
                nb.pos[1] = (l[1] + rr[1]) * 0.5f;
                nb.pos[2] = (l[2] + rr[2]) * 0.5f;
            }
            float cost, h;
            if (goal_on_mesh && nref == goal_ref) {
                cost = cur_now.cost + dtVdist(cur_now.pos, nb.pos) * here_cost + dtVdist(nb.pos, goal) * m.cost_of(npoly->getArea());
                h = 0;
            } else {
                cost = cur_now.cost + dtVdist(cur_now.pos, nb.pos) * here_cost;
                h = heuristic(nb.pos);
            }
            const float total = cost + h;
            if (!fresh && nb.state != 0 && total >= nb.total) continue;
            nb.parent = item.node;
            nb.link = ~0u;
            nb.cost = cost;
            nb.h = h;
            nb.total = total;
            nb.state = 1;
            s.heap.push_back(HeapItem{total, nid, ni});
            std::push_heap(s.heap.begin(), s.heap.end(), heap_after);
            const Node& bn = s.nodes[best];
            if (h < bn.h || (h == bn.h && nid < bn.id)) best = ni;
        }
        // then the link table's edges at this polygon, in their order
        for (auto it = std::lower_bound(m.links.begin(), m.links.end(), item.id, link_less); it != m.links.end() && it->from == item.id; ++it) {
            const Impl::Link& l = *it;
            if (!filter.allows(l.area)) continue;
            const dtPolyRef nref = m.ref_of(StableId{l.to});
            if (nref == 0) continue;
            const dtMeshTile* ntile = nullptr;
            const dtPoly* npoly = nullptr;
            m.nav->getTileAndPolyByRefUnsafe(nref, &ntile, &npoly);
            if (!filter.passFilter(nref, ntile, npoly)) continue;
            const std::uint64_t nid = l.to;
            std::uint32_t ni = find_node(s, nid);
            bool fresh = false;
            if (ni == ~0u) {
                ni = add_node(s, nid, nref, budget);
                if (ni == ~0u) { out_of_nodes = true; continue; }
                fresh = true;
            }
            // a polygon reached by a link is reached at the link's end: its position moves there when the link improves it
            Node& cur_now = s.nodes[item.node];
            Node& nb = s.nodes[ni];
            const float at_end = cur_now.cost + dtVdist(cur_now.pos, l.a) * here_cost + l.edge;
            float cost, h;
            if (goal_on_mesh && nref == goal_ref) {
                cost = at_end + dtVdist(l.b, goal) * m.cost_of(npoly->getArea());
                h = 0;
            } else {
                cost = at_end;
                h = heuristic(l.b);
            }
            const float total = cost + h;
            // a polygon with children keeps its place: moved to the link's end under one of them, the way back would never end
            if (!fresh && nb.state != 0 && (nb.expanded || total >= nb.total)) continue;
            dtVcopy(nb.pos, l.b);
            nb.parent = item.node;
            nb.link = static_cast<std::uint32_t>(it - m.links.begin());
            nb.cost = cost;
            nb.h = h;
            nb.total = total;
            nb.state = 1;
            s.heap.push_back(HeapItem{total, nid, ni});
            std::push_heap(s.heap.begin(), s.heap.end(), heap_after);
            const Node& bn = s.nodes[best];
            if (h < bn.h || (h == bn.h && nid < bn.id)) best = ni;
        }
    }
    const std::uint32_t last = reached != ~0u ? reached : best;
    r.partial = reached == ~0u;
    r.status = (r.partial && goal_on_mesh && !out_of_nodes) ? NavStatus::NoPath : NavStatus::Complete;
    s.path.clear();
    s.path_links.clear();
    for (std::uint32_t n = last; n != ~0u; n = s.nodes[n].parent) {
        if (s.path.size() == s.nodes.size()) {
            core::emit(core::Severity::Error, "navigation", "a path's way back through the search does not end: an engine defect, the path is refused");
            r.status = NavStatus::NoPath;
            return r;
        }
        s.path.push_back(s.nodes[n].ref);
        s.path_links.push_back(s.nodes[n].link);
    }
    std::reverse(s.path.begin(), s.path.end());
    std::reverse(s.path_links.begin(), s.path_links.end());
    r.polygons = static_cast<std::uint32_t>(s.path.size());
    for (std::size_t i = 0; i < polygons.size() && i < s.path.size(); ++i) polygons[i] = m.stable(s.path[i]);
    bool linked = false;
    for (std::size_t i = 1; i < s.path_links.size() && !linked; ++i) linked = s.path_links[i] != ~0u;
    const int want = static_cast<int>(std::min<std::size_t>(corners.size(), 1u << 20));
    if (want == 0 && !linked) {
        r.truncated = true;
        return r;
    }
    // corners per run of polygons between links, from Detour's straight path; a link adds its two ends
    s.all.clear();
    const auto straight = [&](const float* from_point, const float* to_point, std::size_t at, std::size_t count) {
        const std::size_t room = count * 2 + 4;
        s.straight.resize(room * 3);
        s.straight_refs.resize(room);
        int n = 0;
        if (dtStatusFailed(q->findStraightPath(from_point, to_point, s.path.data() + at, static_cast<int>(count), s.straight.data(), nullptr, s.straight_refs.data(), &n, static_cast<int>(room), 0)))
            return false;
        s.all.insert(s.all.end(), s.straight.begin(), s.straight.begin() + static_cast<std::ptrdiff_t>(n) * 3);
        return true;
    };
    float run_from[3];
    dtVcopy(run_from, start);
    std::size_t begin = 0;
    std::uint32_t taken = 0;
    for (std::size_t i = 1; i <= s.path.size(); ++i) {
        if (i == s.path.size()) {
            if (!straight(run_from, goal, begin, i - begin)) {
                r.status = NavStatus::NoPath;
                return r;
            }
            break;
        }
        if (s.path_links[i] == ~0u) continue;
        const Impl::Link& l = m.links[s.path_links[i]];
        float entry[3], exit[3];
        dtVcopy(entry, l.a);
        dtVcopy(exit, l.b);
        const std::size_t before = s.all.size();
        if (!straight(run_from, entry, begin, i - begin)) {
            r.status = NavStatus::NoPath;
            return r;
        }
        const float across = l.axis[0] * l.axis[0] + l.axis[2] * l.axis[2];
        if (across > 0) {
            // a wide link is entered at the point of its width nearest the corner the run comes from, and left as far across
            const std::size_t count = (s.all.size() - before) / 3;
            const float* prev = count >= 2 ? &s.all[s.all.size() - 6] : run_from;
            const float t = std::clamp(((prev[0] - l.a[0]) * l.axis[0] + (prev[2] - l.a[2]) * l.axis[2]) / across, -1.0f, 1.0f);
            for (int k = 0; k < 3; ++k) {
                entry[k] = l.a[k] + l.axis[k] * t;
                exit[k] = l.b[k] + l.axis[k] * t;
            }
            s.all.resize(before);
            float on[3];
            if (dtStatusSucceed(q->closestPointOnPoly(m.ref_of(StableId{l.to}), exit, on, nullptr))) dtVcopy(exit, on);
            if (!straight(run_from, entry, begin, i - begin)) {
                r.status = NavStatus::NoPath;
                return r;
            }
        }
        const std::size_t corner = s.all.size() / 3 - 1;
        if (taken < links.size()) {
            NavPathLink& out = links[taken];
            out.from = l.from;
            out.to = l.to;
            out.start = from3(&s.all[corner * 3]);
            out.end = from3(exit);
            out.link = schema::EntityRef{l.entity};
            out.corner = static_cast<std::uint32_t>(corner);
            out.kind = l.kind;
            out.traverse = l.traverse;
        }
        ++taken;
        dtVcopy(run_from, exit);
        begin = i;
    }
    r.links = taken;
    const std::size_t total = s.all.size() / 3;
    r.truncated = total > static_cast<std::size_t>(want);
    const std::size_t count = std::min(total, static_cast<std::size_t>(want));
    r.corners = static_cast<std::uint32_t>(count);
    for (std::size_t i = 0; i < count; ++i) corners[i] = from3(&s.all[i * 3]);
    return r;
}

namespace detail {

void shortcut_bounds(std::span<const Shortcut> links, const float* goal, float cmin, std::vector<float>& bounds, std::vector<std::uint8_t>& done) {
    const std::size_t count = links.size();
    bounds.resize(count);
    done.assign(count, 0);
    for (std::size_t i = 0; i < count; ++i) bounds[i] = dtVdist(links[i].b, goal) * cmin;
    for (std::size_t round = 0; round < count; ++round) {
        std::size_t j = count;
        for (std::size_t i = 0; i < count; ++i)
            if (done[i] == 0 && (j == count || bounds[i] < bounds[j])) j = i;
        done[j] = 1;
        for (std::size_t i = 0; i < count; ++i) {
            if (done[i] != 0) continue;
            const float v = dtVdist(links[i].b, links[j].a) * cmin + links[j].edge + bounds[j];
            if (v < bounds[i]) bounds[i] = v;
        }
    }
}

}  // namespace detail

void Mesh::Impl::update_links() {
    for (Link& l : links) l.edge = l.cost >= 0 ? l.cost : l.length * cost_of(l.area);
    std::sort(links.begin(), links.end(), [](const Link& x, const Link& y) {
        if (x.from != y.from) return x.from < y.from;
        if (x.to != y.to) return x.to < y.to;
        if (x.edge != y.edge) return x.edge < y.edge;
        if (x.stable != y.stable) return x.stable < y.stable;
        if (x.entity != y.entity) return x.entity < y.entity;
        return x.ordinal < y.ordinal;
    });
    shortcuts.clear();
    for (std::size_t i = 0; i < links.size(); ++i)
        if (links[i].entity != 0 && links[i].edge < links[i].length * min_cost) shortcuts.push_back(static_cast<std::uint32_t>(i));
}

void Mesh::set_links(std::span<const LinkDesc> descs, std::vector<std::uint64_t>* off_mesh) {
    Impl& m = *impl_;
    m.links.clear();
    const dtNavMeshQuery* q = m.tiles.empty() ? nullptr : query_for(m);
    if (q == nullptr) {
        m.update_links();
        return;
    }
    const AreaFilter any(m, 0);
    float e[3];
    to3(m.profile.snap, e);
    const double tile = static_cast<double>(m.profile.tile);
    // an end over a resident tile of its stack without a polygon in reach lies off the mesh; one over no resident tile waits for it
    const auto over_tile = [&](Vec3 p, const std::uint32_t* layers) {
        const std::int32_t tx = core::saturate_cast<std::int32_t>(std::floor(static_cast<double>(p.x) / tile)), tz = core::saturate_cast<std::int32_t>(std::floor(static_cast<double>(p.z) / tile));
        float c[3], lo[3], hi[3];
        to3(p, c);
        dtVsub(lo, c, e);
        dtVadd(hi, c, e);
        for (auto it = m.tiles.lower_bound(Impl::Key{tz, tx, layers[1] != 0 ? layers[0] : 0u}); it != m.tiles.end() && std::get<0>(it->first) == tz && std::get<1>(it->first) == tx; ++it) {
            if (layers[1] != 0 && std::get<2>(it->first) >= layers[1]) break;
            const dtMeshTile* t = m.nav->getTileByRef(it->second.ref);
            if (t != nullptr && dtOverlapBounds(lo, hi, t->header->bmin, t->header->bmax)) return true;
        }
        return false;
    };
    const auto resolve = [&](Vec3 p, const std::uint32_t* layers, std::uint64_t& id, float* point) {
        float c[3];
        to3(p, c);
        Nearest n(m, *q, c, e, layers[0], layers[1]);
        if (!n.fits_grid() || dtStatusFailed(q->queryPolygons(c, e, &any, &n)) || n.ref == 0) return false;
        id = m.stable(n.ref).value;
        dtVcopy(point, n.point);
        return true;
    };
    for (const LinkDesc& d : descs) {
        Impl::Link l;
        const bool a_ok = resolve(d.start, d.start_layers, l.from, l.a), b_ok = resolve(d.end, d.end_layers, l.to, l.b);
        if (!a_ok || !b_ok) {
            if (off_mesh != nullptr && d.entity != 0 && ((!a_ok && over_tile(d.start, d.start_layers)) || (!b_ok && over_tile(d.end, d.end_layers)))) off_mesh->push_back(d.entity);
            continue;
        }
        if (l.from == l.to) continue;  // a link within one polygon shortens nothing a search could see
        const float dx = d.end.x - d.start.x, dz = d.end.z - d.start.z, len = std::sqrt(dx * dx + dz * dz);
        if (d.width > 0 && len > 0) {
            l.axis[0] = -dz / len * (d.width * 0.5f);
            l.axis[2] = dx / len * (d.width * 0.5f);
        }
        l.cost = d.cost;
        l.length = dtVdist(l.a, l.b);
        l.stable = d.stable;
        l.entity = d.entity;
        l.ordinal = d.ordinal * 2;
        l.area = static_cast<std::uint8_t>(d.area & 63u);
        l.kind = d.kind;
        l.traverse = d.traverse;
        m.links.push_back(l);
        if (!d.bidirectional) continue;
        Impl::Link back = l;
        std::swap(back.from, back.to);
        for (int k = 0; k < 3; ++k) std::swap(back.a[k], back.b[k]);
        back.ordinal = d.ordinal * 2 + 1;
        m.links.push_back(back);
    }
    m.update_links();
}

bool Mesh::raycast(Vec3 from, Vec3 to, const NavQuery& query, RayResult& out) const {
    const Impl& m = *impl_;
    out = RayResult{};
    if (m.tiles.empty()) return false;
    const dtNavMeshQuery* q = query_for(m);
    if (q == nullptr) return false;
    const AreaFilter filter(m, query.areas);
    float a[3], b[3], e[3], start[3];
    to3(from, a);
    to3(to, b);
    to3(extents_of(m, query), e);
    if (!detail::point_in_distance_range(b)) return false;
    dtPolyRef start_ref = 0;
    if (!nearest(m, *q, filter, a, e, start_ref, start)) return false;
    dtPolyRef path[kMaxRayPolygons];
    dtRaycastHit hit;
    std::memset(&hit, 0, sizeof hit);
    hit.path = path;
    hit.maxPath = kMaxRayPolygons;
    if (dtStatusFailed(q->raycast(start_ref, start, b, &filter, 0, &hit))) return false;
    out.hit = hit.t != FLT_MAX;
    out.t = out.hit ? hit.t : 1.0f;
    float p[3];
    dtVlerp(p, start, b, out.t);
    const dtPolyRef last = hit.pathCount > 0 ? path[hit.pathCount - 1] : start_ref;
    float h = p[1];
    if (dtStatusSucceed(q->getPolyHeight(last, p, &h))) p[1] = h;
    out.point = from3(p);
    out.normal = from3(hit.hitNormal);
    out.polygon = m.stable(last);
    return true;
}

bool Mesh::random_point(const NavQuery& query, core::Rng& rng, NavHit& out) const {
    const Impl& m = *impl_;
    out = NavHit{};
    const dtNavMeshQuery* q = query_for(m);
    if (q == nullptr || m.tiles.empty()) return false;
    const AreaFilter filter(m, query.areas);
    const auto poly_ok = [&](const dtMeshTile* tile, int i) { return filter.passFilter(0, tile, &tile->polys[i]); };
    const auto poly_area = [](const dtMeshTile* tile, const dtPoly& p) {
        double a = 0;
        const float* v0 = &tile->verts[p.verts[0] * 3];
        for (int j = 2; j < p.vertCount; ++j) a += static_cast<double>(dtTriArea2D(v0, &tile->verts[p.verts[j - 1] * 3], &tile->verts[p.verts[j] * 3]));
        return a;
    };
    const auto tile_area = [&](const Impl::Tile& t) {
        if (query.areas == 0) return t.area;
        const dtMeshTile* tile = m.nav->getTileByRef(t.ref);
        double a = 0;
        for (int i = 0; i < tile->header->polyCount; ++i)
            if (poly_ok(tile, i)) a += poly_area(tile, tile->polys[i]);
        return a;
    };
    double total = 0;
    for (const auto& [key, t] : m.tiles) total += tile_area(t);
    if (!(total > 0)) return false;
    double target = rng.uniform() * total;
    const Impl::Tile* chosen = nullptr;
    for (const auto& [key, t] : m.tiles) {
        const double a = tile_area(t);
        chosen = &t;
        if (a > 0 && target < a) break;
        target -= a;
    }
    const dtMeshTile* tile = m.nav->getTileByRef(chosen->ref);
    int pick = -1;
    for (int i = 0; i < tile->header->polyCount; ++i) {
        if (!poly_ok(tile, i)) continue;
        const double a = poly_area(tile, tile->polys[i]);
        pick = i;
        if (a > 0 && target < a) break;
        target -= a;
    }
    if (pick < 0) return false;
    const dtPoly& p = tile->polys[pick];
    float verts[3 * DT_VERTS_PER_POLYGON], areas[DT_VERTS_PER_POLYGON];
    for (int j = 0; j < p.vertCount; ++j) dtVcopy(&verts[j * 3], &tile->verts[p.verts[j] * 3]);
    const float s = rng.uniform_f32(), t = rng.uniform_f32();
    float pt[3];
    dtRandomPointInConvexPoly(verts, p.vertCount, areas, s, t, pt);
    const dtPolyRef ref = m.nav->getPolyRefBase(tile) | static_cast<dtPolyRef>(pick);
    float h = pt[1];
    if (dtStatusSucceed(q->getPolyHeight(ref, pt, &h))) pt[1] = h;
    out.point = from3(pt);
    out.polygon = m.stable(ref);
    return true;
}

namespace {

constexpr int kCircleSides = 32;

// The half-planes of the regular polygon inside a circle of radius 1: a point lies in it when its projection on each normal is at most `apothem`.
struct Circle {
    double x[kCircleSides], z[kCircleSides], apothem;
    Circle() {
        constexpr double kStep = 6.283185307179586 / kCircleSides;
        for (int i = 0; i < kCircleSides; ++i) core::detmath::sincos((i + 0.5) * kStep, z[i], x[i]);
        apothem = core::detmath::cos(0.5 * kStep);
    }
};

struct Flat {
    double x, z;
};

// The part of a convex polygon (about the circle's centre) inside the circle's polygon, its corners in their order.
int cut_to_circle(const Circle& circle, double radius, Flat* poly, int count) {
    Flat next[DT_VERTS_PER_POLYGON + kCircleSides];
    for (int side = 0; side < kCircleSides && count > 0; ++side) {
        const auto over = [&](const Flat& p) { return p.x * circle.x[side] + p.z * circle.z[side] - circle.apothem * radius; };
        int n = 0;
        for (int i = 0; i < count; ++i) {
            const Flat a = poly[i], b = poly[(i + 1) % count];
            const double da = over(a), db = over(b);
            if (da <= 0) next[n++] = a;
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                const double t = da / (da - db);
                next[n++] = Flat{a.x + (b.x - a.x) * t, a.z + (b.z - a.z) * t};
            }
        }
        std::copy(next, next + n, poly);
        count = n;
    }
    return count;
}

}  // namespace

bool Mesh::random_reachable_point(Vec3 from, float radius, const NavQuery& query, core::Rng& rng, NavHit& out) const {
    const Impl& m = *impl_;
    out = NavHit{};
    if (m.tiles.empty() || !(radius > 0) || !(radius <= FLT_MAX)) return false;
    const dtNavMeshQuery* q = query_for(m);
    if (q == nullptr) return false;
    const AreaFilter filter(m, query.areas);
    float c[3], e[3], start[3];
    to3(from, c);
    to3(extents_of(m, query), e);
    dtPolyRef start_ref = 0;
    if (!nearest(m, *q, filter, c, e, start_ref, start)) return false;
    // every polygon a walk inside the circle reaches, in the order of the sorted chains
    Scratch& s = t_scratch;
    const std::uint32_t budget = std::clamp<std::uint32_t>(query.max_nodes != 0 ? query.max_nodes : m.max_nodes, 2, kMaxSearchNodes);
    std::size_t cap = 16;
    while (cap < static_cast<std::size_t>(budget) * 2) cap <<= 1;
    s.nodes.clear();
    s.nodes.reserve(budget);
    s.table.assign(cap, ~0u);
    const float reach = radius * radius;
    const auto visit = [&](dtPolyRef ref) {
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        m.nav->getTileAndPolyByRefUnsafe(ref, &tile, &poly);
        const std::uint64_t id = m.stable(ref).value;
        if (filter.passFilter(ref, tile, poly) && find_node(s, id) == ~0u) (void)add_node(s, id, ref, budget);
    };
    visit(start_ref);
    for (std::size_t at = 0; at < s.nodes.size(); ++at) {
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        m.nav->getTileAndPolyByRefUnsafe(s.nodes[at].ref, &tile, &poly);
        for (unsigned int li = poly->firstLink; li != DT_NULL_LINK; li = tile->links[li].next) {
            if (tile->links[li].ref == 0) continue;
            float l[3], r[3], t = 0;
            detail::portal_points(tile, poly, tile->links[li], l, r);
            if (dtDistancePtSegSqr2D(c, l, r, t) <= reach) visit(tile->links[li].ref);
        }
        const std::uint64_t id = s.nodes[at].id;
        for (auto it = std::lower_bound(m.links.begin(), m.links.end(), id, [](const Impl::Link& l, std::uint64_t v) { return l.from < v; }); it != m.links.end() && it->from == id; ++it) {
            const dtPolyRef ref = filter.allows(it->area) ? m.ref_of(StableId{it->to}) : 0;
            if (ref != 0 && dtVdist2DSqr(c, it->a) <= reach && dtVdist2DSqr(c, it->b) <= reach) visit(ref);
        }
    }
    std::sort(s.nodes.begin(), s.nodes.end(), [](const Node& a, const Node& b) { return a.id < b.id; });
    // the part of each in the circle: its corners about the centre and twice its area
    static const Circle circle;
    const auto part = [&](const Node& n, Flat* corners, double& area) {
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        m.nav->getTileAndPolyByRefUnsafe(n.ref, &tile, &poly);
        for (int i = 0; i < poly->vertCount; ++i) {
            const float* v = &tile->verts[poly->verts[i] * 3];
            corners[i] = Flat{static_cast<double>(v[0]) - static_cast<double>(c[0]), static_cast<double>(v[2]) - static_cast<double>(c[2])};
        }
        const int count = cut_to_circle(circle, static_cast<double>(radius), corners, poly->vertCount);
        area = 0;
        for (int i = 2; i < count; ++i)
            area += (corners[i].x - corners[0].x) * (corners[i - 1].z - corners[0].z) - (corners[i - 1].x - corners[0].x) * (corners[i].z - corners[0].z);
        return count;
    };
    Flat corners[DT_VERTS_PER_POLYGON + kCircleSides];
    double total = 0, area = 0;
    for (Node& n : s.nodes) {
        (void)part(n, corners, area);
        n.cost = area > 0 ? static_cast<float>(area) : 0;
        total += static_cast<double>(n.cost);
    }
    if (!(total > 0)) return false;
    double target = rng.uniform() * total;
    const Node* chosen = nullptr;
    for (const Node& n : s.nodes) {
        if (!(n.cost > 0)) continue;
        chosen = &n;
        if (target < static_cast<double>(n.cost)) break;
        target -= static_cast<double>(n.cost);
    }
    const int count = part(*chosen, corners, area);
    float verts[3 * (DT_VERTS_PER_POLYGON + kCircleSides)], areas[DT_VERTS_PER_POLYGON + kCircleSides];
    for (int i = 0; i < count; ++i) {
        verts[i * 3] = static_cast<float>(corners[i].x);
        verts[i * 3 + 1] = 0;
        verts[i * 3 + 2] = static_cast<float>(corners[i].z);
    }
    const float u = rng.uniform_f32(), v = rng.uniform_f32();
    float p[3], on[3];
    dtRandomPointInConvexPoly(verts, count, areas, u, v, p);
    p[0] += c[0];
    p[1] = c[1];
    p[2] += c[2];
    if (dtStatusFailed(q->closestPointOnPoly(chosen->ref, p, on, nullptr))) return false;
    out.point = from3(on);
    out.polygon = StableId{chosen->id};
    return true;
}

namespace {

// a corridor's references for Detour, per thread
std::vector<dtPolyRef>& corridor_refs() {
    static thread_local std::vector<dtPolyRef> refs;
    return refs;
}

}  // namespace

bool Mesh::resident(StableId polygon) const { return impl_->ref_of(polygon) != 0; }

bool Mesh::adjacent(StableId from, StableId to) const {
    const Impl& m = *impl_;
    const dtPolyRef a = m.ref_of(from), b = m.ref_of(to);
    if (a == 0 || b == 0) return false;
    const dtMeshTile* tile = nullptr;
    const dtPoly* poly = nullptr;
    m.nav->getTileAndPolyByRefUnsafe(a, &tile, &poly);
    for (unsigned int l = poly->firstLink; l != DT_NULL_LINK; l = tile->links[l].next)
        if (tile->links[l].ref == b) return true;
    return false;
}

bool Mesh::move_along(StableId start, Vec3 from, Vec3 to, const NavQuery& query, Vec3& end, std::span<std::uint64_t> visited, std::uint32_t& count) const {
    const Impl& m = *impl_;
    count = 0;
    end = from;
    const dtPolyRef ref = m.ref_of(start);
    if (ref == 0) return false;
    const AreaFilter filter(m, query.areas);
    float a[3], b[3], centre[3];
    to3(from, a);
    to3(to, b);
    if (!detail::point_in_distance_range(a) || !detail::point_in_distance_range(b)) return false;
    dtVlerp(centre, a, b, 0.5f);
    const float reach = dtSqr(dtVdist(a, b) * 0.5f + 0.001f);
    const float on_edge = dtSqr(4 * FLT_EPSILON * std::max({1.0f, std::fabs(to.x), std::fabs(to.z)}));
    // Detour's moveAlongSurface, but a target on an edge counts as inside and a tile border's stretch without a link is a wall
    struct Step {
        dtPolyRef ref;
        int parent;
    };
    struct Stretch {
        float lo, hi;
    };
    static thread_local std::vector<Step> steps;
    steps.clear();
    steps.push_back(Step{ref, -1});
    float best[3];
    dtVcopy(best, a);
    float best_d = FLT_MAX;
    int best_step = 0;
    const auto seen = [](dtPolyRef r) { return std::any_of(steps.begin(), steps.end(), [r](const Step& st) { return st.ref == r; }); };
    for (std::size_t at = 0; at < steps.size(); ++at) {
        const dtMeshTile* tile = nullptr;
        const dtPoly* poly = nullptr;
        m.nav->getTileAndPolyByRefUnsafe(steps[at].ref, &tile, &poly);
        const int nv = poly->vertCount;
        float verts[DT_VERTS_PER_POLYGON * 3], ed[DT_VERTS_PER_POLYGON], et[DT_VERTS_PER_POLYGON];
        for (int i = 0; i < nv; ++i) dtVcopy(&verts[i * 3], &tile->verts[poly->verts[i] * 3]);
        if (dtDistancePtPolyEdgesSqr(b, verts, nv, ed, et) || *std::min_element(ed, ed + nv) <= on_edge) {
            dtVcopy(best, b);
            best_step = static_cast<int>(at);
            break;
        }
        for (int j = 0; j < nv; ++j) {
            const float* v0 = &verts[j * 3];
            const float* v1 = &verts[((j + 1) % nv) * 3];
            // the stretches of the edge (0 to 1 from v0) that lead on: the whole of an inner edge, each link's range on a tile border
            Stretch open[kEdgeLinks];
            int opens = 0;
            const auto pass = [&](dtPolyRef next, float lo, float hi) {
                const dtMeshTile* nt = nullptr;
                const dtPoly* np = nullptr;
                m.nav->getTileAndPolyByRefUnsafe(next, &nt, &np);
                if (!filter.passFilter(next, nt, np)) return;
                if (opens < static_cast<int>(std::size(open))) open[opens++] = Stretch{lo, hi};
                float p0[3], p1[3], t = 0;
                dtVlerp(p0, v0, v1, lo);
                dtVlerp(p1, v0, v1, hi);
                if (seen(next) || steps.size() >= kWalkSteps || dtDistancePtSegSqr2D(centre, p0, p1, t) > reach) return;
                steps.push_back(Step{next, static_cast<int>(at)});
            };
            if ((poly->neis[j] & DT_EXT_LINK) != 0) {
                for (unsigned int l = poly->firstLink; l != DT_NULL_LINK; l = tile->links[l].next) {
                    const dtLink& link = tile->links[l];
                    if (link.edge != j || link.ref == 0) continue;
                    const bool part = link.side != 0xff && (link.bmin != 0 || link.bmax != 255);
                    pass(link.ref, part ? static_cast<float>(link.bmin) / 255.0f : 0.0f, part ? static_cast<float>(link.bmax) / 255.0f : 1.0f);
                }
            } else if (poly->neis[j] != 0) {
                pass(m.nav->getPolyRefBase(tile) | static_cast<dtPolyRef>(poly->neis[j] - 1), 0, 1);
            }
            std::sort(open, open + opens, [](const Stretch& x, const Stretch& y) { return x.lo < y.lo; });
            float wall_from = 0;
            const auto wall = [&](float lo, float hi) {
                if (hi <= lo) return;
                float p0[3], p1[3], t = 0;
                dtVlerp(p0, v0, v1, lo);
                dtVlerp(p1, v0, v1, hi);
                const float d = dtDistancePtSegSqr2D(b, p0, p1, t);
                if (d >= best_d) return;
                best_d = d;
                dtVlerp(best, p0, p1, t);
                best_step = static_cast<int>(at);
            };
            for (int k = 0; k < opens; ++k) {
                wall(wall_from, open[k].lo);
                wall_from = std::max(wall_from, open[k].hi);
            }
            wall(wall_from, 1);
        }
    }
    // a walk that ended further than it began (out of steps) is refused and stays on `start`
    const float slack = 4 * FLT_EPSILON * std::max({1.0f, std::fabs(from.x), std::fabs(from.z), std::fabs(to.x), std::fabs(to.z)});
    if (dist_xz(from3(best), to) > dist_xz(from, to) + slack) {
        if (!visited.empty()) {
            visited[0] = start.value;
            count = 1;
        }
        return true;
    }
    end = from3(best);
    int chain[kWalkSteps];
    int length = 0;
    for (int i = best_step; i >= 0 && length < static_cast<int>(kWalkSteps); i = steps[static_cast<std::size_t>(i)].parent) chain[length++] = i;
    for (int i = length - 1; i >= 0 && count < visited.size(); --i) visited[count++] = m.stable(steps[static_cast<std::size_t>(chain[i])].ref).value;
    return true;
}

std::uint32_t Mesh::corridor_corners(Vec3 from, Vec3 to, std::span<const std::uint64_t> corridor, std::span<Vec3> corners) const {
    const Impl& m = *impl_;
    if (corridor.empty() || corners.empty()) return 0;
    dtNavMeshQuery* q = query_for(m);
    if (q == nullptr) return 0;
    std::vector<dtPolyRef>& refs = corridor_refs();
    if (refs.size() < corridor.size()) refs.resize(corridor.size());
    for (std::size_t i = 0; i < corridor.size(); ++i)
        if ((refs[i] = m.ref_of(StableId{corridor[i]})) == 0) return 0;
    Scratch& s = t_scratch;
    s.straight.resize(corners.size() * 3);
    s.straight_refs.resize(corners.size());
    float a[3], b[3];
    to3(from, a);
    to3(to, b);
    if (!detail::point_in_distance_range(a) || !detail::point_in_distance_range(b)) return 0;
    int count = 0;
    if (dtStatusFailed(q->findStraightPath(a, b, refs.data(), static_cast<int>(corridor.size()), s.straight.data(), nullptr, s.straight_refs.data(), &count, static_cast<int>(corners.size()), 0)))
        return 0;
    for (int i = 0; i < count; ++i) corners[static_cast<std::size_t>(i)] = from3(&s.straight[static_cast<std::size_t>(i) * 3]);
    return static_cast<std::uint32_t>(count);
}

bool Mesh::height(StableId polygon, Vec3 point, float& y) const {
    const Impl& m = *impl_;
    const dtPolyRef ref = m.ref_of(polygon);
    const dtNavMeshQuery* q = ref != 0 ? query_for(m) : nullptr;
    if (q == nullptr) return false;
    float p[3];
    to3(point, p);
    if (!detail::point_in_distance_range(p)) return false;
    float h = point.y;
    if (dtStatusFailed(q->getPolyHeight(ref, p, &h))) {
        float c[3];
        if (dtStatusFailed(q->closestPointOnPolyBoundary(ref, p, c))) return false;
        h = c[1];
    }
    y = h;
    return true;
}

bool Mesh::closest_point(StableId polygon, Vec3 point, Vec3& out) const {
    const Impl& m = *impl_;
    const dtPolyRef ref = m.ref_of(polygon);
    const dtNavMeshQuery* q = ref != 0 ? query_for(m) : nullptr;
    if (q == nullptr) return false;
    float p[3], c[3];
    to3(point, p);
    if (!detail::point_in_distance_range(p)) return false;
    if (dtStatusFailed(q->closestPointOnPoly(ref, p, c, nullptr))) return false;
    out = from3(c);
    return true;
}

}  // namespace jage::navigation
