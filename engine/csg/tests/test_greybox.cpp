// Greybox brushes (manual 34, "Greybox brushes"): one test per acceptance line that needs no editor.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <new>
#include <span>
#include <string>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/csg/brush.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace c = jage::csg;
namespace sc = jage::scene;
namespace j = jage::core::json;

namespace {

bool near(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

j::Value parse(const char* text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }
j::Value at(double x, double y, double z) {
    return j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)})}, {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})}, {"scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)})}});
}
sc::LocalId brush(sc::Document& d, sc::LocalId parent, const char* name, const char* json, double x, double y, double z) {
    sc::Entity& e = d.create(name, parent);
    e.components["Transform"] = at(x, y, z);
    e.components["CsgBrush"] = parse(json);
    return e.id;
}

// a combine of a 4 x 2 x 4 box, a cylinder through it subtracted and a wedge beside it added
struct Room { sc::Document doc; sc::LocalId combine, box, cylinder, wedge; };
void make_room(Room& r) {
    sc::link_builtin_components();  // Transform and Enabled: the schema types the documents carry
    sc::Entity& root = r.doc.create("Greybox", {});
    root.components["Transform"] = at(0, 0, 0);
    root.components["CsgCombine"] = parse("{}");
    r.combine = root.id;
    r.box = brush(r.doc, r.combine, "Box", R"({"shape": "Box", "size": [4, 2, 4]})", 0, 0, 0);
    r.cylinder = brush(r.doc, r.combine, "Hole", R"({"shape": "Cylinder", "operation": "Subtract", "size": [1, 3, 1], "segments": 16})", 0, 0, 0);
    r.wedge = brush(r.doc, r.combine, "Ramp", R"({"shape": "Wedge", "size": [2, 1, 2]})", 4, -1, 0);
}

// Each corner must face out of the result, including new vertices along a cut.
void check_normals(const char* label, const auto& mesh, std::span<const std::uint32_t> indices) {
    JAGE_CHECK(!indices.empty() && mesh.normals.size() == mesh.positions.size());
    if (mesh.normals.size() != mesh.positions.size()) return;
    std::size_t wrong = 0;
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const c::Vec3 a = mesh.positions[indices[i]], b = mesh.positions[indices[i + 1]], d = mesh.positions[indices[i + 2]];
        const c::Vec3 u{b.x - a.x, b.y - a.y, b.z - a.z}, v{d.x - a.x, d.y - a.y, d.z - a.z};
        const c::Vec3 face{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
        for (const auto corner : indices.subspan(i, 3)) {
            const c::Vec3 n = mesh.normals[corner];
            if (!(n.x * face.x + n.y * face.y + n.z * face.z > 0)) ++wrong;
        }
    }
    std::printf("    %s: %zu of %zu normals against the winding\n", label, wrong, indices.size());
    JAGE_CHECK(wrong == 0);
}

c::CsgNode round_brush(c::CsgBrushShape shape, c::CsgBrushOp op, std::uint32_t slot, double x) {
    c::CsgNode node;
    node.operation = node.brush.operation = op;
    node.brush.shape = shape;
    node.brush.size = {2, 2, 2};
    node.local = node.world = c::Mat4d::translation({x, 0.875, 0});
    node.brush.faces.resize(c::face_count(shape));
    for (auto& face : node.brush.faces) {
        face.material = slot;
        face.projection = c::CsgUv::Box;
        face.space = c::CsgUvSpace::World;
    }
    return node;
}

}  // namespace

