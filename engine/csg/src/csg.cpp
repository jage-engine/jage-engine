#include "jage/csg/csg.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <tuple>

#include "boundary.hpp"
#include "faces.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"

namespace jage::csg {
namespace detail {

struct SolidAccess {
    static Solid make(std::shared_ptr<Handle> h, std::string error = {}) { Solid s; s.h_ = std::move(h); s.error_ = std::move(error); return s; }
    static Solid failed(std::string error) { return make(nullptr, std::move(error)); }
    static const Handle* handle(const Solid& s) { return s.h_.get(); }
    static const std::string& error(const Solid& s) { return s.error_; }
};

}  // namespace detail
namespace {

using detail::Mesh64;
using detail::Owned;
using detail::SolidAccess;
using detail::kNormal;
using detail::kProps;
using detail::kTangent;

constexpr std::uint32_t kUv0 = 10, kUv1 = 12, kMaterial = 14;
constexpr double kPi = 3.14159265358979323846;

std::shared_ptr<detail::Handle> share(Owned o) { return std::shared_ptr<detail::Handle>(o.release(), detail::HandleDeleter{}); }

Vec3d sub(const Vec3d& a, const Vec3d& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3d add(const Vec3d& a, const Vec3d& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3d cross(const Vec3d& a, const Vec3d& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double dot(const Vec3d& a, const Vec3d& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3d scaled(const Vec3d& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double length(const Vec3d& a) { return std::sqrt(dot(a, a)); }
Vec3d normalized(const Vec3d& a) { const double l = length(a); return l > 0 ? scaled(a, 1 / l) : Vec3d{0, 1, 0}; }
Vec3d widen(const Vec3& v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
Vec3 narrow(const Vec3d& v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
float f(double v) { return static_cast<float>(v); }

Vec3d prop3(const Mesh64& m, std::uint32_t v, std::uint32_t at) { const double* p = &m.vert[static_cast<std::size_t>(v) * m.num_prop + at]; return {p[0], p[1], p[2]}; }

const detail::Handle& handle_or_empty(const Solid& s, Owned& keep) {
    if (const detail::Handle* h = SolidAccess::handle(s)) return *h;
    keep = detail::empty_solid();
    return *keep;
}

// One vertex of kProps doubles.
struct PropVertex { double p[kProps]; };
void push(Mesh64& m, const PropVertex& v) { m.tri.push_back(static_cast<std::uint32_t>(m.vert.size() / kProps)); m.vert.insert(m.vert.end(), v.p, v.p + kProps); }

// The mesh with every submesh's vertices of its own (a vertex shared by two materials splits); Merge welds positions again.
Mesh64 to_mesh64(const Mesh& mesh) {
    Mesh64 m;
    m.num_prop = kProps;
    const std::size_t n = mesh.positions.size();
    std::map<std::pair<std::uint32_t, std::size_t>, std::uint32_t> remap;
    for (std::size_t s = 0; s < mesh.submeshes.size(); ++s) {
        const double material = static_cast<double>(s < mesh.materials.size() ? mesh.materials[s] : 0);
        for (const std::uint32_t i : mesh.submeshes[s]) {
            const auto [it, added] = remap.try_emplace({i, s}, static_cast<std::uint32_t>(m.vert.size() / kProps));
            if (added) {
                const Vec3 p = mesh.positions[i];
                const Vec3 nr = mesh.normals.size() == n ? mesh.normals[i] : Vec3{0, 0, 0};
                const Vec4 t = mesh.tangents.size() == n ? mesh.tangents[i] : Vec4{1, 0, 0, 1};
                const Vec2 a = mesh.uv0.size() == n ? mesh.uv0[i] : Vec2{0, 0};
                const Vec2 b = mesh.uv1.size() == n ? mesh.uv1[i] : Vec2{0, 0};
                const double props[kProps] = {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z), static_cast<double>(nr.x), static_cast<double>(nr.y), static_cast<double>(nr.z),
                                              static_cast<double>(t.x), static_cast<double>(t.y), static_cast<double>(t.z), static_cast<double>(t.w), static_cast<double>(a.x), static_cast<double>(a.y),
                                              static_cast<double>(b.x), static_cast<double>(b.y), material};
                m.vert.insert(m.vert.end(), props, props + kProps);
            }
            m.tri.push_back(it->second);
        }
        m.face_id.insert(m.face_id.end(), mesh.submeshes[s].size() / 3, static_cast<std::uint32_t>(material));
    }
    return m;
}

// What Manifold would refuse, named: open, non-manifold or inconsistently wound edges, degenerate input.
bool validate(const Mesh& mesh, std::string& error) {
    const std::size_t n = mesh.positions.size();
    std::size_t tris = 0;
    for (const std::vector<std::uint32_t>& s : mesh.submeshes) {
        if (s.size() % 3 != 0) { error = "a submesh's index count is not a multiple of three"; return false; }
        tris += s.size() / 3;
        for (const std::uint32_t i : s) if (i >= n) { error = "a triangle names vertex " + std::to_string(i) + " of " + std::to_string(n); return false; }
    }
    if (tris == 0) { error = "degenerate input: no triangles"; return false; }
    for (const Vec3& p : mesh.positions) if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) { error = "degenerate input: a vertex is not finite"; return false; }
    std::map<std::tuple<float, float, float>, std::uint32_t> weld;
    std::vector<std::uint32_t> id(n);
    for (std::size_t i = 0; i < n; ++i) id[i] = weld.try_emplace({mesh.positions[i].x, mesh.positions[i].y, mesh.positions[i].z}, static_cast<std::uint32_t>(weld.size())).first->second;
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> directed;
    std::size_t degenerate = 0;
    double six_volume = 0;
    for (const std::vector<std::uint32_t>& s : mesh.submeshes)
        for (std::size_t t = 0; t + 2 < s.size(); t += 3) {
            const std::uint32_t a = id[s[t]], b = id[s[t + 1]], c = id[s[t + 2]];
            if (a == b || b == c || a == c) { ++degenerate; continue; }
            ++directed[{a, b}];
            ++directed[{b, c}];
            ++directed[{c, a}];
            six_volume += dot(widen(mesh.positions[s[t]]), cross(widen(mesh.positions[s[t + 1]]), widen(mesh.positions[s[t + 2]])));
        }
    if (degenerate > 0) { error = "degenerate input: " + std::to_string(degenerate) + " triangles repeat a vertex"; return false; }
    std::size_t open = 0, non_manifold = 0;
    for (const auto& [e, count] : directed) {
        const auto back = directed.find({e.second, e.first});
        const int reverse = back == directed.end() ? 0 : back->second;
        if (reverse != 0 && e.first > e.second) continue;  // counted from the other direction
        if (count > 1 || reverse > 1) ++non_manifold;
        else if (reverse == 0) ++open;
    }
    if (non_manifold > 0) { error = "non-manifold edges: " + std::to_string(non_manifold) + " edges are shared by more than two triangles or wound the same way twice"; return false; }
    if (open > 0) { error = "open edges: " + std::to_string(open) + " edges border only one triangle"; return false; }
    if (std::fabs(six_volume) < 1e-12) { error = "degenerate input: the mesh encloses no volume"; return false; }
    if (six_volume < 0) { error = "the mesh is inside out: its triangles wind clockwise seen from outside"; return false; }
    return true;
}

Solid import(const Mesh64& m, bool merge) {
    JAGE_PROFILE_ZONE("csg.import", "csg");
    std::uint32_t id = 0;
    std::string error;
    Owned h = detail::from_mesh(m, merge, id, error);
    if (!h) return SolidAccess::failed(error);
    return SolidAccess::make(share(std::move(h)));
}

Solid result(Owned h, const std::string& error) { return h ? SolidAccess::make(share(std::move(h))) : SolidAccess::failed(error); }

// Planar UVs of a point on the face of normal `n` (both in the projection's space). du and dv are the space's directions of growing u and v.
void project(const Vec3d& p, const Vec3d& n, const CutFaces& cut, double& u, double& v, Vec3d& du, Vec3d& dv) {
    const detail::FaceAxes face = detail::face_axes(n);
    const double s = cut.scale > 0 ? static_cast<double>(cut.scale) : 1.0;
    du = face.right;
    dv = face.up;
    if (cut.layout == CsgUvLayout::Upright) {
        const Bounds from = cut.space == Space::World ? Bounds{} : cut.from;
        u = detail::from_side(from, face.right, p) / s + static_cast<double>(cut.offset.x);
        v = 1 - detail::from_side(from, face.up, p) / s + static_cast<double>(cut.offset.y);
        dv = scaled(face.up, -1);
        return;
    }
    u = dot(p, du) / s + static_cast<double>(cut.offset.x);
    v = dot(p, dv) / s + static_cast<double>(cut.offset.y);
}

// JAGE's tangent convention (assets::generate_tangents): t along growing u in the face plane, w from the bitangent.
Vec4 tangent_of(const Vec3d& n, const Vec3d& du, const Vec3d& dv) {
    const Vec3d t = normalized(sub(du, scaled(n, dot(n, du))));
    const double w = dot(cross(n, t), dv) < 0 ? 1.0 : -1.0;
    return {f(t.x), f(t.y), f(t.z), f(w)};
}

// Rewrites every triangle's properties: normals (flipped for a subtracted shape), projected UVs and tangents, the material.
Mesh64 rewrite_faces(const Mesh64& in, const CutFaces& cut, const Mat4d& to_space, bool flip, bool use_vertex_normals) {
    Mesh64 out;
    out.num_prop = kProps;
    out.subtraction_faces = flip;
    const Mat4d from_space = to_space.inverse();
    const bool props = in.num_prop >= kProps;
    for (std::size_t t = 0; t + 2 < in.tri.size(); t += 3) {
        const Vec3d p[3] = {prop3(in, in.tri[t], 0), prop3(in, in.tri[t + 1], 0), prop3(in, in.tri[t + 2], 0)};
        const Vec3d face = normalized(cross(sub(p[1], p[0]), sub(p[2], p[0])));
        // Triplanar picks the axis from the triangle's smooth normals (one axis per triangle, so a cut interpolates one planar map)
        Vec3d smooth = face;
        if (props && use_vertex_normals) {
            Vec3d sum{0, 0, 0};
            for (std::size_t c = 0; c < 3; ++c) sum = add(sum, prop3(in, in.tri[t + c], kNormal));
            if (length(sum) > 0.5) smooth = normalized(sum);
        }
        for (int c = 0; c < 3; ++c) {
            const std::uint32_t vi = in.tri[t + static_cast<std::size_t>(c)];
            Vec3d nr = face;
            if (props && use_vertex_normals) { const Vec3d vn = prop3(in, vi, kNormal); if (length(vn) > 0.5) nr = normalized(vn); }
            if (flip) nr = scaled(nr, -1);
            const Vec3d ps = to_space.point(p[c]);
            const Vec3d axis_source = cut.projection == Projection::Triplanar ? smooth : face;
            const Vec3d axis_normal = normalized(to_space.direction(flip ? scaled(axis_source, -1) : axis_source));
            double u = 0, v = 0;
            Vec3d du, dv;
            project(ps, axis_normal, cut, u, v, du, dv);
            const Vec4 tan = tangent_of(nr, normalized(from_space.direction(du)), normalized(from_space.direction(dv)));
            const double material = cut.material != kKeepMaterial ? static_cast<double>(cut.material) : t / 3 < in.face_id.size() ? static_cast<double>(in.face_id[t / 3]) : 0.0;
            const double uv1u = props ? in.vert[static_cast<std::size_t>(vi) * in.num_prop + kUv1] : 0.0, uv1v = props ? in.vert[static_cast<std::size_t>(vi) * in.num_prop + kUv1 + 1] : 0.0;
            push(out, PropVertex{{p[c].x, p[c].y, p[c].z, nr.x, nr.y, nr.z, static_cast<double>(tan.x), static_cast<double>(tan.y), static_cast<double>(tan.z), static_cast<double>(tan.w), u, v, uv1u, uv1v, material}});
            if (c == 2) out.face_id.push_back(static_cast<std::uint32_t>(material));
        }
    }
    return out;
}

Solid rewritten(const Solid& s, const CutFaces& cut, const Mat4d& to_space, bool flip, bool use_vertex_normals) {
    const detail::Handle* h = SolidAccess::handle(s);
    if (h == nullptr) return s;
    Mesh64 m;
    std::string error;
    if (!detail::to_mesh(*h, m, error)) return SolidAccess::failed(error);
    if (m.tri.empty()) return s;
    return import(rewrite_faces(m, cut, to_space, flip, use_vertex_normals), true);
}

// A Manifold construction (x, y, z only) with flat normals, object-space box UVs at one metre and the material
Solid decorated(Owned h, const std::string& error, std::uint32_t material) {
    if (!h) return SolidAccess::failed(error);
    CutFaces c;
    c.material = material;
    return rewritten(SolidAccess::make(share(std::move(h))), c, Mat4d::identity(), false, false);
}

// Mesh building for the primitives.
struct Builder {
    Mesh mesh;
    CutFaces planar;  // the layout of the flat faces
    std::uint32_t vertex(const Vec3d& p, const Vec3d& n, double u, double v) {
        mesh.positions.push_back(narrow(p));
        mesh.normals.push_back(narrow(n));
        mesh.uv0.push_back(Vec2{f(u), f(v)});
        return static_cast<std::uint32_t>(mesh.positions.size() - 1);
    }
    void tri(std::uint32_t a, std::uint32_t b, std::uint32_t c) { mesh.submeshes[0].insert(mesh.submeshes[0].end(), {a, b, c}); }
    // a planar polygon (counter-clockwise seen from outside) as a fan, box-projected UVs at one metre
    void face(std::initializer_list<Vec3d> corners) {
        const std::vector<Vec3d> p(corners);
        const Vec3d n = normalized(cross(sub(p[1], p[0]), sub(p[2], p[0])));
        std::vector<std::uint32_t> ids;
        for (const Vec3d& q : p) { double u = 0, v = 0; Vec3d du, dv; project(q, n, planar, u, v, du, dv); ids.push_back(vertex(q, n, u, v)); }
        for (std::size_t i = 1; i + 1 < ids.size(); ++i) tri(ids[0], ids[i], ids[i + 1]);
    }
    Solid finish(std::uint32_t material) {
        mesh.materials = {material};
        compute_tangents(mesh);
        return import(to_mesh64(mesh), true);
    }
    Builder() { mesh.submeshes.resize(1); }
    Builder(CsgUvLayout layout, const Bounds& box) : Builder() { planar.layout = layout; planar.from = box; }
};

double sn(double a) { return core::detmath::sin(a); }
double cs(double a) { return core::detmath::cos(a); }

// A surface of revolution about +y: profile points (radius, y) from bottom to top, smooth around, flat caps where the radius ends non-zero.
Solid revolve(const std::vector<std::pair<double, double>>& profile, int segments, std::uint32_t material, CsgUvLayout layout) {
    const bool upright = layout == CsgUvLayout::Upright;
    const double low = profile.front().second, widest = std::max(profile.front().first, profile.back().first);
    Builder b(layout, {{-widest, low, -widest}, {widest, profile.back().second, widest}});
    const int n = std::max(3, segments);
    const double circumference = 2 * kPi * std::max(profile.front().first, profile.back().first);
    for (std::size_t k = 0; k + 1 < profile.size(); ++k) {
        const auto [r0, y0] = profile[k];
        const auto [r1, y1] = profile[k + 1];
        const double slope_n = r0 - r1, slope_y = y1 - y0;  // the profile normal (outward) in (radius, y)
        const double len = std::sqrt(slope_n * slope_n + slope_y * slope_y);
        for (int i = 0; i < n; ++i) {
            const double a0 = 2 * kPi * i / n, a1 = 2 * kPi * (i + 1) / n;
            auto vert = [&](double r, double y, double a, double ring_v) {
                const Vec3d nr{cs(a) * slope_y / len, slope_n / len, sn(a) * slope_y / len};
                const double along = circumference * a / (2 * kPi);
                return b.vertex({r * cs(a), y, r * sn(a)}, nr, upright ? circumference - along : along, upright ? 1 - (ring_v - low) : ring_v);
            };
            const std::uint32_t q00 = vert(r0, y0, a0, y0), q01 = vert(r0, y0, a1, y0), q10 = vert(r1, y1, a0, y1), q11 = vert(r1, y1, a1, y1);
            if (r0 > 0) b.tri(q00, q11, q01);
            if (r1 > 0) b.tri(q00, q10, q11);
        }
    }
    auto cap = [&](double r, double y, bool top) {
        if (r <= 0) return;
        const Vec3d nr{0, top ? 1.0 : -1.0, 0};
        if (upright) {
            const auto flat = [&](const Vec3d& p) { double u = 0, v = 0; Vec3d du, dv; project(p, nr, b.planar, u, v, du, dv); return b.vertex(p, nr, u, v); };
            const std::uint32_t middle = flat({0, y, 0});
            for (int i = 0; i < n; ++i) {
                const double a0 = 2 * kPi * i / n, a1 = 2 * kPi * (i + 1) / n;
                const std::uint32_t p0 = flat({r * cs(a0), y, r * sn(a0)}), p1 = flat({r * cs(a1), y, r * sn(a1)});
                if (top) b.tri(middle, p1, p0); else b.tri(middle, p0, p1);
            }
            return;
        }
        const std::uint32_t centre = b.vertex({0, y, 0}, nr, 0, 0);
        for (int i = 0; i < n; ++i) {
            const double a0 = 2 * kPi * i / n, a1 = 2 * kPi * (i + 1) / n;
            const std::uint32_t p0 = b.vertex({r * cs(a0), y, r * sn(a0)}, nr, r * cs(a0), top ? -r * sn(a0) : r * sn(a0));
            const std::uint32_t p1 = b.vertex({r * cs(a1), y, r * sn(a1)}, nr, r * cs(a1), top ? -r * sn(a1) : r * sn(a1));
            if (top) b.tri(centre, p1, p0); else b.tri(centre, p0, p1);
        }
    };
    cap(profile.front().first, profile.front().second, false);
    cap(profile.back().first, profile.back().second, true);
    return b.finish(material);
}

}  // namespace

// Mat4d

Mat4d Mat4d::translation(const Vec3d& t) { Mat4d r; r.m[12] = t.x; r.m[13] = t.y; r.m[14] = t.z; return r; }
Mat4d Mat4d::scaling(const Vec3d& s) { Mat4d r; r.m[0] = s.x; r.m[5] = s.y; r.m[10] = s.z; return r; }
Mat4d Mat4d::trs(const Vec3d& t, const Vec4& q, const Vec3d& s) {
    const double x = static_cast<double>(q.x), y = static_cast<double>(q.y), z = static_cast<double>(q.z), w = static_cast<double>(q.w);
    Mat4d r;
    r.m = {(1 - 2 * (y * y + z * z)) * s.x, 2 * (x * y + z * w) * s.x, 2 * (x * z - y * w) * s.x, 0,
           2 * (x * y - z * w) * s.y, (1 - 2 * (x * x + z * z)) * s.y, 2 * (y * z + x * w) * s.y, 0,
           2 * (x * z + y * w) * s.z, 2 * (y * z - x * w) * s.z, (1 - 2 * (x * x + y * y)) * s.z, 0,
           t.x, t.y, t.z, 1};
    return r;
}
Mat4d Mat4d::operator*(const Mat4d& o) const {
    Mat4d r;
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            double v = 0;
            for (int k = 0; k < 4; ++k) v += m[static_cast<std::size_t>(k * 4 + row)] * o.m[static_cast<std::size_t>(c * 4 + k)];
            r.m[static_cast<std::size_t>(c * 4 + row)] = v;
        }
    return r;
}
Mat4d Mat4d::inverse() const {
    // affine: inverse of the 3x3 part, then the translation
    const double a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], g = m[9], h = m[2], i = m[6], k = m[10];
    const double det = a * (e * k - g * i) - b * (d * k - g * h) + c * (d * i - e * h);
    const double s = det != 0 ? 1 / det : 0;
    Mat4d r;
    r.m = {(e * k - g * i) * s, (g * h - d * k) * s, (d * i - e * h) * s, 0,
           (c * i - b * k) * s, (a * k - c * h) * s, (b * h - a * i) * s, 0,
           (b * g - c * e) * s, (c * d - a * g) * s, (a * e - b * d) * s, 0, 0, 0, 0, 1};
    const Vec3d t = r.direction({m[12], m[13], m[14]});
    r.m[12] = -t.x; r.m[13] = -t.y; r.m[14] = -t.z;
    return r;
}
Vec3d Mat4d::point(const Vec3d& p) const { return {m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12], m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13], m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14]}; }
Vec3d Mat4d::direction(const Vec3d& d) const { return {m[0] * d.x + m[4] * d.y + m[8] * d.z, m[1] * d.x + m[5] * d.y + m[9] * d.z, m[2] * d.x + m[6] * d.y + m[10] * d.z}; }

// Mesh

std::size_t Mesh::triangle_count() const noexcept { std::size_t n = 0; for (const auto& s : submeshes) n += s.size() / 3; return n; }

std::uint64_t Mesh::hash() const noexcept {
    std::uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&h](const void* p, std::size_t n) { const auto* b = static_cast<const unsigned char*>(p); for (std::size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001b3ull; } };
    mix(positions.data(), positions.size() * sizeof(Vec3));
    mix(normals.data(), normals.size() * sizeof(Vec3));
    mix(tangents.data(), tangents.size() * sizeof(Vec4));
    mix(uv0.data(), uv0.size() * sizeof(Vec2));
    mix(uv1.data(), uv1.size() * sizeof(Vec2));
    for (std::size_t s = 0; s < submeshes.size(); ++s) { mix(submeshes[s].data(), submeshes[s].size() * sizeof(std::uint32_t)); if (s < materials.size()) mix(&materials[s], sizeof(std::uint32_t)); }
    return h;
}

