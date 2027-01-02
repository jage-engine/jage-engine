#include "jage/assets/load_head.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>

#include "jage/assets/mesh.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
// a gently curved grid with uvs, no seams
a::MeshPrimitive grid(int n) {
    a::MeshPrimitive m;
    m.name = "grid";
    for (int y = 0; y <= n; ++y) for (int x = 0; x <= n; ++x) {
        const float fx = static_cast<float>(x) / static_cast<float>(n), fy = static_cast<float>(y) / static_cast<float>(n);
        m.positions.push_back(a::Vec3{fx * 10, fy * 10, std::sin(fx * 3.0f) * 0.5f + std::cos(fy * 2.0f) * 0.5f});
        m.normals.push_back(a::Vec3{0, 0, 1});
        m.uv0.push_back(a::Vec2{fx, fy});
    }
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) {
        const std::uint32_t i = static_cast<std::uint32_t>(y * (n + 1) + x);
        m.indices.insert(m.indices.end(), {i, i + 1, i + static_cast<std::uint32_t>(n) + 1, i + 1, i + static_cast<std::uint32_t>(n) + 2, i + static_cast<std::uint32_t>(n) + 1});
    }
    m.bounds_min = a::Vec3{0, 0, -1}; m.bounds_max = a::Vec3{10, 10, 1};
    return m;
}
bool valid_mesh(const a::MeshPrimitive& m) {
    if (m.indices.size() % 3 != 0) return false;
    for (const std::uint32_t i : m.indices) if (i >= m.positions.size()) return false;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) if (m.indices[t] == m.indices[t + 1] || m.indices[t + 1] == m.indices[t + 2] || m.indices[t] == m.indices[t + 2]) return false;
    return m.normals.empty() || m.normals.size() == m.positions.size();
}
}  // namespace

JAGE_TEST(simplify, quadric_collapse_halves_a_grid_within_the_error_bound) {
    const a::MeshPrimitive g = grid(16);  // 512 triangles
    float err = 0;
    const a::MeshPrimitive half = a::simplify(g, 256, 0.05f, err);
    std::printf("    %zu -> %zu triangles, error %.4f\n", g.indices.size() / 3, half.indices.size() / 3, static_cast<double>(err));
    JAGE_CHECK(valid_mesh(half) && half.indices.size() / 3 <= 300 && half.indices.size() / 3 >= 200);
    JAGE_CHECK(half.uv0.size() == half.positions.size() && half.normals.size() == half.positions.size());
    JAGE_CHECK(err < 0.05f * 14.2f);
    // the boundary stays: corner vertices survive
    bool corner0 = false, corner1 = false;
    for (const a::Vec3& v : half.positions) { if (v.x == 0 && v.y == 0) corner0 = true; if (v.x == 10 && v.y == 10) corner1 = true; }
    JAGE_CHECK(corner0 && corner1);
    const a::MeshPrimitive quarter = a::simplify(half, 128, 0.05f, err);
    JAGE_CHECK(valid_mesh(quarter) && quarter.indices.size() / 3 < half.indices.size() / 3);
    // a target above the count returns the mesh as is
    JAGE_CHECK(a::simplify(g, 10000, 0.05f, err).indices.size() == g.indices.size());
}

JAGE_TEST(meshlets, clusters_cover_every_triangle_once_within_limits) {
    const a::MeshPrimitive g = grid(20);
    const a::MeshletSet set = a::build_meshlets(g, 64, 124);
    JAGE_CHECK(!set.meshlets.empty() && set.meshlets.size() >= g.indices.size() / 3 / 124);
    std::size_t tris = 0;
    std::set<std::array<std::uint32_t, 3>> seen;
    for (const a::Meshlet& m : set.meshlets) {
        JAGE_CHECK(m.vertex_count <= 64 && m.triangle_count <= 124 && m.triangle_count > 0);
        for (std::uint32_t i = 0; i < m.triangle_count; ++i) {
            std::array<std::uint32_t, 3> t;
            for (int k = 0; k < 3; ++k) { const std::uint8_t l = set.meshlet_triangles[m.triangle_offset + i * 3 + static_cast<std::uint32_t>(k)]; JAGE_CHECK(l < m.vertex_count); t[static_cast<std::size_t>(k)] = set.meshlet_vertices[m.vertex_offset + l]; }
            std::sort(t.begin(), t.end());
            seen.insert(t);
            ++tris;
        }
        JAGE_CHECK(m.radius > 0 && m.cone_cutoff <= 1.0f);
    }
    JAGE_CHECK(tris == g.indices.size() / 3 && seen.size() == tris);
}

JAGE_TEST(mesh_derive, lod_chain_and_meshlets_through_the_cache) {
    const jage::test::TempDir dir_tmp_1("mesh-derive", false);
    const std::string& dir = dir_tmp_1.path();
    a::DerivationCache cache(dir);
    const a::MeshPrimitive g = grid(16);
    const jage::core::Sha256 h = jage::core::sha256("grid");
    a::MeshTarget t;
    a::MeshBlob blob;
    std::string error;
    JAGE_CHECK(a::derive_mesh(cache, g, h, t, blob, error));
    JAGE_CHECK(blob.lods.size() >= 3 && blob.lods[0].mesh.indices.size() == g.indices.size() && blob.lods[1].mesh.indices.size() < g.indices.size() && blob.lods[2].mesh.indices.size() < blob.lods[1].mesh.indices.size());
    JAGE_CHECK(blob.lods[1].screen_fraction <= 1.0f && blob.lods[2].screen_fraction < blob.lods[1].screen_fraction && !blob.meshlets.meshlets.empty());
    a::MeshBlob again;
    JAGE_CHECK(a::derive_mesh(cache, g, h, t, again, error) && cache.hits() == 1 && a::serialize_mesh_blob(again) == a::serialize_mesh_blob(blob));
    a::MeshBlob rt;
    JAGE_CHECK(a::deserialize_mesh_blob(a::serialize_mesh_blob(blob), rt) && rt.lods.size() == blob.lods.size() && rt.meshlets.meshlet_vertices == blob.meshlets.meshlet_vertices);
    (void)p::remove_directory(dir);
}

// Bug: the key held lod_ratio in thousandths and max_error in ten-thousandths, so two targets the simplifier tells apart shared a chain.
JAGE_TEST(mesh_derive, targets_that_differ_below_the_old_rounding_derive_apart) {
    const jage::test::TempDir dir_tmp_2("mesh-derive-key", false);
    const std::string& dir = dir_tmp_2.path();
    a::DerivationCache cache(dir);
    const a::MeshPrimitive g = grid(64);
    const jage::core::Sha256 h = jage::core::sha256("grid64");
    a::MeshTarget t1, t2;
    t1.lod_ratio = 0.5001f;
    t2.lod_ratio = 0.5009f;
    t1.max_error = t2.max_error = 1.0f;  // the triangle budget alone stops the reduction
    a::MeshBlob b1, b2;
    std::string error;
    JAGE_CHECK(a::derive_mesh(cache, g, h, t1, b1, error) && a::derive_mesh(cache, g, h, t2, b2, error) && cache.hits() == 0);
    JAGE_CHECK(!(a::mesh_derivation_key(h, g.name, t1) == a::mesh_derivation_key(h, g.name, t2)));
    JAGE_CHECK(b1.lods.size() >= 2 && b2.lods.size() >= 2 && b1.lods[1].mesh.indices.size() != b2.lods[1].mesh.indices.size());
    (void)p::remove_directory(dir);
}

namespace {
// Distance of a point to a triangle: its plane inside the prism, else the nearest edge
float triangle_distance(const a::Vec3& p, const a::Vec3& v0, const a::Vec3& v1, const a::Vec3& v2) {
    using V = std::array<double, 3>;
    const auto sub = [](const a::Vec3& x, const a::Vec3& y) { return V{static_cast<double>(x.x) - static_cast<double>(y.x), static_cast<double>(x.y) - static_cast<double>(y.y), static_cast<double>(x.z) - static_cast<double>(y.z)}; };
    const auto dot = [](const V& x, const V& y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
    const auto cross = [](const V& x, const V& y) { return V{x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]}; };
    const a::Vec3* c[3] = {&v0, &v1, &v2};
    const V n = cross(sub(v1, v0), sub(v2, v0));
    bool inside = dot(n, n) > 0.0;
    double best = 1e30;
    for (int k = 0; k < 3; ++k) {
        const V e = sub(*c[(k + 1) % 3], *c[k]), d = sub(p, *c[k]);
        const double ee = dot(e, e), t = ee > 0.0 ? std::clamp(dot(d, e) / ee, 0.0, 1.0) : 0.0;
        const V off{d[0] - t * e[0], d[1] - t * e[1], d[2] - t * e[2]};
        best = std::min(best, std::sqrt(dot(off, off)));
        inside = inside && dot(cross(e, d), n) >= 0.0;
    }
    if (inside) best = std::min(best, std::fabs(dot(sub(p, v0), n)) / std::sqrt(dot(n, n)));
    return static_cast<float>(best);
}
}  // namespace

