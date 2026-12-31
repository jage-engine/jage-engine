// source: akeninemoller2001, teschner2003, hayes2023, own, manual 15 "Scene clipmap"

// The scene clipmap (manual 15, "Scene clipmap"): CPU voxelisation of bricks in jobs, toroidal level windows, the GPU passes and the lookup block.
#include "jage/core/saturate.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/scene_clipmap_walk.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <tuple>
#include <utility>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/renderer.hpp"
#include "background_reader.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr std::int64_t kFix = 16;                 // fixed-point steps per voxel
constexpr std::int64_t kMaxEdge = 1 << 14;        // longer triangle edges are split (fixed-point units) so the integer tests stay in 64 bits
constexpr double kGridCell = 8.0;                 // metres per cell of the source grid
constexpr std::uint32_t kBrickWords = 4 + 256 + 2048;
constexpr std::uint32_t kMaxJobsInFlight = 512;
constexpr std::uint32_t kMaxJobsPerFrame = 256;
constexpr std::uint32_t kEventSets = 2;            // ray sets the mean of a cell outside an event's set counts at most when it is marked
constexpr double kCreepSpan = 8;                   // degrees, or 5 percent each, of a creeping light one mean spans at most
constexpr std::uint64_t kGatheredBytes = 512 * 12;  // a brick's cells at three words, before they are the raw pair
constexpr double kCreep = 0.05, kCreepTurn = 0.0174532925199433;  // a step of sun or sky up to these, 5 percent or 1 degree, joins the cells' mean
constexpr std::uint64_t kProviderTriangles = 1024;        // what a provider's brick counts as
constexpr std::int32_t kFirstPart = 4;                    // bricks a side that are made first for the coarsest level
constexpr std::uint32_t kFirstPartRounds = 2;             // ray sets a cell of them that sees little sky traces
constexpr std::uint32_t kFirstPartAgain = 8, kFirstPartTimes = 6;  // frames before geometry that came later has it made again, twice as many each time
constexpr std::uint32_t kFirstPartFollows = 32;           // times at most a thread that runs no frames has it made again at once: each holds the level back
constexpr std::uint32_t kRestFrames = 60;          // a dynamic source still this long is voxelised again
constexpr const char* kShaders[] = {"scene_clipmap_scatter.slang", "scene_clipmap_distance.slang", "scene_clipmap_reach.slang", "scene_clipmap_trace.slang", "scene_clipmap_filter.slang", "scene_clipmap_direct.slang",
                                    "scene_clipmap_gather.slang", "scene_clipmap_keep.slang", "scene_clipmap_bounce_filter.slang", "scene_clipmap_probe.slang"};
constexpr const char* kEntries[] = {"csScatter", "csDistance", "csReach", "csTrace", "csFilter", "csDirect", "csGather", "csKeep", "csBounceFilter", "csProbe"};
constexpr int kPasses = 10;
constexpr int kDirectPass = 5, kGatherPass = 6, kKeepPass = 7, kBounceFilterPass = 8, kProbePass = 9;
constexpr int kLightFirstPass = 5, kLightPasses = 4;

std::int32_t imod(std::int32_t a, std::int32_t n) noexcept { const std::int32_t m = a % n; return m < 0 ? m + n : m; }
std::int64_t floor_div64(std::int64_t a, std::int64_t b) noexcept { return a >= 0 ? a / b : -((-a + b - 1) / b); }
std::int64_t ceil_div64(std::int64_t a, std::int64_t b) noexcept { return -floor_div64(-a, b); }

// ---- the triangle-box test in integers (separating axes after Akenine-Moeller 2001) ----
using I3 = std::array<std::int64_t, 3>;
I3 sub(const I3& a, const I3& b) noexcept { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
I3 cross(const I3& a, const I3& b) noexcept { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
std::int64_t dot(const I3& a, const I3& b) noexcept { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
std::int64_t iabs(std::int64_t v) noexcept { return v < 0 ? -v : v; }

// u: the triangle relative to the box centre, h the half size; true when they touch (closed sets)
bool tri_box(const I3 (&u)[3], std::int64_t h) noexcept {
    const I3 e[3] = {sub(u[1], u[0]), sub(u[2], u[1]), sub(u[0], u[2])};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        I3 axis{0, 0, 0};
        axis[static_cast<std::size_t>(j)] = 1;
        const I3 a = cross(e[i], axis);
        const std::int64_t p0 = dot(a, u[0]), p1 = dot(a, u[1]), p2 = dot(a, u[2]);
        const std::int64_t rad = h * (iabs(a[0]) + iabs(a[1]) + iabs(a[2]));
        if (std::min({p0, p1, p2}) > rad || std::max({p0, p1, p2}) < -rad) return false;
    }
    for (int k = 0; k < 3; ++k) {
        const std::int64_t lo = std::min({u[0][static_cast<std::size_t>(k)], u[1][static_cast<std::size_t>(k)], u[2][static_cast<std::size_t>(k)]});
        const std::int64_t hi = std::max({u[0][static_cast<std::size_t>(k)], u[1][static_cast<std::size_t>(k)], u[2][static_cast<std::size_t>(k)]});
        if (lo > h || hi < -h) return false;
    }
    const I3 n = cross(e[0], e[1]);
    const std::int64_t d = dot(n, u[0]);
    const std::int64_t rad = h * (iabs(n[0]) + iabs(n[1]) + iabs(n[2]));
    return iabs(d) <= rad;
}

// A geometry's triangles binned into a grid over its local bounds, built once per geometry.
struct GeometryIndex {
    std::array<double, 3> lo{}, hi{};
    std::array<std::uint32_t, 3> dims{1, 1, 1};
    std::vector<std::uint32_t> start;  // per bucket, then the end
    std::vector<std::uint32_t> tris;
};
std::shared_ptr<const GeometryIndex> build_index(const MeshGeometry& g) {
    auto idx = std::make_shared<GeometryIndex>();
    const std::size_t vcount = g.positions.size() / 3, tcount = g.indices.size() / 3;
    if (vcount == 0 || tcount == 0) return idx;
    idx->lo = {1e300, 1e300, 1e300};
    idx->hi = {-1e300, -1e300, -1e300};
    for (std::size_t v = 0; v < vcount; ++v) for (std::size_t k = 0; k < 3; ++k) { const double p = static_cast<double>(g.positions[v * 3 + k]); idx->lo[k] = std::min(idx->lo[k], p); idx->hi[k] = std::max(idx->hi[k], p); }
    std::uint32_t side = 1;  // the integer cube root of tcount / 8, at most 32
    while (side < 32 && static_cast<std::uint64_t>(side + 1) * (side + 1) * (side + 1) * 8 <= tcount) ++side;
    idx->dims = {side, side, side};
    auto bucket_range = [&](const double* mn, const double* mx, std::array<std::uint32_t, 3>& b0, std::array<std::uint32_t, 3>& b1) {
        for (std::size_t k = 0; k < 3; ++k) {
            const double ext = std::max(idx->hi[k] - idx->lo[k], 1e-9);
            const auto cell = [&](double v) { return static_cast<std::uint32_t>(std::clamp(std::floor((v - idx->lo[k]) / ext * idx->dims[k]), 0.0, static_cast<double>(idx->dims[k] - 1))); };
            b0[k] = cell(mn[k]); b1[k] = cell(mx[k]);
        }
    };
    const std::size_t buckets = static_cast<std::size_t>(side) * side * side;
    std::vector<std::uint32_t> count(buckets + 1, 0);
    auto each = [&](auto&& fn) {
        for (std::uint32_t t = 0; t < tcount; ++t) {
            double mn[3] = {1e300, 1e300, 1e300}, mx[3] = {-1e300, -1e300, -1e300};
            bool ok = true;
            for (std::size_t c = 0; c < 3; ++c) {
                const std::uint32_t vi = g.indices[t * 3 + c];
                if (vi >= vcount) { ok = false; break; }
                for (std::size_t k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], static_cast<double>(g.positions[vi * 3 + k])); mx[k] = std::max(mx[k], static_cast<double>(g.positions[vi * 3 + k])); }
            }
            if (!ok) continue;
            std::array<std::uint32_t, 3> b0{}, b1{};
            bucket_range(mn, mx, b0, b1);
            for (std::uint32_t z = b0[2]; z <= b1[2]; ++z) for (std::uint32_t y = b0[1]; y <= b1[1]; ++y) for (std::uint32_t x = b0[0]; x <= b1[0]; ++x) fn((z * side + y) * side + x, t);
        }
    };
    each([&](std::uint32_t b, std::uint32_t) { ++count[b + 1]; });
    for (std::size_t b = 0; b < buckets; ++b) count[b + 1] += count[b];
    idx->start = count;
    idx->tris.resize(count[buckets]);
    std::vector<std::uint32_t> at(count.begin(), count.end() - 1);
    each([&](std::uint32_t b, std::uint32_t t) { idx->tris[at[b]++] = t; });
    return idx;
}

std::mutex g_index_mutex;
std::map<const MeshGeometry*, std::pair<std::weak_ptr<const MeshGeometry>, std::shared_ptr<const GeometryIndex>>> g_indices;
std::shared_ptr<const GeometryIndex> geometry_index(const std::shared_ptr<const MeshGeometry>& g) {
    {
        std::lock_guard<std::mutex> lock(g_index_mutex);
        const auto it = g_indices.find(g.get());
        if (it != g_indices.end() && !it->second.first.expired()) return it->second.second;
    }
    std::shared_ptr<const GeometryIndex> built = build_index(*g);
    std::lock_guard<std::mutex> lock(g_index_mutex);
    for (auto it = g_indices.begin(); it != g_indices.end();) it = it->second.first.expired() ? g_indices.erase(it) : std::next(it);
    g_indices[g.get()] = {g, built};
    return built;
}

bool geometry_indexed(const MeshGeometry* g) {
    std::unique_lock lock(g_index_mutex, std::defer_lock);
    if (!core::on_frame_thread()) lock.lock();
    else if (!lock.try_lock()) return false;
    const auto it = g_indices.find(g);
    return it != g_indices.end() && !it->second.first.expired();
}

