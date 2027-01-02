#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>

#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/bounds.hpp"
#include "jage/core/command.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

// ---- quadric edge collapse (Garland and Heckbert) with boundary preservation --------------------
struct Quadric {
    double q[10] = {};  // symmetric 4x4: a2 ab ac ad b2 bc bd c2 cd d2
    void add(const Quadric& o) { for (int i = 0; i < 10; ++i) q[i] += o.q[i]; }
    static Quadric plane(double a, double b, double c, double d, double w) { Quadric k; k.q[0] = a * a * w; k.q[1] = a * b * w; k.q[2] = a * c * w; k.q[3] = a * d * w; k.q[4] = b * b * w; k.q[5] = b * c * w; k.q[6] = b * d * w; k.q[7] = c * c * w; k.q[8] = c * d * w; k.q[9] = d * d * w; return k; }
    double eval(double x, double y, double z) const { return q[0] * x * x + 2 * q[1] * x * y + 2 * q[2] * x * z + 2 * q[3] * x + q[4] * y * y + 2 * q[5] * y * z + 2 * q[6] * y + q[7] * z * z + 2 * q[8] * z + q[9]; }
};

struct Edge { std::uint32_t a, b; bool operator<(const Edge& o) const { return a != o.a ? a < o.a : b < o.b; } };
Edge make_edge(std::uint32_t a, std::uint32_t b) { return a < b ? Edge{a, b} : Edge{b, a}; }

// Runs f(begin, end) over parts of `part` items on the job threads; every part writes to places of its own, so the bytes never depend on the threads.
template <class F> void in_parts(std::string_view name, std::size_t count, std::size_t part, const F& f) {
    const auto noted = [&f](std::size_t begin, std::size_t end) { f(begin, end); note_derivation_work(); };
    if (count <= part || !jobs::started() || jobs::worker_count() < 2) {
        for (std::size_t at = 0; at < count; at += part) noted(at, std::min(count, at + part));
        return;
    }
    jobs::Counter done;
    jobs::ParallelForDesc d;
    d.name = name; d.subsystem = "assets"; d.count = count; d.batch = part; d.fn = noted; d.signal = &done;
    jobs::parallel_for(std::move(d));
    jobs::wait(done);
}

// For each vertex the first one at the same place.
std::vector<std::uint32_t> places_of(const std::vector<Vec3>& positions) {
    std::vector<std::uint32_t> slots(std::bit_ceil(positions.size() * 2 + 1), 0xFFFFFFFFu), place(positions.size());
    const auto key = [&](std::size_t v) { const Vec3& p = positions[v]; return std::array<std::uint32_t, 3>{std::bit_cast<std::uint32_t>(p.x + 0.0f), std::bit_cast<std::uint32_t>(p.y + 0.0f), std::bit_cast<std::uint32_t>(p.z + 0.0f)}; };
    for (std::uint32_t v = 0; v < place.size(); ++v) {
        const std::array<std::uint32_t, 3> k = key(v);
        std::uint64_t h = (static_cast<std::uint64_t>(k[0]) << 32 | k[1]) * 0x9E3779B97F4A7C15ull;
        h = ((h ^ (h >> 29)) + k[2]) * 0xBF58476D1CE4E5B9ull;
        std::size_t at = (h ^ (h >> 32)) & (slots.size() - 1);
        while (slots[at] != 0xFFFFFFFFu && key(slots[at]) != k) at = (at + 1) & (slots.size() - 1);
        if (slots[at] == 0xFFFFFFFFu) slots[at] = v;
        place[v] = slots[at];
    }
    return place;
}

// A direction with a length: a normal, or twice a triangle's area along the way it faces.
struct Facing { double x = 0, y = 0, z = 0; };
Facing facing_of(const Vec3& n) { return {static_cast<double>(n.x), static_cast<double>(n.y), static_cast<double>(n.z)}; }
Facing facing_of(const Vec3& a, const Vec3& b, const Vec3& c) {
    const Facing o = facing_of(a), p = facing_of(b), q = facing_of(c), u{p.x - o.x, p.y - o.y, p.z - o.z}, v{q.x - o.x, q.y - o.y, q.z - o.z};
    return {u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
}
double length_of(const Facing& f) { return std::sqrt(f.x * f.x + f.y * f.y + f.z * f.z); }
// The cosine between two directions, 1 where one has no length.
double cosine(const Facing& a, const Facing& b) {
    const double l = length_of(a) * length_of(b);
    return l > 0 ? (a.x * b.x + a.y * b.y + a.z * b.z) / l : 1.0;
}
// How far apart two directions end at length 1; unlike an arc cosine the same on every machine.
double apart(const Facing& a, const Facing& b) { return std::sqrt(std::max(0.0, 2.0 - 2.0 * cosine(a, b))); }
// Whether a triangle's corners lie on one line, within a millionth of its longest side.
bool sliver(const Facing& f, const Vec3& a, const Vec3& b, const Vec3& c) {
    const auto side = [](const Vec3& p, const Vec3& q) { const Facing o = facing_of(p), e = facing_of(q); return length_of({e.x - o.x, e.y - o.y, e.z - o.z}); };
    const double longest = std::max({side(a, b), side(b, c), side(c, a)});
    return length_of(f) <= longest * longest * 1e-6;
}
// The weights of a triangle's corners at the point of it below `p`.
std::array<double, 3> weights_at(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c, const Facing& f) {
    const auto share = [&](const Vec3& q, const Vec3& r) { const Facing part = facing_of(p, q, r); return std::max(0.0, part.x * f.x + part.y * f.y + part.z * f.z); };
    const double u = share(b, c), v = share(c, a), w = share(a, b), sum = u + v + w;
    return sum > 0 ? std::array<double, 3>{u / sum, v / sum, w / sum} : std::array<double, 3>{0, 0, 0};
}
// A tangent laid into the plane across a normal, its side kept.
Vec4 tangent_on(const Vec4& tangent, const Vec3& normal) {
    const Facing n = facing_of(normal), t{static_cast<double>(tangent.x), static_cast<double>(tangent.y), static_cast<double>(tangent.z)};
    const double l = length_of(n);
    if (!(l > 0)) return tangent;
    const double out = (t.x * n.x + t.y * n.y + t.z * n.z) / (l * l);
    Facing in{t.x - n.x * out, t.y - n.y * out, t.z - n.z * out};
    if (!(length_of(in) > 1e-6)) in = std::fabs(n.x) < 0.9 * l ? Facing{0, n.z, -n.y} : Facing{-n.z, 0, n.x};
    const double s = length_of(in);
    return {static_cast<float>(in.x / s), static_cast<float>(in.y / s), static_cast<float>(in.z / s), tangent.w};
}

constexpr double kCornerCos = 0.8660254037844386;  // 30 degrees a corner's normal may stand off its triangle
constexpr double kStepCos = 0.5;                   // 60 degrees a triangle may turn in one collapse
constexpr double kFlatCos = 0.9998476951563913;    // 1 degree between the corners of a flat shaded triangle
constexpr double kSameCos = 0.999999;              // a twelfth of a degree between two normals that are one

void measure_level(MeshPrimitive& mesh) {
    if (mesh.positions.empty()) return;
    mesh.bounds_min = mesh.bounds_max = mesh.positions.front();
    for (const Vec3& p : mesh.positions) {
        auto& lo = mesh.bounds_min;
        auto& hi = mesh.bounds_max;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
}
}  // namespace

MeshPrimitive simplify(const MeshPrimitive& in, std::uint32_t target_triangles, float max_error, float& error_out, std::vector<std::uint32_t>* kept) {
    note_derivation_work();
    error_out = 0;
    const std::size_t nv = in.positions.size();
    std::vector<Vec3> pos = in.positions;
    std::vector<std::uint32_t> tri = in.indices;
    if (kept != nullptr) { kept->resize(nv); for (std::uint32_t i = 0; i < nv; ++i) (*kept)[i] = i; }
    if (tri.size() / 3 <= target_triangles || nv < 4) return in;
    std::vector<Quadric> quad(nv);
    std::vector<bool> locked(nv, false);
    // vertices that share a position are welded for the topology (attributes keep their own index)
    std::map<std::array<float, 3>, std::uint32_t> weld;
    std::vector<std::uint32_t> remap(nv);
    for (std::uint32_t i = 0; i < nv; ++i) { const std::array<float, 3> k{pos[i].x, pos[i].y, pos[i].z}; const auto it = weld.find(k); if (it == weld.end()) { weld[k] = i; remap[i] = i; } else remap[i] = it->second; }
    std::vector<std::uint32_t> ttri = tri;
    for (std::uint32_t& t : ttri) t = remap[t];
    note_derivation_work();
    // face quadrics and boundary detection
    std::map<Edge, int> edge_use;
    for (std::size_t t = 0; t + 2 < ttri.size(); t += 3) {
        const std::uint32_t a = ttri[t], b = ttri[t + 1], c = ttri[t + 2];
        if (a == b || b == c || a == c) continue;
        const Vec3 &p0 = pos[a], &p1 = pos[b], &p2 = pos[c];
        const double x0 = static_cast<double>(p0.x), y0 = static_cast<double>(p0.y), z0 = static_cast<double>(p0.z);
        const double e1x = static_cast<double>(p1.x) - x0, e1y = static_cast<double>(p1.y) - y0, e1z = static_cast<double>(p1.z) - z0, e2x = static_cast<double>(p2.x) - x0, e2y = static_cast<double>(p2.y) - y0, e2z = static_cast<double>(p2.z) - z0;
        double nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
        const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len < 1e-18) continue;
        const double area = len * 0.5;
        nx /= len; ny /= len; nz /= len;
        const double d = -(nx * static_cast<double>(p0.x) + ny * static_cast<double>(p0.y) + nz * static_cast<double>(p0.z));
        const Quadric k = Quadric::plane(nx, ny, nz, d, area);
        quad[a].add(k); quad[b].add(k); quad[c].add(k);
        edge_use[make_edge(a, b)]++; edge_use[make_edge(b, c)]++; edge_use[make_edge(c, a)]++;
    }
    note_derivation_work();
    // boundary edges get a strong perpendicular plane so they keep their shape
    for (const auto& [e, uses] : edge_use) {
        if (uses != 1) continue;
        const Vec3 &p0 = pos[e.a], &p1 = pos[e.b];
        // a plane through the edge, perpendicular to the adjacent face: use the edge direction crossed with an average normal approximation (the vertex quadric's gradient)
        const double ex = static_cast<double>(p1.x) - static_cast<double>(p0.x), ey = static_cast<double>(p1.y) - static_cast<double>(p0.y), ez = static_cast<double>(p1.z) - static_cast<double>(p0.z);
        const double el = std::sqrt(ex * ex + ey * ey + ez * ez);
        if (el < 1e-12) continue;
        // any plane containing the edge works as a penalty for moving off the edge line: build two
        double ux = 1, uy = 0, uz = 0;
        if (std::fabs(ex) / el > 0.9) { ux = 0; uy = 1; }
        double nx = ey * uz - ez * uy, ny = ez * ux - ex * uz, nz = ex * uy - ey * ux;
        const double nl = std::sqrt(nx * nx + ny * ny + nz * nz);
        nx /= nl; ny /= nl; nz /= nl;
        const double w = el * el * 100.0;
        const Quadric k1 = Quadric::plane(nx, ny, nz, -(nx * static_cast<double>(p0.x) + ny * static_cast<double>(p0.y) + nz * static_cast<double>(p0.z)), w);
        double mx = ey * nz - ez * ny, my = ez * nx - ex * nz, mz = ex * ny - ey * nx;
        const double ml = std::sqrt(mx * mx + my * my + mz * mz);
        mx /= ml; my /= ml; mz /= ml;
        const Quadric k2 = Quadric::plane(mx, my, mz, -(mx * static_cast<double>(p0.x) + my * static_cast<double>(p0.y) + mz * static_cast<double>(p0.z)), w);
        quad[e.a].add(k1); quad[e.a].add(k2); quad[e.b].add(k1); quad[e.b].add(k2);
    }
    note_derivation_work();
    // attribute seams: a welded vertex with several attribute indices is locked in place (uv/normal seams keep their silhouettes)
    std::vector<int> attr_count(nv, 0);
    for (std::uint32_t i = 0; i < nv; ++i) attr_count[remap[i]]++;
    for (std::uint32_t i = 0; i < nv; ++i) if (attr_count[i] > 1) locked[i] = true;
    // collapse loop: pick the cheapest edge each round (priority by recomputation; meshes of this size allow a simple scan per batch)
    std::vector<std::uint32_t> collapsed_to(nv);
    for (std::uint32_t i = 0; i < nv; ++i) collapsed_to[i] = i;
    auto find = [&](std::uint32_t v) { while (collapsed_to[v] != v) v = collapsed_to[v]; return v; };
    std::vector<std::vector<std::uint32_t>> members(nv);  // the input vertices each topology vertex stands for
    for (std::uint32_t i = 0; i < nv; ++i) members[i] = {i};
    std::size_t live = 0;
    for (std::size_t t = 0; t + 2 < ttri.size(); t += 3) if (ttri[t] != ttri[t + 1] && ttri[t + 1] != ttri[t + 2] && ttri[t] != ttri[t + 2]) ++live;
    const float dxb = in.bounds_max.x - in.bounds_min.x, dyb = in.bounds_max.y - in.bounds_min.y, dzb = in.bounds_max.z - in.bounds_min.z;
    const double diag = std::sqrt(static_cast<double>(dxb * dxb + dyb * dyb + dzb * dzb));
    const double error_limit = static_cast<double>(max_error) * diag;
    double worst = 0;
    // the triangles at each topology vertex: a collapse only reaches these, so the scans stay local (same result as scanning all)
    std::vector<std::vector<std::uint32_t>> around(nv);
    std::vector<std::uint32_t> welded_degenerate;  // degenerate after the weld: the first collapse's recount drops them all
    for (std::size_t t = 0; t + 2 < ttri.size(); t += 3) {
        for (int k = 0; k < 3; ++k) around[ttri[t + static_cast<std::size_t>(k)]].push_back(static_cast<std::uint32_t>(t));
        if (ttri[t] == ttri[t + 1] || ttri[t + 1] == ttri[t + 2] || ttri[t] == ttri[t + 2]) welded_degenerate.push_back(static_cast<std::uint32_t>(t));
    }
    bool welded_dropped = false;
    // per corner the input vertex whose attributes it shows, and the one whose normal
    std::vector<std::uint32_t> shown = tri, lit = tri;
    const auto normal_at = [&](std::size_t corner) { return facing_of(in.normals[lit[corner]]); };
    // whether two input vertices differ in place, normal and skin at most
    const auto alike = [&in](std::uint32_t a, std::uint32_t b) {
        const auto same = [a, b](const auto& values) { return values.empty() || std::memcmp(&values[a], &values[b], sizeof values[a]) == 0; };
        return a == b || (same(in.uv0) && same(in.uv1) && same(in.uv2) && same(in.uv3) && same(in.colors) && same(in.tangents));
    };
    // a flat shaded triangle shows one normal at its corners, its own
    std::vector<bool> flat(tri.size() / 3, false);
    for (std::size_t t = 0; t + 2 < tri.size() && !in.normals.empty(); t += 3)
        flat[t / 3] = std::min({cosine(normal_at(t), normal_at(t + 1)), cosine(normal_at(t + 1), normal_at(t + 2)), cosine(normal_at(t + 2), normal_at(t))}) > kFlatCos && cosine(normal_at(t), facing_of(pos[tri[t]], pos[tri[t + 1]], pos[tri[t + 2]])) > kCornerCos;
    struct Moving { std::size_t corner; Facing face; };
    std::vector<Moving> moving;                              // the corners a collapse moves and how their triangles face then
    std::vector<std::pair<std::size_t, std::size_t>> pairs;  // the corners at `gone` and at `keep` of each triangle it removes
    while (live > target_triangles) {
        // candidate edges from the live triangles
        std::map<Edge, double> cost;
        for (std::size_t t = 0; t + 2 < ttri.size(); t += 3) {
            if (ttri[t] == 0xFFFFFFFFu) continue;
            const std::uint32_t v[3] = {find(ttri[t]), find(ttri[t + 1]), find(ttri[t + 2])};
            if (v[0] == v[1] || v[1] == v[2] || v[0] == v[2]) continue;
            for (int k = 0; k < 3; ++k) {
                const Edge e = make_edge(v[k], v[(k + 1) % 3]);
                if (cost.contains(e)) continue;
                Quadric sum = quad[e.a];
                sum.add(quad[e.b]);
                // the collapse target is the endpoint that keeps attributes: a locked endpoint wins, else the cheaper one
                const double ca = sum.eval(static_cast<double>(pos[e.a].x), static_cast<double>(pos[e.a].y), static_cast<double>(pos[e.a].z)), cb = sum.eval(static_cast<double>(pos[e.b].x), static_cast<double>(pos[e.b].y), static_cast<double>(pos[e.b].z));
                cost[e] = locked[e.a] == locked[e.b] ? std::min(ca, cb) : locked[e.a] ? ca : cb;
            }
        }
        if (cost.empty()) break;
        // collapse a batch of the cheapest independent edges
        std::vector<std::pair<double, Edge>> order;
        for (const auto& [e, c] : cost) order.emplace_back(c, e);
        std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first || (a.first == b.first && a.second < b.second); });  // equal costs in edge order on every standard library
        std::set<std::uint32_t> touched;
        std::size_t done = 0, removed_this_round = 0;
        const std::size_t batch = std::max<std::size_t>(1, (live - target_triangles) / 4);
        for (const auto& [c, e] : order) {
            if (done >= batch || live <= target_triangles) break;
            if (touched.contains(e.a) || touched.contains(e.b)) continue;
            Quadric sum = quad[e.a];
            sum.add(quad[e.b]);
            const double ca = sum.eval(static_cast<double>(pos[e.a].x), static_cast<double>(pos[e.a].y), static_cast<double>(pos[e.a].z)), cb = sum.eval(static_cast<double>(pos[e.b].x), static_cast<double>(pos[e.b].y), static_cast<double>(pos[e.b].z));
            const std::uint32_t keep = locked[e.a] == locked[e.b] ? (ca <= cb ? e.a : e.b) : locked[e.a] ? e.a : e.b;
            const std::uint32_t gone = keep == e.a ? e.b : e.a;
            // the geometric error: how far an input vertex of either side moves to the kept position
            double moved = 0;
            for (const std::uint32_t side : {gone, keep}) for (const std::uint32_t m : members[side]) { const double mx = static_cast<double>(pos[m].x) - static_cast<double>(pos[keep].x), my = static_cast<double>(pos[m].y) - static_cast<double>(pos[keep].y), mz = static_cast<double>(pos[m].z) - static_cast<double>(pos[keep].z); moved = std::max(moved, std::sqrt(mx * mx + my * my + mz * mz)); }
            if (moved > error_limit) continue;
            // a triangle that would turn far or fall into a line, from which it could turn over unseen, blocks the collapse
            moving.clear();
            pairs.clear();
            bool turns = false;
            for (std::size_t ai = 0; ai < around[gone].size() && !turns; ++ai) {
                const std::size_t t = around[gone][ai];
                if (ttri[t] == 0xFFFFFFFFu) continue;
                const std::uint32_t v[3] = {find(ttri[t]), find(ttri[t + 1]), find(ttri[t + 2])};
                if (v[0] == v[1] || v[1] == v[2] || v[0] == v[2]) continue;
                std::size_t from = 3, to = 3;
                for (std::size_t k = 0; k < 3; ++k) { if (v[k] == gone) from = k; if (v[k] == keep) to = k; }
                if (from == 3) continue;
                if (to < 3) { pairs.emplace_back(t + from, t + to); continue; }  // this triangle disappears
                const Vec3 &p0 = pos[from == 0 ? keep : v[0]], &p1 = pos[from == 1 ? keep : v[1]], &p2 = pos[from == 2 ? keep : v[2]];
                const Facing was = facing_of(pos[v[0]], pos[v[1]], pos[v[2]]), is = facing_of(p0, p1, p2);
                turns = cosine(was, is) < kStepCos || (sliver(is, p0, p1, p2) && !sliver(was, pos[v[0]], pos[v[1]], pos[v[2]]));
                moving.push_back({t + from, is});
            }
            if (turns) continue;
            // a moved corner takes what its side shows at `keep`, behind a texture seam the normal alone
            for (const Moving& m : moving) {
                std::size_t best = tri.size();
                double nearest = -2;
                bool whole = false;
                for (const auto& [at_gone, at_keep] : pairs) {
                    if (!in.normals.empty() && cosine(normal_at(at_gone), normal_at(m.corner)) < kSameCos && shown[at_gone] != shown[m.corner]) continue;
                    const bool all = alike(shown[at_gone], shown[m.corner]);
                    if (whole && !all) continue;
                    const double likeness = in.normals.empty() ? 1.0 : cosine(normal_at(m.corner), normal_at(at_keep));
                    if ((all && !whole) || likeness > nearest || (likeness == nearest && shown[at_keep] < shown[best])) { nearest = likeness; best = at_keep; whole = all; }
                }
                if (best == tri.size()) continue;
                // a normal that stands off the triangle, further than the corner's own, only where the shading changes less with it
                if (const double off = in.normals.empty() ? 1.0 : cosine(normal_at(best), m.face); off < kCornerCos && off < cosine(normal_at(m.corner), m.face) - 1e-3) {
                    const std::size_t k = m.corner % 3, t = m.corner - k;
                    Vec3 p[3];
                    for (std::size_t i = 0; i < 3; ++i) p[i] = pos[i == k ? keep : find(ttri[t + i])];
                    const std::array<double, 3> w = weights_at(pos[gone], p[0], p[1], p[2], m.face);
                    Facing shows;
                    for (std::size_t i = 0; i < 3; ++i) { const Facing n = normal_at(i == k ? best : t + i); shows.x += n.x * w[i]; shows.y += n.y * w[i]; shows.z += n.z * w[i]; }
                    if (apart(shows, normal_at(m.corner)) > apart(normal_at(best), normal_at(m.corner)) * (1.0 - w[k])) continue;
                }
                lit[m.corner] = lit[best];
                if (whole) shown[m.corner] = shown[best];
            }
            collapsed_to[gone] = keep;
            quad[keep] = sum;
            members[keep].insert(members[keep].end(), members[gone].begin(), members[gone].end());
            members[gone].clear();
            touched.insert(e.a); touched.insert(e.b);
            worst = std::max(worst, moved);
            // recount: the triangles that became degenerate all had `gone` (the first collapse also drops the weld's degenerate ones)
            std::size_t removed = 0;
            auto drop_if_degenerate = [&](std::size_t t) {
                if (ttri[t] == 0xFFFFFFFFu) return;
                const std::uint32_t v[3] = {find(ttri[t]), find(ttri[t + 1]), find(ttri[t + 2])};
                if (v[0] == v[1] || v[1] == v[2] || v[0] == v[2]) { ttri[t] = ttri[t + 1] = ttri[t + 2] = 0xFFFFFFFFu; ++removed; }
            };
            if (!welded_dropped) { for (const std::uint32_t t : welded_degenerate) drop_if_degenerate(t); welded_dropped = true; }
            for (const std::uint32_t t : around[gone]) drop_if_degenerate(t);
            for (const std::uint32_t t : around[gone]) if (ttri[t] != 0xFFFFFFFFu) around[keep].push_back(t);
            std::vector<std::uint32_t>().swap(around[gone]);
            live -= removed;
            removed_this_round += removed;
            ++done;
        }
        note_derivation_work();
        if (done == 0 || removed_this_round == 0) break;
    }
    // rebuild: a vertex per place and shown input vertex; skin and blend shapes are the place's, so coincident vertices move as one
    MeshPrimitive out;
    out.name = in.name; out.material = in.material;
    struct Made { std::uint32_t source, vertex; Vec3 normal; };
    std::vector<std::vector<Made>> made(nv);  // per place
    std::vector<std::uint32_t> sources;
    for (std::size_t t = 0; t + 2 < tri.size(); t += 3) {
        const std::uint32_t topo[3] = {find(remap[tri[t]]), find(remap[tri[t + 1]]), find(remap[tri[t + 2]])};
        if (topo[0] == topo[1] || topo[1] == topo[2] || topo[0] == topo[2]) continue;
        // a flat shaded triangle that turned away from its normal shows the way it faces now
        const Facing f = facing_of(pos[topo[0]], pos[topo[1]], pos[topo[2]]);
        const double l = length_of(f);
        const bool own = flat[t / 3] && l > 0 && std::min({cosine(normal_at(t), f), cosine(normal_at(t + 1), f), cosine(normal_at(t + 2), f)}) < kCornerCos;
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t src = shown[t + k], place = remap[src] == topo[k] ? src : topo[k];
            const Vec3 normal = own ? Vec3{static_cast<float>(f.x / l), static_cast<float>(f.y / l), static_cast<float>(f.z / l)} : in.normals.empty() ? Vec3{} : in.normals[lit[t + k]];
            std::vector<Made>& here = made[topo[k]];
            auto at = std::find_if(here.begin(), here.end(), [&](const Made& m) { return alike(m.source, src) && std::memcmp(&m.normal, &normal, sizeof normal) == 0; });
            if (at == here.end()) {
                here.push_back({src, static_cast<std::uint32_t>(out.positions.size()), normal});
                at = here.end() - 1;
                out.positions.push_back(pos[topo[k]]);
                if (!in.shapes.empty()) sources.push_back(place);
                if (!in.normals.empty()) out.normals.push_back(normal);
                if (!in.tangents.empty()) out.tangents.push_back(own || lit[t + k] != src ? tangent_on(in.tangents[src], normal) : in.tangents[src]);
                if (!in.uv0.empty()) out.uv0.push_back(in.uv0[src]);
                if (!in.uv1.empty()) out.uv1.push_back(in.uv1[src]);
                if (!in.uv2.empty()) out.uv2.push_back(in.uv2[src]);
                if (!in.uv3.empty()) out.uv3.push_back(in.uv3[src]);
                if (!in.colors.empty()) out.colors.push_back(in.colors[src]);
                if (!in.joints.empty()) for (int j = 0; j < 4; ++j) { out.joints.push_back(in.joints[place * 4 + static_cast<std::size_t>(j)]); out.weights.push_back(in.weights[place * 4 + static_cast<std::size_t>(j)]); }
                if (!in.joints1.empty()) for (int j = 0; j < 4; ++j) { out.joints1.push_back(in.joints1[place * 4 + static_cast<std::size_t>(j)]); out.weights1.push_back(in.weights1[place * 4 + static_cast<std::size_t>(j)]); }
            }
            out.indices.push_back(at->vertex);
        }
    }
    measure_level(out);
    remap_shapes(in.shapes, sources, out);
    if (kept != nullptr) {
        // every input vertex: the output vertex it collapsed into (the one that shows it first), none when that place left no triangle
        for (std::uint32_t i = 0; i < nv; ++i) {
            const std::vector<Made>& here = made[find(remap[i])];
            const auto at = std::find_if(here.begin(), here.end(), [i](const Made& m) { return m.source == i; });
            (*kept)[i] = at != here.end() ? at->vertex : here.empty() ? 0xFFFFFFFFu : here.front().vertex;
        }
    }
    error_out = static_cast<float>(worst);
    return out;
}

