// Pictures on made shapes (manual 34, "Pictures on faces"): how they stand, where they start and what an older file keeps.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/csg/csg.hpp"
#include "jage/csg/snapshot.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/test/test.hpp"

namespace c = jage::csg;
namespace e = jage::ecs;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

constexpr c::CsgBrushShape kShapes[] = {c::CsgBrushShape::Box,   c::CsgBrushShape::Cylinder, c::CsgBrushShape::Sphere, c::CsgBrushShape::Cone,
                                        c::CsgBrushShape::Wedge, c::CsgBrushShape::Stairs,   c::CsgBrushShape::Polygon};

bool close(double a, double b, double eps = 1e-5) { return std::fabs(a - b) <= eps; }
c::Vec3d wide(const c::Vec3& v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
c::Vec3d minus(const c::Vec3d& a, const c::Vec3d& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
c::Vec3d times(const c::Vec3d& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(const c::Vec3d& a, const c::Vec3d& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
c::Vec3d cross(const c::Vec3d& a, const c::Vec3d& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double length(const c::Vec3d& a) { return std::sqrt(dot(a, a)); }

// Where the picture of a triangle goes right and up, by its corners and their UVs alone; false for a sliver.
struct Laid { c::Vec3d right, up, normal; };
bool laid_on(const c::Mesh& m, const std::uint32_t* corner, Laid& out) {
    const c::Vec3d a = wide(m.positions[corner[0]]), u = minus(wide(m.positions[corner[1]]), a), v = minus(wide(m.positions[corner[2]]), a);
    const c::Vec2 t0 = m.uv0[corner[0]], t1 = m.uv0[corner[1]], t2 = m.uv0[corner[2]];
    const double x1 = static_cast<double>(t1.x - t0.x), y1 = static_cast<double>(t1.y - t0.y), x2 = static_cast<double>(t2.x - t0.x), y2 = static_cast<double>(t2.y - t0.y);
    const double det = x1 * y2 - x2 * y1;
    const c::Vec3d n = cross(u, v);
    if (length(n) < 1e-4 || std::fabs(det) < 1e-4) return false;
    out.right = times(minus(times(u, y2), times(v, y1)), 1 / det);
    out.up = times(minus(times(v, x1), times(u, x2)), -1 / det);
    out.normal = times(n, 1 / length(n));
    return true;
}

// Every picture of the slot reads from left to right, stands on its feet on a side and turns its top away on a floor, with an imported board's tangents.
void stands(const std::string& name, const c::Mesh& m, std::uint32_t slot) {
    std::size_t seen = 0, mirrored = 0, fallen = 0, tangents = 0;
    for (std::size_t s = 0; s < m.submeshes.size(); ++s) {
        if (m.materials[s] != slot) continue;
        for (std::size_t t = 0; t + 2 < m.submeshes[s].size(); t += 3) {
            Laid l;
            const std::uint32_t* const corner = &m.submeshes[s][t];
            if (!laid_on(m, corner, l)) continue;
            ++seen;
            if (!(dot(cross(l.right, l.up), l.normal) > 0)) ++mirrored;
            if (std::fabs(l.normal.y) < 0.45 && !(l.up.y > 0)) ++fallen;
            if (std::fabs(l.normal.y) > 0.9999 && !((l.normal.y > 0 ? -l.up.z : l.up.z) > 0)) ++fallen;
            for (int k = 0; k < 3; ++k) if (!(m.tangents[corner[k]].w > 0)) ++tangents;
        }
    }
    const std::string line = name + ": of " + std::to_string(seen) + " triangles " + std::to_string(mirrored) + " mirrored, " + std::to_string(fallen) + " fallen, " + std::to_string(tangents) + " tangents of the other hand";
    if (seen == 0 || mirrored + fallen + tangents != 0) std::printf("    %s\n", line.c_str());
    jage::test::check(seen != 0 && mirrored + fallen + tangents == 0, line);
}

c::CsgBrush shape_of(c::CsgBrushShape shape, float x, float y, float z) {
    c::CsgBrush b;
    b.shape = shape;
    b.size = {x, y, z};
    b.steps = 4;
    b.points.resize(6);
    const float outline[6][2] = {{-x / 2, -z / 2}, {x / 2, -z / 2}, {x / 2, 0}, {0, 0}, {0, z / 2}, {-x / 2, z / 2}};
    for (std::size_t i = 0; i < 6; ++i) b.points[i] = {outline[i][0], outline[i][1]};
    return b;
}
std::string name_of(c::CsgBrushShape shape, c::CsgUv projection, c::CsgUvSpace space) {
    static const char* const shapes[] = {"box", "cylinder", "sphere", "cone", "wedge", "stairs", "polygon"};
    static const char* const projections[] = {"shape", "box", "triplanar"};
    return std::string(shapes[static_cast<std::size_t>(std::find(std::begin(kShapes), std::end(kShapes), shape) - std::begin(kShapes))]) + ", " + projections[static_cast<std::size_t>(projection)] + (space == c::CsgUvSpace::World ? ", world" : ", object");
}

j::Value parse(std::string_view text) { j::Value v; j::ParseError why; JAGE_CHECK(j::parse(text, v, why)); return v; }
std::string hex(std::uint64_t v) { char t[24]; std::snprintf(t, sizeof t, "%016llx", static_cast<unsigned long long>(v)); return t; }

}  // namespace

// Acceptance: a picture on a side of a made shape is upright and unmirrored for every projection, on the outside and in what a brush cuts.
JAGE_TEST(pictures, a_picture_stands_upright_on_every_made_shape_and_in_its_cuts) {
    std::string error;
    for (const c::CsgBrushShape shape : kShapes)
        for (const c::CsgUv projection : {c::CsgUv::Shape, c::CsgUv::Box, c::CsgUv::Triplanar})
            for (const c::CsgUvSpace space : {c::CsgUvSpace::Object, c::CsgUvSpace::World})
                for (const bool cut : {false, true}) {
                    c::CsgTree tree;
                    tree.root.combine = true;
                    if (cut) tree.root.children.emplace_back().brush.size = {8, 8, 8};
                    c::CsgNode& tool = tree.root.children.emplace_back();
                    tool.brush = shape_of(shape, 2, 1.5f, 2);
                    tool.operation = tool.brush.operation = cut ? c::CsgBrushOp::Subtract : c::CsgBrushOp::Add;
                    tool.local = tool.world = c::Mat4d::trs({0.5, 0.25, -0.5}, {0, 0.2588190f, 0, 0.9659258f}, {1, 1, 1});
                    tool.brush.faces.resize(c::face_count(shape));
                    for (c::CsgFace& face : tool.brush.faces) { face.material = 1; face.projection = projection; face.space = space; }
                    c::Mesh m;
                    if (!c::combine_mesh(tree, c::evaluate(tree), m, error)) { jage::test::check(false, error); continue; }
                    stands(name_of(shape, projection, space) + (cut ? ", cut" : ", outside"), m, 1);
                }
    // a brush cut out of a brush that cuts looks outwards again
    c::CsgTree tree;
    tree.root.brush.size = {8, 8, 8};
    c::CsgNode hollow, island;
    hollow.operation = hollow.brush.operation = island.operation = island.brush.operation = c::CsgBrushOp::Subtract;
    hollow.brush.size = {4, 4, 4};
    island.brush.size = {1, 1, 1};
    for (c::CsgNode* n : {&hollow, &island}) n->brush.faces.resize(6);
    for (c::CsgFace& face : hollow.brush.faces) face.material = 1;
    for (c::CsgFace& face : island.brush.faces) face.material = 2;
    hollow.children.push_back(island);
    tree.root.children.push_back(hollow);
    c::Mesh m;
    JAGE_CHECK(c::combine_mesh(tree, c::evaluate(tree), m, error));
    stands("hollow", m, 1);
    stands("island in the hollow", m, 2);
}

// Acceptance: a picture starts in the lower left corner of the shape and holds one copy per metre, so a cube of 1 m shows it once on each side.
JAGE_TEST(pictures, a_picture_starts_in_the_lower_left_corner_and_repeats_by_the_metre) {
    struct Side { c::Vec3d normal, right, up; };
    const Side sides[6] = {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}}, {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}},
                           {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}, {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}};
    const auto extent = [](const c::Vec3d& size, const c::Vec3d& axis) { return std::fabs(dot(size, axis)); };
    std::string error;
    struct Case { c::CsgBrushShape shape; c::Vec3d size; float scale; c::Vec2 offset; };
    const Case cases[] = {{c::CsgBrushShape::Box, {1, 1, 1}, 1, {0, 0}},    {c::CsgBrushShape::Box, {2, 1, 3}, 1, {0, 0}},     {c::CsgBrushShape::Box, {2, 1, 3}, 0.5f, {0.25f, 0.125f}},
                          {c::CsgBrushShape::Stairs, {2, 1, 2}, 1, {0, 0}}, {c::CsgBrushShape::Polygon, {2, 1, 2}, 1, {0, 0}}, {c::CsgBrushShape::Wedge, {2, 1, 3}, 1, {0, 0}},
                          {c::CsgBrushShape::Cylinder, {2, 1, 2}, 1, {0, 0}}};
    for (const Case& k : cases)
        for (const c::CsgUv projection : {c::CsgUv::Shape, c::CsgUv::Box}) {
            c::CsgBrush b = shape_of(k.shape, static_cast<float>(k.size.x), static_cast<float>(k.size.y), static_cast<float>(k.size.z));
            c::CsgFace face;
            face.projection = projection;
            face.scale = k.scale;
            face.offset = {k.offset.x, k.offset.y};
            c::Mesh m;
            JAGE_CHECK(c::brush_mesh(b, face, c::Mat4d::identity(), m, error));
            for (const Side& side : sides) {
                if (k.shape == c::CsgBrushShape::Cylinder && side.normal.y == 0) continue;  // the way around has no corner
                double left = 1e9, right = -1e9, top = 1e9, bottom = -1e9;
                for (const std::vector<std::uint32_t>& sm : m.submeshes)
                    for (std::size_t t = 0; t + 2 < sm.size(); t += 3) {
                        Laid l;
                        if (!laid_on(m, &sm[t], l) || dot(l.normal, side.normal) < 0.9999) continue;
                        for (std::size_t i = 0; i < 3; ++i) {
                            const c::Vec2 uv = m.uv0[sm[t + i]];
                            left = std::min(left, static_cast<double>(uv.x));
                            right = std::max(right, static_cast<double>(uv.x));
                            top = std::min(top, static_cast<double>(uv.y));
                            bottom = std::max(bottom, static_cast<double>(uv.y));
                        }
                    }
                if (left > 1e8) continue;  // a wedge has no back at the thin end
                const double scale = static_cast<double>(k.scale), x = static_cast<double>(k.offset.x), y = static_cast<double>(k.offset.y);
                const bool good = close(left, x) && close(right, x + extent(k.size, side.right) / scale) && close(bottom, 1 + y) && close(top, 1 + y - extent(k.size, side.up) / scale);
                char line[200];
                std::snprintf(line, sizeof line, "%s, side %g %g %g: u %.3f to %.3f, v %.3f to %.3f", name_of(k.shape, projection, c::CsgUvSpace::Object).c_str(), side.normal.x, side.normal.y, side.normal.z, left, right, top, bottom);
                if (!good) std::printf("    %s\n", line);
                jage::test::check(good, line);
            }
        }
    // in world space the start is the world's origin, so neighbours share one picture
    c::CsgFace world;
    world.projection = c::CsgUv::Box;
    world.space = c::CsgUvSpace::World;
    c::Mesh m;
    const c::Vec3d at{10.5, 5, -3};
    JAGE_CHECK(c::brush_mesh(shape_of(c::CsgBrushShape::Box, 2, 1, 3), world, c::Mat4d::translation(at), m, error));
    std::size_t off = 0;
    for (std::size_t i = 0; i < m.positions.size(); ++i) {
        const c::Vec3d q{static_cast<double>(m.positions[i].x) + at.x, static_cast<double>(m.positions[i].y) + at.y, static_cast<double>(m.positions[i].z) + at.z};
        for (const Side& side : sides)
            if (dot(wide(m.normals[i]), side.normal) > 0.9999 && !(close(static_cast<double>(m.uv0[i].x), dot(q, side.right)) && close(static_cast<double>(m.uv0[i].y), 1 - dot(q, side.up)))) ++off;
    }
    JAGE_CHECK(!m.positions.empty() && off == 0);
}

// Acceptance: the shapes a game makes at run time, their own faces and what is carved out of them.
JAGE_TEST(pictures, a_carved_body_shows_upright_pictures_on_its_own_and_on_its_cut_faces) {
    c::link_csg_components();
    struct Kind { c::CsgShapeKind kind; const char* name; };
    constexpr Kind kinds[] = {{c::CsgShapeKind::Box, "box"}, {c::CsgShapeKind::Sphere, "sphere"}, {c::CsgShapeKind::Cylinder, "cylinder"}, {c::CsgShapeKind::Cone, "cone"}};
    for (const auto& [kind, kind_name] : kinds)
        for (const c::CsgProjection projection : {c::CsgProjection::Box, c::CsgProjection::Triplanar})
            for (const c::CsgSpace space : {c::CsgSpace::Object, c::CsgSpace::World}) {
                e::World w;
                const e::Entity made = w.create<sc::Transform, c::CsgBody>();
                c::CsgBody& body = *w.get<c::CsgBody>(made);
                body.source = {kind, {4, 2, 4}, 24, {}};
                body.projection = projection;
                body.uv_space = space;
                c::update(w, true);
                (void)c::carve(w, made, c::CsgOp::Subtract, {c::CsgShapeKind::Box, {1, 1, 1}, 24, {}}, c::Mat4d::translation({0.25, 0, 0.125}));
                c::update(w, true);
                const c::Mesh* m = c::body_mesh(w, made);
                JAGE_CHECK(m != nullptr);
                if (m == nullptr) continue;
                const std::string name = std::string("a body, ") + kind_name + (projection == c::CsgProjection::Triplanar ? ", triplanar" : ", box") + (space == c::CsgSpace::World ? ", world" : ", object");
                stands(name + ", its own faces", *m, 0);
                stands(name + ", its cut faces", *m, 1);
                if (kind != c::CsgShapeKind::Box) { c::release(w); continue; }
                std::size_t off = 0, seen = 0;
                const c::Vec3d low = space == c::CsgSpace::World ? c::Vec3d{0, 0, 0} : c::Vec3d{-2, -1, -2};
                for (std::size_t i = 0; i < m->positions.size(); ++i) {
                    if (!(m->normals[i].z > 0.999f) || m->positions[i].z > 1.9f) continue;  // the back wall of the opening
                    ++seen;
                    if (!close(static_cast<double>(m->uv0[i].x), static_cast<double>(m->positions[i].x) - low.x) || !close(static_cast<double>(m->uv0[i].y), 1 - (static_cast<double>(m->positions[i].y) - low.y))) ++off;
                }
                jage::test::check(seen != 0 && off == 0, name + ": " + std::to_string(off) + " of " + std::to_string(seen) + " corners of the cut start elsewhere");
                c::release(w);
            }
}

namespace {

// What a scene of the first version held: components without "$v", every brush shape, every projection and a body.
void old_scene(sc::Document& d) {
    const auto made = [&](const char* name, sc::LocalId parent, const char* type, std::string_view text, std::string_view position) {
        sc::Entity& entity = d.create(name, parent);
        entity.components["Transform"] = parse("{\"position\": " + std::string(position) + ", \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}");
        entity.components[type] = parse(text);
        return entity.id;
    };
    const sc::LocalId root = made("Greybox", {}, "CsgCombine", R"({"operation": "Add", "smoothing_angle": 30.0, "uv": {"material": 0, "projection": "Shape", "space": "Object", "scale": 1.0, "offset": [0.0, 0.0]}})", "[1.0, 0.0, 2.0]");
    (void)made("Box", root, "CsgBrush", R"({"shape": "Box", "size": [6.0, 2.0, 4.0], "faces": [{"material": 1}, {}, {"projection": "Box", "scale": 0.5, "offset": [0.25, 0.125]}]})", "[0.0, 0.0, 0.0]");
    (void)made("Hole", root, "CsgBrush", R"({"shape": "Cylinder", "operation": "Subtract", "size": [1.0, 3.0, 1.0], "segments": 16})", "[-1.0, 0.0, 0.0]");
    (void)made("Dent", root, "CsgBrush", R"({"shape": "Sphere", "operation": "Subtract", "size": [1.0, 1.0, 1.0], "segments": 12, "faces": [{"material": 2, "projection": "Triplanar", "space": "World"}]})", "[1.0, 1.0, 0.0]");
    (void)made("Ramp", root, "CsgBrush", R"({"shape": "Wedge", "size": [2.0, 1.0, 2.0]})", "[5.0, -1.0, 0.0]");
    (void)made("Steps", root, "CsgBrush", R"({"shape": "Stairs", "size": [1.0, 1.0, 2.0], "steps": 4})", "[-4.0, -1.0, 0.0]");
    (void)made("Peak", root, "CsgBrush", R"({"shape": "Cone", "size": [1.0, 1.5, 1.0], "segments": 12})", "[2.0, 1.5, 1.0]");
    (void)made("Slab", root, "CsgBrush", R"({"shape": "Polygon", "size": [2.0, 0.5, 2.0], "points": [[-1.0, -1.0], [1.0, -1.0], [0.0, 1.0]]})", "[0.0, 3.0, 0.0]");
    (void)made("Wall", {}, "CsgBody", R"({"source": {"kind": "Cylinder", "size": [3.0, 2.0, 3.0], "segments": 20}, "uv_scale": 0.5, "uv_space": "World"})", "[0.0, 0.0, 9.0]");
}

struct Shown { std::uint64_t greybox = 0, wall = 0; };
Shown shown(const sc::Document& d) {
    Shown out;
    e::World w;
    JAGE_CHECK(sc::instantiate(d, w).issues.empty());
    (void)c::update_combines(w, true);
    c::update(w, true);
    for (const auto& [entity, mesh] : c::render_meshes(w)) {
        if (!w.has<c::CsgBody>(entity)) { out.greybox = mesh.mesh->hash(); continue; }
        (void)c::carve(w, entity, c::CsgOp::Subtract, {c::CsgShapeKind::Sphere, {1, 1, 1}, 12, {}}, c::Mat4d::translation({0.25, 0.5, 1.25}));
    }
    c::update(w, true);
    for (const auto& [entity, mesh] : c::render_meshes(w)) if (w.has<c::CsgBody>(entity)) out.wall = mesh.mesh->hash();
    c::release_combines(w);
    c::release(w);
    return out;
}

}  // namespace

// Acceptance: a scene from before the layout draws the same bytes as then, unchanged on disk, and still after an edit was saved and loaded.
JAGE_TEST(pictures, a_scene_from_before_keeps_its_pictures_loaded_saved_and_loaded_again) {
    constexpr std::uint64_t kGreybox = 0x4541f15353091878ull, kWall = 0xd62693ba453f031cull;  // the hashes of the build before the layout
    sc::link_builtin_components();
    c::link_csg_components();
    c::link_csg_brushes();
    const jage::test::TempDir dir("csg-scene-from-before");
    const std::string folder = p::join(dir.path(), "old");
    std::vector<sc::Issue> issues;
    {
        sc::Document d;
        old_scene(d);
        JAGE_CHECK(d.save(folder, issues));
    }
    const auto texts = [&] {
        std::string all;
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(p::join(folder, "objects"), files));
        std::ranges::sort(files, {}, &p::FileInfo::name);
        for (const p::FileInfo& f : files) { std::string text; JAGE_CHECK(p::read_text(p::join(folder, "objects/" + f.name), text)); all += text; }
        return all;
    };
    const std::string filed = texts();
    JAGE_CHECK(!filed.empty() && filed.find("$v") == std::string::npos && filed.find("uv_layout") == std::string::npos);
    sc::Document d;
    JAGE_CHECK(d.load(folder, issues));
    const Shown loaded = shown(d);
    std::printf("    a scene from before: greybox %s, wall %s\n", hex(loaded.greybox).c_str(), hex(loaded.wall).c_str());
    JAGE_CHECK(loaded.greybox == kGreybox);
    JAGE_CHECK(loaded.wall == kWall);
    JAGE_CHECK(d.save() && texts() == filed);
    // an edit writes the component in today's version, with the layout it had
    for (const char* name : {"Greybox", "Wall"}) {
        const sc::Entity* const entity = d.find_name(name);
        JAGE_CHECK(entity != nullptr);
        if (entity == nullptr) return;
        const bool wall = std::string_view(name) == "Wall";
        JAGE_CHECK(sc::apply(d, sc::cmd_set_property(entity->id, wall ? "CsgBody" : "CsgCombine", wall ? "min_volume" : "bake_path", wall ? j::Value(0.002) : j::Value("csg/old.glb"))).ok);
    }
    JAGE_CHECK(d.save() && texts() != filed);
    sc::Document again;
    JAGE_CHECK(again.load(folder, issues));
    const Shown after = shown(again);
    JAGE_CHECK(after.greybox == loaded.greybox && after.wall == loaded.wall);
}

