// jage::csg: one test per acceptance line and per bug (manual 34).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "boundary.hpp"
#include "jage/core/exceptions.hpp"
#include "jage/core/third_party.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/csg.hpp"
#include "jage/csg/join.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"

namespace d = jage::csg::detail;
namespace c = jage::csg;

namespace {

bool near(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

d::Mesh64 unit_cube() {
    d::Mesh64 m;
    m.vert = {0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 1, 1};
    m.tri = {0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6, 1, 2, 6, 1, 6, 5, 3, 0, 4, 3, 4, 7};
    return m;
}

c::Mesh cube_mesh() {
    c::Mesh m;
    const d::Mesh64 cube = unit_cube();
    for (std::size_t i = 0; i < cube.vert.size(); i += 3) m.positions.push_back({static_cast<float>(cube.vert[i]), static_cast<float>(cube.vert[i + 1]), static_cast<float>(cube.vert[i + 2])});
    m.submeshes = {cube.tri};
    m.materials = {0};
    return m;
}

// every point on or behind every face plane of the mesh
bool behind_all_faces(const c::Mesh& m, const std::vector<c::Vec3d>& points) {
    for (const std::vector<std::uint32_t>& s : m.submeshes)
        for (std::size_t t = 0; t + 2 < s.size(); t += 3) {
            const c::Vec3 a = m.positions[s[t]], b = m.positions[s[t + 1]], e = m.positions[s[t + 2]];
            const double ux = static_cast<double>(b.x - a.x), uy = static_cast<double>(b.y - a.y), uz = static_cast<double>(b.z - a.z);
            const double vx = static_cast<double>(e.x - a.x), vy = static_cast<double>(e.y - a.y), vz = static_cast<double>(e.z - a.z);
            const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
            for (const c::Vec3d& p : points)
                if (nx * (p.x - static_cast<double>(a.x)) + ny * (p.y - static_cast<double>(a.y)) + nz * (p.z - static_cast<double>(a.z)) > 1e-6) return false;
        }
    return true;
}

}  // namespace

// Acceptance: Manifold builds behind the boundary; an exception inside it comes back as an error value, also to this
// translation unit, which compiles without exceptions in the noexcept presets.
JAGE_TEST(boundary, an_exception_inside_comes_back_as_an_error_value) {
    std::string error;
    JAGE_CHECK(!d::guard_self_test(error));
    JAGE_CHECK(error.starts_with("Manifold: "));
    std::uint32_t id = 0;
    error.clear();
    const d::Owned cube = d::from_mesh(unit_cube(), false, id, error);
    JAGE_CHECK(cube != nullptr && error.empty());
    JAGE_CHECK(std::fabs(d::volume(*cube) - 1.0) < 1e-12);
    d::Mesh64 open = unit_cube();
    open.tri.resize(open.tri.size() - 3);
    const d::Owned bad = d::from_mesh(open, false, id, error);
    JAGE_CHECK(bad == nullptr && error.find("not a closed manifold") != std::string::npos);
#if defined(JAGE_NO_EXCEPTIONS_BUILD)
    JAGE_CHECK(!JAGE_HAS_EXCEPTIONS);
#endif
}

// Manifold hands back 64-bit indices and JAGE keeps 32-bit ones: a value that does not fit is an error, never a wrapped index (and no MSVC C4244).
JAGE_TEST(boundary, indices_wider_than_32_bits_are_refused_not_truncated) {
    std::vector<std::uint32_t> out = {7};
    const std::uint64_t fits[] = {0, 1, 4294967295ull};
    JAGE_CHECK(d::narrow_indices(fits, out) && out.size() == 3 && out[0] == 0 && out[1] == 1 && out[2] == 4294967295u);
    const std::uint64_t wide[] = {5, 4294967296ull, 6};
    JAGE_CHECK(!d::narrow_indices(wide, out) && out.empty());
    JAGE_CHECK(d::narrow_indices({}, out) && out.empty());
    std::uint32_t id = 0;
    std::string error;
    const d::Owned cube = d::from_mesh(unit_cube(), false, id, error);
    d::Mesh64 back;
    JAGE_CHECK(cube != nullptr && d::to_mesh(*cube, back, error) && back.tri.size() == 36 && back.vert.size() == 24);
}

// Acceptance: the notices name Manifold and Clipper2 with their full licence texts.
JAGE_TEST(notices, manifold_and_clipper2_ship_their_licence_texts) {
    const std::string_view text = jage::core::third_party_notices();
    // LF bytes on every host (a text-mode write gave CRLF on Windows)
    JAGE_CHECK(text.find('\r') == std::string_view::npos);
    JAGE_CHECK(text.find("Manifold 3.5.4\nLicence: Apache-2.0") != std::string_view::npos);
    JAGE_CHECK(text.find("END OF TERMS AND CONDITIONS") != std::string_view::npos);
    JAGE_CHECK(text.find("Clipper2 ") != std::string_view::npos && text.find("Boost Software License - Version 1.0") != std::string_view::npos);
    JAGE_CHECK(text.find("Copyright (c) 2019 wi-re") != std::string_view::npos);
    bool manifold = false, clipper = false;
    for (const std::string_view n : jage::core::third_party_names()) { manifold |= n == "Manifold"; clipper |= n == "Clipper2"; }
    JAGE_CHECK(manifold && clipper);
}

// Acceptance: a closed mesh imports; open, non-manifold and degenerate meshes are refused with a named reason.
JAGE_TEST(join, shells_that_pass_through_each_other_become_one_and_every_triangle_keeps_its_mark) {
    const d::Mesh64 cube = unit_cube();
    const auto shell = [&](double x, double size, std::uint32_t mark) {  // with a number of its own at each vertex
        c::Shell s;
        s.stride = 4;
        for (std::size_t i = 0; i < cube.vert.size(); i += 3) {
            for (std::size_t k = 0; k < 3; ++k) s.values.push_back((k == 0 ? x : 0.1 * size) + size * cube.vert[i + k]);
            s.values.push_back(static_cast<double>(mark));
        }
        s.triangles = cube.tri;
        s.marks.assign(cube.tri.size() / 3, mark);
        return s;
    };
    const std::vector<c::Shell> two{shell(0, 1, 7), shell(0.6, 0.7, 9)};
    c::Shell out;
    std::string error;
    JAGE_CHECK(c::join(two, out, error) && out.marks.size() * 3 == out.triangles.size());
    std::map<std::uint32_t, std::uint32_t> root;
    for (std::size_t i = 0; i < out.same_from.size(); ++i) root[out.same_from[i]] = out.same_to[i];
    const auto place = [&](std::uint32_t v) {
        for (auto at = root.find(v); at != root.end(); at = root.find(v)) v = at->second;
        return v;
    };
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
    double volume = 0, faces[2] = {0, 0};
    for (std::size_t t = 0; t < out.marks.size(); ++t) {
        double p[3][3];
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t a = out.triangles[3 * t + k], b = out.triangles[3 * t + (k + 1) % 3];
            ++edges[{place(a), place(b)}];
            for (std::size_t x = 0; x < 3; ++x) p[k][x] = out.values[4 * place(a) + x];
            JAGE_CHECK(near(out.values[4 * a + 3], out.marks[t], 1e-9));  // a new edge gives each side its own shell's number
        }
        volume += (p[0][0] * (p[1][1] * p[2][2] - p[1][2] * p[2][1]) - p[0][1] * (p[1][0] * p[2][2] - p[1][2] * p[2][0]) + p[0][2] * (p[1][0] * p[2][1] - p[1][1] * p[2][0])) / 6;
        JAGE_CHECK(out.marks[t] == 7 || out.marks[t] == 9);
        ++faces[out.marks[t] == 9 ? 1 : 0];
    }
    for (const auto& [e, n] : edges) {  // closed: every edge has its way back
        const auto back = edges.find({e.second, e.first});
        JAGE_CHECK(back != edges.end() && back->second == n);
    }
    JAGE_CHECK(near(volume, 1 + 0.343 - 0.4 * 0.67 * 0.67, 1e-6) && faces[0] >= 12 && faces[1] >= 10);
    c::Shell open = shell(0, 1, 1);
    open.triangles.resize(open.triangles.size() - 3);
    open.marks.pop_back();
    JAGE_CHECK(!c::join(std::vector<c::Shell>{open, two[1]}, out, error) && !error.empty());
}

