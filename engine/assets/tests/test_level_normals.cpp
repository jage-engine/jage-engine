#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kOff = 30.0;  // degrees a corner's normal may stand off its triangle's

struct D3 { double x, y, z; };
D3 of(const a::Vec3& v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
a::Vec3 vec(double x, double y, double z) { return a::Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}; }
D3 face_normal(const a::MeshPrimitive& m, std::size_t t) {
    const D3 p = of(m.positions[m.indices[t]]), q = of(m.positions[m.indices[t + 1]]), r = of(m.positions[m.indices[t + 2]]);
    const D3 u{q.x - p.x, q.y - p.y, q.z - p.z}, v{r.x - p.x, r.y - p.y, r.z - p.z};
    return {u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
}
// The angle between two directions in degrees, -1 when one has no length.
double degrees_between(const D3& n, const D3& f) {
    const double l = std::sqrt((n.x * n.x + n.y * n.y + n.z * n.z) * (f.x * f.x + f.y * f.y + f.z * f.z));
    if (!(l > 0)) return -1;
    return std::acos(std::clamp((n.x * f.x + n.y * f.y + n.z * f.z) / l, -1.0, 1.0)) * 180.0 / kPi;
}
using PlaceAndNormal = std::array<float, 6>;
PlaceAndNormal place_and_normal(const a::MeshPrimitive& m, std::uint32_t v) { return {m.positions[v].x, m.positions[v].y, m.positions[v].z, m.normals[v].x, m.normals[v].y, m.normals[v].z}; }

struct Corners { std::size_t wrong = 0; double worst = 0; };
// The corners whose normal stands more than kOff off their triangle's, unless the full mesh shows that normal at that place as far off a triangle of its own.
Corners wrong_corners(const a::MeshPrimitive& full, const a::MeshPrimitive& level) {
    std::map<PlaceAndNormal, double> there;
    for (std::size_t t = 0; t + 2 < full.indices.size(); t += 3) {
        const D3 f = face_normal(full, t);
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = full.indices[t + k];
            double& off = there[place_and_normal(full, v)];
            off = std::max(off, degrees_between(of(full.normals[v]), f));
        }
    }
    Corners c;
    for (std::size_t t = 0; t + 2 < level.indices.size(); t += 3) {
        const D3 f = face_normal(level, t);
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = level.indices[t + k];
            const double off = degrees_between(of(level.normals[v]), f);
            if (off <= kOff) continue;
            const auto at = there.find(place_and_normal(level, v));
            if (at != there.end() && at->second + 5.0 >= off) continue;
            ++c.wrong;
            c.worst = std::max(c.worst, off);
        }
    }
    return c;
}

void close(a::MeshPrimitive& m) {
    m.bounds_min = m.bounds_max = m.positions[0];
    for (const a::Vec3& p : m.positions) {
        m.bounds_min = {std::min(m.bounds_min.x, p.x), std::min(m.bounds_min.y, p.y), std::min(m.bounds_min.z, p.z)};
        m.bounds_max = {std::max(m.bounds_max.x, p.x), std::max(m.bounds_max.y, p.y), std::max(m.bounds_max.z, p.z)};
    }
    // every triangle faces the way its corners' normals point
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const D3 f = face_normal(m, t);
        double d = 0;
        for (std::size_t k = 0; k < 3; ++k) { const D3 n = of(m.normals[m.indices[t + k]]); d += f.x * n.x + f.y * n.y + f.z * n.z; }
        if (d < 0) std::swap(m.indices[t + 1], m.indices[t + 2]);
    }
}

// A board of 150 x 2000 x 44 mm with bevels of 3 mm: each place of the ring stands twice, for the end face and for the sides, whose normal leans 4.2 degrees over the bevel.
a::MeshPrimitive board() {
    a::MeshPrimitive m;
    m.name = "board";
    const double w = 0.075, h = 2.0, t = 0.022, e = 0.003, c = std::cos(4.2 * kPi / 180.0), s = std::sin(4.2 * kPi / 180.0);
    const double ring[8][4] = {{w, -t + e, c, -s}, {w, t - e, c, s}, {w - e, t, s, c}, {-w + e, t, -s, c}, {-w, t - e, -c, s}, {-w, -t + e, -c, -s}, {-w + e, -t, -s, -c}, {w - e, -t, s, -c}};
    for (const auto& r : ring) for (int end = 0; end < 2; ++end) {
        const double y = end == 0 ? 0.0 : h;
        m.positions.push_back(vec(r[0], y, r[1])); m.normals.push_back(vec(0, end == 0 ? -1 : 1, 0));
        m.positions.push_back(vec(r[0], y, r[1])); m.normals.push_back(vec(r[2], 0, r[3]));
    }
    for (std::uint32_t k = 0; k < 8; ++k) { const std::uint32_t p = 4 * k, q = 4 * ((k + 1) % 8); m.indices.insert(m.indices.end(), {p + 1, p + 3, q + 3, p + 1, q + 3, q + 1}); }
    for (std::uint32_t k = 1; k < 7; ++k) m.indices.insert(m.indices.end(), {0, 4 * k, 4 * k + 4, 2, 4 * k + 6, 4 * k + 2});
    close(m);
    return m;
}