// Solid

Solid::Solid() = default;

bool Solid::from_mesh(const Mesh& mesh, Solid& out, std::string& error) {
    if (!validate(mesh, error)) return false;
    out = import(to_mesh64(mesh), true);
    return out.valid(error);
}

bool Solid::from_primitive(const assets::MeshPrimitive& p, std::uint32_t material, Solid& out, std::string& error) {
    Mesh m;
    m.positions = p.positions;
    m.normals = p.normals;
    m.tangents = p.tangents;
    m.uv0 = p.uv0;
    m.uv1 = p.uv1;
    m.submeshes = {p.indices};
    m.materials = {material};
    return from_mesh(m, out, error);
}

Solid Solid::box(const Vec3d& s, std::uint32_t material, CsgUvLayout layout) {
    const double x = s.x / 2, y = s.y / 2, z = s.z / 2;
    Builder b(layout, {{-x, -y, -z}, {x, y, z}});
    b.face({{-x, -y, -z}, {x, -y, -z}, {x, -y, z}, {-x, -y, z}});
    b.face({{-x, y, -z}, {-x, y, z}, {x, y, z}, {x, y, -z}});
    b.face({{-x, -y, -z}, {-x, y, -z}, {x, y, -z}, {x, -y, -z}});
    b.face({{-x, -y, z}, {x, -y, z}, {x, y, z}, {-x, y, z}});
    b.face({{-x, -y, -z}, {-x, -y, z}, {-x, y, z}, {-x, y, -z}});
    b.face({{x, -y, -z}, {x, y, -z}, {x, y, z}, {x, -y, z}});
    return b.finish(material);
}