JAGE_TEST(solid, import_validates_and_names_the_failure) {
    c::Solid s;
    std::string error;
    JAGE_CHECK(c::Solid::from_mesh(cube_mesh(), s, error) && near(s.volume(), 1, 1e-12));
    c::Mesh open = cube_mesh();
    open.submeshes[0].resize(open.submeshes[0].size() - 3);
    JAGE_CHECK(!c::Solid::from_mesh(open, s, error) && error.starts_with("open edges: 3"));
    c::Mesh fin = cube_mesh();
    fin.positions.push_back({0.5f, 2, 0.5f});
    fin.submeshes[0].insert(fin.submeshes[0].end(), {7, 6, 8, 6, 7, 8});
    JAGE_CHECK(!c::Solid::from_mesh(fin, s, error) && error.starts_with("non-manifold edges"));
    c::Mesh flat = cube_mesh();
    flat.submeshes[0].insert(flat.submeshes[0].end(), {0, 0, 1});
    JAGE_CHECK(!c::Solid::from_mesh(flat, s, error) && error.starts_with("degenerate input"));
    JAGE_CHECK(!c::Solid::from_mesh(c::Mesh{}, s, error) && error == "degenerate input: no triangles");
}

// Acceptance: union, subtract and intersect of two unit boxes offset by 0.5.
JAGE_TEST(solid, boolean_volumes_of_two_offset_boxes) {
    const c::Solid a = c::Solid::box({1, 1, 1});
    const c::Solid b = c::Solid::box({1, 1, 1}).transformed(c::Mat4d::translation({0.5, 0, 0}));
    JAGE_CHECK(near(c::boolean(a, b, c::Op::Union).volume(), 1.5, 1e-9));
    JAGE_CHECK(near(c::boolean(a, b, c::Op::Subtract).volume(), 0.5, 1e-9));
    JAGE_CHECK(near(c::boolean(a, b, c::Op::Intersect).volume(), 0.5, 1e-9));
}

