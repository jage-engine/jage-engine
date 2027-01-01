#include "survey_readers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

namespace jage::terrain::detail {
namespace {

constexpr double kBuildingMinChm = 2.0;
constexpr double kBuildingMinArea = 16.0;
constexpr double kBuildingMinHeight = 2.5;
constexpr double kBuildingMinWidth = 2.5;
constexpr double kBuildingMaxAspect = 5.5;
constexpr double kTreeMinHeight = 2.5;

bool owns_point(const FeatureBandInput& in, double wx, double wz) noexcept {
    const bool ok_x = wx >= in.own_x0 && (in.edge_x_max ? wx <= in.own_x1 + 1e-6 : wx < in.own_x1);
    const bool ok_z = wz >= in.own_z0 && (in.edge_z_max ? wz <= in.own_z1 + 1e-6 : wz < in.own_z1);
    return ok_x && ok_z;
}

double chm_at(const FeatureBandInput& in, std::int32_t x, std::int32_t z) noexcept {
    if (x < 0 || z < 0 || x >= static_cast<std::int32_t>(in.win_w) || z >= static_cast<std::int32_t>(in.win_h))
        return 0.0;
    const float v = in.chm[static_cast<std::size_t>(z) * in.win_w + static_cast<std::size_t>(x)];
    return std::isfinite(v) ? static_cast<double>(v) : 0.0;
}

double sample_chm_bilinear(const FeatureBandInput& in, double fx, double fz) noexcept {
    const std::int32_t x0 = core::saturate_cast<std::int32_t>(std::floor(fx));
    const std::int32_t z0 = core::saturate_cast<std::int32_t>(std::floor(fz));
    const double tx = fx - static_cast<double>(x0), tz = fz - static_cast<double>(z0);
    const double v00 = chm_at(in, x0, z0), v10 = chm_at(in, x0 + 1, z0);
    const double v01 = chm_at(in, x0, z0 + 1), v11 = chm_at(in, x0 + 1, z0 + 1);
    return (1.0 - tx) * (1.0 - tz) * v00 + tx * (1.0 - tz) * v10 + (1.0 - tx) * tz * v01 + tx * tz * v11;
}

double percentile_sorted(const std::vector<double>& sorted, double q) noexcept {
    if (sorted.empty()) return 0.0;
    const double pos = std::clamp(q, 0.0, 1.0) * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = core::saturate_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double f = pos - static_cast<double>(lo);
    return sorted[lo] * (1.0 - f) + sorted[hi] * f;
}

double point_seg_dist(const std::array<double, 2>& p, const std::array<double, 2>& a, const std::array<double, 2>& b) noexcept {
    const double dx = b[0] - a[0], dz = b[1] - a[1];
    const double d2 = dx * dx + dz * dz;
    if (d2 <= 1e-12) return core::detmath::hypot(p[0] - a[0], p[1] - a[1]);
    const double t = std::clamp(((p[0] - a[0]) * dx + (p[1] - a[1]) * dz) / d2, 0.0, 1.0);
    return core::detmath::hypot(p[0] - (a[0] + t * dx), p[1] - (a[1] + t * dz));
}

void rdp_range(const std::vector<std::array<double, 2>>& pts, std::size_t i0, std::size_t i1, double eps, std::vector<std::uint8_t>& keep) {
    if (i1 <= i0 + 1) return;
    double best = -1.0;
    std::size_t idx = i0;
    for (std::size_t i = i0 + 1; i < i1; ++i) {
        const double d = point_seg_dist(pts[i], pts[i0], pts[i1]);
        if (d > best) { best = d; idx = i; }
    }
    if (best > eps && idx > i0 && idx < i1) {
        keep[idx] = 1;
        rdp_range(pts, i0, idx, eps, keep);
        rdp_range(pts, idx, i1, eps, keep);
    }
}

// Traces the outer pixel-corner polygon around a connected component and simplifies it with RDP.
std::vector<std::array<double, 2>> trace_component_outline(const FeatureBandInput& in, const std::vector<std::int32_t>& comp_labels,
                                                           std::int32_t label, std::int32_t bx0, std::int32_t bz0, std::int32_t bx1, std::int32_t bz1) {
    auto inside = [&](std::int32_t x, std::int32_t z) noexcept {
        if (x < bx0 || x > bx1 || z < bz0 || z > bz1) return false;
        return comp_labels[static_cast<std::size_t>(z) * in.win_w + static_cast<std::size_t>(x)] == label;
    };
    // Collect directed grid boundary edges with interior on the left (CCW in XZ).
    struct Edge { std::int32_t x0, z0, x1, z1; };
    std::vector<Edge> edges;
    for (std::int32_t z = bz0; z <= bz1; ++z) {
        for (std::int32_t x = bx0; x <= bx1; ++x) {
            if (!inside(x, z)) continue;
            if (!inside(x, z - 1)) edges.push_back({x, z, x + 1, z});
            if (!inside(x + 1, z)) edges.push_back({x + 1, z, x + 1, z + 1});
            if (!inside(x, z + 1)) edges.push_back({x + 1, z + 1, x, z + 1});
            if (!inside(x - 1, z)) edges.push_back({x, z + 1, x, z});
        }
    }
    if (edges.empty()) return {};
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) {
        if (a.z0 != b.z0) return a.z0 < b.z0;
        if (a.x0 != b.x0) return a.x0 < b.x0;
        if (a.z1 != b.z1) return a.z1 < b.z1;
        return a.x1 < b.x1;
    });
    std::vector<std::uint8_t> used(edges.size(), 0);
    std::vector<std::array<double, 2>> best_loop;
    double best_abs_area = -1.0;