Solid Solid::sphere(double radius, int segments, std::uint32_t material, CsgUvLayout layout) {
    const bool upright = layout == CsgUvLayout::Upright;
    Builder b;
    const int n = std::max(3, segments), rings = std::max(2, n / 2);
    auto at = [&](int i, int j) {
        const double a = 2 * kPi * i / n, polar = kPi * j / rings;
        const Vec3d nr{sn(polar) * cs(a), -cs(polar), sn(polar) * sn(a)};
        return b.vertex(scaled(nr, radius), nr, upright ? radius * (2 * kPi - a) : radius * a, upright ? 1 - radius * polar : radius * polar);
    };
    for (int j = 0; j < rings; ++j)
        for (int i = 0; i < n; ++i) {
            const std::uint32_t p00 = at(i, j), p10 = at(i + 1, j), p01 = at(i, j + 1), p11 = at(i + 1, j + 1);
            if (j > 0) b.tri(p00, p11, p10);
            if (j + 1 < rings) b.tri(p00, p01, p11);
        }
    return b.finish(material);
}

Solid Solid::cylinder(double height, double radius, int segments, std::uint32_t material, CsgUvLayout layout) {
    return revolve({{radius, -height / 2}, {radius, height / 2}}, segments, material, layout);
}

Solid Solid::cone(double height, double radius, int segments, std::uint32_t material, CsgUvLayout layout) {
    return revolve({{radius, -height / 2}, {0, height / 2}}, segments, material, layout);
}