// The coast game's deck props drew a quarter of their triangles at sailing zoom: the area-weighted cost let small parts collapse past the error target and the levels switched at halving fractions.
JAGE_TEST(mesh_derive, a_level_error_bounds_the_distance_to_its_surface_and_switches_under_one_pixel) {
    const jage::test::TempDir dir_tmp_3("mesh-error", false);
    const std::string& dir = dir_tmp_3.path();
    a::DerivationCache cache(dir);
    const a::MeshPrimitive g = grid(16);
    a::MeshBlob blob;
    std::string error;
    JAGE_CHECK(a::derive_mesh(cache, g, jage::core::sha256("grid-error"), a::MeshTarget{}, blob, error) && blob.lods.size() >= 2);
    const float diameter = std::sqrt(10.0f * 10.0f * 2 + 2.0f * 2.0f);
    for (std::size_t l = 1; l < blob.lods.size(); ++l) {
        const a::LodLevel& lod = blob.lods[l];
        // every input vertex lies within the level's error of the level's surface
        float far = 0;
        for (const a::Vec3& v : g.positions) {
            float best = 1e30f;
            for (std::size_t i = 0; i + 2 < lod.mesh.indices.size(); i += 3) best = std::min(best, triangle_distance(v, lod.mesh.positions[lod.mesh.indices[i]], lod.mesh.positions[lod.mesh.indices[i + 1]], lod.mesh.positions[lod.mesh.indices[i + 2]]));
            far = std::max(far, best);
        }
        std::printf("    level %zu: %zu triangles, error %.4f, surface distance %.4f, switch at %.4f\n", l, lod.mesh.indices.size() / 3, static_cast<double>(lod.error), static_cast<double>(far), static_cast<double>(lod.screen_fraction));
        JAGE_CHECK(lod.error > 0 && far <= lod.error + 1e-4f && lod.error <= 0.05f * diameter * static_cast<float>(l) + 1e-4f);
        JAGE_CHECK(std::fabs(lod.screen_fraction - std::min(blob.lods[l - 1].screen_fraction, diameter / (lod.error * 1080.0f))) < 1e-6f);
    }
    (void)p::remove_directory(dir);
}

namespace {
double surface_area(const a::MeshPrimitive& m) {
    double sum = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const a::Vec3 &p0 = m.positions[m.indices[t]], &p1 = m.positions[m.indices[t + 1]], &p2 = m.positions[m.indices[t + 2]];
        const double ax = static_cast<double>(p1.x - p0.x), ay = static_cast<double>(p1.y - p0.y), az = static_cast<double>(p1.z - p0.z);
        const double bx = static_cast<double>(p2.x - p0.x), by = static_cast<double>(p2.y - p0.y), bz = static_cast<double>(p2.z - p0.z);
        const double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
        sum += 0.5 * std::sqrt(nx * nx + ny * ny + nz * nz);
    }
    return sum;
}
void set_bounds(a::MeshPrimitive& m) {
    m.bounds_min = m.bounds_max = m.positions.front();
    for (const a::Vec3& v : m.positions) {
        m.bounds_min = a::Vec3{std::min(m.bounds_min.x, v.x), std::min(m.bounds_min.y, v.y), std::min(m.bounds_min.z, v.z)};
        m.bounds_max = a::Vec3{std::max(m.bounds_max.x, v.x), std::max(m.bounds_max.y, v.y), std::max(m.bounds_max.z, v.z)};
    }
}
// `n` quads of 0.3 x 0.2 turned about the up axis in a crown of 6 x 8 x 6; `closed` gives each a back side, welded at its corners
a::MeshPrimitive crown(std::uint32_t n, bool closed, float card = 1.0f) {
    a::MeshPrimitive m;
    m.name = "crown";
    std::uint32_t seed = 1;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
    for (std::uint32_t i = 0; i < n; ++i) {
        const float x = next() * 6, y = next() * 8, z = next() * 6, turn = next() * 6.2831853f, c = std::cos(turn), s = std::sin(turn);
        const std::uint32_t b = static_cast<std::uint32_t>(m.positions.size());
        for (int k = 0; k < 4; ++k) {
            const float u = ((k == 1 || k == 2) ? 0.15f : -0.15f) * card, v = (k > 1 ? 0.1f : -0.1f) * card;
            m.positions.push_back(a::Vec3{x + u * c, y + v, z + u * s});
            m.normals.push_back(a::Vec3{s, 0, -c});
            m.uv0.push_back(a::Vec2{u > 0 ? 1.0f : 0.0f, v > 0 ? 1.0f : 0.0f});
        }
        m.indices.insert(m.indices.end(), {b, b + 1, b + 2, b, b + 2, b + 3});
        if (closed) m.indices.insert(m.indices.end(), {b, b + 2, b + 1, b, b + 3, b + 2});
    }
    set_bounds(m);
    return m;
}
}  // namespace

// A vertex that slides along a flat face or a straight side leaves the surface where it was: a tenth of its way counts, all of it where paint goes with it.
JAGE_TEST(mesh_derive, a_level_that_keeps_the_surface_draws_near_the_camera) {
    a::MeshPrimitive plane = grid(32), tube;
    for (a::Vec3& v : plane.positions) v.z = 0;
    set_bounds(plane);
    constexpr std::uint32_t kSides = 8, kRings = 64;
    for (std::uint32_t r = 0; r <= kRings; ++r) for (std::uint32_t i = 0; i < kSides; ++i) {
        const float turn = static_cast<float>(i) * 6.2831853f / static_cast<float>(kSides);
        tube.positions.push_back(a::Vec3{std::cos(turn) * 0.5f, static_cast<float>(r) * 0.25f, std::sin(turn) * 0.5f});
        tube.normals.push_back(a::Vec3{std::cos(turn), 0, std::sin(turn)});
    }
    for (std::uint32_t r = 0; r < kRings; ++r) for (std::uint32_t i = 0; i < kSides; ++i) {
        const std::uint32_t p0 = r * kSides + i, p1 = r * kSides + (i + 1) % kSides;
        tube.indices.insert(tube.indices.end(), {p0, p0 + kSides, p1, p1, p0 + kSides, p1 + kSides});
    }
    set_bounds(tube);
    for (const a::MeshPrimitive* m : {&plane, &tube}) {
        const a::MeshBlob chain = a::build_lod_chain(*m, a::MeshTarget{});
        JAGE_CHECK(chain.lods.size() >= 2);
        if (chain.lods.size() < 2) continue;
        std::printf("    %zu -> %zu triangles, error %.6f, switch at %.3f of the screen\n", chain.lods[0].mesh.indices.size() / 3, chain.lods[1].mesh.indices.size() / 3, static_cast<double>(chain.lods[1].error), static_cast<double>(chain.lods[1].screen_fraction));
        a::MeshPrimitive skin = *m, paint = *m, plain = *m;
        skin.joints.assign(skin.positions.size() * 4, 0);
        skin.weights.assign(skin.positions.size() * 4, 0.25f);
        for (const a::Vec3& v : m->positions) paint.colors.push_back(a::Vec4{v.x > m->bounds_max.x * 0.5f ? 1.0f : 0.0f, 0, 0, 1});
        plain.colors.assign(plain.positions.size(), a::Vec4{0.5f, 0.5f, 0.5f, 1});
        const a::MeshBlob way = a::build_lod_chain(skin, a::MeshTarget{}), coloured = a::build_lod_chain(paint, a::MeshTarget{}), grey = a::build_lod_chain(plain, a::MeshTarget{});
        JAGE_CHECK(way.lods.size() == chain.lods.size() && coloured.lods.size() == chain.lods.size() && grey.lods.size() == chain.lods.size());
        if (way.lods.size() != chain.lods.size() || coloured.lods.size() != chain.lods.size() || grey.lods.size() != chain.lods.size()) continue;
        for (std::size_t l = 1; l < chain.lods.size(); ++l) {
            JAGE_CHECK(coloured.lods[l].error == way.lods[l].error && coloured.lods[l].screen_fraction == way.lods[l].screen_fraction && grey.lods[l].error == chain.lods[l].error);
        }
        JAGE_CHECK(way.lods[1].error > 0 && std::fabs(chain.lods[1].error - 0.1f * way.lods[1].error) <= 1e-3f * way.lods[1].error);
        JAGE_CHECK(chain.lods[1].screen_fraction < 1.0f && chain.lods[1].screen_fraction >= std::min(1.0f, way.lods[1].screen_fraction * 9.9f));
    }
    // a skin bends what is flat at rest: its levels keep the vertices' way
    a::MeshPrimitive skinned = tube;
    skinned.joints.assign(skinned.positions.size() * 4, 0);
    skinned.weights.assign(skinned.positions.size() * 4, 0.25f);
    const a::MeshBlob bent = a::build_lod_chain(skinned, a::MeshTarget{});
    JAGE_CHECK(bent.lods.size() >= 2 && bent.lods[1].error > 0.1f);
}