    for (std::size_t start = 0; start < edges.size(); ++start) {
        if (used[start]) continue;
        std::vector<std::array<std::int32_t, 2>> loop;
        std::size_t cur = start;
        const std::int32_t sx = edges[start].x0, sz = edges[start].z0;
        for (std::size_t step = 0; step <= edges.size(); ++step) {
            used[cur] = 1;
            loop.push_back({edges[cur].x0, edges[cur].z0});
            const std::int32_t nx = edges[cur].x1, nz = edges[cur].z1;
            if (nx == sx && nz == sz) break;
            auto it = std::lower_bound(edges.begin(), edges.end(), Edge{nx, nz, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min()},
                                       [](const Edge& a, const Edge& b) { return a.z0 != b.z0 ? a.z0 < b.z0 : a.x0 < b.x0; });
            std::size_t next = edges.size();
            for (; it != edges.end() && it->x0 == nx && it->z0 == nz; ++it) {
                const std::size_t idx = static_cast<std::size_t>(it - edges.begin());
                if (!used[idx]) { next = idx; break; }
            }
            if (next == edges.size()) break;
            cur = next;
        }
        if (loop.size() < 4) continue;
        // Convert pixel corners (pixel center is at x,z so corner is at x - 0.5, z - 0.5) to world XZ.
        std::vector<std::array<double, 2>> world_pts;
        world_pts.reserve(loop.size());
        for (const auto& pt : loop) {
            world_pts.push_back({in.win_x0 + (static_cast<double>(pt[0]) - 0.5) * in.sample_m,
                                 in.win_z0 + (static_cast<double>(pt[1]) - 0.5) * in.sample_m});
        }
        double area2 = 0.0;
        for (std::size_t i = 0; i < world_pts.size(); ++i) {
            const auto& p = world_pts[i];
            const auto& q = world_pts[(i + 1) % world_pts.size()];
            area2 += p[0] * q[1] - q[0] * p[1];
        }
        if (std::abs(area2) > best_abs_area) {
            best_abs_area = std::abs(area2);
            if (area2 < 0.0) std::reverse(world_pts.begin(), world_pts.end());
            best_loop = std::move(world_pts);
        }
    }
    if (best_loop.size() < 3) return {};