JAGE_TEST(greybox, a_dent_keeps_the_smooth_normals_facing_into_the_opening_and_exports_them) {
    c::CsgTree tree;
    tree.root.combine = true;
    tree.settings.uv.projection = c::CsgUv::Box;
    tree.settings.uv.space = c::CsgUvSpace::World;
    tree.root.children.emplace_back().brush.size = {4, 2, 4};
    tree.root.children.push_back(round_brush(c::CsgBrushShape::Sphere, c::CsgBrushOp::Subtract, 1, 0));
    std::string error;
    struct Run { c::CsgBrushOp op; c::CsgUvLayout layout; };
    for (const auto& [op, layout] : {Run{c::CsgBrushOp::Subtract, c::CsgUvLayout::Upright}, Run{c::CsgBrushOp::Add, c::CsgUvLayout::Upright}, Run{c::CsgBrushOp::Intersect, c::CsgUvLayout::Upright},
                                     Run{c::CsgBrushOp::Subtract, c::CsgUvLayout::Legacy}, Run{c::CsgBrushOp::Add, c::CsgUvLayout::Legacy}, Run{c::CsgBrushOp::Intersect, c::CsgUvLayout::Legacy}}) {
        tree.settings.uv_layout = layout;
        auto& tool = tree.root.children.back();
        tool.operation = tool.brush.operation = op;
        c::Mesh m;
        JAGE_CHECK(tree.settings.smoothing_angle == -1 && c::combine_mesh(tree, c::evaluate(tree), m, error));
        JAGE_CHECK(m.materials == std::vector<std::uint32_t>({0, 1}));
        if (m.submeshes.size() != 2) return;
        const bool dent = op == c::CsgBrushOp::Subtract;
        check_normals(dent ? "sphere cut" : op == c::CsgBrushOp::Add ? "sphere add" : "sphere intersect", m, m.submeshes[1]);
        check_normals("ground", m, m.submeshes[0]);
        bool smooth = true, handed = true;
        for (const auto i : m.submeshes[1]) {
            const c::Vec3 p = m.positions[i], n = m.normals[i];
            const float y = p.y - 0.875f;
            const float radial = (n.x * p.x + n.y * y + n.z * p.z) / std::sqrt(p.x * p.x + y * y + p.z * p.z);
            smooth = smooth && (dent ? -radial : radial) > 0.9999f;
            handed = handed && m.tangents[i].w == (dent || layout == c::CsgUvLayout::Upright ? 1.0f : -1.0f);  // Legacy mirrors a picture
        }
        JAGE_CHECK(smooth);
        JAGE_CHECK(handed);
        if (!dent) continue;
        const auto bytes = jage::assets::save_glb(c::to_model(m, "Dent"));
        jage::assets::Model loaded;
        JAGE_CHECK(jage::assets::load_gltf(bytes, {}, loaded, error) && loaded.meshes.size() == 1 && loaded.meshes[0].primitives.size() == 2);
        if (loaded.meshes.empty() || loaded.meshes[0].primitives.size() != 2) return;
        const auto& cut = loaded.meshes[0].primitives[1];
        check_normals("glTF cut", cut, cut.indices);
        JAGE_CHECK(std::ranges::equal(cut.indices, m.submeshes[1], [&](auto a, auto b) {
            const auto x = cut.normals[a], y = m.normals[b];
            return x.x == y.x && x.y == y.y && x.z == y.z && cut.tangents[a].w == m.tangents[b].w;
        }));
    }
}

JAGE_TEST(greybox, a_batch_reverses_both_tools_and_a_nested_cut_twice) {
    c::CsgTree tree;
    tree.root.brush.size = {8, 2, 4};
    auto cylinder = round_brush(c::CsgBrushShape::Cylinder, c::CsgBrushOp::Subtract, 1, -2);
    auto island = round_brush(c::CsgBrushShape::Sphere, c::CsgBrushOp::Subtract, 2, 0);
    island.brush.size = {1, 1, 1};
    island.local = c::Mat4d::identity();
    island.world = cylinder.world;
    cylinder.children.push_back(island);
    tree.root.children = {cylinder, round_brush(c::CsgBrushShape::Cone, c::CsgBrushOp::Subtract, 3, 2)};
    std::string error;
    c::Mesh m;
    JAGE_CHECK(c::combine_mesh(tree, c::evaluate(tree), m, error));
    JAGE_CHECK(m.materials == std::vector<std::uint32_t>({0, 1, 2, 3}));
    if (m.submeshes.size() != 4) return;
    check_normals("cylinder cut", m, m.submeshes[1]);
    check_normals("nested sphere", m, m.submeshes[2]);
    check_normals("cone cut", m, m.submeshes[3]);
}