// Acceptance: the hull holds every point and is convex; disjoint boxes split in two; a plane trim halves a box.
JAGE_TEST(solid, hull_split_and_trim) {
    const std::vector<c::Vec3d> points = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.2, 0.2, 0.2}, {1, 1, 1}};
    c::Solid hull;
    std::string error;
    JAGE_CHECK(c::Solid::hull(points, hull, error));
    c::Mesh hm;
    JAGE_CHECK(hull.to_mesh(hm, error));
    std::vector<c::Vec3d> corners;
    for (const c::Vec3& p : hm.positions) corners.push_back({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)});
    JAGE_CHECK(behind_all_faces(hm, points) && behind_all_faces(hm, corners) && hull.genus() == 0);
    const c::Solid two = c::boolean(c::Solid::box({1, 1, 1}), c::Solid::box({1, 1, 1}).transformed(c::Mat4d::translation({3, 0, 0})), c::Op::Union);
    const std::vector<c::Solid> parts = two.decompose();
    JAGE_CHECK(parts.size() == 2 && near(parts[0].volume(), 1, 1e-12) && parts[0].bounds().min.x < parts[1].bounds().min.x);
    JAGE_CHECK(near(c::Solid::box({2, 2, 2}).trimmed({0, 1, 0}, 0).volume(), 4, 1e-12));
    c::Solid above, below;
    c::Solid::box({2, 2, 2}).split({1, 0, 0}, 0.5, above, below);
    JAGE_CHECK(near(above.volume() + below.volume(), 8, 1e-12) && (near(above.volume(), 2, 1e-12) || near(above.volume(), 6, 1e-12)));
}