MeshletSet build_meshlets(const MeshPrimitive& in, std::uint32_t max_vertices, std::uint32_t max_triangles) {
    MeshletSet set;
    const std::size_t ntri = in.indices.size() / 3;
    if (ntri == 0) return set;
    // adjacency: triangles per vertex
    std::vector<std::vector<std::uint32_t>> tris_of(in.positions.size());
    for (std::uint32_t t = 0; t < ntri; ++t) for (int k = 0; k < 3; ++k) tris_of[in.indices[t * 3 + static_cast<std::size_t>(k)]].push_back(t);
    std::vector<bool> used(ntri, false);
    std::size_t remaining = ntri;
    std::uint32_t seed = 0;
    while (remaining > 0) {
        note_derivation_work();
        while (seed < ntri && used[seed]) ++seed;
        Meshlet m;
        m.vertex_offset = static_cast<std::uint32_t>(set.meshlet_vertices.size());
        m.triangle_offset = static_cast<std::uint32_t>(set.meshlet_triangles.size());
        std::map<std::uint32_t, std::uint8_t> local;
        std::vector<std::uint32_t> frontier{seed};
        std::set<std::uint32_t> in_frontier{seed};
        while (!frontier.empty() && m.triangle_count < max_triangles) {
            // pick the frontier triangle that adds the fewest new vertices
            std::size_t best = 0;
            int best_new = 4;
            for (std::size_t i = 0; i < frontier.size(); ++i) {
                int added = 0;
                for (int k = 0; k < 3; ++k) if (!local.contains(in.indices[frontier[i] * 3 + static_cast<std::size_t>(k)])) ++added;
                if (added < best_new) { best_new = added; best = i; }
            }
            const std::uint32_t t = frontier[best];
            frontier.erase(frontier.begin() + static_cast<std::ptrdiff_t>(best));
            if (used[t]) continue;
            if (local.size() + static_cast<std::size_t>(best_new) > max_vertices) { if (m.triangle_count == 0) { /* a single triangle always fits */ } else continue; }
            used[t] = true;
            --remaining;
            for (int k = 0; k < 3; ++k) {
                const std::uint32_t v = in.indices[t * 3 + static_cast<std::size_t>(k)];
                auto it = local.find(v);
                if (it == local.end()) { it = local.emplace(v, static_cast<std::uint8_t>(local.size())).first; set.meshlet_vertices.push_back(v); }
                set.meshlet_triangles.push_back(it->second);
                for (const std::uint32_t n : tris_of[v]) if (!used[n] && !in_frontier.contains(n)) { frontier.push_back(n); in_frontier.insert(n); }
            }
            ++m.triangle_count;
        }
        m.vertex_count = static_cast<std::uint32_t>(local.size());
        // bounds and normal cone
        float cx = 0, cy = 0, cz = 0;
        for (const auto& [v, l] : local) { cx += in.positions[v].x; cy += in.positions[v].y; cz += in.positions[v].z; }
        cx /= static_cast<float>(local.size()); cy /= static_cast<float>(local.size()); cz /= static_cast<float>(local.size());
        float r = 0;
        for (const auto& [v, l] : local) { const float dx = in.positions[v].x - cx, dy = in.positions[v].y - cy, dz = in.positions[v].z - cz; r = std::max(r, std::sqrt(dx * dx + dy * dy + dz * dz)); }
        m.center[0] = cx; m.center[1] = cy; m.center[2] = cz; m.radius = r;
        float ax = 0, ay = 0, az = 0;
        std::vector<Vec3> normals;
        for (std::uint32_t i = 0; i < m.triangle_count; ++i) {
            const std::uint32_t a = set.meshlet_vertices[m.vertex_offset + set.meshlet_triangles[m.triangle_offset + i * 3]], b = set.meshlet_vertices[m.vertex_offset + set.meshlet_triangles[m.triangle_offset + i * 3 + 1]], c = set.meshlet_vertices[m.vertex_offset + set.meshlet_triangles[m.triangle_offset + i * 3 + 2]];
            const Vec3 &p0 = in.positions[a], &p1 = in.positions[b], &p2 = in.positions[c];
            Vec3 n{(p1.y - p0.y) * (p2.z - p0.z) - (p1.z - p0.z) * (p2.y - p0.y), (p1.z - p0.z) * (p2.x - p0.x) - (p1.x - p0.x) * (p2.z - p0.z), (p1.x - p0.x) * (p2.y - p0.y) - (p1.y - p0.y) * (p2.x - p0.x)};
            const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
            if (l > 1e-12f) { n.x /= l; n.y /= l; n.z /= l; normals.push_back(n); ax += n.x; ay += n.y; az += n.z; }
        }
        const float al = std::sqrt(ax * ax + ay * ay + az * az);
        if (al > 1e-6f && !normals.empty()) {
            ax /= al; ay /= al; az /= al;
            float min_dot = 1;
            for (const Vec3& n : normals) min_dot = std::min(min_dot, n.x * ax + n.y * ay + n.z * az);
            m.cone_axis[0] = ax; m.cone_axis[1] = ay; m.cone_axis[2] = az;
            m.cone_cutoff = min_dot <= 0.1f ? 1.0f : std::sqrt(1.0f - min_dot * min_dot);  // sin of the half angle; 1 = cull nothing
        }
        set.meshlets.push_back(m);
    }
    return set;
}

namespace {
void put(std::vector<std::uint8_t>& o, const void* p, std::size_t n) { if (n == 0 || p == nullptr) return; o.insert(o.end(), static_cast<const std::uint8_t*>(p), static_cast<const std::uint8_t*>(p) + n); }
template <typename T> void put_vec(std::vector<std::uint8_t>& o, const std::vector<T>& v) { const std::uint32_t n = static_cast<std::uint32_t>(v.size()); put(o, &n, 4); put(o, v.data(), v.size() * sizeof(T)); }
template <typename T> bool get_vec(std::span<const std::uint8_t> b, std::size_t& p, std::vector<T>& v) { if (p + 4 > b.size()) return false; std::uint32_t n; std::memcpy(&n, b.data() + p, 4); p += 4; if (!core::in_bounds(b.size(), p, std::size_t{n}, sizeof(T))) return false; v.resize(n); if (n != 0) std::memcpy(v.data(), b.data() + p, static_cast<std::size_t>(n) * sizeof(T)); p += static_cast<std::size_t>(n) * sizeof(T); return true; }
}  // namespace