// Leaf cards lose cards and widen the ones that stay: the covered area holds, no card is crumpled, and the error is the width of a widened card.
namespace {
// The pixels a crown covers seen from its side (0) or its front (1), a pixel `cell` metres wide, over the 6 x 8 m its cards stand in and 1 m around it
std::vector<bool> covered_pixels(const a::MeshPrimitive& m, int side, float cell, int& columns) {
    columns = static_cast<int>(8.0f / cell) + 1;
    const int rows = static_cast<int>(10.0f / cell) + 1;
    std::vector<bool> out(static_cast<std::size_t>(columns) * static_cast<std::size_t>(rows), false);
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        double x[3], y[3];
        for (std::size_t k = 0; k < 3; ++k) {
            const a::Vec3& v = m.positions[m.indices[t + k]];
            x[k] = (static_cast<double>(side == 0 ? v.z : v.x) + 1.0) / static_cast<double>(cell); y[k] = (static_cast<double>(v.y) + 1.0) / static_cast<double>(cell);
        }
        const double turn = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (turn == 0.0) continue;
        const int x0 = std::max(0, static_cast<int>(std::min({x[0], x[1], x[2]}))), x1 = std::min(columns - 1, static_cast<int>(std::max({x[0], x[1], x[2]})));
        const int y0 = std::max(0, static_cast<int>(std::min({y[0], y[1], y[2]}))), y1 = std::min(rows - 1, static_cast<int>(std::max({y[0], y[1], y[2]})));
        for (int py = y0; py <= y1; ++py) for (int px = x0; px <= x1; ++px) {
            bool in = true;
            for (std::size_t k = 0; k < 3; ++k) {
                const std::size_t n = (k + 1) % 3;
                in = in && ((x[n] - x[k]) * (py + 0.5 - y[k]) - (px + 0.5 - x[k]) * (y[n] - y[k])) * turn >= 0.0;
            }
            if (in) out[static_cast<std::size_t>(py) * static_cast<std::size_t>(columns) + static_cast<std::size_t>(px)] = true;
        }
    }
    return out;
}
}  // namespace

JAGE_TEST(mesh_derive, a_model_can_keep_only_its_source_level_through_the_intermediate) {
    a::Model m;
    m.meshes.emplace_back().primitives.push_back(crown(1200, false, 0.2f));
    const auto original = a::serialize_model(m);
    JAGE_CHECK(a::build_lod_chain(m.meshes.front().primitives.front(), {}).lods.size() > 1);
    a::ModelImportSettings settings;
    std::string error;
    namespace j = jage::core::json;
    JAGE_CHECK(!a::parse_model_import_settings(j::Value(j::Object{{"generate_lods", j::Value(1)}}), settings, error));
    JAGE_CHECK(a::parse_model_import_settings(j::Value(j::Object{{"generate_lods", j::Value(false)}}), settings, error));
    a::apply_model_import_settings(m, settings);
    a::Model back;
    const auto bytes = a::serialize_model(m);
    JAGE_CHECK(bytes != original && a::deserialize_model(bytes, back));
    if (back.meshes.empty() || back.meshes.front().primitives.empty()) { JAGE_CHECK(false); return; }
    const auto report = a::model_report(back);
    JAGE_CHECK(report.find("generate_lods") != nullptr && !report.find("generate_lods")->as_bool());
    const auto chain = a::build_lod_chain(back.meshes.front().primitives.front(), {});
    JAGE_CHECK(chain.lods.size() == 1 && chain.lods.front().mesh.indices == m.meshes.front().primitives.front().indices);
}

// A bought tree's own last level had 77,000 to 89,000 triangles and its chain ended at an eighth of them.
JAGE_TEST(mesh_derive, a_dense_crown_gets_levels_below_an_eighth_and_keeps_its_look) {
    const a::MeshPrimitive full = crown(40000, false, 0.2f);  // cards of 6 x 4 cm: the sky shows between them
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    const double area = surface_area(full);
    for (std::size_t i = 1; i < chain.lods.size(); ++i) {
        const a::LodLevel &l = chain.lods[i], &above = chain.lods[i - 1];
        const double kept = surface_area(l.mesh) / area;
        std::printf("    level %zu: %zu triangles, %.3f of the area, error %.4f, switch at %.4f of the screen", i, l.mesh.indices.size() / 3, kept, static_cast<double>(l.error), static_cast<double>(l.screen_fraction));
        JAGE_CHECK(valid_mesh(l.mesh) && kept > 0.95 && kept < 1.05 && l.error >= above.error && l.screen_fraction <= above.screen_fraction);
        // where the level takes over, its error is one pixel wide: seen here at twice that sharpness
        for (int side = 0; side < 2; ++side) {
            int columns = 0;
            const std::vector<bool> was = covered_pixels(full, side, l.error * 0.5f, columns), is = covered_pixels(l.mesh, side, l.error * 0.5f, columns);
            const double before = static_cast<double>(std::count(was.begin(), was.end(), true)), after = static_cast<double>(std::count(is.begin(), is.end(), true));
            std::printf(", %.3f of %.0f covered pixels", after / before, before);
            JAGE_CHECK(before > 0 && after > before * 0.95 && after < before * 1.05);
        }
        std::printf("\n");
    }
    JAGE_CHECK(full.indices.size() / 3 == 80000 && chain.lods.size() == 7 && chain.lods.back().mesh.indices.size() / 3 <= 2000);
    a::MeshTarget fixed;
    fixed.dense_triangles = 0;
    JAGE_CHECK(a::build_lod_chain(full, fixed).lods.size() == 4);
}

namespace {
// Leaves of 5 x 1.6 cm in a crown: six rows of four triangles, pointed at both ends, folded along the midrib and bent over their length
a::MeshPrimitive leaves(int n) {
    a::MeshPrimitive m;
    m.name = "leaves";
    std::uint32_t seed = 11;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<double>(seed >> 8) / 16777216.0; };
    for (int i = 0; i < n; ++i) {
        const double x = next() * 2, y = next() * 2, z = next() * 2, turn = next() * 6.2831853, lift = (next() - 0.5) * 1.5;
        const double l[3] = {std::cos(turn) * std::cos(lift), std::sin(lift), std::sin(turn) * std::cos(lift)}, w[3] = {-std::sin(turn), 0, std::cos(turn)};
        const double up[3] = {l[1] * w[2] - l[2] * w[1], l[2] * w[0] - l[0] * w[2], l[0] * w[1] - l[1] * w[0]};
        const auto b = static_cast<std::uint32_t>(m.positions.size());
        for (int row = 0; row < 7; ++row) for (int side = -1; side < 2; ++side) {
            const double along = row / 6.0 - 0.5, half = 0.001 + 0.007 * (1.0 - 4.0 * along * along), rise = 0.002 * std::abs(side) - 0.012 * along * along;
            const auto at = [&](double o, int k) { return static_cast<float>(o + l[k] * along * 0.05 + w[k] * side * half + up[k] * rise); };
            m.positions.push_back(a::Vec3{at(x, 0), at(y, 1), at(z, 2)});
            m.normals.push_back(a::Vec3{static_cast<float>(up[0]), static_cast<float>(up[1]), static_cast<float>(up[2])});
            m.uv0.push_back(a::Vec2{static_cast<float>(side + 1) * 0.5f, static_cast<float>(row) / 6.0f});
        }
        for (std::uint32_t row = 0; row < 6; ++row) for (std::uint32_t side = 0; side < 2; ++side) { const std::uint32_t q = b + row * 3 + side; m.indices.insert(m.indices.end(), {q, q + 1, q + 4, q, q + 4, q + 3}); }
    }
    set_bounds(m);
    return m;
}
// The separate pieces of a level by the vertices its triangles share: per vertex the first vertex of its piece
std::vector<std::uint32_t> piece_of_vertex(const a::MeshPrimitive& m) {
    std::vector<std::uint32_t> of(m.positions.size());
    for (std::uint32_t i = 0; i < of.size(); ++i) of[i] = i;
    const auto root = [&](std::uint32_t v) { while (of[v] != v) v = of[v]; return v; };
    for (std::size_t t = 0; t < m.indices.size(); t += 3) for (std::size_t k = 1; k < 3; ++k) { const std::uint32_t p = root(m.indices[t]), q = root(m.indices[t + k]); of[std::max(p, q)] = std::min(p, q); }
    for (std::uint32_t i = 0; i < of.size(); ++i) of[i] = root(i);
    return of;
}
std::size_t pieces_in(const a::MeshPrimitive& m) {
    const std::vector<std::uint32_t> of = piece_of_vertex(m);
    std::vector<bool> there(of.size(), false);  // a vertex no triangle uses is no piece
    for (const std::uint32_t i : m.indices) there[of[i]] = true;
    return static_cast<std::size_t>(std::count(there.begin(), there.end(), true));
}
}  // namespace

// A bought tree has 26,000 leaves of 24 triangles: its first levels take the triangles inside a leaf, and only after that leaves go.
JAGE_TEST(mesh_derive, modelled_leaves_lose_their_inner_triangles_before_any_leaf_goes) {
    const a::MeshPrimitive full = leaves(4000);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    const double area = surface_area(full);
    JAGE_CHECK(pieces_in(full) == 4000 && chain.lods.size() > 5);
    for (std::size_t i = 1; i < chain.lods.size(); ++i) {
        const a::LodLevel& l = chain.lods[i];
        const double kept = surface_area(l.mesh) / area;
        const std::size_t left = pieces_in(l.mesh);
        std::printf("    level %zu: %zu triangles in %zu leaves, %.3f of the area, error %.4f\n", i, l.mesh.indices.size() / 3, left, kept, static_cast<double>(l.error));
        JAGE_CHECK(valid_mesh(l.mesh) && kept > 0.95 && kept < 1.05 && l.error >= chain.lods[i - 1].error);
        if (i <= 3) JAGE_CHECK(left == 4000 && l.mesh.indices.size() / 3 <= (full.indices.size() / 3 >> i) * 11 / 10 && l.error < 0.01f);
    }
}