// The same part under a scale of -1 along x: places and normals mirrored, the triangles turned.
a::MeshPrimitive mirrored(a::MeshPrimitive m) {
    for (a::Vec3& p : m.positions) p.x = -p.x;
    for (a::Vec3& n : m.normals) n.x = -n.x;
    for (a::Vec4& t : m.tangents) { t.x = -t.x; t.w = -t.w; }
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) std::swap(m.indices[t + 1], m.indices[t + 2]);
    close(m);
    return m;
}

// A roof of six flat panels folded at 20 degrees up and down, each with vertices and normals of its own and texture coordinates laid on from above, so both sides of a fold hold the same ones.
a::MeshPrimitive roof() {
    a::MeshPrimitive m;
    m.name = "roof";
    const int cells = 8;
    const double wide = 2.0, deep = 8.0, pitch = 20.0 * kPi / 180.0;
    for (int panel = 0; panel < 6; ++panel) {
        const double up = panel % 2 == 0 ? 1.0 : -1.0, x0 = panel * wide * std::cos(pitch), y0 = panel % 2 == 0 ? 0.0 : wide * std::sin(pitch);
        const std::uint32_t first = static_cast<std::uint32_t>(m.positions.size());
        for (int j = 0; j <= cells; ++j) for (int i = 0; i <= cells; ++i) {
            const double along = wide * i / cells, x = x0 + along * std::cos(pitch), y = y0 + up * along * std::sin(pitch), z = deep * j / cells;
            m.positions.push_back(vec(x, y, z));
            m.normals.push_back(vec(-up * std::sin(pitch), std::cos(pitch), 0));
            m.uv0.push_back(a::Vec2{static_cast<float>(x * 0.5), static_cast<float>(z * 0.5)});
        }
        for (int j = 0; j < cells; ++j) for (int i = 0; i < cells; ++i) {
            const std::uint32_t v = first + static_cast<std::uint32_t>(j * (cells + 1) + i), n = static_cast<std::uint32_t>(cells + 1);
            m.indices.insert(m.indices.end(), {v, v + n, v + 1, v + 1, v + n, v + n + 1});
        }
    }
    close(m);
    return m;
}

// A box of 1 x 1.2 x 1.5 m, every side 32 x 32 quads with vertices of its own, its normal and texture coordinates per side.
a::MeshPrimitive box() {
    a::MeshPrimitive m;
    m.name = "box";
    const int cells = 32;
    const double half[3] = {0.5, 0.6, 0.75};
    for (int axis = 0; axis < 3; ++axis) for (int side = -1; side <= 1; side += 2) {
        const int u = (axis + 1) % 3, v = (axis + 2) % 3;
        const std::uint32_t first = static_cast<std::uint32_t>(m.positions.size());
        for (int j = 0; j <= cells; ++j) for (int i = 0; i <= cells; ++i) {
            double p[3] = {0, 0, 0}, n[3] = {0, 0, 0};
            p[axis] = side * half[axis]; p[u] = half[u] * (2.0 * i / cells - 1.0); p[v] = half[v] * (2.0 * j / cells - 1.0);
            n[axis] = side;
            m.positions.push_back(vec(p[0], p[1], p[2]));
            m.normals.push_back(vec(n[0], n[1], n[2]));
            m.uv0.push_back(a::Vec2{static_cast<float>(i) / cells, static_cast<float>(j) / cells});
        }
        for (int j = 0; j < cells; ++j) for (int i = 0; i < cells; ++i) {
            const std::uint32_t c = first + static_cast<std::uint32_t>(j * (cells + 1) + i), n = static_cast<std::uint32_t>(cells + 1);
            m.indices.insert(m.indices.end(), {c, c + 1, c + n, c + 1, c + n + 1, c + n});
        }
    }
    close(m);
    return m;
}