std::vector<std::uint8_t> serialize_mesh_blob(const MeshBlob& blob) {
    const bool shaped = std::any_of(blob.lods.begin(), blob.lods.end(), [](const auto& l) { return !l.mesh.shapes.empty(); });
    const auto* magic = reinterpret_cast<const std::uint8_t*>(shaped ? "JAGEMSH4" : "JAGEMSH3");
    std::vector<std::uint8_t> out(magic, magic + 8);
    const std::uint32_t nl = static_cast<std::uint32_t>(blob.lods.size());
    put(out, &nl, 4);
    for (const LodLevel& l : blob.lods) {
        put(out, &l.error, 4); put(out, &l.screen_fraction, 4);
        put_vec(out, l.mesh.positions); put_vec(out, l.mesh.normals); put_vec(out, l.mesh.tangents); put_vec(out, l.mesh.uv0); put_vec(out, l.mesh.uv1); put_vec(out, l.mesh.uv2); put_vec(out, l.mesh.uv3); put_vec(out, l.mesh.colors); put_vec(out, l.mesh.joints); put_vec(out, l.mesh.weights); put_vec(out, l.mesh.joints1); put_vec(out, l.mesh.weights1); put_vec(out, l.mesh.indices);
        if (shaped) {
            const auto count = static_cast<std::uint32_t>(l.mesh.shapes.size());
            put(out, &count, 4);
            for (const auto& shape : l.mesh.shapes) {
                put_vec(out, std::vector<char>(shape.name.begin(), shape.name.end()));
                put(out, &shape.threshold, 4);
                put(out, &shape.initial, 4);
                put_vec(out, shape.deltas);
            }
        }
        put(out, &l.mesh.bounds_min, 12); put(out, &l.mesh.bounds_max, 12);
    }
    put_vec(out, blob.meshlets.meshlets); put_vec(out, blob.meshlets.meshlet_vertices); put_vec(out, blob.meshlets.meshlet_triangles);
    return out;
}

bool meshlets_consistent(const MeshletSet& set, std::size_t vertices) noexcept {
    for (const std::uint32_t v : set.meshlet_vertices) if (v >= vertices) return false;
    for (const Meshlet& m : set.meshlets) {
        if (std::uint64_t{m.vertex_offset} + m.vertex_count > set.meshlet_vertices.size() || m.vertex_count > 256) return false;
        if (std::uint64_t{m.triangle_offset} + std::uint64_t{m.triangle_count} * 3 > set.meshlet_triangles.size()) return false;
        for (std::uint64_t i = 0; i < std::uint64_t{m.triangle_count} * 3; ++i) if (set.meshlet_triangles[static_cast<std::size_t>(m.triangle_offset + i)] >= m.vertex_count) return false;
    }
    return true;
}

bool deserialize_mesh_blob(std::span<const std::uint8_t> b, MeshBlob& out) {
    if (b.size() < 12) return false;
    const bool shaped = std::memcmp(b.data(), "JAGEMSH4", 8) == 0;
    if (!shaped && std::memcmp(b.data(), "JAGEMSH3", 8) != 0) return false;
    std::size_t p = 8;
    std::uint32_t nl;
    std::memcpy(&nl, b.data() + p, 4); p += 4;
    if (nl > 16) return false;
    out = MeshBlob{};
    out.lods.resize(nl);
    for (LodLevel& l : out.lods) {
        if (p + 8 > b.size()) return false;
        std::memcpy(&l.error, b.data() + p, 4); p += 4; std::memcpy(&l.screen_fraction, b.data() + p, 4); p += 4;
        if (!get_vec(b, p, l.mesh.positions) || !get_vec(b, p, l.mesh.normals) || !get_vec(b, p, l.mesh.tangents) || !get_vec(b, p, l.mesh.uv0) || !get_vec(b, p, l.mesh.uv1)) return false;
        if (!get_vec(b, p, l.mesh.uv2) || !get_vec(b, p, l.mesh.uv3)) return false;
        if (!get_vec(b, p, l.mesh.colors) || !get_vec(b, p, l.mesh.joints) || !get_vec(b, p, l.mesh.weights) || !get_vec(b, p, l.mesh.joints1) || !get_vec(b, p, l.mesh.weights1) || !get_vec(b, p, l.mesh.indices)) return false;
        if (shaped) {
            std::uint32_t count;
            if (p + 4 > b.size()) return false;
            std::memcpy(&count, b.data() + p, 4); p += 4;
            if (count > (b.size() - p) / 16) return false;
            for (std::uint32_t i = 0; i < count; ++i) {
                std::vector<char> name;
                if (!get_vec(b, p, name) || p + 8 > b.size()) return false;
                ShapeFrame shape;
                shape.name.assign(name.begin(), name.end());
                std::memcpy(&shape.threshold, b.data() + p, 4); p += 4;
                std::memcpy(&shape.initial, b.data() + p, 4); p += 4;
                if (!get_vec(b, p, shape.deltas)) return false;
                l.mesh.shapes.push_back(std::move(shape));
            }
        }
        if (p + 24 > b.size()) return false;
        std::memcpy(&l.mesh.bounds_min, b.data() + p, 12); p += 12; std::memcpy(&l.mesh.bounds_max, b.data() + p, 12); p += 12;
    }
    if (!get_vec(b, p, out.meshlets.meshlets) || !get_vec(b, p, out.meshlets.meshlet_vertices) || !get_vec(b, p, out.meshlets.meshlet_triangles)) return false;
    for (const LodLevel& l : out.lods) if (!primitive_consistent(l.mesh)) return false;
    return meshlets_consistent(out.meshlets, out.lods.empty() ? 0 : out.lods[0].mesh.positions.size());
}

core::Sha256 mesh_derivation_key(const core::Sha256& intermediate_hash, std::string_view primitive, const MeshTarget& t) {
    DerivationKey k;
    k.input("intermediate", intermediate_hash);
    k.input("primitive", primitive);
    k.input("encoder", "jage-mesh");
    k.input("version", static_cast<std::uint64_t>(kMeshEncoderVersion));
    // every field as the producer reads it: the floats by their bits, the limits apart
    k.input("lods", static_cast<std::uint64_t>(t.lod_levels));
    k.input("dense", static_cast<std::uint64_t>(t.dense_triangles));
    k.input("ratio", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(t.lod_ratio)));
    k.input("error", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(t.max_error)));
    k.input("meshlets", static_cast<std::uint64_t>(t.meshlets ? 1 : 0));
    k.input("meshlet_vertices", static_cast<std::uint64_t>(t.meshlets ? t.max_meshlet_vertices : 0));
    k.input("meshlet_triangles", static_cast<std::uint64_t>(t.meshlets ? t.max_meshlet_triangles : 0));
    return k.finish();
}

MeshPrimitive scaled_primitive(MeshPrimitive m, Vec3 scale, Vec3 offset) {
    m.shapes.clear();
    for (Vec3& p : m.positions) p = {p.x * scale.x + offset.x, p.y * scale.y + offset.y, p.z * scale.z + offset.z};
    for (Vec3& n : m.normals) {
        const float nx = n.x / scale.x, ny = n.y / scale.y, nz = n.z / scale.z, l = std::sqrt(nx * nx + ny * ny + nz * nz);
        n = {nx / l, ny / l, nz / l};
    }
    return m;
}

namespace {
double squared(const Vec3& a, const Vec3& b) {
    const double x = static_cast<double>(a.x) - static_cast<double>(b.x), y = static_cast<double>(a.y) - static_cast<double>(b.y), z = static_cast<double>(a.z) - static_cast<double>(b.z);
    return x * x + y * y + z * z;
}
Vec3 along(const Vec3& a, const Vec3& b, double t) {
    return {static_cast<float>(static_cast<double>(a.x) + t * (static_cast<double>(b.x) - static_cast<double>(a.x))), static_cast<float>(static_cast<double>(a.y) + t * (static_cast<double>(b.y) - static_cast<double>(a.y))),
            static_cast<float>(static_cast<double>(a.z) + t * (static_cast<double>(b.z) - static_cast<double>(a.z)))};
}
double dot(const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& d) {  // (b - a) . (d - c)
    return (static_cast<double>(b.x) - static_cast<double>(a.x)) * (static_cast<double>(d.x) - static_cast<double>(c.x)) + (static_cast<double>(b.y) - static_cast<double>(a.y)) * (static_cast<double>(d.y) - static_cast<double>(c.y)) +
           (static_cast<double>(b.z) - static_cast<double>(a.z)) * (static_cast<double>(d.z) - static_cast<double>(c.z));
}
double segment_distance(const Vec3& p, const Vec3& a, const Vec3& b) {
    const double l = dot(a, b, a, b);
    return squared(p, l > 0 ? along(a, b, std::clamp(dot(a, b, a, p) / l, 0.0, 1.0)) : a);
}
// The squared distance from a point to a triangle: its plane where the foot lies inside, else the nearest edge.
double triangle_distance(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c) {
    const double d00 = dot(a, b, a, b), d01 = dot(a, b, a, c), d11 = dot(a, c, a, c), d20 = dot(a, p, a, b), d21 = dot(a, p, a, c), den = d00 * d11 - d01 * d01;
    if (den > 0) {
        const double v = (d11 * d20 - d01 * d21) / den, w = (d00 * d21 - d01 * d20) / den;
        if (v >= 0 && w >= 0 && v + w <= 1) {
            const double x = static_cast<double>(a.x) + v * (static_cast<double>(b.x) - static_cast<double>(a.x)) + w * (static_cast<double>(c.x) - static_cast<double>(a.x)) - static_cast<double>(p.x);
            const double y = static_cast<double>(a.y) + v * (static_cast<double>(b.y) - static_cast<double>(a.y)) + w * (static_cast<double>(c.y) - static_cast<double>(a.y)) - static_cast<double>(p.y);
            const double z = static_cast<double>(a.z) + v * (static_cast<double>(b.z) - static_cast<double>(a.z)) + w * (static_cast<double>(c.z) - static_cast<double>(a.z)) - static_cast<double>(p.z);
            return x * x + y * y + z * z;
        }
    }
    return std::min(segment_distance(p, a, b), std::min(segment_distance(p, b, c), segment_distance(p, a, c)));
}
double axis(const Vec3& v, int k) { return static_cast<double>(k == 0 ? v.x : k == 1 ? v.y : v.z); }

// The triangles of a mesh in a uniform grid, for the distance from a point to its surface.
class SurfaceGrid {
public:
    explicit SurfaceGrid(const MeshPrimitive& m) : mesh_(m) {
        for (const std::uint32_t i : m.indices) for (int k = 0; k < 3; ++k) { lo_[k] = std::min(lo_[k], axis(m.positions[i], k)); hi_[k] = std::max(hi_[k], axis(m.positions[i], k)); }
        const std::size_t triangles = m.indices.size() / 3;
        balls_.reserve(triangles);
        for (std::size_t t = 0; t < triangles; ++t) {
            Ball b{};
            for (int k = 0; k < 3; ++k) { const Bounds e = bounds_of(t, k); b.at[k] = (e.lo + e.hi) * 0.5; }
            for (std::size_t c = 0; c < 3; ++c) { const Vec3& v = m.positions[m.indices[t * 3 + c]]; b.radius = std::max(b.radius, std::sqrt(square(axis(v, 0) - b.at[0]) + square(axis(v, 1) - b.at[1]) + square(axis(v, 2) - b.at[2]))); }
            balls_.push_back(b);
        }
        // about a cell a triangle over the box, coarser where large triangles would fill too many cells
        int along_side = 4;
        size_cells(along_side);
        while (along_side < 256 && first_.size() < triangles) size_cells(along_side *= 2);
        while (entries() > triangles * 16 && along_side > 4) size_cells(along_side /= 2);
        std::size_t sum = 0;
        for (std::size_t t = 0; t < triangles; ++t) each_cell(t, [&](std::size_t c) { ++first_[c + 1]; });
        for (std::size_t& f : first_) f = sum += f;
        entries_.resize(sum);
        std::vector<std::size_t> next(first_.begin(), first_.end() - 1);
        for (std::size_t t = 0; t < triangles; ++t) each_cell(t, [&](std::size_t c) { entries_[next[c]++] = static_cast<std::uint32_t>(t); });
    }
    // `near` is a triangle to begin with and becomes the closest one; it saves work and never changes the result.
    [[nodiscard]] double squared_distance(const Vec3& p, std::uint32_t& near) const {
        if (balls_.empty()) return 1e60;
        const double at_p[3] = {axis(p, 0), axis(p, 1), axis(p, 2)};
        const int c[3] = {cell_of(at_p[0], 0), cell_of(at_p[1], 1), cell_of(at_p[2], 2)};
        double best = distance_to(p, near), reach = std::sqrt(best) * kSlack;
        const int rings = std::max(n_[0], std::max(n_[1], n_[2]));
        for (int r = 0; r <= rings; ++r) {
            // every cell of the ring is at least r - 1 cells away
            if (r > 1 && reach <= (r - 1) * cell_) break;
            for (int z = std::max(0, c[2] - r); z <= std::min(n_[2] - 1, c[2] + r); ++z) for (int y = std::max(0, c[1] - r); y <= std::min(n_[1] - 1, c[1] + r); ++y) {
                const bool shell = z == c[2] - r || z == c[2] + r || y == c[1] - r || y == c[1] + r;
                const double row = square(gap(at_p[1], y, 1)) + square(gap(at_p[2], z, 2));
                if (row > reach * reach) continue;
                for (int x = c[0] - r; x <= c[0] + r; x += shell || r == 0 ? 1 : 2 * r) {
                    if (x < 0 || x >= n_[0] || row + square(gap(at_p[0], x, 0)) > reach * reach) continue;
                    const std::size_t cell = at(x, y, z);
                    for (std::size_t e = first_[cell]; e < first_[cell + 1]; ++e) {
                        const Ball& b = balls_[entries_[e]];
                        if (square(at_p[0] - b.at[0]) + square(at_p[1] - b.at[1]) + square(at_p[2] - b.at[2]) > square(b.radius * kSlack + reach)) continue;
                        const double d = distance_to(p, entries_[e]);
                        if (d < best) { best = d; reach = std::sqrt(best) * kSlack; near = entries_[e]; }
                    }
                }
            }
        }
        return best;
    }

private:
    struct Ball { double at[3], radius; };
    struct Bounds { double lo, hi; };
    static constexpr double kSlack = 1.0 + 1e-6;  // a bound that rounding brought too close skips no triangle
    static double square(double v) { return v * v; }
    [[nodiscard]] Bounds bounds_of(std::size_t t, int k) const {
        const double a = axis(mesh_.positions[mesh_.indices[t * 3]], k), b = axis(mesh_.positions[mesh_.indices[t * 3 + 1]], k), c = axis(mesh_.positions[mesh_.indices[t * 3 + 2]], k);
        return {std::min(a, std::min(b, c)), std::max(a, std::max(b, c))};
    }
    [[nodiscard]] double distance_to(const Vec3& p, std::uint32_t t) const { return triangle_distance(p, mesh_.positions[mesh_.indices[t * 3]], mesh_.positions[mesh_.indices[t * 3 + 1]], mesh_.positions[mesh_.indices[t * 3 + 2]]); }
    void size_cells(int along_side) {
        cell_ = std::max(std::max(hi_[0] - lo_[0], hi_[1] - lo_[1]), std::max(hi_[2] - lo_[2], 1e-9)) / along_side;
        for (int k = 0; k < 3; ++k) n_[k] = std::clamp(static_cast<int>((hi_[k] - lo_[k]) / cell_) + 1, 1, along_side + 1);
        first_.assign(static_cast<std::size_t>(n_[0]) * static_cast<std::size_t>(n_[1]) * static_cast<std::size_t>(n_[2]) + 1, 0);
    }
    template <class F> void each_cell(std::size_t t, const F& f) const {
        int from[3], to[3];
        for (int k = 0; k < 3; ++k) { const Bounds e = bounds_of(t, k); from[k] = cell_of(e.lo, k); to[k] = cell_of(e.hi, k); }
        for (int z = from[2]; z <= to[2]; ++z) for (int y = from[1]; y <= to[1]; ++y) for (int x = from[0]; x <= to[0]; ++x) f(at(x, y, z));
    }
    [[nodiscard]] std::size_t entries() const {
        std::size_t n = 0;
        for (std::size_t t = 0; t < balls_.size(); ++t) {
            std::size_t cells = 1;
            for (int k = 0; k < 3; ++k) { const Bounds e = bounds_of(t, k); cells *= static_cast<std::size_t>(cell_of(e.hi, k) - cell_of(e.lo, k) + 1); }
            n += cells;
        }
        return n;
    }
    // How far a coordinate lies outside a row of cells; the outer rows reach to the box, which holds every triangle.
    [[nodiscard]] double gap(double v, int i, int k) const { const double from = lo_[k] + i * cell_; return std::max(0.0, std::max(from - v, v - (from + cell_)) - cell_ * 1e-6); }
    [[nodiscard]] int cell_of(double v, int k) const { return std::clamp(static_cast<int>(std::clamp((v - lo_[k]) / cell_, 0.0, 1e6)), 0, n_[k] - 1); }
    [[nodiscard]] std::size_t at(int x, int y, int z) const { return (static_cast<std::size_t>(z) * static_cast<std::size_t>(n_[1]) + static_cast<std::size_t>(y)) * static_cast<std::size_t>(n_[0]) + static_cast<std::size_t>(x); }
    const MeshPrimitive& mesh_;
    double lo_[3] = {1e30, 1e30, 1e30}, hi_[3] = {-1e30, -1e30, -1e30}, cell_ = 1;
    int n_[3] = {1, 1, 1};
    std::vector<Ball> balls_;
    std::vector<std::size_t> first_;  // per cell where its entries begin, one more at the end
    std::vector<std::uint32_t> entries_;
};

// The distance between two surfaces both ways, at the corners, edge middles and centres of up to 16384 triangles of each: the largest, or the root mean square.
// `of_a` is the grid of `a` where the caller keeps it.
float surface_distance(const MeshPrimitive& a, const MeshPrimitive& b, bool mean, const SurfaceGrid* of_a = nullptr) {
    double worst = 0, sum = 0;
    std::size_t count = 0;
    for (const bool forth : {true, false}) {
        const MeshPrimitive &from = forth ? a : b, &to = forth ? b : a;
        std::optional<SurfaceGrid> own;
        const SurfaceGrid& grid = !forth && of_a != nullptr ? *of_a : own.emplace(to);
        const std::size_t triangles = from.indices.size() / 3, step = std::max<std::size_t>(1, triangles / 16384), taken = (triangles + step - 1) / step;
        std::vector<std::array<double, 7>> away(taken);
        in_parts("mesh-distance", taken, 256, [&](std::size_t begin, std::size_t end) {
            std::uint32_t near = 0;
            for (std::size_t i = begin; i < end; ++i) {
                const std::size_t t = i * step;
                const Vec3 p[3] = {from.positions[from.indices[t * 3]], from.positions[from.indices[t * 3 + 1]], from.positions[from.indices[t * 3 + 2]]};
                const Vec3 ab = along(p[0], p[1], 0.5), bc = along(p[1], p[2], 0.5), ca = along(p[2], p[0], 0.5);
                std::size_t n = 0;
                for (const Vec3& s : {p[0], p[1], p[2], ab, bc, ca, along(ab, p[2], 1.0 / 3.0)}) away[i][n++] = grid.squared_distance(s, near);
            }
        });
        double side = 0;
        for (const std::array<double, 7>& ds : away) for (const double d : ds) { worst = std::max(worst, d); side += d; }
        if (taken != 0) { sum += side / static_cast<double>(taken * 7); ++count; }
    }
    return static_cast<float>(std::sqrt(mean ? (count != 0 ? sum / static_cast<double>(count) : 0.0) : worst));
}

double triangle_area(const Vec3& a, const Vec3& b, const Vec3& c) {
    const double d00 = dot(a, b, a, b), d01 = dot(a, b, a, c), d11 = dot(a, c, a, c);
    return 0.5 * std::sqrt(std::max(0.0, d00 * d11 - d01 * d01));
}
double area_of(const MeshPrimitive& m, std::size_t t) { return triangle_area(m.positions[m.indices[t]], m.positions[m.indices[t + 1]], m.positions[m.indices[t + 2]]); }

// The separate pieces of a mesh, joined where vertices share a position.
struct Pieces {
    std::vector<std::uint32_t> of, place;  // per vertex its piece, and the first vertex at its position
    std::vector<Vec3> centre;
    std::vector<double> diagonal, area;
    std::vector<std::uint32_t> triangles;
    std::vector<bool> tube;               // its surface closes around it, as a stem's does
    double median = 0, median_area = 0;  // of the diagonals and the areas
    std::vector<bool> stem;              // a tube, or longer than two leaves and narrow; dropped as leaves are, never widened for one that is
    // A twig among leaves: it is never dropped and never widened for one that is.
    [[nodiscard]] bool large(std::size_t i) const { return diagonal[i] > median * 4 || area[i] > median_area * 4; }
    // The pieces are those of a finer level, all or the `kept` ones in their order: each stays what it was there.
    void as_in(const Pieces& finer, const std::vector<bool>& kept) {
        std::vector<bool> t, s;
        for (std::size_t i = 0; i < finer.tube.size(); ++i) if (kept.empty() || kept[i]) { t.push_back(finer.tube[i]); s.push_back(finer.stem[i]); }
        if (t.size() == tube.size()) { tube = std::move(t); stem = std::move(s); }
    }
};
Pieces pieces_of(const MeshPrimitive& m) {
    Pieces out;
    const std::size_t nv = m.positions.size();
    std::vector<std::uint32_t> parent = places_of(m.positions);
    out.place = parent;
    const auto root = [&](std::uint32_t v) { while (parent[v] != v) { parent[v] = parent[parent[v]]; v = parent[v]; } return v; };
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) for (std::size_t k = 1; k < 3; ++k) {
        const std::uint32_t a = root(m.indices[t]), b = root(m.indices[t + k]);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
    }
    std::vector<std::uint32_t> number(nv, 0xFFFFFFFFu);
    out.of.assign(nv, 0xFFFFFFFFu);
    std::vector<Vec3> lo, hi;
    std::vector<std::array<double, 3>> facing;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        std::uint32_t& n = number[root(m.indices[t])];
        if (n == 0xFFFFFFFFu) {
            n = static_cast<std::uint32_t>(out.triangles.size());
            out.triangles.push_back(0); out.area.push_back(0); facing.push_back({0, 0, 0});
            lo.push_back(m.positions[m.indices[t]]); hi.push_back(m.positions[m.indices[t]]);
        }
        ++out.triangles[n];
        out.area[n] += area_of(m, t);
        const Vec3 &a = m.positions[m.indices[t]], &b = m.positions[m.indices[t + 1]], &c = m.positions[m.indices[t + 2]];
        for (int k = 0; k < 3; ++k) { const int u = (k + 1) % 3, w = (k + 2) % 3; facing[n][static_cast<std::size_t>(k)] += 0.5 * ((axis(b, u) - axis(a, u)) * (axis(c, w) - axis(a, w)) - (axis(b, w) - axis(a, w)) * (axis(c, u) - axis(a, u))); }
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = m.indices[t + k];
            const Vec3& p = m.positions[v];
            out.of[v] = n;
            lo[n] = {std::min(lo[n].x, p.x), std::min(lo[n].y, p.y), std::min(lo[n].z, p.z)};
            hi[n] = {std::max(hi[n].x, p.x), std::max(hi[n].y, p.y), std::max(hi[n].z, p.z)};
        }
    }
    for (std::size_t i = 0; i < lo.size(); ++i) { out.centre.push_back(along(lo[i], hi[i], 0.5)); out.diagonal.push_back(std::sqrt(squared(lo[i], hi[i]))); }
    const auto middle = [](std::vector<double> d) { if (d.empty()) return 0.0; std::nth_element(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(d.size() / 2), d.end()); return d[d.size() / 2]; };
    out.median = middle(out.diagonal);
    out.median_area = middle(out.area);
    // the sides of a tube face away from each other; so do the two sides of a leaf, which has each triangle twice
    for (std::size_t i = 0; i < lo.size(); ++i) out.tube.push_back(std::sqrt(facing[i][0] * facing[i][0] + facing[i][1] * facing[i][1] + facing[i][2] * facing[i][2]) < out.area[i] * 0.3);
    std::set<std::array<std::uint32_t, 3>> seen;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const std::uint32_t n = out.of[m.indices[t]];
        if (!out.tube[n]) continue;
        std::array<std::uint32_t, 3> places = {out.place[m.indices[t]], out.place[m.indices[t + 1]], out.place[m.indices[t + 2]]};
        std::sort(places.begin(), places.end());
        if (!seen.insert(places).second) out.tube[n] = false;
    }
    for (std::size_t i = 0; i < lo.size(); ++i) out.stem.push_back(out.tube[i] || (out.diagonal[i] > out.median * 2 && out.diagonal[i] * out.diagonal[i] > out.area[i] * 4));
    return out;
}
// Leaf cards and grass blades: many open pieces of few triangles, each small in the mesh. Closed pieces (boxes, stones) or tubes (a
// tree's limbs) mark a mesh of another kind.
bool made_of_cards(const MeshPrimitive& m, const Pieces& p) {
    if (p.triangles.size() < 32 || m.indices.size() / 3 > p.triangles.size() * 32 || !m.joints.empty() || !m.shapes.empty()) return false;
    if (p.median * 10 > std::sqrt(squared(m.bounds_min, m.bounds_max))) return false;
    if (static_cast<std::size_t>(std::count(p.tube.begin(), p.tube.end(), true)) * 2 > p.tube.size()) return false;
    const std::vector<std::uint32_t>& topology = p.place;
    struct Use { int count = 0; std::uint32_t piece = 0; };  // the triangle's piece: the first vertex at a position may be one no triangle uses
    std::map<Edge, Use> uses;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) for (std::size_t k = 0; k < 3; ++k) {
        Use& u = uses[make_edge(topology[m.indices[t + k]], topology[m.indices[t + (k + 1) % 3]])];
        ++u.count;
        u.piece = p.of[m.indices[t]];
    }
    std::vector<bool> open(p.triangles.size(), false);
    for (const auto& [e, u] : uses) if (u.count == 1) open[u.piece] = true;
    const std::size_t closed = static_cast<std::size_t>(std::count(open.begin(), open.end(), false));
    return closed * 20 <= open.size();
}