// A combine with a box minus a cylinder plus a wedge yields the expected volume; reordering children changes the result as the order says.
JAGE_TEST(greybox, box_minus_cylinder_plus_wedge_and_the_child_order) {
    Room r;
    make_room(r);
    const double disc = c::Solid::cylinder(1, 0.5, 16).volume();  // the 16-gon's area
    c::Solid s;
    std::string error;
    JAGE_CHECK(c::evaluate_combine(r.doc, r.combine, s, error));
    JAGE_CHECK(near(s.volume(), 32 - 2 * disc + 2, 1e-6));
    // the cylinder first: a combine starts with it whatever its operation, the box then adds to it
    JAGE_CHECK(r.doc.reparent(r.cylinder, r.combine, 0));
    JAGE_CHECK(c::evaluate_combine(r.doc, r.combine, s, error));
    JAGE_CHECK(near(s.volume(), 32 + disc + 2, 1e-6));
    // the wedge last but subtracting: it lies outside, so the result is the box minus the hole alone
    JAGE_CHECK(r.doc.reparent(r.cylinder, r.combine, 1));
    r.doc.find(r.wedge)->components["CsgBrush"].set("operation", j::Value("Subtract"));
    JAGE_CHECK(c::evaluate_combine(r.doc, r.combine, s, error));
    JAGE_CHECK(near(s.volume(), 32 - 2 * disc, 1e-6));
    // a disabled brush is left out, a nested combine contributes its own result with its operation
    r.doc.find(r.cylinder)->components["Enabled"] = parse(R"({"value": false})");
    JAGE_CHECK(c::evaluate_combine(r.doc, r.combine, s, error) && near(s.volume(), 32, 1e-6));
    sc::Entity& inner = r.doc.create("Inner", r.combine);
    inner.components["Transform"] = at(0, 0, 0);
    inner.components["CsgCombine"] = parse(R"({"operation": "Subtract"})");
    (void)brush(r.doc, inner.id, "Cut", R"({"shape": "Box", "size": [1, 1, 1]})", 0, 0.5, 0);
    JAGE_CHECK(c::evaluate_combine(r.doc, r.combine, s, error) && near(s.volume(), 31, 1e-6));
    // the tree hash follows every input
    c::CsgTree a, b;
    JAGE_CHECK(c::tree_from_document(r.doc, r.combine, a, error));
    r.doc.find(r.box)->components["CsgBrush"].set("size", parse("[4, 2, 5]"));
    JAGE_CHECK(c::tree_from_document(r.doc, r.combine, b, error) && a.hash() != b.hash());
}

// Per-face material lands in the face's submesh; the face UV projection applies (object and world space), here in the Legacy layout.
JAGE_TEST(greybox, per_face_material_and_uv_projection) {
    c::CsgBrush b;
    b.size = {2, 2, 2};
    b.faces.resize(3);
    b.faces[2].material = 1;  // +y
    b.faces[2].projection = c::CsgUv::Box;
    b.faces[2].scale = 0.5f;
    b.faces[2].offset = {0.25f, 0};
    c::Mesh m;
    std::string error;
    JAGE_CHECK(c::brush_mesh(b, c::CsgFace{}, c::Mat4d::identity(), m, error, {c::CsgUvLayout::Legacy, false}));
    JAGE_CHECK(m.submeshes.size() == 2 && m.materials[0] == 0 && m.materials[1] == 1 && m.submeshes[1].size() == 6);
    for (const std::uint32_t i : m.submeshes[1]) {
        const c::Vec3 p = m.positions[i];
        JAGE_CHECK(near(static_cast<double>(p.y), 1, 1e-6) && near(static_cast<double>(m.normals[i].y), 1, 1e-6));
        JAGE_CHECK(near(static_cast<double>(m.uv0[i].x), static_cast<double>(p.x) / 0.5 + 0.25, 1e-6) && near(static_cast<double>(m.uv0[i].y), -static_cast<double>(p.z) / 0.5, 1e-6));
    }
    sc::link_builtin_components();
    // the slot survives the combine: the result's submesh of slot 1 is the top
    sc::Document d;
    sc::Entity& root = d.create("G", {});
    root.components["Transform"] = at(0, 0, 0);
    root.components["CsgCombine"] = parse("{}");
    const sc::LocalId top = brush(d, root.id, "Box", R"({"size": [2, 2, 2], "faces": [{}, {}, {"material": 1}]})", 0, 0, 0);
    (void)brush(d, root.id, "Notch", R"({"operation": "Subtract", "size": [0.5, 4, 0.5]})", 1, 0, 1);
    c::CsgTree tree;
    JAGE_CHECK(c::tree_from_document(d, root.id, tree, error));
    const c::Solid s = c::evaluate(tree);
    c::Mesh out;
    JAGE_CHECK(c::combine_mesh(tree, s, out, error) && out.materials.size() == 2 && out.materials[1] == 1);
    for (const std::uint32_t i : out.submeshes[1]) JAGE_CHECK(near(static_cast<double>(out.positions[i].y), 1, 1e-6));
    // world space: the +x face of a brush placed at y = 5 takes v from the world height
    d.find(top)->components["Transform"] = at(0, 5, 0);
    d.find(top)->components["CsgBrush"] = parse(R"({"size": [2, 2, 2], "faces": [{"material": 2, "projection": "Box", "space": "World"}]})");
    c::CsgBrush wb;
    JAGE_CHECK(c::read_brush(d, top, wb));
    JAGE_CHECK(c::brush_mesh(wb, c::CsgFace{}, c::to_mat4d(sc::document_world_matrix(d, top)), m, error, {c::CsgUvLayout::Legacy, false}));
    bool found = false;
    for (std::size_t k = 0; k < m.submeshes.size(); ++k) {
        if (m.materials[k] != 2) continue;
        found = true;
        for (const std::uint32_t i : m.submeshes[k]) JAGE_CHECK(near(static_cast<double>(m.uv0[i].y), static_cast<double>(m.positions[i].y) + 5, 1e-6) && near(static_cast<double>(m.uv0[i].x), -static_cast<double>(m.positions[i].z), 1e-6));
    }
    JAGE_CHECK(found);
    // stairs whose mesh rounds slivers onto a repeated corner in single precision still make a closed brush
    c::CsgBrush stairs;
    stairs.shape = c::CsgBrushShape::Stairs;
    stairs.size = {1.2f, 1.5f, 2.4f};
    stairs.steps = 6;
    c::Solid ss;
    JAGE_CHECK(c::brush_solid(stairs, c::CsgFace{}, c::Mat4d::identity(), ss, error) && near(ss.volume(), 1.2 * 1.5 * 2.4 * 7.0 / 12.0, 1e-5));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
}