Solid Solid::wedge(const Vec3d& s, std::uint32_t material) {
    Builder b;
    const double x = s.x / 2, h = s.y, z = s.z / 2;
    b.face({{-x, 0, -z}, {x, 0, -z}, {x, 0, z}, {-x, 0, z}});
    b.face({{-x, 0, z}, {x, 0, z}, {x, h, z}, {-x, h, z}});
    b.face({{-x, 0, -z}, {-x, h, z}, {x, h, z}, {x, 0, -z}});
    b.face({{-x, 0, -z}, {-x, 0, z}, {-x, h, z}});
    b.face({{x, 0, -z}, {x, h, z}, {x, 0, z}});
    return b.finish(material);
}

Solid Solid::stairs(const Vec3d& s, int steps, std::uint32_t material) {
    const int n = std::max(1, steps);
    std::vector<Solid> parts;
    for (int i = 0; i < n; ++i) {
        const double z0 = -s.z / 2 + s.z * i / n, top = s.y * (i + 1) / n;
        parts.push_back(box({s.x, top, s.z / 2 - z0}, material).transformed(Mat4d::translation({0, top / 2, (z0 + s.z / 2) / 2})));
    }
    const Solid u = batch(parts, Op::Union);
    CutFaces c;
    c.material = material;
    return rewritten(u, c, Mat4d::identity(), false, false);
}