// Acceptance: an operation runs on a job worker; the main thread only polls.
JAGE_TEST(solid, async_operation_runs_on_a_job_worker) {
    jage::jobs::start(4);
    c::Task t = c::submit([] { return c::boolean(c::Solid::sphere(1, 48), c::Solid::box({1, 3, 1}), c::Op::Subtract); }, "csg.test");
    while (!t.done()) {}
    JAGE_CHECK(t.ran_on_worker() != 0 && t.ran_on_worker() != ~0u);
    const c::Solid r = t.take();
    JAGE_CHECK(r.volume() > 0 && r.volume() < c::Solid::sphere(1, 48).volume());
    jage::jobs::stop();
}

// Acceptance: cut faces get UVs of the configured projection and unit tangents orthogonal to the normals; kept faces
// keep their source UVs bit for bit; kept faces stay in their submesh and cut faces land in the interior one.
JAGE_TEST(carve, cut_faces_project_uvs_and_take_the_interior_material) {
    const c::Solid wall = c::Solid::box({4, 2, 0.5}, 3);
    c::Mesh before;
    std::string error;
    JAGE_CHECK(wall.to_mesh(before, error));
    c::CutFaces cut;
    cut.projection = c::Projection::Box;
    cut.space = c::Space::World;
    cut.scale = 0.5f;
    cut.material = 7;
    const c::Mat4d to_world = c::Mat4d::translation({10, 0, 0});
    const c::Solid hole = c::carve(wall, c::Solid::box({1, 1, 1}).transformed(c::Mat4d::translation({0, 0, 0.5})), c::Op::Subtract, cut, to_world);
    c::Mesh m;
    JAGE_CHECK(hole.to_mesh(m, error));
    JAGE_CHECK(near(hole.volume(), 4 * 2 * 0.5 - 0.25, 1e-9));
    JAGE_CHECK(m.materials == std::vector<std::uint32_t>({3, 7}));
    if (m.submeshes.size() < 2) return;
    for (const std::uint32_t v : m.submeshes[1]) {
        const c::Vec3 p = m.positions[v], n = m.normals[v];
        const c::Vec4 t = m.tangents[v];
        JAGE_CHECK(near(static_cast<double>(std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z)), 1, 1e-5) && near(static_cast<double>(t.x * n.x + t.y * n.y + t.z * n.z), 0, 1e-5));
        const double wx = static_cast<double>(p.x) + 10, wy = static_cast<double>(p.y), wz = static_cast<double>(p.z);
        // the projection's axis rule: +z faces u = x, -z faces u = -x, +x faces u = -z, -x faces u = z; v = y; 0.5 m per unit
        if (std::fabs(n.z) > 0.9f) JAGE_CHECK(near(static_cast<double>(m.uv0[v].x), (n.z > 0 ? wx : -wx) / 0.5, 1e-4) && near(static_cast<double>(m.uv0[v].y), wy / 0.5, 1e-4));
        if (std::fabs(n.x) > 0.9f) JAGE_CHECK(near(static_cast<double>(m.uv0[v].x), (n.x > 0 ? -wz : wz) / 0.5, 1e-4));
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i < before.positions.size(); ++i)
        for (std::size_t j = 0; j < m.positions.size(); ++j)
            if (std::memcmp(&before.positions[i], &m.positions[j], sizeof(c::Vec3)) == 0 && std::memcmp(&before.normals[i], &m.normals[j], sizeof(c::Vec3)) == 0) {
                JAGE_CHECK(std::memcmp(&before.uv0[i], &m.uv0[j], sizeof(c::Vec2)) == 0);
                ++kept;
            }
    JAGE_CHECK(kept == before.positions.size());
}