// Grid snap moves to the grid step; vertex snap gives the offset that puts the nearest vertex onto the target.
JAGE_TEST(greybox, grid_and_vertex_snap) {
    JAGE_CHECK(near(c::snap(0.37, 0.25), 0.25, 1e-12) && near(c::snap(-0.38, 0.25), -0.5, 1e-12) && near(c::snap(1.3, 0), 1.3, 1e-12));
    const c::Vec3d g = c::snap(c::Vec3d{0.3, 1.1, -0.74}, 0.5);
    JAGE_CHECK(near(g.x, 0.5, 1e-12) && near(g.y, 1, 1e-12) && near(g.z, -0.5, 1e-12));
    c::CsgBrush b;
    const std::vector<c::Vec3d> v = c::brush_world_vertices(b, c::Mat4d::translation({0.1, 0, 0}));
    JAGE_CHECK(v.size() == 8);
    c::Vec3d off;
    JAGE_CHECK(c::vertex_snap_offset(v, {1, 0.5, 0.5}, off) && near(off.x, 0.4, 1e-9) && near(off.y, 0, 1e-9) && near(off.z, 0, 1e-9));
}

// The runtime system rebuilds a combine whose brushes changed, hands the mesh to the render table and publishes its collider.
JAGE_TEST(greybox, the_world_system_rebuilds_dirty_combines) {
    Room r;
    make_room(r);
    r.doc.find(r.combine)->components["CsgCombine"] = parse(R"({"collider": "Convex"})");
    jage::ecs::World w;
    const sc::Instantiated made = sc::instantiate(r.doc, w);
    JAGE_CHECK(made.issues.empty());
    const jage::ecs::Entity combine = made.entities.at(r.combine);
    c::update_combines(w, true);
    std::uint64_t first = 0;
    JAGE_CHECK(c::combine_result(w, combine, &first) != nullptr);
    c::Solid s;
    c::Mesh m;
    std::string error;
    c::CsgTree tree;
    JAGE_CHECK(c::tree_from_document(r.doc, r.combine, tree, error) && c::combine_mesh(tree, c::evaluate(tree), m, error) && m.hash() == first);
    bool rendered = false;
    for (const auto& [e, rm] : c::render_meshes(w)) rendered = rendered || (e == combine && rm.mesh->hash() == first);
    JAGE_CHECK(rendered);
    JAGE_CHECK(c::combine_collider(w, combine) != nullptr && c::combine_collider(w, combine)->hulls.size() == 2);  // the box with its hole and the wedge
    // a brush that grows: the next update rebuilds
    w.get<c::CsgBrush>(made.entities.at(r.wedge))->size = {2, 1, 3};
    c::update_combines(w, true);
    std::uint64_t second = 0;
    JAGE_CHECK(c::combine_result(w, combine, &second) != nullptr && second != first);
    c::release_combines(w);
}