// 3x4 affine in doubles and its inverse
struct Affine { double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}; };
Affine affine_of(const Mat4& w) noexcept { Affine a; for (int r0 = 0; r0 < 3; ++r0) for (int c = 0; c < 4; ++c) a.m[r0][c] = static_cast<double>(w.at(r0, c)); return a; }
std::array<double, 3> apply(const Affine& a, double x, double y, double z) noexcept {
    return {a.m[0][0] * x + a.m[0][1] * y + a.m[0][2] * z + a.m[0][3], a.m[1][0] * x + a.m[1][1] * y + a.m[1][2] * z + a.m[1][3], a.m[2][0] * x + a.m[2][1] * y + a.m[2][2] * z + a.m[2][3]};
}
bool invert(const Affine& a, Affine& out) noexcept {
    const double (&m)[3][4] = a.m;
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (std::fabs(det) < 1e-18) return false;
    const double inv = 1.0 / det;
    double (&o)[3][4] = out.m;
    o[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * inv; o[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * inv; o[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * inv;
    o[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * inv; o[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * inv; o[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * inv;
    o[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * inv; o[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * inv; o[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * inv;
    for (int r0 = 0; r0 < 3; ++r0) o[r0][3] = -(o[r0][0] * m[0][3] + o[r0][1] * m[1][3] + o[r0][2] * m[2][3]);
    return true;
}

// A brick's occupancy with one voxel around it, from the sources that touch the brick: whether a face at its border is covered.
struct BrickSurround {
    static constexpr std::int64_t kSide = kClipmapBrick + 2;
    std::array<std::uint32_t, static_cast<std::size_t>(kSide * kSide)> rows{};
    void mark(std::int64_t x, std::int64_t y, std::int64_t z) noexcept { rows[static_cast<std::size_t>(y + 1 + (z + 1) * kSide)] |= 1u << static_cast<std::uint32_t>(x + 1); }
    [[nodiscard]] bool solid(std::int64_t x, std::int64_t y, std::int64_t z) const noexcept { return (rows[static_cast<std::size_t>(y + 1 + (z + 1) * kSide)] >> static_cast<std::uint32_t>(x + 1)) & 1u; }
};
// One triangle meeting one voxel of the brick: occupancy is marked first, the attributes are summed once every voxel is known.
struct VoxelHit { std::uint8_t x = 0, y = 0, z = 0; std::int16_t n[3] = {0, 0, 0}; const ClipmapSource* src = nullptr; };
constexpr std::uint32_t kSideBit = 2;     // ClipmapCellAttr::flags bit 1: the emission has a side
constexpr std::uint32_t kSideShift = 2;   // bits 2 to 25: its octahedral code, 12 + 12 bits
constexpr std::uint32_t kFacesShift = 26;  // bits 26 to 31: the axes the faces look along

std::uint32_t pack_octahedral(double x, double y, double z) noexcept {
    const double l = std::fabs(x) + std::fabs(y) + std::fabs(z);
    if (l <= 0) return 0x7FFFu << 16;  // up
    double u = x / l, v = y / l;
    if (z < 0) { const double pu = (1 - std::fabs(v)) * (u >= 0 ? 1 : -1), pv = (1 - std::fabs(u)) * (v >= 0 ? 1 : -1); u = pu; v = pv; }
    const auto q = [](double c) { return static_cast<std::uint32_t>(static_cast<std::uint16_t>(jage::core::saturate_cast<std::int16_t>(std::round(std::clamp(c, -1.0, 1.0) * 32767.0)))); };
    return q(u) | (q(v) << 16);
}
// the same mapping at 12 bits a coordinate, for the emission's side in the flags word
std::uint32_t pack_octahedral12(double x, double y, double z) noexcept {
    const double l = std::fabs(x) + std::fabs(y) + std::fabs(z);
    if (l <= 0) return 0;
    double u = x / l, v = y / l;
    if (z < 0) { const double pu = (1 - std::fabs(v)) * (u >= 0 ? 1 : -1), pv = (1 - std::fabs(u)) * (v >= 0 ? 1 : -1); u = pu; v = pv; }
    const auto q = [](double c) { return static_cast<std::uint32_t>(std::clamp<long long>(jage::core::saturate_cast<long long>(std::round((std::clamp(c, -1.0, 1.0) * 0.5 + 0.5) * 4095.0)), 0, 4095)); };
    return q(u) | (q(v) << 12);
}

void voxelise_triangle(const std::array<double, 3> (&w)[3], double voxel, const ClipmapInt3& brick_origin, const ClipmapSource& src, bool mirrored, ClipmapBrick& out, BrickSurround& around, std::vector<VoxelHit>& hits, int depth) {
    // world to brick-relative fixed point
    std::int64_t f[3][3];
    const double bo[3] = {static_cast<double>(brick_origin.x), static_cast<double>(brick_origin.y), static_cast<double>(brick_origin.z)};
    bool split = false;
    for (int c = 0; c < 3; ++c) for (int k = 0; k < 3; ++k) {
        const double v = (w[c][static_cast<std::size_t>(k)] / voxel - bo[k]) * static_cast<double>(kFix);
        if (!(std::fabs(v) < 1e15)) return;
        f[c][k] = jage::core::saturate_cast<long long>(std::round(v));
    }
    std::int64_t lo[3], hi[3];
    for (int k = 0; k < 3; ++k) { lo[k] = std::min({f[0][k], f[1][k], f[2][k]}); hi[k] = std::max({f[0][k], f[1][k], f[2][k]}); }
    const std::int64_t span = static_cast<std::int64_t>(kClipmapBrick) * kFix;
    for (int k = 0; k < 3; ++k) if (hi[k] < 0 || lo[k] > span) return;
    for (int c = 0; c < 3; ++c) for (int k = 0; k < 3; ++k) if (iabs(f[(c + 1) % 3][k] - f[c][k]) > kMaxEdge) split = true;
    if (split && depth < 24) {
        std::array<double, 3> m[3];
        for (int c = 0; c < 3; ++c) for (std::size_t k = 0; k < 3; ++k) m[c][k] = (w[c][k] + w[(c + 1) % 3][k]) * 0.5;
        const std::array<double, 3> t0[3] = {w[0], m[0], m[2]}, t1[3] = {m[0], w[1], m[1]}, t2[3] = {m[2], m[1], w[2]}, t3[3] = {m[0], m[1], m[2]};
        voxelise_triangle(t0, voxel, brick_origin, src, mirrored, out, around, hits, depth + 1);
        voxelise_triangle(t1, voxel, brick_origin, src, mirrored, out, around, hits, depth + 1);
        voxelise_triangle(t2, voxel, brick_origin, src, mirrored, out, around, hits, depth + 1);
        voxelise_triangle(t3, voxel, brick_origin, src, mirrored, out, around, hits, depth + 1);
        return;
    }
    if (split) return;
    std::int64_t v0[3], v1[3];
    for (int k = 0; k < 3; ++k) {
        v0[k] = std::max<std::int64_t>(ceil_div64(lo[k] - kFix, kFix), -1);
        v1[k] = std::min<std::int64_t>(floor_div64(hi[k], kFix), kClipmapBrick);
    }
    const I3 e0 = {f[1][0] - f[0][0], f[1][1] - f[0][1], f[1][2] - f[0][2]}, e1 = {f[2][0] - f[0][0], f[2][1] - f[0][1], f[2][2] - f[0][2]};
    const I3 nrm = cross(e0, e1);
    const double nl = std::sqrt(static_cast<double>(nrm[0]) * static_cast<double>(nrm[0]) + static_cast<double>(nrm[1]) * static_cast<double>(nrm[1]) + static_cast<double>(nrm[2]) * static_cast<double>(nrm[2]));
    std::int64_t nq[3] = {0, 0, 0};
    // a mirroring world matrix turns the winding, so the normal turns back
    if (nl > 0) for (int k = 0; k < 3; ++k) nq[k] = jage::core::saturate_cast<long long>(std::round(static_cast<double>(nrm[static_cast<std::size_t>(k)]) / nl * (mirrored ? -1024.0 : 1024.0)));
    // the test is open, so what only touches a voxel leaves it free; a face in the border of two fills the one behind it, and a sliver keeps the closed test
    bool in_border[3] = {false, false, false};
    for (int k = 0; k < 3; ++k) {
        if (lo[k] != hi[k] || lo[k] % kFix != 0 || nq[k] == 0) continue;
        in_border[k] = true;
        const std::int64_t behind = lo[k] / kFix - (nq[k] > 0 ? 1 : 0);
        v0[k] = std::max(v0[k], behind);
        v1[k] = std::min(v1[k], behind);
    }
    const std::int64_t half = nl > 0 ? kFix - 1 : kFix;  // in half units
    for (std::int64_t z = v0[2]; z <= v1[2]; ++z) for (std::int64_t y = v0[1]; y <= v1[1]; ++y) for (std::int64_t x = v0[0]; x <= v1[0]; ++x) {
        const std::int64_t voxel_at[3] = {x, y, z};
        I3 u[3];
        for (std::size_t c = 0; c < 3; ++c) for (std::size_t k = 0; k < 3; ++k) u[c][k] = in_border[k] ? 0 : 2 * (f[c][k] - voxel_at[k] * kFix) - kFix;
        if (!tri_box(u, half)) continue;
        around.mark(x, y, z);
        if (std::min({x, y, z}) < 0 || std::max({x, y, z}) >= kClipmapBrick) continue;
        out.rows[static_cast<std::size_t>(y + z * kClipmapBrick)] |= 1u << static_cast<std::uint32_t>(x);
        VoxelHit h;
        h.x = static_cast<std::uint8_t>(x); h.y = static_cast<std::uint8_t>(y); h.z = static_cast<std::uint8_t>(z);
        for (int k = 0; k < 3; ++k) h.n[k] = static_cast<std::int16_t>(nq[k]);
        h.src = &src;
        hits.push_back(h);
    }
}

// whether the voxel in front of a hit's face is free
bool exposed(const ClipmapBrick& brick, const BrickSurround& around, const VoxelHit& h) noexcept {
    const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
    std::int32_t step[3];
    for (int k = 0; k < 3; ++k) step[k] = h.n[k] >= 512 ? 1 : h.n[k] <= -512 ? -1 : 0;
    if (step[0] == 0 && step[1] == 0 && step[2] == 0) return false;
    const std::int32_t fx = h.x + step[0], fy = h.y + step[1], fz = h.z + step[2];
    if (around.solid(fx, fy, fz)) return false;
    const bool outside = fx < 0 || fy < 0 || fz < 0 || fx >= b || fy >= b || fz >= b;
    return outside || !brick.solid(static_cast<std::uint32_t>(fx), static_cast<std::uint32_t>(fy), static_cast<std::uint32_t>(fz));
}
std::size_t cell_of(const VoxelHit& h) noexcept { return static_cast<std::size_t>((h.x / 2) + (h.y / 2) * kClipmapCellsPerBrick + (h.z / 2) * kClipmapCellsPerBrick * kClipmapCellsPerBrick); }
std::array<std::uint64_t, 3> emission_units(const ClipmapSource& src) noexcept {
    std::array<std::uint64_t, 3> e{};
    for (std::size_t k = 0; k < 3; ++k) e[k] = jage::core::saturate_cast<std::uint64_t>(std::round(std::clamp(src.emission[k], 0.0f, 60000.0f) * 256.0f));
    return e;
}
// the emission has a side where the exposed normals do not cancel: their sum longer than a quarter of the weights
bool has_side(const ClipmapCellSum& s) noexcept {
    const double x = static_cast<double>(s.sx), y = static_cast<double>(s.sy), z = static_cast<double>(s.sz), weight = static_cast<double>(s.sw);
    return s.sw > 0 && 16.0 * (x * x + y * y + z * z) > weight * weight;
}

// A brick's cell attributes from its hits once the occupancy is whole; emission and its side count over the exposed hits alone.
void sum_hits(const ClipmapBrick& brick, const BrickSurround& around, std::span<const VoxelHit> hits, std::vector<ClipmapCellSum>& sums) {
    for (const VoxelHit& h : hits) {
        ClipmapCellSum& s = sums[cell_of(h)];
        const ClipmapSource& src = *h.src;
        s.r += src.albedo[0]; s.g += src.albedo[1]; s.b += src.albedo[2]; ++s.n;
        s.bare += src.bare ? 1u : 0u;
        s.nx += h.n[0]; s.ny += h.n[1]; s.nz += h.n[2];
        for (std::uint32_t k = 0; k < 3; ++k) if (std::abs(h.n[k]) >= 512) s.faces |= (src.double_sided ? 3u : h.n[k] > 0 ? 1u : 2u) << (2 * k);
        if (!exposed(brick, around, h)) continue;
        ++s.exposed;
        const std::array<std::uint64_t, 3> e = emission_units(src);
        s.er += e[0]; s.eg += e[1]; s.eb += e[2];
        const std::int64_t luma = static_cast<std::int64_t>((54 * e[0] + 183 * e[1] + 19 * e[2]) >> 8);
        s.sx += luma * h.n[0]; s.sy += luma * h.n[1]; s.sz += luma * h.n[2];
        s.sw += luma * 1024;
    }
    // with a side the emission is the mean over the faces on that side: a wall's dark back takes nothing from the panel on its front
    if (std::none_of(sums.begin(), sums.end(), has_side)) return;
    for (ClipmapCellSum& s : sums) if (has_side(s)) { s.er = s.eg = s.eb = 0; s.exposed = 0; }
    for (const VoxelHit& h : hits) {
        ClipmapCellSum& s = sums[cell_of(h)];
        if (!has_side(s) || static_cast<double>(s.sx) * h.n[0] + static_cast<double>(s.sy) * h.n[1] + static_cast<double>(s.sz) * h.n[2] <= 0 || !exposed(brick, around, h)) continue;
        const std::array<std::uint64_t, 3> e = emission_units(*h.src);
        ++s.exposed;
        s.er += e[0]; s.eg += e[1]; s.eb += e[2];
    }
}

bool box_overlap(const double* alo, const double* ahi, const double* blo, const double* bhi) noexcept {
    for (int k = 0; k < 3; ++k) if (ahi[k] < blo[k] || alo[k] > bhi[k]) return false;
    return true;
}
}  // namespace

// ---- names, tiers, rays ----

bool parse_scene_clipmap_tier(std::string_view name, SceneClipmapTier& out) noexcept {
    if (name == "off") out = SceneClipmapTier::Off;
    else if (name == "low") out = SceneClipmapTier::Low;
    else if (name == "medium") out = SceneClipmapTier::Medium;
    else if (name == "high") out = SceneClipmapTier::High;
    else return false;
    return true;
}
std::string_view scene_clipmap_tier_name(SceneClipmapTier tier) noexcept {
    switch (tier) {
        case SceneClipmapTier::Off: return "off";
        case SceneClipmapTier::Low: return "low";
        case SceneClipmapTier::Medium: return "medium";
        case SceneClipmapTier::High: return "high";
    }
    return "off";
}

bool parse_gi_bounce(std::string_view name, GiBounce& out) noexcept {
    if (name == "off") { out = GiBounce::Off; return true; }
    if (name == "vertex") { out = GiBounce::Vertex; return true; }
    if (name == "pixel") { out = GiBounce::Pixel; return true; }
    return false;
}
std::string_view gi_bounce_name(GiBounce bounce) noexcept { return bounce == GiBounce::Pixel ? "pixel" : bounce == GiBounce::Vertex ? "vertex" : "off"; }
std::string_view clipmap_ray_outcome_name(ClipmapRayOutcome outcome) noexcept {
    switch (outcome) {
        case ClipmapRayOutcome::Sky: return "sky";
        case ClipmapRayOutcome::Hit: return "hit";
        case ClipmapRayOutcome::Box: return "box";
        case ClipmapRayOutcome::Outside: return "outside";
        case ClipmapRayOutcome::Solid: return "solid";
    }
    return "outside";
}

SceneClipmapTierParams scene_clipmap_tier_params(SceneClipmapTier tier) noexcept {
    switch (tier) {
        case SceneClipmapTier::Off: return {};
        case SceneClipmapTier::Low: return {64, 4, 32, 2048, 16, 16, 1024, 8, 32768, 4096, 6, 16, 2, 16};
        case SceneClipmapTier::Medium: return {96, 4, 64, 1024, 32, 32, 1024, 8, 49152, 6144, 16, 32, 4, 8};
        case SceneClipmapTier::High: return {128, 4, 64, 1024, 64, 64, 1280, 8, 65536, 8192, 32, 64, 8, 8};
    }
    return {};
}

double scene_clipmap_voxel_size(std::uint32_t level) noexcept { return kClipmapVoxel0 * static_cast<double>(1u << level); }

std::uint64_t scene_clipmap_gpu_bytes(SceneClipmapTier tier, bool light) noexcept {
    const SceneClipmapTierParams p = scene_clipmap_tier_params(tier);
    if (p.voxels == 0) return 0;
    const std::uint64_t n = p.voxels, c = n / 2, l = p.levels, depth_v = n * l, depth_c = c * l;
    const std::uint64_t occ = (n / 16) * n * depth_v * 4, sdf = (n / 8) * n * depth_v * 4;
    const std::uint64_t attr = c * c * depth_c * 16, reach = c * c * depth_c * 8, mask = c * (p.rays / 32) * c * depth_c * 4, sky = c * c * depth_c * 8;
    // the direct light and the raw and published bounce pairs: 8 + 2 * (8 + 4) bytes a cell
    const std::uint64_t lit = light ? c * c * depth_c * 32 : 0;
    return occ + sdf + attr + reach + mask + 2 * sky + lit;
}

std::uint64_t scene_clipmap_budget_bytes(SceneClipmapTier tier) noexcept {
    constexpr std::uint64_t kMiB = 1ull << 20;
    switch (tier) {
        case SceneClipmapTier::Off: return 0;
        case SceneClipmapTier::Low: return 14 * kMiB;
        case SceneClipmapTier::Medium: return 68 * kMiB;
        case SceneClipmapTier::High: return 96 * kMiB;
    }
    return 0;
}

std::uint32_t clipmap_cell_symmetry(const ClipmapInt3& cell) noexcept {
    std::uint32_t h = (static_cast<std::uint32_t>(cell.x) * 73856093u) ^ (static_cast<std::uint32_t>(cell.y) * 19349663u) ^ (static_cast<std::uint32_t>(cell.z) * 83492791u);
    h ^= h >> 13u;
    h *= 0x5bd1e995u;
    h ^= h >> 15u;
    return h % 48u;
}

std::array<std::int32_t, 3> clipmap_apply_symmetry(const std::array<std::int32_t, 3>& v, std::uint32_t symmetry) noexcept {
    static constexpr int kOrder[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    const int* o = kOrder[symmetry % 6];
    const std::uint32_t f = symmetry / 6;
    std::array<std::int32_t, 3> q{v[static_cast<std::size_t>(o[0])], v[static_cast<std::size_t>(o[1])], v[static_cast<std::size_t>(o[2])]};
    for (std::size_t k = 0; k < 3; ++k) if ((f >> k) & 1u) q[k] = -q[k];
    return q;
}

std::uint32_t clipmap_pack_rgb9e5(float r, float g, float b) noexcept {
    const float mx = std::max({r, g, b, 0.0f});
    if (!(mx > 0) || !std::isfinite(mx)) return 0;
    int e = 0;
    (void)std::frexp(std::min(mx, 65408.0f), &e);
    const int exp = std::clamp(e + 15, 0, 31);
    const double scale = std::ldexp(1.0, 9 - (exp - 15));
    const auto q = [scale](float v) { return static_cast<std::uint32_t>(std::clamp<long long>(jage::core::saturate_cast<long long>(std::round(static_cast<double>(std::max(v, 0.0f)) * scale)), 0, 511)); };
    return q(r) | (q(g) << 9) | (q(b) << 18) | (static_cast<std::uint32_t>(exp) << 27);
}

ClipmapColour clipmap_material_colour(const GpuMaterial& mat, const TextureStore& textures) noexcept {
    const auto q = [](float v) { return static_cast<std::uint8_t>(std::clamp(jage::core::saturate_cast<long>(std::round(std::clamp(v, 0.0f, 1.0f) * 255.0f)), 0L, 255L)); };
    ClipmapColour out;
    if (mat.terrain_layer_count != 0) {
        out.base_map = mat.splat_array;
        std::array<float, 3> sum{};
        for (std::uint32_t layer = 0; layer < mat.terrain_layer_count; ++layer) {
            const float weight = textures.mean(mat.control_array, layer / 4).rgba[layer % 4];
            const TextureMean splat = textures.mean(mat.splat_array, layer);
            for (std::size_t k = 0; k < 3; ++k) sum[k] += weight * splat.rgba[k];
        }
        for (std::size_t k = 0; k < 3; ++k) out.albedo[k] = q(sum[k]);
        return out;
    }
    out.base_map = mat.base_map;
    out.emission_map = mat.emission_map;
    const TextureMean base = textures.mean(mat.base_map), glow = textures.mean(mat.emission_map);
    out.albedo = {q(mat.base_color[0] * base.rgba[0]), q(mat.base_color[1] * base.rgba[1]), q(mat.base_color[2] * base.rgba[2])};
    const float strength = mat.emission_color[3];
    for (std::size_t k = 0; k < 3; ++k) out.emission[k] = mat.emission_color[k] * strength * glow.rgba[k];
    return out;
}

std::uint32_t clipmap_pack_direct_code(bool sun, const std::array<float, 3>& direction) noexcept {
    const float l = std::fabs(direction[0]) + std::fabs(direction[1]) + std::fabs(direction[2]);
    std::uint32_t code = sun ? 1u : 0u;
    if (!(l > 0)) return code;
    float u = direction[0] / l, v = direction[1] / l;
    if (direction[2] < 0) { const float pu = (1 - std::fabs(v)) * (u >= 0 ? 1.0f : -1.0f), pv = (1 - std::fabs(u)) * (v >= 0 ? 1.0f : -1.0f); u = pu; v = pv; }
    const auto q = [](float c) { return static_cast<std::uint32_t>(std::clamp(jage::core::saturate_cast<long>(std::round(std::clamp(c * 0.5f + 0.5f, 0.0f, 1.0f) * 31.0f)), 0L, 31L)); };
    return code | (q(u) << 1) | (q(v) << 6);
}

bool clipmap_unpack_direct_code(std::uint32_t code, std::array<float, 3>& direction) noexcept {
    const float u = static_cast<float>((code >> 1) & 31u) / 31.0f * 2.0f - 1.0f, v = static_cast<float>((code >> 6) & 31u) / 31.0f * 2.0f - 1.0f;
    float d[3] = {u, v, 1.0f - std::fabs(u) - std::fabs(v)};
    if (d[2] < 0) { const float x = (1.0f - std::fabs(d[1])) * (d[0] >= 0 ? 1.0f : -1.0f), y = (1.0f - std::fabs(d[0])) * (d[1] >= 0 ? 1.0f : -1.0f); d[0] = x; d[1] = y; }
    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    for (std::size_t k = 0; k < 3; ++k) direction[k] = d[k] / len;
    return (code & 1u) != 0u;
}

std::array<float, 28> clipmap_sky_radiance_sh(std::span<const float, 28> irradiance) noexcept {
    std::array<float, 28> out{};
    for (std::size_t c = 0; c < 3; ++c) {
        for (std::size_t k = 0; k < 3; ++k) out[c * 4 + k] = irradiance[c * 4 + k] * 1.5f;
        // the constant holds L0 less a third of the zz term, which is band 2
        out[c * 4 + 3] = irradiance[c * 4 + 3] - irradiance[(c + 3) * 4 + 2];
        for (std::size_t k = 0; k < 4; ++k) out[(c + 3) * 4 + k] = irradiance[(c + 3) * 4 + k] * 4.0f;
        out[24 + c] = irradiance[24 + c] * 4.0f;
    }
    out[27] = irradiance[27];
    return out;
}

void clipmap_sort_lights(std::vector<ClipmapLight>& lights, std::uint32_t limit) {
    std::sort(lights.begin(), lights.end(), [](const ClipmapLight& a, const ClipmapLight& b) { return a.weight != b.weight ? a.weight > b.weight : a.entity < b.entity; });
    if (lights.size() > limit) lights.resize(limit);
}

bool clipmap_emission_side(std::uint32_t flags, std::array<float, 3>& out) noexcept {
    out = {0, 0, 0};
    if ((flags & kSideBit) == 0) return false;
    const double u = static_cast<double>((flags >> kSideShift) & 4095u) / 4095.0 * 2.0 - 1.0, v = static_cast<double>((flags >> (kSideShift + 12)) & 4095u) / 4095.0 * 2.0 - 1.0;
    double d[3] = {u, v, 1.0 - std::fabs(u) - std::fabs(v)};
    if (d[2] < 0) { const double x = (1.0 - std::fabs(d[1])) * (d[0] >= 0 ? 1.0 : -1.0), y = (1.0 - std::fabs(d[0])) * (d[1] >= 0 ? 1.0 : -1.0); d[0] = x; d[1] = y; }
    const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    for (std::size_t k = 0; k < 3; ++k) out[k] = static_cast<float>(d[k] / len);
    return true;
}

bool clipmap_triangle_meets_voxel(const std::int64_t (&tri)[3][3], const std::int64_t (&voxel)[3]) noexcept {
    const std::int64_t c[3] = {voxel[0] * kFix + kFix / 2, voxel[1] * kFix + kFix / 2, voxel[2] * kFix + kFix / 2};
    const I3 u[3] = {{tri[0][0] - c[0], tri[0][1] - c[1], tri[0][2] - c[2]}, {tri[1][0] - c[0], tri[1][1] - c[1], tri[1][2] - c[2]}, {tri[2][0] - c[0], tri[2][1] - c[1], tri[2][2] - c[2]}};
    return tri_box(u, kFix / 2);
}

void clipmap_voxelise_brick(std::uint32_t level, const ClipmapInt3& brick, std::span<const ClipmapSource* const> sources, ClipmapBrick& out, std::span<const std::shared_ptr<const ClipmapProvider>> providers) {
    out = ClipmapBrick{};
    const double voxel = scene_clipmap_voxel_size(level);
    const ClipmapInt3 origin{brick.x * static_cast<std::int32_t>(kClipmapBrick), brick.y * static_cast<std::int32_t>(kClipmapBrick), brick.z * static_cast<std::int32_t>(kClipmapBrick)};
    const double blo[3] = {origin.x * voxel, origin.y * voxel, origin.z * voxel};
    const double bhi[3] = {(origin.x + 16) * voxel, (origin.y + 16) * voxel, (origin.z + 16) * voxel};
    std::vector<ClipmapCellSum> sums(static_cast<std::size_t>(kClipmapCellsPerBrick) * kClipmapCellsPerBrick * kClipmapCellsPerBrick);
    std::vector<VoxelHit> hits;
    BrickSurround around;
    std::vector<std::uint32_t> candidates;
    for (const ClipmapSource* sp : sources) {
        const ClipmapSource& s = *sp;
        if (!s.geometry || !box_overlap(s.lo, s.hi, blo, bhi)) continue;
        const MeshGeometry& g = *s.geometry;
        const std::size_t vcount = g.positions.size() / 3;
        const Affine to_world = affine_of(s.world);
        const double (&tw)[3][4] = to_world.m;
        const bool mirrored = tw[0][0] * (tw[1][1] * tw[2][2] - tw[1][2] * tw[2][1]) - tw[0][1] * (tw[1][0] * tw[2][2] - tw[1][2] * tw[2][0]) + tw[0][2] * (tw[1][0] * tw[2][1] - tw[1][1] * tw[2][0]) < 0;
        Affine to_local;
        candidates.clear();
        const std::shared_ptr<const GeometryIndex> idx = geometry_index(s.geometry);
        if (invert(to_world, to_local) && !idx->start.empty()) {
            double llo[3] = {1e300, 1e300, 1e300}, lhi[3] = {-1e300, -1e300, -1e300};
            for (int k = 0; k < 8; ++k) {
                const std::array<double, 3> p = apply(to_local, (k & 1) ? bhi[0] : blo[0], (k & 2) ? bhi[1] : blo[1], (k & 4) ? bhi[2] : blo[2]);
                for (std::size_t a = 0; a < 3; ++a) { llo[a] = std::min(llo[a], p[a]); lhi[a] = std::max(lhi[a], p[a]); }
            }
            std::uint32_t b0[3], b1[3];
            bool any = true;
            for (std::size_t k = 0; k < 3; ++k) {
                const double ext = std::max(idx->hi[k] - idx->lo[k], 1e-9);
                if (lhi[k] < idx->lo[k] - ext * 1e-6 || llo[k] > idx->hi[k] + ext * 1e-6) any = false;
                const auto cell = [&](double v) { return static_cast<std::uint32_t>(std::clamp(std::floor((v - idx->lo[k]) / ext * idx->dims[k]), 0.0, static_cast<double>(idx->dims[k] - 1))); };
                b0[k] = cell(llo[k]); b1[k] = cell(lhi[k]);
            }
            if (!any) continue;
            for (std::uint32_t z = b0[2]; z <= b1[2]; ++z) for (std::uint32_t y = b0[1]; y <= b1[1]; ++y) for (std::uint32_t x = b0[0]; x <= b1[0]; ++x) {
                const std::uint32_t b = (z * idx->dims[1] + y) * idx->dims[0] + x;
                candidates.insert(candidates.end(), idx->tris.begin() + static_cast<std::ptrdiff_t>(idx->start[b]), idx->tris.begin() + static_cast<std::ptrdiff_t>(idx->start[b + 1]));
            }
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
        } else {
            for (std::uint32_t t = 0; t < g.indices.size() / 3; ++t) candidates.push_back(t);
        }
        for (const std::uint32_t t : candidates) {
            std::array<double, 3> w[3];
            bool ok = true;
            for (int c = 0; c < 3 && ok; ++c) {
                const std::uint32_t vi = g.indices[static_cast<std::size_t>(t) * 3 + static_cast<std::size_t>(c)];
                if (vi >= vcount) { ok = false; break; }
                w[c] = apply(to_world, static_cast<double>(g.positions[vi * 3]), static_cast<double>(g.positions[vi * 3 + 1]), static_cast<double>(g.positions[vi * 3 + 2]));
            }
            if (ok) voxelise_triangle(w, voxel, origin, s, mirrored, out, around, hits, 0);
        }
    }
    for (const auto& provider : providers) provider->voxelise(level, brick, out, sums);
    bool any = false;
    for (const std::uint32_t row : out.rows) if (row != 0) any = true;
    if (!any) return;
    out.empty = false;
    // a voxel on the seam of a face's triangles counts once, so a seam never outweighs the face behind it
    const auto key = [](const VoxelHit& h) { return std::tuple(reinterpret_cast<std::uintptr_t>(h.src), h.z, h.y, h.x, h.n[0], h.n[1], h.n[2]); };
    std::sort(hits.begin(), hits.end(), [&](const VoxelHit& a, const VoxelHit& b) { return key(a) < key(b); });
    hits.erase(std::unique(hits.begin(), hits.end(), [&](const VoxelHit& a, const VoxelHit& b) { return key(a) == key(b); }), hits.end());
    sum_hits(out, around, hits, sums);
    out.cells.resize(sums.size());
    for (std::size_t i = 0; i < sums.size(); ++i) {
        const ClipmapCellSum& s = sums[i];
        if (s.n == 0) continue;
        const std::uint32_t cx = static_cast<std::uint32_t>(i % kClipmapCellsPerBrick), cy = static_cast<std::uint32_t>((i / kClipmapCellsPerBrick) % kClipmapCellsPerBrick), cz = static_cast<std::uint32_t>(i / (kClipmapCellsPerBrick * kClipmapCellsPerBrick));
        std::uint32_t solid = 0;
        for (std::uint32_t k = 0; k < 8; ++k) if (out.solid(cx * 2 + (k & 1), cy * 2 + ((k >> 1) & 1), cz * 2 + (k >> 2))) ++solid;
        ClipmapCellAttr& a = out.cells[i];
        a.albedo = static_cast<std::uint32_t>(s.r / s.n) | (static_cast<std::uint32_t>(s.g / s.n) << 8) | (static_cast<std::uint32_t>(s.b / s.n) << 16) | ((solid * 255u / 8u) << 24);
        if (s.bare * 2 >= s.n) a.albedo &= ~(1u << 24);
        a.normal = pack_octahedral(static_cast<double>(s.nx), static_cast<double>(s.ny), static_cast<double>(s.nz));
        a.flags = 1u | s.faces << kFacesShift;
        if (s.exposed == 0) continue;
        const double en = static_cast<double>(s.exposed) * 256.0;
        a.emission = clipmap_pack_rgb9e5(static_cast<float>(static_cast<double>(s.er) / en), static_cast<float>(static_cast<double>(s.eg) / en), static_cast<float>(static_cast<double>(s.eb) / en));
        if (has_side(s)) a.flags |= kSideBit | (pack_octahedral12(static_cast<double>(s.sx), static_cast<double>(s.sy), static_cast<double>(s.sz)) << kSideShift);
    }
}

ClipmapRays clipmap_rays(std::uint32_t count) noexcept {
    ClipmapRays out;
    out.count = std::min(count, kClipmapMaxRays);
    const double golden = 2.399963229728653;
    const double four_pi = 12.566370614359172;
    // a set of at most half the table has a second one behind it, turned by 36 degrees about the vertical: no symmetry gives one from the other
    const std::uint32_t sets = out.count <= kClipmapMaxRays / 2 ? 2 : 1;
    for (std::uint32_t j = 0; j < out.count * sets; ++j) {
        const std::uint32_t i = j % out.count;
        const double z = 1.0 - (2.0 * i + 1.0) / out.count;
        const double rr = std::sqrt(std::max(0.0, 1.0 - z * z));
        const double phi = golden * i + (j == i ? 0.0 : 0.6283185307179586);
        const double v[3] = {rr * core::detmath::cos(phi), z, rr * core::detmath::sin(phi)};
        const double m = std::max({std::fabs(v[0]), std::fabs(v[1]), std::fabs(v[2])});
        std::int32_t d[3];
        for (int k = 0; k < 3; ++k) d[k] = jage::core::saturate_cast<std::int32_t>(std::round(v[k] / m * kClipmapRayScale));
        out.dirs[j] = {d[0], d[1], d[2], 0};
        if (j != i) continue;
        const double len = std::sqrt(static_cast<double>(d[0]) * d[0] + static_cast<double>(d[1]) * d[1] + static_cast<double>(d[2]) * d[2]);
        const double w = four_pi / out.count;
        out.weights[j] = {static_cast<float>(0.28209479177387814 * w), static_cast<float>(0.4886025119029199 * d[0] / len * w), static_cast<float>(0.4886025119029199 * d[1] / len * w), static_cast<float>(0.4886025119029199 * d[2] / len * w)};
    }
    return out;
}

// ---- the clipmap ----

namespace {
enum class CellBoxes : std::uint32_t { None = 0, Emitters = 1, Solid = 2 };
struct LevelGpu { std::int32_t origin[4]; std::int32_t wrap[4]; float place[4]; };
struct FrameGpu {
    std::uint32_t dims[4];
    std::uint32_t misc[4];
    std::uint32_t light[4];
    std::uint32_t tex[4];
    std::int32_t sun[4];
    float sun_color[4];
    float sun_dir[4];
    float fog_layer[4];
    float snow[4], snow_wind[4];
    float sky_sh[7][4];
    float sky_radiance_sh[7][4];
    std::int32_t valid_lo[kClipmapMaxLevels][4];
    std::int32_t valid_hi[kClipmapMaxLevels][4];
    std::int32_t lit_lo[kClipmapMaxLevels][4];
    std::int32_t lit_hi[kClipmapMaxLevels][4];
    std::int32_t derived_lo[kClipmapMaxLevels][4];
    std::int32_t derived_hi[kClipmapMaxLevels][4];
    LevelGpu level[kClipmapMaxLevels];
    std::int32_t dirs[kClipmapMaxRays][4];
    float weights[kClipmapMaxRays][4];
};
static_assert(clipmap_header_word(kClipmapMaxLevels, 64, {{18, 18, 18}, kClipmapFadeFrames}) < kClipmapLoading, "the header word keeps its flags free");
static_assert(sizeof(FrameGpu) == 16 * (8 + 2 + 7 + 7 + 8 + 8 + 8 + 12 + 128), "FrameGpu mirrors ClipmapFrame");

struct BrickKey {
    std::uint32_t level = 0;
    ClipmapInt3 b;
    [[nodiscard]] bool operator<(const BrickKey& o) const noexcept { return level != o.level ? level < o.level : b < o.b; }
    [[nodiscard]] bool operator==(const BrickKey&) const noexcept = default;
};
struct BrickResult {
    std::atomic<bool> ready{false};
    bool empty = true;
    std::array<std::uint16_t, kClipmapBrick * kClipmapBrick> rows{};
    std::vector<std::uint16_t> indices;  // empty when cells holds the dense array or zero surface cells
    std::vector<ClipmapCellAttr> cells;
};
struct BrickEntry {
    std::shared_ptr<BrickResult> result;  // the newest job's, released once empty or uploaded into the window
    std::uint32_t generation = 0, result_generation = 0;
    bool ready = false;        // voxelised at result_generation (empty, or resident in the window)
    bool empty = false;        // ready brick holds no geometry: upload needs no BrickResult
    bool left_window = false;  // released at upload and later shifted out; re-voxelised only if a window needs it again
    bool resident = false;     // the window holds this geometry, even while its colour changes
    bool repaint = false;      // the material changed since the last submission
    bool surface = false;      // the resident brick is neither empty nor solid throughout
    std::uint32_t touched = 0;
    std::uint32_t result_frame = 0;  // the frame its job was submitted in
    bool lit = false;                // the light passes wrote its cells since it entered its window
    std::uint32_t lit_frame = 0;     // the frame that lit it last
    ClipmapRaySets rays;             // the mean its cells keep
    double light_moved = 0;          // Impl::light_moved as it was lit last
    bool shown = false;              // it was resident in its window before: its next upload is changed geometry
    bool changed = false;            // a change of geometry waits for its upload
    bool rested = false;             // only a box that left or came to rest waits: its set is the moving boxes' or was marked when it stopped
    std::uint32_t surface_cells = 0; // cells that hold a surface, and the sum of their albedo bytes
    std::uint64_t albedo_sum = 0;
};
struct Box3 {
    ClipmapInt3 lo, hi;  // absolute level units, hi exclusive
    [[nodiscard]] bool empty() const noexcept { return hi.x <= lo.x || hi.y <= lo.y || hi.z <= lo.z; }
    void add(const Box3& o) noexcept {
        if (o.empty()) return;
        if (empty()) { *this = o; return; }
        lo = {std::min(lo.x, o.lo.x), std::min(lo.y, o.lo.y), std::min(lo.z, o.lo.z)};
        hi = {std::max(hi.x, o.hi.x), std::max(hi.y, o.hi.y), std::max(hi.z, o.hi.z)};
    }
    [[nodiscard]] Box3 grown(std::int32_t g) const noexcept { return {{lo.x - g, lo.y - g, lo.z - g}, {hi.x + g, hi.y + g, hi.z + g}}; }
    [[nodiscard]] Box3 clipped(const Box3& o) const noexcept { return {{std::max(lo.x, o.lo.x), std::max(lo.y, o.lo.y), std::max(lo.z, o.lo.z)}, {std::min(hi.x, o.hi.x), std::min(hi.y, o.hi.y), std::min(hi.z, o.hi.z)}}; }
    [[nodiscard]] std::int64_t volume() const noexcept { return empty() ? 0 : static_cast<std::int64_t>(hi.x - lo.x) * (hi.y - lo.y) * (hi.z - lo.z); }
};
// the first part of `box` within `budget` units: whole z layers, else whole x rows of its first layer; `rest` gets what is left
Box3 split_off(const Box3& box, std::int64_t budget, std::vector<Box3>& rest) {
    const std::int64_t sx = box.hi.x - box.lo.x, layer = sx * (box.hi.y - box.lo.y);
    if (box.volume() <= budget) return box;
    Box3 part = box, left = box;
    if (layer <= budget) {
        part.hi.z = box.lo.z + static_cast<std::int32_t>(budget / layer);
        left.lo.z = part.hi.z;
        rest.push_back(left);
        return part;
    }
    part.hi.z = box.lo.z + 1;
    part.hi.y = box.lo.y + static_cast<std::int32_t>(std::max<std::int64_t>(1, budget / std::max<std::int64_t>(sx, 1)));
    left.hi.z = part.hi.z;
    left.lo.y = part.hi.y;
    if (!left.empty()) rest.push_back(left);
    left = box;
    left.lo.z = part.hi.z;
    if (!left.empty()) rest.push_back(left);
    return part;
}
struct TraceRegion { Box3 cells; bool blocking = false; Box3 face{}; };  // face: the whole slab, invalid until every part is traced
// boxes of work, merged only where their union wastes nothing (a slab and the far edge of a window stay two boxes)
struct Regions {
    std::vector<Box3> boxes;
    void add(const Box3& b) {
        if (b.empty()) return;
        Box3 cur = b;
        for (const Box3& q : boxes)
            if (q.clipped(cur).volume() == cur.volume()) return;
        for (;;) {
            bool merged = false;
            for (std::size_t i = 0; i < boxes.size(); ++i) {
                Box3 u = boxes[i];
                u.add(cur);
                if (u.volume() <= boxes[i].volume() + cur.volume()) {
                    cur = u;
                    boxes.erase(boxes.begin() + static_cast<std::ptrdiff_t>(i));
                    merged = true;
                    break;
                }
            }
            if (!merged) break;
        }
        boxes.push_back(cur);
    }
};
struct Level {
    bool placed = false;
    ClipmapInt3 origin;          // window origin in level voxels, brick aligned
    Regions distance, reach;     // this frame's work in voxels and cells (absolute)
    std::vector<TraceRegion> traces;  // queued, absolute cells
    Regions pending_boxes;            // coalesced moving-box cells waiting for the next wave (absolute cells)
    std::int32_t refresh_row = 0;     // the next row of x of the refresh walk, y + C z (window-relative cells)
    std::int32_t refresh_left = 0;    // rows left to finish the refresh turn after the last change
    std::int32_t refresh_walked = 0;  // rows walked since the last completed refresh turn
    std::uint32_t refresh_turns = 0;  // full refresh turns completed on this level
    bool built = false;               // every brick was resident once since the window was placed
    bool derived = false;             // the distances stood in the whole window once since it was placed or moved unbuilt
    // the coarsest level's first part, in the picture until the level is built and has come in: the bricks made for it and its cells' voxels (absolute)
    Box3 made, part;
    bool part_in = false, part_stale = false;  // it is read; a brick of it was voxelised again since
    bool part_batch = false;  // the first part fit in one submission and can upload together when ready
    std::uint32_t part_frame = 0, part_times = 0, part_steps = 0;  // when it was made last, how often again, and its steps of kClipmapFadeFrames
    Box3 lit;                    // the cells whose light a reader takes (absolute): every brick in it was lit
};
struct Source {
    ClipmapSource src;
    std::uint32_t material = 0;
    std::uint64_t hash = 0;  // world bits, geometry, material and its revision
    bool dynamic = false;
    float reach = 0;
    std::uint32_t still = 0;  // frames a dynamic source has not moved
    std::uint32_t seen = 0;
    std::vector<ClipmapInt3> grid;  // the grid cells it is listed in
};
struct DynamicBox {
    float centre[4], axes[3][4], albedo[4], emission[4];
    double world_lo[3], world_hi[3];
};

ClipmapColour graph_colour(const GraphMaterialLayout& layout, const MaterialStore& materials, std::uint32_t handle, const TextureStore& textures) {
    GpuMaterial colour;
    for (std::size_t i = 0; i < 3; ++i) colour.base_color[i] = layout.gi_albedo;
    colour.emission_color[3] = 1;
    const auto read = [&](const GraphMaterialLayout::Slot& slot, std::span<const std::uint32_t> words) {
        if (slot.word >= words.size()) return;
        if (slot.type == shadergraph::PropertyType::Texture2D) {
            if (slot.reference == "_BaseMap") colour.base_map = words[slot.word];
            if (slot.reference == "_EmissionMap") colour.emission_map = words[slot.word];
            return;
        }
        if (slot.type != shadergraph::PropertyType::Color && slot.type != shadergraph::PropertyType::Vector4 && slot.type != shadergraph::PropertyType::Vector3) return;
        float* rgb = slot.reference == "_BaseColor" ? colour.base_color : slot.reference == "_EmissionColor" ? colour.emission_color : nullptr;
        if (!rgb || slot.word + 3 > words.size()) return;
        for (std::size_t i = 0; i < 3; ++i) rgb[i] = std::bit_cast<float>(words[slot.word + i]);
    };
    const auto block = materials.graph_block_words(handle);
    for (const auto& slot : layout.values) read(slot, block);
    for (const auto& slot : layout.textures) read(slot, block);
    for (const auto& slot : layout.gi_globals) read(slot, materials.global_words(slot.reference));
    return clipmap_material_colour(colour, textures);
}

double mesh_area(const MeshGeometry& mesh, const Affine& transform) {
    double sum = 0;
    for (std::size_t i = 2; i < mesh.indices.size(); i += 3) {
        std::array<double, 3> v[3];
        for (std::size_t j = 0; j < 3; ++j) {
            const std::size_t at = static_cast<std::size_t>(mesh.indices[i - 2 + j]) * 3;
            if (at + 2 >= mesh.positions.size()) return 0;
            const auto* p = &mesh.positions[at];
            v[j] = apply(transform, static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2]));
        }
        double length2 = 0;
        for (std::size_t j = 0; j < 3; ++j) {
            const auto k = (j + 1) % 3;
            const double cross_axis = (v[1][j] - v[0][j]) * (v[2][k] - v[0][k]) - (v[1][k] - v[0][k]) * (v[2][j] - v[0][j]);
            length2 += cross_axis * cross_axis;
        }
        sum += 0.5 * std::sqrt(length2);
    }
    return sum;
}

void paint_box(DynamicBox& b, const GpuMesh& mesh, const Affine& transform, const ClipmapColour& colour, double sky) {
    for (std::size_t k = 0; k < 3; ++k) b.albedo[k] = static_cast<float>(colour.albedo[k]) / 255.0f;
    if (*std::max_element(colour.emission.begin(), colour.emission.end()) <= 0) return;
    const double x = static_cast<double>(b.axes[0][3]), y = static_cast<double>(b.axes[1][3]), z = static_cast<double>(b.axes[2][3]);
    const double area = 8 * (x * y + x * z + y * z);
    if (!(area > 0)) return;
    constexpr double pi = 3.141592653589793;
    const double scale = mesh.geometry && !mesh.geometry->positions.empty() ? mesh_area(*mesh.geometry, transform) / area : pi / 6;
    for (std::size_t k = 0; k < 3; ++k) b.emission[k] = static_cast<float>(std::clamp(scale * static_cast<double>(colour.emission[k]), 0.0, 60000.0));
    const double power = 0.2126 * static_cast<double>(b.emission[0]) + 0.7152 * static_cast<double>(b.emission[1]) + 0.0722 * static_cast<double>(b.emission[2]);
    if (!(power > 0)) return;
    const double projected = 4 * std::sqrt(x * x * y * y + x * x * z * z + y * y * z * z);
    const double reach = sky > 0 ? std::sqrt(power * projected / (pi * 0.02 * sky)) : 16;
    b.emission[3] = static_cast<float>(std::clamp(reach, scene_clipmap_voxel_size(0) * kClipmapBrick, 16.0));
}

// A set of the windows' bricks: a byte a brick of each level's window, addressed by absolute brick coordinates.
struct BrickMask {
    std::int32_t nb = 0;
    std::uint32_t levels = 0;
    std::array<ClipmapInt3, kClipmapMaxLevels> b0{};
    std::vector<std::uint8_t> bits;
    void reset(std::int32_t side, std::uint32_t level_count, const std::array<ClipmapInt3, kClipmapMaxLevels>& first) {
        nb = side; levels = level_count; b0 = first;
        bits.assign(static_cast<std::size_t>(levels) * static_cast<std::size_t>(nb * nb * nb), 0);
    }
    [[nodiscard]] std::size_t at(std::uint32_t l, std::int32_t x, std::int32_t y, std::int32_t z) const noexcept {
        return static_cast<std::size_t>(l) * static_cast<std::size_t>(nb * nb * nb) + static_cast<std::size_t>((z * nb + y) * nb + x);
    }
    [[nodiscard]] bool get(std::uint32_t l, const ClipmapInt3& b) const noexcept {
        const std::int32_t x = b.x - b0[l].x, y = b.y - b0[l].y, z = b.z - b0[l].z;
        return l < levels && x >= 0 && y >= 0 && z >= 0 && x < nb && y < nb && z < nb && bits[at(l, x, y, z)] != 0;
    }
    // the bricks lo to hi of a level, both ends in; whether any lay in the window
    bool add(std::uint32_t l, const ClipmapInt3& lo, const ClipmapInt3& hi) {
        const std::int32_t x0 = std::max(lo.x - b0[l].x, 0), y0 = std::max(lo.y - b0[l].y, 0), z0 = std::max(lo.z - b0[l].z, 0);
        const std::int32_t x1 = std::min(hi.x - b0[l].x, nb - 1), y1 = std::min(hi.y - b0[l].y, nb - 1), z1 = std::min(hi.z - b0[l].z, nb - 1);
        if (x0 > x1 || y0 > y1 || z0 > z1) return false;
        for (std::int32_t z = z0; z <= z1; ++z) for (std::int32_t y = y0; y <= y1; ++y) for (std::int32_t x = x0; x <= x1; ++x) bits[at(l, x, y, z)] = 1;
        return true;
    }
    // every brick with one of the set among its 26 neighbours joins
    void widen() {
        const std::vector<std::uint8_t> was = bits;
        for (std::uint32_t l = 0; l < levels; ++l) for (std::int32_t z = 0; z < nb; ++z) for (std::int32_t y = 0; y < nb; ++y) for (std::int32_t x = 0; x < nb; ++x) {
            if (was[at(l, x, y, z)] == 0) continue;
            for (std::int32_t dz = std::max(z - 1, 0); dz <= std::min(z + 1, nb - 1); ++dz) for (std::int32_t dy = std::max(y - 1, 0); dy <= std::min(y + 1, nb - 1); ++dy)
                for (std::int32_t dx = std::max(x - 1, 0); dx <= std::min(x + 1, nb - 1); ++dx) bits[at(l, dx, dy, dz)] = 1;
        }
    }
    void merge(const BrickMask& o) { for (std::size_t i = 0; i < bits.size() && i < o.bits.size(); ++i) bits[i] = bits[i] | o.bits[i]; }
};

std::uint64_t mat_hash(const Mat4& m) noexcept { return core::xxh64(m.m, sizeof m.m); }
}  // namespace

struct SceneClipmap::Impl {
    explicit Impl(r::Device& d) : device(d) {}
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    r::Device& device;
    // Close a group when a provider leaves. Only jobs up to that point can still read it.
    struct VoxelJobs {
        jobs::Counter commands;
        std::shared_ptr<std::atomic<unsigned>> live = std::make_shared<std::atomic<unsigned>>(0u);
        std::vector<std::weak_ptr<ClipmapProvider>> leaving;

        [[nodiscard]] unsigned pending() const {
            return static_cast<unsigned>(commands.value()) + live->load(std::memory_order_acquire);
        }
        void finish() {
            if (pending() == 0) return;
            const core::LoadWait wait("scene clipmap bricks");
            jobs::wait(commands);
            while (const auto left = live->load(std::memory_order_acquire)) live->wait(left, std::memory_order_acquire);
        }
    };
    std::deque<VoxelJobs> groups{1};

    void collect() {
        while (groups.size() > 1 && groups.front().pending() == 0) {
            for (const auto& weak : groups.front().leaving) if (const auto source = weak.lock()) source->observed(false);
            groups.pop_front();
        }
    }
    void begin_frame() {
        jobs_in_flight = 0;
        for (auto& group : groups) {
            if (!core::on_frame_thread()) group.finish();
            jobs_in_flight += group.pending();
        }
        collect();
    }
    // pipelines and textures
    Renderer::Shader stage[kPasses];
    r::PipelineHandle pipeline[kPasses];
    // the passes every tier runs, and the light's, made when gi.bounce first is pixel
    struct Family { int first = 0, count = 0; const char* name = ""; const char* off = ""; bool ok = false; std::string error; r::OffFrameBuild build; };
    Family base_family{0, kLightFirstPass, "scene_clipmap", "gi.scene_clipmap off", false, {}, {}};
    Family light_family{kLightFirstPass, kLightPasses, "scene_clipmap_light", "gi.bounce off", false, {}, {}};
    Family probe_family{kProbePass, 1, "scene_clipmap_probe", "no rays traced", false, {}, {}};
    bool catch_up = false, tool_catch_up = false;
    enum Tex { Occ, Sdf, Attr, Reach, Mask, Sky, SkyRaw, Direct, BounceRaw, BounceDirRaw, Bounce, BounceDir, TexCount };
    static constexpr Tex kLightTex[] = {Direct, BounceRaw, BounceDirRaw, Bounce, BounceDir};
    r::TextureHandle tex[TexCount];
    r::ResourceState state[TexCount]{};
    SceneClipmapTier tier = SceneClipmapTier::Off;
    SceneClipmapTierParams params;
    ClipmapRays rays;
    std::array<Level, kClipmapMaxLevels> levels;
    // CPU state
    // the ids themselves: a hash of them let two still objects share an entry, and each moved the other
    struct SourceKey {
        ecs::Entity entity;
        std::uint32_t part = 0, primitive = 0;
        friend bool operator==(const SourceKey&, const SourceKey&) = default;
        friend bool operator<(const SourceKey& a, const SourceKey& b) noexcept { return std::tuple(a.entity.id(), a.part, a.primitive) < std::tuple(b.entity.id(), b.part, b.primitive); }
    };
    using SourceMap = std::map<SourceKey, Source>;
    SourceMap sources;
    using ListedSource = const SourceMap::value_type*;
    struct Colour { std::uint64_t revision = 0, means = 0, version = 0, globals = 0; std::uint32_t handle = MaterialStore::kNoMaterial; ClipmapColour colour; };
    std::map<std::uint32_t, Colour> colours;  // the material colour table, by material slot, its handle and revision
    std::map<ClipmapInt3, std::vector<ListedSource>> grid;
    std::map<BrickKey, BrickEntry> bricks;
    struct Want { BrickKey key; BrickEntry* entry; };
    std::vector<ClipmapInt3> offsets;
    std::vector<Want> wants;
    std::vector<const Want*> builds, remakes, arrivals, colour_uploads;
    bool first_priority = false;
    std::array<ClipmapInt3, kClipmapMaxLevels> cached_origins{};
    std::vector<ClipmapInt3> grid_scratch;
    std::vector<ListedSource> source_scratch;
    struct Candidate { double dist; DynamicBox box; bool skinned; };
    std::vector<Candidate> candidates;
    std::uint32_t frame = 0, jobs_in_flight = 0;
    bool remake_first = false;
    std::vector<DynamicBox> boxes, last_boxes;
    std::uint32_t sky_boxes = 0, last_sky_boxes = 0;  // the rigid prefix of each list
    CellBoxes cell_boxes = CellBoxes::None;
    std::uint32_t resting = 0;  // dynamic sources that may come to rest
    std::array<double, 3> camera{}, ahead{};  // ahead: the direction it looks in
    // this frame's work for record()
    std::vector<std::uint32_t> upload;  // brick records
    std::uint32_t upload_count = 0;
    struct Dispatch { std::uint32_t level; Box3 box; std::uint32_t rounds = 0; };  // window-relative after planning; rounds: a trace's bound, 0 the tier's
    std::vector<Dispatch> d_distance, d_reach, d_trace;
    std::vector<Dispatch> d_forget;  // cells whose traced sky is another place's
    std::vector<ClipmapTraceBox> last_trace_boxes;
    std::uint32_t next_refresh_level = 0, box_waves = 0;
    bool box_wave_active = false;
    FrameGpu frame_gpu{};
    std::uint32_t cells_traced = 0;
    bool frame_ready = false;
    std::array<double, 3> anchor{};
    std::array<std::int32_t, 3> sun{};
    float sun_color[3] = {0, 0, 0}, sun_dir[3] = {0, 1, 0};
    bool has_sun = false;
    float fog_layer[3] = {};
    FrameOverride::LyingSnow snow, last_snow;
    std::array<float, 2> last_fog_layer{};
    std::uint64_t light_hash = 0, sky_hash = 0;
    double light_moved = 0;  // what sun, sky and snow have moved so far, in steps of kCreep and kCreepTurn
    std::array<float, 6> last_sun{};  // the sun's direction and colour, and the sky's harmonics, of the last change
    std::array<float, 28> last_sky{};
    // the light walk: the local lights, and the active bricks the light passes take in an order frozen at each walk's start
    std::vector<ClipmapLight> lights;
    bool light_on = false, light_waits = false, light_was_on = false, light_changed = false, light_jumped = false, light_forced = false;
    bool light_textures = false;
    // the probe: rays queued for the next recorded frame, and the buffer the last traced rays' results were copied into
    std::vector<ClipmapRay> probe_queue;
    r::BufferHandle probe_readback;
    std::uint32_t probe_traced = 0;
    // the walk's queues, the lights as their sets were last marked, and what this frame changed
    ClipmapLightWalk walk;
    std::map<std::uint64_t, ClipmapLight> marked_lights;
    std::vector<BrickKey> changed_bricks;
    std::vector<BrickKey> entered_bricks;  // uploaded into a built level's window for the first time since they entered it
    std::vector<DynamicBox> departed;
    std::vector<DynamicBox> settled;       // the boxes whose source was voxelised where it rests this frame
    std::uint32_t light_marked_moving = 0, light_marked_scrolled = 0;
    std::vector<DynamicBox> arrived;  // the boxes that reached their place in the frame before
    std::uint64_t event_serial = 0;
    ClipmapWalkShares light_shares;
    std::uint32_t light_marked = 0;
    std::vector<std::uint32_t> light_bricks;  // this frame's bricks for the light passes: level and first cell, window-relative
    std::array<std::array<std::int32_t, 6>, kClipmapMaxLevels> lit{};  // this frame's light boxes, window-relative
    // the frame's imports into the graph, shared by record and record_view
    const rg::Graph* imported = nullptr;  // each camera of a frame has its own
    rg::BufferId g_frame;
    r::BufferHandle frame_boxes;
    rg::TextureId g_tex[TexCount];
    Renderer::PostProgram* view_program = nullptr;
    bool view_tried = false, view_ready = false;
    std::array<std::array<std::int32_t, 6>, kClipmapMaxLevels> valid{};
    // per level the box the lookup reads, in absolute cells: it shrinks at once and grows towards the valid box gradually
    std::array<std::array<double, 6>, kClipmapMaxLevels> shown{};
    std::array<bool, kClipmapMaxLevels> shown_on{};
    std::array<std::uint32_t, kClipmapMaxLevels> fade{};  // the steps of kClipmapFadeFrames a shown level has come into the picture
    bool starting = false;                                // the pipelines are being made: the tier asked for comes
    bool late = false;                                    // pictures were drawn meanwhile, so what comes first fades in
    std::array<double, 3> last_camera{};

    [[nodiscard]] std::int32_t n() const noexcept { return static_cast<std::int32_t>(params.voxels); }
    [[nodiscard]] std::int32_t c() const noexcept { return static_cast<std::int32_t>(params.voxels / 2); }

    void import_frame(Renderer& renderer, rg::Graph& graph) {
        if (imported == &graph) return;
        imported = &graph;
        g_frame = renderer.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&frame_gpu), sizeof frame_gpu), "clipmap-frame");
        std::vector<float> box_words(std::max<std::size_t>(boxes.size(), 1) * 24, 0.0f);
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            float* w = &box_words[i * 24];
            const DynamicBox& b = boxes[i];
            w[0] = static_cast<float>(static_cast<double>(b.centre[0]) - anchor[0]); w[1] = static_cast<float>(static_cast<double>(b.centre[1]) - anchor[1]); w[2] = static_cast<float>(static_cast<double>(b.centre[2]) - anchor[2]); w[3] = b.centre[3];
            for (int k = 0; k < 3; ++k) for (int j = 0; j < 4; ++j) w[4 + k * 4 + j] = b.axes[k][j];
            std::copy_n(b.albedo, 4, w + 16);
            std::copy_n(b.emission, 4, w + 20);
        }
        frame_boxes = renderer.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(box_words.data()), box_words.size() * 4), r::BufferUsage::Storage, "clipmap-boxes");
        constexpr std::string_view kNames[TexCount] = {"clipmap-occupancy", "clipmap-distance", "clipmap-surface", "clipmap-reach", "clipmap-visibility", "clipmap-sky", "clipmap-sky-traced", "clipmap-direct",
                                                       "clipmap-bounce-traced", "clipmap-bounce-dir-traced", "clipmap-bounce", "clipmap-bounce-dir"};
        for (int i = 0; i < TexCount; ++i) {
            g_tex[i] = {};
            if (!tex[i].valid()) continue;
            g_tex[i] = graph.import_texture(tex[i], state[i], kNames[i]);
            graph.export_resource(g_tex[i], r::ResourceState::ShaderRead);
        }
    }
    void destroy_textures() {
        forget_light();
        light_textures = false;
        for (r::TextureHandle& t : tex) if (t.valid()) { device.destroy(t); t = {}; }
        for (r::ResourceState& s : state) s = r::ResourceState::Undefined;
    }
    // no brick is lit and no walk runs: the light textures went or their content did
    void forget_light() {
        for (auto& [key, e] : bricks) e.lit = false;
        for (Level& l : levels) l.lit = Box3{};
        lit = {};
        walk.clear();
        marked_lights.clear();
        arrived.clear();
        light_was_on = false;
    }
    void destroy_light_textures() {
        forget_light();
        light_textures = false;
        for (const Tex t : kLightTex) {
            if (tex[t].valid()) { device.destroy(tex[t]); tex[t] = {}; }
            state[t] = r::ResourceState::Undefined;
        }
    }
    void destroy_all() {
        base_family.build.reset();
        light_family.build.reset();
        probe_family.build.reset();
        for (auto& group : groups) group.finish();
        collect();
        for (const Provider& p : providers) if (const auto source = p.source.lock()) source->observed(false);
        providers.clear();
        destroy_textures();
        if (probe_readback.valid()) { device.destroy(probe_readback); probe_readback = {}; }
        probe_traced = 0;
        for (r::PipelineHandle& p : pipeline) if (p.valid()) { device.destroy(p); p = {}; }
    }
    bool device_writes_the_textures(std::string& error) const {
        const r::Capabilities& caps = device.capabilities();
        if (!caps.compute) {
            (void)r::compute_family_supported(caps, "scene_clipmap", {}, "gi.scene_clipmap off", "renderer");
            error = "the device has no compute shaders";
            return false;
        }
        if (!caps.storage_textures) {
            core::emit(core::Severity::Warning, "renderer", "scene_clipmap: storage textures unavailable; using gi.scene_clipmap off");
            error = "the device writes no storage textures";
            return false;
        }
        const std::pair<r::Format, const char*> req_formats[] = {{r::Format::R32Uint, "R32Uint"}, {r::Format::RGBA32Uint, "RGBA32Uint"}, {r::Format::RGBA8Unorm, "RGBA8Unorm"}, {r::Format::RGBA16Float, "RGBA16Float"}};
        for (const auto& [f, name] : req_formats) {
            if (!device.supports_format(f, r::TextureUsage::Storage | r::TextureUsage::Sampled)) {
                core::emit(core::Severity::Warning, "renderer", std::string("scene_clipmap: ") + name + " storage textures unavailable; using gi.scene_clipmap off");
                error = std::string("the device does not write ") + name + " storage textures";
                return false;
            }
        }
        return true;
    }
    // one family's shaders and pipelines, tried once; a refusal of the light's family leaves the clipmap as it is
    bool make_pipelines(Family& f, std::string& error) {
        if (f.build.done()) { error = f.error; return f.ok; }
        if (!f.build.ready(device, [this, &f] { f.ok = build_family(f, f.error); })) return false;
        error = f.error;
        return f.ok;
    }
    bool build_family(const Family& f, std::string& error) {
        if (f.first == 0 && !device_writes_the_textures(error)) return false;
        // every stage is compiled and held against the compute limits before a shader or a pipeline is made
        std::vector<r::ComputeEntryNeeds> needs(static_cast<std::size_t>(f.count));
        for (int i = f.first; i < f.first + f.count; ++i) {
            stage[i].result = shaders::compile(shader_request(device, kShaders[i], kEntries[i], r::ShaderStage::Compute, {}, {}, std::source_location::current()));
            if (!stage[i].result.ok) { error = std::string(kShaders[i]) + " " + kEntries[i] + ": " + stage[i].result.diagnostics; return false; }
            std::uint32_t tg[3] = {1, 1, 1};
            if (stage[i].result.threadgroup.size() == 3) for (int k = 0; k < 3; ++k) tg[k] = stage[i].result.threadgroup[static_cast<std::size_t>(k)];
            needs[static_cast<std::size_t>(i - f.first)] = r::compute_entry_needs(kEntries[i], stage[i].result.compute_storage_buffers, stage[i].result.compute_storage_images, tg, stage[i].result.shared_memory_bytes);
        }
        if (!r::compute_family_supported(device.capabilities(), f.name, needs, f.off, "renderer")) {
            for (int i = f.first; i < f.first + f.count; ++i) stage[i].result = {};
            error = std::string("the device compute limits do not fit ") + f.name;
            return false;
        }
        for (int i = f.first; i < f.first + f.count; ++i) {
            if (!build_shader(device, kShaders[i], kEntries[i], r::ShaderStage::Compute, stage[i], error)) return false;
            r::ComputePipelineDesc cd;
            cd.compute = stage[i].object.get();
            cd.name = kEntries[i];
            pipeline[i] = device.create_compute_pipeline(cd);
            if (!pipeline[i].valid()) { error = std::string("clipmap pipeline ") + kEntries[i] + " failed"; return false; }
            std::vector<std::uint8_t>().swap(stage[i].result.code);
            stage[i].object.reset();
        }
        return true;
    }
    // the textures every tier holds, or with `light` the direct light and the two bounce pairs
    bool make_textures(bool light = false) {
        if (light) destroy_light_textures(); else destroy_textures();
        const std::uint32_t nn = params.voxels, cc = nn / 2, l = params.levels, words = params.rays / 32;
        struct Spec { Tex t; r::Format f; std::uint32_t w, h, d; std::uint32_t usage; const char* name; };
        const std::uint32_t base = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
        const Spec specs[] = {
            {Occ, r::Format::R32Uint, nn / 16, nn, nn * l, base, "clipmap-occupancy"},
            {Sdf, r::Format::R32Uint, nn / 8, nn, nn * l, base, "clipmap-distance"},
            {Attr, r::Format::RGBA32Uint, cc, cc, cc * l, base, "clipmap-surface"},
            {Reach, r::Format::RGBA8Unorm, cc, cc, cc * l * 2, base | r::TextureUsage::Bindless, "clipmap-reach"},
            {Mask, r::Format::R32Uint, cc * words, cc, cc * l, base, "clipmap-visibility"},
            {Sky, r::Format::RGBA16Float, cc, cc, cc * l, base | r::TextureUsage::Bindless, "clipmap-sky"},
            {SkyRaw, r::Format::RGBA16Float, cc, cc, cc * l, base, "clipmap-sky-traced"},
            {Direct, r::Format::RGBA16Float, cc, cc, cc * l, base | r::TextureUsage::Bindless, "clipmap-direct"},
            {BounceRaw, r::Format::RGBA16Float, cc, cc, cc * l, base, "clipmap-bounce-traced"},
            {BounceDirRaw, r::Format::RGBA8Unorm, cc, cc, cc * l, base, "clipmap-bounce-dir-traced"},
            {Bounce, r::Format::RGBA16Float, cc, cc, cc * l, base | r::TextureUsage::Bindless, "clipmap-bounce"},
            {BounceDir, r::Format::RGBA8Unorm, cc, cc, cc * l, base | r::TextureUsage::Bindless, "clipmap-bounce-dir"},
        };
        for (const Spec& s : specs) {
            if ((s.t >= Direct) != light) continue;
            r::TextureDesc td;
            td.type = r::TextureType::Texture3D;
            td.format = s.f;
            td.width = s.w; td.height = s.h; td.depth = s.d;
            td.usage = s.usage;
            td.name = s.name;
            tex[s.t] = device.create_texture(td);
            state[s.t] = r::ResourceState::Undefined;
            if (!tex[s.t].valid()) { if (light) destroy_light_textures(); else destroy_textures(); return false; }
        }
        light_textures = light;
        return true;
    }
    bool formats_ok(std::string& reason) const {
        if (device.capabilities().backend == r::Backend::Null) { reason = "no native backend"; return false; }
        return true;  // make_pipelines runs one-shot compute/storage/format checks and emits one Warning when unsupported
    }

    // a change of the distance field in `level` reaches every ray that starts there or finer: each walks a full turn again
    void owe_refresh(std::uint32_t level) {
        const std::int32_t full = c() * c();
        for (std::uint32_t l = 0; l <= level && l < kClipmapMaxLevels; ++l) {
            // a level whose whole window still waits for its first trace will see the change then
            const Box3 win = window_cells(l);
            bool untraced = false;
            for (const TraceRegion& t : levels[l].traces) untraced = untraced || (t.cells.lo == win.lo && t.cells.hi == win.hi);
            if (!untraced) levels[l].refresh_left = full;
        }
    }
    // a region inside a queued one adds nothing; overlapping non-blocking regions cascade-merge when the union wastes nothing
    static void queue_trace(Level& lv, const TraceRegion& t) {
        if (t.cells.empty()) return;
        TraceRegion n = t;
        if (n.face.empty()) n.face = n.cells;
        for (const TraceRegion& q : lv.traces)
            if (q.cells.clipped(n.cells).volume() == n.cells.volume() && (q.blocking || !n.blocking)) return;
        if (n.blocking) {
            for (TraceRegion& q : lv.traces) {
                if (!q.blocking) continue;
                Box3 u = q.cells;
                u.add(n.cells);
                if (u.volume() <= q.cells.volume() + n.cells.volume()) { q.cells = u; q.face.add(n.face); return; }
            }
            lv.traces.push_back(n);
            return;
        }
        for (;;) {
            bool merged = false;
            for (std::size_t i = 0; i < lv.traces.size(); ++i) {
                const TraceRegion& q = lv.traces[i];
                if (q.blocking) continue;
                Box3 u = q.cells;
                u.add(n.cells);
                if (u.volume() <= q.cells.volume() + n.cells.volume()) {
                    n.cells = u;
                    n.face.add(q.face);
                    lv.traces.erase(lv.traces.begin() + static_cast<std::ptrdiff_t>(i));
                    merged = true;
                    break;
                }
            }
            if (!merged) break;
        }
        lv.traces.push_back(n);
    }
    void forget() {
        for (Level& l : levels) l = Level{};
        offsets.clear();
        for (auto* queue : {&builds, &remakes, &arrivals, &colour_uploads}) std::vector<const Want*>().swap(*queue);
        wants.clear();
        std::vector<Candidate>().swap(candidates);
        std::vector<ClipmapInt3>().swap(grid_scratch);
        std::vector<ListedSource>().swap(source_scratch);
        bricks.clear();
        remake_first = false;
        boxes.clear();
        last_boxes.clear();
        sky_boxes = last_sky_boxes = 0;
        last_trace_boxes.clear();
        next_refresh_level = 0;
        box_waves = 0;
        box_wave_active = false;
        valid = {};
        shown = {};
        shown_on = {};
        fade = {};
        forget_light();
    }

    // the grid cells of a world box
    static void grid_cells(const double* lo, const double* hi, std::vector<ClipmapInt3>& out) {
        out.clear();
        std::int64_t a[3], b[3];
        for (int k = 0; k < 3; ++k) { a[k] = jage::core::saturate_cast<std::int64_t>(std::floor(lo[k] / kGridCell)); b[k] = jage::core::saturate_cast<std::int64_t>(std::floor(hi[k] / kGridCell)); }
        const std::int64_t count = (b[0] - a[0] + 1) * (b[1] - a[1] + 1) * (b[2] - a[2] + 1);
        if (count > 65536 || count <= 0) { out.push_back({std::numeric_limits<std::int32_t>::min(), 0, 0}); return; }
        for (std::int64_t z = a[2]; z <= b[2]; ++z) for (std::int64_t y = a[1]; y <= b[1]; ++y) for (std::int64_t x = a[0]; x <= b[0]; ++x)
            out.push_back({static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(z)});
    }
    void list_source(SourceMap::value_type& entry) {
        Source& s = entry.second;
        grid_cells(s.src.lo, s.src.hi, s.grid);
        for (const ClipmapInt3& g : s.grid) grid[g].push_back(&entry);
    }
    void unlist_source(SourceMap::value_type& entry) {
        Source& s = entry.second;
        for (const ClipmapInt3& g : s.grid) {
            const auto it = grid.find(g);
            if (it == grid.end()) continue;
            std::erase(it->second, &entry);
            if (it->second.empty()) grid.erase(it);
        }
        s.grid.clear();
    }
    // a world box's bricks voxelise again at every level
    enum class Change { Geometry, Rest, Colour };
    void invalidate(const double* lo, const double* hi, Change change = Change::Geometry) {
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            const double size = scene_clipmap_voxel_size(l) * kClipmapBrick;
            const Level& lv = levels[l];
            if (!lv.placed) continue;
            // only bricks the level holds or prefetches
            const std::int32_t w0x = clipmap_floor_div(lv.origin.x, kClipmapBrick) - 1, w0y = clipmap_floor_div(lv.origin.y, kClipmapBrick) - 1, w0z = clipmap_floor_div(lv.origin.z, kClipmapBrick) - 1;
            const std::int32_t span = n() / static_cast<std::int32_t>(kClipmapBrick) + 2;
            const std::int64_t ax = std::max<std::int64_t>(jage::core::saturate_cast<std::int64_t>(std::floor(lo[0] / size)), w0x), bx = std::min<std::int64_t>(jage::core::saturate_cast<std::int64_t>(std::floor(hi[0] / size)), w0x + span - 1);
            const std::int64_t ay = std::max<std::int64_t>(jage::core::saturate_cast<std::int64_t>(std::floor(lo[1] / size)), w0y), by = std::min<std::int64_t>(jage::core::saturate_cast<std::int64_t>(std::floor(hi[1] / size)), w0y + span - 1);
            const std::int64_t az = std::max<std::int64_t>(jage::core::saturate_cast<std::int64_t>(std::floor(lo[2] / size)), w0z), bz = std::min<std::int64_t>(jage::core::saturate_cast<std::int64_t>(std::floor(hi[2] / size)), w0z + span - 1);
            for (std::int64_t z = az; z <= bz; ++z) for (std::int64_t y = ay; y <= by; ++y) for (std::int64_t x = ax; x <= bx; ++x) {
                const auto it = bricks.find(BrickKey{l, {static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(z)}});
                if (it == bricks.end()) continue;
                if (change == Change::Colour) {
                    if (fresh(it->second) && !it->second.empty) it->second.repaint = true;
                    continue;
                }
                ++it->second.generation;
                if (change == Change::Rest) { it->second.rested = !it->second.changed; continue; }
                it->second.changed = true;
                it->second.rested = false;
            }
        }
    }

    void observe_sources(Renderer& renderer, std::span<const ExtractedInstance> instances, SceneClipmapStats& st) {
        MeshStore& meshes = renderer.meshes();
        MaterialStore& materials = renderer.materials();
        boxes.clear();
        settled.clear();
        departed.clear();
        auto& moving = candidates;
        moving.clear();
        auto world_box = [](const Mat4& m, const schema::Vec3& lo, const schema::Vec3& hi, double* out_lo, double* out_hi) {
            const Affine a = affine_of(m);
            for (int k = 0; k < 3; ++k) { out_lo[k] = 1e300; out_hi[k] = -1e300; }
            for (int k = 0; k < 8; ++k) {
                const std::array<double, 3> p = apply(a, static_cast<double>((k & 1) ? hi.x : lo.x), static_cast<double>((k & 2) ? hi.y : lo.y), static_cast<double>((k & 4) ? hi.z : lo.z));
                for (std::size_t j = 0; j < 3; ++j) { out_lo[j] = std::min(out_lo[j], p[j]); out_hi[j] = std::max(out_hi[j], p[j]); }
            }
        };
        const auto sh = renderer.ambient_probe();
        const auto l0 = [&](std::size_t k) { return static_cast<double>(sh[k * 4 + 3]) + static_cast<double>(sh[(k + 3) * 4 + 2]) / 3; };
        const double sky = 0.2126 * l0(0) + 0.7152 * l0(1) + 0.0722 * l0(2);
        auto make_box = [&](const Mat4& m, const GpuMesh& mesh, const ClipmapColour& colour) {
            DynamicBox b{};
            const Affine a = affine_of(m);
            const double cl[3] = {(static_cast<double>(mesh.bounds_min.x) + static_cast<double>(mesh.bounds_max.x)) * 0.5, (static_cast<double>(mesh.bounds_min.y) + static_cast<double>(mesh.bounds_max.y)) * 0.5, (static_cast<double>(mesh.bounds_min.z) + static_cast<double>(mesh.bounds_max.z)) * 0.5};
            const double he[3] = {(static_cast<double>(mesh.bounds_max.x) - static_cast<double>(mesh.bounds_min.x)) * 0.5, (static_cast<double>(mesh.bounds_max.y) - static_cast<double>(mesh.bounds_min.y)) * 0.5, (static_cast<double>(mesh.bounds_max.z) - static_cast<double>(mesh.bounds_min.z)) * 0.5};
            const std::array<double, 3> centre = apply(a, cl[0], cl[1], cl[2]);
            double radius2 = 0;
            for (int k = 0; k < 3; ++k) {
                const double col[3] = {a.m[0][k], a.m[1][k], a.m[2][k]};
                const double len = std::sqrt(col[0] * col[0] + col[1] * col[1] + col[2] * col[2]);
                const double ext = len * he[k];
                radius2 += ext * ext;
                for (int j = 0; j < 3; ++j) b.axes[k][j] = len > 0 ? static_cast<float>(col[j] / len) : (j == k ? 1.0f : 0.0f);
                b.axes[k][3] = static_cast<float>(ext);
            }
            for (int j = 0; j < 3; ++j) b.centre[j] = static_cast<float>(centre[static_cast<std::size_t>(j)]);
            b.centre[3] = static_cast<float>(std::sqrt(radius2));
            paint_box(b, mesh, a, colour, sky);
            world_box(m, mesh.bounds_min, mesh.bounds_max, b.world_lo, b.world_hi);
            return b;
        };
        auto add_box = [&](const Mat4& m, const GpuMesh& mesh, const ClipmapColour& colour, bool skinned = false) {
            const DynamicBox b = make_box(m, mesh, colour);
            const double dx = (b.world_lo[0] + b.world_hi[0]) * 0.5 - camera[0];
            const double dy = (b.world_lo[1] + b.world_hi[1]) * 0.5 - camera[1];
            const double dz = (b.world_lo[2] + b.world_hi[2]) * 0.5 - camera[2];
            moving.push_back({std::sqrt(dx * dx + dy * dy + dz * dz), b, skinned});
        };
        for (const ExtractedInstance& e : instances) {
            if (e.drawn || e.hlod_proxy || e.group_impostor || !casts_in_lights(e)) continue;
            const std::uint32_t mi = renderer.bound_mesh(e.mesh_key);
            const GpuMesh* mesh = meshes.mesh(mi);
            if (mesh == nullptr || mesh->lods.empty()) continue;
            const GpuMaterial* mat = materials.record(e.material);
            if (mat == nullptr || (mat->flags & (kTransparent | kAlphaClip)) != 0) continue;
            Colour& c = colours[MaterialStore::gpu_index(e.material)];
            const auto revision = materials.revision(e.material);
            const auto& textures = renderer.textures();
            if (c.revision != revision || c.handle != e.material || c.means != textures.mean_revision() || (c.globals != 0 && c.globals != materials.global_revision())) {
                const auto* layout = materials.graph_layout(e.material);
                const auto value = layout ? graph_colour(*layout, materials, e.material, textures) : clipmap_material_colour(*mat, textures);
                if (c.colour.albedo != value.albedo || c.colour.emission != value.emission) ++c.version;
                c.colour = value;
                c.revision = revision;
                c.handle = e.material;
                c.globals = layout && !layout->gi_globals.empty() ? materials.global_revision() : 0;
                c.means = textures.mean_revision();
            }
            if (e.skinned || !mesh->geometry) { add_box(e.world, *mesh, c.colour, e.skinned); continue; }
            const SourceKey key{e.entity, e.part, e.primitive};
            std::uint64_t h = mat_hash(e.world);
            h = core::hash_combine(h, reinterpret_cast<std::uintptr_t>(mesh->geometry.get()));
            h = core::hash_combine(h, core::hash_combine(e.material, revision));
            h = core::hash_combine(h, c.version);
            auto it = sources.find(key);
            const auto paint = [&](Source& s) {
                s.material = e.material;
                s.src.albedo = c.colour.albedo;
                s.src.emission = c.colour.emission;
                s.src.double_sided = (mat->flags & kDoubleSided) != 0 || material_render_state(*mat).cull != 2;
                s.src.bare = (mat->features & GpuMaterial::kFeatureNoSnow) != 0;
                const auto& glow = c.colour.emission;
                s.reach = *std::max_element(glow.begin(), glow.end()) > 0 ? make_box(e.world, *mesh, c.colour).emission[3] : 0;
            };
            if (it == sources.end()) {
                Source s;
                s.src.world = e.world;
                s.src.geometry = mesh->geometry;
                paint(s);
                world_box(e.world, mesh->bounds_min, mesh->bounds_max, s.src.lo, s.src.hi);
                s.hash = h;
                s.seen = frame;
                it = sources.emplace(key, std::move(s)).first;
                list_source(*it);
                invalidate(it->second.src.lo, it->second.src.hi);
                continue;
            }
            Source& s = it->second;
            s.seen = frame;
            const bool moved = mat_hash(s.src.world) != mat_hash(e.world) || s.src.geometry != mesh->geometry;
            if (s.dynamic && (moved || ++s.still < kRestFrames)) {
                if (moved) { s.src.world = e.world; s.src.geometry = mesh->geometry; s.still = 0; }
                add_box(e.world, *mesh, c.colour);
                continue;
            }
            if (!s.dynamic && s.hash == h) continue;
            if (!s.dynamic && moved) {
                // a static instance that moves or changes its mesh is a box until it rests: its bricks voxelise without it
                if (s.reach > 0) {
                    DynamicBox old{};
                    std::copy_n(s.src.lo, 3, old.world_lo);
                    std::copy_n(s.src.hi, 3, old.world_hi);
                    old.emission[3] = s.reach;
                    departed.push_back(old);
                }
                invalidate(s.src.lo, s.src.hi, Change::Rest);
                unlist_source(*it);
                s.dynamic = true;
                s.still = 0;
                s.src.world = e.world;
                s.src.geometry = mesh->geometry;
                add_box(e.world, *mesh, c.colour);
                continue;
            }
            if (!s.dynamic) {
                const bool was_double_sided = s.src.double_sided;
                paint(s);
                s.hash = h;
                invalidate(s.src.lo, s.src.hi, was_double_sided == s.src.double_sided ? Change::Colour : Change::Geometry);
                continue;
            }
            // its box of the frame before is no box that moved
            add_box(s.src.world, *mesh, c.colour);
            settled.push_back(moving.back().box);
            moving.pop_back();
            s.dynamic = false;
            s.src.world = e.world;
            s.src.geometry = mesh->geometry;
            paint(s);
            world_box(e.world, mesh->bounds_min, mesh->bounds_max, s.src.lo, s.src.hi);
            s.hash = h;
            list_source(*it);
            invalidate(s.src.lo, s.src.hi, Change::Rest);
        }
        for (auto it = sources.begin(); it != sources.end();) {
            if (it->second.seen == frame) { ++it; continue; }
            if (!it->second.dynamic) { invalidate(it->second.src.lo, it->second.src.hi); unlist_source(*it); }
            it = sources.erase(it);
        }
        std::sort(moving.begin(), moving.end(), [](const Candidate& a, const Candidate& b) { return a.dist < b.dist; });
        // Keep the nearest boxes for rays and emission, with sky casters first.
        const auto nearest = std::span(moving).first(std::min<std::size_t>(moving.size(), params.boxes));
        for (const Candidate& b : nearest) if (!b.skinned) boxes.push_back(b.box);
        sky_boxes = static_cast<std::uint32_t>(boxes.size());
        if (sky_boxes < nearest.size()) for (const Candidate& b : nearest) if (b.skinned) boxes.push_back(b.box);
        std::uint32_t dyn = 0;
        for (const auto& [k, s] : sources) if (s.dynamic) ++dyn;
        resting = dyn;
        st.sources = static_cast<std::uint32_t>(sources.size()) - dyn;
        st.dynamic_sources = dyn + static_cast<std::uint32_t>(moving.size() > dyn ? moving.size() - dyn : 0);
        st.boxes = static_cast<std::uint32_t>(boxes.size());
    }

    // the window origin a level wants around the camera, brick aligned
    ClipmapInt3 wanted_origin(std::uint32_t l) const noexcept {
        const double v = scene_clipmap_voxel_size(l);
        const std::int32_t half = n() / 2, b = static_cast<std::int32_t>(kClipmapBrick);
        ClipmapInt3 o;
        std::int32_t* out[3] = {&o.x, &o.y, &o.z};
        for (int k = 0; k < 3; ++k) {
            const auto cv = jage::core::saturate_cast<std::int32_t>(std::floor(camera[static_cast<std::size_t>(k)] / v));
            *out[k] = clipmap_floor_div(cv - half + b / 2, b) * b;
        }
        return o;
    }

    static void leave_window(BrickEntry& e) noexcept {
        e.resident = false;
        e.lit = false;
        e.shown = false;
        if (e.ready && !e.empty && !e.result) {
            e.ready = false;
            e.left_window = true;
        }
    }

    struct Provider {
        std::weak_ptr<ClipmapProvider> source;
        ClipmapBox box;
        [[nodiscard]] bool intersects(const double* lo, const double* hi) const noexcept {
            return box.lo[0] <= box.hi[0] && box_overlap(box.lo, box.hi, lo, hi);
        }
    };
    std::vector<Provider> providers;

    void observe_providers(const std::vector<Renderer::ProviderEntry>& registered) {
        std::vector<Provider> next;
        std::vector<ClipmapBox> changes;
        for (const auto& entry : registered) {
            const auto& weak = entry.reader;
            auto source = weak.lock();
            if (!source) continue;
            ClipmapBox box;
            source->bounds(box.lo, box.hi);
            const auto prior = std::find_if(providers.begin(), providers.end(), [&](const Provider& p) { return p.source.lock() == source; });
            if (prior == providers.end()) {
                changes.push_back(box);
                source->observed(true);
            } else {
                providers.erase(prior);
            }
            source->take_changes(changes);
            next.push_back({weak, box});
        }
        for (const auto& old : providers) {
            changes.push_back(old.box);
            groups.back().leaving.push_back(old.source);
        }
        if (!providers.empty()) {
            groups.emplace_back();
            collect();
        }
        providers.swap(next);
        for (const auto& box : changes) invalidate(box.lo, box.hi);
    }

    // The bricks made first for the coarsest level: around the camera, half a brick towards what it looks at.
    Box3 first_bricks(std::uint32_t l) const {
        const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick), nb = n() / b, side = std::min(nb, kFirstPart);
        const double brick = scene_clipmap_voxel_size(l) * b;
        const auto along = [&](std::size_t k, std::int32_t origin) {
            const std::int32_t first = clipmap_floor_div(origin, b), at = jage::core::saturate_cast<std::int32_t>(std::floor(camera[k] / brick + 0.5 * ahead[k] - 0.5 * side + 0.5));
            return std::clamp(at, first, first + nb - side) * b;
        };
        const ClipmapInt3 o = levels[l].origin, lo{along(0, o.x), along(1, o.y), along(2, o.z)};
        return {lo, {lo.x + side * b, lo.y + side * b, lo.z + side * b}};
    }
    // The first part: the voxels whose distances those bricks alone decide, nearest round the camera where that leaves a choice.
    Box3 first_part(std::uint32_t l) const {
        const std::int32_t side = clipmap_first_part_cells(c()) * 2, reach = static_cast<std::int32_t>(kClipmapDistanceReach);
        const double voxel = scene_clipmap_voxel_size(l);
        const auto along = [&](std::size_t k, std::int32_t origin, std::int32_t lo, std::int32_t hi) {
            const std::int32_t least = lo > origin ? lo + reach : lo, most = (hi < origin + n() ? hi - reach : hi) - side;
            const std::int32_t at = clipmap_floor_div(jage::core::saturate_cast<std::int32_t>(std::floor(camera[k] / voxel)) - side / 2 + 2, 4) * 4;  // whole pairs of cells
            return std::clamp(at, least, most);
        };
        const Level& lv = levels[l];
        const Box3& m = lv.made;
        const ClipmapInt3 lo{along(0, lv.origin.x, m.lo.x, m.hi.x), along(1, lv.origin.y, m.lo.y, m.hi.y), along(2, lv.origin.z, m.lo.z, m.hi.z)};
        return {lo, {lo.x + side, lo.y + side, lo.z + side}};
    }
    static Box3 cells_of(const Box3& voxels) noexcept { return {{voxels.lo.x / 2, voxels.lo.y / 2, voxels.lo.z / 2}, {voxels.hi.x / 2, voxels.hi.y / 2, voxels.hi.z / 2}}; }
    static Box3 less(const Box3& b, const ClipmapInt3& o) noexcept { return {{b.lo.x - o.x, b.lo.y - o.y, b.lo.z - o.z}, {b.hi.x - o.x, b.hi.y - o.y, b.hi.z - o.z}}; }
    static Box3 brick_voxels(const ClipmapInt3& brick) noexcept {
        const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
        return {{brick.x * b, brick.y * b, brick.z * b}, {(brick.x + 1) * b, (brick.y + 1) * b, (brick.z + 1) * b}};
    }
    // whether every brick of a box of whole bricks lies in the level's textures
    bool resident(std::uint32_t l, const Box3& voxels) const {
        const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
        for (std::int32_t z = voxels.lo.z; z < voxels.hi.z; z += b) for (std::int32_t y = voxels.lo.y; y < voxels.hi.y; y += b) for (std::int32_t x = voxels.lo.x; x < voxels.hi.x; x += b) {
            const auto it = bricks.find(BrickKey{l, {clipmap_floor_div(x, b), clipmap_floor_div(y, b), clipmap_floor_div(z, b)}});
            if (it == bricks.end() || !it->second.resident) return false;
        }
        return true;
    }
    static bool fresh(const BrickEntry& e) noexcept { return e.result_generation == e.generation && (e.ready || static_cast<bool>(e.result)); }

    static void brick_box(const BrickKey& key, double (&lo)[3], double (&hi)[3]) noexcept {
        const double side = kClipmapBrick * scene_clipmap_voxel_size(key.level);
        const std::int32_t at[3] = {key.b.x, key.b.y, key.b.z};
        for (int k = 0; k < 3; ++k) { lo[k] = at[k] * side; hi[k] = (at[k] + 1) * side; }
    }

    bool brick_has_static_sources(const BrickKey& key) {
        double blo[3], bhi[3];
        brick_box(key, blo, bhi);
        for (const auto& p : providers) if (p.intersects(blo, bhi)) return true;
        auto& cells = grid_scratch;
        grid_cells(blo, bhi, cells);
        const auto cell_hits = [&](const ClipmapInt3& g) {
            const auto it = grid.find(g);
            if (it == grid.end()) return false;
            for (const auto* entry : it->second) if (box_overlap(entry->second.src.lo, entry->second.src.hi, blo, bhi)) return true;
            return false;
        };
        for (const ClipmapInt3& g : cells) if (cell_hits(g)) return true;
        return cell_hits(ClipmapInt3{std::numeric_limits<std::int32_t>::min(), 0, 0});
    }

    // What a brick is voxelised from, and about how many triangles that meets: of each source the share of its box in the brick, and once all for its index.
    struct BrickSources {
        std::shared_ptr<std::vector<ClipmapSource>> of = std::make_shared<std::vector<ClipmapSource>>();
        std::vector<std::shared_ptr<const ClipmapProvider>> from;
        std::uint64_t triangles = 0;
    };
    BrickSources brick_sources(const BrickKey& key, std::set<const MeshGeometry*>& met) {
        double blo[3], bhi[3];
        brick_box(key, blo, bhi);
        auto& cells = grid_scratch;
        grid_cells(blo, bhi, cells);
        auto& hits = source_scratch;
        hits.clear();
        const auto gather = [&](const ClipmapInt3& g) {
            if (const auto it = grid.find(g); it != grid.end())
                for (const auto* entry : it->second) if (box_overlap(entry->second.src.lo, entry->second.src.hi, blo, bhi)) hits.push_back(entry);
        };
        for (const ClipmapInt3& g : cells) gather(g);
        gather({std::numeric_limits<std::int32_t>::min(), 0, 0});
        std::sort(hits.begin(), hits.end(), [](ListedSource a, ListedSource b) { return a->first < b->first; });
        hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
        BrickSources out;
        out.of->reserve(hits.size());
        for (const auto* entry : hits) {
            const ClipmapSource& s = entry->second.src;
            out.of->push_back(s);
            const std::uint64_t all = s.geometry ? s.geometry->indices.size() / 3 : 0;
            double share = 1;
            for (int a = 0; a < 3; ++a) if (const double size = s.hi[a] - s.lo[a]; size > 0) share *= std::clamp((std::min(s.hi[a], bhi[a]) - std::max(s.lo[a], blo[a])) / size, 0.0, 1.0);
            out.triangles += 1 + jage::core::saturate_cast<std::uint64_t>(share * static_cast<double>(all));
            if (s.geometry && met.insert(s.geometry.get()).second && !geometry_indexed(s.geometry.get())) out.triangles += all;
        }
        for (const auto& p : providers) {
            if (p.intersects(blo, bhi)) {
                if (auto owner = p.source.lock()) { out.from.push_back(std::move(owner)); out.triangles += kProviderTriangles; }
            }
        }
        return out;
    }

    // the brick's job, from nothing
    void submit(const BrickKey& key, BrickEntry& entry, BrickSources got) {
        entry.left_window = false;
        if (entry.result_generation != entry.generation) entry.resident = false;
        entry.repaint = false;
        entry.result_generation = entry.generation;
        entry.result_frame = frame;
        auto result = std::make_shared<BrickResult>();
        entry.result = result;
        entry.ready = false;
        entry.empty = false;
        ++jobs_in_flight;
        jobs::JobDesc jd;
        jd.name = "clipmap-voxelise";
        jd.subsystem = "renderer";
        jd.background = core::on_frame_thread();
        jd.top_level = jd.background;
        VoxelJobs& group = groups.back();
        if (jd.background) group.live->fetch_add(1, std::memory_order_relaxed);
        else jd.signal = &group.commands;
        jd.fn = [result, list = std::move(got.of), key, active = std::move(got.from), live = jd.background ? group.live : nullptr]() {
            std::vector<const ClipmapSource*> ptrs;
            ptrs.reserve(list->size());
            for (const ClipmapSource& s : *list) ptrs.push_back(&s);
            ClipmapBrick brick;
            clipmap_voxelise_brick(key.level, key.b, ptrs, brick, active);
            result->empty = brick.empty;
            if (!brick.empty) {
                for (std::size_t i = 0; i < brick.rows.size(); ++i) result->rows[i] = static_cast<std::uint16_t>(brick.rows[i]);
                std::size_t n = 0;
                for (const ClipmapCellAttr& a : brick.cells) if ((a.flags & 1u) != 0) ++n;
                // store surface cells sparsely below the byte break-even, otherwise keep the dense array
                if (n > 0 && n * (sizeof(std::uint16_t) + sizeof(ClipmapCellAttr)) < brick.cells.size() * sizeof(ClipmapCellAttr)) {
                    result->indices.reserve(n);
                    result->cells.reserve(n);
                    for (std::size_t i = 0; i < brick.cells.size(); ++i) {
                        if ((brick.cells[i].flags & 1u) == 0) continue;
                        result->indices.push_back(static_cast<std::uint16_t>(i));
                        result->cells.push_back(brick.cells[i]);
                    }
                } else if (n > 0) {
                    result->cells = std::move(brick.cells);
                }
            }
            result->ready.store(true, std::memory_order_release);
            if (live && live->fetch_sub(1, std::memory_order_release) == 1) live->notify_all();
        };
        if (jd.background && jobs::worker_count() <= 1) {
            static BackgroundReader reader;
            if (!reader.submit(std::move(jd.fn))) {
                group.live->fetch_sub(1, std::memory_order_relaxed);
                entry.result.reset();
                entry.ready = entry.resident;
                entry.repaint = entry.resident;
                --jobs_in_flight;
            }
        } else {
            jobs::run(std::move(jd));
        }
    }

    // A thread that runs no frames (a command, a fixed clock) takes what comes into the first part up in the same frame.
    [[nodiscard]] bool first_part_follows() const noexcept {
        const Level& top = levels[params.levels - 1];
        return top.part_in && !top.built && top.part_times < kFirstPartFollows && !core::on_frame_thread();
    }

    void put_empty_brick(const BrickKey& key) {
        const std::size_t at = upload.size();
        upload.resize(at + kBrickWords, 0u);
        std::uint32_t* w = upload.data() + at;
        const std::int32_t nb = n() / static_cast<std::int32_t>(kClipmapBrick);
        w[0] = key.level | 256u;
        w[1] = static_cast<std::uint32_t>(imod(key.b.x, nb)); w[2] = static_cast<std::uint32_t>(imod(key.b.y, nb)); w[3] = static_cast<std::uint32_t>(imod(key.b.z, nb));
        ++upload_count;
    }

    // the brick record csScatter reads, at the brick's toroidal position
    void put_brick(const BrickKey& key, const BrickResult& b) {
        const std::size_t at = upload.size();
        upload.resize(at + kBrickWords, 0u);
        std::uint32_t* w = upload.data() + at;
        const std::int32_t nb = n() / static_cast<std::int32_t>(kClipmapBrick);
        w[0] = key.level | (b.empty ? 256u : 0u);
        w[1] = static_cast<std::uint32_t>(imod(key.b.x, nb)); w[2] = static_cast<std::uint32_t>(imod(key.b.y, nb)); w[3] = static_cast<std::uint32_t>(imod(key.b.z, nb));
        if (!b.empty) {
            for (std::size_t i = 0; i < b.rows.size(); ++i) w[4 + i] = b.rows[i];
            if (!b.indices.empty()) {
                for (std::size_t k = 0; k < b.indices.size(); ++k) {
                    const ClipmapCellAttr& a = b.cells[k];
                    const std::size_t at_c = 260 + static_cast<std::size_t>(b.indices[k]) * 4;
                    w[at_c] = a.albedo; w[at_c + 1] = a.normal; w[at_c + 2] = a.emission; w[at_c + 3] = a.flags;
                }
            } else {
                for (std::size_t i = 0; i < b.cells.size(); ++i) {
                    const ClipmapCellAttr& a = b.cells[i];
                    const std::size_t at_c = 260 + i * 4;
                    w[at_c] = a.albedo; w[at_c + 1] = a.normal; w[at_c + 2] = a.emission; w[at_c + 3] = a.flags;
                }
            }
        }
        ++upload_count;
    }

    Box3 window_voxels(std::uint32_t l) const noexcept { const Level& lv = levels[l]; return {lv.origin, {lv.origin.x + n(), lv.origin.y + n(), lv.origin.z + n()}}; }
    Box3 window_cells(std::uint32_t l) const noexcept { const Level& lv = levels[l]; const ClipmapInt3 o{lv.origin.x / 2, lv.origin.y / 2, lv.origin.z / 2}; return {o, {o.x + c(), o.y + c(), o.z + c()}}; }

    void plan(SceneClipmapStats& st, GiBounce bounce) {
        upload.clear();
        upload_count = 0;
        d_distance.clear(); d_reach.clear(); d_trace.clear(); d_forget.clear(); last_trace_boxes.clear();
        cells_traced = 0;
        changed_bricks.clear();
        entered_bricks.clear();
        const std::int32_t nb = n() / static_cast<std::int32_t>(kClipmapBrick);
        std::uint32_t submitted = 0;
        const std::uint32_t top = params.levels - 1;
        bool placed = false, stepped = false;  // the coarsest level started over, or moved before it was built
        const auto place = [&](std::uint32_t l, const ClipmapInt3& origin) {
            levels[l] = Level{};
            levels[l].placed = true;
            levels[l].origin = origin;
            levels[l].traces.push_back({window_cells(l), true, window_cells(l)});
            if (l != top) return;
            placed = true;
            d_forget.push_back({l, less(window_cells(l), window_cells(l).lo)});
        };
        // windows: follow the camera one brick at a time once the next window's bricks are voxelised
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            Level& lv = levels[l];
            const ClipmapInt3 want = wanted_origin(l);
            if (!lv.placed) { place(l, want); continue; }
            if (want == lv.origin) continue;
            const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
            const ClipmapInt3 d{want.x - lv.origin.x, want.y - lv.origin.y, want.z - lv.origin.z};
            if (std::abs(d.x) > 2 * b || std::abs(d.y) > 2 * b || std::abs(d.z) > 2 * b) {
                // a jump: the level starts over and the coarser levels cover the camera until it is built
                place(l, want);
                for (auto& [k, e] : bricks) if (k.level == l) leave_window(e);
                ++st.recentred;
                continue;
            }
            // a level moves again only once its last move is distanced, reached and traced; until then the coarser level answers
            bool owed = !lv.distance.boxes.empty() || !lv.reach.boxes.empty();
            for (const TraceRegion& t : lv.traces) owed = owed || t.blocking;
            if (lv.built && owed) continue;
            // the first part moves with an unbuilt window at once, so it does not every frame, and it stays inside while the level comes in
            if (lv.part_in && (lv.built || frame - lv.part_frame < kFirstPartAgain)) continue;
            const ClipmapInt3 step{d.x > 0 ? b : d.x < 0 ? -b : 0, d.y > 0 ? b : d.y < 0 ? -b : 0, d.z > 0 ? b : d.z < 0 ? -b : 0};
            const ClipmapInt3 next{lv.origin.x + step.x, lv.origin.y + step.y, lv.origin.z + step.z};
            // every brick of the next window must be voxelised before it moves (no hole, no wait on the GPU)
            bool ready = true;
            const ClipmapInt3 nb0{clipmap_floor_div(next.x, b), clipmap_floor_div(next.y, b), clipmap_floor_div(next.z, b)};
            for (std::int32_t z = 0; z < nb && ready; ++z) for (std::int32_t y = 0; y < nb && ready; ++y) for (std::int32_t x = 0; x < nb && ready; ++x) {
                const auto it = bricks.find(BrickKey{l, {nb0.x + x, nb0.y + y, nb0.z + z}});
                const bool brick_ready = it != bricks.end() && (!lv.part_in || fresh(it->second)) &&
                                         (it->second.ready || it->second.resident || (it->second.result && it->second.result->ready.load(std::memory_order_acquire)));
                if (!brick_ready) ready = false;
            }
            if (!ready) continue;
            const Box3 old_cells = window_cells(l);
            // bricks that leave the window lose their slot
            for (std::int32_t z = 0; z < nb; ++z) for (std::int32_t y = 0; y < nb; ++y) for (std::int32_t x = 0; x < nb; ++x) {
                const ClipmapInt3 ob{clipmap_floor_div(lv.origin.x, b) + x, clipmap_floor_div(lv.origin.y, b) + y, clipmap_floor_div(lv.origin.z, b) + z};
                if (ob.x < nb0.x || ob.x >= nb0.x + nb || ob.y < nb0.y || ob.y >= nb0.y + nb || ob.z < nb0.z || ob.z >= nb0.z + nb)
                    if (const auto it = bricks.find(BrickKey{l, ob}); it != bricks.end()) leave_window(it->second);
            }
            lv.origin = next;
            ++st.recentred;
            owe_refresh(l);
            // the trailing edge lost its neighbours beyond the window: its distances and reach count them no more
            for (int axis = 0; axis < 3; ++axis) {
                const std::int32_t sv = axis == 0 ? step.x : axis == 1 ? step.y : step.z;
                if (sv == 0) continue;
                Box3 band = window_voxels(l), cband = window_cells(l);
                std::int32_t* blo = axis == 0 ? &band.lo.x : axis == 1 ? &band.lo.y : &band.lo.z;
                std::int32_t* bhi = axis == 0 ? &band.hi.x : axis == 1 ? &band.hi.y : &band.hi.z;
                std::int32_t* clo = axis == 0 ? &cband.lo.x : axis == 1 ? &cband.lo.y : &cband.lo.z;
                std::int32_t* chi = axis == 0 ? &cband.hi.x : axis == 1 ? &cband.hi.y : &cband.hi.z;
                const std::int32_t reach = static_cast<std::int32_t>(kClipmapDistanceReach);
                if (sv > 0) { *bhi = *blo + reach; *chi = *clo + 3; } else { *blo = *bhi - reach; *clo = *chi - 3; }
                lv.distance.add(band);
                lv.reach.add(cband);
            }
            const Box3 cells = window_cells(l);
            // the entering slab traces before the lookup uses it; the cells beside it trace again as rays now see more
            for (int axis = 0; axis < 3; ++axis) {
                const std::int32_t s = axis == 0 ? step.x : axis == 1 ? step.y : step.z;
                if (s == 0) continue;
                Box3 slab = cells;
                const std::int32_t cb = static_cast<std::int32_t>(kClipmapCellsPerBrick);
                std::int32_t* lo = axis == 0 ? &slab.lo.x : axis == 1 ? &slab.lo.y : &slab.lo.z;
                std::int32_t* hi = axis == 0 ? &slab.hi.x : axis == 1 ? &slab.hi.y : &slab.hi.z;
                if (s > 0) *lo = *hi - cb; else *hi = *lo + cb;
                queue_trace(lv, {slab, true});
                if (l == top && !lv.built) { stepped = true; lv.derived = false; d_forget.push_back({l, less(slab, cells.lo)}); }
                queue_trace(lv, {slab.grown(cb).clipped(old_cells.clipped(cells)), false});
            }
        }
        if (placed || stepped) { levels[top].made = first_bricks(top); levels[top].part = first_part(top); }
        // bricks: the windows plus a ring one brick wide are voxelised ahead of the camera; results upload within the budget
        const auto of_first_part = [&](const BrickKey& key) { return key.level == top && !levels[top].built && !brick_voxels(key.b).clipped(levels[top].made).empty(); };
        if (offsets.empty()) {
            for (std::int32_t z = -1; z <= nb; ++z) for (std::int32_t y = -1; y <= nb; ++y) for (std::int32_t x = -1; x <= nb; ++x)
                offsets.push_back({x, y, z});
            const auto distance = [mid = nb / 2](ClipmapInt3 p) { return std::abs(p.x - mid) + std::abs(p.y - mid) + std::abs(p.z - mid); };
            std::sort(offsets.begin(), offsets.end(), [&](ClipmapInt3 a, ClipmapInt3 b) {
                return distance(a) != distance(b) ? distance(a) < distance(b) : a < b;
            });
            wants.reserve(params.levels * offsets.size());
        }
        // The map keeps each node's address until it leaves the wanted list.
        const bool rebuild = wants.empty();
        if (rebuild) wants.resize(params.levels * offsets.size());
        for (std::uint32_t l = params.levels; l-- > 0;) {
            const auto& o = levels[l].origin;
            const bool first = l == top && !levels[l].built;
            if (!rebuild && cached_origins[l] == o && (l != top || (first == first_priority && !stepped && !placed))) continue;
            cached_origins[l] = o;
            if (l == top) first_priority = first;
            const auto b = static_cast<std::int32_t>(kClipmapBrick);
            const ClipmapInt3 origin{clipmap_floor_div(o.x, b), clipmap_floor_div(o.y, b), clipmap_floor_div(o.z, b)};
            std::size_t at = (top - l) * offsets.size();
            const auto append = [&](bool priority) {
                for (const ClipmapInt3& d : offsets) {
                    const BrickKey key{l, {origin.x + d.x, origin.y + d.y, origin.z + d.z}};
                    if (of_first_part(key) == priority) wants[at++] = {key, &bricks[key]};
                }
            };
            if (first) append(true);
            append(false);
        }
        std::uint32_t pending = 0;
        std::array<Box3, kClipmapMaxLevels> level_win{}, level_next_win{}, level_want_win{};
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            level_win[l] = window_voxels(l);
            const ClipmapInt3 want = wanted_origin(l);
            level_want_win[l] = {want, {want.x + n(), want.y + n(), want.z + n()}};
            const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
            const ClipmapInt3 d{want.x - levels[l].origin.x, want.y - levels[l].origin.y, want.z - levels[l].origin.z};
            const ClipmapInt3 step{d.x > 0 ? b : d.x < 0 ? -b : 0, d.y > 0 ? b : d.y < 0 ? -b : 0, d.z > 0 ? b : d.z < 0 ? -b : 0};
            const ClipmapInt3 nxt{levels[l].origin.x + step.x, levels[l].origin.y + step.y, levels[l].origin.z + step.z};
            level_next_win[l] = {nxt, {nxt.x + n(), nxt.y + n(), nxt.z + n()}};
        }
        std::uint64_t triangles = 0;
        std::set<const MeshGeometry*> met;
        // A cut can submit the first part as one batch. Only a command waits for it.
        bool at_once = placed || first_part_follows();
        if (at_once) {
            std::vector<std::pair<BrickKey, BrickSources>> first;
            for (const Want& w : wants) {
                const BrickKey& key = w.key;
                if (!at_once || !of_first_part(key)) break;
                if (fresh(*w.entry)) continue;
                if (w.entry->result && !w.entry->result->ready.load(std::memory_order_acquire)) { at_once = false; break; }
                BrickSources got = brick_sources(key, met);
                triangles += got.triangles;
                at_once = catch_up || triangles <= kClipmapTrianglesPerFrame;
                if (got.triangles != 0) first.emplace_back(key, std::move(got));
                if (jobs_in_flight + first.size() > kMaxJobsInFlight) at_once = false;
            }
            if (at_once) {
                for (auto& [key, got] : first) submit(key, bricks[key], std::move(got));
                submitted += static_cast<std::uint32_t>(first.size());
                st.bricks_voxelised += static_cast<std::uint32_t>(first.size());
                if (core::on_frame_thread()) levels[top].part_batch = true;
                else groups.back().finish();
            } else {
                triangles = 0;
                met.clear();
            }
        }
        if (levels[top].part_batch) {
            at_once = true;
            for (const Want& w : wants) {
                if (!of_first_part(w.key)) break;
                const auto& e = *w.entry;
                if (!e.resident && e.result && !e.result->ready.load(std::memory_order_acquire)) { at_once = false; break; }
            }
            if (at_once || stepped) levels[top].part_batch = false;
        }
        builds.clear();
        remakes.clear();
        arrivals.clear();
        colour_uploads.clear();
        std::size_t waiting = 0;
        const auto oldest = [this](const Want* a, const Want* b) {
            const auto x = frame - a->entry->result_frame, y = frame - b->entry->result_frame;
            return x != y ? x > y : a->key < b->key;
        };
        for (const Want& w : wants) {
            const BrickKey& key = w.key;
            BrickEntry& e = *w.entry;
            e.touched = frame;
            const Box3& win = level_win[key.level];
            const Box3 vox = brick_voxels(key.b);
            const bool in_win = !vox.clipped(win).empty();
            const bool needed_by_window = in_win || !vox.clipped(level_next_win[key.level]).empty() || !vox.clipped(level_want_win[key.level]).empty();
            if (e.left_window && !needed_by_window) continue;
            if (!fresh(e)) {
                if (e.result && !e.result->ready.load(std::memory_order_acquire)) { ++pending; continue; }  // the old job finishes first
                e.result.reset();
                e.ready = false;
                e.empty = false;
                e.left_window = false;
                e.resident = false;
                e.repaint = false;
                if (!brick_has_static_sources(key)) {
                    e.result_generation = e.generation;
                    e.result_frame = frame;
                    e.ready = true;
                    e.empty = true;
                    ++st.bricks_voxelised;
                } else {
                    builds.push_back(&w);
                    continue;
                }
            }
            if (e.result) {
                if (!e.result->ready.load(std::memory_order_acquire)) {
                    if (e.resident) ++waiting;
                    ++pending;
                    continue;
                }
                if (e.result->empty) {
                    e.repaint = false;
                    e.ready = true;
                    e.empty = true;
                    e.result.reset();
                }
            }
            if (!in_win) continue;
            if (!e.resident) {
                if (arrivals.size() < params.bricks_per_frame || ((at_once || stepped) && of_first_part(key))) arrivals.push_back(&w);
                else ++pending;
            } else if (e.result) colour_uploads.push_back(&w);
            else if (e.repaint) remakes.push_back(&w);
        }
        // Keep half the upload slots for arrivals under a stream of colour changes.
        std::sort(colour_uploads.begin(), colour_uploads.end(), oldest);
        const std::size_t reserved = std::min<std::size_t>(colour_uploads.size(), params.bricks_per_frame / 2);
        waiting += colour_uploads.size();
        const auto upload_one = [&](const Want* work) {
            const BrickKey& key = work->key;
            BrickEntry& e = *work->entry;
            const bool of_part = of_first_part(key);
            const bool immediate = !e.resident && of_part && (at_once || stepped);
            if (upload_count >= params.bricks_per_frame && !immediate) { ++pending; return; }
            if (e.empty) {
                put_empty_brick(key);
                e.surface_cells = 0;
                e.albedo_sum = 0;
                e.surface = false;
            } else {
                if (!e.result) { e.ready = false; ++pending; return; }
                put_brick(key, *e.result);
                e.surface_cells = 0;
                e.albedo_sum = 0;
                for (const ClipmapCellAttr& a : e.result->cells) {
                    if ((a.flags & 1u) == 0) continue;
                    ++e.surface_cells;
                    e.albedo_sum += (a.albedo & 255u) + ((a.albedo >> 8) & 255u) + ((a.albedo >> 16) & 255u);
                }
                e.surface = !e.result->empty && std::any_of(e.result->rows.begin(), e.result->rows.end(), [](std::uint16_t row) { return row != 0xFFFFu; });
                e.ready = true;
                e.empty = false;
                e.result.reset();
            }
            ++st.bricks_uploaded;
            if (e.repaint) remakes.push_back(work);
            if (e.resident) {
                --waiting;
                changed_bricks.push_back(key);
                return;  // the occupancy and face directions that the sky trace reads did not change
            }
            e.resident = true;
            e.lit = false;
            if (e.shown && !e.rested) changed_bricks.push_back(key);
            if (!e.shown && levels[key.level].built) entered_bricks.push_back(key);
            e.shown = true;
            e.changed = false;
            e.rested = false;
            const Box3 vox = brick_voxels(key.b);
            const Box3& win = level_win[key.level];
            owe_refresh(key.level);
            Level& lv = levels[key.level];
            if (of_part && !stepped) lv.part_stale = true;
            lv.distance.add(vox.grown(static_cast<std::int32_t>(kClipmapDistanceReach)).clipped(win));
            const Box3 cells{{vox.lo.x / 2, vox.lo.y / 2, vox.lo.z / 2}, {vox.hi.x / 2, vox.hi.y / 2, vox.hi.z / 2}};
            lv.reach.add(cells.grown(3).clipped(window_cells(key.level)));
            // a brick voxelised anew while its level is unbuilt holds the level back until its cells are traced again
            queue_trace(lv, {cells.grown(static_cast<std::int32_t>(kClipmapCellsPerBrick)).clipped(window_cells(key.level)), !lv.built});
        };
        for (std::size_t i = 0; i < reserved; ++i) upload_one(colour_uploads[i]);
        for (const Want* work : arrivals) upload_one(work);
        for (std::size_t i = reserved; i < colour_uploads.size(); ++i) upload_one(colour_uploads[i]);

        pending += static_cast<std::uint32_t>(builds.size() + remakes.size());
        // Keep at most one frame of colour uploads in flight.
        const std::size_t slots = waiting < params.bricks_per_frame ? params.bricks_per_frame - waiting : 0;
        const std::size_t turns = std::min(slots, remakes.size());
        std::partial_sort(remakes.begin(), remakes.begin() + static_cast<std::ptrdiff_t>(turns), remakes.end(), oldest);
        // Balance triangle charges. Alternate the first turn when a single brick can spend the whole frame.
        std::size_t made = 0, remade = 0;
        std::uint64_t new_cost = 0, remake_cost = 0;
        const bool start_remake = remake_first;
        while ((made < builds.size() || remade < turns) && submitted < kMaxJobsPerFrame &&
               jobs_in_flight < kMaxJobsInFlight && (catch_up || triangles < kClipmapTrianglesPerFrame)) {
            if (made == 0 && remade == 0 && !builds.empty() && turns > 0) remake_first = !remake_first;
            const bool remake = made == builds.size() || (remade < turns && (remake_cost < new_cost || (remake_cost == new_cost && start_remake)));
            const Want* work = remake ? remakes[remade++] : builds[made++];
            BrickSources got = brick_sources(work->key, met);
            (remake ? remake_cost : new_cost) += got.triangles;
            triangles += got.triangles;
            submit(work->key, *work->entry, std::move(got));
            ++submitted;
            ++st.bricks_voxelised;
        }
        st.triangles = triangles;
        // Read a worker's vectors only after publication. Commands count them from the next frame.
        std::uint64_t cpu = 0;
        for (auto it = bricks.begin(); it != bricks.end();) {
            BrickEntry& e = it->second;
            // Invalidation covers only the window and its ring. A job outside them owns its result alone.
            if (e.touched != frame) { it = bricks.erase(it); continue; }
            const bool done = !e.result || e.result->ready.load(std::memory_order_acquire);
            const bool this_frame = e.result && e.result_frame == frame;
            cpu += sizeof(BrickEntry);
            if (e.result) cpu += sizeof(BrickResult) + (!done || this_frame ? 0 : e.result->indices.size() * sizeof(std::uint16_t) + e.result->cells.size() * sizeof(ClipmapCellAttr));
            ++it;
        }
        st.cpu_bytes = cpu + wants.capacity() * sizeof(Want) + offsets.capacity() * sizeof(ClipmapInt3) + candidates.capacity() * sizeof(Candidate)
                       + (builds.capacity() + remakes.capacity() + arrivals.capacity() + colour_uploads.capacity()) * sizeof(const Want*)
                       + grid_scratch.capacity() * sizeof(ClipmapInt3) + source_scratch.capacity() * sizeof(ListedSource);
        st.bricks_pending = pending;
        st.bricks_cached = static_cast<std::uint32_t>(bricks.size());
        // distance and reach within the frame's budgets, a level's reach after its distances; only a load or teleport raises them
        const bool loading = !levels[params.levels - 1].built;
        if (upload_count == 0 && pending == 0 && !loading && upload.capacity() > 0) std::vector<std::uint32_t>().swap(upload);
        const std::int64_t boost = catch_up ? 8 : loading ? 4 : 1;
        std::int64_t distance_budget = static_cast<std::int64_t>(params.distance_per_frame) * boost, reach_budget = static_cast<std::int64_t>(params.reach_per_frame) * boost;
        std::array<bool, kClipmapMaxLevels> settling{};
        const std::int64_t part_cells = first_part_work(placed, stepped, st);
        distance_budget -= part_cells * 8;
        reach_budget -= part_cells;
        const auto take = [](Regions& regions, const Box3& win, std::int64_t& budget, std::int32_t align, std::vector<Box3>& out) {
            for (std::size_t i = 0; i < regions.boxes.size() && budget > 0;) {
                Box3 v = regions.boxes[i];
                if (align > 1) {
                    v.lo.x = win.lo.x + clipmap_floor_div(v.lo.x - win.lo.x, align) * align;
                    v.hi.x = win.lo.x + clipmap_floor_div(v.hi.x - win.lo.x + align - 1, align) * align;
                }
                v = v.clipped(win);
                if (v.empty()) { regions.boxes.erase(regions.boxes.begin() + static_cast<std::ptrdiff_t>(i)); continue; }
                std::vector<Box3> rest;
                const Box3 part = split_off(v, budget, rest);
                out.push_back(part);
                budget -= part.volume();
                regions.boxes.erase(regions.boxes.begin() + static_cast<std::ptrdiff_t>(i));
                regions.boxes.insert(regions.boxes.begin() + static_cast<std::ptrdiff_t>(i), rest.begin(), rest.end());
                i += rest.size();
            }
        };
        // coarse levels first: they answer where a finer level falls behind
        for (std::uint32_t l = params.levels; l-- > 0;) {
            Level& lv = levels[l];
            std::vector<Box3> parts;
            const bool had_distances = !lv.distance.boxes.empty();
            take(lv.distance, window_voxels(l), distance_budget, 8, parts);
            // traces of this and finer levels that ran on the half-derived field run again
            if (had_distances && lv.distance.boxes.empty()) owe_refresh(l);
            for (const Box3& v : parts) {
                d_distance.push_back({l, {{v.lo.x - lv.origin.x, v.lo.y - lv.origin.y, v.lo.z - lv.origin.z}, {v.hi.x - lv.origin.x, v.hi.y - lv.origin.y, v.hi.z - lv.origin.z}}});
                st.voxels_distanced += static_cast<std::uint32_t>(v.volume());
            }
            const ClipmapInt3 co{lv.origin.x / 2, lv.origin.y / 2, lv.origin.z / 2};
            parts.clear();
            if (lv.distance.boxes.empty() && !lv.derived) lv.derived = l != top || resident(l, window_voxels(l));
            if (lv.distance.boxes.empty() && lv.derived) take(lv.reach, window_cells(l), reach_budget, 1, parts);
            for (const Box3& r : parts) {
                d_reach.push_back({l, {{r.lo.x - co.x, r.lo.y - co.y, r.lo.z - co.z}, {r.hi.x - co.x, r.hi.y - co.y, r.hi.z - co.z}}});
                st.cells_reached += static_cast<std::uint32_t>(r.volume());
            }
            settling[l] = !lv.distance.boxes.empty() || !lv.reach.boxes.empty();
        }
        // traces: after the boxes' share, blocking regions of coarse levels first, then the rest of fine levels first, within the cell budget; a level whose bricks are not all
        // resident traces nothing yet (its rays would see holes)
        std::array<bool, kClipmapMaxLevels> complete{};
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            const Level& lv = levels[l];
            const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
            const ClipmapInt3 b0{clipmap_floor_div(lv.origin.x, b), clipmap_floor_div(lv.origin.y, b), clipmap_floor_div(lv.origin.z, b)};
            bool all = true;
            for (std::int32_t z = 0; z < nb && all; ++z) for (std::int32_t y = 0; y < nb && all; ++y) for (std::int32_t x = 0; x < nb && all; ++x) {
                const auto it = bricks.find(BrickKey{l, {b0.x + x, b0.y + y, b0.z + z}});
                if (it == bricks.end() || !it->second.resident) all = false;
            }
            complete[l] = all && !settling[l];
        }
        // the first part's rounds and the level's never write a cell in one pass
        if (part_cells > 0) complete[top] = false;
        // a level being built waits for every coarser level, so its first trace already sees what its rays leave into
        for (std::uint32_t l = params.levels - 1; l-- > 0;) if (!levels[l].built && !complete[l + 1]) complete[l] = false;
        // while the coarsest level was never whole (the first frames, a teleport) every budget is four times as large: a load-time cost
        const std::int64_t total_budget = static_cast<std::int64_t>(params.cells_per_frame) * boost;
        std::int64_t budget = std::max<std::int64_t>(total_budget - part_cells * kFirstPartRounds / std::max<std::uint32_t>(params.rounds, 1), 0);
        // Retrace the old and new shadows, including a change of bounce with the boxes still.
        const bool cast_before = cell_boxes == CellBoxes::Solid;
        const bool cast_now = bounce == GiBounce::Off;
        cell_boxes = cast_now ? CellBoxes::Solid : CellBoxes::None;
        if (!cast_now && std::any_of(boxes.begin(), boxes.end(), [](const DynamicBox& b) { return b.emission[3] > 0; })) cell_boxes = CellBoxes::Emitters;
        const bool boxes_moved = boxes.size() != last_boxes.size() || (!boxes.empty() && std::memcmp(boxes.data(), last_boxes.data(), boxes.size() * sizeof(DynamicBox)) != 0);
        if (cast_now != cast_before && (!boxes.empty() || !last_boxes.empty())) light_forced = true;
        const auto shading = std::span(boxes).first(cast_now ? sky_boxes : 0u);
        const auto previous = std::span(last_boxes).first(cast_before ? last_sky_boxes : 0u);
        const auto retrace = [&](const DynamicBox& db) {
            for (std::uint32_t l = 0; l < params.levels; ++l) {
                const double cell = scene_clipmap_voxel_size(l) * 2;
                const double reach = static_cast<double>(db.centre[3]) * 3.0 + cell;
                Box3 cells;
                for (int k = 0; k < 3; ++k) {
                    const double lo = (db.world_lo[k] - reach) / cell, hi = (db.world_hi[k] + reach) / cell;
                    (k == 0 ? cells.lo.x : k == 1 ? cells.lo.y : cells.lo.z) = jage::core::saturate_cast<std::int32_t>(std::floor(lo));
                    (k == 0 ? cells.hi.x : k == 1 ? cells.hi.y : cells.hi.z) = jage::core::saturate_cast<std::int32_t>(std::floor(hi)) + 1;
                }
                cells = cells.clipped(window_cells(l));
                if (cells.empty()) continue;
                // unbuilt or incomplete levels queue behind blocking traces; built levels coalesce into the next wave
                if (!complete[l] || !levels[l].built) queue_trace(levels[l], {cells, false});
                else levels[l].pending_boxes.add(cells);
            }
        };
        if (shading.size() != previous.size() || (boxes_moved && !shading.empty() && std::memcmp(shading.data(), previous.data(), shading.size_bytes()) != 0)) {
            for (const DynamicBox& db : shading) retrace(db);
            for (const DynamicBox& db : previous) retrace(db);
            owe_refresh(params.levels - 1);
        }
        // the boxes that moved: where each is and where it was; one that arrived a frame ago and stayed has come to rest
        const auto among = [](const std::vector<DynamicBox>& list, const DynamicBox& b) {
            return std::any_of(list.begin(), list.end(), [&](const DynamicBox& o) { return std::memcmp(&o, &b, sizeof(DynamicBox)) == 0; });
        };
        std::vector<DynamicBox> moved = departed, rested, arriving;
        for (const DynamicBox& db : boxes) if (!among(last_boxes, db)) { moved.push_back(db); arriving.push_back(db); }
        for (const DynamicBox& db : last_boxes) if (!among(boxes, db) && !among(settled, db)) moved.push_back(db);
        for (const DynamicBox& db : arrived) if (among(boxes, db) && !among(arriving, db)) rested.push_back(db);
        arrived = std::move(arriving);
        last_boxes = boxes;
        last_sky_boxes = sky_boxes;
        const auto has_active_nonblocking = [&]() {
            for (std::uint32_t l = 0; l < params.levels; ++l) {
                if (!complete[l] || !levels[l].built) continue;
                for (const TraceRegion& t : levels[l].traces)
                    if (!t.blocking) return true;
            }
            return false;
        };
        bool any_pending_boxes = false;
        for (std::uint32_t l = 0; l < params.levels; ++l)
            if (complete[l] && levels[l].built && !levels[l].pending_boxes.boxes.empty()) any_pending_boxes = true;
        // promote the coalesced wave once the active non-blocking wave has finished draining across built complete levels
        if (any_pending_boxes && !has_active_nonblocking()) {
            for (std::uint32_t l = 0; l < params.levels; ++l) {
                Level& lv = levels[l];
                if (!complete[l] || !lv.built) continue;
                const Box3 win = window_cells(l);
                for (const Box3& b : lv.pending_boxes.boxes) queue_trace(lv, {b.clipped(win), false});
                lv.pending_boxes.boxes.clear();
            }
            box_wave_active = has_active_nonblocking();
        }
        const std::int32_t cc = c();
        const std::int32_t full_refresh = cc * cc;
        const auto has_blocking = [](const Level& lv) {
            return std::any_of(lv.traces.begin(), lv.traces.end(), [](const TraceRegion& t) { return t.blocking; });
        };
        bool blocking_owed = false;
        for (std::uint32_t l = 0; l < params.levels; ++l)
            if (complete[l] && has_blocking(levels[l])) blocking_owed = true;
        const auto drain_traces = [&](bool blocking, std::int64_t max_cells) {
            std::int64_t lim = std::min(budget, max_cells);
            for (std::uint32_t i_level = 0; i_level < params.levels && lim > 0; ++i_level) {
                const std::uint32_t l = blocking ? params.levels - 1 - i_level : i_level;
                Level& lv = levels[l];
                if (!complete[l] || (!blocking && !lv.built)) continue;
                const Box3 win = window_cells(l);
                const ClipmapInt3 co{lv.origin.x / 2, lv.origin.y / 2, lv.origin.z / 2};
                for (std::size_t i = 0; i < lv.traces.size() && lim > 0;) {
                    TraceRegion& t = lv.traces[i];
                    if (t.blocking != blocking) { ++i; continue; }
                    const Box3 box = t.cells.clipped(win);
                    if (box.empty()) { lv.traces.erase(lv.traces.begin() + static_cast<std::ptrdiff_t>(i)); continue; }
                    std::vector<Box3> rest;
                    const Box3 part = split_off(box, lim, rest);
                    d_trace.push_back({l, {{part.lo.x - co.x, part.lo.y - co.y, part.lo.z - co.z}, {part.hi.x - co.x, part.hi.y - co.y, part.hi.z - co.z}}});
                    last_trace_boxes.push_back({l, part.lo, part.hi, false});
                    const std::int64_t vol = part.volume();
                    lim -= vol;
                    budget -= vol;
                    cells_traced += static_cast<std::uint32_t>(vol);
                    const TraceRegion was = t;
                    lv.traces.erase(lv.traces.begin() + static_cast<std::ptrdiff_t>(i));
                    const std::size_t at = i;
                    for (const Box3& r : rest) lv.traces.insert(lv.traces.begin() + static_cast<std::ptrdiff_t>(i++), TraceRegion{r, was.blocking, was.face});
                    i = at;
                }
            }
        };
        const std::int64_t refresh_cells = catch_up ? total_budget : static_cast<std::int64_t>(cc) * cc * cc / std::max<std::uint32_t>(params.refresh_frames, 1);
        const std::int32_t per_level_rows = static_cast<std::int32_t>(std::max<std::int64_t>(1, refresh_cells / cc));
        std::array<std::int32_t, kClipmapMaxLevels> refresh_taken{};
        const auto run_refresh = [&](std::int64_t max_cells, bool round_robin) {
            std::int64_t lim = std::min(budget, max_cells);
            for (std::uint32_t step = 0; step < params.levels && lim >= cc; ++step) {
                const std::uint32_t l = round_robin ? (next_refresh_level + step) % params.levels : step;
                Level& lv = levels[l];
                if (!complete[l] || !lv.built || has_blocking(lv) || lv.refresh_left <= 0) continue;
                const std::int32_t room = per_level_rows - refresh_taken[l];
                if (room <= 0) continue;
                const std::int32_t cap = static_cast<std::int32_t>(std::min<std::int64_t>(room, lim / cc));
                std::int32_t rows = std::min(cap, lv.refresh_left);
                if (rows <= 0) continue;
                refresh_taken[l] += rows;
                while (rows > 0) {
                    const std::int32_t y = lv.refresh_row % cc, z = lv.refresh_row / cc, k = std::min(rows, cc - y);
                    d_trace.push_back({l, {{0, y, z}, {cc, y + k, z + 1}}});
                    const ClipmapInt3 rco{lv.origin.x / 2, lv.origin.y / 2, lv.origin.z / 2};
                    last_trace_boxes.push_back({l, {rco.x, rco.y + y, rco.z + z}, {rco.x + cc, rco.y + y + k, rco.z + z + 1}, true});
                    const std::int64_t vol = static_cast<std::int64_t>(k) * cc;
                    lim -= vol;
                    budget -= vol;
                    cells_traced += static_cast<std::uint32_t>(vol);
                    lv.refresh_left -= k;
                    rows -= k;
                    lv.refresh_row = (lv.refresh_row + k) % full_refresh;
                    lv.refresh_walked += k;
                    while (lv.refresh_walked >= full_refresh) {
                        lv.refresh_walked -= full_refresh;
                        ++lv.refresh_turns;
                    }
                }
            }
        };
        if (blocking_owed) {
            // blocking traces keep at least half the frame's cells so a build or step finishes within twice its still frames
            drain_traces(true, has_active_nonblocking() ? total_budget - total_budget / 2 : total_budget);
            drain_traces(false, budget);
            if (budget > 0) drain_traces(true, budget);
            if (budget >= cc) run_refresh(budget, false);
        } else {
            // refresh keeps up to half the frame's cells round-robin across levels; the active box wave takes the rest
            run_refresh(total_budget / 2, true);
            if (params.levels > 0) next_refresh_level = (next_refresh_level + 1) % params.levels;
            drain_traces(false, budget);
            if (budget >= cc) run_refresh(budget, false);
        }
        if (box_wave_active && !has_active_nonblocking()) {
            box_wave_active = false;
            ++box_waves;
        }
        bool owed = false;
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            const Level& lv = levels[l];
            if (!complete[l] || !lv.traces.empty() || !lv.pending_boxes.boxes.empty() || lv.refresh_left > 0) owed = true;
        }
        // valid boxes: the window, less every face slab that still waits for its trace; empty until the level was built
        // (only a whole-window face or a full side slab narrows the box)
        std::uint32_t tasks = 0, fading = 0;
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            Level& lv = levels[l];
            tasks += static_cast<std::uint32_t>(lv.traces.size() + lv.pending_boxes.boxes.size() + lv.distance.boxes.size() + lv.reach.boxes.size());
            const Box3 win = window_cells(l);
            bool blocked_all = !complete[l] && !lv.built;
            Box3 v = win;
            for (const TraceRegion& t : lv.traces) {
                if (!t.blocking) continue;
                const Box3 b = t.face.clipped(win);
                if (b.empty()) continue;
                if (b.volume() >= win.volume()) { blocked_all = true; break; }
                if (b.lo.x == win.lo.x && b.hi.x < win.hi.x && b.hi.y - b.lo.y == win.hi.y - win.lo.y && b.hi.z - b.lo.z == win.hi.z - win.lo.z) v.lo.x = std::max(v.lo.x, b.hi.x);
                else if (b.hi.x == win.hi.x && b.lo.x > win.lo.x && b.hi.y - b.lo.y == win.hi.y - win.lo.y && b.hi.z - b.lo.z == win.hi.z - win.lo.z) v.hi.x = std::min(v.hi.x, b.lo.x);
                else if (b.lo.y == win.lo.y && b.hi.y < win.hi.y && b.hi.x - b.lo.x == win.hi.x - win.lo.x && b.hi.z - b.lo.z == win.hi.z - win.lo.z) v.lo.y = std::max(v.lo.y, b.hi.y);
                else if (b.hi.y == win.hi.y && b.lo.y > win.lo.y && b.hi.x - b.lo.x == win.hi.x - win.lo.x && b.hi.z - b.lo.z == win.hi.z - win.lo.z) v.hi.y = std::min(v.hi.y, b.lo.y);
                else if (b.lo.z == win.lo.z && b.hi.z < win.hi.z && b.hi.x - b.lo.x == win.hi.x - win.lo.x && b.hi.y - b.lo.y == win.hi.y - win.lo.y) v.lo.z = std::max(v.lo.z, b.hi.z);
                else if (b.hi.z == win.hi.z && b.lo.z > win.lo.z && b.hi.x - b.lo.x == win.hi.x - win.lo.x && b.hi.y - b.lo.y == win.hi.y - win.lo.y) v.hi.z = std::min(v.hi.z, b.lo.z);
            }
            // an unbuilt level that stepped has faces the side tests above do not read: it waits for every blocking trace
            const bool blocking_left = std::any_of(lv.traces.begin(), lv.traces.end(), [](const TraceRegion& t) { return t.blocking; });
            if (complete[l] && !blocked_all && (lv.built || !blocking_left)) lv.built = true;
            if (blocked_all || !lv.built) v = Box3{};
            const Box3 traced = less(!lv.built && lv.part_in ? cells_of(lv.part) : v, win.lo);
            valid[l] = traced.empty() ? std::array<std::int32_t, 6>{0, 0, 0, 0, 0, 0} : std::array<std::int32_t, 6>{traced.lo.x, traced.lo.y, traced.lo.z, traced.hi.x, traced.hi.y, traced.hi.z};
            if (lv.part_in && lv.part_steps < kClipmapFadeFrames && ++lv.part_steps < kClipmapFadeFrames) st.fades = true;
            // the lookup reads the valid box within a fixed reach of the camera, so its edge and blend band move with the camera and
            // never jump when the window moves; a slab that turns valid slides in at half a cell a frame plus twice the camera's travel
            std::array<double, 6>& sh = shown[l];
            const double cell = scene_clipmap_voxel_size(l) * 2;
            const double reach = static_cast<double>(n() / 2 - static_cast<std::int32_t>(kClipmapBrick) / 2) / 2.0;
            const double travel = std::max({std::fabs(camera[0] - last_camera[0]), std::fabs(camera[1] - last_camera[1]), std::fabs(camera[2] - last_camera[2])}) / cell;
            const double step = 0.5 + 2.0 * travel;
            std::array<double, 6> target{};
            bool any = !v.empty();
            for (std::size_t k = 0; k < 3 && any; ++k) {
                const double at = camera[k] / cell;
                target[k] = std::max(static_cast<double>(k == 0 ? v.lo.x : k == 1 ? v.lo.y : v.lo.z), at - reach);
                target[k + 3] = std::min(static_cast<double>(k == 0 ? v.hi.x : k == 1 ? v.hi.y : v.hi.z), at + reach);
                any = target[k + 3] > target[k];
            }
            if (!any) { sh = {}; shown_on[l] = false; fade[l] = 0; continue; }
            for (std::size_t k = 0; k < 3; ++k) {
                const double lo = target[k], hi = target[k + 3];
                double& a = sh[k];
                double& b = sh[k + 3];
                if (!shown_on[l] || a >= hi || b <= lo) { a = lo; b = hi; continue; }
                a = a > lo ? std::max(lo, a - step) : lo;
                b = b < hi ? std::min(hi, b + step) : hi;
                if (a != lo || b != hi) ++fading;
            }
            shown_on[l] = true;
            if (fade[l] < kClipmapFadeFrames && ++fade[l] < kClipmapFadeFrames) st.fades = true;
            if (fade[l] == kClipmapFadeFrames) lv.part_in = false;
        }
        st.comes = st.fades || fade[params.levels - 1] < kClipmapFadeFrames;
        // the light walk: every frame something is owed lights the tier's bricks, direct light first, then the gather and its filter
        light_bricks.clear();
        lit = {};
        bool lit_whole = true;
        light_shares = {};
        light_marked = light_marked_moving = light_marked_scrolled = 0;
        if (!light_on) {
            walk.clear();
            marked_lights.clear();
        } else {
            const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
            // a level's light box: what was lit before this frame, the whole window once every brick of it was
            for (std::uint32_t l = 0; l < params.levels; ++l) {
                Level& lv = levels[l];
                const Box3 win = window_cells(l);
                const ClipmapInt3 b0{clipmap_floor_div(lv.origin.x, b), clipmap_floor_div(lv.origin.y, b), clipmap_floor_div(lv.origin.z, b)};
                bool all = lv.placed;
                for (std::int32_t z = 0; z < nb && all; ++z) for (std::int32_t y = 0; y < nb && all; ++y) for (std::int32_t x = 0; x < nb && all; ++x) {
                    const auto it = bricks.find(BrickKey{l, {b0.x + x, b0.y + y, b0.z + z}});
                    all = it != bricks.end() && it->second.lit;
                }
                if (all) {
                    lv.lit = win;
                } else {
                    const auto lit_brick = [&](const ClipmapInt3& at) { const auto it = bricks.find(BrickKey{l, at}); return it != bricks.end() && it->second.lit; };
                    const std::array<std::int32_t, 6> grown = clipmap_light_box({lv.lit.lo.x, lv.lit.lo.y, lv.lit.lo.z, lv.lit.hi.x, lv.lit.hi.y, lv.lit.hi.z}, {win.lo.x, win.lo.y, win.lo.z, win.hi.x, win.hi.y, win.hi.z}, lit_brick);
                    lv.lit = Box3{{grown[0], grown[1], grown[2]}, {grown[3], grown[4], grown[5]}};
                }
                lit_whole = lit_whole && all;
                const ClipmapInt3 co{lv.origin.x / 2, lv.origin.y / 2, lv.origin.z / 2};
                if (!lv.lit.empty()) lit[l] = {lv.lit.lo.x - co.x, lv.lit.lo.y - co.y, lv.lit.lo.z - co.z, lv.lit.hi.x - co.x, lv.lit.hi.y - co.y, lv.lit.hi.z - co.z};
            }
            walk.set_refine_walks(params.refine_walks);
            // a change of all light owes the full walks: the cells' first light, the sun, the sky, a level that starts over
            const bool built = std::all_of(levels.begin(), levels.begin() + static_cast<std::ptrdiff_t>(params.levels), [](const Level& lv) { return lv.built; });
            if (!light_was_on || light_changed || light_forced || !built) {
                if (!light_was_on || light_jumped || light_forced || !built)
                    for (auto& [key, e] : bricks) e.rays.renew = static_cast<std::uint8_t>(kClipmapLightWalks);
                walk.owe_walks(kClipmapLightWalks + params.refine_walks);
            }
            // a local change marks its set; derived work without one owes the background's walks alone
            const BrickMask active = active_bricks();
            if (built && light_was_on) mark_events(active, moved, rested);
            else remember_lights();
            if (!d_distance.empty() || !d_reach.empty() || !d_trace.empty()) walk.owe_walks(params.refine_walks);
            // the frame's share in eighths of a brick: a brick without a surface near it costs one, its cells only store that they hold nothing
            std::int64_t left = static_cast<std::int64_t>(params.light_bricks) * boost * 8;
            const auto take_brick = [&](const BrickKey& key, BrickEntry& e) {
                const ClipmapInt3 rel{key.b.x * b - levels[key.level].origin.x, key.b.y * b - levels[key.level].origin.y, key.b.z * b - levels[key.level].origin.z};
                if (rel.x < 0 || rel.y < 0 || rel.z < 0 || rel.x >= n() || rel.y >= n() || rel.z >= n()) return false;
                // the gather's word: the level, the ray set's turn and the count of sets the cells' mean then holds
                if (!e.lit) e.rays.sets = 0;
                const double moved = light_moved - e.light_moved;
                e.rays.take(moved * kClipmapMeanSets > kCreepSpan ? static_cast<std::uint32_t>(kCreepSpan / moved) : kClipmapMeanSets);
                e.light_moved = light_moved;
                light_bricks.insert(light_bricks.end(), {key.level | (static_cast<std::uint32_t>(e.rays.turn) << 8) | (static_cast<std::uint32_t>(e.rays.sets) << 16), static_cast<std::uint32_t>(rel.x / 2), static_cast<std::uint32_t>(rel.y / 2), static_cast<std::uint32_t>(rel.z / 2)});
                e.lit = true;
                e.lit_frame = frame;
                return true;
            };
            // bricks no pass has lit come first: their texels hold what the window left there
            for (auto& [key, e] : bricks) {
                if (left <= 0) break;
                if (e.lit || !e.resident || key.level >= params.levels || !complete[key.level]) continue;
                if (!take_brick(key, e)) continue;
                left -= active.get(key.level, key.b) ? 8 : 1;
                ++st.light_first;
            }
            // then the walk's three queues; a set whose next brick waits for its level stays where it is
            const auto brick_state = [&](const ClipmapWalkBrick& wb) {
                const auto it = bricks.find(BrickKey{wb.level, wb.brick});
                if (wb.level >= params.levels || it == bricks.end() || !it->second.resident || !active.get(wb.level, wb.brick)) return ClipmapWalkState::Skip;
                if (!complete[wb.level]) return ClipmapWalkState::Wait;
                return it->second.lit && it->second.lit_frame == frame ? ClipmapWalkState::Skip : ClipmapWalkState::Take;
            };
            const auto walk_order = [&](std::vector<ClipmapWalkBrick>& out) { double albedo = 0; out = listed(active, active, albedo); };
            std::vector<ClipmapWalkBrick> taken;
            light_shares = walk.take(static_cast<std::uint32_t>(std::max<std::int64_t>(left, 0) / 8), brick_state, walk_order, taken);
            for (const ClipmapWalkBrick& wb : taken) {
                const auto it = bricks.find(BrickKey{wb.level, wb.brick});
                if (it != bricks.end()) (void)take_brick(it->first, it->second);
            }
            st.light_active = walk.background_bricks();
        }
        light_was_on = light_on;
        light_changed = light_jumped = false;
        light_forced = false;
        st.light_bricks = static_cast<std::uint32_t>(light_bricks.size() / 4);
        st.light_lights = static_cast<std::uint32_t>(lights.size());
        st.light_walks_owed = walk.walks_owed();
        st.light_events = walk.sets_owing(ClipmapWalkQueue::Events) + walk.sets_owing(ClipmapWalkQueue::Scrolled);
        st.light_event_bricks = walk.bricks_owing(ClipmapWalkQueue::Events) + walk.bricks_owing(ClipmapWalkQueue::Scrolled);
        st.light_moving_bricks = walk.bricks_owing(ClipmapWalkQueue::Moving);
        st.light_marked = light_marked;
        st.light_marked_moving = light_marked_moving;
        st.light_marked_scrolled = light_marked_scrolled;
        st.light_entered = static_cast<std::uint32_t>(entered_bricks.size());
        st.light_rounds = std::max(walk.most_rounds(ClipmapWalkQueue::Events), walk.most_rounds(ClipmapWalkQueue::Scrolled));
        st.light_shares = {light_shares.moving, light_shares.events, light_shares.background};
        st.event_bounds = {};
        st.event_bound_count = 0;
        for (const ClipmapEventBound& eb : walk.bounds(camera)) st.event_bounds[st.event_bound_count++] = {eb.centre[0], eb.centre[1], eb.centre[2], eb.radius};
        st.lit = lit;
        st.pending_tasks = tasks;
        st.boost = static_cast<std::uint32_t>(boost);
        last_camera = camera;
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            const Level& lv = levels[l];
            st.refresh_rows += static_cast<std::uint32_t>(std::max(lv.refresh_left, 0));
            st.refresh_turns[l] = lv.refresh_turns;
            if (!(lv.origin == wanted_origin(l))) ++st.windows_moving;
        }
        st.box_waves = box_waves;
        st.settled = !owed && pending == 0 && tasks == 0 && !boxes_moved && st.windows_moving == 0 && resting == 0 && fading == 0 && !st.comes && !light_waits && walk.idle() && lit_whole;
        st.cells_traced = cells_traced;
        st.valid = valid;
    }

    // The first part's distances, its cells' reach and their traces, all in this frame and out of its budgets; the cells traced, 0 where nothing was made.
    std::int64_t first_part_work(bool placed, bool stepped, SceneClipmapStats& st) {
        const std::uint32_t top = params.levels - 1;
        Level& lv = levels[top];
        const bool seen = std::exchange(late, false);
        if (lv.built) return 0;
        const bool changed = lv.part_stale && (first_part_follows() || (lv.part_times < kFirstPartTimes && frame - lv.part_frame >= (kFirstPartAgain << lv.part_times)));
        if (lv.part_in && !stepped && !changed) return 0;
        if (!resident(top, lv.made)) {
            if (stepped) lv.part_in = false;
            return 0;
        }
        // a cut has no picture of the place before it: the part is in the picture whole; so it is at a start, unless pictures were drawn meanwhile
        if (placed && !seen) lv.part_steps = kClipmapFadeFrames;
        if (lv.part_in && !stepped) ++lv.part_times;
        lv.part_in = true;
        lv.part_stale = false;
        lv.part_frame = frame;
        const Box3 cells = cells_of(lv.part), rel = less(cells, window_cells(top).lo);
        d_distance.push_back({top, less(lv.part, lv.origin)});
        Box3& words = d_distance.back().box;  // of 8 voxels along x
        words.lo.x = words.lo.x / 8 * 8;
        words.hi.x = (words.hi.x + 7) / 8 * 8;
        d_reach.push_back({top, rel});
        d_trace.push_back({top, rel, kFirstPartRounds});
        last_trace_boxes.push_back({top, cells.lo, cells.hi, false});
        queue_trace(lv, {cells, true});
        // the cells at its rim took the voxels outside it as free: the whole window's distances reach them again
        if (!lv.derived) lv.reach.add(cells);
        const std::int64_t count = cells.volume();
        st.voxels_distanced += static_cast<std::uint32_t>(count * 8);
        st.cells_reached += static_cast<std::uint32_t>(count);
        cells_traced += static_cast<std::uint32_t>(count);
        return count;
    }

    [[nodiscard]] BrickMask window_mask() const {
        const std::int32_t b = static_cast<std::int32_t>(kClipmapBrick);
        std::array<ClipmapInt3, kClipmapMaxLevels> first{};
        for (std::uint32_t l = 0; l < params.levels; ++l) first[l] = {clipmap_floor_div(levels[l].origin.x, b), clipmap_floor_div(levels[l].origin.y, b), clipmap_floor_div(levels[l].origin.z, b)};
        BrickMask m;
        m.reset(n() / b, params.levels, first);
        return m;
    }
    // the active bricks: a resident surface in the brick or in one of its 26 neighbours
    [[nodiscard]] BrickMask active_bricks() const {
        BrickMask m = window_mask();
        for (const auto& [key, e] : bricks) if (key.level < params.levels && e.resident && e.surface) (void)m.add(key.level, key.b, key.b);
        m.widen();
        return m;
    }
    // the resident active bricks of a set in the walk's order, and the mean albedo of their surface cells
    [[nodiscard]] std::vector<ClipmapWalkBrick> listed(const BrickMask& set, const BrickMask& active, double& albedo) const {
        std::vector<ClipmapWalkBrick> out;
        std::uint64_t sum = 0, cells = 0;
        for (std::uint32_t l = 0; l < set.levels; ++l) {
            const double size = scene_clipmap_voxel_size(l) * kClipmapBrick;
            const ClipmapInt3 eye{jage::core::saturate_cast<std::int32_t>(std::floor(camera[0] / size)), jage::core::saturate_cast<std::int32_t>(std::floor(camera[1] / size)),
                                  jage::core::saturate_cast<std::int32_t>(std::floor(camera[2] / size))};
            for (std::int32_t z = 0; z < set.nb; ++z) for (std::int32_t y = 0; y < set.nb; ++y) for (std::int32_t x = 0; x < set.nb; ++x) {
                const ClipmapInt3 at{set.b0[l].x + x, set.b0[l].y + y, set.b0[l].z + z};
                if (!set.get(l, at) || !active.get(l, at)) continue;
                const auto it = bricks.find(BrickKey{l, at});
                if (it == bricks.end() || !it->second.resident) continue;
                out.push_back({l, at, std::max({std::abs(at.x - eye.x), std::abs(at.y - eye.y), std::abs(at.z - eye.z)})});
                sum += it->second.albedo_sum;
                cells += it->second.surface_cells;
            }
        }
        albedo = cells > 0 ? static_cast<double>(sum) / (static_cast<double>(cells) * 765.0) : 0.0;
        return out;
    }
    // the bricks a world box meets on every level
    void add_world_box(BrickMask& m, const double lo[3], const double hi[3]) const {
        for (std::uint32_t l = 0; l < m.levels; ++l) {
            const double size = scene_clipmap_voxel_size(l) * kClipmapBrick;
            const auto brick = [size](double v) { return jage::core::saturate_cast<std::int32_t>(std::floor(v / size)); };
            (void)m.add(l, {brick(lo[0]), brick(lo[1]), brick(lo[2])}, {brick(hi[0]), brick(hi[1]), brick(hi[2])});
        }
    }
    // the bricks that meet a sphere
    void add_sphere(BrickMask& m, const std::array<double, 3>& centre, double radius) const {
        for (std::uint32_t l = 0; l < m.levels; ++l) {
            const double size = scene_clipmap_voxel_size(l) * kClipmapBrick;
            for (std::int32_t z = 0; z < m.nb; ++z) for (std::int32_t y = 0; y < m.nb; ++y) for (std::int32_t x = 0; x < m.nb; ++x) {
                const ClipmapInt3 at{m.b0[l].x + x, m.b0[l].y + y, m.b0[l].z + z};
                const double lo[3] = {at.x * size, at.y * size, at.z * size};
                double d2 = 0;
                for (std::size_t k = 0; k < 3; ++k) { const double d = std::max({lo[k] - centre[k], centre[k] - (lo[k] + size), 0.0}); d2 += d * d; }
                if (d2 < radius * radius) m.bits[m.at(l, x, y, z)] = 1;
            }
        }
    }
    // what a box shadows: the sun's prism behind it and each light's cone behind it
    void add_shadow(BrickMask& m, const double lo[3], const double hi[3]) const {
        const double mid[3] = {(lo[0] + hi[0]) * 0.5, (lo[1] + hi[1]) * 0.5, (lo[2] + hi[2]) * 0.5};
        const double around = 0.5 * std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2]));
        for (std::uint32_t l = 0; l < m.levels; ++l) {
            const double size = scene_clipmap_voxel_size(l) * kClipmapBrick;
            const auto brick = [size](double v) { return jage::core::saturate_cast<std::int32_t>(std::floor(v / size)); };
            if (has_sun) {
                // half a brick a step away from the sun until the box has crossed the window
                bool inside = false;
                for (std::int32_t step = 1; step <= 4 * m.nb; ++step) {
                    const double t = 0.5 * size * step;
                    double a[3], e[3];
                    for (std::size_t k = 0; k < 3; ++k) { const double away = static_cast<double>(sun_dir[k]) * t; a[k] = lo[k] - away; e[k] = hi[k] - away; }
                    if (m.add(l, {brick(a[0]), brick(a[1]), brick(a[2])}, {brick(e[0]), brick(e[1]), brick(e[2])})) inside = true;
                    else if (inside) break;
                }
            }
            for (const ClipmapLight& light : lights) {
                double axis[3], far2 = 0, near2 = 0;
                for (std::size_t k = 0; k < 3; ++k) {
                    axis[k] = mid[k] - light.position[k];
                    far2 += axis[k] * axis[k];
                    const double d = std::max({lo[k] - light.position[k], light.position[k] - hi[k], 0.0});
                    near2 += d * d;
                }
                const double range = static_cast<double>(light.range), far = std::sqrt(far2), half = size * 0.8660254037844386;
                if (near2 >= range * range) continue;
                // a light inside the box's sphere shadows all of its range
                const double spread = far > around ? around / std::sqrt(far2 - around * around) : -1.0;
                for (std::int32_t z = 0; z < m.nb; ++z) for (std::int32_t y = 0; y < m.nb; ++y) for (std::int32_t x = 0; x < m.nb; ++x) {
                    const ClipmapInt3 at{m.b0[l].x + x, m.b0[l].y + y, m.b0[l].z + z};
                    const double centre[3] = {(at.x + 0.5) * size, (at.y + 0.5) * size, (at.z + 0.5) * size};
                    double v[3], v2 = 0, along = 0;
                    for (std::size_t k = 0; k < 3; ++k) { v[k] = centre[k] - light.position[k]; v2 += v[k] * v[k]; along += v[k] * axis[k]; }
                    if (std::sqrt(v2) - half >= range) continue;
                    if (spread >= 0) {
                        along /= far;
                        const double off = std::sqrt(std::max(v2 - along * along, 0.0));
                        if (along < far - around - half || off > along * spread + half) continue;
                    }
                    m.bits[m.at(l, x, y, z)] = 1;
                }
            }
        }
    }
    // one set of geometry that changed: its bricks and their neighbours, what it shadows a brick wider, and the neighbours of that
    [[nodiscard]] BrickMask geometry_set(const std::vector<std::array<double, 6>>& world_boxes) const {
        BrickMask own = window_mask(), shadow = window_mask();
        for (const std::array<double, 6>& wb : world_boxes) {
            add_world_box(own, wb.data(), wb.data() + 3);
            add_shadow(shadow, wb.data(), wb.data() + 3);
        }
        own.widen();
        shadow.widen();
        shadow.widen();
        own.merge(shadow);
        return own;
    }
    [[nodiscard]] static ClipmapEventBound bound_of(const std::vector<std::array<double, 6>>& world_boxes, double margin) {
        ClipmapEventBound out;
        if (world_boxes.empty()) return out;
        std::array<double, 6> all = world_boxes.front();
        for (const std::array<double, 6>& wb : world_boxes) for (std::size_t k = 0; k < 3; ++k) { all[k] = std::min(all[k], wb[k]); all[k + 3] = std::max(all[k + 3], wb[k + 3]); }
        double d2 = 0;
        for (std::size_t k = 0; k < 3; ++k) { out.centre[k] = (all[k] + all[k + 3]) * 0.5; d2 += (all[k + 3] - all[k]) * (all[k + 3] - all[k]); }
        out.radius = 0.5 * std::sqrt(d2) + margin;
        return out;
    }
    void mark_set(ClipmapWalkQueue queue, std::uint64_t id, const BrickMask& set, const BrickMask& active, const ClipmapEventBound& bound, std::uint32_t replacing = 0) {
        double albedo = 0;
        std::vector<ClipmapWalkBrick> list = listed(set, active, albedo);
        (queue == ClipmapWalkQueue::Events ? light_marked : queue == ClipmapWalkQueue::Moving ? light_marked_moving : light_marked_scrolled) += static_cast<std::uint32_t>(list.size());
        if (queue == ClipmapWalkQueue::Events && !list.empty()) {
            // a set marked again while it runs, a lamp that flickers, leaves the bricks outside it their mean
            if (walk.rounds_owing(queue, id) == 0) for (auto& [key, e] : bricks) e.rays.cut(kEventSets);
            replacing = clipmap_event_rounds(albedo);
        }
        if (replacing > 0) renew(list, replacing);
        walk.mark(queue, id, std::move(list), albedo, bound);
    }
    // the next `sets` ray sets of these bricks replace the mean of their cells
    void renew(const std::vector<ClipmapWalkBrick>& list, std::uint32_t sets) {
        for (const ClipmapWalkBrick& wb : list)
            if (const auto it = bricks.find(BrickKey{wb.level, wb.brick}); it != bricks.end()) it->second.rays.renew = std::max(it->second.rays.renew, static_cast<std::uint8_t>(sets));
    }
    // a light that moved by `step` of kCreep or kCreepTurn: past one it jumped and its light replaces the cells'
    void move_light(double step) noexcept {
        light_changed = true;
        light_jumped = light_jumped || step > 1;
        light_moved += step;
    }
    // the step of the sun and of the fog layer before it since the last change, and the state it is measured from the next time
    [[nodiscard]] double sun_step() noexcept {
        double turn = 0, most = 0, off = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            const float d = has_sun ? sun_dir[k] : 0.0f, c = has_sun ? sun_color[k] : 0.0f;
            turn += (static_cast<double>(d) - static_cast<double>(last_sun[k])) * (static_cast<double>(d) - static_cast<double>(last_sun[k]));
            most = std::max(most, static_cast<double>(std::max(c, last_sun[k + 3])));
            off = std::max(off, std::fabs(static_cast<double>(c) - static_cast<double>(last_sun[k + 3])));
            last_sun[k] = d;
            last_sun[k + 3] = c;
        }
        double step = std::max(std::sqrt(turn) / kCreepTurn, most > 0 ? off / (kCreep * most) : 0.0);
        for (std::size_t k = 0; k < 2; ++k) {
            const double now = static_cast<double>(fog_layer[k]), was = static_cast<double>(last_fog_layer[k]);
            if (now != was) step = std::max(step, std::fabs(now - was) / (kCreep * std::max(std::fabs(now), std::fabs(was))));
            last_fog_layer[k] = fog_layer[k];
        }
        return step;
    }
    // the same of the lying snow, white on the cells it covers: its amount creeps, another line, slope or wind is a jump
    [[nodiscard]] double snow_step() noexcept {
        const FrameOverride::LyingSnow was = std::exchange(last_snow, snow);
        const bool both = snow.amount > 0 && was.amount > 0;
        const bool other = snow.height != was.height || snow.band != was.band || snow.steepest != was.steepest || snow.whole != was.whole || snow.towards[0] != was.towards[0] || snow.towards[1] != was.towards[1];
        return (both && other ? 1.0 : std::fabs(static_cast<double>(snow.amount) - static_cast<double>(was.amount))) / kCreep;
    }
    // the same of the sky's harmonics
    [[nodiscard]] double sky_step(std::span<const float, 28> sky) noexcept {
        double most = 0, off = 0;
        for (std::size_t k = 0; k < sky.size(); ++k) {
            most = std::max(most, static_cast<double>(std::max(std::fabs(sky[k]), std::fabs(last_sky[k]))));
            off = std::max(off, std::fabs(static_cast<double>(sky[k]) - static_cast<double>(last_sky[k])));
            last_sky[k] = sky[k];
        }
        return most > 0 ? off / (kCreep * most) : 0.0;
    }
    void remember_lights() {
        marked_lights.clear();
        for (const ClipmapLight& c : lights) marked_lights[c.entity] = c;
    }
    // whether a light differs from the state its set was last marked with: where it is and shines, or its colour by more than 2 percent
    [[nodiscard]] static bool light_differs(const ClipmapLight& a, const ClipmapLight& b) noexcept {
        if (a.position != b.position || a.range != b.range || a.axis != b.axis || a.cos_outer != b.cos_outer || a.cos_inner != b.cos_inner) return true;
        const float most = std::max({a.colour[0], a.colour[1], a.colour[2], b.colour[0], b.colour[1], b.colour[2]});
        for (std::size_t k = 0; k < 3; ++k) if (std::fabs(a.colour[k] - b.colour[k]) > 0.02f * most) return true;
        return false;
    }
    // this frame's local changes as sets of the walk
    void mark_events(const BrickMask& active, const std::vector<DynamicBox>& moved, const std::vector<DynamicBox>& rested) {
        const double brick0 = scene_clipmap_voxel_size(0) * kClipmapBrick;
        // lights: a light that came, went or changed marks the bricks its range meets, where it is and where it was
        for (const ClipmapLight& c : lights) {
            const auto it = marked_lights.find(c.entity);
            if (it != marked_lights.end() && !light_differs(it->second, c)) continue;
            BrickMask set = window_mask();
            add_sphere(set, c.position, static_cast<double>(c.range));
            if (it != marked_lights.end()) add_sphere(set, it->second.position, static_cast<double>(it->second.range));
            mark_set(ClipmapWalkQueue::Events, c.entity, set, active, {c.position, static_cast<double>(c.range)});
            marked_lights[c.entity] = c;
        }
        for (auto it = marked_lights.begin(); it != marked_lights.end();) {
            if (std::any_of(lights.begin(), lights.end(), [&](const ClipmapLight& c) { return c.entity == it->first; })) { ++it; continue; }
            BrickMask set = window_mask();
            add_sphere(set, it->second.position, static_cast<double>(it->second.range));
            mark_set(ClipmapWalkQueue::Events, it->first, set, active, {it->second.position, static_cast<double>(it->second.range)});
            it = marked_lights.erase(it);
        }
        const auto world_of = [](const DynamicBox& db) { return std::array<double, 6>{db.world_lo[0], db.world_lo[1], db.world_lo[2], db.world_hi[0], db.world_hi[1], db.world_hi[2]}; };
        // geometry at rest: the bricks uploaded with changed content, and the boxes that came to rest
        std::vector<std::array<double, 6>> changed;
        for (const BrickKey& key : changed_bricks) {
            const double size = scene_clipmap_voxel_size(key.level) * kClipmapBrick;
            changed.push_back({key.b.x * size, key.b.y * size, key.b.z * size, (key.b.x + 1) * size, (key.b.y + 1) * size, (key.b.z + 1) * size});
        }
        for (const DynamicBox& db : rested) changed.push_back(world_of(db));
        if (!changed.empty()) mark_set(ClipmapWalkQueue::Events, (std::uint64_t{1} << 62) | ++event_serial, geometry_set(changed), active, bound_of(changed, brick0));
        // the boxes that moved this frame, where each is and where it was: one set, marked again while they move
        if (!moved.empty()) {
            std::vector<std::array<double, 6>> moving;
            for (const DynamicBox& db : moved) moving.push_back(world_of(db));
            BrickMask set = geometry_set(moving);
            double margin = brick0;
            bool emits = false;
            for (const DynamicBox& db : moved) if (db.emission[3] > 0) {
                const double reach = static_cast<double>(db.emission[3]);
                std::array<double, 3> centre{};
                for (std::size_t k = 0; k < 3; ++k) centre[k] = (db.world_lo[k] + db.world_hi[k]) * 0.5;
                add_sphere(set, centre, reach);
                margin = std::max(margin, reach);
                emits = true;
            }
            mark_set(ClipmapWalkQueue::Moving, 0, set, active, bound_of(moving, margin), emits ? 1 : 0);
        }
        // the bricks that entered a window, in the frame each is uploaded, and their neighbours
        if (!entered_bricks.empty()) {
            BrickMask set = window_mask();
            std::vector<std::array<double, 6>> world;
            for (const BrickKey& key : entered_bricks) {
                (void)set.add(key.level, key.b, key.b);
                const double size = scene_clipmap_voxel_size(key.level) * kClipmapBrick;
                world.push_back({key.b.x * size, key.b.y * size, key.b.z * size, (key.b.x + 1) * size, (key.b.y + 1) * size, (key.b.z + 1) * size});
            }
            set.widen();
            mark_set(ClipmapWalkQueue::Scrolled, ++event_serial, set, active, bound_of(world, 0));
        }
    }

    void fill_frame(std::span<const float, 28> sky_sh) {
        FrameGpu& f = frame_gpu;
        f = FrameGpu{};
        f.light[0] = static_cast<std::uint32_t>(lights.size()); f.light[1] = std::min(params.cell_lights, kClipmapDirectLanes - 1);
        f.light[3] = static_cast<std::uint32_t>(cell_boxes);
        f.tex[0] = device.bindless_index(tex[Reach]); f.tex[1] = device.bindless_index(tex[Sky]);
        // without the light textures the indices stay 0 and a hit reads neither direct light nor bounce
        if (light_textures) { f.tex[2] = device.bindless_index(tex[Direct]); f.tex[3] = device.bindless_index(tex[Bounce]); f.light[2] = device.bindless_index(tex[BounceDir]); }
        for (std::uint32_t l = 0; l < params.levels; ++l) for (std::size_t k = 0; k < 3; ++k) {
            f.valid_lo[l][k] = valid[l][k]; f.valid_hi[l][k] = valid[l][k + 3];
            f.lit_lo[l][k] = lit[l][k]; f.lit_hi[l][k] = lit[l][k + 3];
        }
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            const Level& lv = levels[l];
            const Box3 d = lv.derived ? window_voxels(l) : lv.part_in ? lv.part : Box3{lv.origin, lv.origin}, rel = less(d, lv.origin);
            f.derived_lo[l][0] = rel.lo.x; f.derived_lo[l][1] = rel.lo.y; f.derived_lo[l][2] = rel.lo.z;
            f.derived_hi[l][0] = rel.hi.x; f.derived_hi[l][1] = rel.hi.y; f.derived_hi[l][2] = rel.hi.z;
        }
        const std::array<float, 28> radiance = clipmap_sky_radiance_sh(sky_sh);
        std::memcpy(f.sky_radiance_sh, radiance.data(), sizeof f.sky_radiance_sh);
        f.dims[0] = params.voxels; f.dims[1] = params.voxels / 2; f.dims[2] = params.levels; f.dims[3] = rays.count;
        f.misc[0] = static_cast<std::uint32_t>(boxes.size()); f.misc[1] = has_sun ? 1u : 0u; f.misc[2] = rays.count / 32; f.misc[3] = params.rounds;
        f.sun[0] = sun[0]; f.sun[1] = sun[1]; f.sun[2] = sun[2];
        f.sun[3] = cell_boxes == CellBoxes::Solid ? static_cast<std::int32_t>(sky_boxes) : 0;
        f.sun_color[0] = sun_color[0]; f.sun_color[1] = sun_color[1]; f.sun_color[2] = sun_color[2];
        f.sun_dir[0] = sun_dir[0]; f.sun_dir[1] = sun_dir[1]; f.sun_dir[2] = sun_dir[2];
        f.fog_layer[0] = fog_layer[0]; f.fog_layer[1] = fog_layer[1]; f.fog_layer[2] = fog_layer[2];
        f.snow[0] = snow.amount; f.snow[1] = snow.height; f.snow[2] = 1.0f / std::max(snow.band, 0.01f); f.snow[3] = snow.steepest;
        f.snow_wind[0] = snow.towards[0]; f.snow_wind[1] = snow.towards[1]; f.snow_wind[2] = snow.whole;
        std::memcpy(f.sky_sh, sky_sh.data(), sizeof f.sky_sh);
        const double v0 = scene_clipmap_voxel_size(0);
        anchor = {levels[0].origin.x * v0, levels[0].origin.y * v0, levels[0].origin.z * v0};
        for (std::uint32_t l = 0; l < params.levels; ++l) {
            const Level& lv = levels[l];
            const double v = scene_clipmap_voxel_size(l);
            LevelGpu& g = f.level[l];
            g.origin[0] = lv.origin.x; g.origin[1] = lv.origin.y; g.origin[2] = lv.origin.z; g.origin[3] = static_cast<std::int32_t>(l * params.voxels);
            g.wrap[0] = imod(lv.origin.x, n()); g.wrap[1] = imod(lv.origin.y, n()); g.wrap[2] = imod(lv.origin.z, n()); g.wrap[3] = static_cast<std::int32_t>(l * params.voxels / 2);
            g.place[0] = static_cast<float>(lv.origin.x * v - anchor[0]); g.place[1] = static_cast<float>(lv.origin.y * v - anchor[1]); g.place[2] = static_cast<float>(lv.origin.z * v - anchor[2]);
            g.place[3] = static_cast<float>(v);
        }
        for (std::uint32_t j = 0; j < kClipmapMaxRays; ++j) for (int k = 0; k < 4; ++k) { f.dirs[j][k] = rays.dirs[j][static_cast<std::size_t>(k)]; f.weights[j][k] = rays.weights[j][static_cast<std::size_t>(k)]; }
    }
};