namespace {
// 4000 blades of 50 cm in every direction, `rows` corners long on either side, bent by `bend` within and out of their surface, or `aside` within it alone
a::MeshPrimitive blades(int rows, double width, double bend, bool aside = false) {
    a::MeshPrimitive m;
    m.name = "blades";
    const double ahead = aside ? 0.0 : 0.70710678, side_way = aside ? 1.0 : 0.70710678;
    std::uint32_t seed = 7;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<double>(seed >> 8) / 16777216.0; };
    for (int i = 0; i < 4000; ++i) {
        const double x = next() * 6, y = next() * 8, z = next() * 6, turn = next() * 6.2831853, lift = (next() - 0.5) * 1.5;
        const double l[3] = {std::cos(turn) * std::cos(lift), std::sin(lift), std::sin(turn) * std::cos(lift)}, w[3] = {-std::sin(turn), 0, std::cos(turn)};
        const double n[3] = {l[1] * w[2] - l[2] * w[1], l[2] * w[0] - l[0] * w[2], l[0] * w[1] - l[1] * w[0]};
        const auto b = static_cast<std::uint32_t>(m.positions.size());
        for (int row = 0; row < rows; ++row) for (int side = 0; side < 2; ++side) {
            const double along = static_cast<double>(row) / (rows - 1) - 0.5, up = bend * (1.0 - 4.0 * along * along), out = (side - 0.5) * width;
            const auto at = [&](double o, int k) { return static_cast<float>(o + l[k] * along * 0.5 + (n[k] * ahead + w[k] * side_way) * up + w[k] * out); };
            m.positions.push_back(a::Vec3{at(x, 0), at(y, 1), at(z, 2)});
        }
        for (std::uint32_t row = 0; row + 1 < static_cast<std::uint32_t>(rows); ++row) { const std::uint32_t q = b + row * 2; m.indices.insert(m.indices.end(), {q, q + 1, q + 3, q, q + 3, q + 2}); }
    }
    set_bounds(m);
    return m;
}
// The longest way between two corners of a blade, and how far its corners lie from that line, each in the mean over the blades
struct Shape { double blades = 0, length = 0, bend = 0; };
Shape shape_of(const a::MeshPrimitive& m) {
    const std::vector<std::uint32_t> of = piece_of_vertex(m);
    std::vector<std::vector<a::Vec3>> corners(of.size());
    for (std::size_t v = 0; v < of.size(); ++v) corners[of[v]].push_back(m.positions[v]);
    const auto apart = [](const a::Vec3& p, const a::Vec3& q) { const double x = static_cast<double>(p.x - q.x), y = static_cast<double>(p.y - q.y), z = static_cast<double>(p.z - q.z); return std::sqrt(x * x + y * y + z * z); };
    Shape s;
    for (const std::vector<a::Vec3>& c : corners) {
        if (c.empty()) continue;
        std::size_t from = 0, to = 0;
        for (std::size_t i = 0; i < c.size(); ++i) for (std::size_t k = i + 1; k < c.size(); ++k) if (apart(c[i], c[k]) > apart(c[from], c[to])) { from = i; to = k; }
        const double length = apart(c[from], c[to]);
        double bend = 0;
        for (const a::Vec3& v : c) { const double p = apart(c[from], v), q = apart(c[to], v), along = (p * p - q * q + length * length) / (2 * length); bend = std::max(bend, std::sqrt(std::max(0.0, p * p - along * along))); }
        s.blades += 1; s.length += length; s.bend += bend;
    }
    s.length /= s.blades; s.bend /= s.blades;
    return s;
}
}  // namespace

namespace {
// Open tubes of five sides and `rings` rings, `length` long and slightly bent
constexpr double kBend = 0.3;  // metres to the side per square metre up
double bow_of(double length, double bend) { return bend * length * length * 0.25; }  // how far such a tube's middle lies from the line between its ends
void add_stems(a::MeshPrimitive& m, int count, double length, double radius, int rings = 11, double bend = kBend) {
    constexpr int kSides = 5;
    const int kRings = rings;
    std::uint32_t seed = 3;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<double>(seed >> 8) / 16777216.0; };
    for (int i = 0; i < count; ++i) {
        const double x = next() * 2, y = next(), z = next() * 2;
        const auto b = static_cast<std::uint32_t>(m.positions.size());
        for (int ring = 0; ring < kRings; ++ring) for (int side = 0; side < kSides; ++side) {
            const double turn = side * 6.2831853 / kSides, up = ring * length / (kRings - 1);
            m.positions.push_back(a::Vec3{static_cast<float>(x + radius * std::cos(turn) + up * up * bend), static_cast<float>(y + up), static_cast<float>(z + radius * std::sin(turn))});
            m.normals.push_back(a::Vec3{static_cast<float>(std::cos(turn)), 0, static_cast<float>(std::sin(turn))});
            m.uv0.push_back(a::Vec2{static_cast<float>(side) / kSides, static_cast<float>(ring)});
        }
        for (std::uint32_t ring = 0; ring + 1 < static_cast<std::uint32_t>(rings); ++ring) for (std::uint32_t side = 0; side < kSides; ++side) {
            const std::uint32_t p = b + ring * kSides + side, q = b + ring * kSides + (side + 1) % kSides;
            m.indices.insert(m.indices.end(), {p, p + kSides, q + kSides, p, q + kSides, q});
        }
    }
    set_bounds(m);
}
// The pieces of a level at least `tall` high: how many, and their triangles and metres of surface across in the mean
struct Stems { double count = 0, triangles = 0, wide = 0, thick = 0; };  // thick: the widest place of any stem, the largest height of a triangle over its longest side
Stems stems_of(const a::MeshPrimitive& m, double tall, double length) {
    const std::vector<std::uint32_t> of = piece_of_vertex(m);
    std::vector<double> low(of.size(), 1e9), high(of.size(), -1e9), area(of.size(), 0), thick(of.size(), 0);
    std::vector<std::size_t> triangles(of.size(), 0);
    for (std::size_t v = 0; v < of.size(); ++v) { low[of[v]] = std::min(low[of[v]], static_cast<double>(m.positions[v].y)); high[of[v]] = std::max(high[of[v]], static_cast<double>(m.positions[v].y)); }
    for (std::size_t t = 0; t < m.indices.size(); t += 3) {
        a::MeshPrimitive one;
        one.positions = {m.positions[m.indices[t]], m.positions[m.indices[t + 1]], m.positions[m.indices[t + 2]]};
        one.indices = {0, 1, 2};
        const double covered = surface_area(one);
        double longest = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            const a::Vec3 &from = one.positions[k], &to = one.positions[(k + 1) % 3];
            longest = std::max(longest, std::sqrt(static_cast<double>((to.x - from.x) * (to.x - from.x) + (to.y - from.y) * (to.y - from.y) + (to.z - from.z) * (to.z - from.z))));
        }
        area[of[m.indices[t]]] += covered; ++triangles[of[m.indices[t]]];
        thick[of[m.indices[t]]] = std::max(thick[of[m.indices[t]]], longest > 0 ? covered * 2 / longest : 0.0);
    }
    Stems out;
    for (std::size_t p = 0; p < of.size(); ++p) if (high[p] - low[p] > tall) { out.count += 1; out.wide += area[p] / length; out.thick = std::max(out.thick, thick[p]); out.triangles += static_cast<double>(triangles[p]); }
    if (out.count > 0) { out.wide /= out.count; out.triangles /= out.count; }
    return out;
}
}  // namespace

// The stems between the leaves stay, all of them, and none is anywhere wider than the tube it was, but for a triangle that spans the
// tube's bend: a twig twice as thick shows long before a leaf does.
JAGE_TEST(mesh_derive, stems_among_leaves_stay_and_never_widen) {
    for (const double bend : {0.0, kBend}) {
        a::MeshPrimitive full = leaves(4000);
        add_stems(full, 60, 0.3, 0.005, 11, bend);
        const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
        JAGE_CHECK(chain.lods.size() > 5);
        const Stems was = stems_of(full, 0.2, 0.3);
        const double bow = bow_of(0.3, bend);
        for (std::size_t i = 0; i < chain.lods.size(); ++i) {
            const Stems s = stems_of(chain.lods[i].mesh, 0.2, 0.3);
            const double error = static_cast<double>(chain.lods[i].error);
            std::printf("    bow %.4f, level %zu: %zu triangles, %.0f stems of %.1f triangles, %.4f m of surface across, %.4f at the widest, error %.4f\n", bow, i, chain.lods[i].mesh.indices.size() / 3, s.count, s.triangles, s.wide, s.thick, error);
            JAGE_CHECK(s.count == 60 && s.thick < 0.01 + bow && s.wide < was.wide * 1.15 + bow && s.wide > was.wide * 0.15);
            JAGE_CHECK(s.thick < 0.01 + error);
        }
    }
}

// A sapling's twigs are three leaves long: they go with the leaves, and the ones left keep their width while the leaves cover what went.
JAGE_TEST(mesh_derive, short_stems_go_with_the_leaves_and_never_widen) {
    a::MeshPrimitive full = leaves(4000);
    add_stems(full, 200, 0.15, 0.002);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() > 5);
    const Stems was = stems_of(full, 0.12, 0.15);
    const double area = surface_area(full), bow = bow_of(0.15, kBend);
    for (std::size_t i = 0; i < chain.lods.size(); ++i) {
        const Stems s = stems_of(chain.lods[i].mesh, 0.12, 0.15);
        const double covered = surface_area(chain.lods[i].mesh) / area;
        std::printf("    level %zu: %zu triangles, %.0f stems, %.4f m of surface across, %.4f at the widest, %.2f of the area\n", i, chain.lods[i].mesh.indices.size() / 3, s.count, s.wide, s.thick, covered);
        JAGE_CHECK(s.count > 0 && s.thick < 0.004 + bow && s.wide < was.wide * 1.15 + bow && s.wide > was.wide * 0.15 && covered > 0.75 && covered < 1.05);
    }
    JAGE_CHECK(stems_of(chain.lods.back().mesh, 0.12, 0.15).count < 100);
}