// Bug: with a job of an earlier tree running, an update that waits took that job's result and left the changed tree unbuilt.
JAGE_TEST(greybox, a_waiting_update_builds_the_changed_tree_past_an_earlier_job) {
    Room r;
    make_room(r);
    jage::ecs::World w;
    const sc::Instantiated made = sc::instantiate(r.doc, w);
    const jage::ecs::Entity combine = made.entities.at(r.combine);
    JAGE_CHECK(c::update_combines(w, false) || c::combine_status(w, combine) == c::CombineStatus::Ready);
    w.get<c::CsgBrush>(made.entities.at(r.wedge))->size = {2, 1, 3};
    JAGE_CHECK(!c::update_combines(w, true));
    c::CsgTree tree;
    c::Mesh m;
    std::string error;
    std::uint64_t hash = 0;
    JAGE_CHECK(c::tree_from_world(w, combine, tree, error) && c::combine_mesh(tree, c::evaluate(tree), m, error));
    JAGE_CHECK(c::combine_result(w, combine, &hash) != nullptr && hash == m.hash());
}

// Bug: the combine tables were keyed by the world's address and never released with the world, so a world built at a destroyed one's address took its meshes.
JAGE_TEST(greybox, a_world_built_at_a_destroyed_worlds_address_starts_without_its_combines) {
    Room r;
    make_room(r);
    alignas(jage::ecs::World) unsigned char storage[sizeof(jage::ecs::World)];
    jage::ecs::World* first = new (storage) jage::ecs::World;
    const sc::Instantiated made = sc::instantiate(r.doc, *first);
    JAGE_CHECK(made.issues.empty());
    const jage::ecs::Entity combine = made.entities.at(r.combine);
    c::update_combines(*first, true);
    JAGE_CHECK(c::combine_result(*first, combine, nullptr) != nullptr);
    first->~World();
    jage::ecs::World* second = new (storage) jage::ecs::World;
    const sc::Instantiated again = sc::instantiate(r.doc, *second);
    JAGE_CHECK(again.issues.empty() && again.entities.at(r.combine).id() == combine.id());
    JAGE_CHECK(c::combine_result(*second, again.entities.at(r.combine), nullptr) == nullptr);
    c::update_combines(*second, true);
    JAGE_CHECK(c::combine_result(*second, again.entities.at(r.combine), nullptr) != nullptr);
    second->~World();
}