// How a piece lies: the direction of its length and a curve of second degree along it, which a bent blade follows too.
struct PieceFrame {
    double along[3] = {1, 0, 0}, from = 0;  // the length's direction, and where the middle of the length lies on it
    double curve[3][3] = {};                // per axis: constant, linear, square of the place in -1 to 1
    double length = 0, width = 0;
    [[nodiscard]] double place(const Vec3& v) const { return length > 0 ? (axis(v, 0) * along[0] + axis(v, 1) * along[1] + axis(v, 2) * along[2] - from) / (length * 0.5) : 0.0; }
    [[nodiscard]] double line(double t, int k) const { return curve[k][0] + t * (curve[k][1] + t * curve[k][2]); }
};
std::vector<PieceFrame> frames_of(const MeshPrimitive& m, const Pieces& p) {
    struct Sums { double n = 0, at[3] = {}, spread[3][3] = {}, low = 1e30, high = -1e30, ends = 0, t[5] = {}, pt[3][3] = {}, facing[3] = {}; };
    std::vector<Sums> sums(p.triangles.size());
    std::vector<PieceFrame> out(sums.size());
    const auto each = [&](const auto& f) { for (std::size_t v = 0; v < m.positions.size(); ++v) if (p.of[v] != 0xFFFFFFFFu) f(m.positions[v], sums[p.of[v]], out[p.of[v]]); };
    each([](const Vec3& v, Sums& q, PieceFrame&) { q.n += 1; for (int k = 0; k < 3; ++k) q.at[k] += axis(v, k); });
    for (Sums& q : sums) for (double& c : q.at) c /= std::max(1.0, q.n);
    each([](const Vec3& v, Sums& q, PieceFrame&) { for (int a = 0; a < 3; ++a) for (int b = 0; b < 3; ++b) q.spread[a][b] += (axis(v, a) - q.at[a]) * (axis(v, b) - q.at[b]); });
    for (std::size_t i = 0; i < sums.size(); ++i) {
        const Sums& q = sums[i];
        const int widest = q.spread[0][0] >= q.spread[1][1] && q.spread[0][0] >= q.spread[2][2] ? 0 : q.spread[1][1] >= q.spread[2][2] ? 1 : 2;
        double d[3] = {q.spread[0][widest], q.spread[1][widest], q.spread[2][widest]};
        for (int step = 0; step < 24; ++step) {
            double next[3] = {0, 0, 0};
            for (int a = 0; a < 3; ++a) for (int b = 0; b < 3; ++b) next[a] += q.spread[a][b] * d[b];
            const double size = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2]);
            if (!(size > 0)) break;
            for (int k = 0; k < 3; ++k) out[i].along[k] = d[k] = next[k] / size;
        }
    }
    each([](const Vec3& v, Sums& q, PieceFrame& f) { const double t = axis(v, 0) * f.along[0] + axis(v, 1) * f.along[1] + axis(v, 2) * f.along[2]; q.low = std::min(q.low, t); q.high = std::max(q.high, t); });
    for (std::size_t i = 0; i < sums.size(); ++i) {
        out[i].length = std::max(0.0, sums[i].high - sums[i].low);
        out[i].from = (sums[i].high + sums[i].low) * 0.5;
        out[i].width = out[i].length > 0 ? p.area[i] / out[i].length : 0.0;
    }
    each([](const Vec3& v, Sums& q, PieceFrame& f) {
        double power = 1;
        const double t = f.place(v);
        if (std::fabs(t) > 0.8) q.ends += 1;
        for (int e = 0; e < 5; ++e, power *= t) { q.t[e] += power; if (e < 3) for (int k = 0; k < 3; ++k) q.pt[k][e] += power * (axis(v, k) - q.at[k]); }
    });
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const Vec3 &u = m.positions[m.indices[t]], &v = m.positions[m.indices[t + 1]], &w = m.positions[m.indices[t + 2]];
        double e[3], f[3];
        for (int k = 0; k < 3; ++k) { e[k] = axis(v, k) - axis(u, k); f[k] = axis(w, k) - axis(u, k); }
        double* n = sums[p.of[m.indices[t]]].facing;
        for (int k = 0; k < 3; ++k) n[k] += e[(k + 1) % 3] * f[(k + 2) % 3] - e[(k + 2) % 3] * f[(k + 1) % 3];
    }
    for (std::size_t i = 0; i < sums.size(); ++i) {
        const Sums& q = sums[i];
        const double a = q.t[0], b = q.t[1], c = q.t[2], d = q.t[3], e = q.t[4];
        const double all = a * (c * e - d * d) - b * (b * e - c * d) + c * (b * d - c * c), two = a * c - b * b;
        for (int k = 0; k < 3; ++k) {
            const double* y = q.pt[k];
            double* o = out[i].curve[k];
            // two rows of corners bear a straight line only, and through three a curve would run along the edge
            if (q.n > 3.5 && all > a * a * a * 0.01) {
                o[0] = (y[0] * (c * e - d * d) - b * (y[1] * e - d * y[2]) + c * (y[1] * d - c * y[2])) / all;
                o[1] = (a * (y[1] * e - d * y[2]) - y[0] * (b * e - c * d) + c * (b * y[2] - c * y[1])) / all;
                o[2] = (a * (c * y[2] - d * y[1]) - b * (b * y[2] - c * y[1]) + y[0] * (b * d - c * c)) / all;
            } else if (two > a * a * 0.01) {
                o[0] = (y[0] * c - b * y[1]) / two;
                o[1] = (a * y[1] - b * y[0]) / two;
            }
        }
        // one corner alone between two at one end and one at the other is at an edge: there the line bends with the bow alone, and stays straight across
        double across[3], size = 0;
        for (int k = 0; k < 3; ++k) { const int u = (k + 1) % 3, v = (k + 2) % 3; across[k] = q.facing[u] * out[i].along[v] - q.facing[v] * out[i].along[u]; size += across[k] * across[k]; }
        if (q.n > 3.5 && q.n < 4.5 && q.ends > 2.5 && size > 0 && two > a * a * 0.01) {
            double off[3] = {0, 0, 0};  // the curve less the straight line, across
            for (int k = 0; k < 3; ++k) {
                const double *y = q.pt[k], *o = out[i].curve[k];
                off[0] += across[k] * (o[0] - (y[0] * c - b * y[1]) / two); off[1] += across[k] * (o[1] - (a * y[1] - b * y[0]) / two); off[2] += across[k] * o[2];
            }
            for (int k = 0; k < 3; ++k) for (int n = 0; n < 3; ++n) out[i].curve[k][n] -= across[k] * off[n] / size;
        }
        for (int k = 0; k < 3; ++k) out[i].curve[k][0] += q.at[k];
    }
    return out;
}

// How far a piece grows along its length and across it when its area takes `growth`: across only until it is as wide as long, then evenly. Under one it gets narrower.
struct Growth { double length, across; };
Growth growth_of(const PieceFrame& f, double growth, bool stem) {
    if (growth < 1.0) return {1.0, growth};
    if (stem) return {1.0, 1.0};
    const double across = std::clamp(std::sqrt(growth * f.length / std::max(f.width, 1e-12)), std::sqrt(growth), growth);
    return {growth / across, across};
}
Vec3 grown_about(const PieceFrame& f, const Vec3& centre, const Vec3& v, const Growth& g) {
    double o[3];
    const double t = f.place(v);
    for (int k = 0; k < 3; ++k) { const double line = f.line(t, k), c = axis(centre, k); o[k] = c + (line - c) * g.length + (axis(v, k) - line) * g.across; }
    return {static_cast<float>(o[0]), static_cast<float>(o[1]), static_cast<float>(o[2])};
}
void take_vertex(MeshPrimitive& out, const MeshPrimitive& m, std::uint32_t v, const Vec3& at) {
    out.positions.push_back(at);
    if (!m.normals.empty()) out.normals.push_back(m.normals[v]);
    if (!m.tangents.empty()) out.tangents.push_back(m.tangents[v]);
    if (!m.uv0.empty()) out.uv0.push_back(m.uv0[v]);
    if (!m.uv1.empty()) out.uv1.push_back(m.uv1[v]);
    if (!m.uv2.empty()) out.uv2.push_back(m.uv2[v]);
    if (!m.uv3.empty()) out.uv3.push_back(m.uv3[v]);
    if (!m.colors.empty()) out.colors.push_back(m.colors[v]);
}
MeshPrimitive empty_like(const MeshPrimitive& m) {
    MeshPrimitive out;
    out.name = m.name; out.material = m.material; out.bounds_min = m.bounds_min; out.bounds_max = m.bounds_max;
    return out;
}