    // Remove collinear vertices along grid edges, then run closed-loop RDP simplification.
    std::vector<std::array<double, 2>> corners;
    corners.reserve(best_loop.size());
    const std::size_t m = best_loop.size();
    for (std::size_t i = 0; i < m; ++i) {
        const auto& prev = best_loop[(i + m - 1) % m];
        const auto& cur = best_loop[i];
        const auto& next = best_loop[(i + 1) % m];
        const double cross = (cur[0] - prev[0]) * (next[1] - cur[1]) - (cur[1] - prev[1]) * (next[0] - cur[0]);
        if (std::abs(cross) > 1e-9) corners.push_back(cur);
    }
    if (corners.size() < 3) return best_loop;
    if (corners.size() <= 4) return corners;

    // Split closed loop at the two most distant vertices for deterministic RDP.
    std::size_t split = 0;
    double max_d2 = -1.0;
    for (std::size_t i = 1; i < corners.size(); ++i) {
        const double dx = corners[i][0] - corners[0][0], dz = corners[i][1] - corners[0][1];
        if (dx * dx + dz * dz > max_d2) { max_d2 = dx * dx + dz * dz; split = i; }
    }
    const double eps = std::max(0.35, 0.55 * in.sample_m);
    std::vector<std::array<double, 2>> h1(corners.begin(), corners.begin() + static_cast<std::ptrdiff_t>(split + 1));
    std::vector<std::array<double, 2>> h2(corners.begin() + static_cast<std::ptrdiff_t>(split), corners.end());
    h2.push_back(corners.front());
    std::vector<std::uint8_t> k1(h1.size(), 0), k2(h2.size(), 0);
    k1.front() = k1.back() = 1;
    k2.front() = k2.back() = 1;
    rdp_range(h1, 0, h1.size() - 1, eps, k1);
    rdp_range(h2, 0, h2.size() - 1, eps, k2);
    std::vector<std::array<double, 2>> out;
    for (std::size_t i = 0; i < h1.size(); ++i) if (k1[i]) out.push_back(h1[i]);
    for (std::size_t i = 1; i + 1 < h2.size(); ++i) if (k2[i]) out.push_back(h2[i]);
    return out.size() >= 3 ? out : corners;
}

}  // namespace