bool Solid::extrusion(std::span<const std::vector<std::array<double, 2>>> rings, double height, std::uint32_t material, Solid& out, std::string& error) {
    JAGE_PROFILE_ZONE("csg.extrude", "csg");
    if (!(height > 0)) { error = "the extrusion height must be positive"; return false; }
    Owned h = detail::extrude(rings, height, error);
    out = decorated(std::move(h), error, material);
    return out.valid(error);
}

bool Solid::hull(std::span<const Vec3d> points, Solid& out, std::string& error) {
    JAGE_PROFILE_ZONE("csg.hull", "csg");
    std::vector<double> xyz;
    xyz.reserve(points.size() * 3);
    for (const Vec3d& p : points) xyz.insert(xyz.end(), {p.x, p.y, p.z});
    Owned h = detail::hull_of_points(xyz, error);
    if (h && detail::is_empty(*h)) { error = "degenerate input: the points span no volume"; return false; }
    out = decorated(std::move(h), error, 0);
    return out.valid(error);
}

Solid Solid::transformed(const Mat4d& m) const {
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return *this;
    std::string error;
    const detail::Affine a{m.m[0], m.m[1], m.m[2], m.m[4], m.m[5], m.m[6], m.m[8], m.m[9], m.m[10], m.m[12], m.m[13], m.m[14]};
    Owned t = detail::transform(*h, a, error);
    if (!t) return SolidAccess::failed(error);
    // Manifold moves positions only: the normals and tangents follow the rotation here
    const Mat4d normal_matrix = [&] { Mat4d inv = m.inverse(); Mat4d r; for (int c = 0; c < 3; ++c) for (int row = 0; row < 3; ++row) r.m[static_cast<std::size_t>(c * 4 + row)] = inv.m[static_cast<std::size_t>(row * 4 + c)]; return r; }();
    Mesh64 mesh;
    if (!detail::to_mesh(*t, mesh, error)) return SolidAccess::failed(error);
    if (mesh.num_prop < kProps) return SolidAccess::make(share(std::move(t)));
    // a mirror flips the bitangent: the handedness follows the determinant
    const double det = m.m[0] * (m.m[5] * m.m[10] - m.m[9] * m.m[6]) - m.m[4] * (m.m[1] * m.m[10] - m.m[9] * m.m[2]) + m.m[8] * (m.m[1] * m.m[6] - m.m[5] * m.m[2]);
    for (std::size_t v = 0; v < mesh.vert.size() / kProps; ++v) {
        double* p = &mesh.vert[v * kProps];
        const Vec3d nr = normalized(normal_matrix.direction({p[kNormal], p[kNormal + 1], p[kNormal + 2]}));
        const Vec3d tg = normalized(m.direction({p[kTangent], p[kTangent + 1], p[kTangent + 2]}));
        p[kNormal] = nr.x; p[kNormal + 1] = nr.y; p[kNormal + 2] = nr.z;
        p[kTangent] = tg.x; p[kTangent + 1] = tg.y; p[kTangent + 2] = tg.z;
        if (det < 0) p[kTangent + 3] = -p[kTangent + 3];
    }
    return import(mesh, false);
}