// A bought oak's limbs are a mesh of their own, 505 open tubes of 29 triangles: taken for leaves they were thinned out and the rest
// widened to shards of bark. They are limbs, so no level has one thicker than it was.
JAGE_TEST(mesh_derive, a_mesh_of_limbs_alone_never_widens_them) {
    a::MeshPrimitive full;
    full.name = "limbs";
    add_stems(full, 500, 0.1, 0.004, 4);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() > 2);
    const Stems was = stems_of(full, 0.05, 0.1);
    const double area = surface_area(full);
    for (std::size_t i = 0; i < chain.lods.size(); ++i) {
        const Stems s = stems_of(chain.lods[i].mesh, 0.05, 0.1);
        const double covered = surface_area(chain.lods[i].mesh) / area;
        std::printf("    level %zu: %zu triangles, %.0f limbs, %.4f m of surface across, %.4f at the widest, %.2f of the area, error %.4f\n", i, chain.lods[i].mesh.indices.size() / 3, s.count, s.wide, s.thick, covered, static_cast<double>(chain.lods[i].error));
        JAGE_CHECK(valid_mesh(chain.lods[i].mesh) && s.thick < 0.0096 && s.wide < was.wide * 1.15 && covered < 1.05);
    }
}

// Leaves fold and thin and a ground plane is measured against its levels, each on the job threads: the bytes are those of one thread.
JAGE_TEST(mesh_derive, one_thread_and_eight_derive_the_same_bytes) {
    const auto bytes = [](const a::MeshPrimitive& m) { return a::serialize_mesh_blob(a::build_lod_chain(m, a::MeshTarget{})); };
    a::MeshPrimitive ground = grid(96);
    for (std::size_t v = 0; v < ground.positions.size(); ++v) ground.positions[v].z += static_cast<float>(0.02 * std::sin(static_cast<double>(v) * 0.7));
    const a::MeshPrimitive crowns = leaves(6000);
    if (jage::jobs::started()) jage::jobs::stop();
    const std::vector<std::uint8_t> one = bytes(crowns), one_ground = bytes(ground);
    const jage::jobs::ScopedStart pool(8);
    JAGE_CHECK(jage::jobs::worker_count() == 8);
    const std::uint64_t before = jage::jobs::stats().taken;
    JAGE_CHECK(bytes(crowns) == one && bytes(ground) == one_ground);
    std::printf("    %llu parts on the job threads\n", static_cast<unsigned long long>(jage::jobs::stats().taken - before));
    JAGE_CHECK(jage::jobs::stats().taken > before);
}

// A fir's twigs are 50 cm long and 3 cm wide: longer needles read as straw from afar, wider ones stay under a pixel.
JAGE_TEST(mesh_derive, thinned_needles_grow_in_width_and_keep_their_length) {
    const a::MeshPrimitive full = blades(2, 0.03, 0.0);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() >= 4);
    for (std::size_t i = 1; i < 4 && i < chain.lods.size(); ++i) {
        const Shape s = shape_of(chain.lods[i].mesh);
        const double width = surface_area(chain.lods[i].mesh) / (s.blades * 0.5), wanted = 0.03 * std::pow(2.0, static_cast<double>(i));
        std::printf("    level %zu: %.0f needles, %.3f m long over the corners, %.3f m wide, error %.4f\n", i, s.blades, s.length, width, static_cast<double>(chain.lods[i].error));
        JAGE_CHECK(valid_mesh(chain.lods[i].mesh) && s.blades == 4000 >> i && std::fabs(width - wanted) < wanted * 0.02 && std::fabs(s.length - std::sqrt(0.25 + wanted * wanted)) < 0.005);
        JAGE_CHECK(static_cast<double>(chain.lods[i].error) > wanted * 0.98);
    }
}

// A bent blade grows about its bend, not about the line between its ends: at the second level the ends are pointed and the rest twice as wide.
JAGE_TEST(mesh_derive, a_bent_blade_keeps_its_bend_when_it_loses_triangles) {
    const a::MeshPrimitive full = blades(5, 0.02, 0.06);
    const Shape was = shape_of(full);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() >= 3);
    for (std::size_t i = 1; i < 3 && i < chain.lods.size(); ++i) {
        const Shape s = shape_of(chain.lods[i].mesh);
        const double area = surface_area(chain.lods[i].mesh) / surface_area(full);
        std::printf("    level %zu: %.0f blades, %.3f m long, bend %.3f m of %.3f, %.3f of the area, error %.4f\n", i, s.blades, s.length, s.bend, was.bend, area, static_cast<double>(chain.lods[i].error));
        JAGE_CHECK(valid_mesh(chain.lods[i].mesh) && s.length < was.length * 1.02 && std::fabs(s.bend - was.bend) < was.bend * 0.25 && std::fabs(area - 1.0) < 0.05);
    }
}

// Bent within its own surface: the two inner corners of a blade of four spread about their own middle, which lies off the line between its ends.
JAGE_TEST(mesh_derive, a_blade_bent_sideways_keeps_its_bow_when_it_loses_triangles) {
    const a::MeshPrimitive full = blades(5, 0.02, 0.06, true);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() >= 3);
    if (chain.lods.size() < 3) return;
    const a::MeshPrimitive& level = chain.lods[2].mesh;
    const std::vector<std::uint32_t> of = piece_of_vertex(level);
    std::vector<std::vector<a::Vec3>> corners(of.size());
    for (std::size_t v = 0; v < of.size(); ++v) corners[of[v]].push_back(level.positions[v]);
    const auto apart = [](const a::Vec3& p, const a::Vec3& q) { return std::hypot(static_cast<double>(p.x - q.x), static_cast<double>(p.y - q.y), static_cast<double>(p.z - q.z)); };
    double count = 0, bow = 0, wide = 0;
    for (std::vector<a::Vec3>& c : corners) {
        if (c.size() != 4) continue;
        std::size_t from = 0, to = 1;
        for (std::size_t i = 0; i < 4; ++i) for (std::size_t k = i + 1; k < 4; ++k) if (apart(c[i], c[k]) > apart(c[from], c[to])) { from = i; to = k; }
        std::swap(c[0], c[from]);
        std::swap(c[1], c[to]);
        const a::Vec3 middle{(c[2].x + c[3].x) * 0.5f, (c[2].y + c[3].y) * 0.5f, (c[2].z + c[3].z) * 0.5f};
        const double length = apart(c[0], c[1]), p = apart(c[0], middle), q = apart(c[1], middle), along = (p * p - q * q + length * length) / (2 * length);
        count += 1; bow += std::sqrt(std::max(0.0, p * p - along * along)); wide += apart(c[2], c[3]);
    }
    bow /= std::max(count, 1.0); wide /= std::max(count, 1.0);
    const double area = surface_area(level) / surface_area(full);
    std::printf("    %.0f blades of four corners, bow %.4f m of 0.0600, inner corners %.4f m apart, %.3f of the area, error %.4f\n", count, bow, wide, area, static_cast<double>(chain.lods[2].error));
    JAGE_CHECK(valid_mesh(level) && count == 4000 && std::fabs(bow - 0.06) < 0.015 && std::fabs(area - 1.0) < 0.05);
}

JAGE_TEST(mesh_derive, cards_with_vertices_no_triangle_uses_get_the_levels_of_those_without) {
    const a::MeshPrimitive full = crown(2000, false);
    a::MeshPrimitive spare = full;  // each vertex once more in front, at its place, and the triangles on the second set
    const auto twice = [](auto& values) { const auto once = values; values.insert(values.end(), once.begin(), once.end()); };
    twice(spare.positions); twice(spare.normals); twice(spare.tangents); twice(spare.uv0); twice(spare.uv1); twice(spare.colors);
    for (std::uint32_t& i : spare.indices) i += static_cast<std::uint32_t>(full.positions.size());
    const a::MeshBlob want = a::build_lod_chain(full, a::MeshTarget{}), got = a::build_lod_chain(spare, a::MeshTarget{});
    JAGE_CHECK(want.lods.size() == 4 && got.lods.size() == want.lods.size());
    for (std::size_t i = 1; i < want.lods.size() && i < got.lods.size(); ++i) {
        JAGE_CHECK(valid_mesh(got.lods[i].mesh) && got.lods[i].mesh.indices.size() == want.lods[i].mesh.indices.size());
        JAGE_CHECK(std::fabs(surface_area(got.lods[i].mesh) - surface_area(want.lods[i].mesh)) < surface_area(want.lods[i].mesh) * 0.001);
    }
}