// One piece of a card mesh losing vertices: each goes to a neighbour, an outline vertex along the outline only.
class PieceFold {
public:
    struct Corner { std::uint32_t vertex, spot; };  // the vertex with its attributes, and its place among the piece's positions
    using Triangle = std::array<Corner, 3>;
    std::vector<Triangle> triangles;
    double error = 0;  // the furthest a vertex that went lies from what stands in its place
    // `both`: a new triangle's own distance from the old ones counts too, for one may span the bend of a stem with all its corners in place
    void begin(std::size_t spots, bool both) { both_ = both; at_.assign(spots, Vec3{}); moved_.assign(spots, 0.0); best_.assign(spots, Step{}); fresh_.assign(spots, false); triangles.clear(); error = 0; }
    void place(std::uint32_t spot, const Vec3& v) { at_[spot] = v; }
    void run(std::size_t goal, double budget) {
        while (triangles.size() > goal) {
            std::uint32_t pick = kNoSpot;
            for (std::uint32_t v = 0; v < at_.size(); ++v) {
                if (!fresh_[v]) { best_[v] = cheapest(v); fresh_[v] = true; }
                if (best_[v].to != kNoSpot && best_[v].cost <= budget && (pick == kNoSpot || best_[v].cost < best_[pick].cost)) pick = v;
            }
            if (pick == kNoSpot) return;
            const Step now = cheapest(pick);
            if (now.to != best_[pick].to || now.cost > best_[pick].cost) { best_[pick] = now; continue; }
            apply(pick, now);
        }
    }

private:
    static constexpr std::uint32_t kNoSpot = 0xFFFFFFFFu;
    struct Step { std::uint32_t to = kNoSpot; double cost = 0; };
    struct Side { std::uint32_t spot; std::uint32_t across[3]; int count; };  // a neighbour and the corners across the shared edge
    static int corner_at(const Triangle& t, std::uint32_t spot) { for (int k = 0; k < 3; ++k) if (t[static_cast<std::size_t>(k)].spot == spot) return k; return -1; }
    static const Corner& corner(const Triangle& t, int k) { return t[static_cast<std::size_t>(k % 3)]; }
    void sides_of(std::uint32_t v) {
        sides_.clear();
        const auto add = [&](std::uint32_t to, std::uint32_t across) {
            auto it = std::find_if(sides_.begin(), sides_.end(), [&](const Side& s) { return s.spot == to; });
            if (it == sides_.end()) { sides_.push_back({to, {}, 0}); it = sides_.end() - 1; }
            for (int i = 0; i < std::min(it->count, 3); ++i) if (it->across[i] == across) return;
            if (it->count < 3) it->across[it->count] = across;
            ++it->count;
        };
        for (const Triangle& t : triangles) if (const int k = corner_at(t, v); k >= 0) { add(corner(t, k + 1).spot, corner(t, k + 2).spot); add(corner(t, k + 2).spot, corner(t, k + 1).spot); }
    }
    // The vertex of `to` that stands for a vertex at `from`: the one it shares a vanishing triangle with.
    [[nodiscard]] std::uint32_t partner(std::uint32_t vertex, std::uint32_t from, std::uint32_t to) const {
        for (const Triangle& t : triangles) { const int a = corner_at(t, from), b = corner_at(t, to); if (a >= 0 && b >= 0 && corner(t, a).vertex == vertex) return corner(t, b).vertex; }
        return kNoSpot;
    }
    [[nodiscard]] bool joined(std::uint32_t a, std::uint32_t b) const { return std::any_of(triangles.begin(), triangles.end(), [&](const Triangle& t) { return corner_at(t, a) >= 0 && corner_at(t, b) >= 0; }); }
    Step cheapest(std::uint32_t v) {
        sides_of(v);
        const auto rim = std::count_if(sides_.begin(), sides_.end(), [](const Side& s) { return s.count != 2; });
        Step out;
        if (sides_.empty() || (rim != 0 && rim != 2)) return out;
        for (const Side& s : sides_) {
            if (rim != 0 && s.count == 2) continue;
            const std::uint32_t u = s.spot;
            double surface = 1e60, outline = 0, spans = 0;
            std::size_t gone = 0;
            bool fits = true, stays = false;
            for (const Side& w : sides_) {
                if (w.spot == u) continue;
                if (rim != 0 && w.count != 2) outline = segment_distance(at_[v], at_[u], at_[w.spot]);
                const bool across = std::find(s.across, s.across + std::min(s.count, 3), w.spot) != s.across + std::min(s.count, 3);
                fits = fits && (across || !joined(w.spot, u));
            }
            for (const Triangle& t : triangles) {
                const int k = corner_at(t, v);
                if (k < 0 || !fits) continue;
                fits = partner(corner(t, k).vertex, v, u) != kNoSpot;
                if (corner_at(t, u) >= 0) { ++gone; continue; }
                stays = true;
                const Vec3 &a = at_[v], &b = at_[corner(t, k + 1).spot], &c = at_[corner(t, k + 2).spot], &n = at_[u];
                // the normals of the triangle before and after, by the edge that stays
                const double was = dot(b, a, b, a) * dot(b, c, b, c) - dot(b, a, b, c) * dot(b, a, b, c), is = dot(b, n, b, n) * dot(b, c, b, c) - dot(b, n, b, c) * dot(b, n, b, c);
                const double both = dot(b, a, b, n) * dot(b, c, b, c) - dot(b, a, b, c) * dot(b, n, b, c);
                fits = fits && was > 0 && is > 0 && both > 0 && both * both > was * is * 0.1;
                surface = std::min(surface, triangle_distance(a, n, b, c));
                if (both_ && fits) for (const Vec3& x : {along(along(b, c, 0.5), n, 1.0 / 3), along(n, b, 0.5), along(n, c, 0.5)}) {
                    double least = 1e60;
                    for (const Triangle& o : triangles) if (corner_at(o, v) >= 0) least = std::min(least, triangle_distance(x, at_[o[0].spot], at_[o[1].spot], at_[o[2].spot]));
                    spans = std::max(spans, least);
                }
            }
            // a last triangle may go only where the edge across from the vertex is another one's too
            if (!stays) fits = fits && std::any_of(triangles.begin(), triangles.end(), [&](const Triangle& t) { return corner_at(t, v) < 0 && corner_at(t, u) >= 0 && std::any_of(sides_.begin(), sides_.end(), [&](const Side& w) { return w.spot != u && corner_at(t, w.spot) >= 0; }); });
            if (!fits || gone == 0 || triangles.size() < gone + 2) continue;
            const double cost = moved_[v] + std::sqrt(std::max({outline, spans, surface < 1e60 ? surface : 0.0}));
            if (out.to == kNoSpot || cost < out.cost) out = {u, cost};
        }
        return out;
    }
    void apply(std::uint32_t v, const Step& step) {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> stands;
        for (const Triangle& t : triangles) if (const int k = corner_at(t, v); k >= 0) stands.emplace_back(corner(t, k).vertex, partner(corner(t, k).vertex, v, step.to));
        std::erase_if(triangles, [&](const Triangle& t) { return corner_at(t, v) >= 0 && corner_at(t, step.to) >= 0; });
        for (Triangle& t : triangles) if (const int k = corner_at(t, v); k >= 0) {
            Corner& c = t[static_cast<std::size_t>(k)];
            for (const auto& [from, to] : stands) if (from == c.vertex) { c = {to, step.to}; break; }
        }
        moved_[step.to] = std::max(moved_[step.to], step.cost);
        error = std::max(error, step.cost);
        best_[v] = Step{};
        for (const Triangle& t : triangles) if (corner_at(t, step.to) >= 0) for (const Corner& c : t) fresh_[c.spot] = false;
        for (const Side& s : sides_) fresh_[s.spot] = false;
    }
    std::vector<Vec3> at_;
    std::vector<double> moved_;
    std::vector<Step> best_;
    std::vector<bool> fresh_;
    std::vector<Side> sides_;
    bool both_ = false;
};

// Takes each piece down to `ratio` of its triangles, two at least, while no vertex moves further than `budget`, and gives it its area back; a stem is never wider than it was.
// `went` becomes how far each piece's vertices and edges went at most.
MeshPrimitive fold_cards(const MeshPrimitive& m, const Pieces& p, double ratio, double budget, std::vector<double>& went) {
    const std::size_t n = p.triangles.size();
    std::vector<std::size_t> first(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) first[i + 1] = first[i] + p.triangles[i];
    std::vector<std::size_t> next(first.begin(), first.end() - 1), order(first.back());
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) order[next[p.of[m.indices[t]]]++] = t;
    constexpr std::size_t kPart = 256;
    MeshPrimitive out = empty_like(m);
    went.assign(n, 0);
    std::vector<std::vector<std::uint32_t>> left((n + kPart - 1) / kPart);
    in_parts("mesh-fold", n, kPart, [&](std::size_t begin, std::size_t end) {
        PieceFold fold;
        std::vector<std::uint32_t> spots;
        for (std::size_t i = begin; i < end; ++i) {
            spots.clear();
            for (std::size_t o = first[i]; o < first[i + 1]; ++o) for (std::size_t k = 0; k < 3; ++k) spots.push_back(p.place[m.indices[order[o] + k]]);
            std::sort(spots.begin(), spots.end());
            spots.erase(std::unique(spots.begin(), spots.end()), spots.end());
            fold.begin(spots.size(), p.stem[i]);
            for (std::uint32_t s = 0; s < spots.size(); ++s) fold.place(s, m.positions[spots[s]]);
            for (std::size_t o = first[i]; o < first[i + 1]; ++o) {
                PieceFold::Triangle t;
                for (std::size_t k = 0; k < 3; ++k) { const std::uint32_t v = m.indices[order[o] + k]; t[k] = {v, static_cast<std::uint32_t>(std::lower_bound(spots.begin(), spots.end(), p.place[v]) - spots.begin())}; }
                fold.triangles.push_back(t);
            }
            fold.run(std::max<std::size_t>(2, core::saturate_cast<std::size_t>(std::ceil(static_cast<double>(p.triangles[i]) * ratio))), budget);
            went[i] = fold.error;
            for (const PieceFold::Triangle& t : fold.triangles) for (const PieceFold::Corner& c : t) left[begin / kPart].push_back(c.vertex);
        }
    });
    std::vector<std::uint32_t> index(m.positions.size(), 0xFFFFFFFFu);
    for (const std::vector<std::uint32_t>& part : left) for (const std::uint32_t v : part) {
        if (index[v] == 0xFFFFFFFFu) { index[v] = static_cast<std::uint32_t>(out.positions.size()); take_vertex(out, m, v, m.positions[v]); }
        out.indices.push_back(index[v]);
    }
    // the pieces came out in their order, so each finds its own again
    const Pieces q = pieces_of(out);
    if (q.triangles.size() == n) {
        const std::vector<PieceFrame> frames = frames_of(out, q);
        std::vector<Growth> growth(n);
        std::vector<double> grew(n, 0);
        for (std::size_t i = 0; i < n; ++i) growth[i] = growth_of(frames[i], std::clamp(p.area[i] / std::max(q.area[i], 1e-30), 0.5, 2.0), p.tube[i] && frames[i].length > frames[i].width);
        for (std::size_t v = 0; v < out.positions.size(); ++v) {
            const std::uint32_t i = q.of[v];
            const Vec3 to = grown_about(frames[i], q.centre[i], out.positions[v], growth[i]);
            grew[i] = std::max(grew[i], squared(out.positions[v], to));
            out.positions[v] = to;
        }
        for (std::size_t i = 0; i < n; ++i) went[i] += std::sqrt(grew[i]);
    }
    return out;
}

// What a vertex carries beside its place, one number after the other: texture places, normal, tangent, colour.
constexpr std::size_t kCarried = 19;
void read_carried(const MeshPrimitive& m, std::uint32_t v, double* o) {
    std::fill(o, o + kCarried, 0.0);
    const std::vector<Vec2>* uv[4] = {&m.uv0, &m.uv1, &m.uv2, &m.uv3};
    for (std::size_t c = 0; c < 4; ++c) if (!uv[c]->empty()) { o[c * 2] = static_cast<double>((*uv[c])[v].x); o[c * 2 + 1] = static_cast<double>((*uv[c])[v].y); }
    if (!m.normals.empty()) for (int k = 0; k < 3; ++k) o[8 + k] = axis(m.normals[v], k);
    const auto four = [&](const Vec4& f, std::size_t at) { o[at] = static_cast<double>(f.x); o[at + 1] = static_cast<double>(f.y); o[at + 2] = static_cast<double>(f.z); o[at + 3] = static_cast<double>(f.w); };
    if (!m.tangents.empty()) four(m.tangents[v], 11);
    if (!m.colors.empty()) four(m.colors[v], 15);
}
void write_carried(MeshPrimitive& m, std::uint32_t v, const double* o) {
    std::vector<Vec2>* uv[4] = {&m.uv0, &m.uv1, &m.uv2, &m.uv3};
    for (std::size_t c = 0; c < 4; ++c) if (!uv[c]->empty()) (*uv[c])[v] = {static_cast<float>(o[c * 2]), static_cast<float>(o[c * 2 + 1])};
    const auto unit = [&](std::size_t at, auto& to) {
        const double size = std::sqrt(o[at] * o[at] + o[at + 1] * o[at + 1] + o[at + 2] * o[at + 2]);
        if (size > 1e-6) { to.x = static_cast<float>(o[at] / size); to.y = static_cast<float>(o[at + 1] / size); to.z = static_cast<float>(o[at + 2] / size); }
    };
    if (!m.normals.empty()) unit(8, m.normals[v]);
    if (!m.tangents.empty()) { unit(11, m.tangents[v]); m.tangents[v].w = o[14] < 0 ? -1.0f : 1.0f; }
    if (!m.colors.empty()) m.colors[v] = {static_cast<float>(o[15]), static_cast<float>(o[16]), static_cast<float>(o[17]), static_cast<float>(o[18])};
}

using Place = std::array<double, 3>;
using Corners = std::array<Place, 3>;  // of a triangle
double dot(const Place& a, const Place& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Place less(const Place& a, const Place& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
Place mixed(const Corners& c, const Place& w) { Place o{}; for (std::size_t e = 0; e < 3; ++e) for (std::size_t k = 0; k < 3; ++k) o[k] += w[e] * c[e][k]; return o; }
// The point of a triangle nearest to `p`, as the shares of its corners.
Place nearest_share(const Place& p, const Corners& c) {
    const Place ab = less(c[1], c[0]), ac = less(c[2], c[0]), ap = less(p, c[0]), bp = less(p, c[1]), cp = less(p, c[2]);
    const double d1 = dot(ab, ap), d2 = dot(ac, ap), d3 = dot(ab, bp), d4 = dot(ac, bp), d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d1 <= 0 && d2 <= 0) return {1, 0, 0};
    if (d3 >= 0 && d4 <= d3) return {0, 1, 0};
    if (d6 >= 0 && d5 <= d6) return {0, 0, 1};
    const double vc = d1 * d4 - d3 * d2, vb = d5 * d2 - d1 * d6, va = d3 * d6 - d5 * d4;
    if (vc <= 0 && d1 >= 0 && d3 <= 0 && d1 > d3) { const double v = d1 / (d1 - d3); return {1 - v, v, 0}; }
    if (vb <= 0 && d2 >= 0 && d6 <= 0 && d2 > d6) { const double w = d2 / (d2 - d6); return {1 - w, 0, w}; }
    if (va <= 0 && d4 >= d3 && d5 >= d6 && d4 - d3 + (d5 - d6) > 0) { const double w = (d4 - d3) / ((d4 - d3) + (d5 - d6)); return {0, 1 - w, w}; }
    const double all = va + vb + vc;
    return all > 0 ? Place{va / all, vb / all, vc / all} : Place{1, 0, 0};
}
Corners corners_of(const MeshPrimitive& m, std::size_t t) {
    Corners c;
    for (std::size_t k = 0; k < 3; ++k) { const Vec3& v = m.positions[m.indices[t + k]]; c[k] = {axis(v, 0), axis(v, 1), axis(v, 2)}; }
    return c;
}
std::vector<Corners> corners_of(const MeshPrimitive& m, std::span<const std::size_t> triangles) {
    std::vector<Corners> out;
    out.reserve(triangles.size());
    for (const std::size_t t : triangles) out.push_back(corners_of(m, t));
    return out;
}
// The furthest two small surfaces lie apart, both ways, at the corners, edge middles and centres of their triangles.
double furthest_apart(std::span<const Corners> one, std::span<const Corners> two) {
    static constexpr std::array<Place, 7> kAt = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.5, 0.5, 0}, {0, 0.5, 0.5}, {0.5, 0, 0.5}, {1.0 / 3, 1.0 / 3, 1.0 / 3}}};
    double worst = 0;
    for (const bool forth : {true, false}) for (const Corners& c : forth ? one : two) for (const Place& b : kAt) {
        const Place x = mixed(c, b);
        double best = 1e60;
        for (const Corners& o : forth ? two : one) {
            const Place d = less(mixed(o, nearest_share(x, o)), x);
            best = std::min(best, dot(d, d));
            if (best <= worst) break;
        }
        worst = std::max(worst, best);
    }
    return std::sqrt(worst);
}
// f(shares) at the middles of the `n` x `n` equal parts of a triangle
template <class F> void each_part(int n, const F& f) {
    for (int q = 0; q < n; ++q) for (int r = 0; q + r < n; ++r) {
        const double a = (q + 1.0 / 3) / n, b = (r + 1.0 / 3) / n;
        f(Place{a, b, 1 - a - b});
        if (q + r + 1 < n) { const double c = (q + 2.0 / 3) / n, d = (r + 2.0 / 3) / n; f(Place{c, d, 1 - c - d}); }
    }
}
// Least squares for what the three corners of a triangle carry, from values wanted at shares of them.
template <std::size_t N> class CornerFit {
public:
    void add(const Place& b, const std::array<double, N>& value, double weight) {
        for (std::size_t i = 0; i < 3; ++i) { for (std::size_t k = 0; k < 3; ++k) a_[i][k] += weight * b[i] * b[k]; for (std::size_t n = 0; n < N; ++n) y_[i][n] += weight * b[i] * value[n]; }
    }
    [[nodiscard]] bool solve(std::array<std::array<double, N>, 3>& out) const {
        const double c0 = a_[1][1] * a_[2][2] - a_[1][2] * a_[2][1], c1 = a_[1][2] * a_[2][0] - a_[1][0] * a_[2][2], c2 = a_[1][0] * a_[2][1] - a_[1][1] * a_[2][0];
        const double det = a_[0][0] * c0 + a_[0][1] * c1 + a_[0][2] * c2, size = a_[0][0] + a_[1][1] + a_[2][2];
        if (!(det > size * size * size * 1e-9)) return false;
        const double inv[3][3] = {{c0, a_[0][2] * a_[2][1] - a_[0][1] * a_[2][2], a_[0][1] * a_[1][2] - a_[0][2] * a_[1][1]}, {c1, a_[0][0] * a_[2][2] - a_[0][2] * a_[2][0], a_[0][2] * a_[1][0] - a_[0][0] * a_[1][2]}, {c2, a_[0][1] * a_[2][0] - a_[0][0] * a_[2][1], a_[0][0] * a_[1][1] - a_[0][1] * a_[1][0]}};
        for (std::size_t i = 0; i < 3; ++i) for (std::size_t n = 0; n < N; ++n) out[i][n] = (inv[i][0] * y_[0][n] + inv[i][1] * y_[1][n] + inv[i][2] * y_[2][n]) / det;
        return true;
    }

private:
    double a_[3][3] = {};
    double y_[3][N] = {};
};