// A tube of `around` sides and `rings` rings along y with smooth normals and a column that stands twice for the wrap of its texture coordinates;
// flat lids with vertices of their own, or round ends of a capsule with two joints.
a::MeshPrimitive tube(int around, int rings, bool capsule) {
    a::MeshPrimitive m;
    m.name = capsule ? "capsule" : "cylinder";
    const double radius = 0.4, length = 1.2;
    const int caps = capsule ? around / 4 : 0, rows = rings + 2 * caps;
    for (int j = 0; j <= rows; ++j) for (int i = 0; i <= around; ++i) {
        const double turn = 2.0 * kPi * i / around;
        double y = 0, out = 1, rise = 0;
        if (j < caps) { const double lift = 0.5 * kPi * (caps - j) / caps; out = std::cos(lift); rise = -std::sin(lift); }
        else if (j > caps + rings) { const double lift = 0.5 * kPi * (j - caps - rings) / caps; out = std::cos(lift); rise = std::sin(lift); y = length; }
        else y = length * (j - caps) / rings;
        m.positions.push_back(vec(radius * out * std::cos(turn), y + radius * rise, radius * out * std::sin(turn)));
        m.normals.push_back(vec(out * std::cos(turn), rise, out * std::sin(turn)));
        m.uv0.push_back(a::Vec2{static_cast<float>(i) / static_cast<float>(around), static_cast<float>(j) / static_cast<float>(rows)});
        if (capsule) {
            const float upper = static_cast<float>(std::clamp(y / length, 0.0, 1.0));
            m.joints.insert(m.joints.end(), {0, 1, 0, 0});
            m.weights.insert(m.weights.end(), {1.0f - upper, upper, 0.0f, 0.0f});
        }
    }
    for (int j = 0; j < rows; ++j) for (int i = 0; i < around; ++i) {
        const std::uint32_t c = static_cast<std::uint32_t>(j * (around + 1) + i), n = static_cast<std::uint32_t>(around + 1);
        m.indices.insert(m.indices.end(), {c, c + n, c + 1, c + 1, c + n, c + n + 1});
    }
    for (int lid = 0; lid < 2 && !capsule; ++lid) {
        const std::uint32_t first = static_cast<std::uint32_t>(m.positions.size());
        for (int i = 0; i < around; ++i) {
            const double turn = 2.0 * kPi * i / around;
            m.positions.push_back(vec(radius * std::cos(turn), lid * length, radius * std::sin(turn)));
            m.normals.push_back(vec(0, lid == 0 ? -1 : 1, 0));
            m.uv0.push_back(a::Vec2{static_cast<float>(0.5 + 0.5 * std::cos(turn)), static_cast<float>(0.5 + 0.5 * std::sin(turn))});
        }
        for (std::uint32_t i = 1; i + 1 < static_cast<std::uint32_t>(around); ++i) m.indices.insert(m.indices.end(), {first, first + i, first + i + 1});
    }
    close(m);
    return m;
}

// A limb of six sides that grows thinner upwards, open at both ends, with smooth normals.
a::MeshPrimitive limb() {
    a::MeshPrimitive m;
    m.name = "limb";
    const int sides = 6, rings = 40;
    const double radius = 0.1, length = 2.0, taper = 0.4, lean = taper * radius / length, l = std::sqrt(1.0 + lean * lean);
    for (int j = 0; j <= rings; ++j) for (int i = 0; i <= sides; ++i) {
        const double turn = 2.0 * kPi * i / sides, up = static_cast<double>(j) / rings, r = radius * (1.0 - taper * up);
        m.positions.push_back(vec(r * std::cos(turn), up * length, r * std::sin(turn)));
        m.normals.push_back(vec(std::cos(turn) / l, lean / l, std::sin(turn) / l));
        m.uv0.push_back(a::Vec2{static_cast<float>(i) / static_cast<float>(sides), static_cast<float>(up)});
    }
    for (int j = 0; j < rings; ++j) for (int i = 0; i < sides; ++i) {
        const std::uint32_t c = static_cast<std::uint32_t>(j * (sides + 1) + i), n = static_cast<std::uint32_t>(sides + 1);
        m.indices.insert(m.indices.end(), {c, c + n, c + 1, c + 1, c + n, c + n + 1});
    }
    close(m);
    return m;
}