JAGE_TEST(mesh_derive, a_crown_of_cards_keeps_its_covered_area_at_half_the_triangles) {
    const a::MeshPrimitive full = crown(2000, false);
    const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() == 4);
    const double area = surface_area(full);
    for (std::size_t i = 1; i < chain.lods.size(); ++i) {
        const a::LodLevel& l = chain.lods[i];
        const double kept = surface_area(l.mesh) / area, share = static_cast<double>(l.mesh.indices.size()) / static_cast<double>(full.indices.size());
        std::printf("    level %zu: %.3f of the triangles, %.3f of the area, error %.4f\n", i, share, kept, static_cast<double>(l.error));
        JAGE_CHECK(valid_mesh(l.mesh) && l.mesh.positions.size() * 3 == l.mesh.indices.size() * 2 && l.mesh.uv0.size() == l.mesh.positions.size());
        JAGE_CHECK(std::fabs(share - std::pow(0.5, static_cast<double>(i))) < 0.01 && kept > 0.95 && kept < 1.05);
        JAGE_CHECK(l.error >= chain.lods[i - 1].error && l.screen_fraction <= chain.lods[i - 1].screen_fraction);
    }
    JAGE_CHECK(chain.lods[1].error > 0.3f && chain.lods[1].error < 0.4f);  // a card of 0.3 x 0.2 is 0.35 wide with twice the area
    const a::MeshPrimitive paired = crown(200, true);
    const a::MeshBlob paired_levels = a::build_lod_chain(paired, a::MeshTarget{});
    JAGE_CHECK(paired_levels.lods.size() == 4);
    for (const a::LodLevel& l : paired_levels.lods) {
        JAGE_CHECK(valid_mesh(l.mesh) && l.mesh.positions.size() * 3 == l.mesh.indices.size());
        JAGE_CHECK(std::fabs(surface_area(l.mesh) / surface_area(paired) - 1.0) < 0.03);
    }
    // A solid has no reversed twins. Collapse tetrahedra in place.
    a::MeshPrimitive things = paired;
    things.indices.clear();
    for (std::uint32_t b = 0; b < things.positions.size(); b += 4) {
        things.positions[b + 3].x += things.normals[b].x * 0.1f;
        things.positions[b + 3].z += things.normals[b].z * 0.1f;
        things.indices.insert(things.indices.end(), {b, b + 1, b + 2, b, b + 3, b + 1, b, b + 2, b + 3, b + 1, b + 3, b + 2});
    }
    set_bounds(things);
    const a::MeshBlob solid = a::build_lod_chain(things, a::MeshTarget{});
    for (const a::LodLevel& l : solid.lods) for (const a::Vec3& v : l.mesh.positions) {
        bool found = false;
        for (const a::Vec3& w : things.positions) found = found || (v.x == w.x && v.y == w.y && v.z == w.z);
        JAGE_CHECK(found);
    }
}


namespace {
std::string_view rejected(std::string_view label, a::MaterialData::Alpha alpha = a::MaterialData::Alpha::Opaque,
                          a::HeadPolicy mode = a::HeadPolicy::Auto) {
    const auto full = grid(4);
    return a::omit_head(full, &full, alpha, mode, label);
}
}

JAGE_TEST(mesh_derive, a_lattice_keeps_its_holes) { JAGE_CHECK(rejected("iron_lattice") == "lattice"); }
JAGE_TEST(mesh_derive, a_railing_keeps_its_bars) { JAGE_CHECK(rejected("Railing") == "railing"); }
JAGE_TEST(mesh_derive, leaves_keep_their_edges) { JAGE_CHECK(rejected("OakLeaves") == "leaves"); }
JAGE_TEST(mesh_derive, text_keeps_its_strokes) { JAGE_CHECK(rejected("Text.2") == "text"); }
JAGE_TEST(mesh_derive, cutouts_wait_for_the_whole_model) { JAGE_CHECK(rejected("plant", a::MaterialData::Alpha::Mask) == "cutout"); }
JAGE_TEST(mesh_derive, blends_wait_for_the_whole_model) { JAGE_CHECK(rejected("pane", a::MaterialData::Alpha::Blend) == "blend"); }

JAGE_TEST(mesh_derive, the_asset_can_override_either_choice_but_cannot_supply_a_missing_level) {
    const auto full = grid(4);
    const auto on = a::head_policy(jage::core::json::Object{{"coarse", "always"}});
    const auto off = a::head_policy(jage::core::json::Object{{"coarse", "never"}});
    JAGE_CHECK(rejected("text", a::MaterialData::Alpha::Mask, on).empty());
    JAGE_CHECK(rejected("stone", a::MaterialData::Alpha::Opaque, off) == "disabled");
    JAGE_CHECK(a::omit_head(full, nullptr, a::MaterialData::Alpha::Opaque, on, "") == "no_level");
    JAGE_CHECK(a::silhouette_percent(full, full) == 100);
    auto lost = full;
    lost.indices.resize(lost.indices.size() / 2);
    JAGE_CHECK(a::omit_head(full, &lost, a::MaterialData::Alpha::Opaque, a::HeadPolicy::Auto, "") == "shape");
    JAGE_CHECK(a::omit_head(lost, &full, a::MaterialData::Alpha::Opaque, a::HeadPolicy::Auto, "") == "shape");
}

JAGE_TEST(mesh_derive, a_head_holds_only_the_last_geometry_and_the_whole_box) {
    a::MeshBlob blob;
    blob.lods.push_back({grid(8), 0, 1});
    blob.lods.push_back({grid(2), 1, 0.1f});
    a::ModelHead head;
    head[4] = {jage::core::sha256("source"), {}, {blob}, true};
    auto bytes = a::write_head(head);
    JAGE_CHECK(bytes.size() < a::serialize_mesh_blob(blob).size());
    a::ModelHead out;
    JAGE_CHECK(a::read_head(bytes, out) && out.contains(4) && out.at(4).reverse);
    if (!out.contains(4)) return;
    const auto& parts = out.at(4).parts;
    JAGE_CHECK(parts.size() == 1 && parts[0].lods.size() == 2 && parts[0].lods[0].mesh.positions.empty() &&
               parts[0].lods[0].mesh.bounds_max.x == 10 && parts[0].lods[1].mesh.indices == blob.lods[1].mesh.indices);
    bytes.pop_back();
    JAGE_CHECK(!a::read_head(bytes, out));
}

JAGE_TEST(mesh_derive, the_tail_of_a_wide_texture_obeys_the_mip_limit_on_both_axes) {
    a::TextureBlob chain;
    chain.width = 64; chain.height = 16;
    for (unsigned i = 0; i < 7; ++i) {
        const auto w = 64u >> i, h = std::max(1u, 16u >> i);
        chain.mips.push_back({w, h, std::vector<std::uint8_t>(w * h * 4, static_cast<std::uint8_t>(i))});
    }
    a::TextureHead head;
    a::TextureBlob tail;
    auto bytes = a::texture_head(chain);
    JAGE_CHECK(a::read_texture_head(bytes, head, tail));
    JAGE_CHECK(head.width == 64 && head.height == 16 && head.sizes.size() == 7);
    JAGE_CHECK(tail.width == 16 && tail.height == 4 && tail.mips.size() == 5 && tail.mips.front().bytes == chain.mips[2].bytes);
    JAGE_CHECK(a::texture_head(tail).empty());
    const auto file = a::serialize_texture(chain);
    a::TextureBlob from;
    JAGE_CHECK(a::deserialize_texture(file, from));
    JAGE_CHECK(a::read_texture_head(a::texture_head(from), head, tail));
    JAGE_CHECK(head.offset(head.sizes.size()) == file.size() && head.offset(0) == 52 + 12 * chain.mips.size());
    if (!bytes.empty()) bytes.resize(11);
    JAGE_CHECK(!a::read_texture_head(bytes, head, tail));
}