SceneClipmap::SceneClipmap(r::Device& device) : impl_(std::make_unique<Impl>(device)) {}
SceneClipmap::~SceneClipmap() { impl_->destroy_all(); }

bool SceneClipmap::busy() const {
    const Impl& m = *impl_;
    return m.base_family.build.pending() || m.light_family.build.pending() || m.probe_family.build.pending() ||
           std::any_of(m.groups.begin(), m.groups.end(), [](const auto& group) { return group.pending() != 0; });
}

void SceneClipmap::release_windows() {
    impl_->destroy_textures();
    reset();
}

void SceneClipmap::set_catch_up(bool on) noexcept { impl_->tool_catch_up = on; }

void SceneClipmap::reset() {
    impl_->forget();
    impl_->grid.clear();
    impl_->sources.clear();
}

ClipmapInt3 SceneClipmap::window_origin(std::uint32_t level) const noexcept { return level < kClipmapMaxLevels ? impl_->levels[level].origin : ClipmapInt3{}; }
std::span<const ClipmapTraceBox> SceneClipmap::last_traces() const noexcept { return impl_->last_trace_boxes; }

class JageBorrowedProvider final : public ClipmapProvider {
public:
    explicit JageBorrowedProvider(ClipmapProvider* source) : source_(source) {}
    void bounds(double lo[3], double hi[3]) const noexcept override { source_->bounds(lo, hi); }
    void take_changes(std::vector<ClipmapBox>& out) override { source_->take_changes(out); }
    void voxelise(std::uint32_t level, const ClipmapInt3& brick, ClipmapBrick& rows, std::span<ClipmapCellSum> sums) const override {
        const std::shared_lock lock(mutex_);
        if (source_) source_->voxelise(level, brick, rows, sums);
    }
    [[nodiscard]] std::uint64_t cpu_bytes() const noexcept override {
        const std::shared_lock lock(mutex_);
        return source_ ? source_->cpu_bytes() : 0;
    }
    void observed(bool on) override {
        const std::shared_lock lock(mutex_);
        if (source_) source_->observed(on);
    }
    void release() {
        const std::unique_lock lock(mutex_);
        source_ = nullptr;
    }
private:
    mutable std::shared_mutex mutex_;
    ClipmapProvider* source_;
};