// Acceptance: the same inputs give a byte-identical mesh on repeated runs.
JAGE_TEST(carve, repeated_runs_are_byte_identical) {
    auto run = [] {
        c::Solid s = c::Solid::box({4, 3, 1});
        c::CutFaces cut;
        cut.material = 1;
        for (int i = 0; i < 8; ++i) s = c::carve(s, c::Solid::sphere(0.4, 20).transformed(c::Mat4d::translation({-1.5 + 0.4 * i, 0.3 * (i % 3) - 0.3, 0.45})), c::Op::Subtract, cut, c::Mat4d::identity());
        c::Mesh m;
        std::string error;
        (void)s.to_mesh(m, error);
        return m.hash();
    };
    const std::uint64_t a = run(), b = run();
    JAGE_CHECK(a == b && a != 0);
}

// Acceptance: the JSON tree of the CLI and the agents gives the solid the C++ calls give; a bad node names itself.
JAGE_TEST(tree, json_tree_equals_the_calls) {
    jage::core::json::Value tree;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"({"subtract": [{"box": [2, 2, 2]}, {"cylinder": [3, 0.5], "segments": 16, "rotate": [0.70710678, 0, 0, 0.70710678], "material": 2}]})", tree, pe));
    c::Solid s;
    std::string error;
    JAGE_CHECK(c::solid_from_json(tree, s, error));
    const c::Solid direct = c::boolean(c::Solid::box({2, 2, 2}), c::Solid::cylinder(3, 0.5, 16, 2).transformed(c::Mat4d::trs({0, 0, 0}, {0.70710678f, 0, 0, 0.70710678f}, {1, 1, 1})), c::Op::Subtract);
    c::Mesh a, b;
    JAGE_CHECK(s.to_mesh(a, error) && direct.to_mesh(b, error) && a.hash() == b.hash() && a.materials == std::vector<std::uint32_t>({0, 2}));
    JAGE_CHECK(jage::core::json::parse(R"({"teapot": 1})", tree, pe) && !c::solid_from_json(tree, s, error) && error.starts_with("a node is box"));
}

namespace {

namespace e = jage::ecs;

e::Entity make_body(e::World& w, c::CsgShape source, float density = 0, c::CsgColliderMode collider = c::CsgColliderMode::Exact, c::CsgWhenEmpty when_empty = c::CsgWhenEmpty::Destroy) {
    c::link_csg_components();
    const e::Entity b = w.create<jage::scene::Transform, c::CsgBody>();
    c::CsgBody& body = *w.get<c::CsgBody>(b);
    body.source = source;
    body.density = density;
    body.collider = collider;
    body.when_empty = when_empty;
    body.material.id = 0xA1;
    body.interior_material.id = 0xB2;
    return b;
}
c::CsgShape box_shape(float x, float y, float z) { c::CsgShape s; s.kind = c::CsgShapeKind::Box; s.size = {x, y, z}; return s; }
std::size_t render_count(e::World& w, e::Entity body) {
    std::size_t n = 0;
    for (const auto& [entity, mesh] : c::render_meshes(w)) n += entity == body ? 1 : 0;
    return n;
}

}  // namespace

JAGE_TEST(body, a_carved_sphere_faces_the_opening) {
    e::World w;
    const e::Entity b = make_body(w, box_shape(4, 2, 4));
    c::update(w, true);
    const c::CsgShape tool{c::CsgShapeKind::Sphere, {2, 2, 2}, 16, {}};
    JAGE_CHECK(c::carve(w, b, c::CsgOp::Subtract, tool, c::Mat4d::translation({0, 0.875, 0})) == 1);
    c::update(w, true);
    const c::Mesh* m = c::body_mesh(w, b);
    JAGE_CHECK(m != nullptr && m->materials == std::vector<std::uint32_t>({0, 1}));
    if (m != nullptr && m->submeshes.size() == 2) {
        std::size_t wrong = 0;
        for (const auto i : m->submeshes[1]) {
            const c::Vec3 p = m->positions[i], n = m->normals[i];
            if (!(p.x * n.x + (p.y - 0.875f) * n.y + p.z * n.z < 0)) ++wrong;
        }
        std::printf("    carved sphere: %zu of %zu normals away from the centre\n", wrong, m->submeshes[1].size());
        JAGE_CHECK(!m->submeshes[1].empty() && wrong == 0);
    }
    c::release(w);
}