// 200-box union combine batches via Manifold BatchBoolean, evaluates under 1 s, keeps world UVs before TransformSystem and runs under --jobs 1.
JAGE_TEST(greybox, two_hundred_box_unions_evaluate_under_one_second) {
    sc::link_builtin_components();
    auto add_box = [](sc::Document& d, sc::LocalId parent, int i, double sx, double sy, double sz, double x, double y, double z) {
        char spec[512];
        std::snprintf(spec, sizeof spec,
            R"({"shape":"Box","size":[%.4f,%.4f,%.4f],"faces":[{"material":1,"projection":"Box","space":"World"},{"material":1,"projection":"Box","space":"World"},{"material":0,"projection":"Box","space":"World"},{"material":1,"projection":"Box","space":"World"},{"material":1,"projection":"Box","space":"World"},{"material":0,"projection":"Box","space":"World"}]})",
            sx, sy, sz);
        brush(d, parent, ("B" + std::to_string(i)).c_str(), spec, x, y, z);
    };

    sc::Document doc;
    sc::Entity& root = doc.create("StairCore", {});
    root.components["Transform"] = at(0, 0, -1014.0);
    root.components["CsgCombine"] = parse(R"({"collider":"Exact"})");
    const sc::LocalId combine_id = root.id;
    for (int i = 0; i < 200; ++i) {
        if (i < 6) add_box(doc, combine_id, i, 8.0, 0.25, 8.0, 0, i * 3.2, 0);
        else if (i < 10) {
            const double wx = (i == 6) ? -4.0 : (i == 7) ? 4.0 : 0.0;
            const double wz = (i == 8) ? -4.0 : (i == 9) ? 4.0 : 0.0;
            add_box(doc, combine_id, i, i < 8 ? 0.25 : 8.25, 19.5, i < 8 ? 8.25 : 0.25, wx, 9.6, wz);
        } else {
            const int k = i - 10;
            const int fl = k / 32;
            const int s = k % 32;
            const double by = fl * 3.2;
            if (s < 20) add_box(doc, combine_id, i, 1.5, 0.20, 0.35, (s < 10 ? -1.0 : 1.0), by + (s % 10) * 0.16, -2.0 + (s % 10) * 0.28);
            else add_box(doc, combine_id, i, 4.0, 3.0, 0.20, -2.0 + (s - 20) * 0.35, by + 1.5, -3.0 + (s - 20) * 0.5);
        }
    }

    c::CsgTree tree;
    std::string err;
    JAGE_CHECK(c::tree_from_document(doc, combine_id, tree, err));

    jage::core::ProfilerConsumer consumer;
    jage::core::reset();
    const auto t0 = std::chrono::steady_clock::now();
    const c::Solid solid = c::evaluate(tree);
    c::Mesh mesh;
    JAGE_CHECK(solid.valid(err) && c::combine_mesh(tree, solid, mesh, err));
    const auto t2 = std::chrono::steady_clock::now();
    const jage::core::Capture cap = jage::core::capture();
    std::size_t batch_calls = 0, boolean_calls = 0;
    for (const jage::core::Zone& z : cap.zones) {
        if (z.name == "csg.batch") ++batch_calls;
        else if (z.name == "csg.boolean") ++boolean_calls;
    }
    JAGE_CHECK(batch_calls == 1 && boolean_calls == 0);

    bool first_sample = true;
    const double first_ms = std::chrono::duration<double, std::milli>(t2 - t0).count();
    JAGE_CHECK(jage::test::timing_bound("csg.greybox 200 box unions", jage::test::Bound::AtMost, 1000.0, "ms", [&] {
        if (first_sample) { first_sample = false; return first_ms; }
        const auto r0 = std::chrono::steady_clock::now();
        const c::Solid rs = c::evaluate(tree);
        c::Mesh rm;
        std::string rerr;
        (void)c::combine_mesh(tree, rs, rm, rerr);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
    }));
    std::size_t tris = 0;
    for (const auto& sm : mesh.submeshes) tris += sm.size() / 3;
    c::Mesh again;
    JAGE_CHECK(c::combine_mesh(tree, c::evaluate(tree), again, err) && again.hash() == mesh.hash());
    JAGE_CHECK(near(solid.volume(), 413.297, 1e-2));

    // World path matches document path before TransformSystem runs and keeps the same hash after it runs.
    {
        jage::ecs::World w;
        const sc::Instantiated made = sc::instantiate(doc, w);
        JAGE_CHECK(made.issues.empty());
        const auto it = made.entities.find(combine_id);
        JAGE_CHECK(it != made.entities.end());
        if (it != made.entities.end()) {
            const jage::ecs::Entity combine = it->second;
            c::CsgTree before_tf, after_tf;
            JAGE_CHECK(c::tree_from_world(w, combine, before_tf, err));
            c::update_combines(w, true);
            std::uint64_t published_hash = 0;
            JAGE_CHECK(c::combine_result(w, combine, &published_hash) != nullptr && published_hash == mesh.hash());
            const c::ColliderShapes* col = c::combine_collider(w, combine);
            JAGE_CHECK(col != nullptr && col->mode == c::CsgColliderMode::Exact && col->indices.size() == tris * 3);
            sc::TransformSystem tf;
            (void)tf.update(w);
            JAGE_CHECK(c::tree_from_world(w, combine, after_tf, err) && before_tf.hash() == after_tf.hash());
        }
        c::release_combines(w);
    }

    // Single-worker pool (--jobs 1): csg.combines publishes instead of leaving tasks stranded on worker 0.
    {
        struct JobsGuard { ~JobsGuard() { jage::jobs::stop(); } } guard;
        jage::jobs::start(1);
        jage::ecs::World w;
        const sc::Instantiated made = sc::instantiate(doc, w);
        JAGE_CHECK(made.issues.empty());
        const auto it = made.entities.find(combine_id);
        JAGE_CHECK(it != made.entities.end());
        if (it != made.entities.end()) {
            const jage::ecs::Entity combine = it->second;
            jage::sim::Simulation sim(w, 60);
            (void)sim.step_once();
            std::uint64_t hash = 0;
            JAGE_CHECK(c::combine_status(w, combine) == c::CombineStatus::Ready);
            JAGE_CHECK(c::combine_result(w, combine, &hash) != nullptr && hash == mesh.hash());
        }
    }

    // Contiguous Subtract and Intersect runs preserve child-order semantics identically to sequential booleans.
    {
        sc::Document mixed;
        sc::Entity& mroot = mixed.create("Mixed", {});
        mroot.components["Transform"] = at(0, 0, 0);
        mroot.components["CsgCombine"] = parse("{}");
        brush(mixed, mroot.id, "Base", R"({"shape":"Box","size":[4,4,4]})", 0, 0, 0);
        brush(mixed, mroot.id, "Add1", R"({"shape":"Box","operation":"Add","size":[2,2,2]})", 2, 0, 0);
        brush(mixed, mroot.id, "Add2", R"({"shape":"Box","operation":"Add","size":[2,2,2]})", -2, 0, 0);
        brush(mixed, mroot.id, "Sub1", R"({"shape":"Box","operation":"Subtract","size":[1,6,1]})", 0, 0, 0);
        brush(mixed, mroot.id, "Sub2", R"({"shape":"Box","operation":"Subtract","size":[1,6,1]})", 1.5, 0, 0);
        brush(mixed, mroot.id, "Sub3", R"({"shape":"Box","operation":"Subtract","size":[1,6,1]})", -1.5, 0, 0);
        brush(mixed, mroot.id, "Int1", R"({"shape":"Box","operation":"Intersect","size":[6,3,6]})", 0, 0, 0);
        brush(mixed, mroot.id, "Int2", R"({"shape":"Box","operation":"Intersect","size":[5,4,3]})", 0, 0, 0);
        c::Solid batched;
        JAGE_CHECK(c::evaluate_combine(mixed, mroot.id, batched, err));
        c::Solid ref = c::Solid::box({4, 4, 4});
        ref = c::boolean(ref, c::Solid::box({2, 2, 2}).transformed(c::Mat4d::translation({2, 0, 0})), c::Op::Union);
        ref = c::boolean(ref, c::Solid::box({2, 2, 2}).transformed(c::Mat4d::translation({-2, 0, 0})), c::Op::Union);
        ref = c::boolean(ref, c::Solid::box({1, 6, 1}), c::Op::Subtract);
        ref = c::boolean(ref, c::Solid::box({1, 6, 1}).transformed(c::Mat4d::translation({1.5, 0, 0})), c::Op::Subtract);
        ref = c::boolean(ref, c::Solid::box({1, 6, 1}).transformed(c::Mat4d::translation({-1.5, 0, 0})), c::Op::Subtract);
        ref = c::boolean(ref, c::Solid::box({6, 3, 6}), c::Op::Intersect);
        ref = c::boolean(ref, c::Solid::box({5, 4, 3}), c::Op::Intersect);
        JAGE_CHECK(near(batched.volume(), ref.volume(), 1e-6));
    }
}

// On a fixed clock the csg.combines system finishes dirty combines on the step they appear, never racing the job pool.
JAGE_TEST(greybox, on_a_fixed_clock_the_world_system_finishes_combines_on_the_first_step) {
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    struct FixedGuard {
        bool was = jage::scripting::fixed_clock();
        FixedGuard() { jage::scripting::set_fixed_clock(true); }
        ~FixedGuard() { jage::scripting::set_fixed_clock(was); }
    } fixed;
    Room r;
    make_room(r);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const sc::Instantiated made = sc::instantiate(r.doc, w);
    JAGE_CHECK(made.issues.empty());
    const auto it = made.entities.find(r.combine);
    JAGE_CHECK(it != made.entities.end());
    if (it != made.entities.end()) {
        (void)sim.step_once();
        JAGE_CHECK(c::combine_status(w, it->second) == c::CombineStatus::Ready && c::combine_result(w, it->second, nullptr) != nullptr);
    }
    c::release_combines(w);
    if (own_jobs) jage::jobs::stop();
}