struct Textured { Corners at; std::array<std::array<double, 2>, 3> uv; };
std::vector<Textured> textured(const MeshPrimitive& m, std::span<const std::size_t> triangles) {
    std::vector<Textured> out;
    out.reserve(triangles.size());
    for (const std::size_t t : triangles) {
        Textured& c = out.emplace_back(Textured{corners_of(m, t), {}});
        if (!m.uv0.empty()) for (std::size_t k = 0; k < 3; ++k) { const Vec2& w = m.uv0[m.indices[t + k]]; c.uv[k] = {static_cast<double>(w.x), static_cast<double>(w.y)}; }
    }
    return out;
}
// How far from its place on the piece a point of the texture lies on a form of it, the root mean square by area.
double texture_way(std::span<const Textured> form, std::span<const Textured> piece) {
    double sum = 0, weight = 0;
    for (const Textured& f : form) {
        const double u1 = f.uv[1][0] - f.uv[0][0], v1 = f.uv[1][1] - f.uv[0][1], u2 = f.uv[2][0] - f.uv[0][0], v2 = f.uv[2][1] - f.uv[0][1], det = u1 * v2 - v1 * u2;
        const Place a = less(f.at[1], f.at[0]), b = less(f.at[2], f.at[0]);
        const double part = std::sqrt(std::max(0.0, dot(a, a) * dot(b, b) - dot(a, b) * dot(a, b)));
        if (std::abs(det) < 1e-14) continue;
        each_part(form.size() == 1 ? 4 : 2, [&](const Place& share) {
            const Place x = mixed(f.at, share);
            double best = 1e60, u = 0, v = 0;
            for (const Textured& o : piece) {
                const Place on = nearest_share(x, o.at), d = less(mixed(o.at, on), x);
                if (const double off = dot(d, d); off < best) { best = off; u = v = 0; for (std::size_t k = 0; k < 3; ++k) { u += on[k] * o.uv[k][0]; v += on[k] * o.uv[k][1]; } }
            }
            for (std::size_t k = 0; k < 3; ++k) { u -= share[k] * f.uv[k][0]; v -= share[k] * f.uv[k][1]; }
            const double g = (u * v2 - v * u2) / det, h = (u1 * v - v1 * u) / det;
            const Place way = less(mixed(f.at, {1 - g - h, g, h}), f.at[0]);
            const double w = part / (form.size() == 1 ? 16 : 4);
            sum += dot(way, way) * w;
            weight += w;
        });
    }
    return weight > 0 ? std::sqrt(sum / weight) : 0.0;
}

// A piece as the one triangle that lies nearest to it, at its area: corner 2 is the tip. A piece blunt at both ends has none, for a
// card cut square shows its corners.
class LoneTriangle {
public:
    Corners at{};
    std::array<std::array<double, kCarried>, 3> carried{};
    std::uint32_t like = 0;  // a vertex of the piece
    double error = 0;        // the furthest the surfaces lie apart, or how far the texture went if that is more
    // `rough` is the piece with fewer triangles, which the search runs against; the error is the one from the piece itself.
    bool make(const MeshPrimitive& m, std::span<const std::size_t> triangles, const MeshPrimitive& rough, std::span<const std::size_t> rough_triangles, const PieceFrame& frame, double area) {
        if (!(area > 0) || !(frame.length > 0)) return false;
        corners_ = corners_of(m, triangles);
        Place facing{}, line{frame.along[0], frame.along[1], frame.along[2]};
        for (const Corners& c : corners_) { const Place n = across(less(c[1], c[0]), less(c[2], c[0])); for (std::size_t k = 0; k < 3; ++k) facing[k] += n[k]; }
        like = m.indices[triangles.front()];
        Place side = across(facing, line);
        const double size = std::sqrt(dot(side, side));
        if (!(size > 0)) return false;
        for (double& s : side) s /= size;
        // how wide each end is
        double low[2] = {1e30, 1e30}, high[2] = {-1e30, -1e30};
        for (const Corners& c : corners_) for (const Place& v : c) {
            const double t = (dot(v, line) - frame.from) / (frame.length * 0.5), w = dot(v, side);
            for (std::size_t end = 0; end < 2; ++end) if ((end == 0 ? -t : t) > 0.8) { low[end] = std::min(low[end], w); high[end] = std::max(high[end], w); }
        }
        const double ends[2] = {high[0] - low[0], high[1] - low[1]}, width = area / frame.length;
        const double tip = ends[1] <= ends[0] ? 1.0 : -1.0;
        if (std::min(ends[0], ends[1]) > width * 0.5) return false;
        const auto on_line = [&](double t) { return Place{frame.line(t, 0), frame.line(t, 1), frame.line(t, 2)}; };
        const Place foot = on_line(-tip);
        for (std::size_t k = 0; k < 3; ++k) { at[0][k] = foot[k] - side[k] * width; at[1][k] = foot[k] + side[k] * width; }
        at[2] = on_line(tip);
        if (!to_area(area)) return false;
        std::vector<Corners> whole = std::move(corners_);
        corners_ = corners_of(rough, rough_triangles);
        double best = 1e30;
        Corners kept = at;
        for (int round = 0; round < 4; ++round) {
            const double off = apart();
            if (off < best) { best = off; kept = at; }
            CornerFit<3> fit;
            for (const Corners& c : corners_) { const double part = area_of(c) / area / 9; each_part(3, [&](const Place& b) { const Place x = mixed(c, b); fit.add(nearest_share(x, at), x, part); }); }
            each_part(4, [&](const Place& b) { std::size_t t = 0; Place w{}; const Place x = nearest(mixed(at, b), t, w); fit.add(b, x, 1.0 / 16); });
            if (!fit.solve(at) || !to_area(area)) break;
        }
        // then each end by itself, in smaller and smaller steps, as long as the furthest point comes nearer
        const double size_of = std::sqrt(frame.length * frame.length + width * width);
        for (double step = size_of * 0.05; step > size_of * 0.003; step *= 0.5) for (bool nearer = true; nearer;) {
            nearer = false;
            for (std::size_t end = 0; end < 2; ++end) for (std::size_t k = 0; k < 3; ++k) for (const double by : {step, -step}) {
                at = kept;
                if (end == 0) { at[0][k] += by; at[1][k] += by; } else at[2][k] += by;
                if (!to_area(area)) continue;
                if (const double off = apart(); off < best * 0.999) { best = off; kept = at; nearer = true; }
            }
        }
        at = kept;
        corners_ = std::move(whole);
        best = apart();
        if (dot(across(less(at[1], at[0]), less(at[2], at[0])), facing) < 0) std::swap(at[0], at[1]);
        carry(m, triangles);
        Textured made{at, {}};
        for (std::size_t k = 0; k < 3; ++k) made.uv[k] = {carried[k][0], carried[k][1]};
        error = std::max(best, texture_way(std::span(&made, 1), textured(m, triangles)));
        return true;
    }

private:
    static Place across(const Place& a, const Place& b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
    static double area_of(const Corners& c) { const Place n = across(less(c[1], c[0]), less(c[2], c[0])); return std::sqrt(dot(n, n)) * 0.5; }
    // Widens or narrows the foot until the triangle has the piece's area.
    bool to_area(double area) {
        const double has = area_of(at), by = has > 0 ? area / has : 0;
        if (!(by > 0) || by > 1e3) return false;
        for (std::size_t k = 0; k < 3; ++k) { const double middle = (at[0][k] + at[1][k]) * 0.5; at[0][k] = middle + (at[0][k] - middle) * by; at[1][k] = middle + (at[1][k] - middle) * by; }
        return true;
    }
    Place nearest(const Place& x, std::size_t& triangle, Place& share) const {
        double best = 1e60;
        Place out{};
        for (std::size_t t = 0; t < corners_.size(); ++t) {
            const Place w = nearest_share(x, corners_[t]), p = mixed(corners_[t], w), d = less(p, x);
            if (const double off = dot(d, d); off < best) { best = off; triangle = t; share = w; out = p; }
        }
        return out;
    }
    [[nodiscard]] double apart() const { return furthest_apart(corners_, std::span(&at, 1)); }
    // The corners take what fits the piece best over the whole triangle, each value within the piece's own and the texture's own tile.
    void carry(const MeshPrimitive& m, std::span<const std::size_t> triangles) {
        CornerFit<kCarried> fit;
        std::array<double, kCarried> low, high, value;
        low.fill(1e30); high.fill(-1e30);
        std::vector<std::array<std::array<double, kCarried>, 3>> has(triangles.size());
        for (std::size_t t = 0; t < triangles.size(); ++t) for (std::size_t k = 0; k < 3; ++k) {
            read_carried(m, m.indices[triangles[t] + k], has[t][k].data());
            for (std::size_t n = 0; n < kCarried; ++n) { low[n] = std::min(low[n], has[t][k][n]); high[n] = std::max(high[n], has[t][k][n]); }
        }
        each_part(4, [&](const Place& b) {
            std::size_t triangle = 0;
            Place on{};
            nearest(mixed(at, b), triangle, on);
            value.fill(0);
            for (std::size_t k = 0; k < 3; ++k) for (std::size_t n = 0; n < kCarried; ++n) value[n] += on[k] * has[triangle][k][n];
            fit.add(b, value, 1.0 / 16);
        });
        if (!fit.solve(carried)) for (std::size_t k = 0; k < 3; ++k) carried[k] = has[0][k];
        for (std::array<double, kCarried>& c : carried) for (std::size_t n = 0; n < kCarried; ++n) c[n] = std::clamp(c[n], n < 8 ? std::floor(low[n]) : low[n], n < 8 ? std::ceil(high[n]) : high[n]);
    }
    std::vector<Corners> corners_;
};

// Every piece of a card mesh in forms of fewer and fewer triangles: as it is, folded to halves down to two, and as one triangle.
class PieceForms {
public:
    static constexpr double kNoForm = 1e30;
    static constexpr std::size_t kMeasured = 512;  // triangles a piece may have for its forms to be measured, else the way of its vertices counts
    PieceForms(const MeshPrimitive& m, const Pieces& p) : pieces_(p) {
        add(m, std::vector<double>(p.triangles.size(), 0.0));
        MeshPrimitive last = m;
        Pieces of_last = p;
        while (*std::max_element(of_last.triangles.begin(), of_last.triangles.end()) > 2) {
            std::vector<double> went;
            MeshPrimitive next = fold_cards(last, of_last, 0.5, kNoForm, went);
            if (next.indices.size() >= last.indices.size()) break;
            for (std::size_t i = 0; i < went.size(); ++i) went[i] += steps_.back().error[i];
            Pieces of_next = pieces_of(next);
            if (of_next.triangles.size() != p.triangles.size()) break;
            of_next.as_in(p, {});
            add(next, std::move(went));
            // what a form says is measured; a triangle may span the inside of a tube or a bow, and a form that does so like a web is none
            Step& made = steps_.back();
            const Step& full = steps_.front();
            in_parts("mesh-forms", p.triangles.size(), 256, [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    double area = 0;
                    for (const std::size_t t : of_piece(made, i)) area += area_of(made.mesh, t);
                    if (p.stem[i] && area > p.area[i] * 1.1) made.error[i] = kNoForm;
                    else if (full.count(static_cast<std::uint32_t>(i)) <= kMeasured) made.error[i] = std::max(furthest_apart(corners_of(full.mesh, of_piece(full, i)), corners_of(made.mesh, of_piece(made, i))), texture_way(textured(made.mesh, of_piece(made, i)), textured(full.mesh, of_piece(full, i))));
                }
            });
            last = std::move(next);
            of_last = std::move(of_next);
        }
    }
    // By area, a third of the worst at least; and the worst piece's.
    struct Off { double stated = 0, worst = 0; };