Solid Solid::with_material(std::uint32_t material) const {
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return *this;
    Mesh64 mesh;
    std::string error;
    if (!detail::to_mesh(*h, mesh, error)) return SolidAccess::failed(error);
    if (mesh.num_prop < kProps) { CutFaces c; c.material = material; return rewritten(*this, c, Mat4d::identity(), false, false); }
    for (std::size_t v = 0; v < mesh.vert.size() / kProps; ++v) mesh.vert[v * kProps + kMaterial] = static_cast<double>(material);
    mesh.face_id.assign(mesh.tri.size() / 3, material);
    return import(mesh, false);
}

Solid Solid::with_cut_faces(const CutFaces& cut, const Mat4d& to_world, Op op) const {
    JAGE_PROFILE_ZONE("csg.cut-faces", "csg");
    return rewritten(*this, cut, cut.space == Space::World ? to_world : Mat4d::identity(), op == Op::Subtract, true);
}

Solid Solid::hull() const {
    JAGE_PROFILE_ZONE("csg.hull", "csg");
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return *this;
    std::string error;
    return decorated(detail::hull_of(*h, error), error, 0);
}

Solid Solid::trimmed(const Vec3d& n, double offset) const {
    JAGE_PROFILE_ZONE("csg.trim", "csg");
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return *this;
    std::string error;
    Owned t = detail::trim_by_plane(*h, {n.x, n.y, n.z}, offset, error);
    return result(std::move(t), error);
}

void Solid::split(const Vec3d& n, double offset, Solid& above, Solid& below) const {
    JAGE_PROFILE_ZONE("csg.split", "csg");
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) { above = below = *this; return; }
    std::string error;
    Owned a, b;
    if (!detail::split_by_plane(*h, {n.x, n.y, n.z}, offset, a, b, error)) { above = below = SolidAccess::failed(error); return; }
    above = SolidAccess::make(share(std::move(a)));
    below = SolidAccess::make(share(std::move(b)));
}

std::vector<Solid> Solid::decompose() const {
    JAGE_PROFILE_ZONE("csg.decompose", "csg");
    std::vector<Solid> out;
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return out;
    std::vector<Owned> parts;
    std::string error;
    if (!detail::decompose(*h, parts, error)) { out.push_back(SolidAccess::failed(error)); return out; }
    for (Owned& p : parts) out.push_back(SolidAccess::make(share(std::move(p))));
    // a deterministic order: by the lowest bounds corner
    std::stable_sort(out.begin(), out.end(), [](const Solid& a, const Solid& b) { const Bounds x = a.bounds(), y = b.bounds(); return std::tie(x.min.x, x.min.y, x.min.z) < std::tie(y.min.x, y.min.y, y.min.z); });
    return out;
}

bool Solid::empty() const { const detail::Handle* h = SolidAccess::handle(*this); return h == nullptr || detail::is_empty(*h); }
double Solid::volume() const { const detail::Handle* h = SolidAccess::handle(*this); return h == nullptr ? 0 : detail::volume(*h); }
double Solid::surface_area() const { const detail::Handle* h = SolidAccess::handle(*this); return h == nullptr ? 0 : detail::surface_area(*h); }
Bounds Solid::bounds() const {
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return {};
    const detail::Box b = detail::bounds(*h);
    return {{b.min[0], b.min[1], b.min[2]}, {b.max[0], b.max[1], b.max[2]}};
}
std::size_t Solid::triangle_count() const { const detail::Handle* h = SolidAccess::handle(*this); return h == nullptr ? 0 : detail::triangle_count(*h); }
int Solid::genus() const { const detail::Handle* h = SolidAccess::handle(*this); return h == nullptr ? 0 : detail::genus(*h); }
bool Solid::valid(std::string& error) const {
    if (!error_.empty()) { error = error_; return false; }
    const detail::Handle* h = SolidAccess::handle(*this);
    return h == nullptr || detail::status(*h, error);
}