void Renderer::add_clipmap_provider(ClipmapProvider* provider) {
    if (!provider) return;
    for (const auto& entry : clipmap_providers_) if (entry.source == provider && !entry.reader.expired()) return;
    auto& entry = clipmap_providers_.emplace_back();
    entry.source = provider;
    entry.reader = provider->weak_from_this();
    if (entry.reader.expired()) {
        entry.borrowed = std::make_shared<JageBorrowedProvider>(provider);
        entry.reader = entry.borrowed;
    }
}

void Renderer::remove_clipmap_provider(ClipmapProvider* provider) {
    std::erase_if(clipmap_providers_, [&](const auto& entry) {
        if (entry.source != provider) return false;
        if (entry.borrowed) entry.borrowed->release();
        return true;
    });
}

void SceneClipmap::observe(Renderer& renderer, std::span<const ExtractedInstance> instances, std::span<const ExtractedLight> lights, std::uint64_t sun_entity, const Mat4& camera_world, const RenderSettings& settings, bool draws_wait) {
    JAGE_PROFILE_ZONE("renderer.clipmap_observe", "renderer");
    const auto t0 = std::chrono::steady_clock::now();
    Impl& m = *impl_;
    m.begin_frame();
    m.catch_up = m.tool_catch_up || settings.lighting_catch_up;
    ++m.frame;
    m.frame_ready = false;
    m.starting = false;
    SceneClipmapStats st;
    SceneClipmapTier want = settings.scene_clipmap;
    if (want != SceneClipmapTier::Off && !scene_clipmap_capable(m.device.capabilities())) {
        st.reason = feature_refusal(m.device.capabilities(), "gi.scene_clipmap");
        want = SceneClipmapTier::Off;
    }
    if (want != SceneClipmapTier::Off && !m.formats_ok(st.reason)) want = SceneClipmapTier::Off;
    if (want != SceneClipmapTier::Off) {
        std::string error;
        if (!m.make_pipelines(m.base_family, error)) { m.starting = !m.base_family.build.done(); m.late = m.late || m.starting; st.reason = error; want = SceneClipmapTier::Off; }
        else if (draws_wait && m.tier == SceneClipmapTier::Off) { m.starting = m.late = true; want = SceneClipmapTier::Off; }
    }
    if (want != m.tier) {
        m.destroy_textures();
        m.forget();
        m.grid.clear();
        m.sources.clear();
        m.tier = want;
        m.params = scene_clipmap_tier_params(want);
        if (want != SceneClipmapTier::Off) {
            m.rays = clipmap_rays(m.params.rays);
            if (!m.make_textures()) { st.reason = "the clipmap textures were refused"; m.tier = SceneClipmapTier::Off; m.params = {}; }
        }
    }
    tier_ = m.tier;
    st.tier = m.tier;
    if (m.tier == SceneClipmapTier::Off) {
        m.last_trace_boxes.clear();
        st.comes = m.starting;
        stats_ = st;
        core::counter("clipmap-gpu-bytes", "renderer", 0);
        return;
    }
    st.levels = m.params.levels;
    m.camera = {static_cast<double>(camera_world.m[12]), static_cast<double>(camera_world.m[13]), static_cast<double>(camera_world.m[14])};
    m.ahead = {-static_cast<double>(camera_world.m[8]), -static_cast<double>(camera_world.m[9]), -static_cast<double>(camera_world.m[10])};
    const double long_as = std::hypot(m.ahead[0], m.ahead[1], m.ahead[2]);  // a parent's scale lies in it
    for (double& v : m.ahead) v = long_as > 0 ? v / long_as : 0.0;
    // the main light, as the camera block picks it
    m.has_sun = false;
    {
        std::size_t best = lights.size();
        float best_intensity = -1;
        for (std::size_t i = 0; i < lights.size(); ++i) {
            const ExtractedLight& l = lights[i];
            if (l.light.kind != LightKind::Directional) continue;
            if (sun_entity != 0) { if (l.entity == sun_entity) { best = i; break; } continue; }
            if (l.light.intensity > best_intensity) { best_intensity = l.light.intensity; best = i; }
        }
        if (best < lights.size()) {
            const ExtractedLight& l = lights[best];
            const double d[3] = {-static_cast<double>(l.direction.x), -static_cast<double>(l.direction.y), -static_cast<double>(l.direction.z)};
            const double mx = std::max({std::fabs(d[0]), std::fabs(d[1]), std::fabs(d[2])});
            if (mx > 0) {
                const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                for (int k = 0; k < 3; ++k) { m.sun[static_cast<std::size_t>(k)] = jage::core::saturate_cast<std::int32_t>(std::round(d[k] / mx * kClipmapRayScale)); m.sun_dir[k] = static_cast<float>(d[k] / len); }
                std::array<double, 3> k{1, 1, 1};
                if (l.light.color_temperature > 0) k = correlated_color_temperature_rgb(static_cast<double>(l.light.color_temperature));
                const float scale = light_shader_intensity(l.light);
                m.sun_color[0] = l.light.color.r * static_cast<float>(k[0]) * scale; m.sun_color[1] = l.light.color.g * static_cast<float>(k[1]) * scale; m.sun_color[2] = l.light.color.b * static_cast<float>(k[2]) * scale;
                m.has_sun = true;
            }
        }
    }
    const auto& weather = renderer.frame_override();
    const bool layer = weather.active && weather.fog && weather.fog_medium && weather.fog_layer[2] > 0;
    m.fog_layer[0] = layer ? weather.fog_layer[2] : 0;
    m.fog_layer[1] = layer ? weather.fog_layer[1] : 1;
    const float scene_y = static_cast<float>(renderer.scene_origin_flat().y);  // the cells' heights are the Transform's
    m.fog_layer[2] = layer ? scene_y : 0;
    const std::uint64_t sun_hash = core::xxh64(m.sun_color, sizeof m.sun_color, core::xxh64(m.sun.data(), sizeof(std::int32_t) * 3, m.has_sun ? 1 : 0));
    m.snow = weather.snow.amount > 0 ? weather.snow : FrameOverride::LyingSnow{};
    if (m.snow.amount > 0) m.snow.height -= scene_y;
    const std::uint64_t light_hash = core::xxh64(&m.snow, sizeof m.snow, core::xxh64(m.fog_layer, sizeof m.fog_layer, sun_hash));
    if (light_hash != m.light_hash) {
        m.light_hash = light_hash;
        const double sun_moved = m.sun_step(), snow_moved = m.snow_step();
        m.move_light(std::max(sun_moved, snow_moved));
    }
    m.light_on = settings.gi_bounce != GiBounce::Off || renderer.reflections_light_field(settings);
    if (m.light_on && !m.light_family.build.done()) {
        std::string refused;
        if (!m.make_pipelines(m.light_family, refused) && !refused.empty()) core::emit(core::Severity::Warning, "renderer", "scene_clipmap: the light passes were refused (" + refused + "); using gi.bounce off");
    }
    m.light_waits = m.light_on && !m.light_family.build.done();
    m.light_on = m.light_on && m.light_family.build.done() && m.light_family.ok;
    if (m.light_on && !m.light_textures && !m.make_textures(true)) {
        core::emit(core::Severity::Warning, "renderer", "scene_clipmap: the light textures were refused; using gi.bounce off");
        m.light_on = false;
    }
    if (!m.light_on && m.light_textures) m.destroy_light_textures();
    // the local lights whose range meets the coarsest window, heaviest first
    m.lights.clear();
    if (m.light_on) {
        const std::uint32_t top = m.params.levels - 1;
        const double v = scene_clipmap_voxel_size(top);
        const ClipmapInt3 o = m.levels[top].placed ? m.levels[top].origin : m.wanted_origin(top);
        const double lo[3] = {o.x * v, o.y * v, o.z * v}, span = m.n() * v;
        for (const ExtractedLight& l : lights) {
            if (l.light.kind == LightKind::Directional || !(l.light.range > 0)) continue;
            ClipmapLight c;
            c.entity = l.entity;
            c.position = {static_cast<double>(l.position.x), static_cast<double>(l.position.y), static_cast<double>(l.position.z)};
            c.range = l.light.range;
            double d2 = 0;
            for (std::size_t k = 0; k < 3; ++k) { const double d = std::max({lo[k] - c.position[k], c.position[k] - (lo[k] + span), 0.0}); d2 += d * d; }
            if (d2 >= static_cast<double>(c.range) * static_cast<double>(c.range)) continue;
            std::array<double, 3> k{1, 1, 1};
            if (l.light.color_temperature > 0) k = correlated_color_temperature_rgb(static_cast<double>(l.light.color_temperature));
            const float scale = light_shader_intensity(l.light);
            c.colour = {l.light.color.r * static_cast<float>(k[0]) * scale, l.light.color.g * static_cast<float>(k[1]) * scale, l.light.color.b * static_cast<float>(k[2]) * scale};
            c.axis = {l.direction.x, l.direction.y, l.direction.z};
            if (l.light.kind == LightKind::Spot) {
                const double half = static_cast<double>(l.light.spot_angle) * 3.14159265358979323846 / 360.0;
                c.cos_outer = static_cast<float>(core::detmath::cos(half));
                c.cos_inner = static_cast<float>(core::detmath::cos(half * (1.0 - static_cast<double>(l.light.spot_blend))));
            }
            c.weight = l.light.intensity * l.light.range;
            m.lights.push_back(c);
        }
        clipmap_sort_lights(m.lights, std::min(m.params.light_list, kClipmapMaxLights));
        const std::span<const float, 28> sky = renderer.ambient_probe();
        const std::uint64_t sky_hash = core::xxh64(sky.data(), sky.size_bytes());
        if (sky_hash != m.sky_hash) {
            m.sky_hash = sky_hash;
            m.move_light(m.sky_step(sky));
        }
    }
    m.view_ready = true;
    m.imported = nullptr;
    m.observe_sources(renderer, instances, st);
    std::erase_if(renderer.clipmap_providers_, [](const auto& p) { return p.reader.expired(); });
    m.observe_providers(renderer.clipmap_providers_);
    st.sources += static_cast<std::uint32_t>(m.providers.size());
    m.plan(st, settings.gi_bounce);
    m.fill_frame(renderer.ambient_probe());
    m.frame_ready = true;
    st.gpu_bytes = scene_clipmap_gpu_bytes(m.tier, m.light_textures);
    st.cpu_bytes += m.sources.size() * sizeof(Source) + m.providers.size() * sizeof(Impl::Provider);
    for (const auto& p : m.providers) if (auto t = p.source.lock()) st.cpu_bytes += t->cpu_bytes();
    st.upload_bytes = static_cast<std::uint64_t>(m.upload.size()) * 4;
    st.cpu_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    stats_ = st;
    core::counter("clipmap-gpu-bytes", "renderer", static_cast<std::int64_t>(st.gpu_bytes));
    core::counter("clipmap-bricks-uploaded", "renderer", st.bricks_uploaded);
    core::counter("clipmap-bricks-pending", "renderer", st.bricks_pending);
    core::counter("clipmap-triangles", "renderer", static_cast<std::int64_t>(st.triangles));
    core::counter("clipmap-cells-traced", "renderer", st.cells_traced);
    core::counter("clipmap-cells-reached", "renderer", st.cells_reached);
    core::counter("clipmap-voxels-distanced", "renderer", st.voxels_distanced);
    core::counter("clipmap-boxes", "renderer", st.boxes);
    core::counter("clipmap-light-bricks", "renderer", st.light_bricks);
    core::counter("clipmap-light-lights", "renderer", st.light_lights);
    core::counter("clipmap-light-events", "renderer", st.light_events);
    core::counter("clipmap-light-walks-owed", "renderer", st.light_walks_owed);
    core::counter("clipmap-cpu-ns", "renderer", st.cpu_ns);
}