namespace {
// `n` blades of grass on 0.8 x 0.8 m: each a bent strip of `rows` quads and a tip in a column of its own of a shared texture, darker at its foot
constexpr double kBladeWidth = 0.005, kColumns = 8;
a::MeshPrimitive lawn(int n, int rows, double length = 0.07, std::uint32_t seed = 5) {
    a::MeshPrimitive m;
    m.name = "lawn";
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<double>(seed >> 8) / 16777216.0; };
    for (int i = 0; i < n; ++i) {
        const double x = next() * 0.8, z = next() * 0.8, turn = next() * 6.2831853, tall = length * (0.5 + next()), lean = tall * next() * 0.6, bow = tall * (next() - 0.3) * 0.3, side = std::cos(turn), deep = std::sin(turn);
        const float tint = static_cast<float>(0.8 + 0.2 * next());
        const double column = i % static_cast<int>(kColumns);
        const auto b = static_cast<std::uint32_t>(m.positions.size());
        const auto put = [&](double up, double across) {
            const double out = lean * up + bow * up * up;
            m.positions.push_back(a::Vec3{static_cast<float>(x - deep * out + side * across), static_cast<float>(tall * up), static_cast<float>(z + side * out + deep * across)});
            m.normals.push_back(a::Vec3{static_cast<float>(-deep), 0, static_cast<float>(side)});
            m.uv0.push_back(a::Vec2{static_cast<float>((column + 0.5 + across / kBladeWidth * 0.8) / kColumns), static_cast<float>(up)});
            const float light = static_cast<float>(0.4 + 0.6 * up);
            m.colors.push_back(a::Vec4{tint, tint, tint, light});
        };
        for (int row = 0; row <= rows; ++row) { const double up = row / (rows + 1.0), half = kBladeWidth * 0.5 * (1.0 - 0.4 * up); put(up, -half); put(up, half); }
        put(1.0, 0.0);
        for (std::uint32_t row = 0; row < static_cast<std::uint32_t>(rows); ++row) { const std::uint32_t q = b + row * 2; m.indices.insert(m.indices.end(), {q, q + 1, q + 3, q, q + 3, q + 2}); }
        const std::uint32_t q = b + static_cast<std::uint32_t>(rows) * 2;
        m.indices.insert(m.indices.end(), {q, q + 1, q + 2});
    }
    set_bounds(m);
    return m;
}
// The furthest a corner, an edge's middle or a centre of either surface lies from the other
double furthest(const a::MeshPrimitive& one, const a::MeshPrimitive& two) {
    double worst = 0;
    for (const bool forth : {true, false}) {
        const a::MeshPrimitive &from = forth ? one : two, &to = forth ? two : one;
        const auto corner = [](const a::MeshPrimitive& m, std::size_t t, std::size_t k) -> const a::Vec3& { return m.positions[m.indices[t + k]]; };
        const auto apart = [](const a::Vec3& p, const a::Vec3& q) { return static_cast<double>(std::hypot(p.x - q.x, p.y - q.y, p.z - q.z)); };
        for (std::size_t t = 0; t + 2 < from.indices.size(); t += 3) for (const auto& w : {std::array{1.f, 0.f, 0.f}, std::array{0.f, 1.f, 0.f}, std::array{0.f, 0.f, 1.f}, std::array{.5f, .5f, 0.f}, std::array{0.f, .5f, .5f}, std::array{.5f, 0.f, .5f}, std::array{1.f / 3, 1.f / 3, 1.f / 3}}) {
            const a::Vec3 &p = corner(from, t, 0), &q = corner(from, t, 1), &r = corner(from, t, 2), at{p.x * w[0] + q.x * w[1] + r.x * w[2], p.y * w[0] + q.y * w[1] + r.y * w[2], p.z * w[0] + q.z * w[1] + r.z * w[2]};
            double best = 1e30;
            for (std::size_t o = 0; o + 2 < to.indices.size() && best > worst; o += 3) {
                const a::Vec3 &c0 = corner(to, o, 0), &c1 = corner(to, o, 1), &c2 = corner(to, o, 2);
                if (apart(at, c0) - std::max(apart(c0, c1), apart(c0, c2)) < best) best = std::min(best, static_cast<double>(triangle_distance(at, c0, c1, c2)));
            }
            worst = std::max(worst, best);
        }
    }
    return worst;
}
void join(a::MeshPrimitive& m, const a::MeshPrimitive& other) {
    const auto b = static_cast<std::uint32_t>(m.positions.size());
    m.positions.insert(m.positions.end(), other.positions.begin(), other.positions.end());
    m.normals.insert(m.normals.end(), other.normals.begin(), other.normals.end());
    m.uv0.insert(m.uv0.end(), other.uv0.begin(), other.uv0.end());
    m.colors.insert(m.colors.end(), other.colors.begin(), other.colors.end());
    for (const std::uint32_t i : other.indices) m.indices.push_back(b + i);
    set_bounds(m);
}
// Each triangle a second time, turned round: on the same vertices, or on its own ones with the normal and the tangent's hand turned
a::MeshPrimitive with_back(a::MeshPrimitive m, float normal) {
    const std::vector<std::uint32_t> front = m.indices;
    const auto n = static_cast<std::uint32_t>(m.positions.size());
    if (normal < 0) {
        const a::MeshPrimitive back = m;
        join(m, back);
        m.indices = front;
        for (std::size_t v = n; v < m.normals.size(); ++v) m.normals[v] = {-m.normals[v].x, -m.normals[v].y, -m.normals[v].z};
    }
    for (std::size_t t = 0; t < front.size(); t += 3) { const std::uint32_t b = normal < 0 ? n : 0; m.indices.insert(m.indices.end(), {b + front[t], b + front[t + 2], b + front[t + 1]}); }
    return m;
}
// The triangles of a mesh without one turned round on the same three places
std::size_t without_back(const a::MeshPrimitive& m) {
    using Corner = std::array<float, 3>;
    std::map<std::array<Corner, 3>, int> sides;
    for (std::size_t t = 0; t < m.indices.size(); t += 3) {
        std::array<Corner, 3> c;
        for (std::size_t k = 0; k < 3; ++k) { const a::Vec3& p = m.positions[m.indices[t + k]]; c[k] = {p.x, p.y, p.z}; }
        std::rotate(c.begin(), std::min_element(c.begin(), c.end()), c.end());
        const bool turned = c[2] < c[1];
        if (turned) std::swap(c[1], c[2]);
        sides[c] += turned ? -1 : 1;
    }
    std::size_t alone = 0;
    for (const auto& [c, n] : sides) alone += static_cast<std::size_t>(std::abs(n));
    return alone;
}
// A closed ball among the blades, of `n` rings
a::MeshPrimitive stone(double radius, std::uint32_t n) {
    a::MeshPrimitive m;
    for (std::uint32_t i = 0; i <= n; ++i) for (std::uint32_t k = 0; k <= n * 2; ++k) {
        const double up = 3.14159265 * i / n, turn = 3.14159265 * (k % (n * 2)) / n;
        const a::Vec3 d{static_cast<float>(std::sin(up) * std::cos(turn)), static_cast<float>(std::cos(up)), static_cast<float>(std::sin(up) * std::sin(turn))};
        const auto r = static_cast<float>(radius);
        m.positions.push_back(a::Vec3{0.4f + d.x * r, d.y * r, 0.4f + d.z * r});
        m.normals.push_back(d);
        m.uv0.push_back(a::Vec2{static_cast<float>(k) / static_cast<float>(n * 2), static_cast<float>(i) / static_cast<float>(n)});
        m.colors.push_back(a::Vec4{1, 1, 1, 1});
        const std::uint32_t q = i * (n * 2 + 1) + k, below = q + n * 2 + 1;
        if (i < n && k < n * 2) {
            if (i > 0) m.indices.insert(m.indices.end(), {q, q + 1, below});
            if (i + 1 < n) m.indices.insert(m.indices.end(), {q + 1, below + 1, below});
        }
    }
    set_bounds(m);
    return m;
}
}  // namespace

// Turf lost a quarter of its blades at the first level and was off by the length of a blade while its error said the width of one.
JAGE_TEST(mesh_derive, a_lawn_keeps_every_blade_in_its_first_level_and_says_how_far_it_is_off) {
    a::MeshPrimitive uneven = lawn(400, 1, 0.03), stony = lawn(500, 1);
    join(uneven, lawn(60, 3, 0.25, 6));
    join(stony, stone(0.05, 8));
    const struct { const char* name; a::MeshPrimitive full; std::size_t pieces; } kinds[] = {{"one row", lawn(500, 1), 500}, {"two rows", lawn(500, 2), 500}, {"three rows", lawn(500, 3), 500}, {"short and long blades", uneven, 460}, {"blades and a stone", stony, 501}};
    for (const auto& [name, full, pieces] : kinds) {
        const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
        const double area = surface_area(full);
        JAGE_CHECK(chain.lods.size() >= 4 && pieces_in(full) == pieces);
        for (std::size_t i = 1; i < chain.lods.size(); ++i) {
            const a::LodLevel& l = chain.lods[i];
            const double kept = surface_area(l.mesh) / area, off = furthest(full, l.mesh), error = static_cast<double>(l.error);
            const std::size_t left = pieces_in(l.mesh);
            std::printf("    %s, level %zu: %zu of %zu triangles in %zu pieces, %.3f of the area, error %.4f, off by %.4f at most\n", name, i, l.mesh.indices.size() / 3, full.indices.size() / 3, left, kept, error, off);
            JAGE_CHECK(valid_mesh(l.mesh) && std::fabs(kept - 1.0) < 0.03 && l.mesh.indices.size() * 20 <= full.indices.size() * 11);
            if (i == 1) JAGE_CHECK(left == pieces);
            if (left == pieces) JAGE_CHECK(off <= error * 3);
        }
    }
}