void extract_chunk_features(const FeatureBandInput& in, std::vector<scene::SurveyTree>& trees_out, std::vector<SurveyBuilding>& buildings_out) {
    trees_out.clear();
    buildings_out.clear();
    if (in.win_w < 3 || in.win_h < 3 || in.chm.size() < std::size_t{in.win_w} * in.win_h) return;

    const std::size_t total = std::size_t{in.win_w} * in.win_h;
    const double ds = in.sample_m;
    const double cell_area = ds * ds;

    // 1. Connected components of CHM >= kBuildingMinChm for building detection.
    std::vector<std::int32_t> comp_labels(total, 0);
    std::vector<std::uint8_t> building_mask(total, 0);
    std::vector<std::int32_t> queue;
    std::vector<std::pair<std::int32_t, std::int32_t>> pixels;
    std::int32_t next_label = 0;

    for (std::uint32_t sz = 0; sz < in.win_h; ++sz) {
        for (std::uint32_t sx = 0; sx < in.win_w; ++sx) {
            const std::size_t sidx = std::size_t{sz} * in.win_w + sx;
            if (comp_labels[sidx] != 0 || chm_at(in, static_cast<std::int32_t>(sx), static_cast<std::int32_t>(sz)) < kBuildingMinChm) continue;
            const std::int32_t label = ++next_label;
            comp_labels[sidx] = label;
            queue.clear();
            pixels.clear();
            queue.push_back(static_cast<std::int32_t>(sidx));
            std::int32_t bx0 = static_cast<std::int32_t>(sx), bx1 = bx0;
            std::int32_t bz0 = static_cast<std::int32_t>(sz), bz1 = bz0;
            for (std::size_t qi = 0; qi < queue.size(); ++qi) {
                const std::int32_t cur = queue[qi];
                const std::int32_t cx = cur % static_cast<std::int32_t>(in.win_w);
                const std::int32_t cz = cur / static_cast<std::int32_t>(in.win_w);
                pixels.emplace_back(cx, cz);
                bx0 = std::min(bx0, cx); bx1 = std::max(bx1, cx);
                bz0 = std::min(bz0, cz); bz1 = std::max(bz1, cz);
                static constexpr int kDx[4] = {-1, 1, 0, 0};
                static constexpr int kDz[4] = {0, 0, -1, 1};
                for (int d = 0; d < 4; ++d) {
                    const std::int32_t nx = cx + kDx[d], nz = cz + kDz[d];
                    if (nx < 0 || nz < 0 || nx >= static_cast<std::int32_t>(in.win_w) || nz >= static_cast<std::int32_t>(in.win_h)) continue;
                    const std::size_t nidx = static_cast<std::size_t>(nz) * in.win_w + static_cast<std::size_t>(nx);
                    if (comp_labels[nidx] != 0) continue;
                    if (chm_at(in, nx, nz) >= kBuildingMinChm) {
                        comp_labels[nidx] = label;
                        queue.push_back(static_cast<std::int32_t>(nidx));
                    }
                }
            }

            const double area = static_cast<double>(pixels.size()) * cell_area;
            if (area < kBuildingMinArea) continue;

            double sum_x = 0, sum_z = 0, sum_g = 0, max_h = 0;
            std::uint64_t g_cnt = 0;
            for (const auto& [px, pz] : pixels) {
                const double wx = in.win_x0 + static_cast<double>(px) * ds;
                const double wz = in.win_z0 + static_cast<double>(pz) * ds;
                sum_x += wx;
                sum_z += wz;
                const double h = chm_at(in, px, pz);
                max_h = std::max(max_h, h);
                const float g = in.ground[static_cast<std::size_t>(pz) * in.win_w + static_cast<std::size_t>(px)];
                if (std::isfinite(g)) { sum_g += static_cast<double>(g); ++g_cnt; }
            }
            if (max_h < kBuildingMinHeight || g_cnt == 0) continue;
            const double cx_w = sum_x / static_cast<double>(pixels.size());
            const double cz_w = sum_z / static_cast<double>(pixels.size());

            // Principal moments for oriented length, width, aspect ratio and rectangularity.
            double cxx = 0, czz = 0, cxz = 0;
            for (const auto& [px, pz] : pixels) {
                const double dx = (in.win_x0 + static_cast<double>(px) * ds) - cx_w;
                const double dz = (in.win_z0 + static_cast<double>(pz) * ds) - cz_w;
                cxx += dx * dx;
                czz += dz * dz;
                cxz += dx * dz;
            }
            const double inv_n = 1.0 / static_cast<double>(pixels.size());
            cxx *= inv_n; czz *= inv_n; cxz *= inv_n;
            const double tr = cxx + czz;
            const double disc = std::sqrt(std::max(0.0, (cxx - czz) * (cxx - czz) + 4.0 * cxz * cxz));
            const double lam1 = std::max(0.0, 0.5 * (tr + disc));
            const double lam2 = std::max(0.0, 0.5 * (tr - disc));
            const double length = std::max(ds, std::sqrt(12.0 * lam1));
            const double width = std::max(ds, std::sqrt(12.0 * lam2));
            const double aspect = length / width;
            const double fill_ratio = area / std::max(length * width, cell_area);
            if (width < kBuildingMinWidth || aspect > kBuildingMaxAspect || fill_ratio < 0.45) continue;

            // Boundary steepness and interior roof roughness distinguish buildings from trees and wires.
            std::vector<double> boundary_h, interior_lap, all_h;
            all_h.reserve(pixels.size());
            std::uint64_t sharp_edges = 0, total_edges = 0;
            const double drop_thresh = std::max(1.8, 0.35 * max_h);
            for (const auto& [px, pz] : pixels) {
                const double h = chm_at(in, px, pz);
                all_h.push_back(h);
                static constexpr int kDx[4] = {-1, 1, 0, 0};
                static constexpr int kDz[4] = {0, 0, -1, 1};
                bool is_boundary = false;
                double max_drop = 0.0;
                for (int d = 0; d < 4; ++d) {
                    const std::int32_t nx = px + kDx[d], nz = pz + kDz[d];
                    const bool in_comp = nx >= 0 && nz >= 0 && nx < static_cast<std::int32_t>(in.win_w) &&
                                         nz < static_cast<std::int32_t>(in.win_h) &&
                                         comp_labels[static_cast<std::size_t>(nz) * in.win_w + static_cast<std::size_t>(nx)] == label;
                    if (!in_comp) {
                        is_boundary = true;
                        const double out_h = std::max(0.0, static_cast<double>(chm_at(in, nx, nz)));
                        max_drop = std::max(max_drop, h - out_h);
                    }
                }
                if (is_boundary) {
                    ++total_edges;
                    boundary_h.push_back(h);
                    if (max_drop >= drop_thresh) ++sharp_edges;
                } else {
                    const double avg_n = 0.25 * (static_cast<double>(chm_at(in, px - 1, pz)) + static_cast<double>(chm_at(in, px + 1, pz)) +
                                                 static_cast<double>(chm_at(in, px, pz - 1)) + static_cast<double>(chm_at(in, px, pz + 1)));
                    interior_lap.push_back(std::abs(h - avg_n));
                }
            }
            if (total_edges == 0) continue;
            std::sort(boundary_h.begin(), boundary_h.end());
            std::sort(interior_lap.begin(), interior_lap.end());
            std::sort(all_h.begin(), all_h.end());

            const double edge_score = static_cast<double>(sharp_edges) / static_cast<double>(total_edges);
            const double med_edge_h = percentile_sorted(boundary_h, 0.5);
            const double rel_edge = med_edge_h / max_h;
            const double roughness = interior_lap.empty() ? 0.0 : percentile_sorted(interior_lap, 0.5);
            if (edge_score < 0.50 || rel_edge < 0.35 || roughness > 0.40) continue;

            // Mark building footprint (plus 1-pixel guard) so tree detection never picks roof corners.
            for (const auto& [px, pz] : pixels) {
                for (std::int32_t dz = -1; dz <= 1; ++dz) {
                    for (std::int32_t dx = -1; dx <= 1; ++dx) {
                        const std::int32_t nx = px + dx, nz = pz + dz;
                        if (nx >= 0 && nz >= 0 && nx < static_cast<std::int32_t>(in.win_w) && nz < static_cast<std::int32_t>(in.win_h))
                            building_mask[static_cast<std::size_t>(nz) * in.win_w + static_cast<std::size_t>(nx)] = 1;
                    }
                }
            }
            if (!owns_point(in, cx_w, cz_w)) continue;

            SurveyBuilding b;
            b.x = cx_w;
            b.z = cz_w;
            b.ground = sum_g / static_cast<double>(g_cnt);
            b.eaves = percentile_sorted(boundary_h, 0.25);
            b.ridge = percentile_sorted(all_h, 0.98);
            if (b.eaves > b.ridge) b.eaves = b.ridge;
            b.area = area;
            const double conf = 0.35 * edge_score +
                                0.25 * std::clamp(rel_edge / 0.5, 0.0, 1.0) +
                                0.20 * std::clamp(1.0 - roughness / 0.5, 0.0, 1.0) +
                                0.20 * std::clamp(fill_ratio / 0.8, 0.0, 1.0);
            b.confidence = std::clamp(conf, 0.1, 1.0);
            b.outline = trace_component_outline(in, comp_labels, label, bx0, bz0, bx1, bz1);
            if (b.outline.size() >= 3) buildings_out.push_back(std::move(b));
        }
    }

    // 2. Tree apex detection on non-building CHM >= kTreeMinHeight using 8-ray conical taper and symmetry.
    struct TreeCand {
        double wx = 0, wz = 0, ground = 0, height = 0, crown = 0, confidence = 0;
        std::int32_t ix = 0, iz = 0;
    };
    std::vector<TreeCand> cands;
    const std::int32_t peak_r = std::max<std::int32_t>(1, core::saturate_cast<std::int32_t>(std::round(1.0 / ds)));
    static constexpr double kDir[8][2] = {{1, 0}, {0.7071067811865476, 0.7071067811865476}, {0, 1}, {-0.7071067811865476, 0.7071067811865476},
                                          {-1, 0}, {-0.7071067811865476, -0.7071067811865476}, {0, -1}, {0.7071067811865476, -0.7071067811865476}};

    for (std::int32_t iz = peak_r; iz + peak_r < static_cast<std::int32_t>(in.win_h); ++iz) {
        for (std::int32_t ix = peak_r; ix + peak_r < static_cast<std::int32_t>(in.win_w); ++ix) {
            const std::size_t idx = static_cast<std::size_t>(iz) * in.win_w + static_cast<std::size_t>(ix);
            if (building_mask[idx]) continue;
            const double h = chm_at(in, ix, iz);
            if (h < kTreeMinHeight) continue;
            const float g = in.ground[idx];
            if (!std::isfinite(g)) continue;

            bool is_max = true;
            for (std::int32_t dz = -peak_r; dz <= peak_r && is_max; ++dz) {
                for (std::int32_t dx = -peak_r; dx <= peak_r; ++dx) {
                    if (dx == 0 && dz == 0) continue;
                    const double nh = chm_at(in, ix + dx, iz + dz);
                    if (nh > h || (nh == h && (dz < 0 || (dz == 0 && dx < 0)))) { is_max = false; break; }
                }
            }
            if (!is_max) continue;

            // Cast 8 rays outward to measure crown radius, radial symmetry and conical/domed taper.
            std::array<double, 8> radii{};
            int taper_dirs = 0;
            const double max_ray_m = std::clamp(h * 1.5, 4.0, 20.0);
            const int max_steps = std::max(3, core::saturate_cast<int>(std::ceil(max_ray_m / ds)));
            for (int d = 0; d < 8; ++d) {
                double prev_h = h;
                double end_dist = 0.0;
                double end_h = h;
                bool dropped_early = false;
                for (int s = 1; s <= max_steps; ++s) {
                    const double dist_px = static_cast<double>(s);
                    const double rx = static_cast<double>(ix) + kDir[d][0] * dist_px;
                    const double rz = static_cast<double>(iz) + kDir[d][1] * dist_px;
                    const std::int32_t rix = core::saturate_cast<std::int32_t>(std::round(rx));
                    const std::int32_t riz = core::saturate_cast<std::int32_t>(std::round(rz));
                    if (rix < 0 || riz < 0 || rix >= static_cast<std::int32_t>(in.win_w) || riz >= static_cast<std::int32_t>(in.win_h)) break;
                    if (building_mask[static_cast<std::size_t>(riz) * in.win_w + static_cast<std::size_t>(rix)]) break;
                    const double rh = sample_chm_bilinear(in, rx, rz);
                    if (s == 1 && rh < h - 0.05) dropped_early = true;
                    if (s == 2 && rh < h - 0.15) dropped_early = true;
                    if (rh > prev_h + 0.15) break;  // valley between neighbouring crowns
                    end_dist = dist_px * ds;
                    end_h = rh;
                    prev_h = rh;
                    if (rh <= std::max(0.4, 0.15 * h)) break;
                }
                const double drop = h - end_h;
                if (dropped_early && drop >= std::max(0.6, 0.30 * h)) ++taper_dirs;
                double r_est = end_dist;
                if (end_h > 0.1 && end_h < h * 0.7 && drop > 0.5) r_est = std::min(max_ray_m, end_dist * (h / drop));
                radii[static_cast<std::size_t>(d)] = r_est;
            }
            if (taper_dirs < 5) continue;

            std::sort(radii.begin(), radii.end());
            const double r_min = radii[1];
            const double r_med = 0.5 * (radii[3] + radii[4]);
            const double r_max = radii[6];
            if (r_min < 0.75 * ds || r_med < 0.5 * ds) continue;
            if (r_max / std::max(r_min, 0.25 * ds) > 3.8) continue;

            // Parabolic sub-pixel apex refinement within [-0.5, +0.5] sample.
            const double hl = chm_at(in, ix - 1, iz), hr = chm_at(in, ix + 1, iz);
            const double hu = chm_at(in, ix, iz - 1), hd = chm_at(in, ix, iz + 1);
            const double denom_x = hl - 2.0 * h + hr, denom_z = hu - 2.0 * h + hd;
            const double ox = denom_x < -1e-6 ? std::clamp(0.5 * (hl - hr) / denom_x, -0.45, 0.45) : 0.0;
            const double oz = denom_z < -1e-6 ? std::clamp(0.5 * (hu - hd) / denom_z, -0.45, 0.45) : 0.0;
            const double wx = in.win_x0 + (static_cast<double>(ix) + ox) * ds;
            const double wz = in.win_z0 + (static_cast<double>(iz) + oz) * ds;
            const double crown = std::clamp(2.0 * r_med, 1.0, 40.0);
            const double sym = std::clamp(r_min / std::max(r_max, 1e-3), 0.0, 1.0);
            const double conf = std::clamp(0.45 * (static_cast<double>(taper_dirs) / 8.0) +
                                           0.30 * sym +
                                           0.25 * std::clamp((h - 2.0) / 8.0, 0.0, 1.0), 0.1, 1.0);
            cands.push_back(TreeCand{wx, wz, static_cast<double>(g), h, crown, conf, ix, iz});
        }
    }

    // Deterministic non-maximum suppression: taller peaks first, tie-break by (iz, ix).
    std::sort(cands.begin(), cands.end(), [](const TreeCand& a, const TreeCand& b) {
        if (a.height != b.height) return a.height > b.height;
        if (a.iz != b.iz) return a.iz < b.iz;
        return a.ix < b.ix;
    });
    std::vector<TreeCand> kept;
    kept.reserve(cands.size());
    for (const TreeCand& c : cands) {
        bool suppressed = false;
        for (const TreeCand& k : kept) {
            const double min_sep = std::max(1.5, 0.42 * std::min(c.crown, k.crown));
            const double dx = c.wx - k.wx, dz = c.wz - k.wz;
            if (dx * dx + dz * dz < min_sep * min_sep) { suppressed = true; break; }
        }
        if (!suppressed) kept.push_back(c);
    }

    for (const TreeCand& c : kept) {
        if (!owns_point(in, c.wx, c.wz)) continue;
        scene::SurveyTree t;
        t.local_x = static_cast<float>(std::max(0.0, c.wx - in.chunk_x0));
        t.local_z = static_cast<float>(std::max(0.0, c.wz - in.chunk_z0));
        t.ground = static_cast<float>(c.ground);
        t.height = static_cast<float>(c.height);
        t.crown = static_cast<float>(c.crown);
        t.confidence = static_cast<float>(c.confidence);
        trees_out.push_back(t);
    }
    std::sort(trees_out.begin(), trees_out.end(), [](const scene::SurveyTree& a, const scene::SurveyTree& b) {
        if (a.local_z != b.local_z) return a.local_z < b.local_z;
        if (a.local_x != b.local_x) return a.local_x < b.local_x;
        if (a.height != b.height) return a.height < b.height;
        if (a.crown != b.crown) return a.crown < b.crown;
        return a.confidence < b.confidence;
    });
}

}  // namespace jage::terrain::detail