// Acceptance: ten subtracts leave the volume the shapes say; reset restores the source volume exactly.
JAGE_TEST(body, ten_subtracts_then_reset) {
    e::World w;
    const e::Entity b = make_body(w, box_shape(4, 2, 1));
    c::update(w, true);
    const double source = static_cast<double>(w.get<c::CsgBody>(b)->volume);
    for (int i = 0; i < 10; ++i) JAGE_CHECK(c::carve(w, b, c::CsgOp::Subtract, box_shape(0.2f, 0.2f, 0.2f), c::Mat4d::translation({-1.8 + 0.4 * i, 0, 0.5})) == static_cast<std::uint32_t>(i + 1));
    c::update(w, true);
    const c::CsgBody& body = *w.get<c::CsgBody>(b);
    JAGE_CHECK(body.sequence == 10 && near(static_cast<double>(body.volume), 8 - 10 * 0.2 * 0.2 * 0.1, 1e-5));
    c::reset(w, b);
    c::update(w, true);
    JAGE_CHECK(w.get<c::CsgBody>(b)->volume == static_cast<float>(source) && w.get<c::CsgBody>(b)->sequence == 0 && c::operations(w, b).empty());
    c::release(w);
}

// Bug: the body tables were keyed by the world's address and never released with the world, so a world built at a destroyed one's address took its bodies.
JAGE_TEST(body, a_world_built_at_a_destroyed_worlds_address_starts_without_its_bodies) {
    alignas(e::World) unsigned char storage[sizeof(e::World)];
    e::World* first = new (storage) e::World;
    const e::Entity b = make_body(*first, box_shape(4, 2, 1));
    c::update(*first, true);
    JAGE_CHECK(c::carve(*first, b, c::CsgOp::Subtract, box_shape(0.2f, 0.2f, 0.2f), c::Mat4d::translation({0, 0, 0.5})) == 1);
    c::update(*first, true);
    JAGE_CHECK(c::operations(*first, b).size() == 1 && c::body_mesh(*first, b, nullptr) != nullptr);
    first->~World();
    e::World* second = new (storage) e::World;
    const e::Entity again = make_body(*second, box_shape(4, 2, 1));
    JAGE_CHECK(again.id() == b.id());
    JAGE_CHECK(c::operations(*second, again).empty() && c::body_mesh(*second, again, nullptr) == nullptr);
    c::update(*second, true);
    JAGE_CHECK(second->get<c::CsgBody>(again)->sequence == 0 && c::operations(*second, again).empty() && c::body_mesh(*second, again, nullptr) != nullptr);
    second->~World();
}

// Acceptance: Exact gives the result's triangles, Convex hulls whose union covers the result, Keep leaves the collider.
JAGE_TEST(body, collider_modes) {
    e::World w;
    const e::Entity exact = make_body(w, box_shape(4, 2, 1), 0, c::CsgColliderMode::Exact);
    const e::Entity convex = make_body(w, box_shape(4, 2, 1), 0, c::CsgColliderMode::Convex);
    const e::Entity keep = make_body(w, box_shape(4, 2, 1), 0, c::CsgColliderMode::Keep);
    c::update(w, true);
    const std::uint64_t keep_version = c::body_collider(w, keep)->version;
    for (const e::Entity b : {exact, convex, keep}) (void)c::carve(w, b, c::CsgOp::Subtract, box_shape(0.5f, 3, 3), c::Mat4d::identity());
    c::update(w, true);
    const c::Mesh& m = *c::body_mesh(w, exact);
    JAGE_CHECK(c::body_collider(w, exact)->indices.size() == m.triangle_count() * 3 && c::body_collider(w, exact)->vertices.size() == m.positions.size());
    const c::ColliderShapes& hulls = *c::body_collider(w, convex);
    JAGE_CHECK(hulls.mode == c::CsgColliderMode::Convex && hulls.hulls.size() == 2);
    std::vector<c::Solid> solids;
    for (const std::vector<c::Vec3>& h : hulls.hulls) {
        std::vector<c::Vec3d> pts;
        for (const c::Vec3& p : h) pts.push_back({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)});
        c::Solid s;
        std::string error;
        JAGE_CHECK(c::Solid::hull(pts, s, error));
        solids.push_back(s);
    }
    c::Solid result;
    std::string error;
    JAGE_CHECK(c::Solid::from_mesh(m, result, error));
    JAGE_CHECK(near(c::boolean(result, c::batch(solids, c::Op::Union), c::Op::Subtract).volume(), 0, 1e-9));
    JAGE_CHECK(c::body_collider(w, keep)->version == keep_version && c::body_collider(w, keep)->indices.size() == 36);
    c::release(w);
}