void SceneClipmap::record(Renderer& renderer, rg::Graph& graph, std::vector<rg::ResourceUse>& reads) {
    JAGE_PROFILE_ZONE("renderer.clipmap_record", "renderer");
    Impl& m = *impl_;
    m.imported = nullptr;
    if (m.tier == SceneClipmapTier::Off || !m.frame_ready) return;
    m.frame_ready = false;
    const auto t0 = std::chrono::steady_clock::now();
    // the rays' pass is made with the first rays; a pending build keeps queued rays for the next frame
    bool probe_ready = !m.probe_queue.empty();
    if (std::string refused; probe_ready && !m.make_pipelines(m.probe_family, refused)) {
        probe_ready = false;
        if (m.probe_family.build.done() && !m.probe_family.ok) m.probe_queue.clear();
    }
    if (m.upload_count == 0 && m.d_distance.empty() && m.d_reach.empty() && m.d_trace.empty() && m.d_forget.empty() && m.light_bricks.empty() && !probe_ready) return;
    m.import_frame(renderer, graph);
    const rg::BufferId frame = m.g_frame;
    rg::TextureId t[Impl::TexCount];
    for (int i = 0; i < Impl::TexCount; ++i) t[i] = m.g_tex[i];
    bool used[Impl::TexCount] = {};
    used[Impl::Sky] = used[Impl::Reach] = true;  // the forward pass reads these
    if (m.light_on && m.light_textures) used[Impl::Bounce] = used[Impl::BounceDir] = true;
    const r::BufferHandle bricks = m.upload_count > 0 ? renderer.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(m.upload.data()), m.upload.size() * 4), r::BufferUsage::Storage, "clipmap-bricks") : r::BufferHandle{};
    const r::BufferHandle boxes = m.frame_boxes;
    const Impl* im = &m;
    auto push = [](r::CommandList& list, std::uint32_t level, const Box3& box, std::uint32_t count) {
        const std::uint32_t p[8] = {level, static_cast<std::uint32_t>(box.lo.x), static_cast<std::uint32_t>(box.lo.y), static_cast<std::uint32_t>(box.lo.z),
                                    static_cast<std::uint32_t>(box.hi.x - box.lo.x), static_cast<std::uint32_t>(box.hi.y - box.lo.y), static_cast<std::uint32_t>(box.hi.z - box.lo.z), count};
        list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(p), sizeof p));
    };
    std::uint32_t dispatches = 0;
    if (m.upload_count > 0) {
        used[Impl::Occ] = used[Impl::Attr] = true;
        rg::PassDesc pd;
        pd.name = "clipmap-scatter";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{t[Impl::Occ], rg::Access::ShaderWrite}, rg::ResourceUse{t[Impl::Attr], rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const std::uint32_t count = m.upload_count;
        const rg::TextureId occ = t[Impl::Occ], attr = t[Impl::Attr];
        pd.execute = [im, frame, bricks, occ, attr, count, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[0];
            ctx.list.set_pipeline(im->pipeline[0]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gBricks"), bricks, 0);
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gOccOut"), ctx.texture(occ), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gAttrOut"), ctx.texture(attr), r::TextureRange{});
            push(ctx.list, 0, Box3{}, count);
            ctx.list.dispatch(count, 1, 1);
        };
        (void)graph.add_pass(std::move(pd));
        ++dispatches;
    }
    if (!m.d_distance.empty()) {
        used[Impl::Occ] = used[Impl::Sdf] = true;
        rg::PassDesc pd;
        pd.name = "clipmap-distance";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Occ], rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{t[Impl::Sdf], rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const std::vector<Impl::Dispatch> list = m.d_distance;
        const rg::TextureId occ = t[Impl::Occ], sdf = t[Impl::Sdf];
        pd.execute = [im, frame, occ, sdf, list, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[1];
            ctx.list.set_pipeline(im->pipeline[1]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gOcc"), ctx.texture(occ), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gSdfOut"), ctx.texture(sdf), r::TextureRange{});
            for (const Impl::Dispatch& d : list) {
                push(ctx.list, d.level, d.box, 0);
                ctx.list.dispatch((static_cast<std::uint32_t>(d.box.hi.x - d.box.lo.x) / 8 + 3) / 4, (static_cast<std::uint32_t>(d.box.hi.y - d.box.lo.y) + 3) / 4, (static_cast<std::uint32_t>(d.box.hi.z - d.box.lo.z) + 1) / 2);
            }
        };
        (void)graph.add_pass(std::move(pd));
        dispatches += static_cast<std::uint32_t>(list.size());
    }
    if (!m.d_reach.empty()) {
        used[Impl::Sdf] = true;
        rg::PassDesc pd;
        pd.name = "clipmap-reach";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Sdf], rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const std::vector<Impl::Dispatch> list = m.d_reach;
        const rg::TextureId sdf = t[Impl::Sdf], reach = t[Impl::Reach];
        pd.execute = [im, frame, sdf, reach, list, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[2];
            ctx.list.set_pipeline(im->pipeline[2]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSdf"), ctx.texture(sdf), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gReachOut"), ctx.texture(reach), r::TextureRange{});
            for (const Impl::Dispatch& d : list) {
                push(ctx.list, d.level, d.box, 0);
                ctx.list.dispatch(static_cast<std::uint32_t>(d.box.hi.x - d.box.lo.x), static_cast<std::uint32_t>(d.box.hi.y - d.box.lo.y), static_cast<std::uint32_t>(d.box.hi.z - d.box.lo.z));  // a group a cell
            }
        };
        (void)graph.add_pass(std::move(pd));
        dispatches += static_cast<std::uint32_t>(list.size());
    }
    if (!m.d_forget.empty()) {
        used[Impl::SkyRaw] = true;
        rg::PassDesc pd;
        pd.name = "clipmap-forget";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Sky], rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{t[Impl::SkyRaw], rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const std::vector<Impl::Dispatch> list = m.d_forget;
        const rg::TextureId reach = t[Impl::Reach], sky = t[Impl::Sky], raw = t[Impl::SkyRaw];
        pd.execute = [im, frame, reach, sky, raw, list, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[4];
            ctx.list.set_pipeline(im->pipeline[4]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gReach"), ctx.texture(reach), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSkyRaw"), ctx.texture(sky), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gSkyOut"), ctx.texture(raw), r::TextureRange{});
            for (const Impl::Dispatch& d : list) {
                push(ctx.list, d.level, d.box, 1);
                ctx.list.dispatch((static_cast<std::uint32_t>(d.box.hi.x - d.box.lo.x) + 3) / 4, (static_cast<std::uint32_t>(d.box.hi.y - d.box.lo.y) + 3) / 4, (static_cast<std::uint32_t>(d.box.hi.z - d.box.lo.z) + 3) / 4);
            }
        };
        (void)graph.add_pass(std::move(pd));
        dispatches += static_cast<std::uint32_t>(list.size());
    }
    if (!m.d_trace.empty()) {
        used[Impl::Sdf] = used[Impl::Attr] = used[Impl::Mask] = used[Impl::SkyRaw] = true;
        rg::PassDesc pd;
        pd.name = "clipmap-trace";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Sdf], rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Attr], rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{t[Impl::Mask], rg::Access::ShaderWrite}, rg::ResourceUse{t[Impl::SkyRaw], rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const std::vector<Impl::Dispatch> list = m.d_trace;
        const rg::TextureId sdf = t[Impl::Sdf], attr = t[Impl::Attr], reach = t[Impl::Reach], mask = t[Impl::Mask], sky = t[Impl::SkyRaw];
        pd.execute = [im, frame, boxes, sdf, attr, reach, mask, sky, list, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[3];
            ctx.list.set_pipeline(im->pipeline[3]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gBoxes"), boxes, 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSdf"), ctx.texture(sdf), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gReach"), ctx.texture(reach), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gAttr"), ctx.texture(attr), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gMaskOut"), ctx.texture(mask), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gSkyOut"), ctx.texture(sky), r::TextureRange{});
            for (const Impl::Dispatch& d : list) {
                push(ctx.list, d.level, d.box, d.rounds);
                ctx.list.dispatch(static_cast<std::uint32_t>(d.box.hi.x - d.box.lo.x), static_cast<std::uint32_t>(d.box.hi.y - d.box.lo.y), static_cast<std::uint32_t>(d.box.hi.z - d.box.lo.z));  // a group a cell
            }
        };
        (void)graph.add_pass(std::move(pd));
        dispatches += static_cast<std::uint32_t>(list.size());
        // the filter: every traced region and the two rings of cells around it that read it
        rg::PassDesc fd;
        fd.name = "clipmap-filter";
        fd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::SkyRaw], rg::Access::ShaderRead}};
        fd.writes = {rg::ResourceUse{t[Impl::Sky], rg::Access::ShaderWrite}};
        fd.side_effects = true;
        std::vector<Impl::Dispatch> grown;
        const Box3 whole{{0, 0, 0}, {m.c(), m.c(), m.c()}};
        for (const Impl::Dispatch& d : list) grown.push_back({d.level, d.box.grown(2).clipped(whole)});
        const rg::TextureId raw = t[Impl::SkyRaw], out = t[Impl::Sky];
        fd.execute = [im, frame, reach, raw, out, grown, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[4];
            ctx.list.set_pipeline(im->pipeline[4]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gReach"), ctx.texture(reach), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSkyRaw"), ctx.texture(raw), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gSkyOut"), ctx.texture(out), r::TextureRange{});
            for (const Impl::Dispatch& d : grown) {
                push(ctx.list, d.level, d.box, 0);
                ctx.list.dispatch((static_cast<std::uint32_t>(d.box.hi.x - d.box.lo.x) + 3) / 4, (static_cast<std::uint32_t>(d.box.hi.y - d.box.lo.y) + 3) / 4, (static_cast<std::uint32_t>(d.box.hi.z - d.box.lo.z) + 3) / 4);
            }
        };
        (void)graph.add_pass(std::move(fd));
        dispatches += static_cast<std::uint32_t>(grown.size());
    }
    if (!m.light_bricks.empty()) {
        JAGE_PROFILE_ZONE("renderer.clipmap_light", "renderer");
        used[Impl::Sdf] = true;
        const std::uint32_t count = static_cast<std::uint32_t>(m.light_bricks.size() / 4);
        const r::BufferHandle lit = renderer.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(m.light_bricks.data()), m.light_bricks.size() * 4), r::BufferUsage::Storage, "clipmap-light-bricks");
        std::vector<float> light_words(std::max<std::size_t>(m.lights.size(), 1) * 16, 0.0f);
        for (std::size_t i = 0; i < m.lights.size(); ++i) {
            float* w = &light_words[i * 16];
            const ClipmapLight& c = m.lights[i];
            for (std::size_t k = 0; k < 3; ++k) { w[k] = static_cast<float>(c.position[k] - m.anchor[k]); w[4 + k] = c.colour[k]; w[8 + k] = c.axis[k]; }
            w[3] = c.range; w[11] = c.cos_outer; w[12] = c.cos_inner;
        }
        const r::BufferHandle lights = renderer.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(light_words.data()), light_words.size() * 4), r::BufferUsage::Storage, "clipmap-lights");
        rg::PassDesc pd;
        pd.name = "clipmap-direct";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Sdf], rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{t[Impl::Direct], rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const rg::TextureId sdf = t[Impl::Sdf], reach = t[Impl::Reach], direct = t[Impl::Direct];
        pd.execute = [im, frame, lit, lights, boxes, sdf, reach, direct, count, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[kDirectPass];
            ctx.list.set_pipeline(im->pipeline[kDirectPass]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gLightBricks"), lit, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gLights"), lights, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gBoxes"), boxes, 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSdf"), ctx.texture(sdf), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gReach"), ctx.texture(reach), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gDirectOut"), ctx.texture(direct), r::TextureRange{});
            push(ctx.list, 0, Box3{}, count);
            ctx.list.dispatch(count * kClipmapCellsPerBrick, kClipmapCellsPerBrick, kClipmapCellsPerBrick);  // a group a cell
        };
        (void)graph.add_pass(std::move(pd));
        // the gather reads both pairs and writes a buffer, the keep pass stores it as the raw pair, the filter publishes: no pass reads a texture it writes
        r::BufferDesc wd;
        wd.size = static_cast<std::uint64_t>((count + m.params.light_bricks - 1) / m.params.light_bricks) * m.params.light_bricks * kGatheredBytes;
        wd.usage = r::BufferUsage::Storage;
        wd.name = "clipmap-gathered";
        const rg::BufferId gathered = graph.create_buffer(wd);
        used[Impl::Attr] = used[Impl::Direct] = used[Impl::BounceRaw] = used[Impl::BounceDirRaw] = used[Impl::Bounce] = used[Impl::BounceDir] = true;
        rg::PassDesc gd;
        gd.name = "clipmap-gather";
        gd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}};
        for (const Impl::Tex read : {Impl::Sdf, Impl::Attr, Impl::Reach, Impl::Sky, Impl::Direct, Impl::BounceRaw, Impl::BounceDirRaw, Impl::Bounce, Impl::BounceDir}) gd.reads.push_back(rg::ResourceUse{t[read], rg::Access::ShaderRead});
        gd.writes = {rg::ResourceUse{gathered, rg::Access::ShaderWrite}};
        gd.side_effects = true;
        const rg::TextureId attr = t[Impl::Attr], raw = t[Impl::BounceRaw], raw_dir = t[Impl::BounceDirRaw], bounce = t[Impl::Bounce], bounce_dir = t[Impl::BounceDir];
        gd.execute = [im, frame, lit, boxes, sdf, attr, raw, raw_dir, gathered, count, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[kGatherPass];
            ctx.list.set_pipeline(im->pipeline[kGatherPass]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gLightBricks"), lit, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gBoxes"), boxes, 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSdf"), ctx.texture(sdf), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gAttr"), ctx.texture(attr), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gBounceRaw"), ctx.texture(raw), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gBounceDirRaw"), ctx.texture(raw_dir), r::TextureRange{});
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gGathered"), ctx.buffer(gathered), 0);
            push(ctx.list, 0, Box3{}, count);
            ctx.list.dispatch(count * kClipmapCellsPerBrick, kClipmapCellsPerBrick, kClipmapCellsPerBrick);  // a group a cell
        };
        (void)graph.add_pass(std::move(gd));
        rg::PassDesc kd;
        kd.name = "clipmap-keep";
        kd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{gathered, rg::Access::ShaderRead}};
        kd.writes = {rg::ResourceUse{raw, rg::Access::ShaderWrite}, rg::ResourceUse{raw_dir, rg::Access::ShaderWrite}};
        kd.side_effects = true;
        kd.execute = [im, frame, lit, gathered, raw, raw_dir, count, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[kKeepPass];
            ctx.list.set_pipeline(im->pipeline[kKeepPass]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gLightBricks"), lit, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gGathered"), ctx.buffer(gathered), 0);
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gBounceOut"), ctx.texture(raw), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gBounceDirOut"), ctx.texture(raw_dir), r::TextureRange{});
            push(ctx.list, 0, Box3{}, count);
            ctx.list.dispatch(count * 2, 2, 2);  // eight groups of 4 x 4 x 4 cells a brick
        };
        (void)graph.add_pass(std::move(kd));
        rg::PassDesc bd;
        bd.name = "clipmap-bounce-filter";
        bd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}, rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderRead}, rg::ResourceUse{raw, rg::Access::ShaderRead}, rg::ResourceUse{raw_dir, rg::Access::ShaderRead}};
        bd.writes = {rg::ResourceUse{bounce, rg::Access::ShaderWrite}, rg::ResourceUse{bounce_dir, rg::Access::ShaderWrite}};
        bd.side_effects = true;
        bd.execute = [im, frame, lit, reach, raw, raw_dir, bounce, bounce_dir, count, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[kBounceFilterPass];
            ctx.list.set_pipeline(im->pipeline[kBounceFilterPass]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gLightBricks"), lit, 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gReach"), ctx.texture(reach), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gBounceRaw"), ctx.texture(raw), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gBounceDirRaw"), ctx.texture(raw_dir), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gBounceOut"), ctx.texture(bounce), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s.slot("gBounceDirOut"), ctx.texture(bounce_dir), r::TextureRange{});
            push(ctx.list, 0, Box3{}, count);
            ctx.list.dispatch(count * 2, 2, 2);  // eight groups of 4 x 4 x 4 cells a brick
        };
        (void)graph.add_pass(std::move(bd));
        dispatches += 4;
    }
    if (probe_ready && !m.probe_queue.empty()) {
        // after the frame's light passes, so the rays read the cells as this frame leaves them
        const std::uint32_t count = static_cast<std::uint32_t>(m.probe_queue.size());
        std::vector<float> ray_words(static_cast<std::size_t>(count) * 8, 0.0f);
        for (std::uint32_t i = 0; i < count; ++i) {
            const ClipmapRay& ray = m.probe_queue[i];
            for (std::size_t k = 0; k < 3; ++k) {
                ray_words[i * 8 + k] = static_cast<float>(ray.origin[k] - m.anchor[k]);
                ray_words[i * 8 + 4 + k] = ray.direction[k];
            }
        }
        m.probe_queue.clear();
        const r::BufferHandle rays = renderer.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ray_words.data()), ray_words.size() * 4), r::BufferUsage::Storage, "clipmap-rays");
        const std::uint64_t bytes = static_cast<std::uint64_t>(count) * 32;
        r::BufferDesc hd;
        hd.size = bytes;
        hd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
        hd.name = "clipmap-hits";
        const rg::BufferId hits = graph.create_buffer(hd);
        if (m.probe_readback.valid()) m.device.destroy(m.probe_readback);
        r::BufferDesc rd;
        rd.size = bytes;
        rd.memory = r::MemoryKind::Readback;
        rd.usage = r::BufferUsage::CopyDest;
        rd.name = "clipmap-hits-readback";
        m.probe_readback = m.device.create_buffer(rd);
        m.probe_traced = count;
        used[Impl::Sdf] = used[Impl::Attr] = true;
        rg::PassDesc pd;
        pd.name = "clipmap-probe";
        pd.reads = {rg::ResourceUse{frame, rg::Access::ShaderRead}};
        for (const Impl::Tex read : {Impl::Sdf, Impl::Attr, Impl::Reach, Impl::Sky, Impl::Direct, Impl::Bounce, Impl::BounceDir}) {
            if (!m.tex[read].valid()) continue;
            used[read] = true;
            pd.reads.push_back(rg::ResourceUse{t[read], rg::Access::ShaderRead});
        }
        pd.writes = {rg::ResourceUse{hits, rg::Access::ShaderWrite}};
        pd.side_effects = true;
        const rg::TextureId sdf = t[Impl::Sdf], attr = t[Impl::Attr];
        pd.execute = [im, frame, boxes, rays, hits, sdf, attr, count, push](rg::PassContext& ctx) {
            const Renderer::Shader& s = im->stage[kProbePass];
            ctx.list.set_pipeline(im->pipeline[kProbePass]);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot("gFrame"), ctx.buffer(frame), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gBoxes"), boxes, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gRays"), rays, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot("gHits"), ctx.buffer(hits), 0);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gSdf"), ctx.texture(sdf), r::TextureRange{});
            ctx.list.set_parameter_texture(r::BindingKind::Texture, s.slot("gAttr"), ctx.texture(attr), r::TextureRange{});
            push(ctx.list, 0, Box3{}, count);
            ctx.list.dispatch((count + 63) / 64, 1, 1);  // a thread a ray
        };
        (void)graph.add_pass(std::move(pd));
        rg::PassDesc cd;
        cd.name = "clipmap-probe-readback";
        cd.queue = r::QueueType::Copy;
        cd.reads = {rg::ResourceUse{hits, rg::Access::CopySource}};
        cd.side_effects = true;
        const r::BufferHandle readback = m.probe_readback;
        cd.execute = [hits, readback, bytes](rg::PassContext& ctx) { ctx.list.copy_buffer(ctx.buffer(hits), 0, readback, 0, bytes); };
        (void)graph.add_pass(std::move(cd));
        stats_.probe_rays = count;
        ++dispatches;
    }
    for (int i = 0; i < Impl::TexCount; ++i) if (used[i]) m.state[i] = r::ResourceState::ShaderRead;
    reads.push_back(rg::ResourceUse{t[Impl::Sky], rg::Access::ShaderRead});
    reads.push_back(rg::ResourceUse{t[Impl::Reach], rg::Access::ShaderRead});
    if (m.light_on && m.light_textures) {
        reads.push_back(rg::ResourceUse{t[Impl::Bounce], rg::Access::ShaderRead});
        reads.push_back(rg::ResourceUse{t[Impl::BounceDir], rg::Access::ShaderRead});
    }
    stats_.dispatches = dispatches;
    stats_.cpu_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