// A second level of narrow blades of one triangle each cost a meadow more than its triangles saved: a blade is paid for by its edges.
JAGE_TEST(mesh_derive, blades_narrower_than_a_pixel_become_fewer_and_wider) {
    // the mean light of the paint over the surface, by area
    const auto light = [](const a::MeshPrimitive& m) {
        double sum = 0, area = 0;
        for (std::size_t t = 0; t < m.indices.size(); t += 3) {
            const std::uint32_t v[3] = {m.indices[t], m.indices[t + 1], m.indices[t + 2]};
            const a::Vec3 &p = m.positions[v[0]], &q = m.positions[v[1]], &r = m.positions[v[2]];
            const float x = (q.y - p.y) * (r.z - p.z) - (q.z - p.z) * (r.y - p.y), y = (q.z - p.z) * (r.x - p.x) - (q.x - p.x) * (r.z - p.z), z = (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
            const double w = static_cast<double>(std::sqrt(x * x + y * y + z * z));
            for (const std::uint32_t k : v) sum += w * static_cast<double>(m.colors[k].x * m.colors[k].w) / 3;
            area += w;
        }
        return sum / area;
    };
    for (const int rows : {1, 2, 3}) {
        const a::MeshPrimitive full = lawn(500, rows);
        const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
        JAGE_CHECK(chain.lods.size() >= 4);
        for (std::size_t i = 1; i < chain.lods.size(); ++i) {
            const a::LodLevel& l = chain.lods[i];
            const std::size_t left = pieces_in(l.mesh), triangles = l.mesh.indices.size() / 3;
            // a blade is 0.8 of its foot's width in the mean, and a pixel is the level's error
            const double across = kBladeWidth * 0.8 / static_cast<double>(l.error), area = surface_area(l.mesh) / surface_area(full), shine = light(l.mesh) / light(full);
            std::printf("    %d rows, level %zu: %zu triangles in %zu pieces, a blade of the full level %.2f pixels wide, %.3f of the area, %.3f of the light\n", rows, i, triangles, left, across, area, shine);
            JAGE_CHECK(std::fabs(area - 1) < 0.03);
            if (i == 1) JAGE_CHECK(left == 500);
            if (across < 0.65) JAGE_CHECK(left * 2 <= triangles && std::fabs(shine - 1) < 0.03);
            // one triangle has more of its area at the foot, which is dark here: 0.60 of the light where a blade of three rows has 0.647
            else JAGE_CHECK(std::fabs(shine - 1) < 0.08);
        }
    }
}

// A few bent stems among the leaves were off by 13 times the error, for a triangle spanned the bend with every corner in its place.
JAGE_TEST(mesh_derive, bent_stems_among_leaves_say_how_far_they_are_off) {
    for (const double bend : {1.0, 4.0}) {
        a::MeshPrimitive full = lawn(500, 3), stems;
        add_stems(stems, 40, 0.2, 0.004, 11, bend);
        stems.colors.assign(stems.positions.size(), a::Vec4{1, 1, 1, 1});
        join(full, stems);
        const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
        const double bow = bow_of(0.2, bend);
        JAGE_CHECK(chain.lods.size() >= 4);
        for (std::size_t i = 1; i < chain.lods.size(); ++i) {
            const a::LodLevel& l = chain.lods[i];
            const double off = furthest(full, l.mesh), error = static_cast<double>(l.error), kept = surface_area(l.mesh) / surface_area(full);
            const std::size_t left = pieces_in(l.mesh);
            std::printf("    bow %.4f, level %zu: %zu of %zu triangles in %zu pieces, %.3f of the area, error %.4f, off by %.4f at most\n", bow, i, l.mesh.indices.size() / 3, full.indices.size() / 3, left, kept, error, off);
            JAGE_CHECK(valid_mesh(l.mesh));
            if (i == 1) JAGE_CHECK(left == 540 && off < bow * 0.5);
            if (left == 540) JAGE_CHECK(off <= error * 3);
        }
    }
}

namespace {
// Two normals can give one corner two vertex numbers. Count the blades by position.
std::size_t blades_in(a::MeshPrimitive m) {
    std::map<std::array<float, 3>, std::uint32_t> first;
    for (std::uint32_t& v : m.indices) {
        const a::Vec3& p = m.positions[v];
        v = first.try_emplace({p.x, p.y, p.z}, v).first->second;
    }
    return pieces_in(m);
}
}  // namespace

// Blades with a back lost half their area in the first level.
JAGE_TEST(mesh_derive, a_lawn_whose_blades_have_a_back_keeps_both_sides_and_its_area) {
    a::MeshPrimitive mixed = with_back(lawn(500, 2), 1);  // front and back in turn, and every second blade begins with its back
    const std::vector<std::uint32_t> pairs = mixed.indices;
    for (std::size_t t = 0, half = pairs.size() / 2; t < half; t += 3) for (std::size_t k = 0; k < 3; ++k) {
        const std::size_t first = t / 15 % 2 == 0 ? 0 : half;
        mixed.indices[t * 2 + k] = pairs[first + t + k];
        mixed.indices[t * 2 + 3 + k] = pairs[half - first + t + k];
    }
    const struct { const char* name; a::MeshPrimitive full; } kinds[] = {{"one set of vertices", with_back(lawn(500, 2), 1)}, {"a normal for each side", with_back(lawn(500, 2), -1)}, {"sides in turn", mixed}};
    for (const auto& [name, full] : kinds) {
        const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
        JAGE_CHECK(chain.lods.size() >= 4 && blades_in(full) == 500 && without_back(full) == 0);
        for (std::size_t i = 1; i < chain.lods.size(); ++i) {
            const a::LodLevel& l = chain.lods[i];
            const double kept = surface_area(l.mesh) / surface_area(full), off = furthest(full, l.mesh), error = static_cast<double>(l.error);
            const std::size_t left = blades_in(l.mesh), alone = without_back(l.mesh);
            std::size_t against = 0;  // corners whose normal looks away from the side their triangle shows
            for (std::size_t t = 0; t < l.mesh.indices.size(); t += 3) {
                const a::Vec3 &p = l.mesh.positions[l.mesh.indices[t]], &q = l.mesh.positions[l.mesh.indices[t + 1]], &r = l.mesh.positions[l.mesh.indices[t + 2]];
                const float x = (q.y - p.y) * (r.z - p.z) - (q.z - p.z) * (r.y - p.y), z = (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
                for (std::size_t k = 0; k < 3; ++k) { const a::Vec3& n = l.mesh.normals[l.mesh.indices[t + k]]; against += n.x * x + n.z * z < 0 ? 1 : 0; }
            }
            std::printf("    %s, level %zu: %zu of %zu triangles in %zu pieces, %zu without a back, %zu corners against their side, %.3f of the area, error %.4f, off by %.4f at most\n", name, i, l.mesh.indices.size() / 3, full.indices.size() / 3, left, alone, against, kept, error, off);
            JAGE_CHECK(valid_mesh(l.mesh) && alone == 0 && std::fabs(kept - 1.0) < 0.03 && l.mesh.indices.size() * 20 <= full.indices.size() * 11);
            if (i == 1) JAGE_CHECK(left == 500);
            if (left == 500) JAGE_CHECK(off <= error * 3);
            if (name == kinds[1].name) JAGE_CHECK(against * 50 < l.mesh.indices.size());
        }
    }
    // a back with a paint of its own is no copy of its front: both paints stay in every level
    a::MeshPrimitive red = with_back(lawn(500, 2), -1);
    for (std::size_t v = red.colors.size() / 2; v < red.colors.size(); ++v) red.colors[v].x = 4;
    const a::MeshBlob chain = a::build_lod_chain(red, a::MeshTarget{});
    JAGE_CHECK(chain.lods.size() > 1);
    for (const a::LodLevel& l : chain.lods) {
        const auto backs = std::count_if(l.mesh.colors.begin(), l.mesh.colors.end(), [](const a::Vec4& c) { return c.x > 2; });
        JAGE_CHECK(valid_mesh(l.mesh) && backs > 0 && static_cast<std::size_t>(backs) < l.mesh.colors.size());
    }
    // A separate texture on the back has to survive even where every colour agrees.
    a::MeshPrimitive atlas = with_back(lawn(500, 2), -1);
    for (std::size_t v = atlas.uv0.size() / 2; v < atlas.uv0.size(); ++v) atlas.uv0[v].x += 2;
    const a::MeshBlob mapped = a::build_lod_chain(atlas, a::MeshTarget{});
    JAGE_CHECK(mapped.lods.size() > 1);
    for (const a::LodLevel& l : mapped.lods) {
        const auto backs = std::count_if(l.mesh.uv0.begin(), l.mesh.uv0.end(), [](const a::Vec2& uv) { return uv.x > 1.5f; });
        JAGE_CHECK(valid_mesh(l.mesh) && backs > 0 && static_cast<std::size_t>(backs) < l.mesh.uv0.size());
    }
}

// Too few blades for a lawn, with a back or without one, go through the collapse of edges: what they say holds too.
JAGE_TEST(mesh_derive, a_few_blades_and_blades_with_two_sides_say_how_far_they_are_off) {
    for (const a::MeshPrimitive& full : {lawn(20, 2), with_back(lawn(20, 2), 1)}) {
        const a::MeshBlob chain = a::build_lod_chain(full, a::MeshTarget{});
        JAGE_CHECK(chain.lods.size() > 1);
        for (std::size_t i = 1; i < chain.lods.size(); ++i) {
            const a::LodLevel& l = chain.lods[i];
            const double off = furthest(full, l.mesh), error = static_cast<double>(l.error);
            std::printf("    level %zu: %zu of %zu triangles in %zu pieces, %.3f of the area, error %.4f, off by %.4f at most\n", i, l.mesh.indices.size() / 3, full.indices.size() / 3, pieces_in(l.mesh), surface_area(l.mesh) / surface_area(full), error, off);
            JAGE_CHECK(valid_mesh(l.mesh) && off <= error * 3);
        }
    }
}

JAGE_TEST(mesh_derive, each_level_bounds_its_own_vertices_even_when_a_blade_grows_past_the_input) {
    const auto full = lawn(500, 2);
    a::MeshBlob chain;
    JAGE_CHECK(a::deserialize_mesh_blob(a::serialize_mesh_blob(a::build_lod_chain(full, {})), chain));
    std::size_t outside = 0;
    for (const auto& level : chain.lods) {
        const auto& mesh = level.mesh;
        auto measured = mesh;
        set_bounds(measured);
        const auto same = [](const a::Vec3& x, const a::Vec3& y) { return x.x == y.x && x.y == y.y && x.z == y.z; };
        JAGE_CHECK(same(mesh.bounds_min, measured.bounds_min) && same(mesh.bounds_max, measured.bounds_max));
        const auto& lo = full.bounds_min;
        const auto& hi = full.bounds_max;
        for (const auto& v : mesh.positions)
            if (v.x < lo.x || v.y < lo.y || v.z < lo.z || v.x > hi.x || v.y > hi.y || v.z > hi.z) ++outside;
    }
    std::printf("    %zu levels, %zu vertices beyond the original box\n", chain.lods.size(), outside);
    JAGE_CHECK(outside > 0);
}