// Acceptance: the mass follows the remaining volume.
JAGE_TEST(body, mass_scales_with_volume) {
    e::World w;
    const e::Entity b = make_body(w, box_shape(2, 2, 2), 500);
    c::update(w, true);
    const float before = w.get<c::CsgBody>(b)->mass;
    (void)c::carve(w, b, c::CsgOp::Subtract, box_shape(1, 3, 3), c::Mat4d::translation({0.5, 0, 0}));
    c::update(w, true);
    const c::CsgBody& body = *w.get<c::CsgBody>(b);
    JAGE_CHECK(near(static_cast<double>(before), 4000, 1e-3) && near(static_cast<double>(body.mass), static_cast<double>(before) * static_cast<double>(body.volume) / 8, 1e-3) && near(static_cast<double>(body.mass), 2000, 1e-3));
    c::release(w);
}

// Acceptance: carving everything applies the when-empty policy and raises CsgEmptied.
JAGE_TEST(body, when_empty_policy) {
    e::World w;
    const e::Entity destroy = make_body(w, box_shape(1, 1, 1), 0, c::CsgColliderMode::Exact, c::CsgWhenEmpty::Destroy);
    const e::Entity disable = make_body(w, box_shape(1, 1, 1), 0, c::CsgColliderMode::Exact, c::CsgWhenEmpty::Disable);
    const e::Entity keep = make_body(w, box_shape(1, 1, 1), 0, c::CsgColliderMode::Exact, c::CsgWhenEmpty::Keep);
    c::update(w, true);
    (void)c::take_events(w);
    for (const e::Entity b : {destroy, disable, keep}) (void)c::carve(w, b, c::CsgOp::Subtract, box_shape(2, 2, 2), c::Mat4d::identity());
    c::update(w, true);
    JAGE_CHECK(!w.alive(destroy) && w.alive(disable) && !w.enabled(disable) && w.alive(keep) && w.enabled(keep) && w.get<c::CsgBody>(keep)->volume == 0);
    std::size_t emptied = 0;
    for (const c::BodyEvent& ev : c::take_events(w)) if (ev.kind == c::BodyEvent::Kind::Emptied) { ++emptied; JAGE_CHECK(ev.sequence == 1); }
    JAGE_CHECK(emptied == 3);
    c::release(w);
}

// Bug: a body whose entity was disabled went on applying its operations, raising its events and keeping its mesh in the render table.
JAGE_TEST(body, a_disabled_body_applies_nothing_and_draws_nothing_until_it_is_enabled_again) {
    e::World w;
    const e::Entity b = make_body(w, box_shape(4, 1, 1));
    c::update(w, true);
    JAGE_CHECK(render_count(w, b) == 1);
    (void)c::take_events(w);
    w.set_enabled(b, false);
    (void)c::carve(w, b, c::CsgOp::Subtract, box_shape(0.5f, 0.5f, 3), c::Mat4d::identity());
    c::update(w, true);
    JAGE_CHECK(render_count(w, b) == 0 && w.get<c::CsgBody>(b)->sequence == 0 && near(static_cast<double>(w.get<c::CsgBody>(b)->volume), 4, 1e-9) && c::take_events(w).empty());
    w.set_enabled(b, true);
    c::update(w, true);
    JAGE_CHECK(render_count(w, b) == 1 && w.get<c::CsgBody>(b)->sequence == 1 && near(static_cast<double>(w.get<c::CsgBody>(b)->volume), 3.75, 1e-9));
    JAGE_CHECK(c::take_events(w).size() == 1);
    c::release(w);
}