    // The pieces with `goal` triangles together, or the fewest they have with none off by more than `budget`, none under `few` triangles. Where
    // a few pieces set the error and `goal` is still in reach, the budget falls, `least` at the lowest, and the others give the triangles.
    MeshPrimitive level(std::size_t goal, double budget, double least, std::size_t few, Off& off) {
        if (few < 2 && !lone_) { add_lone(); lone_ = true; }
        const std::size_t n = pieces_.triangles.size();
        std::vector<std::uint32_t> form, tried;
        bool there = shared(goal, budget, few, form, off);
        while (there && off.worst * 0.8 >= least && off.stated <= off.worst / 3) {
            Off now;
            there = shared(goal, off.worst * 0.8, few, tried, now);
            if (!there || now.stated >= off.stated) break;
            off = now;
            form.swap(tried);
        }
        MeshPrimitive out = empty_like(steps_[0].mesh);
        std::vector<std::vector<std::uint32_t>> index(steps_.size());
        for (std::size_t s = 0; s < steps_.size(); ++s) index[s].assign(steps_[s].mesh.positions.size(), 0xFFFFFFFFu);
        for (std::uint32_t i = 0; i < n; ++i) {
            const Step& s = steps_[form[i]];
            std::vector<std::uint32_t>& at = index[form[i]];
            for (std::size_t o = s.first[i]; o < s.first[i + 1]; ++o) for (std::size_t k = 0; k < 3; ++k) {
                const std::uint32_t v = s.mesh.indices[s.order[o] + k];
                if (at[v] == 0xFFFFFFFFu) { at[v] = static_cast<std::uint32_t>(out.positions.size()); take_vertex(out, s.mesh, v, s.mesh.positions[v]); }
                out.indices.push_back(at[v]);
            }
        }
        return out;
    }

private:
    struct Step {
        MeshPrimitive mesh;
        std::vector<std::size_t> first, order;  // per piece where its triangles begin, one more at the end; and each one's first index
        std::vector<double> error;
        [[nodiscard]] std::size_t count(std::uint32_t i) const { return first[i + 1] - first[i]; }
    };
    // Gives each piece a form: the triangles that add the least error go first, among equals those of the first piece. False with more than `goal` left.
    bool shared(std::size_t goal, double budget, std::size_t few, std::vector<std::uint32_t>& form, Off& off) const {
        struct Turn { double cost; std::uint32_t piece, step; };  // error squared times area, for each triangle that goes
        std::vector<Turn> turns;
        const std::size_t n = pieces_.triangles.size();
        for (std::uint32_t i = 0; i < n; ++i) for (std::uint32_t from = 0;;) {
            Turn next{1e300, i, 0};
            for (std::uint32_t s = from + 1; s < steps_.size(); ++s) {
                const double e = steps_[s].error[i], had = steps_[from].error[i];
                if (steps_[s].count(i) < few || steps_[s].count(i) >= steps_[from].count(i) || e > budget) continue;
                const double cost = pieces_.area[i] * std::max(0.0, e * e - had * had) / static_cast<double>(steps_[from].count(i) - steps_[s].count(i));
                if (cost < next.cost) { next.cost = cost; next.step = s; }
            }
            if (next.step == 0) break;
            if (!turns.empty() && turns.back().piece == i) next.cost = std::max(next.cost, turns.back().cost);
            turns.push_back(next);
            from = next.step;
        }
        std::sort(turns.begin(), turns.end(), [](const Turn& a, const Turn& b) { return a.cost != b.cost ? a.cost < b.cost : a.piece != b.piece ? a.piece < b.piece : a.step < b.step; });
        form.assign(n, 0);
        std::size_t left = 0;
        for (std::uint32_t i = 0; i < n; ++i) left += steps_[0].count(i);
        for (const Turn& t : turns) {
            if (left <= goal) break;
            left -= steps_[form[t.piece]].count(t.piece) - steps_[t.step].count(t.piece);
            form[t.piece] = t.step;
        }
        double sum = 0, weight = 0;
        off = {};
        for (std::uint32_t i = 0; i < n; ++i) { const double e = steps_[form[i]].error[i]; sum += pieces_.area[i] * e * e; weight += pieces_.area[i]; off.worst = std::max(off.worst, e); }
        off.stated = std::max(weight > 0 ? std::sqrt(sum / weight) : 0.0, off.worst / 3);
        return left <= goal;
    }
    static std::span<const std::size_t> of_piece(const Step& s, std::size_t i) { return std::span(s.order).subspan(s.first[i], s.first[i + 1] - s.first[i]); }
    void add(const MeshPrimitive& m, std::vector<double> error) {
        const Pieces p = pieces_of(m);
        const std::size_t n = p.triangles.size();
        Step s;
        s.mesh = m;
        s.first.assign(n + 1, 0);
        for (std::size_t i = 0; i < n; ++i) s.first[i + 1] = s.first[i] + p.triangles[i];
        std::vector<std::size_t> next(s.first.begin(), s.first.end() - 1);
        s.order.resize(s.first.back());
        for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) s.order[next[p.of[m.indices[t]]]++] = t;
        s.error = std::move(error);
        steps_.push_back(std::move(s));
    }
    // The dearest form to make, and the last one: made once a level asks for it.
    void add_lone() {
        const std::size_t n = pieces_.triangles.size();
        const Step& full = steps_.front();
        const MeshPrimitive& m = full.mesh;
        const std::vector<PieceFrame> frames = frames_of(m, pieces_);
        std::vector<LoneTriangle> lone(n);
        std::vector<char> there(n, 0);
        in_parts("mesh-lone", n, 256, [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) {
                if (pieces_.tube[i] || full.count(static_cast<std::uint32_t>(i)) < 2) continue;
                const Step* rough = &full;
                for (const Step& s : steps_) if (rough->count(static_cast<std::uint32_t>(i)) > 6) rough = &s;
                there[i] = lone[i].make(m, of_piece(full, i), rough->mesh, of_piece(*rough, i), frames[i], pieces_.area[i]) ? 1 : 0;
            }
        });
        Step s;
        s.mesh = empty_like(m);
        s.first.assign(n + 1, 0);
        s.error.assign(n, 0);
        for (std::size_t i = 0; i < n; ++i) {
            if (there[i] != 0) {
                s.order.push_back(s.mesh.indices.size());
                s.error[i] = lone[i].error;
                for (std::size_t k = 0; k < 3; ++k) {
                    const auto v = static_cast<std::uint32_t>(s.mesh.positions.size());
                    s.mesh.indices.push_back(v);
                    take_vertex(s.mesh, m, lone[i].like, Vec3{static_cast<float>(lone[i].at[k][0]), static_cast<float>(lone[i].at[k][1]), static_cast<float>(lone[i].at[k][2])});
                    write_carried(s.mesh, v, lone[i].carried[k].data());
                }
            }
            s.first[i + 1] = s.order.size();
        }
        if (!s.order.empty()) steps_.push_back(std::move(s));
    }
    const Pieces& pieces_;
    std::vector<Step> steps_;
    bool lone_ = false;
};

// How wide the usual pieces are in the mean once `growth` more area lies on each.
double width_after(const MeshPrimitive& m, const Pieces& p, double growth) {
    const std::vector<PieceFrame> frames = frames_of(m, p);
    double sum = 0, count = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) if (!p.large(i)) { sum += frames[i].width * growth_of(frames[i], growth, p.stem[i]).across; count += 1; }
    return count > 0 ? sum / count : 0.0;
}

// Drops cards evenly over the mesh and widens the ones that stay, so the covered area holds; a piece far larger than the others (a twig) stays as it is.
MeshPrimitive thin_cards(const MeshPrimitive& m, const Pieces& p, double ratio, std::vector<bool>& kept) {
    const std::size_t n = p.triangles.size();
    std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
    const double span = std::max(1e-9, std::sqrt(squared(m.bounds_min, m.bounds_max)));
    kept.assign(n, true);
    std::size_t small = 0, large = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (p.large(i)) { large += p.triangles[i]; continue; }
        small += p.triangles[i];
        std::uint64_t code = 0;
        for (int k = 0; k < 3; ++k) {
            const auto cell = static_cast<std::uint64_t>(std::clamp((axis(p.centre[i], k) - axis(m.bounds_min, k)) / span, 0.0, 1.0) * 1023.0);
            for (int b = 0; b < 10; ++b) code |= ((cell >> b) & 1u) << (b * 3 + k);
        }
        order.emplace_back(code, i);
    }
    std::sort(order.begin(), order.end());
    // where the twigs alone are more than the level may have, a crown still keeps half of its share
    const double wanted = std::max(static_cast<double>(small + large) * ratio - static_cast<double>(large), static_cast<double>(small) * ratio * 0.5);
    const double share = small == 0 ? 1.0 : std::clamp(wanted / static_cast<double>(small), 0.0, 1.0);
    double owed = 0, before = 0, after = 0;  // the areas the kept leaves have to cover and have, without the kept stems
    for (const auto& [code, i] : order) {
        owed += share * static_cast<double>(p.triangles[i]);
        before += p.area[i];
        kept[i] = owed >= static_cast<double>(p.triangles[i]) * 0.5;
        if (kept[i]) { owed -= static_cast<double>(p.triangles[i]); (p.stem[i] ? before : after) += p.stem[i] ? -p.area[i] : p.area[i]; }
    }
    double growth = after > 0 ? before / after : 1.0;
    const std::vector<PieceFrame> frames = frames_of(m, p);
    const auto grown = [&](std::uint32_t piece, const Vec3& v) { return grown_about(frames[piece], p.centre[piece], v, growth_of(frames[piece], growth, p.stem[piece])); };
    // what the pieces really gained, for a twisted or uneven one is not quite the factor
    double gained = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const std::uint32_t piece = p.of[m.indices[t]];
        if (!kept[piece] || p.large(piece) || p.stem[piece]) continue;
        gained += triangle_area(grown(piece, m.positions[m.indices[t]]), grown(piece, m.positions[m.indices[t + 1]]), grown(piece, m.positions[m.indices[t + 2]]));
    }
    if (gained > 0) growth *= std::clamp(before / gained, 0.5, 2.0);
    // the kept cards move in by what they grew, so the outline stays
    std::vector<std::array<double, 6>> was(n, {1e30, 1e30, 1e30, -1e30, -1e30, -1e30}), is = was;
    for (std::size_t v = 0; v < m.positions.size(); ++v) {
        const std::uint32_t piece = p.of[v];
        if (piece == 0xFFFFFFFFu || !kept[piece] || p.large(piece)) continue;
        const Vec3 g = grown(piece, m.positions[v]);
        for (int k = 0; k < 3; ++k) {
            const auto low = static_cast<std::size_t>(k), high = low + 3;
            was[piece][low] = std::min(was[piece][low], axis(m.positions[v], k)); was[piece][high] = std::max(was[piece][high], axis(m.positions[v], k));
            is[piece][low] = std::min(is[piece][low], axis(g, k)); is[piece][high] = std::max(is[piece][high], axis(g, k));
        }
    }
    double middle[3], in[3], wider[3] = {0, 0, 0}, pieces = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (was[i][0] > was[i][3]) continue;
        for (std::size_t k = 0; k < 3; ++k) wider[k] += ((is[i][k + 3] - is[i][k]) - (was[i][k + 3] - was[i][k])) * 0.5;
        pieces += 1;
    }
    for (int k = 0; k < 3; ++k) {
        const double lo = axis(m.bounds_min, k), hi = axis(m.bounds_max, k), reach = (hi - lo) * 0.5;
        middle[k] = (lo + hi) * 0.5;
        in[k] = reach > 0 ? std::clamp(1.0 - wider[k] / std::max(1.0, pieces) / reach, 0.5, 1.0) : 1.0;
    }
    const auto placed = [&](std::uint32_t piece, const Vec3& v) {
        const Vec3 g = grown(piece, v);
        double o[3];
        for (int k = 0; k < 3; ++k) o[k] = axis(g, k) - (axis(p.centre[piece], k) - middle[k]) * (1.0 - in[k]);
        return Vec3{static_cast<float>(o[0]), static_cast<float>(o[1]), static_cast<float>(o[2])};
    };
    MeshPrimitive out = empty_like(m);
    std::vector<std::uint32_t> index(m.positions.size(), 0xFFFFFFFFu);
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const std::uint32_t piece = p.of[m.indices[t]];
        if (!kept[piece]) continue;
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = m.indices[t + k];
            if (index[v] == 0xFFFFFFFFu) {
                index[v] = static_cast<std::uint32_t>(out.positions.size());
                take_vertex(out, m, v, p.large(piece) ? m.positions[v] : placed(piece, m.positions[v]));
            }
            out.indices.push_back(index[v]);
        }
    }
    return out;
}

// a piece narrower than this share of a level's error is narrow there: a pixel's side over its diagonal
constexpr double kNarrow = 0.7071;
// what a vertex carries beside its place shifts by this share of its way at least, where the surface itself stays
constexpr double kWayShown = 0.1;
// A colour painted into the vertices goes with them; one colour everywhere shows nothing.
bool painted(const MeshPrimitive& m) {
    return std::any_of(m.colors.begin(), m.colors.end(), [&m](const Vec4& c) { const Vec4& f = m.colors.front(); return c.x != f.x || c.y != f.y || c.z != f.z || c.w != f.w; });
}
// One side of a mesh that has each triangle twice, the second turned round, and how the other side's vertices differ from it.
struct OneSide {
    MeshPrimitive front;
    float normal = 1, tangent = 1, hand = 1;  // what turns the front's normal, tangent and handedness into the back's
};
// Nothing for any other mesh, or where a back has a texture place, a paint or a normal of its own.
std::optional<OneSide> one_side_of(const MeshPrimitive& m, const Pieces& pieces) {
    constexpr std::uint32_t kNone = 0xFFFFFFFFu;
    const std::size_t count = m.indices.size() / 3;
    if (count < 2 || count % 2 != 0 || !m.joints.empty() || !m.shapes.empty()) return std::nullopt;
    const auto& place = pieces.place;
    std::vector<std::uint32_t> twin(count, kNone);
    std::map<std::array<std::uint32_t, 3>, std::uint32_t> first;
    const auto at = [&](std::size_t t, std::size_t k) { return place[m.indices[t * 3 + k % 3]]; };
    const auto places = [&](std::size_t t) { std::array<std::uint32_t, 3> key = {at(t, 0), at(t, 1), at(t, 2)}; std::sort(key.begin(), key.end()); return key; };
    std::size_t back = 1;  // most meshes end here
    while (back < count && places(back) != places(0)) ++back;
    if (back == count) return std::nullopt;
    for (std::uint32_t t = 0; t < count; ++t) {
        const std::array<std::uint32_t, 3> key = places(t);
        if (key[0] == key[1] || key[1] == key[2]) return std::nullopt;
        if (const auto [it, fresh] = first.emplace(key, t); !fresh) {
            if (twin[it->second] != kNone) return std::nullopt;
            twin[it->second] = t; twin[t] = it->second;
        }
    }
    if (std::find(twin.begin(), twin.end(), kNone) != twin.end()) return std::nullopt;
    OneSide out;
    bool fresh = true;
    const auto same = [](const auto& stream, std::uint32_t a, std::uint32_t b) { return stream.empty() || std::memcmp(&stream[a], &stream[b], sizeof(stream[a])) == 0; };
    // plus or minus one where two directions agree or oppose, nothing between
    const auto sign = [](double cosine) { return cosine > 0.999 ? 1.0f : cosine < -0.999 ? -1.0f : 0.0f; };
    for (std::uint32_t t = 0; t < count; ++t) {
        if (twin[t] < t) continue;
        std::size_t j = 0;
        while (j < 3 && at(twin[t], j) != at(t, 0)) ++j;
        if (at(twin[t], j + 2) != at(t, 1)) return std::nullopt;  // it faces the same way: a triangle drawn twice, not a back
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = m.indices[t * std::size_t{3} + k], u = m.indices[twin[t] * std::size_t{3} + (j + 3 - k) % 3];
            if (!same(m.uv0, v, u) || !same(m.uv1, v, u) || !same(m.uv2, v, u) || !same(m.uv3, v, u) || !same(m.colors, v, u)) return std::nullopt;
            float normal = 1, tangent = 1, hand = 1;
            if (!m.normals.empty()) { const Vec3 &p = m.normals[v], &q = m.normals[u]; normal = sign(static_cast<double>(p.x) * static_cast<double>(q.x) + static_cast<double>(p.y) * static_cast<double>(q.y) + static_cast<double>(p.z) * static_cast<double>(q.z)); }
            if (!m.tangents.empty()) {
                const Vec4 &p = m.tangents[v], &q = m.tangents[u];
                tangent = sign(static_cast<double>(p.x) * static_cast<double>(q.x) + static_cast<double>(p.y) * static_cast<double>(q.y) + static_cast<double>(p.z) * static_cast<double>(q.z));
                hand = p.w * q.w < 0 ? -1.0f : 1.0f;
            }
            if (fresh) { out.normal = normal; out.tangent = tangent; out.hand = hand; fresh = false; }
            if (normal == 0 || tangent == 0 || normal != out.normal || tangent != out.tangent || hand != out.hand) return std::nullopt;
        }
    }
    // a piece's triangles are taken from one side: neighbours run along their common edge in opposite directions
    std::multimap<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> running;  // the triangles that run from one place to another
    for (std::uint32_t t = 0; t < count; ++t) for (std::size_t k = 0; k < 3; ++k) running.emplace(std::pair{at(t, k), at(t, k + 1)}, t);
    std::vector<std::uint8_t> state(count, 0);  // 1: the front, 2: the back
    std::vector<std::uint32_t> next;
    for (std::uint32_t s = 0; s < count; ++s) {
        if (state[s] != 0) continue;
        const auto take = [&](std::uint32_t t) { if (state[t] == 0) { state[t] = 1; state[twin[t]] = 2; next.push_back(t); } };
        take(s);
        while (!next.empty()) {
            const std::uint32_t t = next.back();
            next.pop_back();
            for (std::size_t k = 0; k < 3; ++k) for (auto [it, end] = running.equal_range(std::pair{at(t, k + 1), at(t, k)}); it != end; ++it) take(it->second);
        }
    }
    out.front = empty_like(m);
    std::vector<std::uint32_t> taken(m.positions.size(), kNone);
    for (std::uint32_t t = 0; t < count; ++t) for (std::size_t k = 0; k < 3 && state[t] == 1; ++k) {
        const std::uint32_t v = m.indices[t * std::size_t{3} + k];
        if (taken[v] == kNone) { taken[v] = static_cast<std::uint32_t>(out.front.positions.size()); take_vertex(out.front, m, v, m.positions[v]); }
        out.front.indices.push_back(taken[v]);
    }
    return out;
}
void give_back_side(MeshPrimitive& m, const OneSide& side) {
    const std::vector<std::uint32_t> front = m.indices;
    std::uint32_t base = 0;
    if (side.normal < 0 || side.tangent < 0 || side.hand < 0) {
        const auto n = static_cast<std::uint32_t>(m.positions.size());
        const MeshPrimitive one = m;
        for (std::uint32_t v = 0; v < n; ++v) take_vertex(m, one, v, one.positions[v]);
        for (std::size_t v = n; v < m.normals.size(); ++v) m.normals[v] = {m.normals[v].x * side.normal, m.normals[v].y * side.normal, m.normals[v].z * side.normal};
        for (std::size_t v = n; v < m.tangents.size(); ++v) { const Vec4 t = m.tangents[v]; m.tangents[v] = {t.x * side.tangent, t.y * side.tangent, t.z * side.tangent, t.w * side.hand}; }
        base = n;
    }
    for (std::size_t t = 0; t + 2 < front.size(); t += 3) m.indices.insert(m.indices.end(), {base + front[t], base + front[t + 2], base + front[t + 1]});
}
}  // namespace