bool SceneClipmap::has_light_field() const noexcept { return impl_->tier != SceneClipmapTier::Off && impl_->light_on && impl_->light_textures; }

bool SceneClipmap::loading() const noexcept {
    const Impl& m = *impl_;
    return m.tier == SceneClipmapTier::Off ? m.starting : m.fade[m.params.levels - 1] < kClipmapFadeFrames;
}

bool SceneClipmap::first_part_comes() const noexcept {
    const Impl& m = *impl_;
    if (m.tier == SceneClipmapTier::Off) return false;
    const auto& top = m.levels[m.params.levels - 1];
    return top.part_in && top.part_frame == m.frame;
}

bool Renderer::sky_light_comes() const noexcept { return scene_clipmap_ != nullptr && scene_clipmap_->stats().comes; }
bool Renderer::sky_light_fades() const noexcept { return scene_clipmap_ != nullptr && scene_clipmap_->stats().fades; }
bool Renderer::sky_light_settled() const noexcept { return scene_clipmap_ == nullptr || (scene_clipmap_->tier() == SceneClipmapTier::Off ? !scene_clipmap_->stats().comes : scene_clipmap_->stats().settled); }

SceneClipmap::TraceInput SceneClipmap::trace_input(Renderer& renderer, rg::Graph& graph, std::vector<rg::ResourceUse>& reads) {
    Impl& m = *impl_;
    m.import_frame(renderer, graph);
    reads.push_back(rg::ResourceUse{m.g_frame, rg::Access::ShaderRead});
    for (const Impl::Tex t : {Impl::Sdf, Impl::Attr, Impl::Reach, Impl::Sky, Impl::Direct, Impl::Bounce, Impl::BounceDir}) {
        if (!m.g_tex[t].valid()) continue;
        reads.push_back(rg::ResourceUse{m.g_tex[t], rg::Access::ShaderRead});
        m.state[t] = r::ResourceState::ShaderRead;
        graph.export_resource(m.g_tex[t], r::ResourceState::ShaderRead);
    }
    return {m.g_frame, m.frame_boxes, m.g_tex[Impl::Sdf], m.g_tex[Impl::Attr], m.anchor};
}