// Acceptance: carved and split events carry the operation's sequence number; cut faces draw with the interior material.
JAGE_TEST(body, events_and_interior_material) {
    e::World w;
    const e::Entity b = make_body(w, box_shape(4, 1, 1));
    c::update(w, true);
    (void)c::take_events(w);
    (void)c::carve(w, b, c::CsgOp::Subtract, box_shape(0.2f, 0.2f, 0.2f), c::Mat4d::translation({1, 0, 0.5}));
    c::update(w, true);
    (void)c::carve(w, b, c::CsgOp::Subtract, box_shape(0.5f, 3, 3), c::Mat4d::identity());
    c::update(w, true);
    const std::vector<c::BodyEvent> events = c::take_events(w);
    JAGE_CHECK(events.size() == 3);
    JAGE_CHECK(events[0].kind == c::BodyEvent::Kind::Carved && events[0].sequence == 1 && near(static_cast<double>(events[0].removed), 0.004, 1e-6));
    JAGE_CHECK(events[1].kind == c::BodyEvent::Kind::Carved && events[1].sequence == 2 && events[2].kind == c::BodyEvent::Kind::Split && events[2].sequence == 2 && events[2].parts == 2);
    for (const auto& [entity, r] : c::render_meshes(w))
        if (entity == b) JAGE_CHECK(r.mesh->materials == std::vector<std::uint32_t>({0, 1}) && r.materials.size() == 2 && r.materials[0] == 0xA1 && r.materials[1] == 0xB2);
    c::release(w);
}

// Determinism: a fixed carve sequence gives one mesh hash on macOS arm64, Linux x86-64 and Windows.
JAGE_TEST(body, carve_hash_is_the_same_on_every_platform) {
    struct Pinned { c::CsgUvLayout layout; std::uint64_t hash; };
    for (const Pinned& want : {Pinned{c::CsgUvLayout::Legacy, 0xbf9efad57473b189ull}, Pinned{c::CsgUvLayout::Upright, 0xae687c7e3033499cull}}) {
        e::World w;
        const e::Entity b = make_body(w, box_shape(4, 3, 1));
        w.get<c::CsgBody>(b)->uv_layout = want.layout;
        c::update(w, true);
        const c::Vec4 rotations[3] = {{0, 0, 0, 1}, {0.0995037f, 0, 0, 0.9950372f}, {0.1961161f, 0, 0, 0.9805807f}};
        for (int i = 0; i < 12; ++i) {
            c::CsgShape tool;
            tool.kind = i % 3 == 0 ? c::CsgShapeKind::Sphere : i % 3 == 1 ? c::CsgShapeKind::Cylinder : c::CsgShapeKind::Box;
            tool.size = {0.5f, 0.7f, 0.4f};
            (void)c::carve(w, b, c::CsgOp::Subtract, tool, c::Mat4d::trs({-1.6 + 0.3 * i, 0.25 * (i % 4) - 0.4, 0.5}, rotations[i % 3], {1, 1, 1}));
        }
        c::update(w, true);
        const std::uint64_t h = c::result_hash(w, b);
        std::printf("    carve hash %016llx\n", static_cast<unsigned long long>(h));
        JAGE_CHECK(h == want.hash);
        c::release(w);
    }
}

// Bug (review): a world's CSG tables outlived its Simulation, so a later world at the same address inherited them.
JAGE_TEST(body, the_tables_go_with_the_simulation) {
    e::World w;
    std::uint64_t token = 0;
    {
        jage::sim::Simulation sim(w, 30);
        const e::Entity b = make_body(w, box_shape(1, 1, 1));
        (void)b;
        c::update(w, true);
        token = c::render_token(w);
        JAGE_CHECK(c::render_token_alive(token));
    }
    JAGE_CHECK(!c::render_token_alive(token));
}