// Acceptance: a snapshot section of the first version, which names none, brings the pictures back it had.
JAGE_TEST(pictures, a_snapshot_section_of_the_first_version_reads_as_the_layout_from_before) {
    c::link_csg_components();
    e::World w;
    const e::Entity made = w.create<sc::Transform, c::CsgBody>();
    w.get<c::CsgBody>(made)->source = {c::CsgShapeKind::Box, {2, 2, 2}, 24, {}};
    w.get<c::CsgBody>(made)->uv_layout = c::CsgUvLayout::Legacy;
    c::update(w, true);
    const std::uint64_t was = c::result_hash(w, made);
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(w, bytes, error));
    const std::shared_ptr<const e::Snapshot> now = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(now != nullptr && now->has(c::kSnapshotSection));
    if (now == nullptr) return;
    const std::span<const std::uint8_t> world = now->section(e::kWorldSection), csg = now->section(c::kSnapshotSection);
    std::vector<std::uint8_t> first(csg.begin(), csg.end());
    constexpr std::size_t kLayoutAt = 4 + 8 + 2 + 25;  // behind the count, the entity, two flags and the source
    JAGE_CHECK(first.size() > kLayoutAt && first[kLayoutAt] == static_cast<std::uint8_t>(c::CsgUvLayout::Legacy));
    first.erase(first.begin() + static_cast<std::ptrdiff_t>(kLayoutAt));
    std::vector<e::SnapshotSection> sections;
    sections.push_back(e::SnapshotSection{e::kWorldSection, e::kWorldSectionVersion, std::vector<std::uint8_t>(world.begin(), world.end())});
    sections.push_back(e::SnapshotSection{c::kSnapshotSection, 1, std::move(first)});
    const std::shared_ptr<const e::Snapshot> before = e::Snapshot::open(e::build_snapshot(sections), error);
    JAGE_CHECK(before != nullptr);
    if (before == nullptr) return;
    w.get<c::CsgBody>(made)->uv_layout = c::CsgUvLayout::Upright;
    c::reset(w, made);
    c::update(w, true);
    JAGE_CHECK(c::result_hash(w, made) != was);
    JAGE_CHECK(e::restore(w, *before, error));
    c::update(w, true);
    JAGE_CHECK(c::result_hash(w, made) == was && w.get<c::CsgBody>(made)->uv_layout == c::CsgUvLayout::Legacy);
    c::release(w);
}