MeshBlob build_lod_chain(const MeshPrimitive& primitive, const MeshTarget& target) {
    MeshBlob blob;
    LodLevel l0;
    l0.mesh = primitive;
    blob.lods.push_back(std::move(l0));
    if (!primitive.generate_lods) {
        if (target.meshlets) blob.meshlets = build_meshlets(primitive, target.max_meshlet_vertices, target.max_meshlet_triangles);
        return blob;
    }
    Pieces pieces = pieces_of(primitive);  // of the last level made
    // cards with a back lose a triangle and the one behind it together: the levels are those of one side
    if (const std::optional<OneSide> side = one_side_of(primitive, pieces)) {
        MeshTarget half = target;
        half.dense_triangles /= 2;
        half.meshlets = false;
        MeshBlob one = build_lod_chain(side->front, half);
        for (std::size_t i = 1; i < one.lods.size(); ++i) { give_back_side(one.lods[i].mesh, *side); blob.lods.push_back(std::move(one.lods[i])); }
        if (target.meshlets) blob.meshlets = build_meshlets(primitive, target.max_meshlet_vertices, target.max_meshlet_triangles);
        return blob;
    }
    std::uint32_t tris = static_cast<std::uint32_t>(primitive.indices.size() / 3);
    const bool cards = made_of_cards(primitive, pieces);
    const double blade = cards ? width_after(primitive, pieces, 1.0) : 0.0;
    // a skin or a blend shape bends the surface where the rest pose is flat, a painted one shows where its vertices went: the whole way counts
    const double shown = !primitive.joints.empty() || !primitive.shapes.empty() || painted(primitive) ? 1.0 : kWayShown;
    double moved = 0;       // how far the pieces of a level lie from those of the last one that lost whole pieces
    double before = 0;      // and those from the full level's
    std::optional<PieceForms> forms;
    Pieces formed;          // the pieces the forms were made of
    double folded = 0;      // how far the last level's worst lies from them
    double way = 0;         // how far a simplified surface's went, over the levels
    std::optional<SurfaceGrid> grid;  // of the full level, once a level is measured against it
    const auto from_full = [&](const MeshPrimitive& m, bool mean) { return static_cast<double>(surface_distance(primitive, m, mean, grid ? &*grid : &grid.emplace(primitive))); };
    // a level's pieces are the ones kept of the level above, in their order, and a stem stays one after it lost its sides
    const auto measure = [](const MeshPrimitive& m, const Pieces& finer, const std::vector<bool>& kept) { Pieces p = pieces_of(m); p.as_in(finer, kept); return p; };
    bool thinned = false;
    for (std::uint32_t i = 1; i < kMaxLodLevels; ++i) {
        const std::size_t above = blob.lods.back().mesh.indices.size();
        const bool further = i >= target.lod_levels;
        if (further && (target.dense_triangles == 0 || above / 3 <= target.dense_triangles)) break;
        tris = static_cast<std::uint32_t>(static_cast<float>(tris) * target.lod_ratio);
        if (tris < 4) break;
        LodLevel l;
        double wide = 0;
        if (cards) {
            // every card takes a form of fewer triangles and the rest of the way whole cards go: how much of each is tried, and the least error taken
            const MeshPrimitive& last = blob.lods.back().mesh;
            if (!forms) { formed = pieces; forms.emplace(last, formed); folded = 0; }
            const double most = static_cast<double>(tris) * 3.0 / 0.8, usual = width_after(last, pieces, 1.0 / static_cast<double>(target.lod_ratio)), least = folded;
            const double was = before;
            struct Made { MeshPrimitive mesh; Pieces pieces; bool lost = false; double error = 1e30, wide = 0, moved = 0, folded = 0; };
            const auto with_least_error = [&](std::size_t few) {
                Made best;
                double last_worst = -1;
                for (const double budget : {usual, usual * 2, usual * 4, PieceForms::kNoForm * 0.5}) {
                    PieceForms::Off off;
                    MeshPrimitive m = forms->level(tris, std::max(budget, least), least, few, off);
                    if (off.worst == last_worst || was + off.stated >= best.error) continue;  // the same forms, or already further off
                    last_worst = off.worst;
                    Pieces of_m = measure(m, formed, {});
                    std::vector<bool> kept;
                    const bool thin = static_cast<double>(m.indices.size()) > most;
                    if (thin) { m = thin_cards(m, of_m, static_cast<double>(tris) * 3.0 / static_cast<double>(m.indices.size()), kept); of_m = measure(m, of_m, kept); }
                    double gone = thin || thinned ? width_after(m, of_m, 1.0) : 0.0;
                    if (gone >= best.error) continue;
                    if (thin || thinned) gone = std::max(gone, from_full(m, true));
                    const double e = std::max(was + off.stated, gone);
                    if (e >= best.error || (best.error < 1e30 && static_cast<double>(m.indices.size()) > most && m.indices.size() > best.mesh.indices.size())) continue;
                    best = {std::move(m), std::move(of_m), thin, e, gone, was + off.stated, off.worst};
                    if (!thin) break;
                }
                return best;
            };
            // narrower than a pixel where the level's error is one, a blade shimmers and costs its edges: fewer and wider ones of two triangles stand for them.
            // No error is under the one of the level above, so past a level of such blades the wide ones are tried first and the others only where they do not fit
            const std::size_t room = std::size_t{tris} * 3 + 6;
            const bool narrow = blade < static_cast<double>(blob.lods.back().error) * kNarrow;
            Made made = with_least_error(narrow ? 2 : 1);
            if (narrow ? made.mesh.indices.size() > room : blade < made.error * kNarrow) {
                Made other = with_least_error(narrow ? 1 : 2);
                const Made &every = narrow ? other : made, &fewer = narrow ? made : other;
                const bool taken = fewer.pieces.triangles.size() < every.pieces.triangles.size() && fewer.mesh.indices.size() <= std::max(every.mesh.indices.size() + 6, room);
                if (taken != narrow) made = std::move(other);
            }
            const bool lost = made.lost;
            wide = made.wide; moved = made.moved; folded = made.folded;
            l.mesh = std::move(made.mesh);
            pieces = std::move(made.pieces);
            if (lost) { before = moved; forms.reset(); thinned = true; }
        }
        else { l.mesh = simplify(blob.lods.back().mesh, tris, target.max_error, l.error); way += static_cast<double>(l.error); }
        if (l.mesh.indices.empty() || l.mesh.indices.size() >= above) break;  // no further reduction within the error
        if (further && l.mesh.indices.size() * 4 > above * 3) break;          // a further level sheds a quarter at least
        // a level draws once its error is under one pixel of a 1080-line view: the distance of its surface from the full level's, or of cards how far they folded and how wide the ones left have become
        l.error = std::max(blob.lods.back().error, static_cast<float>(cards ? std::max(moved, wide) : shown < 1.0 ? std::max(shown * way, from_full(l.mesh, false)) : way));
        const float dx = primitive.bounds_max.x - primitive.bounds_min.x, dy = primitive.bounds_max.y - primitive.bounds_min.y, dz = primitive.bounds_max.z - primitive.bounds_min.z;
        const float diameter = std::sqrt(dx * dx + dy * dy + dz * dz);
        l.screen_fraction = l.error > 0 ? std::min(blob.lods.back().screen_fraction, diameter / (l.error * 1080.0f)) : blob.lods.back().screen_fraction;
        blob.lods.push_back(std::move(l));
    }
    // Thinning uses the original extent. Measure the finished cards after the last placement.
    if (cards) for (std::size_t i = 1; i < blob.lods.size(); ++i) measure_level(blob.lods[i].mesh);
    if (target.meshlets) blob.meshlets = build_meshlets(primitive, target.max_meshlet_vertices, target.max_meshlet_triangles);
    return blob;
}

bool mesh_derived(const DerivationCache& cache, const core::Sha256& intermediate_hash, std::string_view primitive, const MeshTarget& target) {
    return cache.has(mesh_derivation_key(intermediate_hash, primitive, target));
}

bool derive_mesh(DerivationCache& cache, const MeshPrimitive& primitive, const core::Sha256& intermediate_hash, const MeshTarget& target, MeshBlob& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    const bool ok = cache.derive(mesh_derivation_key(intermediate_hash, primitive.name, target), [&](std::vector<std::uint8_t>& produced) {
        produced = serialize_mesh_blob(build_lod_chain(primitive, target));
        return true;
    }, bytes);
    if (!ok) { if (error.empty()) error = "mesh derivation failed"; return false; }
    if (!deserialize_mesh_blob(bytes, out)) { error = "mesh derivation: corrupt cache entry"; return false; }
    return true;
}

bool meshes_derived(const DerivationCache& cache, const core::Sha256& intermediate_hash, std::span<const MeshPrimitive> primitives, const MeshTarget& target) {
    return std::all_of(primitives.begin(), primitives.end(), [&](const MeshPrimitive& p) { return mesh_derived(cache, intermediate_hash, p.name, target); });
}

MeshBlob full_level(MeshPrimitive primitive) {
    MeshBlob blob;
    blob.lods.emplace_back().mesh = std::move(primitive);
    return blob;
}

bool load_model_primitive(Database& db, AssetId mesh, MeshPrimitive& out, core::Sha256& intermediate_hash, std::string& error, AssetRequester requester) {
    std::vector<MeshPrimitive> all;
    if (!load_model_primitives(db, mesh, all, intermediate_hash, error, requester)) return false;
    out = std::move(all.front());
    return true;
}

namespace {
// The skin of the node that draws the model's mesh `index`; false with the reason, which is empty for a mesh without one.
bool skin_of_mesh(const Model& model, int index, MeshSkin& out, std::string& error) {
    for (const NodeData& n : model.nodes) {
        if (n.mesh != index || n.skin < 0 || static_cast<std::size_t>(n.skin) >= model.skins.size()) continue;
        const SkinData& sd = model.skins[static_cast<std::size_t>(n.skin)];
        out = MeshSkin{};
        out.inverse_bind = sd.inverse_bind;
        std::vector<int> palette(model.nodes.size(), -1);
        for (const int j : sd.joints) {
            if (j < 0 || static_cast<std::size_t>(j) >= model.nodes.size()) { error = "invalid mesh joint index"; return false; }
            palette[static_cast<std::size_t>(j)] = static_cast<int>(out.joints.size());
            out.joints.push_back(model.nodes[static_cast<std::size_t>(j)].name);
        }
        for (const int j : sd.joints) {
            int parent = model.nodes[static_cast<std::size_t>(j)].parent;
            for (std::size_t depth = 0; parent >= 0; ++depth) {
                const auto i = static_cast<std::size_t>(parent);
                if (i >= palette.size() || parent == j || depth >= palette.size()) { error = "invalid mesh joint hierarchy"; return false; }
                if (palette[i] >= 0) { parent = palette[i]; break; }
                parent = model.nodes[i].parent;
            }
            out.parents.push_back(parent);
        }
        return true;
    }
    return false;
}
}  // namespace

bool load_model_primitives(const AssetRecord& record, std::string_view sub_asset, std::vector<MeshPrimitive>& out, core::Sha256& intermediate_hash, std::string& error) {
    if (!sub_asset.empty() && !sub_asset.starts_with("mesh:")) { error = "sub-asset " + std::string(sub_asset) + " is not a mesh"; return false; }
    const std::string_view name = sub_asset.empty() ? sub_asset : sub_asset.substr(5);
    const std::shared_ptr<const ParsedModel> read = read_model(record, error);
    if (read == nullptr) return false;
    const MeshData* found = nullptr;
    for (const MeshData& m : read->model.meshes) if (found == nullptr && !m.primitives.empty() && (sub_asset.empty() || m.name == name)) found = &m;
    if (found == nullptr) { error = sub_asset.empty() ? "no mesh in " + record.path : "no mesh named " + std::string(name) + " in " + record.path; return false; }
    out = found->primitives;
    intermediate_hash = read->hash;
    return true;
}
bool load_model_skins(const AssetRecord& record, std::map<std::string, MeshSkin, std::less<>>& out, std::string& error) {
    const std::shared_ptr<const ParsedModel> read = read_model(record, error);
    if (read == nullptr) return false;
    const Model& model = read->model;
    bool first = true;
    for (std::size_t i = 0; i < model.meshes.size(); ++i) {
        if (model.meshes[i].primitives.empty()) continue;
        MeshSkin skin;
        std::string why;
        const bool skinned = skin_of_mesh(model, static_cast<int>(i), skin, why);
        if (std::exchange(first, false) && skinned) out.emplace(std::string(), skin);
        if (skinned) out.try_emplace("mesh:" + model.meshes[i].name, std::move(skin));
    }
    return true;
}

bool load_model_primitives(Database& db, AssetId mesh, std::vector<MeshPrimitive>& out, core::Sha256& intermediate_hash, std::string& error, AssetRequester requester) {
    mesh = db.resolve_id(mesh);  // a name a re-import changed reaches the renamed mesh
    std::string mesh_name;
    AssetRecord rec;
    const bool ok = db.ensure_imported(mesh, rec, &mesh_name, requester);
    if (!mesh_name.empty() && !mesh_name.starts_with("mesh:")) { error = "sub-asset " + mesh_name + " is not a mesh"; return false; }
    if (!ok || rec.intermediate_files.empty()) {
        const bool awaited = rec.in_flight || db.awaits_import(mesh);
        if (!awaited && rec.error.empty()) db.report_missing(mesh, requester);
        if (!rec.error.empty()) { error = rec.path + ": " + rec.error; return false; }
        error = std::string(awaited ? kMeshNotImported : std::string_view("mesh asset missing")) + ": " + mesh.str() + " (expected " + db.expected_path(mesh) + ")";
        return false;
    }
    return load_model_primitives(rec, mesh_name, out, intermediate_hash, error);
}

bool load_model_skin(Database& db, AssetId mesh, MeshSkin& out, std::string& error, AssetRequester requester) {
    mesh = db.resolve_id(mesh);
    std::string mesh_name;
    AssetRecord rec;
    bool ok = db.ensure_imported(mesh, rec, &mesh_name, requester);
    if (!mesh_name.empty()) {
        if (!mesh_name.starts_with("mesh:")) ok = false;
        else mesh_name = mesh_name.substr(5);
    }
    if (!ok || rec.intermediate_files.empty()) {
        if (rec.in_flight) { error = std::string(kMeshNotImported) + ": " + rec.path; return false; }
        if (!rec.error.empty()) { error = rec.path + ": " + rec.error; return false; }
        db.report_missing(mesh, requester);
        error = "mesh asset missing: " + mesh.str() + " (expected " + db.expected_path(mesh) + ")";
        return false;
    }
    const std::shared_ptr<const ParsedModel> read = read_model(rec, error);
    if (read == nullptr) return false;
    const Model& model = read->model;
    int index = -1;
    for (std::size_t i = 0; i < model.meshes.size() && index < 0; ++i) if (!model.meshes[i].primitives.empty() && (mesh_name.empty() || model.meshes[i].name == mesh_name)) index = static_cast<int>(i);
    std::string why;
    if (skin_of_mesh(model, index, out, why)) return true;
    error = why.empty() ? "the mesh has no skin" : why;
    return false;
}

namespace {
int cmd_mesh_derive(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage mesh-derive <file.gltf|glb|fbx|obj> [--lods 4] [--ratio 0.5] [--error 0.05]\n"); return 2; }
    std::vector<std::uint8_t> bytes;
    Model m;
    std::string error;
    if (!platform::read_file(args[0], bytes)) { std::printf("cannot read\n"); return 1; }
    if (!load_model_source(bytes, args[0], m, error)) { std::printf("%s\n", error.c_str()); return 1; }
    MeshTarget t;
    for (std::size_t i = 1; i + 1 < args.size(); ++i) {
        if (args[i] == "--lods") { t.lod_levels = static_cast<std::uint32_t>(std::atoi(std::string(args[i + 1]).c_str())); t.dense_triangles = 0; }
        else if (args[i] == "--ratio") t.lod_ratio = static_cast<float>(std::atof(std::string(args[i + 1]).c_str()));
        else if (args[i] == "--error") t.max_error = static_cast<float>(std::atof(std::string(args[i + 1]).c_str()));
    }
    DerivationCache cache(platform::join(platform::engine_cache_directory(), "derived"));
    const jobs::ScopedStart pool;
    const core::Sha256 h = core::sha256(bytes);
    for (const MeshData& md : m.meshes) for (const MeshPrimitive& p : md.primitives) {
        MeshBlob blob;
        if (!derive_mesh(cache, p, h, t, blob, error)) { std::printf("%s: %s\n", p.name.c_str(), error.c_str()); return 1; }
        std::printf("%s:", p.name.c_str());
        for (const LodLevel& l : blob.lods) std::printf(" lod %zu tris (error %.4f)", l.mesh.indices.size() / 3, static_cast<double>(l.error));
        std::printf(", %zu meshlets\n", blob.meshlets.meshlets.size());
    }
    return 0;
}
}  // namespace
}  // namespace jage::assets

JAGE_COMMAND("mesh-derive", "assets", "derive LOD chains and meshlets for every primitive of a model through the cache", "<model> [--lods 4] [--ratio 0.5] [--error 0.05]", &jage::assets::cmd_mesh_derive, None,
             {.values = "lods ratio error", .first = 1});