bool Solid::to_mesh(Mesh& out, std::string& error, float smoothing_angle) const {
    JAGE_PROFILE_ZONE("csg.mesh", "csg");
    out = Mesh{};
    if (!valid(error)) return false;
    const detail::Handle* h = SolidAccess::handle(*this);
    if (h == nullptr) return true;
    Mesh64 m;
    if (!detail::to_mesh(*h, m, error)) return false;
    if (m.tri.empty()) return true;
    if (m.num_prop < kProps) m = rewrite_faces(m, CutFaces{}, Mat4d::identity(), false, false);
    // canonical order: triangles by material, then by their vertex positions rotated to the smallest first (winding kept)
    struct Tri { std::uint32_t material; std::array<std::uint32_t, 3> v; std::array<double, 9> key; };
    std::vector<Tri> tris(m.tri.size() / 3);
    for (std::size_t t = 0; t < tris.size(); ++t) {
        std::array<std::uint32_t, 3> v{m.tri[t * 3], m.tri[t * 3 + 1], m.tri[t * 3 + 2]};
        auto pos = [&](std::uint32_t i) { return std::array<double, 3>{m.vert[static_cast<std::size_t>(i) * kProps], m.vert[static_cast<std::size_t>(i) * kProps + 1], m.vert[static_cast<std::size_t>(i) * kProps + 2]}; };
        int first = 0;
        for (int k = 1; k < 3; ++k) if (pos(v[static_cast<std::size_t>(k)]) < pos(v[static_cast<std::size_t>(first)])) first = k;
        std::rotate(v.begin(), v.begin() + first, v.end());
        Tri tr{t < m.face_id.size() ? m.face_id[t] : 0u, v, {}};
        for (std::size_t k = 0; k < 3; ++k) { const auto p = pos(v[k]); tr.key[k * 3] = p[0]; tr.key[k * 3 + 1] = p[1]; tr.key[k * 3 + 2] = p[2]; }
        tris[t] = tr;
    }
    std::sort(tris.begin(), tris.end(), [](const Tri& a, const Tri& b) { return std::tie(a.material, a.key) < std::tie(b.material, b.key); });
    std::vector<std::uint32_t> remap(m.vert.size() / kProps, 0xFFFFFFFFu);
    for (const Tri& t : tris) {
        if (out.materials.empty() || out.materials.back() != t.material) { out.materials.push_back(t.material); out.submeshes.emplace_back(); }
        for (const std::uint32_t v : t.v) {
            if (remap[v] == 0xFFFFFFFFu) {
                remap[v] = static_cast<std::uint32_t>(out.positions.size());
                const double* p = &m.vert[static_cast<std::size_t>(v) * kProps];
                out.positions.push_back({f(p[0]), f(p[1]), f(p[2])});
                out.normals.push_back(narrow(normalized({p[kNormal], p[kNormal + 1], p[kNormal + 2]})));
                out.tangents.push_back({f(p[kTangent]), f(p[kTangent + 1]), f(p[kTangent + 2]), p[kTangent + 3] < 0 ? -1.0f : 1.0f});
                out.uv0.push_back({f(p[kUv0]), f(p[kUv0 + 1])});
                out.uv1.push_back({f(p[kUv1]), f(p[kUv1 + 1])});
            }
            out.submeshes.back().push_back(remap[v]);
        }
    }
    if (smoothing_angle >= 0) smooth_normals(out, smoothing_angle);
    return true;
}

Solid boolean(const Solid& a, const Solid& b, Op op) {
    JAGE_PROFILE_ZONE("csg.boolean", "csg");
    std::string error;
    if (!a.valid(error) || !b.valid(error)) return detail::SolidAccess::failed(error);
    Owned ka, kb;
    const detail::Handle& ha = handle_or_empty(a, ka);
    const detail::Handle& hb = handle_or_empty(b, kb);
    return result(detail::boolean(ha, hb, op == Op::Union ? detail::BoolOp::Add : op == Op::Subtract ? detail::BoolOp::Subtract : detail::BoolOp::Intersect, error), error);
}

Solid batch(std::span<const Solid> solids, Op op) {
    JAGE_PROFILE_ZONE("csg.batch", "csg");
    std::string error;
    std::vector<Owned> keep(solids.size());
    std::vector<const detail::Handle*> list;
    for (std::size_t i = 0; i < solids.size(); ++i) {
        if (!solids[i].valid(error)) return detail::SolidAccess::failed(error);
        list.push_back(&handle_or_empty(solids[i], keep[i]));
    }
    if (list.empty()) return Solid();
    return result(detail::batch(list, op == Op::Union ? detail::BoolOp::Add : op == Op::Subtract ? detail::BoolOp::Subtract : detail::BoolOp::Intersect, error), error);
}

Solid carve(const Solid& target, const Solid& tool, Op op, const CutFaces& cut, const Mat4d& target_to_world) {
    JAGE_PROFILE_ZONE("csg.carve", "csg");
    return boolean(target, tool.with_cut_faces(cut, target_to_world, op), op);
}