// The chain of the default target; prints a row per level and returns the wrong corners of all levels.
std::size_t wrong_in_levels(const a::MeshPrimitive& m, std::vector<std::size_t>* triangles = nullptr) {
    const a::MeshBlob blob = a::build_lod_chain(m, a::MeshTarget{});
    std::size_t wrong = 0;
    for (std::size_t l = 0; l < blob.lods.size(); ++l) {
        const a::MeshPrimitive& level = blob.lods[l].mesh;
        const Corners c = wrong_corners(m, level);
        std::printf("    %s level %zu: %zu triangles, %zu vertices, error %.4f, %zu corners over %.0f degrees off their triangle (worst %.1f)\n", m.name.c_str(), l, level.indices.size() / 3, level.positions.size(), static_cast<double>(blob.lods[l].error), c.wrong, kOff, c.worst);
        wrong += c.wrong;
        if (triangles != nullptr) triangles->push_back(level.indices.size() / 3);
    }
    return wrong;
}
// The most normals, more than a degree apart, that the vertices at one place hold.
std::size_t normals_at_one_place(const a::MeshPrimitive& m) {
    std::map<std::array<float, 3>, std::vector<D3>> held;
    std::size_t most = 0;
    for (std::size_t v = 0; v < m.positions.size(); ++v) {
        std::vector<D3>& here = held[{m.positions[v].x, m.positions[v].y, m.positions[v].z}];
        const D3 n = of(m.normals[v]);
        if (std::none_of(here.begin(), here.end(), [&n](const D3& o) { return degrees_between(o, n) < 1.0; })) here.push_back(n);
        most = std::max(most, here.size());
    }
    return most;
}
// Whether every tangent has length 1 and stands across its normal, within a tenth of a degree.
bool tangents_stand_across(const a::MeshPrimitive& m) {
    double lean = 0, length = 0;
    for (std::size_t v = 0; v < m.normals.size(); ++v) {
        const D3 along{static_cast<double>(m.tangents[v].x), static_cast<double>(m.tangents[v].y), static_cast<double>(m.tangents[v].z)};
        lean = std::max(lean, std::fabs(degrees_between(of(m.normals[v]), along) - 90.0));
        length = std::max(length, std::fabs(std::sqrt(along.x * along.x + along.y * along.y + along.z * along.z) - 1.0));
    }
    std::printf("    a tangent leans %.3f degrees, its length is %.5f off\n", lean, length);
    return m.tangents.size() == m.normals.size() && lean < 0.1 && length < 1e-4;
}
// The triangles of a convex body that face its middle, those without an area left out.
std::size_t turned_over(const a::MeshPrimitive& m) {
    const D3 lo = of(m.bounds_min), hi = of(m.bounds_max), middle{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    std::size_t n = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const D3 f = face_normal(m, t), p = of(m.positions[m.indices[t]]);
        if (f.x * f.x + f.y * f.y + f.z * f.z > 1e-18 && f.x * (p.x - middle.x) + f.y * (p.y - middle.y) + f.z * (p.z - middle.z) < 0) ++n;
    }
    return n;
}
// Every two triangles that follow each other in the list with four vertices of their own, a texture island each; `flat` gives them one normal, the way they face.
a::MeshPrimitive islands(const a::MeshPrimitive& s, bool flat) {
    a::MeshPrimitive m;
    m.name = s.name + (flat ? " of flat sides" : " of texture islands");
    for (std::size_t t = 0; t + 5 < s.indices.size(); t += 6) {
        const D3 f = face_normal(s, t), g = face_normal(s, t + 3), n{f.x + g.x, f.y + g.y, f.z + g.z};
        const double l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        const std::uint32_t c = s.indices[t], up = s.indices[t + 1], along = s.indices[t + 2], first = static_cast<std::uint32_t>(m.positions.size());
        for (const std::uint32_t v : {c, along, up, s.indices[t + 5]}) {
            const std::size_t k = m.positions.size() - first;
            m.positions.push_back(s.positions[v]);
            m.normals.push_back(flat ? vec(n.x / l, n.y / l, n.z / l) : s.normals[v]);
            m.uv0.push_back(a::Vec2{k % 2 == 0 ? 0.0f : 1.0f, k < 2 ? 0.0f : 1.0f});
            const D3 o = of(m.normals.back());  // across the axis and the normal
            const double r = std::sqrt(o.x * o.x + o.z * o.z);
            m.tangents.push_back(r > 0 ? a::Vec4{static_cast<float>(-o.z / r), 0, static_cast<float>(o.x / r), 1} : a::Vec4{1, 0, 0, 1});
        }
        m.indices.insert(m.indices.end(), {first, first + 2, first + 1, first + 1, first + 2, first + 3});
    }
    close(m);
    return m;
}
}  // namespace

// Bug: a corner that moved onto a neighbour took the first vertex standing there, so the side of a bevelled board showed the end face's normal or the front's and shaded dark.
JAGE_TEST(simplify, a_bevelled_board_keeps_each_side_its_own_normal_in_every_level) {
    std::vector<std::size_t> triangles, mirrored_triangles;
    JAGE_CHECK(wrong_in_levels(board(), &triangles) == 0);
    JAGE_CHECK(triangles == (std::vector<std::size_t>{28, 14, 6}));
    // the same part under a scale of -1 gets the same levels
    JAGE_CHECK(wrong_in_levels(mirrored(board()), &mirrored_triangles) == 0 && mirrored_triangles == triangles);
}