bool SceneClipmap::make_blank(r::Device& device, BlankCells& cells) {
    static constexpr r::Format kFormats[2] = {r::Format::R32Uint, r::Format::RGBA32Uint};  // the distance's and the surface's
    for (std::size_t i = 0; i < 2; ++i) {
        if (cells.textures[i].valid()) continue;
        r::TextureDesc d;
        d.type = r::TextureType::Texture3D;
        d.format = kFormats[i];
        d.width = d.height = d.depth = 1;
        d.usage = r::TextureUsage::Sampled;
        d.name = "clipmap-blank";
        cells.textures[i] = device.create_texture(d);
        if (!cells.textures[i].valid()) return false;
    }
    return true;
}

SceneClipmap::TraceInput SceneClipmap::blank_input(Renderer& renderer, rg::Graph& graph, BlankCells& cells, std::vector<rg::ResourceUse>& reads) {
    const FrameGpu none{};
    const std::array<float, 24> no_box{};
    TraceInput in;
    in.frame = renderer.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&none), sizeof none), "clipmap-blank-frame");
    in.boxes = renderer.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(no_box.data()), sizeof no_box), r::BufferUsage::Storage, "clipmap-blank-boxes");
    reads.push_back(rg::ResourceUse{in.frame, rg::Access::ShaderRead});
    rg::TextureId* const to[2] = {&in.sdf, &in.attr};
    for (std::size_t i = 0; i < 2; ++i) {
        *to[i] = graph.import_texture(cells.textures[i], cells.states[i], "clipmap-blank");
        graph.export_resource(*to[i], r::ResourceState::ShaderRead);
        cells.states[i] = r::ResourceState::ShaderRead;
        reads.push_back(rg::ResourceUse{*to[i], rg::Access::ShaderRead});
    }
    return in;
}