void smooth_normals(Mesh& mesh, float angle) {
    JAGE_PROFILE_ZONE("csg.smooth", "csg");
    const double limit = core::detmath::cos(static_cast<double>(std::clamp(angle, 0.0f, 180.0f)) * kPi / 180);
    std::map<std::tuple<float, float, float>, std::vector<std::pair<std::size_t, std::size_t>>> corners;  // position -> (submesh, index slot)
    std::vector<std::vector<Vec3d>> face(mesh.submeshes.size());
    std::vector<std::vector<double>> angle_at(mesh.submeshes.size());  // corner angles: the weight of a face in a vertex normal
    for (std::size_t s = 0; s < mesh.submeshes.size(); ++s) {
        const std::vector<std::uint32_t>& idx = mesh.submeshes[s];
        face[s].resize(idx.size() / 3);
        angle_at[s].resize(idx.size());
        for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
            const Vec3d p[3] = {widen(mesh.positions[idx[t]]), widen(mesh.positions[idx[t + 1]]), widen(mesh.positions[idx[t + 2]])};
            face[s][t / 3] = normalized(cross(sub(p[1], p[0]), sub(p[2], p[0])));
            for (std::size_t c = 0; c < 3; ++c) {
                const Vec3d a = sub(p[(c + 1) % 3], p[c]), b = sub(p[(c + 2) % 3], p[c]);
                angle_at[s][t + c] = core::detmath::atan2(length(cross(a, b)), dot(a, b));
                const Vec3& q = mesh.positions[idx[t + c]];
                corners[{q.x, q.y, q.z}].push_back({s, t + c});
            }
        }
    }
    Mesh out;
    out.submeshes.resize(mesh.submeshes.size());
    out.materials = mesh.materials;
    std::map<std::tuple<std::uint32_t, float, float, float>, std::uint32_t> made;
    for (std::size_t s = 0; s < mesh.submeshes.size(); ++s)
        for (std::size_t slot = 0; slot < mesh.submeshes[s].size(); ++slot) {
            const std::uint32_t v = mesh.submeshes[s][slot];
            const Vec3d own = face[s][slot / 3];
            Vec3d sum{0, 0, 0};
            const Vec3& p = mesh.positions[v];
            for (const auto& [os, oslot] : corners[{p.x, p.y, p.z}]) {
                const Vec3d other = face[os][oslot / 3];
                if (dot(other, own) >= limit - 1e-9) sum = add(sum, scaled(other, angle_at[os][oslot]));
            }
            const Vec3 nr = narrow(normalized(length(sum) > 0 ? sum : own));
            const auto [it, added] = made.try_emplace({v, nr.x, nr.y, nr.z}, static_cast<std::uint32_t>(out.positions.size()));
            if (added) {
                out.positions.push_back(p);
                out.normals.push_back(nr);
                if (v < mesh.uv0.size()) out.uv0.push_back(mesh.uv0[v]);
                if (v < mesh.uv1.size()) out.uv1.push_back(mesh.uv1[v]);
            }
            out.submeshes[s].push_back(it->second);
        }
    mesh = std::move(out);
    compute_tangents(mesh);
}

void compute_tangents(Mesh& mesh) {
    assets::MeshPrimitive p;
    p.positions = mesh.positions;
    p.normals = mesh.normals;
    p.uv0 = mesh.uv0;
    for (const std::vector<std::uint32_t>& s : mesh.submeshes) p.indices.insert(p.indices.end(), s.begin(), s.end());
    assets::generate_tangents(p);
    mesh.tangents = std::move(p.tangents);
}

assets::Model to_model(const Mesh& mesh, std::string_view name) {
    assets::Model model;
    assets::MeshData md;
    md.name = std::string(name);
    for (std::size_t s = 0; s < mesh.submeshes.size(); ++s) {
        assets::MeshPrimitive p;
        p.name = std::string(name) + "_" + std::to_string(s);
        std::map<std::uint32_t, std::uint32_t> local;
        for (const std::uint32_t v : mesh.submeshes[s]) {
            const auto [it, added] = local.try_emplace(v, static_cast<std::uint32_t>(p.positions.size()));
            if (added) {
                p.positions.push_back(mesh.positions[v]);
                if (v < mesh.normals.size()) p.normals.push_back(mesh.normals[v]);
                if (v < mesh.tangents.size()) p.tangents.push_back(mesh.tangents[v]);
                if (v < mesh.uv0.size()) p.uv0.push_back(mesh.uv0[v]);
                if (v < mesh.uv1.size()) p.uv1.push_back(mesh.uv1[v]);
            }
            p.indices.push_back(it->second);
        }
        p.material = static_cast<int>(model.materials.size());
        if (!p.positions.empty()) {
            p.bounds_min = p.bounds_max = p.positions[0];
            for (const Vec3& q : p.positions) {
                p.bounds_min = {std::min(p.bounds_min.x, q.x), std::min(p.bounds_min.y, q.y), std::min(p.bounds_min.z, q.z)};
                p.bounds_max = {std::max(p.bounds_max.x, q.x), std::max(p.bounds_max.y, q.y), std::max(p.bounds_max.z, q.z)};
            }
        }
        md.primitives.push_back(std::move(p));
        assets::MaterialData mat;
        const std::uint32_t slot = s < mesh.materials.size() ? mesh.materials[s] : 0;
        mat.name = "material_" + std::to_string(slot);
        // a greybox palette: each slot its own shade so the parts stay apart after export
        static constexpr float kPalette[6][3] = {{0.72f, 0.72f, 0.72f}, {0.80f, 0.45f, 0.30f}, {0.35f, 0.55f, 0.80f}, {0.45f, 0.70f, 0.40f}, {0.85f, 0.75f, 0.35f}, {0.60f, 0.45f, 0.75f}};
        const float* c = kPalette[slot % 6];
        mat.base_color = {c[0], c[1], c[2], 1};
        mat.metallic = 0;
        mat.roughness = 0.8f;
        model.materials.push_back(std::move(mat));
    }
    model.meshes.push_back(std::move(md));
    assets::NodeData node;
    node.name = std::string(name);
    node.mesh = 0;
    model.nodes.push_back(std::move(node));
    model.roots = {0};
    return model;
}

void Task::wait() {
    if (state_ != nullptr) jobs::wait(state_->counter);
}

Solid Task::take() {
    if (state_ == nullptr) return {};
    wait();
    Solid s = std::move(state_->result);
    state_.reset();
    return s;
}

Task submit(std::function<Solid()> work, std::string_view name) {
    Task t;
    t.state_ = std::make_shared<Task::State>();
    std::shared_ptr<Task::State> state = t.state_;
    jobs::JobDesc d;
    d.name = name;
    d.subsystem = "csg";
    d.signal = &state->counter;
    d.fn = [state, w = std::move(work)] { state->worker.store(jobs::current_worker()); state->result = w(); };
    jobs::run(std::move(d));
    return t;
}

const char* manifold_version() noexcept { return detail::manifold_version(); }

}  // namespace jage::csg