// Bug: on a folded roof the panel behind a fold took the normal of the panel before it, which holds the same texture coordinates there.
JAGE_TEST(simplify, flat_panels_with_normals_of_their_own_stay_flat_in_every_level) {
    std::vector<std::size_t> triangles;
    JAGE_CHECK(wrong_in_levels(roof(), &triangles) == 0);
    JAGE_CHECK(triangles.size() == 4 && triangles.back() * 3 < triangles.front());
}

// Bug: a triangle could fall into a line, which passed for no turn, and leave it on the other side, or stand on its edge across the round side.
JAGE_TEST(simplify, no_triangle_of_a_box_or_a_cylinder_turns_over_or_stands_on_its_edge) {
    for (const a::MeshPrimitive& m : {box(), tube(64, 16, false), tube(96, 24, false)}) {
        JAGE_CHECK(wrong_in_levels(m) == 0);
        const a::MeshBlob blob = a::build_lod_chain(m, a::MeshTarget{});
        JAGE_CHECK(blob.lods.size() == 4 && blob.lods.back().mesh.indices.size() * 3 < m.indices.size());
        for (const a::LodLevel& l : blob.lods) {
            JAGE_CHECK(turned_over(l.mesh) == 0);
            JAGE_CHECK(normals_at_one_place(l.mesh) <= 3);
        }
    }
}

// Bug: a flat shaded triangle that turned kept the normal of the side it had left, or took a neighbour's.
JAGE_TEST(simplify, a_flat_shaded_body_shows_one_normal_on_each_triangle_its_own) {
    const a::MeshPrimitive m = islands(tube(48, 12, true), true);
    JAGE_CHECK(wrong_in_levels(m) == 0);
    const a::MeshBlob blob = a::build_lod_chain(m, a::MeshTarget{});
    JAGE_CHECK(blob.lods.size() == 4);
    for (const a::LodLevel& l : blob.lods) {
        double apart = 0;
        for (std::size_t t = 0; t + 2 < l.mesh.indices.size(); t += 3) for (std::size_t k = 0; k < 3; ++k) apart = std::max(apart, degrees_between(of(l.mesh.normals[l.mesh.indices[t + k]]), of(l.mesh.normals[l.mesh.indices[t + (k + 1) % 3]])));
        std::printf("    %.2f degrees between the corners of one triangle at most\n", apart);
        JAGE_CHECK(apart < 1.0);
        JAGE_CHECK(tangents_stand_across(l.mesh));
    }
}

// Every quad of a round limb is a texture island: a corner behind a seam takes the normal and no foreign texture coordinates, so the limb stays round.
JAGE_TEST(simplify, a_round_limb_of_texture_islands_gets_no_hard_edge) {
    const a::MeshPrimitive m = islands(limb(), false);
    (void)wrong_in_levels(m);
    const a::MeshBlob blob = a::build_lod_chain(m, a::MeshTarget{});
    JAGE_CHECK(blob.lods.size() == 4 && blob.lods[2].error < 0.05f);  // of two vertices at a seam the cheaper one stays
    for (std::size_t l = 0; l < blob.lods.size(); ++l) {
        const std::size_t normals = normals_at_one_place(blob.lods[l].mesh);
        std::printf("    level %zu: %zu normals at one place\n", l, normals);
        JAGE_CHECK(normals <= (l < 3 ? 1u : 2u));  // the last level is wider than the limb
        JAGE_CHECK(tangents_stand_across(blob.lods[l].mesh));
    }
}

JAGE_TEST(simplify, the_vertices_at_one_place_of_a_skinned_body_move_with_one_skin) {
    const a::MeshBlob capsules = a::build_lod_chain(tube(48, 12, true), a::MeshTarget{});
    JAGE_CHECK(capsules.lods.size() == 4);
    for (const a::LodLevel& l : capsules.lods) {
        std::map<std::array<float, 3>, std::array<float, 2>> skin;
        for (std::size_t v = 0; v < l.mesh.positions.size(); ++v) {
            const a::Vec3& p = l.mesh.positions[v];
            const std::array<float, 2> w = {l.mesh.weights[v * 4], l.mesh.weights[v * 4 + 1]};
            const auto at = skin.emplace(std::array<float, 3>{p.x, p.y, p.z}, w).first;
            JAGE_CHECK(at->second == w);
        }
    }
}