void SceneClipmap::record_view(Renderer& renderer, rg::Graph& graph, rg::TextureId color, rg::TextureId depth, rg::TextureId normals, std::span<const float, 20> frame,
                               float pre_exposure, std::uint32_t width, std::uint32_t height) {
    Impl& m = *impl_;
    if (m.tier == SceneClipmapTier::Off || !m.view_ready) return;
    m.view_ready = false;
    if (!m.view_tried) {
        m.view_tried = true;
        std::string error;
        m.view_program = renderer.fullscreen_program("scene_clipmap_view.slang", "fsClipmapView", r::Format::RGBA16Float, 1, Renderer::Blend::None, error);
        if (m.view_program == nullptr) core::emit(core::Severity::Warning, "renderer", "scene_clipmap: debug view 17 is not drawn: " + error);
    }
    if (m.view_program == nullptr || !renderer.program_ready_off_frame(*m.view_program)) return;
    m.import_frame(renderer, graph);
    float words[24];
    std::copy(frame.begin(), frame.end(), words);
    for (std::size_t k = 0; k < 3; ++k) words[20 + k] = static_cast<float>(m.camera[k] - m.anchor[k]);
    words[23] = pre_exposure;
    const rg::BufferId view = renderer.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), sizeof words), "clipmap-view");
    constexpr Impl::Tex kRead[] = {Impl::Sdf, Impl::Attr, Impl::Reach, Impl::Sky, Impl::Direct, Impl::Bounce, Impl::BounceDir};
    rg::PassDesc p;
    p.name = "clipmap-view";
    rg::PassAttachment a;
    a.texture = color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.reads = {rg::ResourceUse{m.g_frame, rg::Access::ShaderRead}, rg::ResourceUse{view, rg::Access::ShaderRead}, rg::ResourceUse{depth, rg::Access::ShaderRead}, rg::ResourceUse{normals, rg::Access::ShaderRead}};
    for (const Impl::Tex t : kRead) {
        if (!m.tex[t].valid()) continue;
        p.reads.push_back(rg::ResourceUse{m.g_tex[t], rg::Access::ShaderRead});
        m.state[t] = r::ResourceState::ShaderRead;
    }
    const Impl* im = &m;
    r::Device* device = &m.device;
    const rg::BufferId frame_id = m.g_frame;
    const rg::TextureId sdf = m.g_tex[Impl::Sdf], attr = m.g_tex[Impl::Attr];
    p.execute = [im, device, frame_id, view, depth, normals, sdf, attr, width, height, boxes = m.frame_boxes](rg::PassContext& ctx) {
        const Renderer::PostProgram& prog = *im->view_program;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        ctx.list.set_pipeline(prog.pipeline());
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, prog.fs->slot("gFrame"), ctx.buffer(frame_id), 0);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, prog.fs->slot("gView"), ctx.buffer(view), 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, prog.fs->slot("gBoxes"), boxes, 0);
        ctx.list.set_parameter_texture(r::BindingKind::Texture, prog.fs->slot("gSdf"), ctx.texture(sdf), r::TextureRange{});
        ctx.list.set_parameter_texture(r::BindingKind::Texture, prog.fs->slot("gAttr"), ctx.texture(attr), r::TextureRange{});
        const std::uint32_t push[8] = {device->bindless_index(ctx.texture(depth)), device->bindless_index(ctx.texture(normals)), 0, 0, width, height, 0, 0};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

// Debug view 17 on the resolved colour: the camera's near-plane frame as the contact shadows build it, then the clipmap's pass.
void Renderer::clipmap_view(rg::Graph& graph, rg::TextureId color, const RenderSettings& settings) {
    if (!scene_clipmap_ || capturing_ || !prepass_depth_.valid() || !prepass_normals_.valid()) return;
    Mat4 turn = frame_view_;
    turn.at(0, 3) = turn.at(1, 3) = turn.at(2, 3) = 0.0f;
    const float n = camera_.camera.near_plane, f = camera_.camera.far_plane;
    const bool ortho = camera_.camera.orthographic;
    const Mat4& raster = raster_projection_;
    schema::Vec3 corner, across, down;
    if (ortho) {
        corner = {(-1.0f - raster.at(0, 3)) / raster.at(0, 0), (1.0f - raster.at(1, 3)) / raster.at(1, 1), 0.0f};
        across = {2.0f / raster.at(0, 0), 0.0f, 0.0f};
        down = {0.0f, -2.0f / raster.at(1, 1), 0.0f};
    } else {
        corner = {n * (raster.at(0, 2) - 1.0f) / raster.at(0, 0), n * (raster.at(1, 2) + 1.0f) / raster.at(1, 1), -n};
        across = {2.0f * n / raster.at(0, 0), 0.0f, 0.0f};
        down = {0.0f, -2.0f * n / raster.at(1, 1), 0.0f};
    }
    float frame[20];
    const schema::Vec3 rows[4] = {corner, across, down, {0.0f, 0.0f, -f}};
    for (std::size_t i = 0; i < 4; ++i) {
        for (int j = 0; j < 3; ++j) frame[i * 4 + static_cast<std::size_t>(j)] = turn.at(0, j) * rows[i].x + turn.at(1, j) * rows[i].y + turn.at(2, j) * rows[i].z;
        frame[i * 4 + 3] = 0.0f;
    }
    frame[16] = 1.0f / n; frame[17] = 1.0f / f; frame[18] = ortho ? 1.0f : 0.0f; frame[19] = f;
    scene_clipmap_->record_view(*this, graph, color, prepass_depth_, prepass_normals_, std::span<const float, 20>(frame), frame_pre_exposure_, settings.width, settings.height);
}

std::uint32_t SceneClipmap::lookup(const schema::Vec3& render_origin, ClipmapLookupBlock& out, bool bounce) const noexcept {
    out = ClipmapLookupBlock{};
    const Impl& m = *impl_;
    if (m.tier == SceneClipmapTier::Off) {
        if (loading()) out.header[3] = clipmap_header_word(1, 0, {}) | kClipmapLoading;
        return 0;
    }
    const bool light = bounce && m.light_on && m.light_textures;
    const Level& top = m.levels[m.params.levels - 1];
    bool any = top.part_in;
    ClipmapFirstPart part;
    if (top.part_in) {
        const ClipmapInt3 at{top.part.lo.x - top.origin.x, top.part.lo.y - top.origin.y, top.part.lo.z - top.origin.z};
        part.at = {static_cast<std::uint32_t>(at.x) / 4, static_cast<std::uint32_t>(at.y) / 4, static_cast<std::uint32_t>(at.z) / 4};
        part.steps = top.part_steps;
    }
    for (std::uint32_t l = 0; l < m.params.levels; ++l) {
        const std::array<std::int32_t, 6>& v = m.valid[l];
        const double cell = scene_clipmap_voxel_size(l) * 2;
        const ClipmapInt3 o = m.levels[l].origin;
        float (&lv)[4][4] = out.level[l];
        lv[0][0] = static_cast<float>((static_cast<double>(render_origin.x) - o.x * cell * 0.5) / cell);
        lv[0][1] = static_cast<float>((static_cast<double>(render_origin.y) - o.y * cell * 0.5) / cell);
        lv[0][2] = static_cast<float>((static_cast<double>(render_origin.z) - o.z * cell * 0.5) / cell);
        lv[0][3] = static_cast<float>(1.0 / cell);
        lv[1][0] = static_cast<float>(imod(o.x, m.n()) / 2); lv[1][1] = static_cast<float>(imod(o.y, m.n()) / 2); lv[1][2] = static_cast<float>(imod(o.z, m.n()) / 2); lv[1][3] = static_cast<float>(cell);
        const std::array<double, 6>& sh = m.shown[l];
        const double co[3] = {static_cast<double>(clipmap_floor_div(o.x, 2)), static_cast<double>(clipmap_floor_div(o.y, 2)), static_cast<double>(clipmap_floor_div(o.z, 2))};
        for (std::size_t k = 0; k < 3; ++k) { lv[2][k] = static_cast<float>(sh[k] - co[k]); lv[3][k] = static_cast<float>(sh[k + 3] - co[k]); }
        lv[2][3] = light_fade_share(static_cast<float>(m.fade[l]) / static_cast<float>(kClipmapFadeFrames));
        if (light) {
            const auto corner = [&](std::size_t k) {
                const auto& a = m.lit[l];
                return static_cast<float>(a[k] + 128 * a[k + 1] + 16384 * a[k + 2]);
            };
            lv[1][3] = corner(0);
            lv[3][3] = corner(3);
        }
        if (v[3] > v[0] && sh[3] > sh[0]) any = true;
    }
    out.header[3] = clipmap_header_word(m.params.levels, static_cast<std::uint32_t>(m.c()), part) | (loading() ? kClipmapLoading : 0u);
    if (!any) return 0;
    out.header[0] = m.device.bindless_index(m.tex[Impl::Sky]);
    out.header[1] = m.device.bindless_index(m.tex[Impl::Reach]);
    out.header[2] = light ? m.device.bindless_index(m.tex[Impl::Bounce]) : 0;
    return light ? m.device.bindless_index(m.tex[Impl::BounceDir]) : 0;
}

bool SceneClipmap::read_level(std::uint32_t level, Readback& out, std::string& error, bool surface) {
    Impl& m = *impl_;
    if (m.tier == SceneClipmapTier::Off || level >= m.params.levels) { error = "the clipmap is off or has no such level"; return false; }
    m.device.wait_idle();
    const std::uint32_t nn = m.params.voxels, cc = nn / 2, words = m.params.rays / 32;
    struct Part { Impl::Tex t; std::uint32_t w, h, d, z, texel; };
    const Part parts[] = {
        {Impl::Occ, nn / 16, nn, nn, level * nn, 4}, {Impl::Sdf, nn / 8, nn, nn, level * nn, 4}, {Impl::Reach, cc, cc, cc, level * cc, 4},
        {Impl::Mask, cc * words, cc, cc, level * cc, 4}, {Impl::Sky, cc, cc, cc, level * cc, 8}, {Impl::Direct, cc, cc, cc, level * cc, 8},
        {Impl::Bounce, cc, cc, cc, level * cc, 8}, {Impl::BounceDir, cc, cc, cc, level * cc, 4}, {Impl::Attr, cc, cc, cc, level * cc, 16},
    };
    std::vector<std::uint8_t> bytes[9];
    for (int i = 0; i < 9; ++i) {
        const Part& p = parts[i];
        if (!m.tex[p.t].valid() || (p.t == Impl::Attr && !surface)) continue;
        const std::uint32_t pitch = r::texture_copy_pitch(p.w * p.texel);
        r::BufferDesc bd;
        bd.size = static_cast<std::uint64_t>(pitch) * p.h * p.d;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "clipmap-readback";
        const r::BufferHandle rb = m.device.create_buffer(bd);
        r::CommandList* cl = m.device.create_command_list(r::QueueType::Graphics, "clipmap-readback");
        cl->begin();
        const r::TextureBarrier to[] = {{m.tex[p.t], m.state[p.t], r::ResourceState::CopySource, r::TextureRange{}}};
        cl->barrier(to, {});
        r::TextureRegion region;
        region.z = p.z; region.width = p.w; region.height = p.h; region.depth = p.d;
        cl->copy_texture_to_buffer(m.tex[p.t], region, rb, 0, pitch);
        const r::TextureBarrier back[] = {{m.tex[p.t], r::ResourceState::CopySource, r::ResourceState::ShaderRead, r::TextureRange{}}};
        cl->barrier(back, {});
        cl->end();
        r::CommandList* lists[] = {cl};
        m.device.wait(r::QueueType::Graphics, m.device.submit(r::QueueType::Graphics, lists));
        m.device.destroy_command_list(cl);
        m.state[p.t] = r::ResourceState::ShaderRead;
        const std::uint8_t* src = static_cast<const std::uint8_t*>(m.device.map(rb));
        if (src == nullptr) { m.device.destroy(rb); error = "clipmap readback did not map"; return false; }
        bytes[i].resize(static_cast<std::size_t>(p.w) * p.texel * p.h * p.d);
        for (std::uint32_t z = 0; z < p.d; ++z) for (std::uint32_t y = 0; y < p.h; ++y)
            std::memcpy(&bytes[i][(static_cast<std::size_t>(z) * p.h + y) * p.w * p.texel], src + (static_cast<std::size_t>(z) * p.h + y) * pitch, static_cast<std::size_t>(p.w) * p.texel);
        m.device.unmap(rb);
        m.device.destroy(rb);
    }
    out = Readback{};
    out.level = level; out.voxels = nn; out.cells = cc; out.rays = m.params.rays; out.origin = m.levels[level].origin;
    auto words32 = [](const std::vector<std::uint8_t>& b) { std::vector<std::uint32_t> w(b.size() / 4); if (!w.empty()) std::memcpy(w.data(), b.data(), w.size() * 4); return w; };
    auto words16 = [](const std::vector<std::uint8_t>& b) { std::vector<std::uint16_t> w(b.size() / 2); if (!w.empty()) std::memcpy(w.data(), b.data(), w.size() * 2); return w; };
    out.occupancy = words32(bytes[0]); out.distance = words32(bytes[1]); out.reach = words32(bytes[2]); out.masks = words32(bytes[3]);
    out.sky = words16(bytes[4]); out.direct = words16(bytes[5]); out.bounce = words16(bytes[6]); out.bounce_dir = std::move(bytes[7]); out.surface = words32(bytes[8]);
    return true;
}

std::vector<ClipmapMap> SceneClipmap::maps(Renderer& renderer) const {
    const Impl& m = *impl_;
    std::map<std::uint32_t, std::pair<std::set<std::uint32_t>, std::set<const MeshGeometry*>>> uses;
    for (const auto& [key, s] : m.sources) {
        if (s.dynamic) continue;
        const auto c = m.colours.find(MaterialStore::gpu_index(s.material));
        if (c == m.colours.end() || c->second.handle != s.material) continue;
        for (const std::uint32_t t : {c->second.colour.base_map, c->second.colour.emission_map}) {
            if (t == 0) continue;
            uses[t].first.insert(s.material);
            uses[t].second.insert(s.src.geometry.get());
        }
    }
    std::vector<ClipmapMap> out;
    for (const auto& [t, u] : uses) {
        ClipmapMap e;
        e.texture = t;
        e.key = std::string(renderer.textures().key_of(t));
        const TextureMean mean = renderer.textures().mean(t);
        e.mean = {mean.rgba[0], mean.rgba[1], mean.rgba[2], mean.rgba[3]};
        e.has_mean = mean.known;
        e.materials = static_cast<std::uint32_t>(u.first.size());
        e.meshes = static_cast<std::uint32_t>(u.second.size());
        out.push_back(std::move(e));
    }
    return out;
}

bool SceneClipmap::digest(std::uint64_t& out, std::string& error) {
    Impl& m = *impl_;
    out = 0;
    for (std::uint32_t l = 0; l < m.params.levels; ++l) {
        Readback rb;
        if (!read_level(l, rb, error)) return false;
        // window order: the toroidal textures read from the window's origin, so equal content hashes equal wherever the window sits
        const std::int32_t nn = static_cast<std::int32_t>(rb.voxels), cc = static_cast<std::int32_t>(rb.cells);
        const std::int32_t wx = imod(rb.origin.x, nn), wy = imod(rb.origin.y, nn), wz = imod(rb.origin.z, nn);
        std::vector<std::uint32_t> ordered;
        ordered.reserve(rb.occupancy.size() + rb.distance.size() + rb.reach.size() + rb.masks.size() + rb.sky.size() / 2);
        for (std::int32_t z = 0; z < nn; ++z) for (std::int32_t y = 0; y < nn; ++y) {
            for (std::int32_t x = 0; x < nn / 16; ++x) ordered.push_back(rb.occupancy[static_cast<std::size_t>((imod(z + wz, nn) * nn + imod(y + wy, nn)) * (nn / 16) + imod(x + wx / 16, nn / 16))]);
            for (std::int32_t x = 0; x < nn / 8; ++x) ordered.push_back(rb.distance[static_cast<std::size_t>((imod(z + wz, nn) * nn + imod(y + wy, nn)) * (nn / 8) + imod(x + wx / 8, nn / 8))]);
        }
        const std::int32_t words = static_cast<std::int32_t>(rb.rays / 32);
        for (std::int32_t z = 0; z < cc; ++z) for (std::int32_t y = 0; y < cc; ++y) for (std::int32_t x = 0; x < cc; ++x) {
            const std::size_t at = static_cast<std::size_t>((imod(z + wz / 2, cc) * cc + imod(y + wy / 2, cc)) * cc + imod(x + wx / 2, cc));
            ordered.push_back(rb.reach[at]);
            for (std::int32_t w = 0; w < words; ++w) ordered.push_back(rb.masks[at * static_cast<std::size_t>(words) + static_cast<std::size_t>(w)]);
            // the L1 of every round, which the masks of the first round do not show
            ordered.push_back(static_cast<std::uint32_t>(rb.sky[at * 4]) | static_cast<std::uint32_t>(rb.sky[at * 4 + 1]) << 16);
            ordered.push_back(static_cast<std::uint32_t>(rb.sky[at * 4 + 2]) | static_cast<std::uint32_t>(rb.sky[at * 4 + 3]) << 16);
        }
        const std::int32_t origin[3] = {rb.origin.x, rb.origin.y, rb.origin.z};
        out = core::hash_combine(out, core::xxh64(origin, sizeof origin, l));
        out = core::hash_combine(out, core::xxh64(ordered.data(), ordered.size() * 4, l));
    }
    return true;
}

bool SceneClipmap::light_digest(std::uint64_t& out, std::string& error) {
    Impl& m = *impl_;
    out = 0;
    if (!m.light_textures) { error = "the clipmap holds no light: gi.bounce is off"; return false; }
    for (std::uint32_t l = 0; l < m.params.levels; ++l) {
        Readback rb;
        if (!read_level(l, rb, error)) return false;
        const std::int32_t nn = static_cast<std::int32_t>(rb.voxels), cc = static_cast<std::int32_t>(rb.cells);
        const std::int32_t wx = imod(rb.origin.x, nn), wy = imod(rb.origin.y, nn), wz = imod(rb.origin.z, nn);
        std::vector<std::uint16_t> ordered;
        ordered.reserve(rb.direct.size() + rb.bounce.size() + rb.bounce_dir.size());
        // window order, and only the cells a reader takes: what lies outside the light box is not light
        const std::array<std::int32_t, 6>& box = stats_.lit[l];
        for (std::int32_t z = box[2]; z < box[5]; ++z) for (std::int32_t y = box[1]; y < box[4]; ++y) for (std::int32_t x = box[0]; x < box[3]; ++x) {
            const std::size_t at = static_cast<std::size_t>((imod(z + wz / 2, cc) * cc + imod(y + wy / 2, cc)) * cc + imod(x + wx / 2, cc));
            for (std::size_t k = 0; k < 4; ++k) { ordered.push_back(rb.direct[at * 4 + k]); ordered.push_back(rb.bounce[at * 4 + k]); ordered.push_back(rb.bounce_dir[at * 4 + k]); }
        }
        const std::int32_t origin[3] = {rb.origin.x, rb.origin.y, rb.origin.z};
        out = core::hash_combine(out, core::xxh64(origin, sizeof origin, l));
        out = core::hash_combine(out, core::xxh64(box.data(), sizeof(std::int32_t) * 6, l));
        out = core::hash_combine(out, core::xxh64(ordered.data(), ordered.size() * 2, l));
    }
    return true;
}

void SceneClipmap::owe_light_walks() noexcept { impl_->light_forced = true; }

std::array<std::int32_t, 6> clipmap_light_box(const std::array<std::int32_t, 6>& last, const std::array<std::int32_t, 6>& window, const std::function<bool(const ClipmapInt3&)>& lit) {
    std::array<std::int32_t, 6> box{};
    for (std::size_t k = 0; k < 3; ++k) {
        box[k] = std::max(last[k], window[k]);
        box[k + 3] = std::min(last[k + 3], window[k + 3]);
    }
    for (std::size_t k = 0; k < 3; ++k) if (box[k + 3] <= box[k]) return {};
    const std::int32_t cb = static_cast<std::int32_t>(kClipmapCellsPerBrick);
    const auto slab_lit = [&](const std::array<std::int32_t, 6>& s) {
        for (std::int32_t z = clipmap_floor_div(s[2], cb); z * cb < s[5]; ++z) for (std::int32_t y = clipmap_floor_div(s[1], cb); y * cb < s[4]; ++y)
            for (std::int32_t x = clipmap_floor_div(s[0], cb); x * cb < s[3]; ++x) if (!lit(ClipmapInt3{x, y, z})) return false;
        return true;
    };
    for (bool grew = true; grew;) {
        grew = false;
        for (std::size_t k = 0; k < 3; ++k) {
            if (box[k] > window[k]) {
                std::array<std::int32_t, 6> s = box;
                s[k + 3] = box[k];
                s[k] = box[k] - cb;
                if (slab_lit(s)) { box[k] -= cb; grew = true; }
            }
            if (box[k + 3] < window[k + 3]) {
                std::array<std::int32_t, 6> s = box;
                s[k] = box[k + 3];
                s[k + 3] = box[k + 3] + cb;
                if (slab_lit(s)) { box[k + 3] += cb; grew = true; }
            }
        }
    }
    return box;
}

bool SceneClipmap::trace_rays(std::span<const ClipmapRay> rays, std::string& error) {
    Impl& m = *impl_;
    if (m.tier == SceneClipmapTier::Off) { error = "the clipmap is off"; return false; }
    if (rays.empty() || rays.size() > kClipmapProbeRays) { error = "trace_rays takes 1 to " + std::to_string(kClipmapProbeRays) + " rays"; return false; }
    for (const ClipmapRay& ray : rays) {
        // the square a float normalises with: zero, too small, too large or no number gives no direction
        const float square = ray.direction[0] * ray.direction[0] + ray.direction[1] * ray.direction[1] + ray.direction[2] * ray.direction[2];
        if (!std::isnormal(square)) { error = "a ray has no direction: its length is zero or none a float normalises"; return false; }
    }
    // results nobody read are gone: the next ray_results answers for these rays alone
    if (m.probe_readback.valid()) { m.device.destroy(m.probe_readback); m.probe_readback = {}; }
    m.probe_traced = 0;
    m.probe_queue.assign(rays.begin(), rays.end());
    return true;
}

bool SceneClipmap::ray_results(std::vector<ClipmapRayResult>& out, std::string& error) {
    Impl& m = *impl_;
    out.clear();
    if (m.probe_family.build.done() && !m.probe_family.ok) { error = "no rays were traced: " + m.probe_family.error; return false; }
    if (!m.probe_readback.valid() || m.probe_traced == 0) { error = "no rays were traced: trace_rays queues them for the next frame that records the clipmap"; return false; }
    m.device.wait_idle();
    const float* words = static_cast<const float*>(m.device.map(m.probe_readback));
    if (words == nullptr) { error = "the rays' readback did not map"; return false; }
    out.resize(m.probe_traced);
    for (std::uint32_t i = 0; i < m.probe_traced; ++i) {
        const float* w = words + static_cast<std::size_t>(i) * 8;
        ClipmapRayResult& r0 = out[i];
        r0.radiance = {w[0], w[1], w[2]};
        r0.distance = w[3];
        const std::uint32_t code = static_cast<std::uint32_t>(w[4] + 0.5f);
        r0.outcome = code <= static_cast<std::uint32_t>(ClipmapRayOutcome::Solid) ? static_cast<ClipmapRayOutcome>(code) : ClipmapRayOutcome::Outside;
        r0.level = static_cast<std::uint32_t>(w[5] + 0.5f);
    }
    m.device.unmap(m.probe_readback);
    m.device.destroy(m.probe_readback);
    m.probe_readback = {};
    m.probe_traced = 0;
    return true;
}

bool scene_clipmap_capable(const r::Capabilities& caps) noexcept { return caps.compute && caps.storage_textures && caps.binding != r::BindingModel::TextureSlots; }

bool Renderer::no_clipmap(const RenderSettings& settings) const noexcept {
    if (census_running_) return census_no_clipmap_;
    if (scene_clipmap_ != nullptr || (settings.scene_clipmap != SceneClipmapTier::Off && (lookup_listed_ || dynamic_gi_on(settings)))) return false;
    return scene_clipmap_capable(device_.capabilities()) && !census_asked_lookup_;
}

namespace {
bool clipmap_formats_ok(const r::Device& device) {
    const r::Capabilities& caps = device.capabilities();
    if (caps.backend == r::Backend::Null || !caps.compute || !caps.storage_textures) return false;
    const r::Format need[] = {r::Format::R32Uint, r::Format::RGBA32Uint, r::Format::RGBA8Unorm, r::Format::RGBA16Float};
    for (const r::Format f : need) if (!device.supports_format(f, r::TextureUsage::Storage | r::TextureUsage::Sampled)) return false;
    return true;
}

void census(Renderer& renderer) {
    r::Device& dev = renderer.device();
    if (!scene_clipmap_capable(dev.capabilities())) return;
    for (int i = 0; i < kPasses; ++i) (void)renderer.ask_shader(kShaders[i], kEntries[i], r::ShaderStage::Compute, {}, {});
    (void)renderer.ask_fullscreen("scene_clipmap_view.slang", "fsClipmapView");
    renderer.flush_census_shaders();
    if (!clipmap_formats_ok(dev)) return;
    struct Part { int first, count; const char* name; const char* off; };
    for (const Part& part : {Part{0, kLightFirstPass, "scene_clipmap", "gi.scene_clipmap off"}, Part{kLightFirstPass, kLightPasses, "scene_clipmap_light", "gi.bounce off"}, Part{kProbePass, 1, "scene_clipmap_probe", "no rays traced"}}) {
        std::vector<r::ComputeEntryNeeds> needs(static_cast<std::size_t>(part.count));
        bool compiled = true;
        for (int i = part.first; i < part.first + part.count && compiled; ++i) {
            const shaders::CompileResult res = shaders::compile(shader_request(dev, kShaders[i], kEntries[i], r::ShaderStage::Compute, {}, {}, std::source_location::current()));
            compiled = res.ok;
            std::uint32_t tg[3] = {1, 1, 1};
            if (res.threadgroup.size() == 3) for (int k = 0; k < 3; ++k) tg[k] = res.threadgroup[static_cast<std::size_t>(k)];
            needs[static_cast<std::size_t>(i - part.first)] = r::compute_entry_needs(kEntries[i], res.compute_storage_buffers, res.compute_storage_images, tg, res.shared_memory_bytes);
        }
        if (!compiled || !r::compute_family_supported(dev.capabilities(), part.name, needs, part.off, "renderer")) {
            if (part.first == 0) return;
            continue;
        }
        std::string error;
        for (int i = part.first; i < part.first + part.count; ++i) {
            Renderer::Shader sh;
            if (!build_shader(dev, kShaders[i], kEntries[i], r::ShaderStage::Compute, sh, error)) continue;
            r::ComputePipelineDesc cd;
            cd.compute = sh.object.get();
            cd.name = kEntries[i];
            const r::PipelineHandle p = dev.create_compute_pipeline(cd);
            if (p.valid()) dev.destroy(p);
        }
    }
}
[[maybe_unused]] const bool g_census = (register_shader_census(&census), true);
}  // namespace

bool settle_clipmap(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::uint32_t limit, std::uint32_t& frames, std::string& error) {
    std::vector<std::uint8_t> img;
    for (frames = 0; frames < limit; ++frames) {
        if (SceneClipmap* c = renderer.scene_clipmap()) c->set_catch_up(true);
        world.advance_tick();
        const bool ok = renderer.render_to_image(world, settings, img, error);
        SceneClipmap* c = renderer.scene_clipmap();
        if (c != nullptr) c->set_catch_up(false);
        if (!ok) return false;
        if (c == nullptr || c->tier() == SceneClipmapTier::Off || c->stats().settled) { ++frames; return true; }
    }
    const SceneClipmapStats& st = renderer.scene_clipmap()->stats();
    error = "the clipmap did not settle in " + std::to_string(limit) + " frames: " + std::to_string(st.bricks_pending) + " bricks pending, " + std::to_string(st.pending_tasks) + " trace regions, " +
            std::to_string(st.refresh_rows) + " refresh rows, " + std::to_string(st.windows_moving) + " windows moving";
    return false;
}

bool start_still(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::string& error) {
    std::uint32_t frames = 0;
    if (!settle_clipmap(renderer, world, settings, 900, frames, error)) return false;
    renderer.reset_history();
    return true;
}

}  // namespace jage::renderer
