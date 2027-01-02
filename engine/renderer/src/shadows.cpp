// source: own, manual 15 "Shadow levels"

// Shadow views: clipmap levels per directional light, one view per spot, six per point, tiles of one R32F atlas.
#include <algorithm>
#include <array>
#include <chrono>
#include <vector>
#include <limits>
#include <memory>
#include <optional>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/shaders/compiler.hpp"
#include "cull_stage.hpp"
#include "local_shadows.hpp"
#include "shadow_atlas.hpp"
#include "shader_internal.hpp"
#include "sun_cells.hpp"

namespace jage::renderer {
namespace r = rhi;

namespace {
schema::Vec3 sub(const schema::Vec3& a, const schema::Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
schema::Vec3 mul(const schema::Vec3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float len(const schema::Vec3& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
schema::Vec3 up_for(const schema::Vec3& dir) { return std::fabs(dir.y) < 0.99f ? schema::Vec3{0, 1, 0} : schema::Vec3{1, 0, 0}; }
using sun_cells::vdot;
schema::Vec3 vcross(const schema::Vec3& a, const schema::Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

// Positions far from the world origin: the shadow views are built in double and handed on relative to an anchor near them.
struct D3 { double x = 0, y = 0, z = 0; };
double dbl(float v) { return static_cast<double>(v); }
D3 dadd(const D3& a, const D3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 dmul(const schema::Vec3& a, double s) { return {dbl(a.x) * s, dbl(a.y) * s, dbl(a.z) * s}; }
double ddot(const D3& a, const schema::Vec3& b) { return a.x * dbl(b.x) + a.y * dbl(b.y) + a.z * dbl(b.z); }
D3 dpoint(const Mat4& m, const schema::Vec3& p) {
    auto row = [&](int r) { return dbl(m.at(r, 0)) * dbl(p.x) + dbl(m.at(r, 1)) * dbl(p.y) + dbl(m.at(r, 2)) * dbl(p.z) + dbl(m.at(r, 3)); };
    return {row(0), row(1), row(2)};
}
schema::Vec3 to_float(const D3& a) { return {static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)}; }
// Mat4::look_at from `eye` along the unit `forward`, its translation taken relative to `anchor`.
Mat4 view_from(const D3& eye, const schema::Vec3& forward, const schema::Vec3& up, const schema::Vec3& anchor) {
    schema::Vec3 s = vcross(forward, up);
    s = mul(s, 1.0f / std::max(len(s), 1e-9f));
    const schema::Vec3 u = vcross(s, forward);
    const D3 e{eye.x - dbl(anchor.x), eye.y - dbl(anchor.y), eye.z - dbl(anchor.z)};
    Mat4 r;
    r.at(0, 0) = s.x; r.at(0, 1) = s.y; r.at(0, 2) = s.z; r.at(0, 3) = static_cast<float>(-ddot(e, s));
    r.at(1, 0) = u.x; r.at(1, 1) = u.y; r.at(1, 2) = u.z; r.at(1, 3) = static_cast<float>(-ddot(e, u));
    r.at(2, 0) = -forward.x; r.at(2, 1) = -forward.y; r.at(2, 2) = -forward.z; r.at(2, 3) = static_cast<float>(ddot(e, forward));
    return r;
}

// A level's receiver volume down the light: its corners' convex outline across the light and its farthest depth along it;
// a caster reaches it when its sphere overlaps the outline and part of it lies nearer the light than that depth.
struct ReceiverHull {
    schema::Vec3 right{}, up{}, dir{};
    float far_depth = 0;
    std::vector<std::array<float, 2>> outline;  // counter-clockwise
    explicit ReceiverHull(const ShadowView& v) {
        dir = v.forward;
        right = vcross(dir, up_for(dir));
        right = mul(right, 1.0f / std::max(len(right), 1e-6f));
        up = vcross(right, dir);
        std::vector<std::array<float, 2>> pts;
        far_depth = -std::numeric_limits<float>::max();
        for (const schema::Vec3& c : v.receivers) { pts.push_back({vdot(c, right), vdot(c, up)}); far_depth = std::max(far_depth, vdot(c, dir)); }
        std::sort(pts.begin(), pts.end());
        auto turn = [](const std::array<float, 2>& o, const std::array<float, 2>& a, const std::array<float, 2>& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); };
        std::vector<std::array<float, 2>> hull(2 * pts.size());
        std::size_t k = 0;
        for (std::size_t i = 0; i < pts.size(); ++i) { while (k >= 2 && turn(hull[k - 2], hull[k - 1], pts[i]) <= 0) --k; hull[k++] = pts[i]; }
        for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i) { while (k >= t && turn(hull[k - 2], hull[k - 1], pts[i - 1]) <= 0) --k; hull[k++] = pts[i - 1]; }
        hull.resize(k > 1 ? k - 1 : k);
        outline = std::move(hull);
    }
    // A caster's world box: its corners across the light against the outline (separating axes), its nearest depth against the far one.
    [[nodiscard]] bool reaches_box(const float lo[4], const float hi[4], float margin) const {
        float x0 = std::numeric_limits<float>::max(), x1 = -x0, y0 = x0, y1 = -x0, near_depth = x0;
        for (int k = 0; k < 8; ++k) {
            const schema::Vec3 c{(k & 1) ? hi[0] : lo[0], (k & 2) ? hi[1] : lo[1], (k & 4) ? hi[2] : lo[2]};
            const float px = vdot(c, right), py = vdot(c, up);
            x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
            near_depth = std::min(near_depth, vdot(c, dir));
        }
        if (near_depth - margin > far_depth) return false;
        if (outline.size() < 3) return true;
        float hx0 = std::numeric_limits<float>::max(), hx1 = -hx0, hy0 = hx0, hy1 = -hx0;
        for (const auto& q : outline) { hx0 = std::min(hx0, q[0]); hx1 = std::max(hx1, q[0]); hy0 = std::min(hy0, q[1]); hy1 = std::max(hy1, q[1]); }
        if (x0 - margin > hx1 || x1 + margin < hx0 || y0 - margin > hy1 || y1 + margin < hy0) return false;
        for (std::size_t i = 0; i < outline.size(); ++i) {
            const auto& a = outline[i];
            const auto& b = outline[(i + 1) % outline.size()];
            // the edge's outward normal (counter-clockwise outline): the box wholly past it is separated
            const float nx = b[1] - a[1], ny = a[0] - b[0];
            const float nl = std::sqrt(nx * nx + ny * ny);
            if (nl < 1e-9f) continue;
            const float base = (nx * a[0] + ny * a[1]) / nl;
            const float lowest = std::min({nx * x0 + ny * y0, nx * x1 + ny * y0, nx * x0 + ny * y1, nx * x1 + ny * y1}) / nl;
            if (lowest - margin > base) return false;
        }
        return true;
    }
    [[nodiscard]] bool reaches(const schema::Vec3& centre, float radius) const {
        if (vdot(centre, dir) - radius > far_depth) return false;  // wholly beyond the volume, away from the light
        if (outline.size() < 3) return true;
        const float px = vdot(centre, right), py = vdot(centre, up);
        bool inside = true;
        float nearest = std::numeric_limits<float>::max();
        for (std::size_t i = 0; i < outline.size(); ++i) {
            const auto& a = outline[i];
            const auto& b = outline[(i + 1) % outline.size()];
            const float ex = b[0] - a[0], ey = b[1] - a[1];
            if (ex * (py - a[1]) - ey * (px - a[0]) < 0) inside = false;
            const float t = std::clamp(((px - a[0]) * ex + (py - a[1]) * ey) / std::max(ex * ex + ey * ey, 1e-12f), 0.0f, 1.0f);
            const float dx = px - (a[0] + t * ex), dy = py - (a[1] + t * ey);
            nearest = std::min(nearest, dx * dx + dy * dy);
        }
        return inside || nearest <= radius * radius;
    }
};

// A shadow view's words for the cull stage: its planes, anchor and filter reach, the receivers' frame, outline box and unit edge normals.
void shadow_view_words(const Frustum& f, const ReceiverHull* hull, float margin, const schema::Vec3& anchor, std::uint32_t* w) {
    const auto put = [&](std::uint32_t i, float v) { w[i] = std::bit_cast<std::uint32_t>(v); };
    for (std::uint32_t p = 0; p < 6; ++p) for (std::uint32_t k = 0; k < 4; ++k) put(cull::kVPlanes + p * 4 + k, f.planes[p][k]);
    put(cull::kVAnchor, anchor.x); put(cull::kVAnchor + 1, anchor.y); put(cull::kVAnchor + 2, anchor.z);
    put(cull::kVMargin, margin);
    w[cull::kVReceivers] = hull != nullptr ? 1u : 0u;
    if (hull == nullptr) return;
    put(cull::kVRight, hull->right.x); put(cull::kVRight + 1, hull->right.y); put(cull::kVRight + 2, hull->right.z);
    put(cull::kVUp, hull->up.x); put(cull::kVUp + 1, hull->up.y); put(cull::kVUp + 2, hull->up.z);
    put(cull::kVDir, hull->dir.x); put(cull::kVDir + 1, hull->dir.y); put(cull::kVDir + 2, hull->dir.z);
    put(cull::kVFar, hull->far_depth);
    const std::size_t n = std::min<std::size_t>(hull->outline.size(), cull::kMaxEdges);
    w[cull::kVEdges] = static_cast<std::uint32_t>(n);
    float hx0 = std::numeric_limits<float>::max(), hx1 = -hx0, hy0 = hx0, hy1 = -hx0;
    for (const auto& q : hull->outline) { hx0 = std::min(hx0, q[0]); hx1 = std::max(hx1, q[0]); hy0 = std::min(hy0, q[1]); hy1 = std::max(hy1, q[1]); }
    put(cull::kVHull, hx0); put(cull::kVHull + 1, hx1); put(cull::kVHull + 2, hy0); put(cull::kVHull + 3, hy1);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& a = hull->outline[i];
        const auto& b = hull->outline[(i + 1) % hull->outline.size()];
        const float nx = b[1] - a[1], ny = a[0] - b[0], nl = std::sqrt(nx * nx + ny * ny);
        const std::uint32_t at = cull::kVEdge + static_cast<std::uint32_t>(i) * 4;
        // a degenerate edge separates nothing
        if (nl < 1e-9f) { put(at, 0.0f); put(at + 1, 0.0f); put(at + 2, 3.4e38f); continue; }
        const float ux = nx / nl, uy = ny / nl;
        put(at, ux); put(at + 1, uy); put(at + 2, ux * a[0] + uy * a[1]);
    }
}

// shelf allocation of square tiles in the atlas, largest first
std::uint32_t morton_even(std::uint64_t c) {
    std::uint64_t v = c & 0x5555555555555555ull;
    v = (v | (v >> 1)) & 0x3333333333333333ull;
    v = (v | (v >> 2)) & 0x0F0F0F0F0F0F0F0Full;
    v = (v | (v >> 4)) & 0x00FF00FF00FF00FFull;
    v = (v | (v >> 8)) & 0x0000FFFF0000FFFFull;
    v = (v | (v >> 16)) & 0x00000000FFFFFFFFull;
    return static_cast<std::uint32_t>(v);
}

// Power-of-two tiles, largest first, along the Z-order curve of a power-of-two side: they fit exactly when their area does.
bool pack_tiles(std::vector<ShadowView>& views, std::uint32_t side, std::vector<std::size_t>& order) {
    order.resize(views.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return views[a].size != views[b].size ? views[a].size > views[b].size : a < b; });
    std::uint64_t cursor = 0;
    for (const std::size_t i : order) {
        const std::uint64_t size = views[i].size;
        if (size == 0 || size > side || cursor + size * size > static_cast<std::uint64_t>(side) * side) return false;
        views[i].x = morton_even(cursor);
        views[i].y = morton_even(cursor >> 1);
        cursor += size * size;
    }
    return true;
}

// A part of the sun cache's work: its CPU time adds to RenderStats::sun_shadow_cache_ms, and it is a profiler zone of its name
class SunCacheTime {
public:
    SunCacheTime(double& total, std::string_view name) noexcept : total_(total), zone_(name, "renderer"), start_(std::chrono::steady_clock::now()) {}
    ~SunCacheTime() { total_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count(); }
    SunCacheTime(const SunCacheTime&) = delete;
    SunCacheTime& operator=(const SunCacheTime&) = delete;
private:
    double& total_;
    core::ScopedZone zone_;
    std::chrono::steady_clock::time_point start_;
};

std::uint32_t floor_pow2(std::uint32_t v) {
    std::uint32_t p = 1;
    while (p * 2 <= v) p *= 2;
    return p;
}

using sun_cells::LevelCells;
using sun_cells::column_of;
using sun_cells::finite_box;

// A moving tile's axes: a level's turned about the light by the golden slope, so no upright caster runs along its texels.
constexpr float kMovingCos = 0.850650808f, kMovingSin = 0.525731112f;

// Snap and recover the same world texel when a flat scene changes its local origin.
D3 moving_anchor(const ShadowView& level, const core::Vec3d& origin) {
    const auto& c = level.sphere_centre;
    return {origin.x + dbl(c.x), origin.y + dbl(c.y), origin.z + dbl(c.z)};
}

constexpr float kMovingGuardTexels = 13;   // round what the tile holds: the widest blocker search, its texel block and the snap
constexpr float kMovingPenumbraTexels = 8;  // the widest penumbra's radius: one block of the near map (lighting.slang shadow_moving_penumbra)
// its texel in pixels at the nearest and the farthest moving caster: the filter is 0.6 of a pixel wide in at most 7 and 8 texels (shadow_moving_penumbra)
constexpr float kMovingNearPixels = 0.085f, kMovingFarPixels = 0.075f;
constexpr float kMovingFixedPixels[4] = {0.5f, 0.5f, 0.35f, 0.35f};  // without that filter: a fixed kernel stays wider than a pixel
constexpr std::uint32_t kSunDropFrames = 32;  // the casters at rest are looked through once in so many frames
constexpr std::size_t kSunDropCasters = 8;

// The square across the light that a level's moving tile has to hold: the moving casters over the level's receivers, relative to the level's centre.
struct MovingFit {
    schema::Vec3 u{}, v{}, centre{};
    schema::Vec3 eye{};      // relative to the level's centre too
    float from[2] = {0, 0}, to[2] = {0, 0}, lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
    float near2 = 1e30f, far2 = 0, tall = 0;  // the nearest and the farthest caster's squared distance from the eye, the tallest one's height
    struct Shape { float at[2], axis[3][2]; };  // a caster's box across the light: its middle and its three half edges
    std::vector<Shape> shapes;
    MovingFit(const ShadowView& level, const schema::Vec3& right, const schema::Vec3& up, const schema::Vec3 (&receivers)[8], const schema::Vec3& at = {}) : centre(level.sphere_centre), eye(sub(at, level.sphere_centre)) {
        u = {right.x * kMovingCos + up.x * kMovingSin, right.y * kMovingCos + up.y * kMovingSin, right.z * kMovingCos + up.z * kMovingSin};
        v = {up.x * kMovingCos - right.x * kMovingSin, up.y * kMovingCos - right.y * kMovingSin, up.z * kMovingCos - right.z * kMovingSin};
        const float r = level.sphere_radius;
        for (int k = 0; k < 2; ++k) {
            float a = 1e30f, b = -1e30f;
            for (const schema::Vec3& q : receivers) { const float d = vdot(q, k == 0 ? u : v); a = std::min(a, d); b = std::max(b, d); }
            from[k] = std::clamp(a, -r, r); to[k] = std::clamp(b, -r, r);
        }
    }
    void add(const local_shadows::Box& b) {
        if (!finite_box(b)) { lo[0] = from[0]; lo[1] = from[1]; hi[0] = to[0]; hi[1] = to[1]; near2 = 0; shapes.push_back({{(from[0] + to[0]) / 2, (from[1] + to[1]) / 2}, {{(to[0] - from[0]) / 2, 0}, {0, (to[1] - from[1]) / 2}, {0, 0}}}); return; }
        const schema::Vec3 c{(b.lo.x + b.hi.x) * 0.5f - centre.x, (b.lo.y + b.hi.y) * 0.5f - centre.y, (b.lo.z + b.hi.z) * 0.5f - centre.z};
        const schema::Vec3 e{(b.hi.x - b.lo.x) * 0.5f, (b.hi.y - b.lo.y) * 0.5f, (b.hi.z - b.lo.z) * 0.5f};
        float a[2], z[2];
        for (int k = 0; k < 2; ++k) {
            const schema::Vec3& w = k == 0 ? u : v;
            const float p = vdot(c, w), x = std::fabs(e.x * w.x) + std::fabs(e.y * w.y) + std::fabs(e.z * w.z);
            if (p + x < from[k] || p - x > to[k]) return;
            a[k] = std::max(p - x, from[k]); z[k] = std::min(p + x, to[k]);
        }
        for (int k = 0; k < 2; ++k) { lo[k] = std::min(lo[k], a[k]); hi[k] = std::max(hi[k], z[k]); }
        shapes.push_back({{vdot(c, u), vdot(c, v)}, {{e.x * u.x, e.x * v.x}, {e.y * u.y, e.y * v.y}, {e.z * u.z, e.z * v.z}}});
        const schema::Vec3 past{std::max(std::fabs(c.x - eye.x) - e.x, 0.0f), std::max(std::fabs(c.y - eye.y) - e.y, 0.0f), std::max(std::fabs(c.z - eye.z) - e.z, 0.0f)};
        near2 = std::min(near2, vdot(past, past));
        far2 = std::max(far2, vdot(sub(c, eye), sub(c, eye)));
        tall = std::max(tall, 2 * e.y);
    }
    [[nodiscard]] bool empty() const { return lo[0] > hi[0]; }
    [[nodiscard]] float extent() const { return empty() ? 0.0f : std::max(hi[0] - lo[0], hi[1] - lo[1]) / 2; }
    // The cells of a square of `half` round (`mid_u`, `mid_v`) that a caster's outline with `margin` meets: columns along u, rows along v.
    void cells(float half, float mid_u, float mid_v, float margin, MovingCells& rows) const {
        rows.fill(0);
        const float left = mid_u - half, low = mid_v - half, side = 2 * half / static_cast<float>(kMovingCells);
        const auto cell = [&](float x) { return std::clamp(core::saturate_cast<int>(std::floor(x / side)), 0, static_cast<int>(kMovingCells) - 1); };
        for (const Shape& q : shapes) {
            const float tall_v = std::fabs(q.axis[0][1]) + std::fabs(q.axis[1][1]) + std::fabs(q.axis[2][1]) + margin;
            for (int r = cell(q.at[1] - tall_v - low), last = cell(q.at[1] + tall_v - low); r <= last; ++r) {
                const float b0 = low + static_cast<float>(r) * side - margin, b1 = b0 + side + 2 * margin;
                float x0 = 1e30f, x1 = -1e30f;
                // the outline's edges are edges of the box: the row's ends lie on the twelve, cut to its band
                for (int k = 0; k < 12; ++k) {
                    const int along = k / 4, o = (along + 1) % 3, p = (along + 2) % 3;
                    const float so = (k & 1) != 0 ? 1.0f : -1.0f, sp = (k & 2) != 0 ? 1.0f : -1.0f;
                    const float mu = q.at[0] + so * q.axis[o][0] + sp * q.axis[p][0], mv = q.at[1] + so * q.axis[o][1] + sp * q.axis[p][1];
                    const float du = q.axis[along][0], dv = q.axis[along][1];
                    float t0 = -1, t1 = 1;
                    if (std::fabs(dv) > 1e-6f) { const float a = (b0 - mv) / dv, b = (b1 - mv) / dv; t0 = std::max(t0, std::min(a, b)); t1 = std::min(t1, std::max(a, b)); }
                    else if (mv < b0 || mv > b1) continue;
                    if (t0 > t1) continue;
                    x0 = std::min({x0, mu + du * t0, mu + du * t1}); x1 = std::max({x1, mu + du * t0, mu + du * t1});
                }
                if (x0 > x1) continue;
                for (int c = cell(x0 - margin - left), end = cell(x1 + margin - left); c <= end; ++c) rows[static_cast<std::size_t>(2 * r + c / 24)] |= 1u << static_cast<std::uint32_t>(c % 24);
            }
        }
    }
};

// The smallest quarter octave of a metre that holds `need`, the kept one while the need lies within half an octave under it.
float quarter_octave(float need, float kept) {
    static constexpr float kQuarterOctave[4] = {1.0f, 1.18920712f, 1.41421356f, 1.68179283f};
    if (kept > 0 && need <= kept && need * kQuarterOctave[2] > kept) return kept;
    float step = 0;
    for (int e = -4; e < 24 && step < need; ++e) for (const float q : kQuarterOctave) { step = std::ldexp(q, e); if (step >= need) break; }
    return step;
}

// A dirty rect of a sun level's tile: columns [c0, c1) and rows [r0, r1).
struct SunRect { std::uint32_t c0 = 0, c1 = 0, r0 = 0, r1 = 0; };
// the straight edge's step search: up to 32 texels beside the 7x7 tent's footprint (lighting.slang shadow_edge_step)
constexpr float kStraightEdgeSearchTexels = 36.0f;
constexpr std::size_t kSunRects = 4;
constexpr std::size_t kSunRectBoxes = 64;  // more boxes reaching a level become their bounds as they come: merge_sun_rects scans at most this many

// The texels a box's shadow can write in a level's tile: its corners through the level's projection, padded by the filter's reach and a texel.
bool sun_rect_of(const ShadowView& v, const local_shadows::Box& b, SunRect& out) {
    float x0 = 3.4e38f, x1 = -3.4e38f, y0 = 3.4e38f, y1 = -3.4e38f;
    for (int k = 0; k < 8; ++k) {
        const float p[3] = {((k & 1) != 0 ? b.hi.x : b.lo.x) - v.sphere_centre.x, ((k & 2) != 0 ? b.hi.y : b.lo.y) - v.sphere_centre.y, ((k & 4) != 0 ? b.hi.z : b.lo.z) - v.sphere_centre.z};
        const Mat4& m = v.view_projection;
        const float x = ((m.at(0, 0) * p[0] + m.at(0, 1) * p[1]) + m.at(0, 2) * p[2]) + m.at(0, 3);
        const float y = ((m.at(1, 0) * p[0] + m.at(1, 1) * p[1]) + m.at(1, 2) * p[2]) + m.at(1, 3);
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    const float size = static_cast<float>(v.size), pad = static_cast<float>(v.filter) + 4.0f;
    const float c0 = std::floor((x0 + 1) * 0.5f * size) - pad, c1 = std::ceil((x1 + 1) * 0.5f * size) + pad;
    const float r0 = std::floor((1 - y1) * 0.5f * size) - pad, r1 = std::ceil((1 - y0) * 0.5f * size) + pad;
    if (!(c1 > 0 && r1 > 0 && c0 < size && r0 < size)) return false;
    out.c0 = core::saturate_cast<std::uint32_t>(std::clamp(c0, 0.0f, size)); out.c1 = core::saturate_cast<std::uint32_t>(std::clamp(c1, 0.0f, size));
    out.r0 = core::saturate_cast<std::uint32_t>(std::clamp(r0, 0.0f, size)); out.r1 = core::saturate_cast<std::uint32_t>(std::clamp(r1, 0.0f, size));
    return out.c1 > out.c0 && out.r1 > out.r0;
}

// Rects that overlap or touch become one; more than kSunRects become their bounds. False when they cover more than half the tile: it draws whole.
bool merge_sun_rects(std::vector<SunRect>& rects, std::uint32_t size) {
    const auto meet = [](const SunRect& a, const SunRect& b) { return a.c0 <= b.c1 && b.c0 <= a.c1 && a.r0 <= b.r1 && b.r0 <= a.r1; };
    for (bool merged = true; merged;) {
        merged = false;
        for (std::size_t i = 0; i < rects.size() && !merged; ++i)
            for (std::size_t j = i + 1; j < rects.size() && !merged; ++j) {
                if (!meet(rects[i], rects[j])) continue;
                rects[i] = {std::min(rects[i].c0, rects[j].c0), std::max(rects[i].c1, rects[j].c1), std::min(rects[i].r0, rects[j].r0), std::max(rects[i].r1, rects[j].r1)};
                rects.erase(rects.begin() + static_cast<std::ptrdiff_t>(j));
                merged = true;
            }
    }
    if (rects.size() > kSunRects) {
        SunRect all = rects.front();
        for (const SunRect& q : rects) all = {std::min(all.c0, q.c0), std::max(all.c1, q.c1), std::min(all.r0, q.r0), std::max(all.r1, q.r1)};
        rects.assign(1, all);
    }
    std::uint64_t area = 0;
    for (const SunRect& q : rects) area += static_cast<std::uint64_t>(q.c1 - q.c0) * (q.r1 - q.r0);
    return 2 * area <= static_cast<std::uint64_t>(size) * size;
}

// The lines at which a level's bands begin, so that the heaviest draws as little as it can: a band draws every block that meets it.
// Rows or columns, the last round's until the other's heaviest is an eighth lighter: a trunk that spans many rows stands in few columns.
local_shadows::Cache::TurnLines turn_lines_of(const ShadowView& v, const std::vector<local_shadows::Box>& blocks, const std::vector<std::uint64_t>& work, bool columns) {
    constexpr std::uint32_t kSteps = 64;
    struct Axis {
        std::array<std::uint64_t, kSteps + 1> begun{}, ended{};  // the work of the blocks that begin before a step, and of those that end at or before it
        std::array<std::uint32_t, kSunTurnBands + 1> at{};
        std::uint64_t heaviest = 0;
    };
    std::array<Axis, 2> axes{};  // rows, columns
    std::uint64_t all = 0;
    for (std::size_t i = 0; i < blocks.size() && i < work.size(); ++i) {
        SunRect q;
        if (!finite_box(blocks[i]) || !sun_rect_of(v, blocks[i], q)) continue;
        const std::uint32_t from[2] = {q.r0, q.c0}, to[2] = {q.r1, q.c1};
        for (std::size_t k = 0; k < 2; ++k) {
            axes[k].begun[from[k] * kSteps / v.size + 1] += work[i];
            axes[k].ended[std::min(kSteps, (to[k] * kSteps + v.size - 1) / v.size)] += work[i];
        }
        all += work[i];
    }
    for (Axis& a : axes) {
        for (std::uint32_t k = 1; k <= kSteps; ++k) { a.begun[k] += a.begun[k - 1]; a.ended[k] += a.ended[k - 1]; }
        const auto fits = [&](std::uint64_t most) {
            for (std::uint32_t b = 1; b <= kSunTurnBands; ++b) {
                a.at[b] = std::min(a.at[b - 1] + 1, kSteps);
                while (a.at[b] < kSteps && a.begun[a.at[b] + 1] - a.ended[a.at[b - 1]] <= most) ++a.at[b];
            }
            return a.at[kSunTurnBands] == kSteps;
        };
        std::uint64_t low = 0, high = all;
        while (low < high) {
            const std::uint64_t middle = low + (high - low) / 2;
            if (fits(middle)) high = middle; else low = middle + 1;
        }
        if (all == 0) for (std::uint32_t b = 0; b <= kSunTurnBands; ++b) a.at[b] = b * kSteps / kSunTurnBands;
        else (void)fits(low);
        // a band of one step may weigh more than the search's bound
        for (std::uint32_t b = 1; b <= kSunTurnBands; ++b) a.heaviest = std::max(a.heaviest, a.begun[a.at[b]] - a.ended[a.at[b - 1]]);
    }
    local_shadows::Cache::TurnLines out;
    const std::uint64_t own = axes[columns ? 1 : 0].heaviest, other = axes[columns ? 0 : 1].heaviest;
    out.columns = other < own - own / 8 ? !columns : columns;
    for (std::uint32_t b = 0; b <= kSunTurnBands; ++b) out.at[b] = std::int64_t{axes[out.columns ? 1 : 0].at[b]} * v.size / kSteps;
    return out;
}

}  // namespace

namespace shadow_atlas {
namespace {
// the tiles' area, which a side holds exactly when it holds the tiles (pack_tiles); false for a tile of no texel, which no side holds
bool area_of(std::span<const ShadowView> views, std::uint64_t& area) noexcept {
    area = 0;
    for (const ShadowView& v : views) {
        if (v.size == 0) return false;
        area += static_cast<std::uint64_t>(v.size) * v.size;
    }
    return true;
}
bool holds(std::uint32_t side, std::uint64_t area, bool reserve_moving) noexcept {
    const std::uint64_t capacity = static_cast<std::uint64_t>(side) * side;
    return area <= (reserve_moving ? capacity / 2 : capacity);
}
}  // namespace

bool fits(std::span<const ShadowView> views, std::uint32_t side, bool reserve_moving) noexcept {
    std::uint64_t area = 0;
    return area_of(views, area) && holds(side, area, reserve_moving);
}

std::uint32_t side(std::span<const ShadowView> views, std::uint32_t cap, bool reserve_moving) noexcept {
    std::uint64_t area = 0;
    if (!area_of(views, area)) return cap;
    std::uint32_t s = 256;
    while (s < cap && !holds(s, area, reserve_moving)) s *= 2;
    return std::min(s, cap);
}
}  // namespace shadow_atlas

struct ShadowReceiverHull : ReceiverHull {
    using ReceiverHull::ReceiverHull;
};

bool ProceduralShadowView::casts(const schema::Vec3& lo, const schema::Vec3& hi) const noexcept {
    const schema::Vec3 anchor = view != nullptr ? view->sphere_centre : schema::Vec3{};
    const schema::Vec3 rlo = sub(lo, anchor), rhi = sub(hi, anchor);
    if (!frustum.intersects_box(rlo, rhi)) return false;
    const float l[4] = {rlo.x, rlo.y, rlo.z, 0}, h[4] = {rhi.x, rhi.y, rhi.z, 0};
    return receivers == nullptr || receivers->reaches_box(l, h, filter_reach);
}

// Shadow views as their casters' sources take them, each with its receivers' hull.
struct Renderer::CasterViews {
    std::vector<std::unique_ptr<ShadowReceiverHull>> hulls;
    std::vector<ProceduralShadowView> of;
    bool face = false;  // a probe's: the terrain it selects serves every level of its sun
    void add(std::size_t index, const ShadowView& v) {
        hulls.push_back(v.has_receivers ? std::make_unique<ShadowReceiverHull>(v) : nullptr);
        of.push_back(ProceduralShadowView{static_cast<std::uint32_t>(index), &v, Frustum::from(v.view_projection), v.texel_world * v.reach, hulls.back().get(), !face && (v.kind == 0 || v.kind == kOverheadView), v.kind == 0 ? v.select_eye : v.sphere_centre});
    }
};

namespace {
// A level widened to every place its centre takes while its terrain is selected from one eye: what this view meets decides whether the kept tile holds.
ShadowView wide_level(const ShadowView& v, float shadow_distance) {
    ShadowView w = v;
    const float coarse = v.texel_world * static_cast<float>(std::max(1u, v.size / 8)), extra = std::max(shadow_distance, v.sphere_radius * 2);
    const float half = v.sphere_radius + coarse / 2 + v.texel_world, before = v.sphere_radius + extra + coarse / 2;
    const schema::Vec3 dir = v.forward;
    schema::Vec3 right = vcross(dir, up_for(dir));
    right = mul(right, 1.0f / std::max(len(right), 1e-6f));
    const schema::Vec3 up = vcross(right, dir);
    w.view_projection = Mat4::orthographic(half, half, 0.01f, 2 * v.sphere_radius + extra + coarse) * view_from({-dbl(dir.x * before), -dbl(dir.y * before), -dbl(dir.z * before)}, dir, up_for(dir), schema::Vec3{});
    w.sphere_centre = v.select_eye;
    int k = 0;
    for (const float a : {-half, half}) for (const float b : {-half, half}) for (const float c : {-v.depth_half, v.depth_half})
        w.receivers[k++] = {right.x * a + up.x * b + dir.x * c, right.y * a + up.y * b + dir.y * c, right.z * a + up.z * b + dir.z * c};
    w.has_receivers = true;
    return w;
}
}  // namespace

void Renderer::collect_procedural_casters(const RenderSettings& settings, const Mat4& view, std::span<const ProceduralShadowView> views, std::vector<std::vector<ProceduralDraw>>& casters) {
    const ProceduralView pv{*frame_world_, settings, camera_, view, frame_projection_, settings.width, settings.height, frame_, history(), nullptr, frame_projection_, false, capturing_};
    for (ProceduralSource* src : procedural_sources_) {
        if (capturing_ && !src->in_probes()) continue;
        std::vector<std::vector<ProceduralDraw>> out(views.size());
        src->collect_shadows(*this, pv, views, out);
        for (std::size_t k = 0; k < out.size() && k < views.size(); ++k) casters[views[k].index].insert(casters[views[k].index].end(), out[k].begin(), out[k].end());
    }
}

float Renderer::fit_shadow_distance(const RenderSettings& settings, float reach, bool any) {
    const float shadow_distance = settings.shadow_distance;
    // reach: the farthest corner of the renderers' world boxes from the eye; a turning camera keeps it
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    for (const ProceduralSource* src : procedural_sources_) if ((!capturing_ || src->in_probes()) && src->reaches_shadow_distance(settings)) { reach = shadow_distance; any = true; }
    for (const local_shadows::Box& b : vegetation_caster_boxes_) {
        for (int k = 0; k < 8; ++k) reach = std::max(reach, len(sub({(k & 1) ? b.hi.x : b.lo.x, (k & 2) ? b.hi.y : b.lo.y, (k & 4) ? b.hi.z : b.lo.z}, eye)));
        any = true;
    }
    for (const QueuedIndirect& d : frame_indirect_draws_) {
        if (!d.params.has_bounds) { reach = shadow_distance; any = true; continue; }
        const schema::Vec3& lo = d.params.bounds_min; const schema::Vec3& hi = d.params.bounds_max;
        for (int k = 0; k < 8; ++k) reach = std::max(reach, len(sub({(k & 1) ? hi.x : lo.x, (k & 2) ? hi.y : lo.y, (k & 4) ? hi.z : lo.z}, eye)));
        any = true;
    }
    float mirror = 0;  // a mirror's camera carries the frame camera's entity and leaves its splits alone
    float* kept = &mirror;
    if (!planar_clip_) {
        auto state = std::find_if(shadow_fit_far_.begin(), shadow_fit_far_.end(), [this](const std::pair<std::uint64_t, float>& s) { return s.first == camera_.entity; });
        if (state == shadow_fit_far_.end()) {
            if (shadow_fit_far_.size() >= 16) shadow_fit_far_.erase(shadow_fit_far_.begin());
            shadow_fit_far_.emplace_back(camera_.entity, 0.0f);
            state = shadow_fit_far_.end() - 1;
        }
        kept = &state->second;
    }
    if (!any || reach >= shadow_distance) { *kept = 0; return shadow_distance; }
    // quarter octave steps: a step up at once, a step down only once the scene lies two steps nearer, so small camera moves keep the splits
    static constexpr float kQuarterOctave[4] = {1.0f, 1.18920712f, 1.41421356f, 1.68179283f};
    float step = 0;
    for (int e = -4; e < 24 && step < reach; ++e) for (const float q : kQuarterOctave) { step = std::ldexp(q, e); if (step >= reach) break; }
    if (*kept > 0 && reach <= *kept && reach * kQuarterOctave[2] > *kept) step = *kept;
    *kept = std::min(step, shadow_distance);
    return *kept;
}

std::uint32_t Renderer::shadow_level_radii(float far, const RenderSettings& settings, float* out, float ortho_half) {
    const std::uint32_t levels = settings.sun_shadows == SunShadows::Floor ? kSunShadowFloorLevels : std::clamp(settings.shadow_levels, 1u, 4u);
    const float outer = ortho_half > 0 ? std::sqrt(far * far + ortho_half * ortho_half) : far;
    const auto& ends = settings.shadow_level_ends;
    if (ends.inner[0] == 0) return shadow_level_radii(outer, levels, out, std::max(kShadowLevelRadius, ortho_half));

    const double scale = ends.shares ? static_cast<double>(settings.shadow_distance) : 1.0;
    std::uint32_t n = 0;
    for (const double end : ends.inner) {
        if (n + 1 == levels || !(end > 0 && end * scale < static_cast<double>(outer))) break;
        const float radius = std::max({static_cast<float>(end * scale), ortho_half, 0.0625f});
        if (radius >= outer) break;
        if (n == 0 || radius > out[n - 1]) out[n++] = radius;
    }
    std::fill(out + n, out + 4, outer);
    return n + 1;
}

std::uint32_t Renderer::shadow_level_radii(float far, std::uint32_t levels, float* out, float first) {
    levels = std::clamp<std::uint32_t>(levels, 1, 4);
    std::uint32_t n = 1;
    while (n < levels && first * std::ldexp(1.0f, static_cast<int>(n) - 1) < far) ++n;
    // each level at least twice the one before, the last reaching the far end
    const double q = n < 2 ? 2.0 : std::max(2.0, core::detmath::pow(static_cast<double>(far) / static_cast<double>(first), 1.0 / static_cast<double>(n - 1)));
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::uint32_t k = std::min(i, n - 1);
        const float r = k + 1 == n ? std::max(std::ldexp(first, static_cast<int>(k)), far) : static_cast<float>(static_cast<double>(first) * core::detmath::pow(q, static_cast<double>(k)));
        out[i] = std::ceil(r * 16) / 16;
    }
    return n;
}

// A refusal holds while the material keeps the shader and variant it was refused with.
bool Renderer::caster_refused(const CasterId& id) const noexcept {
    if (refused_casters_.empty()) return false;
    const auto it = std::lower_bound(refused_casters_.begin(), refused_casters_.end(), id, [](const RefusedCaster& r, const CasterId& c) { return r.id < c; });
    return it != refused_casters_.end() && it->id == id && refusal_holds(*it);
}

bool Renderer::refusal_holds(const RefusedCaster& r) const noexcept {
    const GpuMaterial* rec = materials_->record(r.id.material);
    return rec != nullptr && rec->variant == r.variant && materials_->shader_of(r.id.material) == r.shader && materials_->key_of(r.id.material) == r.key;
}

// The frame's forward pipelines decide per caster: a drawn bucket ends a refusal, a refused key without one refuses, a key in the
// making without one is skipped and owed. The shadow views skip both in this frame; from the next the cull leaves the refused out.
void Renderer::settle_forward_casters(std::span<const std::pair<CasterId, PipelineKey>> drawn_ids, std::span<const std::pair<CasterId, PipelineKey>> pending, std::span<const std::pair<CasterId, PipelineKey>> refused) {
    forward_skip_.clear();
    std::vector<CasterId> drawn;
    for (const auto& [id, key] : drawn_ids) drawn.push_back(id);
    std::sort(drawn.begin(), drawn.end());
    drawn.erase(std::unique(drawn.begin(), drawn.end()), drawn.end());
    const auto is_drawn = [&](const CasterId& id) { return std::binary_search(drawn.begin(), drawn.end(), id); };
    // a drawn bucket, or a material that changed shader or variant since, ends a refusal
    bool changed = std::erase_if(refused_casters_, [&](const RefusedCaster& r) { return is_drawn(r.id) || !refusal_holds(r); }) != 0;
    for (const auto& [id, key] : refused) {
        if (is_drawn(id)) continue;
        const std::string name(materials_->key_of(id.material));
        if (refusals_warned_.insert(name + "\n" + key.shader + "\n" + std::to_string(key.variant) + "\n" + std::to_string(key.layout) + (key.flipped ? "\nflipped" : "")).second)
            core::emit(core::Severity::Warning, "renderer", "material " + name + " (" + key.shader + ") is not drawn: its forward pipeline was refused, so its renderers cast no shadow either");
        const auto at = std::lower_bound(refused_casters_.begin(), refused_casters_.end(), id, [](const RefusedCaster& r, const CasterId& c) { return r.id < c; });
        if (at != refused_casters_.end() && at->id == id) continue;
        const GpuMaterial* rec = materials_->record(id.material);
        refused_casters_.insert(at, RefusedCaster{id, name, std::string(materials_->shader_of(id.material)), rec != nullptr ? rec->variant : 0u});
        forward_skip_.push_back(id);  // this frame's shadow views; the cull leaves it out from the next
        changed = true;
    }
    // a cached sun tile never sees a caster leave or join through a refusal: it draws again once
    if (changed) sun_cache_emptied_ = true;
    for (auto& o : forward_owed_) o.asked = false;
    for (const auto& [id, key] : pending) {
        if (is_drawn(id)) continue;
        forward_skip_.push_back(id);
        auto owed = std::find_if(forward_owed_.begin(), forward_owed_.end(), [&](const OwedForward& o) { return o.key == key; });
        if (owed == forward_owed_.end()) owed = forward_owed_.insert(forward_owed_.end(), OwedForward{key, id, {}, false, false});
        owed->asked = true;
        for (const Bucket& b : shadow_buckets_) {
            if (b.material != id.material || b.layout != id.layout || b.flipped != id.flipped) continue;
            float lo[3], hi[3];
            if (b.cull_key == 0xFFFFFFFFu || !cull_shadow_bounds(b.cull_key, lo, hi)) { owed->whole = true; continue; }
            const local_shadows::Box box{{lo[0], lo[1], lo[2]}, {hi[0], hi[1], hi[2]}};
            const auto same = [&](const local_shadows::Box& o) { return std::memcmp(&o, &box, sizeof box) == 0; };
            if (std::none_of(owed->boxes.begin(), owed->boxes.end(), same)) owed->boxes.push_back(box);
        }
        if (owed->boxes.size() > 64) owed->whole = true;
    }
    std::sort(forward_skip_.begin(), forward_skip_.end());
    forward_skip_.erase(std::unique(forward_skip_.begin(), forward_skip_.end()), forward_skip_.end());
    // a skipped bucket draws nothing: it leaves the shadow counts
    if (forward_skip_.empty()) return;
    for (const ShadowView& v : shadow_views_) {
        for (std::uint32_t bi = v.first_bucket; bi < v.first_bucket + v.bucket_count && bi < shadow_buckets_.size(); ++bi) {
            const Bucket& b = shadow_buckets_[bi];
            if (!forward_skipped(b)) continue;
            const GpuMesh* mesh = meshes_->mesh(b.mesh);
            const std::uint64_t indices = b.index_count != 0 ? b.index_count : mesh != nullptr && b.lod < mesh->lods.size() ? mesh->lods[b.lod].index_count : 0u;
            const auto [plants, plant_triangles] = b.vegetation < vegetation_draws_.size() ? vegetation_counts(vegetation_draws_[b.vegetation]) : std::pair<std::uint32_t, std::uint64_t>{0u, 0u};
            const auto less = [](auto& n, std::uint64_t by) { n = n > by ? n - static_cast<std::remove_reference_t<decltype(n)>>(by) : 0; };
            less(stats_.shadow_draws, 1);
            if (v.kind == 0) less(stats_.sun_shadow_draws, 1);
            if (b.vegetation != 0xFFFFFFFFu) less(stats_.vegetation_shadow_draws, 1);
            less(stats_.shadow_casters, b.instance_count + plants);
            less(stats_.shadow_triangles, indices / 3 * b.instance_count + plant_triangles);
        }
    }
}

std::pair<std::uint32_t, std::uint64_t> Renderer::vegetation_counts(const VegetationDraw& d) const noexcept {
    std::uint32_t plants = 0;
    std::uint64_t triangles = 0;
    for (const VegetationKey& k : d.keys) {
        const GpuMesh* m = meshes_->mesh(k.mesh);
        plants += k.count;
        if (m != nullptr && k.lod < m->lods.size()) triangles += static_cast<std::uint64_t>(m->lods[k.lod].index_count / 3) * k.count;
    }
    return {plants, triangles};
}

std::array<Renderer::PlantShadow, 4> Renderer::plant_shadow_counts() const noexcept {
    std::array<PlantShadow, 4> out{};
    if (stats_.vegetation_shadow_draws == 0) return out;
    for (const ShadowView& v : shadow_views_) {
        if (v.kind != 0 || !v.render || v.level >= out.size()) continue;
        PlantShadow& count = out[v.level];
        for (std::uint32_t i = v.first_bucket; i < v.first_bucket + v.bucket_count && i < shadow_buckets_.size(); ++i) {
            const Bucket& b = shadow_buckets_[i];
            if (b.vegetation >= vegetation_draws_.size() || forward_skipped(b)) continue;
            const auto [plants, triangles] = vegetation_counts(vegetation_draws_[b.vegetation]);
            count.plants += plants;
            count.triangles += triangles;
            count.bytes += std::uint64_t{plants} * 4 * sizeof(std::uint32_t);
        }
    }
    return out;
}

bool Renderer::material_casts_shadows(std::uint32_t program, const GpuMaterial& rec) noexcept {
    return program >= kMaterialPrograms ? (rec.flags & kShadowCastOff) == 0 : has_shadow_caster_pass(rec.flags) && program_casts_shadows(program);
}

bool Renderer::material_static_shadow_clip(const GpuMaterial& rec) noexcept {
    return (rec.flags & (kAlphaClip | kTerrainHoles | kUserValueFade)) != 0;
}

bool Renderer::material_takes_packed_shadow(const GpuMaterial& rec, std::uint32_t layout) noexcept {
    return layout == 0 && (rec.flags & kParticle) == 0;
}

std::uint32_t Renderer::shadow_caster_cull(std::uint32_t, const GpuMaterial&) noexcept {
    return 0u;
}

Renderer::ShadowCasterKey Renderer::generic_shadow_key(const Bucket& b, const GpuLod& lod, const GpuMaterial* rec) noexcept {
    return ShadowCasterKey{b.outline, b.shadow_cull, lod.shadow.valid() && rec != nullptr && material_takes_packed_shadow(*rec, b.layout), b.layout, b.flipped, b.shared_graph_shadow};
}

std::uint32_t Renderer::mesh_shadow_program(std::uint32_t program, const GpuMaterial& rec) const noexcept {
    if (program < kMaterialPrograms || material_static_shadow_clip(rec) || rec.sways()) return program;
    constexpr auto mask = shadergraph::kMovesVertices | shadergraph::kSharedShadowDepth;
    return (program_requirements(program) & mask) == shadergraph::kSharedShadowDepth ? kLitProgram : program;
}

std::uint32_t Renderer::mesh_shadow_variant(std::uint32_t program, const GpuMaterial& rec, bool fading) const noexcept {
    if (program >= kMaterialPrograms && (program_requirements(program) & shadergraph::kSharedShadowDepth) != 0 && !fading && !material_static_shadow_clip(rec))
        return rec.variant | kLitGraphOpaque;
    return rec.variant;
}

std::uint32_t Renderer::shadow_program_variant(std::uint32_t program, const GpuMaterial& rec, const RenderSettings& settings, bool fading, bool low_profile) const noexcept {
    return lit_caster_variant(program == kImpostorProgram ? impostor_variant(settings, rec, fading, low_profile) : mesh_shadow_variant(program, rec, fading));
}

std::size_t Renderer::shadow_caster_keys_for_layout(std::uint32_t program, const GpuMaterial& rec, std::uint32_t layout, bool include_switched, ShadowCasterKey out[8], bool include_flipped) const noexcept {
    const std::uint32_t caster = mesh_shadow_program(program, rec);
    if (!material_casts_shadows(program, rec) || program_has_shadow_stages(caster)) return 0;
    const std::uint32_t cull = shadow_caster_cull(program, rec);
    const bool static_clip = material_static_shadow_clip(rec);
    std::size_t n = 0;
    for (const bool flipped : {false, true}) {
        if (flipped && !include_flipped) continue;
        for (const bool clip : {false, true}) {
            if (!include_switched && clip != static_clip) continue;
            out[n++] = ShadowCasterKey{clip, cull, false, layout, flipped, caster != program};
            if (material_takes_packed_shadow(rec, layout)) out[n++] = ShadowCasterKey{clip, cull, true, layout, flipped, caster != program};
        }
    }
    return n;
}

std::vector<Renderer::ShadowCasterKey> Renderer::shadow_caster_keys(std::uint32_t program, const GpuMaterial& rec, std::span<const std::uint32_t> layouts, bool include_switched, bool include_flipped) const {
    std::vector<ShadowCasterKey> out;
    ShadowCasterKey buf[8];
    for (const std::uint32_t layout : layouts) {
        const std::size_t n = shadow_caster_keys_for_layout(program, rec, layout, include_switched, buf, include_flipped);
        for (std::size_t i = 0; i < n; ++i) out.push_back(buf[i]);
    }
    return out;
}

bool Renderer::shadow_caster_keys_contain(std::uint32_t program, const GpuMaterial& rec, const ShadowCasterKey& key, bool allow_flipped) const noexcept {
    ShadowCasterKey buf[8];
    const std::size_t n = shadow_caster_keys_for_layout(program, rec, key.layout, true, buf, allow_flipped);
    for (std::size_t i = 0; i < n; ++i) if (buf[i] == key) return true;
    return false;
}

r::Format Renderer::shadow_atlas_format() const noexcept {
    const std::uint32_t need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    if (device_.supports_format(r::Format::R32Float, need)) return r::Format::R32Float;
    if (device_.supports_format(r::Format::R16Float, need)) return r::Format::R16Float;
    return r::Format::RGBA8Unorm;
}

r::PipelineHandle Renderer::shadow_pipeline(const ShadowCasterKey& key) {
    const auto it = shadow_pipelines_.find(key);
    if (it != shadow_pipelines_.end()) {
        if (!it->second.valid() && warming_) if (const auto p = pending_shadow_.find(key); p != pending_shadow_.end() && take_made(p->second, it->second)) pending_shadow_.erase(p);
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    const bool clip = key.clip, packed = key.packed;
    const std::uint32_t cull = key.cull, layout = key.layout;
    count_pipeline_build();
    const std::string cause = std::string(packed ? "shadow casters with packed vertices" : "shadow casters") + (clip ? " with alpha clip" : "") + ", layout " + std::to_string(layout);
    const r::ObjectCause asked(cause);
    static const r::VertexAttribute attrs[] = {
        {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
        {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0}, {6, r::VertexFormat::Float, 60, 0, "TEXCOORD", 2}};  // TEXCOORD2: the particles' AnimBlend
    static const r::VertexBufferLayout layouts[] = {{sizeof(GpuVertex), false}};
    static const r::VertexAttribute packed_attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::UByte4Norm, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float2, 16, 0, "TEXCOORD", 0}};
    static const r::VertexBufferLayout packed_layouts[] = {{24, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = packed ? shadow_vs_packed_->object.get() : shadow_vs_->object.get();
    pd.fragment = clip ? shadow_fs_->object.get() : shadow_fs_depth_->object.get();
    const VertexInput input = vertex_input(attrs, 0, layout);  // a packed mesh casts from its own vertex
    pd.attributes = packed ? std::span<const r::VertexAttribute>(packed_attrs) : std::span<const r::VertexAttribute>(input.attributes);
    pd.vertex_buffers = packed ? std::span<const r::VertexBufferLayout>(packed_layouts) : layout != 0 ? std::span<const r::VertexBufferLayout>(input.buffers) : std::span<const r::VertexBufferLayout>(layouts);
    pd.raster.cull = cull == 0 ? r::CullMode::None : cull == 1 ? r::CullMode::Front : r::CullMode::Back;  // the ShadowCaster pass's Cull[_Cull]
    pd.raster.front = key.flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    pd.raster.depth_bias = 1;
    pd.raster.slope_bias = 1.5f;  // without it a floor under a 5 degree sun is acne everywhere (manual 15, "Receiver bias")
    pd.color_formats[0] = shadow_atlas_format();
    pd.depth_format = r::Format::D32Float;
    pd.depth.test = true;
    pd.depth.write = true;
    pd.depth.compare = key.less_equal ? r::CompareOp::LessEqual : r::CompareOp::Less;
    pd.samples = 1;
    pd.name = clip ? (packed ? "renderer-shadow-clip-packed" : "renderer-shadow-clip") : (packed ? "renderer-shadow-packed" : "renderer-shadow");
    const r::PipelineHandle p = make_pipeline(pd, cause, pending_shadow_[key]);
    if (pending_shadow_[key] == nullptr) pending_shadow_.erase(key);
    shadow_pipelines_[key] = p;
    return p;
}

void Renderer::sun_reach_boxes() {
    if (sun_boxes_ready_) return;
    sun_boxes_ready_ = true;
    CullState& c = *cull_;
    sun_cells::ReachBoxes& boxes = local_shadow_cache_->sun_boxes;
    const std::uint32_t slots = static_cast<std::uint32_t>(c.sources.size());
    boxes.resize(slots);
    const auto& casters = local_shadow_cache_->casters;
    // receivers as well as casters: every instance whatever its casting mode, and what procedural sources draw (the water surface, particles)
    c.reach_marks.each([&](std::uint32_t slot) {
        if (slot >= slots) return;
        const CullSource& s = c.sources[slot];
        const GpuMesh* mesh = (s.kind & kSrcLive) != 0 && slot < store_.size() ? meshes_->mesh(s.mesh) : nullptr;
        // a group's parts are here with their own boxes
        if (mesh == nullptr || (s.kind & (kSrcBounds | kSrcDrawn)) == kSrcBounds) { boxes.put(slot, sun_cells::ReachBoxes::kAbsent); return; }
        Mat4 world;
        std::memcpy(world.m, store_[slot].world, sizeof world.m);
        local_shadows::Box box = local_shadows::world_box(world, mesh->cull_min(), mesh->cull_max());
        box.lo = {box.lo.x - s.sway, box.lo.y - s.sway, box.lo.z - s.sway};
        box.hi = {box.hi.x + s.sway, box.hi.y + s.sway, box.hi.z + s.sway};
        const bool moves = slot < casters.size() && casters[slot].moving && !casters[slot].always && !casters[slot].by_pick;
        boxes.put(slot, box, moves);
        ++stats_.sun_boxes_made;
    });
    c.reach_marks.none();
    boxes.gather(local_shadow_cache_->frame, local_shadows::kRestFrames);
    constexpr float kFar = std::numeric_limits<float>::max();
    for (const QueuedIndirect& d : frame_indirect_draws_) boxes.loose.push_back(d.params.has_bounds ? local_shadows::Box{d.params.bounds_min, d.params.bounds_max} : local_shadows::Box{{-kFar, -kFar, -kFar}, {kFar, kFar, kFar}});
    for (const auto& b : frame_procedural_boxes_) boxes.loose.push_back(b);
    for (const auto& b : vegetation_caster_boxes_) boxes.loose.push_back(b);
    // kept relative to the render origin of the frame that drew them
    const schema::Vec3 o = local_shadow_cache_->sun_procedural_origin, step{o.x - render_origin_.x, o.y - render_origin_.y, o.z - render_origin_.z};
    for (const local_shadows::Box& b : local_shadow_cache_->sun_procedural) boxes.loose.push_back({{b.lo.x + step.x, b.lo.y + step.y, b.lo.z + step.z}, {b.hi.x + step.x, b.hi.y + step.y, b.hi.z + step.z}});
}

schema::Vec3 Renderer::sun_direction(const RenderSettings& settings, const ExtractedLight& l, std::uint32_t index, const float* radii, const std::uint32_t* res, std::uint32_t levels, std::uint32_t filter) {
    const schema::Vec3 now = normalize(l.direction);
    if (!history() || !settings.sun_shadow_cache || !local_shadow_cache_) return now;
    local_shadows::Cache& cache = *local_shadow_cache_;
    auto [it, fresh] = cache.sun_turns.try_emplace(l.entity != 0 ? l.entity : (0x8000000000000000ull | index));
    local_shadows::Cache::SunTurn& t = it->second;
    t.seen = cache.frame;
    const schema::Vec3 kept = t.direction;
    // another world's light may share the entity id: it starts from its own direction
    const std::uint64_t world = frame_world_ != nullptr ? frame_world_->id() : 0u;
    if (fresh || sun_history_stale_ || t.world != world || (kept.x == now.x && kept.y == now.y && kept.z == now.z)) { t.direction = now; t.world = world; return now; }
    const SunCacheTime time(stats_.sun_shadow_cache_ms, "sun-shadow-turn");
    // a kept direction moves a shadow on its receiver by the caster-to-receiver distance along the light times the turn: at most half a texel of each level
    bool keep = vdot(kept, now) > 0;
    if (keep) {
        schema::Vec3 ax = vcross(now, up_for(now));
        ax = mul(ax, 1.0f / std::max(len(ax), 1e-6f));
        const schema::Vec3 ay = vcross(ax, now);
        const schema::Vec3 at = camera_.world.transform_point({0, 0, 0});
        const float turned = len(vcross(kept, now));
        sun_reach_boxes();
        const sun_cells::ReachBoxes& boxes = cache.sun_boxes;
        for (std::uint32_t li = 0; li < std::min(levels, 4u) && keep; ++li) {
            LevelCells cells(column_of(at, ax, ay, now, radii[li], res[li], filter, settings.shadow_distance), ax, ay, now);
            boxes.at_rest([&](const local_shadows::Box& b) { cells.add(b); });
            for (const local_shadows::Box& b : boxes.loose) cells.add(b);
            keep = turned * cells.span() <= 0.5f * (2 * radii[li] / static_cast<float>(std::max(1u, res[li])));
        }
    }
    if (keep) return kept;
    t.direction = now;
    ++stats_.sun_shadow_turns;
    return now;
}

// texture-slot devices drop the penumbra through their capability gate; the low profile says so once
void Renderer::warn_low_penumbra() {
    if (slot_records_ || low_penumbra_warned_) return;
    core::emit(core::Severity::Warning, "renderer", "a light's source angle or radius asks for the variable shadow penumbra, which the low profile does not compile: its shadows keep the fixed filter (manual 15, \"Shadow penumbra\")");
    low_penumbra_warned_ = true;
}

void Renderer::build_shadows(const RenderSettings& settings, const Mat4& view) {
    std::optional<core::ZoneSequence> setup(std::in_place, "shadow-fit", "renderer");
    shadow_views_.clear();
    sun_boxes_ready_ = false;
    shadow_buckets_.clear();
    shadow_records_.clear();
    sun_shadow_load_ = false;
    const std::uint32_t atlas = floor_pow2(std::clamp<std::uint32_t>(settings.shadow_atlas, 256, 16384));
    shadow_atlas_cap_ = atlas;
    const bool sun_floor = settings.sun_shadows == SunShadows::Floor;
    const float near = camera_.camera.near_plane;
    // the fit: the farthest corner of the renderers' world boxes from the eye
    bool any = false;
    const float reach = stats_.portal_sun_skipped ? 0.0f : cull_reach(camera_.world.transform_point({0, 0, 0}), any);
    const float far = stats_.portal_sun_skipped ? 0.0f : std::min(camera_.camera.far_plane, std::max(fit_shadow_distance(settings, reach, any), near + 1));
    const float aspect = camera_.camera.aspect > 0 ? camera_.camera.aspect : static_cast<float>(unscaled_width(settings)) / static_cast<float>(std::max(1u, unscaled_height(settings)));
    // an orthographic view: the first level holds the view's half diagonal, the last its far corners
    const float ortho_half = camera_.camera.orthographic ? camera_.camera.ortho_size * std::sqrt(aspect * aspect + 1) : 0.0f;
    float radii[4]{};
    const std::uint32_t levels = stats_.portal_sun_skipped ? 0u : shadow_level_radii(far, settings, radii, ortho_half);
    for (std::uint32_t i = 0; i < 4; ++i) shadow_level_ends_[i] = i + 1 < levels ? std::min(radii[i], far) : far;
    sun_cache_on_ = settings.shadows && settings.sun_shadow_cache && !stats_.portal_sun_skipped;
    sun_update_ = floor_pow2(std::clamp(settings.sun_shadow_update, 1u, 8u));
    if (history() && cull_) std::erase_if(cull_->camera_lamps, [&](const auto& pair) { return frame_ - pair.second.seen > local_shadows::kUnseenFrames; });
    if (!settings.shadows) { if (history()) drop_overhead(); return; }
    // the frame camera's atlas, levels and tiles stay as they are
    if (!history() && (!settings.effects.shadows || (camera_bare_ && !bare_shadows_))) return;
    setup->next("shadow-setup");
    const float tan_half = static_cast<float>(core::detmath::tan(static_cast<double>(camera_.camera.fov * 3.14159265f / 360)));
    // a lens offset shifts the frustum the receivers lie in
    const float off_x = camera_.camera.orthographic ? 0.0f : camera_.camera.lens_offset.x, off_y = camera_.camera.orthographic ? 0.0f : camera_.camera.lens_offset.y;
    // views per light, directional first, then by distance to the camera
    struct Candidate { std::uint32_t light; float distance; };
    std::vector<Candidate> order;
    const schema::Vec3 cam_pos = camera_.world.transform_point({0, 0, 0});
    for (std::uint32_t i = 0; i < stats_.lights; ++i) {
        if (!settings.effects.shadows || !lights_[i].light.shadows || (stats_.portal_sun_skipped && i + 1u == main_light_)) continue;
        if (lights_[i].light.kind == LightKind::Directional && lights_[i].light.use_main_light_shadow && i + 1u != main_light_) continue;
        if (settings.local_shadow_atlas == 0 && lights_[i].light.kind != LightKind::Directional) {
            // no local atlas: the light folds into its clusters' ambient term instead of reaching through walls unshadowed
            if (settings.light_fold && i + 1u != main_light_) { light_records_[static_cast<std::size_t>(i) * 16 + 15] = -1.0f; ++stats_.lights_folded; }
            continue;
        }
        order.push_back({i, lights_[i].light.kind == LightKind::Directional ? -1.0f : len(sub(lights_[i].position, cam_pos))});
    }
    std::stable_sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) { return a.distance < b.distance; });
    // the casters' changes since the frame camera's last render, for the local lights' tiles and the sun's cached levels
    if (!local_shadow_cache_) local_shadow_cache_ = std::make_unique<local_shadows::Cache>();
    local_shadows::Cache& cache = *local_shadow_cache_;
    const bool track = history();
    caster_rest_boxes_.clear();
    caster_switched_boxes_.clear();
    // The frame camera advances the shared atlas clock once.
    if (track) ++cache.frame;
    const bool any_local = std::any_of(order.begin(), order.end(), [&](const Candidate& c) { return lights_[c.light].light.kind != LightKind::Directional; });
    const bool any_sun = std::any_of(order.begin(), order.end(), [&](const Candidate& c) { return lights_[c.light].light.kind == LightKind::Directional; });
    // While the tile pipeline is being made, draw whole atlases with an attachment clear.
    if ((any_local || (any_sun && settings.sun_shadow_cache)) && !shadow_reset_.ready_off_frame()) {
        cache.invalidate_tiles();
        cache.sun_top_half = false;
    }
    const bool observe = track && (any_local || (any_sun && settings.sun_shadow_cache) || overhead_request_.active);
    if (observe) observe_local_casters(cache);
    // skipped casters whose forward pipeline arrived: their boxes draw again, or everything when one had no box
    if (track && (owed_whole_ || !owed_boxes_.empty())) {
        if (owed_whole_) { sun_cache_emptied_ = true; cache.mark_all_dirty(); }
        else { cache.invalidate(owed_boxes_); caster_rest_boxes_.insert(caster_rest_boxes_.end(), owed_boxes_.begin(), owed_boxes_.end()); }
        if (overhead_request_.active) overhead_boxes_.insert(overhead_boxes_.end(), owed_boxes_.begin(), owed_boxes_.end());
        owed_boxes_.clear();
        owed_whole_ = false;
    }
    const bool casters_changed = sun_cache_emptied_;  // unplaced: a refusal, a program or everything skipped before
    // every level asks for the level resolution; all suns' levels take at most half the atlas, the largest halving first (the outermost among equals), down to kShadowLevelFloorTexels or atlas/4
    std::uint32_t level_res[4] = {0, 0, 0, 0};
    if (any_sun) {
        const std::uint32_t asked = std::min(floor_pow2(std::clamp<std::uint32_t>(settings.shadow_level_resolution, kShadowLevelFloorTexels, 8192)), atlas / 2);
        const auto suns = static_cast<std::uint64_t>(std::count_if(order.begin(), order.end(), [&](const Candidate& c) { return lights_[c.light].light.kind == LightKind::Directional; }));
        std::uint32_t floor_res[4] = {0, 0, 0, 0};
        for (std::uint32_t li = 0; li < levels; ++li) {
            level_res[li] = sun_floor ? std::min(kSunShadowFloorTexels, atlas / 2) : asked;
            floor_res[li] = std::min({level_res[li], kShadowLevelFloorTexels, atlas / 4});
        }
        const auto demand = [&]() { std::uint64_t t = 0; for (std::uint32_t li = 0; li < levels; ++li) t += static_cast<std::uint64_t>(level_res[li]) * level_res[li]; return t * suns; };
        const std::uint64_t half = static_cast<std::uint64_t>(atlas) * atlas / 2;
        while (demand() > half) {
            std::uint32_t pick = levels;
            for (std::uint32_t li = levels; li-- > 0;)
                if (level_res[li] > floor_res[li] && (pick == levels || level_res[li] > level_res[pick])) pick = li;
            if (pick == levels) break;
            level_res[pick] >>= 1;
        }
    }
    struct Pending { std::uint32_t light; std::vector<ShadowView> views; float on_screen; std::uint32_t level; };
    constexpr std::uint32_t kPunctualLevels = 3;
    std::vector<Pending> pending;
    std::vector<LocalShadowLight> locals;
    for (const Candidate& c : order) {
        const ExtractedLight& l = lights_[c.light];
        std::vector<ShadowView> views;
        // the filter: none when the pipeline turns soft shadows off, the narrowest soft one for a hard light, else the light's quality over the pipeline's
        const std::uint32_t asked = settings.shadow_filter == 0 ? 0u : !l.light.soft_shadows ? 1u : std::min<std::uint32_t>(l.light.soft_shadow_quality != 0 ? l.light.soft_shadow_quality : settings.shadow_filter, 3);
        // the sun's floor takes the narrow filter: a wide kernel's bias at 512 texels reaches through a wall
        const std::uint32_t filter = sun_floor && l.light.kind == LightKind::Directional ? std::min(asked, 1u) : asked;
        if (l.light.kind == LightKind::Directional) {
            // every level of a light draws with one direction, kept until the light turns past the threshold
            const schema::Vec3 dir = sun_direction(settings, l, c.light, radii, level_res, levels, filter);
            schema::Vec3 across_x = vcross(dir, up_for(dir));
            across_x = mul(across_x, 1.0f / std::max(len(across_x), 1e-6f));
            const schema::Vec3 across_y = vcross(across_x, dir);
            // levels around the eye, snapped in double on all three light axes to a world texel grid (manual 15, "Shadow levels")
            const D3 origin{dbl(render_origin_.x), dbl(render_origin_.y), dbl(render_origin_.z)};
            const D3 eye_w = dadd(dpoint(camera_.world, {0, 0, 0}), origin);
            for (std::uint32_t li = 0; li < levels; ++li) {
                // the tile the suns' budget left this level (above)
                const std::uint32_t res = level_res[li];
                const float radius = radii[li];
                const float extra = std::max(settings.shadow_distance, radius * 2);
                const double texel_d = 2.0 * dbl(radius) / static_cast<double>(res);
                // across the light whole texels, so a step moves the kept depths by whole texels; along it a coarse grid of a quarter of the radius, so the depths stay
                const std::int64_t grid_x = core::saturate_cast<std::int64_t>(std::round(ddot(eye_w, across_x) / texel_d)), grid_y = core::saturate_cast<std::int64_t>(std::round(ddot(eye_w, across_y) / texel_d));
                const double coarse = texel_d * static_cast<double>(std::max(1u, res / 8));
                const std::int64_t grid_depth = core::saturate_cast<std::int64_t>(std::round(ddot(eye_w, dir) / coarse));
                const D3 lateral_w = dadd(dmul(across_x, static_cast<double>(grid_x) * texel_d), dmul(across_y, static_cast<double>(grid_y) * texel_d));
                const D3 snapped_w = dadd(lateral_w, dmul(dir, std::round(ddot(eye_w, dir) / texel_d) * texel_d));
                const D3 snapped{snapped_w.x - origin.x, snapped_w.y - origin.y, snapped_w.z - origin.z};
                const schema::Vec3 centre = to_float(snapped);
                const float texel = static_cast<float>(texel_d);
                // the view's eye on the depth grid: the snapped centre lies within half a coarse step of it, so the range takes one step more
                const D3 depth_w = dadd(lateral_w, dmul(dir, static_cast<double>(grid_depth) * coarse - dbl(radius) - dbl(extra) - coarse / 2));
                const D3 eye{depth_w.x - origin.x, depth_w.y - origin.y, depth_w.z - origin.z};
                ShadowView v;
                v.view_projection = Mat4::orthographic(radius, radius, 0.01f, 2 * radius + extra + static_cast<float>(coarse)) * view_from(eye, dir, up_for(dir), centre);
                v.level = li;
                v.grid_x = grid_x; v.grid_y = grid_y; v.grid_depth = grid_depth;
                const std::int64_t quarter = std::max<std::int64_t>(1, res / 8);
                const auto on_quarter = [&](std::int64_t g) { return static_cast<double>((g >= 0 ? g + quarter / 2 : g - quarter / 2) / quarter * quarter) * texel_d; };
                const D3 select_w = dadd(dadd(dmul(across_x, on_quarter(grid_x)), dmul(across_y, on_quarter(grid_y))), dmul(dir, static_cast<double>(grid_depth) * coarse));
                v.select_eye = to_float({select_w.x - origin.x, select_w.y - origin.y, select_w.z - origin.z});
                v.depth_centre = static_cast<float>(static_cast<double>(grid_depth) * coarse - std::round(ddot(eye_w, dir) / texel_d) * texel_d);
                v.depth_half = radius + static_cast<float>(coarse / 2);
                v.kind = 0;
                v.light = c.light;
                v.size = res;
                v.texel_world = texel;
                v.sphere_centre = centre;
                v.sphere_radius = radius;
                v.forward = dir;
                {
                    // the receivers: the camera frustum out to the level's sphere around the snapped centre
                    const float r_far = std::max(std::min(far, radius + 2 * texel), near);
                    int k = 0;
                    for (const float d : {near, r_far}) {
                        const float hh = camera_.camera.orthographic ? camera_.camera.ortho_size : d * tan_half;
                        const float hw = hh * aspect;
                        for (const float qx : {-1.0f, 1.0f}) for (const float qy : {-1.0f, 1.0f}) { const D3 q = dpoint(camera_.world, {(qx + off_x) * hw, (qy + off_y) * hh, -d}); v.receivers[k++] = to_float({q.x - dbl(centre.x), q.y - dbl(centre.y), q.z - dbl(centre.z)}); }
                    }
                    v.has_receivers = true;
                }
                views.push_back(v);
            }
        } else if (l.light.kind == LightKind::Spot) {
            const std::uint32_t res = atlas / 8;
            const schema::Vec3 dir = normalize(l.direction);
            const float fov = std::clamp(l.light.spot_angle, 1.0f, 170.0f) * 3.14159265f / 180;
            ShadowView v;
            v.view_projection = Mat4::perspective(fov, 1, kLocalShadowNear, std::max(l.light.range, 0.1f)) * view_from({dbl(l.position.x), dbl(l.position.y), dbl(l.position.z)}, dir, up_for(dir), l.position);
            v.kind = 2;
            v.sphere_centre = l.position;  // the light's position: a caster drawn from it (impostor.slang's perspective shadow views); the receivers read the sphere of levels only
            v.light = c.light;
            v.forward = dir;
            v.size = res;
            v.texel_world = 2 * static_cast<float>(core::detmath::tan(static_cast<double>(fov / 2))) / static_cast<float>(res);
            views.push_back(v);
        } else {
            const std::uint32_t res = atlas / 8;
            static const schema::Vec3 dirs[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            static const schema::Vec3 ups[6] = {{0, 1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};
            const Mat4 proj = Mat4::perspective(3.14159265f / 2, 1, kLocalShadowNear, std::max(l.light.range, 0.1f));
            const std::uint32_t pen_guard = (penumbra_compiled() && l.light.soft_shadows) ? shadow_penumbra_guard_texels(settings.shadow_penumbra, l.light.source_radius) : 0u;
            if (pen_guard != 0u) ++stats_.shadow_penumbra_guards;
            for (int f = 0; f < 6; ++f) {
                ShadowView v;
                v.view_projection = proj * view_from({dbl(l.position.x), dbl(l.position.y), dbl(l.position.z)}, dirs[f], ups[f], l.position);
                v.kind = 1;
                v.sphere_centre = l.position;
                v.light = c.light;
                v.forward = dirs[f];
                v.size = res;
                v.penumbra_guard = pen_guard;
                v.texel_world = 2.0f / static_cast<float>(res);
                views.push_back(v);
            }
        }
        // a sun with a variable penumbra or a profile without the search reads the plain filter's texels
        const bool straight = settings.shadow_straight_edges && penumbra_compiled() && filter >= 2 && l.light.kind == LightKind::Directional &&
                              !(l.light.soft_shadows && compute_directional_penumbra(settings.shadow_penumbra, l.light.source_angle).tier > 0.0f);
        for (ShadowView& v : views) {
            v.filter = filter;
            v.reach = static_cast<float>(filter) + 2.5f + (straight ? kStraightEdgeSearchTexels : 0.0f);
            if (v.kind == 0) v.blend_end = v.sphere_radius - (static_cast<float>(filter) + 2.5f) * v.texel_world;
        }
        if (l.light.kind != LightKind::Directional) { locals.push_back({c.light, std::move(views), {}}); continue; }
        // how large the light's shadow is on screen: its range over its distance (a light around the camera the most)
        const float on_screen = l.light.kind == LightKind::Directional ? 1e30f : std::max(l.light.range, 0.1f) / std::max(c.distance, 1e-3f);
        pending.push_back({c.light, std::move(views), on_screen, 0u});
    }
    // Room in the atlas for the directional lights at the size the suns' budget left them (spot and point lights have their own atlas, local_shadows.cpp).
    std::stable_sort(pending.begin(), pending.end(), [](const Pending& a, const Pending& b) { return a.on_screen > b.on_screen; });
    const std::uint64_t budget = static_cast<std::uint64_t>(atlas) * atlas;
    const auto area = [](const Pending& p) {
        std::uint64_t a = 0;
        for (const ShadowView& v : p.views) { const std::uint64_t size = v.kind == 0 ? v.size : v.size >> p.level; a += size * size; }
        return a;
    };
    std::size_t kept = pending.size();
    const auto total = [&]() { std::uint64_t t = 0; for (std::size_t i = 0; i < kept; ++i) t += area(pending[i]); return t; };
    for (bool shrunk = true; total() > budget && shrunk;) {
        shrunk = false;
        for (std::size_t i = kept; i-- > 0 && total() > budget;) {
            if (pending[i].views.front().kind == 0 || pending[i].level >= kPunctualLevels) continue;
            ++pending[i].level;
            shrunk = true;
        }
    }
    while (kept > 0 && total() > budget) --kept;
    const std::uint32_t dropped = static_cast<std::uint32_t>(pending.size() - kept);
    if (dropped != shadow_lights_dropped_ && dropped > 0)
        core::emit(core::Severity::Warning, "renderer", std::to_string(dropped) + " of " + std::to_string(pending.size()) + " shadowed lights find no room in the shadow atlas of " + std::to_string(atlas) + (settings.light_fold ? std::string(": they fold into the ambient term of their clusters") : std::string(": they cast no shadow")) + " (raise shadow_atlas or turn their shadows off)");
    shadow_lights_dropped_ = dropped;
    // with the fold on, a light without its tile folds into its clusters' ambient term (cluster_cull.slang) instead of drawing unshadowed
    if (settings.light_fold)
        for (std::size_t i = kept; i < pending.size(); ++i)
            if (pending[i].views.front().kind != 0 && pending[i].light + 1u != main_light_) { light_records_[static_cast<std::size_t>(pending[i].light) * 16 + 15] = -1.0f; ++stats_.lights_folded; }
    for (std::size_t i = 0; i < kept; ++i) {
        Pending& p = pending[i];
        const ExtractedLight& l = lights_[p.light];
        for (ShadowView& v : p.views) {
            if (v.kind != 0) v.size >>= p.level;
            if (v.kind == 2) v.texel_world = 2 * static_cast<float>(core::detmath::tan(static_cast<double>(std::clamp(l.light.spot_angle, 1.0f, 170.0f) * 3.14159265f / 360))) / static_cast<float>(v.size);
            if (v.kind == 1) v.texel_world = 2.0f / static_cast<float>(v.size);
            v.depth_bias = kShadowReceiverBiasTexels * v.texel_world;
        }
        // all views of a light consecutive: the shader indexes them from the light's record
        light_records_[static_cast<std::size_t>(p.light) * 16 + 15] = static_cast<float>(shadow_views_.size() + 1);
        for (ShadowView& v : p.views) shadow_views_.push_back(v);
    }
    // The texture is the smallest power of two the accepted views pack into, up to the cap: a larger one at once, a smaller one after kShadowAtlasShrinkFrames.
    const std::uint32_t needed = shadow_atlas::side(shadow_views_, atlas, settings.sun_shadow_cache);
    std::uint32_t side = needed;
    if (shadow_atlas_.valid() && shadow_atlas_size_ <= atlas && needed < shadow_atlas_size_ && shadow_atlas_shrink_ + 1 < kShadowAtlasShrinkFrames) {
        ++shadow_atlas_shrink_;
        side = shadow_atlas_size_;
    } else {
        shadow_atlas_shrink_ = 0;
    }
    if (!shadow_atlas::fits(shadow_views_, side)) side = needed;
    if (!pack_tiles(shadow_views_, side, shadow_pack_order_) && shadow_atlas::fits(shadow_views_, side))
        core::emit(core::Severity::Error, "renderer", "shadow atlas: the views fit a side of " + std::to_string(side) + " by area but did not pack into it");
    shadow_atlas_target_ = side;
    std::vector<std::uint64_t> sun_keys;
    std::vector<ShadowView> sun_moving, sun_strips;
    if (observe) cull_update_picks();
    if (!stats_.portal_sun_skipped) plan_sun_levels(settings, side, sun_keys, sun_moving, sun_strips);
    // spot and point lights: sized by their screen size and placed in their own atlas by the cache, drawn only when something in range changed
    grant_local_shadows(settings, locals);
    for (LocalShadowLight& p : locals) {
        if (p.size == 0) {
            if (settings.light_fold && p.light + 1u != main_light_) { light_records_[static_cast<std::size_t>(p.light) * 16 + 15] = -1.0f; ++stats_.lights_folded; }
            continue;
        }
        light_records_[static_cast<std::size_t>(p.light) * 16 + 15] = static_cast<float>(shadow_views_.size() + 1);
        for (ShadowView& v : p.views) shadow_views_.push_back(v);
    }
    // the moving layers after every light's static views: drawn, never indexed by a light record
    for (LocalShadowLight& p : locals) if (p.size != 0) for (const ShadowView& v : p.moving_views) shadow_views_.push_back(v);
    for (const ShadowView& v : sun_moving) shadow_views_.push_back(v);
    for (const ShadowView& v : sun_strips) shadow_views_.push_back(v);
    plan_overhead(casters_changed);
    setup.reset();
    // the procedural sources' casters of every view at once, culled per view; of a kept level first what its digest needs
    std::vector<std::vector<ProceduralDraw>> procedural_casters;
    if (frame_world_ != nullptr && !procedural_sources_.empty() && !shadow_views_.empty()) {
        std::vector<ShadowView> wide;  // the kept levels as their digests see them
        wide.reserve(shadow_views_.size());
        CasterViews casters;  // procedural casters never move: the moving layers' views collect none
        casters.face = capturing_;
        for (std::size_t vi = 0; vi < shadow_views_.size(); ++vi) {
            const ShadowView& v = shadow_views_[vi];
            if (v.layer == 2 || (v.kept && v.strip)) continue;
            casters.add(vi, v.kept ? wide.emplace_back(wide_level(v, settings.shadow_distance)) : v);
        }
        procedural_casters.resize(shadow_views_.size());
        collect_procedural_casters(settings, view, casters.of, procedural_casters);
    }
    // Casters per view: the cull stage tests every caster against every view and keeps per key its casters in slot order.
    std::optional<core::ZoneSequence> part(std::in_place, "shadow-cull", "renderer");
    struct ViewCull { Frustum frustum; std::optional<ReceiverHull> receivers; float filter_reach; schema::Vec3 anchor; };
    std::vector<ViewCull> culls;
    culls.reserve(shadow_views_.size());
    for (const ShadowView& v : shadow_views_)
        // relative to the view's anchor; how far the filter reads past a caster's edge
        culls.push_back(ViewCull{Frustum::from(v.view_projection), v.has_receivers ? std::optional<ReceiverHull>(ReceiverHull(v)) : std::nullopt, v.texel_world * v.reach, v.sphere_centre});
    const std::size_t view_count = shadow_views_.size();
    std::vector<std::uint32_t> words(view_count * cull::kViewWords, 0u);
    for (std::size_t vi = 0; vi < view_count; ++vi) culls[vi].receivers ? shadow_view_words(culls[vi].frustum, &*culls[vi].receivers, culls[vi].filter_reach, culls[vi].anchor, words.data() + vi * cull::kViewWords)
                                                                      : shadow_view_words(culls[vi].frustum, nullptr, culls[vi].filter_reach, culls[vi].anchor, words.data() + vi * cull::kViewWords);
    for (std::size_t vi = 0; vi < view_count; ++vi) words[vi * cull::kViewWords + cull::kVLayer] = shadow_views_[vi].layer;
    for (std::size_t vi = 0; vi < view_count; ++vi) if (shadow_views_[vi].strip) words[vi * cull::kViewWords + cull::kVImpostor] = std::bit_cast<std::uint32_t>(sun_impostor_reach_);
    for (std::size_t vi = 0; vi < view_count; ++vi) shadow_level_words(shadow_views_[vi], settings.shadow_lod_threshold, words.data() + vi * cull::kViewWords);
    // the views that draw are settled first: a kept tile's casters are not culled
    finish_local_shadows(procedural_casters);
    if (!stats_.portal_sun_skipped) finish_sun_levels(sun_keys, procedural_casters);
    finish_overhead(procedural_casters);
    std::vector<std::uint32_t> counts, drawn;
    for (std::size_t vi = 0; vi < view_count; ++vi) if (shadow_views_[vi].render) drawn.push_back(static_cast<std::uint32_t>(vi));
    cull_shadows(words, drawn, view_count, counts);
    // what of the kept levels draws is known: their terrain, then the plants of every directional view that draws
    if (!procedural_casters.empty()) {
        CasterViews casters;
        for (std::size_t vi = 0; vi < shadow_views_.size(); ++vi) {
            const ShadowView& v = shadow_views_[vi];
            if (!v.kept || v.layer == 2) continue;
            procedural_casters[vi].clear();
            if (v.render) casters.add(vi, v);
        }
        if (!casters.of.empty()) collect_procedural_casters(settings, view, casters.of, procedural_casters);
    }
    std::vector<std::vector<VegetationDraw>> vegetation_casters;
    std::size_t vegetation_view = 0;
    vegetation_draws_.resize(std::min(vegetation_draws_.size(), vegetation_camera_draws_));
    if (vegetation_casts_ && vegetation_source_ != nullptr) {
        CasterViews casters;
        for (std::size_t vi = 0; vi < shadow_views_.size(); ++vi) if (shadow_views_[vi].kind == 0 && shadow_views_[vi].render) casters.add(vi, shadow_views_[vi]);
        vegetation_casters.resize(casters.of.size());
        if (!casters.of.empty()) vegetation_source_->collect_shadows(*this, casters.of, vegetation_casters);
    }
    const bool on_gpu = cull_shadows_on_gpu();
    const std::span<const std::uint32_t> key_order = cull_shadow_order();
    const std::size_t keys = key_order.size();
    const std::uint32_t camera_keys = cull_camera_keys();
    part->next("shadow-lists");
    std::vector<std::uint32_t> view_order;
    const bool low_profile = low_forms(settings);
    for (std::size_t vi = 0; vi < view_count; ++vi) {
        ShadowView& v = shadow_views_[vi];
        v.first_bucket = static_cast<std::uint32_t>(shadow_buckets_.size());
        v.first_arg = static_cast<std::uint32_t>(indirect_args_.size() / 5);
        // a cached view: its atlas keeps its tile
        if (!v.render) { v.bucket_count = 0; continue; }
        // per view its buckets in key order by bindless window (the cull stage's order), so a view switches windows rarely; the GPU's draw every key that can meet the view
        view_order.clear();
        for (const std::uint32_t k : key_order) if (counts[vi * keys + k] != 0) view_order.push_back(k);
        for (const std::uint32_t k : view_order) {
            const CullShadowKey& key = cull_shadow_key(k);
            Bucket b;
            b.window = materials_->window(key.material);
            b.mesh = key.mesh; b.lod = key.lod; b.material = key.material; b.shadow_cull = key.cull; b.outline = key.clip;  // outline carries the clip variant for shadow buckets
            b.flipped = effective_bucket_flipped(key.material, key.flipped);
            b.shared_graph_shadow = key.shared;
            b.program = key.shared ? kLitProgram : key.program;
            b.cull_key = k;
            if (const GpuMaterial* rec = materials_->record(key.material)) {
                b.render_state = make_render_state(material_render_state(*rec));
                b.variant = shadow_program_variant(b.program, *rec, settings, key.clip, low_profile);
                b.record = rec->extension;
            }
            if (key.program == kImpostorProgram && !on_gpu) ++stats_.impostor_shadow_draws;
            const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
            if (on_gpu) {
                b.gpu_arg = camera_keys + static_cast<std::uint32_t>(vi * keys) + k;
                b.first_instance = cull_shadow_first(vi, k);
                b.store_first = key.store_first;
            } else {
                b.first_instance = static_cast<std::uint32_t>(visible_.size());
                cull_shadow_list(vi, k);
                b.instance_count = static_cast<std::uint32_t>(visible_.size()) - b.first_instance;
                stats_.shadow_casters += b.instance_count;
                stats_.shadow_triangles += static_cast<std::uint64_t>(lod.index_count / 3) * b.instance_count;
            }
            if (key.program == kHlodProgram && !on_gpu) ++stats_.hlod_shadow_draws;
            b.layout = meshes_->mesh(b.mesh)->layout;
            indirect_args_.push_back(lod.index_count); indirect_args_.push_back(b.instance_count); indirect_args_.push_back(0); indirect_args_.push_back(0); indirect_args_.push_back(0);
            if (!key.clip && !program_has_shadow_stages(b.program) && !on_gpu) ++stats_.shadow_depth_draws;
            shadow_buckets_.push_back(std::move(b));
            ++stats_.shadow_draws;
            if (v.kind == 0) ++stats_.sun_shadow_draws;
        }
        // indirect draws that cast: the graph's ShadowCaster stages place the instances from the draw's buffer
        const ViewCull& vc = culls[vi];
        const schema::Vec3 anchor = vc.anchor;
        for (const QueuedIndirect& d : frame_indirect_draws_) {
            if (d.params.shadow_casting_mode == ShadowCastingMode::Off || (d.params.layers & camera_.camera.layers) == 0 || v.layer == 1 || v.kind == kOverheadView) continue;  // indirect casters move: a light's moving layer draws them
            if (d.params.has_bounds) {
                const schema::Vec3 rlo = sub(d.params.bounds_min, anchor), rhi = sub(d.params.bounds_max, anchor);
                if (!vc.frustum.intersects_box(rlo, rhi)) continue;
                const float lo[4] = {rlo.x, rlo.y, rlo.z, 0}, hi[4] = {rhi.x, rhi.y, rhi.z, 0};
                if (vc.receivers && !vc.receivers->reaches_box(lo, hi, vc.filter_reach)) { ++stats_.shadow_casters_culled; continue; }
            }
            IndirectTarget t;
            if (!resolve_indirect(d, t) || !material_casts_shadows(t.program, *t.record)) continue;
            Bucket b;
            b.window = materials_->window(t.material);
            b.program = t.program;
            b.shadow_cull = shadow_caster_cull(t.program, *t.record);
            b.outline = material_static_shadow_clip(*t.record);
            b.flipped = effective_bucket_flipped(t.material, mat4_det3x3(d.world) < 0.0f);
            if (caster_refused(CasterId{t.material, meshes_->mesh(t.mesh) != nullptr ? meshes_->mesh(t.mesh)->layout : 0u, b.flipped})) continue;
            b.render_state = make_render_state(material_render_state(*t.record)); b.variant = shadow_program_variant(t.program, *t.record, settings, false, low_profile); b.record = t.record->extension;
            const std::size_t before = shadow_buckets_.size();
            emit_indirect(d, t, b, shadow_buckets_, true, [&](const DrawBounds& box) {
                const schema::Vec3 rlo = sub(box.min, anchor), rhi = sub(box.max, anchor);
                const float lo[4] = {rlo.x, rlo.y, rlo.z, 0}, hi[4] = {rhi.x, rhi.y, rhi.z, 0};
                return vc.frustum.intersects_box(rlo, rhi) && (!vc.receivers || vc.receivers->reaches_box(lo, hi, vc.filter_reach));
            });
            const std::uint32_t added = static_cast<std::uint32_t>(shadow_buckets_.size() - before);
            stats_.shadow_draws += added;
            stats_.indirect_shadow_draws += added;
            if (v.kind == 0) stats_.sun_shadow_draws += added;
        }
        // vegetation casters: the source listed each directional view its own, one bucket a class and page (manual 48)
        if (v.kind == 0 && vegetation_view < vegetation_casters.size()) {
            for (VegetationDraw& d : vegetation_casters[vegetation_view++]) {
                const GpuMesh* mesh = meshes_->mesh(d.mesh);
                const GpuMaterial* rec = materials_->record(d.material);
                if (!d.buffer.valid()) owed_whole_ = true;  // the upload failed: the tiles kept without these plants draw again
                if (mesh == nullptr || d.lod >= mesh->lods.size() || rec == nullptr || !d.buffer.valid() || d.keys.empty()) continue;
                Bucket b;
                b.window = materials_->window(d.material);
                b.mesh = d.mesh; b.lod = d.lod; b.material = d.material;
                b.program = material_program(materials_->shader_of(d.material));
                if (!program_has_shadow_stages(b.program) || !material_casts_shadows(b.program, *rec) || caster_refused(CasterId{d.material, mesh->layout, false})) continue;
                b.shadow_cull = shadow_caster_cull(b.program, *rec);
                b.render_state = make_render_state(material_render_state(*rec)); b.variant = rec->variant; b.record = rec->extension;
                b.procedural = true;
                b.draw_buffer = d.buffer; b.draw_base = d.list_word; b.draw_stride = d.words;
                b.vegetation = static_cast<std::uint32_t>(vegetation_draws_.size());
                b.layout = mesh->layout;
                indirect_args_.push_back(mesh->lods[d.lod].index_count); indirect_args_.push_back(0); indirect_args_.push_back(0); indirect_args_.push_back(0); indirect_args_.push_back(0);
                const auto [plants, plant_triangles] = vegetation_counts(d);
                stats_.shadow_casters += plants;
                stats_.shadow_triangles += plant_triangles;
                vegetation_draws_.push_back(std::move(d));
                shadow_buckets_.push_back(std::move(b));
                ++stats_.shadow_draws;
                ++stats_.sun_shadow_draws;
                ++stats_.vegetation_shadow_draws;
            }
        }
        // procedural casters through their program's own ShadowCaster stages, one draw each (the terrain's nodes of this view)
        if (vi < procedural_casters.size() && v.layer != 2) {
            for (const ProceduralDraw& d : procedural_casters[vi]) {
                const GpuMesh* mesh = meshes_->mesh(d.mesh);
                const GpuMaterial* rec = materials_->record(d.material);
                if (mesh == nullptr || mesh->lods.empty() || rec == nullptr || d.instance_count == 0 || (d.layers & camera_.camera.layers) == 0 || caster_refused(CasterId{d.material, mesh->layout, false})) continue;
                Bucket b;
                b.window = materials_->window(d.material);
                b.mesh = d.mesh; b.lod = 0; b.material = d.material;
                b.program = material_program(materials_->shader_of(d.material));
                b.shadow_cull = shadow_caster_cull(b.program, *rec);
                if (!program_has_shadow_stages(b.program)) continue;
                b.render_state = make_render_state(material_render_state(*rec)); b.variant = rec->variant; b.record = rec->extension;
                b.draw_buffer = d.draw_buffer; b.draw_base = d.draw_base; b.draw_stride = d.draw_stride; b.terrain_range = d.terrain_range;
                if (const auto* work = view_work()) b.outside_camera = !work->camera.intersects_box(sub(d.bounds_min, render_origin_), sub(d.bounds_max, render_origin_));
                b.first_instance = static_cast<std::uint32_t>(visible_.size());
                GpuInstance gi{};
                const Mat4 id;
                std::memcpy(gi.world, id.m, 64); std::memcpy(gi.prev_world, id.m, 64); std::memcpy(gi.world_inverse_transpose, id.m, 64);
                gi.material = MaterialStore::gpu_index(d.material); gi.layers = d.layers;
                visible_.push_back({store_transient(gi), 0u});
                b.instance_count = d.instance_count;
                b.index_count = d.index_count != 0 ? d.index_count : mesh->lods[0].index_count;
                b.layout = mesh->layout;
                stats_.shadow_triangles += static_cast<std::uint64_t>(b.index_count / 3) * b.instance_count;
                if (settings.triangle_budget != 0) triangle_frame_.shadows.fixed(static_cast<std::uint64_t>(b.index_count / 3) * b.instance_count);
                stats_.shadow_casters += b.instance_count;
                indirect_args_.push_back(b.index_count); indirect_args_.push_back(b.instance_count); indirect_args_.push_back(0); indirect_args_.push_back(0); indirect_args_.push_back(0);
                shadow_buckets_.push_back(std::move(b));
                ++stats_.shadow_draws;
                if (v.kind == 0) ++stats_.sun_shadow_draws;
            }
        }
        v.bucket_count = static_cast<std::uint32_t>(shadow_buckets_.size()) - v.first_bucket;
    }
    part.reset();
    stats_.shadow_views = static_cast<std::uint32_t>(shadow_views_.size());
    const core::ScopedZone table_zone("shadow-view-table", "renderer");
    const float atlas_f = static_cast<float>(shadow_atlas_target_), local_f = static_cast<float>(std::max(1u, stats_.local_shadow_atlas));
    // the local shadow debug view: per light whether its moving layer drew this frame
    std::vector<std::uint8_t> moving_drawn;
    if (settings.debug_view == kLocalShadowDebugView) {
        moving_drawn.assign(lights_.size(), 0);
        for (const ShadowView& v : shadow_views_) if (v.layer == 2 && v.render && v.light < moving_drawn.size()) moving_drawn[v.light] = 1;
    }
    // Directional lights pack penumbra half-tan into LightData::spot.y and tier into LightData::position_range.w.
    for (std::size_t i = 0; i < lights_.size() && i * 16 + 15 < light_records_.size(); ++i) {
        const Light& lc = lights_[i].light;
        if (lc.kind != LightKind::Directional) continue;
        ShadowPenumbraDirectional pen = lc.soft_shadows ? compute_directional_penumbra(settings.shadow_penumbra, lc.source_angle) : ShadowPenumbraDirectional{};
        if (!penumbra_compiled()) {
            if (pen.tier > 0.0f) warn_low_penumbra();
            pen = ShadowPenumbraDirectional{};
        }
        if (pen.tier > 0.0f) ++stats_.shadow_penumbra_records;
        light_records_[i * 16 + 13] = pen.half_tan;
        light_records_[i * 16 + 3] = pen.tier;
    }
    const bool soft_moving = std::any_of(shadow_views_.begin(), shadow_views_.end(), [](const ShadowView& v) { return v.kind == 0 && v.layer == 2 && v.moving_soft > 0; });
    if (!soft_moving || !ensure_shadow_near()) shadow_near_program_ = nullptr;
    std::vector<float> moving_cells;
    for (const ShadowView& v : shadow_views_) {
        float rec[32];
        std::memcpy(rec, v.view_projection.m, 64);
        const float tile_atlas = v.kind == 0 ? atlas_f : local_f;  // a spot's or point face's tile is in the local atlas
        rec[16] = static_cast<float>(v.x) / tile_atlas; rec[17] = static_cast<float>(v.y) / tile_atlas; rec[18] = static_cast<float>(v.size) / tile_atlas; rec[19] = static_cast<float>(v.filter);
        rec[20] = v.depth_bias; rec[21] = v.blend_end; rec[22] = v.kind == 0 && v.layered ? -1.0f - static_cast<float>(v.moving_view) : v.local() ? static_cast<float>(v.kind) : 0.0f; rec[23] = v.kind == 0 ? static_cast<float>(levels) : 0.0f;
        // Local shadow views pack penumbra scale into ShadowData::params.y and tier into ShadowData::params.w.
        if (v.local() && v.light < lights_.size() && lights_[v.light].light.soft_shadows) {
            const ShadowPenumbraLocal pen = compute_local_penumbra(settings.shadow_penumbra, lights_[v.light].light.source_radius, v.texel_world);
            if (penumbra_compiled()) {
                rec[21] = pen.scale;
                rec[23] = pen.tier;
                if (pen.tier > 0.0f) ++stats_.shadow_penumbra_records;
            } else if (pen.tier > 0.0f) {
                warn_low_penumbra();
            }
        }
        // the debug view reads what drew this frame beside the kind: 16 the static tiles, 32 the moving layer
        if (!moving_drawn.empty() && v.local()) rec[22] += (v.render ? 16.0f : 0.0f) + (v.light < moving_drawn.size() && moving_drawn[v.light] != 0 ? 32.0f : 0.0f);
        rec[24] = v.sphere_centre.x; rec[25] = v.sphere_centre.y; rec[26] = v.sphere_centre.z; rec[27] = v.sphere_radius * v.sphere_radius;
        // a layered spot or point view: its moving layer's tile in 16-texel steps, plus one (lighting.slang shadow_punctual_on)
        if (v.kind != 0 && v.layered) rec[27] = static_cast<float>((v.moving_x / 16u) + (v.moving_y / 16u) * 1024u + 1u);
        rec[28] = v.forward.x; rec[29] = v.forward.y; rec[30] = v.forward.z;
        rec[31] = v.light < lights_.size() ? std::clamp(lights_[v.light].light.shadow_strength, 0.0f, 1.0f) : 1.0f;
        // a sun level's moving tile: the record of its cells, behind the views' (lighting.slang shadow_moving_tile)
        if (v.kind == 0 && v.layer == 2) {
            rec[21] = camera_.camera.orthographic ? -pixel_size(settings, 1) : pixel_size(settings, 1);  // a pixel's width a metre away, below 0 at every distance
            rec[31] = v.moving_soft;
            rec[23] = static_cast<float>(shadow_views_.size() + moving_cells.size() / 32);
            for (std::size_t first = 0; first < v.moving_cells.size(); first += 16) {
                Mat4 rows;
                for (int r = 0; r < 16; ++r) rows.at(r / 4, r % 4) = static_cast<float>(v.moving_cells[first + static_cast<std::size_t>(r)]);
                moving_cells.insert(moving_cells.end(), rows.m, rows.m + 16);
                moving_cells.insert(moving_cells.end(), 16, 0.0f);
            }
        }
        shadow_records_.insert(shadow_records_.end(), rec, rec + 32);
    }
    shadow_records_.insert(shadow_records_.end(), moving_cells.begin(), moving_cells.end());
    (void)view;
}

// The near map's texture and program; false while the program is not there: the moving casters' shadows have a hard sun's edge until it is.
bool Renderer::ensure_shadow_near() {
    constexpr r::Format kFormat = r::Format::RG32Float;
    if (!penumbra_compiled() || !device_.supports_format(kFormat, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) return false;
    std::string error;
    shadow_near_program_ = fullscreen_program("shadow_near.slang", "fsNear", kFormat, 1, Blend::None, error);
    if (shadow_near_program_ == nullptr) { core::emit(core::Severity::Error, "renderer", "shadow near map: " + error); return false; }
    if (!program_ready_off_frame(*shadow_near_program_)) return false;
    if (shadow_near_.valid() && shadow_near_side_ == shadow_atlas_target_) return true;
    if (shadow_near_.valid()) device_.destroy(shadow_near_);
    r::TextureDesc d;
    d.width = std::max(1u, shadow_atlas_target_ / 8);
    d.height = std::max(1u, shadow_atlas_target_ / 16);
    d.format = kFormat;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    d.name = "shadow-near";
    shadow_near_ = device_.create_texture(d);
    shadow_near_side_ = shadow_atlas_target_;
    shadow_near_state_ = r::ResourceState::Common;
    return shadow_near_.valid();
}

// Every moving tile's square of the near map, from the atlas as this frame reads it.
rendergraph::TextureId Renderer::shadow_near_record(rendergraph::Graph& graph, rendergraph::TextureId atlas) {
    if (shadow_near_program_ == nullptr || !shadow_near_.valid() || shadow_near_side_ != shadow_atlas_size_) return {};
    const rendergraph::TextureId map = graph.import_texture(shadow_near_, shadow_near_state_, "shadow-near");
    rendergraph::PassDesc p;
    p.name = "shadow-near";
    rendergraph::PassAttachment a;
    a.texture = map;
    a.load = r::LoadOp::DontCare;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.reads = {rendergraph::ResourceUse{atlas, rendergraph::Access::ShaderRead}};
    p.execute = [this, atlas](rendergraph::PassContext& ctx) {
        const std::uint32_t top = shadow_atlas_size_ / 2;
        ctx.list.set_pipeline(shadow_near_program_->pipeline());
        for (const ShadowView& v : shadow_views_) {
            if (v.kind != 0 || v.layer != 2 || v.shared || v.y < top) continue;
            const std::uint32_t x = v.x / 8, y = (v.y - top) / 8, side = v.size / 8;
            ctx.list.set_viewport(r::Viewport{static_cast<float>(x), static_cast<float>(y), static_cast<float>(side), static_cast<float>(side), 0, 1});
            ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), side, side});
            const std::uint32_t push[4] = {device_.bindless_index(ctx.texture(atlas)), top, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        }
    };
    (void)graph.add_pass(std::move(p));
    graph.export_resource(map, r::ResourceState::ShaderRead, shadow_near_state_);
    return map;
}

bool Renderer::sun_cutout_coverage(const ShadowView& view, const RenderSettings& settings) const noexcept {
    if (view.kind != 0 || view.filter == 0 || !penumbra_compiled() || settings.shadow_penumbra == ShadowPenumbraTier::Off) return false;
    const Light& sun = lights_[view.light].light;
    return sun.soft_shadows && sun.source_angle > 0;
}

void Renderer::plan_sun_levels(const RenderSettings& settings, std::uint32_t side, std::vector<std::uint64_t>& keys, std::vector<ShadowView>& moving_views, std::vector<ShadowView>& strips) {
    namespace ls = local_shadows;
    ls::Cache& cache = *local_shadow_cache_;
    const bool track = history();
    keys.assign(shadow_views_.size(), 0);
    const bool cached = settings.sun_shadow_cache && !shadow_views_.empty();
    const SunCacheTime time(stats_.sun_shadow_cache_ms, "sun-shadow-cache");
    sun_shadow_load_ = cached;
    // Z-order packing places the first half of the texels in the top half of the atlas.
    const bool top_half = shadow_atlas::fits(shadow_views_, side, true);
    // another render may use the lower half only where the frame camera's levels all lie in the top half of this side
    const bool lower_free = !track && top_half && cache.sun_top_half && cache.sun_side == side;
    const auto fb = [](float v) { return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(v)); };
    // what every tile depends on beyond its own record: the world, the casters' forms, the render origin and the programs
    std::uint64_t sig = core::hash_combine(frame_world_ != nullptr ? frame_world_->id() : 0u, fb(settings.lod_bias));
    sig = core::hash_combine(sig, caster_level_key(settings));
    sig = core::hash_combine(core::hash_combine(sig, fb(settings.shadow_lod_threshold)), settings.shadow_lod_groups ? 1u : 0u);
    sig = core::hash_combine(sig, (settings.lod_cross_fade ? 1u : 0u) | (low_forms(settings) ? 2u : 0u));
    sig = core::hash_combine(core::hash_combine(sig, (fb(render_origin_.x) << 32) | fb(render_origin_.y)), fb(render_origin_.z));
    for (double d : {scene_origin_flat_.x, scene_origin_flat_.y, scene_origin_flat_.z}) sig = core::hash_combine(sig, std::bit_cast<std::uint64_t>(d));
    sig = core::hash_combine(sig, programs_.size());
    sig = core::hash_combine(sig, census_flipped_serial_);
    // another camera or a capture draws over the frame camera's tiles where the lower half is not free
    if (!cached || (track && sig != cache.sun_signature) || (!track && !lower_free) || (track && sun_cache_emptied_)) { cache.sun_levels.clear(); if (track) cache.sun_signature = sig; }
    if (track) { sun_cache_emptied_ = false; cache.sun_side = side; cache.sun_top_half = top_half; }
    sun_impostor_reach_ = 0;
    if (!cached) return;
    // the casters at rest whose shadow pick changed since the frame camera's last render (a LOD, cross-fade, impostor or far-field switch)
    std::vector<ls::PickChange> picked;
    if (track) cull_pick_changes(picked, sun_impostor_reach_, stats_.sun_shadow_picks);
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    const bool fresh = !shadow_atlas_.valid() || shadow_atlas_size_ != side;
    const std::uint32_t generation = shadow_atlas_generation_ + (fresh ? 1u : 0u);
    std::uint32_t level = 0;
    for (std::size_t vi = 0; vi < shadow_views_.size(); ++vi) {
        ShadowView& v = shadow_views_[vi];
        level = vi > 0 && shadow_views_[vi - 1].light == v.light ? level + 1 : 0;
        v.render = true;
        // another camera or a capture draws its levels into the lower half where it is free; the frame camera's levels stay
        if (!track) {
            if (lower_free) { v.y += side / 2; cache.sun_lower_written = true; }
            continue;
        }
        // the whole level, not the camera's view of it: a turning camera keeps what a level holds
        const schema::Vec3 dir = v.forward;
        schema::Vec3 right = vcross(dir, up_for(dir));
        right = mul(right, 1.0f / std::max(len(right), 1e-6f));
        const schema::Vec3 up = vcross(right, dir);
        const float r = v.sphere_radius;
        v.kept = true;
        schema::Vec3 seen[8];
        std::copy(std::begin(v.receivers), std::end(v.receivers), std::begin(seen));
        VegetationLevel plants;
        if (vegetation_casts_ && vegetation_source_ != nullptr) vegetation_source_->sun_level(v, plants);
        // the square across the light; along it the depth grid's cell, which a step of the centre along the light keeps
        const auto box = [&](ShadowView& to, float a0, float a1, float b0, float b1) {
            int k = 0;
            for (const float a : {a0, a1}) for (const float b : {b0, b1}) for (const float c : {v.depth_centre - v.depth_half, v.depth_centre + v.depth_half})
                to.receivers[k++] = {right.x * a + up.x * b + dir.x * c, right.y * a + up.y * b + dir.y * c, right.z * a + up.z * b + dir.z * c};
            to.has_receivers = true;
        };
        box(v, -r, r, -r, r);
        // with the frame camera's levels in the top half, a level's static tile holds its casters at rest and its moving tile, half the side below, the moving ones
        v.layer = top_half ? 1u : 0u;
        const ExtractedLight& l = lights_[v.light];
        const std::uint64_t key = core::hash_combine(l.entity != 0 ? l.entity : (0x8000000000000000ull | v.light), level);
        keys[vi] = key;
        // the record but the level's place across the light: the projection's axes and scales (direction, radius, depth range), the depth grid, the tile and the atlas
        std::uint64_t record = core::hash_combine(generation, side);
        for (int row = 0; row < 4; ++row) for (int col = 0; col < 3; ++col) record = core::hash_combine(record, fb(v.view_projection.at(row, col)));
        record = core::hash_combine(record, static_cast<std::uint64_t>(v.grid_depth));
        record = core::hash_combine(record, (static_cast<std::uint64_t>(v.x) << 32) | v.y);
        record = core::hash_combine(record, (static_cast<std::uint64_t>(v.size) << 8) | (sun_cutout_coverage(v, settings) ? 4u : 0u) | v.filter);
        record = core::hash_combine(record, fb(v.reach));
        record = core::hash_combine(record, (fb(v.sphere_radius) << 32) | v.layer);
        record = core::hash_combine(record, plants.record);
        if (settings.shadow_lod_threshold > 0) record = core::hash_combine(record, vi);
        ls::Cache::SunLevel& e = cache.sun_levels[key];
        // a level unlisted in the frame camera's last render missed that frame's caster changes
        bool render = !e.content || e.record != record || e.seen + 1 != cache.frame;
        if (view_work()) {
            if (fresh && shadow_atlas_size_ != 0) v.work_reasons |= ViewWork::Resize;
            if (!e.content || e.seen + 1 != cache.frame) v.work_reasons |= ViewWork::Cold;
            else if (e.record != record) v.work_reasons |= ViewWork::Record;
        }
        e.seen = cache.frame;
        const std::int64_t step_x = v.grid_x - e.grid_x, step_y = v.grid_y - e.grid_y;
        if (view_work() && e.content && (step_x || step_y)) v.work_reasons |= ViewWork::Camera;
        e.grid_x = v.grid_x;
        e.grid_y = v.grid_y;
        const ReceiverHull hull(v);
        const float margin = v.texel_world * v.reach;
        const auto reaches = [&](const ls::Box& b) {
            if (!(std::fabs(b.lo.x) < 1e30f && std::fabs(b.lo.y) < 1e30f && std::fabs(b.lo.z) < 1e30f && std::fabs(b.hi.x) < 1e30f && std::fabs(b.hi.y) < 1e30f && std::fabs(b.hi.z) < 1e30f)) return true;
            const float lo[4] = {b.lo.x - v.sphere_centre.x, b.lo.y - v.sphere_centre.y, b.lo.z - v.sphere_centre.z, 0}, hi[4] = {b.hi.x - v.sphere_centre.x, b.hi.y - v.sphere_centre.y, b.hi.z - v.sphere_centre.z, 0};
            return hull.reaches_box(lo, hi, margin);
        };
        // a strip of columns [c0, c1) and rows [r0, r1): its scissor, and its receivers across the light (columns along right, rows down along up)
        const float t = v.texel_world, half = static_cast<float>(v.size) / 2;
        const auto strip = [&](std::uint32_t c0, std::uint32_t c1, std::uint32_t r0, std::uint32_t r1, bool rect) {
            if (c1 <= c0 || r1 <= r0) return;
            ShadowView sv = v;
            sv.scroll = false; sv.scroll_x = sv.scroll_y = 0;
            sv.strip = true;
            sv.rect = rect;
            sv.render = true;
            sv.clip_x = c0; sv.clip_y = r0; sv.clip_w = c1 - c0; sv.clip_h = r1 - r0;
            box(sv, (static_cast<float>(c0) - half) * t, (static_cast<float>(c1) - half) * t, (half - static_cast<float>(r1)) * t, (half - static_cast<float>(r0)) * t);
            strips.push_back(sv);
        };
        // casters at rest that appeared, left or changed, casters that moved between rest and motion, and changed picks: each box's rect of the tile
        std::vector<SunRect> rects;
        const auto dirty = [&](const ls::Box& b) {
            if (render || !reaches(b)) return;
            if (view_work()) v.work_reasons |= ViewWork::Caster;
            SunRect q;
            if (!finite_box(b)) render = true;
            else if (sun_rect_of(v, b, q)) rects.push_back(q);
            if (rects.size() > kSunRectBoxes) { SunRect all = rects.front(); for (const SunRect& w : rects) all = {std::min(all.c0, w.c0), std::max(all.c1, w.c1), std::min(all.r0, w.r0), std::max(all.r1, w.r1)}; rects.assign(1, all); }
        };
        for (const ls::Box& b : caster_rest_boxes_) dirty(b);
        for (const ls::Box& b : caster_switched_boxes_) dirty(b);
        for (const ls::PickChange& b : picked) if (((b.views >> std::min<std::size_t>(vi, ls::kPickViews)) & 1u) != 0) dirty(b.box);
        for (const ls::Box& b : plants.changed) dirty(b);
        if (!render && !merge_sun_rects(rects, v.size)) render = true;
        // plants that rest here and still sway: the bands their way asks for, once round before it is a texel, the levels half a turn apart
        for (std::int64_t& line : e.turn_lines.at) line += e.turn_lines.columns ? -step_x : step_y;
        e.turn_due += plants.turn;
        if (view_work() && e.turn_due >= 1) v.work_reasons |= ViewWork::Wind;
        render = render || !(e.turn_due < static_cast<float>(kSunTurnBands));
        if (render) { e.turn_due = 0; e.turn = level % 2 * (kSunTurnBands / 2); e.turn_lines = {}; }
        const auto line = [&](std::uint32_t band) { return band == 0 ? 0u : band == kSunTurnBands ? v.size : static_cast<std::uint32_t>(std::clamp<std::int64_t>(e.turn_lines.at[band], 0, v.size)); };
        for (std::uint32_t bands = 0; e.turn_due >= 1.0f; e.turn_due -= 1.0f) {
            ++v.wind_bands;
            if (e.turn == 0 || e.turn_lines.at.front() == e.turn_lines.at.back()) e.turn_lines = turn_lines_of(v, plants.resting, plants.work, e.turn_lines.columns);
            const std::uint32_t l0 = line(e.turn), l1 = line(e.turn + 1);
            const bool columns = e.turn_lines.columns;
            if (l0 < l1 && bands > 0 && (columns ? rects.back().c1 : rects.back().r1) == l0) (columns ? rects.back().c1 : rects.back().r1) = l1;
            else if (l0 < l1) { rects.push_back(columns ? SunRect{l0, l1, 0, v.size} : SunRect{0, v.size, l0, l1}); ++bands; }
            e.turn = (e.turn + 1) % kSunTurnBands;
        }
        const std::uint32_t every = std::max(1u, sun_update_ >> (3 - std::min(level, 3u)));
        // the moving casters that reach the level, by caster, and the square they take: a tile drawn in every frame holds what this camera's receivers need
        MovingFit fit(v, right, up, every <= 1 ? seen : v.receivers, camera_.world.transform_point({0, 0, 0}));
        const bool blend = top_half && sun_update_ > 1 && vi + 1 < shadow_views_.size() && shadow_views_[vi + 1].light == v.light;
        const float inner = 0.87f * v.sphere_radius - margin, outer = v.blend_end + margin;
        bool touches = false;
        const auto include = [&](const ls::Box& b) {
            if (!reaches(b)) return false;
            if (blend && !touches) touches = sun_cells::touches_band(b, eye, inner, outer);
            fit.add(b);
            return true;
        };
        e.now.clear();
        for (std::size_t b = 0; b < cache.moving_boxes.size(); ++b) if (include(cache.moving_boxes[b])) e.now.push_back(b < cache.moving_keys.size() ? cache.moving_keys[b] : b);
        for (std::size_t b = 0; b < plants.moving.size(); ++b) if (include(plants.moving[b])) e.now.push_back(plants.moving_keys[b]);
        std::sort(e.now.begin(), e.now.end());
        const bool moving = !e.now.empty();
        e.record = record;
        e.content = true;
        // no room for a moving tile: a moving caster draws the level whole, and once more after none reaches it, so a caster that stopped or left casts no more
        if (view_work() && !top_half && (moving || e.moving)) v.work_reasons |= ViewWork::Caster;
        if (!top_half) render = render || moving || e.moving;
        e.moving = !top_half && moving;
        // a step across the light: the kept depths move by whole texels and only the strips that enter draw (a step of the tile or more draws it whole)
        const std::int64_t n = static_cast<std::int64_t>(v.size);
        if (!render && (step_x != 0 || step_y != 0)) {
            if (step_x <= -n || step_x >= n || step_y <= -n || step_y >= n) render = true;
            else {
                v.scroll = true;
                v.scroll_x = static_cast<std::int32_t>(step_x);
                v.scroll_y = static_cast<std::int32_t>(-step_y);
                const std::uint32_t sx = static_cast<std::uint32_t>(std::abs(v.scroll_x)), sy = static_cast<std::uint32_t>(std::abs(v.scroll_y));
                const std::uint32_t c0 = v.scroll_x > 0 ? v.size - sx : 0, c1 = v.scroll_x > 0 ? v.size : sx;
                strip(c0, c1, 0, v.size, false);
                const std::uint32_t r0 = v.scroll_y > 0 ? v.size - sy : 0, r1 = v.scroll_y > 0 ? v.size : sy;
                strip(v.scroll_x > 0 ? 0 : sx, v.scroll_x > 0 ? v.size - sx : v.size, r0, r1, false);
            }
        }
        // the rects after the scroll's copies, in the level's new place
        if (!render) for (const SunRect& q : rects) strip(q.c0, q.c1, q.r0, q.r1, true);
        v.render = render;
        e.band = false;
        if (!top_half || !moving) { e.moving_content = false; e.movers.clear(); continue; }
        // without intervals the band is not looked at: the tiles may hold a caster in the blend when intervals start
        e.band = sun_update_ <= 1 || touches;
        // the moving tile: the moving casters alone, in a square of its own (manual 15, "The moving tile"); the lookup multiplies the light both tiles leave
        ShadowView m = v;
        m.layer = 2;
        m.y = v.y + side / 2;
        {
            const float texels = static_cast<float>(v.size) / 2;
            m.moving_soft = moving_penumbra(settings, v, fit.tall);
            const float nearest = pixel_size(settings, std::sqrt(fit.near2)), farthest = pixel_size(settings, std::sqrt(fit.far2)), wide = m.moving_soft / kMovingPenumbraTexels;
            const float fine = penumbra_compiled() ? std::max(kMovingNearPixels * nearest, kMovingFarPixels * farthest) : kMovingFixedPixels[std::min(v.filter, 3u)] * nearest;
            const float need = std::max(fit.extent() / (1 - kMovingGuardTexels / texels), texels * std::max(wide, fine));
            ls::Cache::MovingSquare& was = cache.moving_squares[key];
            const float square = fit.empty() ? v.sphere_radius : std::min(quarter_octave(need, was.half), v.sphere_radius);
            was = {square, cache.frame};
            const bool whole = square >= v.sphere_radius;
            const float mid_u = whole ? 0.0f : (fit.lo[0] + fit.hi[0]) / 2, mid_v = whole ? 0.0f : (fit.lo[1] + fit.hi[1]) / 2;
            const double texel = 2.0 * dbl(square) / static_cast<double>(v.size);
            const D3 at = moving_anchor(v, world_origin_double());
            m.moving_half = square;
            m.grid_x = core::saturate_cast<std::int64_t>(std::round((ddot(at, fit.u) + dbl(mid_u)) / texel));
            m.grid_y = core::saturate_cast<std::int64_t>(std::round((ddot(at, fit.v) + dbl(mid_v)) / texel));
            // as far as the search and the filter read: the widest penumbra, or the filter over the pixel of a receiver half as far again as the casters
            const float reach = penumbra_compiled() ? std::max(m.moving_soft, 0.9f * farthest) + 2 * static_cast<float>(texel) : 1e30f;
            fit.cells(square, mid_u, mid_v, std::min(reach, kMovingGuardTexels * static_cast<float>(texel)), m.moving_cells);
        }
        // every n-th frame by its level (high every frame), and whatever the interval when its static tile draws or scrolls, it holds no draw of this
        // record and place, another render drew into the lower half, or its moving casters changed (no double shadow, none of a destroyed caster, none missing)
        const bool due = every <= 1 || cache.frame % every == 0;
        m.render = render || v.scroll || !e.moving_content || cache.sun_lower_written || e.now != e.movers || due || e.moving_seen;
        if (view_work()) {
            if (e.now != e.movers) m.work_reasons |= ViewWork::Caster;
            if (due) m.work_reasons |= ViewWork::Interval;
            if (!e.moving_content) m.work_reasons |= ViewWork::Cold;
        }
        // drawn in every frame it holds the casters this camera's receivers need, else the level's
        e.seen_alone = every <= 1;
        if (e.seen_alone) std::copy(std::begin(seen), std::end(seen), std::begin(m.receivers));
        place_moving_tile(m, v);
        // a moving caster whose shadow reaches the blend into the next level: the next level's moving tile draws with this one (finish_sun_levels)
        if (touches) ++stats_.sun_blend_direct;
        if (blend && !touches) {
            sun_reach_boxes();
            const auto column = column_of(eye, right, up, dir, v.sphere_radius, v.size, v.filter, settings.shadow_distance);
            if (e.blend_grid.update(column, right, up, dir, cache.sun_boxes)) ++stats_.sun_blend_grids_built;
            else ++stats_.sun_blend_grids_kept;
            const LevelCells& cells = *e.blend_grid.cells;
            const auto in_blend = [&](const ls::Box& mb) {
                if (!reaches(mb)) return false;
                if (!finite_box(mb)) return true;
                // the box and the box moved along the light to the deepest receiver under it: the hull of the two holds its shadow
                const float down = cells.below(mb);
                const ls::Box end{{mb.lo.x + dir.x * down, mb.lo.y + dir.y * down, mb.lo.z + dir.z * down}, {mb.hi.x + dir.x * down, mb.hi.y + dir.y * down, mb.hi.z + dir.z * down}};
                const schema::Vec3 lo{std::min(mb.lo.x, end.lo.x), std::min(mb.lo.y, end.lo.y), std::min(mb.lo.z, end.lo.z)}, hi{std::max(mb.hi.x, end.hi.x), std::max(mb.hi.y, end.hi.y), std::max(mb.hi.z, end.hi.z)};
                const schema::Vec3 near_p{std::clamp(eye.x, lo.x, hi.x), std::clamp(eye.y, lo.y, hi.y), std::clamp(eye.z, lo.z, hi.z)};
                // the hull's farthest point from the camera is a corner of one of the two boxes
                float farthest = 0;
                for (const ls::Box* q : {&mb, &end})
                    for (int k = 0; k < 8; ++k) farthest = std::max(farthest, len(sub({(k & 1) ? q->hi.x : q->lo.x, (k & 2) ? q->hi.y : q->lo.y, (k & 4) ? q->hi.z : q->lo.z}, eye)));
                return len(sub(near_p, eye)) <= outer && farthest >= inner;
            };
            e.band = std::any_of(cache.moving_boxes.begin(), cache.moving_boxes.end(), in_blend) || std::any_of(plants.moving.begin(), plants.moving.end(), in_blend);
        }
        m.scroll = false; m.scroll_x = m.scroll_y = 0;
        v.layered = true;
        v.moving_x = m.x;
        v.moving_y = m.y;
        moving_views.push_back(m);
    }
    for (auto it = cache.sun_levels.begin(); it != cache.sun_levels.end();) {
        if (it->second.seen != cache.frame && cache.frame - it->second.seen > ls::kUnseenFrames) it = cache.sun_levels.erase(it); else ++it;
    }
    for (auto it = cache.moving_squares.begin(); it != cache.moving_squares.end();) {
        if (cache.frame - it->second.seen > ls::kUnseenFrames) it = cache.moving_squares.erase(it); else ++it;
    }
    for (auto it = cache.sun_turns.begin(); it != cache.sun_turns.end();) {
        if (it->second.seen != cache.frame && cache.frame - it->second.seen > ls::kUnseenFrames) it = cache.sun_turns.erase(it); else ++it;
    }
}

// The view of a moving tile on its square: the level's projection turned about the light and scaled, its anchor the square's centre at the level's depth.
void Renderer::place_moving_tile(ShadowView& m, const ShadowView& v) const {
    const schema::Vec3 dir = v.forward;
    schema::Vec3 right = vcross(dir, up_for(dir));
    right = mul(right, 1.0f / std::max(len(right), 1e-6f));
    const MovingFit axes(v, right, vcross(right, dir), v.receivers);
    const double texel = 2.0 * dbl(m.moving_half) / static_cast<double>(v.size);
    const D3 at = moving_anchor(v, world_origin_double());
    const double du = static_cast<double>(m.grid_x) * texel - ddot(at, axes.u), dv = static_cast<double>(m.grid_y) * texel - ddot(at, axes.v);
    const D3 step = dadd(dmul(axes.u, du), dmul(axes.v, dv));
    const schema::Vec3 old = m.sphere_centre;
    m.sphere_centre = to_float({dbl(v.sphere_centre.x) + step.x, dbl(v.sphere_centre.y) + step.y, dbl(v.sphere_centre.z) + step.z});
    for (schema::Vec3& q : m.receivers) q = {q.x + old.x - m.sphere_centre.x, q.y + old.y - m.sphere_centre.y, q.z + old.z - m.sphere_centre.z};
    const float zoom = v.sphere_radius / m.moving_half;
    Mat4 turn = Mat4::scale(zoom, zoom, 1);
    turn.at(0, 0) = zoom * kMovingCos; turn.at(0, 1) = zoom * kMovingSin;
    turn.at(1, 0) = -zoom * kMovingSin; turn.at(1, 1) = zoom * kMovingCos;
    m.view_projection = turn * v.view_projection;
    // what the anchor lost to float
    const D3 lost{dbl(m.sphere_centre.x) - dbl(v.sphere_centre.x) - step.x, dbl(m.sphere_centre.y) - dbl(v.sphere_centre.y) - step.y, dbl(m.sphere_centre.z) - dbl(v.sphere_centre.z) - step.z};
    m.view_projection.at(0, 3) = static_cast<float>(ddot(lost, axes.u) / dbl(m.moving_half));
    m.view_projection.at(1, 3) = static_cast<float>(ddot(lost, axes.v) / dbl(m.moving_half));
    m.texel_world = static_cast<float>(texel);
    m.depth_bias = kShadowReceiverBiasTexels * m.texel_world;
    m.reach = std::max(v.reach, kMovingGuardTexels);
}

// A pixel's width at `distance` from the camera.
float Renderer::pixel_size(const RenderSettings& settings, float distance) const {
    const Camera& c = camera_.camera;
    const float half = c.orthographic ? c.ortho_size : distance * static_cast<float>(core::detmath::tan(static_cast<double>(std::clamp(c.fov, 1.0f, 170.0f)) * 3.14159265358979 / 360));
    return 2 * half / static_cast<float>(std::max(1u, settings.height));
}

// The radius of the widest penumbra a moving caster throws on what lies under it, 0 without a soft sun; `tall`: the tallest one's height.
float Renderer::moving_penumbra(const RenderSettings& settings, const ShadowView& v, float tall) {
    const Light& sun = lights_[v.light].light;
    if (!penumbra_compiled() || !sun.soft_shadows) return 0;
    const ShadowPenumbraDirectional soft = compute_directional_penumbra(settings.shadow_penumbra, sun.source_angle);
    return soft.tier > 0 ? soft.half_tan * std::max(moving_drop(v.forward), tall / std::max(std::fabs(v.forward.y), 0.1f)) : 0.0f;
}

// The longest way along the light from a moving caster's top to what stands under its middle, looked for among the casters at rest over some frames.
float Renderer::moving_drop(const schema::Vec3& dir) {
    namespace ls = local_shadows;
    ls::Cache& cache = *local_shadow_cache_;
    ls::Cache::SunDrop& d = cache.sun_drop;
    if (d.seen == cache.frame) return d.way;
    d.seen = cache.frame;
    if (cache.moving_boxes.empty()) { d = {}; return 0; }
    const float fall = 1.0f / std::max(std::fabs(dir.y), 0.1f);
    if (d.movers.empty()) {
        for (const ls::Box& b : cache.moving_boxes) if (finite_box(b)) d.movers.push_back(b);
        const auto higher = [](const ls::Box& a, const ls::Box& b) { return a.lo.y > b.lo.y; };
        if (d.movers.size() > kSunDropCasters) { std::nth_element(d.movers.begin(), d.movers.begin() + kSunDropCasters, d.movers.end(), higher); d.movers.resize(kSunDropCasters); }
        d.down.assign(d.movers.size(), std::numeric_limits<float>::max());
        d.next = 0;
    }
    const auto under = [&](const ls::Box& b) {
        if (!finite_box(b)) return;
        for (std::size_t i = 0; i < d.movers.size(); ++i) {
            const ls::Box& m = d.movers[i];
            if (b.hi.x - b.lo.x < m.hi.x - m.lo.x || b.hi.z - b.lo.z < m.hi.z - m.lo.z) continue;  // too small to take its shadow
            const float p[3] = {(m.lo.x + m.hi.x) / 2, (m.lo.y + m.hi.y) / 2, (m.lo.z + m.hi.z) / 2}, w[3] = {dir.x, dir.y, dir.z};
            const float lo[3] = {b.lo.x, b.lo.y, b.lo.z}, hi[3] = {b.hi.x, b.hi.y, b.hi.z};
            float t0 = 0, t1 = std::numeric_limits<float>::max();
            for (int k = 0; k < 3; ++k) {
                if (std::fabs(w[k]) < 1e-6f) { if (p[k] < lo[k] || p[k] > hi[k]) t1 = -1; continue; }
                const float a = (lo[k] - p[k]) / w[k], z = (hi[k] - p[k]) / w[k];
                t0 = std::max(t0, std::min(a, z)); t1 = std::min(t1, std::max(a, z));
            }
            if (t0 <= t1) d.down[i] = std::min(d.down[i], t1);
        }
    };
    const std::size_t end = std::min(cache.casters.size(), d.next + cache.casters.size() / kSunDropFrames + 1);
    for (; d.next < end; ++d.next) if (const ls::Cache::Caster& k = cache.casters[d.next]; k.placed && !k.moving && !k.drawn) under(k.box);
    if (d.next < cache.casters.size()) return d.way;
    const schema::Vec3 o = cache.sun_procedural_origin, step{o.x - render_origin_.x, o.y - render_origin_.y, o.z - render_origin_.z};
    for (const ls::Box& b : cache.sun_procedural) under({{b.lo.x + step.x, b.lo.y + step.y, b.lo.z + step.z}, {b.hi.x + step.x, b.hi.y + step.y, b.hi.z + step.z}});
    d.way = 0;
    for (std::size_t i = 0; i < d.movers.size(); ++i) if (d.down[i] < 1e30f) d.way = std::max(d.way, d.down[i] + (d.movers[i].hi.y - d.movers[i].lo.y) / 2 * fall);
    d.movers.clear();
    return d.way;
}

void Renderer::finish_sun_levels(std::span<const std::uint64_t> keys, std::span<const std::vector<ProceduralDraw>> procedural) {
    namespace ls = local_shadows;
    if (sun_shadow_load_ && history() && local_shadow_cache_) {
        const SunCacheTime time(stats_.sun_shadow_cache_ms, "sun-shadow-digests");
        // per level its procedural draws by what they draw: a change draws its static tile (the casters at rest changed rects in plan_sun_levels)
        ls::Cache& cache = *local_shadow_cache_;
        std::vector<std::size_t> list;
        for (std::size_t vi = 0; vi < keys.size(); ++vi) if (keys[vi] != 0) list.push_back(vi);
        for (const std::size_t vi : list) {
            ShadowView& v = shadow_views_[vi];
            std::uint64_t digest = 0;
            // a level's terrain as wide_level meets it, selected from ShadowView::select_eye: a step across the light keeps it while that eye stays
            const bool has_procedural = vi < procedural.size() && !procedural[vi].empty();
            if (has_procedural) for (const ProceduralDraw& d : procedural[vi]) digest = ls::procedural_digest(d, digest);
            ls::Cache::SunLevel& e = cache.sun_levels[keys[vi]];
            if (e.casters != digest) {
                if (view_work()) v.work_reasons |= ViewWork::Caster;
                v.scroll = false;
                v.render = true;
            }
            // a level drawn whole draws no strip or rect
            if (v.render) for (ShadowView& sv : shadow_views_) if (sv.kind == 0 && sv.strip && sv.light == v.light && sv.x == v.x && sv.y == v.y) sv.render = false;
            e.casters = digest;
            v.procedural = has_procedural;
        }
        // per level its moving tile: drawn with its static tile, and with its neighbour's where a moving caster's shadow reaches the blend between them
        std::vector<std::size_t> moving_of(shadow_views_.size(), shadow_views_.size());
        for (const std::size_t vi : list) {
            const ShadowView& v = shadow_views_[vi];
            if (!v.layered) continue;
            for (std::size_t mi = 0; mi < shadow_views_.size(); ++mi)
                if (shadow_views_[mi].kind == 0 && shadow_views_[mi].layer == 2 && shadow_views_[mi].x == v.moving_x && shadow_views_[mi].y == v.moving_y) { moving_of[vi] = mi; break; }
            if (moving_of[vi] < shadow_views_.size() && v.render) {
                auto& moving = shadow_views_[moving_of[vi]];
                moving.render = true;
                moving.work_reasons |= v.work_reasons;
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t n = 0; n + 1 < list.size(); ++n) {
                const std::size_t a = list[n], b = list[n + 1];
                if (shadow_views_[a].light != shadow_views_[b].light || moving_of[b] >= shadow_views_.size()) continue;
                const ls::Cache::SunLevel& inner = cache.sun_levels[keys[a]];
                ShadowView& mb = shadow_views_[moving_of[b]];
                // the inner level lost its moving tile while the outer one may hold a caster's shadow in the blend: the outer one draws
                if (moving_of[a] >= shadow_views_.size()) {
                    if (inner.band_drawn && !mb.render) { mb.render = true; changed = true; }
                    continue;
                }
                ShadowView& ma = shadow_views_[moving_of[a]];
                if (ma.render == mb.render || !(inner.band || inner.band_drawn)) continue;
                ma.render = mb.render = true;
                changed = true;
            }
        }
        // two levels with the same moving casters on the same square need one tile: the outer one's, whose depths reach farther
        for (std::size_t n = list.size(); n-- > 1;) {
            const std::size_t a = list[n - 1], b = list[n];
            if (moving_of[a] >= shadow_views_.size() || moving_of[b] >= shadow_views_.size()) continue;
            ShadowView& ma = shadow_views_[moving_of[a]];
            const ShadowView& mb = shadow_views_[moving_of[b]];
            ls::Cache::SunLevel& inner = cache.sun_levels[keys[a]];
            const ls::Cache::SunLevel& outer = cache.sun_levels[keys[b]];
            if (ma.light != mb.light || ma.size != mb.size || !ma.render || !mb.render || !inner.seen_alone || !outer.seen_alone) continue;
            if (ma.moving_half != mb.moving_half || ma.grid_x != mb.grid_x || ma.grid_y != mb.grid_y || inner.now != outer.now) continue;
            ma.render = false;
            ma.shared = true;
            inner.moving_content = false;
            inner.movers.clear();
            inner.band_drawn = inner.band;
            shadow_views_[a].moving_x = mb.x;
            shadow_views_[a].moving_y = mb.y;
            shadow_views_[a].moving_view = static_cast<std::uint32_t>(moving_of[b]);
            moving_of[a] = moving_of[b];
        }
        cache.sun_procedural.clear();
        cache.sun_procedural_origin = render_origin_;
        for (const std::size_t vi : list) {
            ls::Cache::SunLevel& e = cache.sun_levels[keys[vi]];
            const bool own_tile = moving_of[vi] < shadow_views_.size() && shadow_views_[moving_of[vi]].level == shadow_views_[vi].level;
            if (own_tile) {
                ShadowView& m = shadow_views_[moving_of[vi]];
                shadow_views_[vi].moving_view = static_cast<std::uint32_t>(moving_of[vi]);
                if (m.render) { e.movers = e.now; e.moving_content = true; e.moving_seen = e.seen_alone; e.band_drawn = e.band; e.moving_half = m.moving_half; e.moving_u = m.grid_x; e.moving_v = m.grid_y; e.moving_cells = m.moving_cells; }
                else { m.moving_half = e.moving_half; m.grid_x = e.moving_u; m.grid_y = e.moving_v; m.moving_cells = e.moving_cells; place_moving_tile(m, shadow_views_[vi]); }  // a kept tile is read where it was drawn
            }
            if (moving_of[vi] >= shadow_views_.size()) e.band_drawn = false;
            const schema::Vec3 o = render_origin_;
            if (vi < procedural.size()) for (const ProceduralDraw& d : procedural[vi]) cache.sun_procedural.push_back({{d.bounds_min.x - o.x, d.bounds_min.y - o.y, d.bounds_min.z - o.z}, {d.bounds_max.x - o.x, d.bounds_max.y - o.y, d.bounds_max.z - o.z}});
        }
        cache.sun_lower_written = false;
    }
    for (const ShadowView& v : shadow_views_) {
        if (v.kind != 0) continue;
        const std::uint32_t w = v.clip_w != 0 ? v.clip_w : v.size, h = v.clip_w != 0 ? v.clip_h : v.size;
        if (v.render) stats_.sun_shadow_texels_rendered += static_cast<std::uint64_t>(w) * h;
        if (v.strip) { stats_.sun_shadow_strips += v.render && !v.rect ? 1u : 0u; stats_.sun_shadow_rects += v.render && v.rect ? 1u : 0u; continue; }
        if (v.shared) continue;
        if (v.layer == 2) { stats_.sun_shadow_views_moving += v.render ? 1u : 0u; stats_.sun_shadow_views_moving_kept += v.render ? 0u : 1u; continue; }
        stats_.sun_shadow_views_scrolled += v.scroll ? 1u : 0u;
        if (v.render) ++stats_.sun_shadow_views_rendered;
        else ++stats_.sun_shadow_views_cached;
    }
    if (history()) sun_shadow_drawn_total_ += stats_.sun_shadow_views_rendered;
    core::counter("sun-shadow-views-rendered", "renderer", stats_.sun_shadow_views_rendered);
    core::counter("sun-shadow-views-cached", "renderer", stats_.sun_shadow_views_cached);
    core::counter("sun-shadow-views-moving", "renderer", stats_.sun_shadow_views_moving);
    core::counter("sun-shadow-views-moving-kept", "renderer", stats_.sun_shadow_views_moving_kept);
    core::counter("sun-shadow-turns", "renderer", stats_.sun_shadow_turns);
    core::counter("sun-shadow-views-scrolled", "renderer", stats_.sun_shadow_views_scrolled);
    core::counter("sun-shadow-rects", "renderer", stats_.sun_shadow_rects);
    core::counter("sun-blend-direct", "renderer", stats_.sun_blend_direct);
    core::counter("sun-blend-grids-built", "renderer", stats_.sun_blend_grids_built);
    core::counter("sun-blend-grids-kept", "renderer", stats_.sun_blend_grids_kept);
    core::counter("sun-shadow-picks", "renderer", stats_.sun_shadow_picks);
    core::counter("sun-shadow-texels-rendered", "renderer", static_cast<std::int64_t>(stats_.sun_shadow_texels_rendered));
}

void sun_cache_level_colour(SunLevelDraw draw, std::uint32_t level, float rgb[3]) noexcept {
    static constexpr float kColours[3][3] = {{0.20f, 0.55f, 0.95f}, {0.95f, 0.25f, 0.15f}, {0.95f, 0.85f, 0.20f}};
    const float k = 1.0f - 0.15f * static_cast<float>(std::min(level, 3u));
    const auto i = static_cast<std::size_t>(draw);
    rgb[0] = kColours[i][0] * k; rgb[1] = kColours[i][1] * k; rgb[2] = kColours[i][2] * k;
}

const char* sun_level_draw_name(SunLevelDraw draw) noexcept { return draw == SunLevelDraw::Drawn ? "drawn" : draw == SunLevelDraw::Scrolled ? "scrolled" : "kept"; }

void sun_cache_moving_colour(bool drawn, float rgb[3]) noexcept {
    const float k = drawn ? 1.0f : 0.4f;
    rgb[0] = 1.0f * k; rgb[1] = 0.2f * k; rgb[2] = 0.8f * k;
}

SunShadowState Renderer::sun_shadow_state() const {
    SunShadowState st;
    st.cache = sun_cache_on_;
    st.update = sun_update_;
    st.atlas = stats_.shadow_atlas;
    st.drawn = stats_.sun_shadow_views_rendered;
    st.scrolled = stats_.sun_shadow_views_scrolled;
    st.kept = stats_.sun_shadow_views_cached - std::min(stats_.sun_shadow_views_cached, stats_.sun_shadow_views_scrolled);
    st.moving = stats_.sun_shadow_views_moving;
    st.moving_kept = stats_.sun_shadow_views_moving_kept;
    st.strips = stats_.sun_shadow_strips;
    st.rects = stats_.sun_shadow_rects;
    st.picks = stats_.sun_shadow_picks;
    st.casters = stats_.sun_shadow_draws;
    st.turns = stats_.sun_shadow_turns;
    st.texels = stats_.sun_shadow_texels_rendered;
    std::uint32_t last = 0xFFFFFFFFu;
    for (const ShadowView& v : shadow_views_) {
        if (v.kind != 0 || v.layer == 2 || v.strip) continue;
        if (st.suns.empty() || v.light != last) {
            last = v.light;
            SunShadowLightState sun;
            sun.entity = v.light < lights_.size() ? lights_[v.light].entity : 0u;
            st.suns.push_back(std::move(sun));
        }
        SunShadowLevelState l;
        l.size = v.size; l.x = v.x; l.y = v.y;
        l.radius = v.sphere_radius; l.texel = v.texel_world;
        l.draw = v.render ? SunLevelDraw::Drawn : v.scroll ? SunLevelDraw::Scrolled : SunLevelDraw::Kept;
        for (const ShadowView& o : shadow_views_) {
            if (o.kind != 0 || o.light != v.light) continue;
            if (o.strip && o.render && o.x == v.x && o.y == v.y) ++(o.rect ? l.rects : l.strips);
            if (v.layered && o.layer == 2 && o.x == v.moving_x && o.y == v.moving_y) { l.moving = true; l.moving_drawn = o.render; }
        }
        st.suns.back().levels.push_back(l);
    }
    return st;
}

std::uint32_t Renderer::sun_cache_debug_word() const {
    const SunShadowState st = sun_shadow_state();
    if (st.suns.empty()) return 0;
    // views are pushed in light order, so the first sun is the one debug view 22 finds first among the light records
    std::uint32_t word = 0;
    const std::vector<SunShadowLevelState>& levels = st.suns.front().levels;
    for (std::size_t k = 0; k < levels.size() && k < 4; ++k) {
        const SunShadowLevelState& l = levels[k];
        const std::uint32_t code = (l.draw == SunLevelDraw::Drawn ? 1u : 0u) | (l.draw == SunLevelDraw::Scrolled ? 2u : 0u) | (l.moving ? 4u : 0u) | (l.moving_drawn ? 8u : 0u);
        word |= code << (8 * k);
    }
    return word;
}

bool Renderer::read_shadow_atlas(std::vector<float>& out, std::uint32_t& size) {
    if (!shadow_atlas_.valid() || shadow_atlas_size_ == 0) return false;
    if (!shadow_atlas_cleared_ || std::none_of(shadow_views_.begin(), shadow_views_.end(), [](const ShadowView& v) { return v.kind == 0; })) {
        size = shadow_atlas_size_;
        out.assign(static_cast<std::size_t>(size) * size, 1.0f);
        return true;
    }
    return read_texture_r32f(shadow_atlas_, shadow_atlas_state_, shadow_atlas_size_, out, size);
}

core::json::Value shadow_levels_json(const Renderer& renderer, double at, double strut_mm) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    const std::vector<ShadowView>& views = renderer.shadow_views();
    const std::uint32_t atlas = renderer.shadow_atlas_cap();
    const schema::Vec3& origin = renderer.render_origin();
    const auto whole = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    Array suns;
    std::uint64_t sun_texels = 0, level_records = 0;
    for (std::size_t i = 0; i < views.size();) {
        if (views[i].kind != 0 || views[i].layer == 2 || views[i].strip) { ++i; continue; }
        const std::uint32_t light = views[i].light;
        Array levels;
        const std::size_t first = i;
        for (; i < views.size() && views[i].kind == 0 && views[i].layer != 2 && !views[i].strip && views[i].light == light; ++i) {
            const ShadowView& v = views[i];
            const std::uint64_t area = static_cast<std::uint64_t>(v.size) * v.size;
            sun_texels += area;
            ++level_records;
            Object o;
            o.emplace_back("level", whole(i - first));
            o.emplace_back("record", whole(i));
            o.emplace_back("centre", Value(Array{Value(dbl(origin.x) + dbl(v.sphere_centre.x)), Value(dbl(origin.y) + dbl(v.sphere_centre.y)), Value(dbl(origin.z) + dbl(v.sphere_centre.z))}));
            o.emplace_back("radius", Value(dbl(v.sphere_radius)));
            o.emplace_back("texel", Value(dbl(v.texel_world)));
            o.emplace_back("size", whole(v.size));
            o.emplace_back("tile", Value(Array{whole(v.x), whole(v.y)}));
            o.emplace_back("atlas_share", Value(atlas == 0 ? 0.0 : static_cast<double>(area) / (static_cast<double>(atlas) * atlas)));
            o.emplace_back("filter", whole(v.filter));
            o.emplace_back("blend_end", Value(dbl(v.blend_end)));
            levels.emplace_back(Value(std::move(o)));
        }
        const auto level_at = [&](double distance) {
            std::size_t k = first;
            while (k < i && dbl(views[k].sphere_radius) < distance) ++k;
            return k;
        };
        Array texel_at;
        for (const float d : {2.0f, 4.0f, 8.0f, 16.0f, 32.0f, 50.0f, 100.0f}) {
            const std::size_t k = level_at(dbl(d));
            if (k == i) break;
            texel_at.emplace_back(Value(Object{{"distance", Value(dbl(d))}, {"level", whole(k - first)}, {"texel", Value(dbl(views[k].texel_world))}}));
        }
        Object sun{{"light", whole(light)}, {"levels", Value(std::move(levels))}, {"texel_at", Value(std::move(texel_at))}};
        if (at > 0) {
            const std::size_t k = level_at(at);
            const bool inside = k < i && at <= dbl(renderer.shadow_level_ends()[3]);
            Object sample{{"distance", Value(at)}, {"in_range", Value(inside)}};
            const char* estimate = "no";
            if (inside) {
                const double mm = dbl(views[k].texel_world) * 1000;
                const auto width = 2 * views[k].filter + 1;
                sample.emplace_back("level", whole(k - first));
                sample.emplace_back("texel_mm", Value(mm));
                sample.emplace_back("filter_texels", whole(width));
                sample.emplace_back("filter_mm", Value(mm * width));
                if (strut_mm >= mm) estimate = strut_mm >= mm * width ? "yes" : "weak";
            }
            if (strut_mm > 0) {
                sample.emplace_back("strut_mm", Value(strut_mm));
                sample.emplace_back("shadow_estimate", Value(estimate));
            }
            sun.emplace_back("sample", Value(std::move(sample)));
        }
        suns.emplace_back(std::move(sun));
    }
    Object out;
    out.emplace_back("atlas", whole(atlas));
    out.emplace_back("atlas_texture", whole(renderer.stats().shadow_atlas));
    out.emplace_back("records", whole(views.size()));
    out.emplace_back("level_records", whole(level_records));
    out.emplace_back("sun_share", Value(atlas == 0 ? 0.0 : static_cast<double>(sun_texels) / (static_cast<double>(atlas) * atlas)));
    const float* ends = renderer.shadow_level_ends();
    out.emplace_back("level_ends", Value(Array{Value(dbl(ends[0])), Value(dbl(ends[1])), Value(dbl(ends[2])), Value(dbl(ends[3]))}));
    out.emplace_back("suns", Value(std::move(suns)));
    return Value(std::move(out));
}

}  // namespace jage::renderer
