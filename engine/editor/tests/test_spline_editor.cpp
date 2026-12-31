// Splines in the editor (manual 36, "Editor"): one test per editor acceptance line.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/spline/ground_patch.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/test/test.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sp = jage::spline;

namespace {

jage::test::TempDir project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    std::string error;
    if (!jage::scene::Project::create(root_dir.path(), "demo", error)) std::printf("    %s\n", error.c_str());
    return root_dir;
}
j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }
std::string field(const j::Value& v, const char* key) { const j::Value* f = v.find(key); return f == nullptr ? std::string() : f->type() == j::Type::String ? f->as_string() : j::write(*f); }
double number(const j::Value& v, const char* key) { const j::Value* f = v.find(key); return f != nullptr && f->is_number() ? f->as_double() : -1e300; }
std::string flat(const j::Value* v) { std::string t = v == nullptr ? std::string("-") : j::write(*v); std::erase_if(t, [](char c) { return c == ' ' || c == '\n'; }); return t; }
bool mentions(const j::Value& v, const char* word) { return j::write(v).find(word) != std::string::npos; }

struct Open {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    explicit Open(const char* tag) : root_dir(project(tag)), root(root_dir.path()) {
        s.autosave_enabled = false;
        std::string error;
        (void)s.open_project(root, error);
        (void)s.run("scene.open", parse(R"({"name": "main"})"));
    }
    ed::CommandResult run(const char* name, const std::string& json) { return s.run(name, parse(json)); }
    const jage::scene::Entity* entity(const std::string& id) { return s.active()->doc->find(jage::scene::LocalId::parse(id)); }
    std::string component_text(const std::string& id, const char* type) {
        const jage::scene::Entity* e = entity(id);
        return e != nullptr && e->components.contains(type) ? j::write(e->components.at(type)) : std::string("-");
    }
    std::size_t modules(const std::string& id) {
        std::size_t n = 0;
        const jage::scene::Entity* e = entity(id);
        if (e == nullptr) return 0;
        for (const jage::scene::LocalId c : e->children) if (const jage::scene::Entity* ce = s.active()->doc->find(c); ce != nullptr && ce->name.starts_with("Module ") && ce->prefab != nullptr) ++n;
        return n;
    }
    std::string add(const char* name, const char* points) {
        const ed::CommandResult r = run("spline.add", std::string(R"({"name": ")") + name + R"(", "points": )" + points + "}");
        if (!r.ok) std::printf("    spline.add: %s\n", r.error.c_str());
        return field(r.value, "created");
    }
};

// a flat 16-bit heightmap of size x size samples at a raw value
bool write_flat(const std::string& file, std::uint32_t size, std::uint16_t value) {
    sp::HeightGrid g;
    g.width = g.depth = size;
    g.u16.assign(g.size(), value);
    (void)p::create_directories(std::string(p::parent_path(file)));
    std::string error;
    return sp::write_height_png(file, g, error);
}

}  // namespace

// Acceptance: a spline is created, its points added, moved and removed as single undoable edits, and bad input is refused by name.
JAGE_TEST(spline, points_are_single_undoable_edits_and_bad_input_is_refused) {
    Open o("points");
    const ed::CommandResult add = o.run("spline.add", R"({"name": "Road", "points": [[0, 0, 0], [10, 0, 5], [20, 0, 0], [30, 0, 5]], "position": [1, 2, 3]})");
    JAGE_CHECK(add.ok);
    const std::string id = field(add.value, "created");
    JAGE_CHECK(!id.empty() && o.entity(id) != nullptr && o.entity(id)->name == "Road" && o.s.primary().str() == id);
    {
        const j::Value* position = o.entity(id)->components.at("Transform").find("position");
        JAGE_CHECK(position != nullptr && position->as_array()[0].as_double() == 1 && position->as_array()[1].as_double() == 2 && position->as_array()[2].as_double() == 3);
    }
    const std::vector<sp::Vec3d> reference = {{0, 0, 0}, {10, 0, 5}, {20, 0, 0}, {30, 0, 5}};
    const ed::CommandResult info = o.run("spline.info", "{}");
    JAGE_CHECK(info.ok && number(*info.value.find("spline"), "length") == sp::Curve::build(reference, false, 0.5, 32).length());
    JAGE_CHECK(number(*info.value.find("spline"), "points") == 4 && info.value.find("validations")->as_array().empty());
    // add: at a position and on the curve at a distance
    const std::string before = o.component_text(id, "Spline");
    std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult add_point = o.run("spline.point.add", R"({"position": [15, 0, 4], "index": 2})");
    JAGE_CHECK(add_point.ok && o.s.edit_count() == edits + 1 && number(add_point.value, "points") == 5 && number(add_point.value, "index") == 2);
    const std::string five = o.component_text(id, "Spline");
    const ed::CommandResult on_curve = o.run("spline.point.add", R"({"distance": 20})");
    JAGE_CHECK(on_curve.ok && number(on_curve.value, "points") == 6);
    const std::vector<sp::Vec3d> five_points = {{0, 0, 0}, {10, 0, 5}, {15, 0, 4}, {20, 0, 0}, {30, 0, 5}};
    const sp::Curve curve = sp::Curve::build(five_points, false, 0.5, 32);
    const sp::Vec3d at20 = curve.evaluate(20).position;
    const j::Value* placed = on_curve.value.find("position");
    JAGE_CHECK(placed != nullptr && std::fabs(placed->as_array()[0].as_double() - at20.x) < 1e-4 && std::fabs(placed->as_array()[2].as_double() - at20.z) < 1e-4);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.component_text(id, "Spline") == five);
    // move: to a position and by a delta
    edits = o.s.edit_count();
    JAGE_CHECK(o.run("spline.point.move", R"({"index": 1, "position": [10, 3, 5]})").ok && o.s.edit_count() == edits + 1);
    JAGE_CHECK(o.run("spline.point.move", R"({"index": 1, "delta": [0, 1, 0]})").ok);
    const ed::CommandResult moved = o.run("spline.info", "{}");
    JAGE_CHECK(moved.ok && number(*moved.value.find("spline"), "points") == 5);
    JAGE_CHECK(o.entity(id)->components.at("Spline").find("points")->as_array()[1].as_array()[1].as_double() == 4);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.run("edit.undo", "{}").ok && o.component_text(id, "Spline") == five);
    // remove down to two points, and the refusals
    JAGE_CHECK(o.run("spline.point.remove", R"({"index": 4})").ok && o.run("spline.point.remove", R"({"index": 3})").ok && o.run("spline.point.remove", R"({"index": 2})").ok);
    const ed::CommandResult too_few = o.run("spline.point.remove", R"({"index": 0})");
    JAGE_CHECK(!too_few.ok && too_few.error.find("at least 2") != std::string::npos);
    JAGE_CHECK(!o.run("spline.point.remove", R"({"index": 9})").ok && !o.run("spline.point.move", R"({"index": 0})").ok && !o.run("spline.point.add", R"({})").ok);
    JAGE_CHECK(!o.run("spline.add", R"({"points": [[0, 0, 0], [1, 0, 0]], "closed": true})").ok);
    JAGE_CHECK(!o.run("spline.add", R"({"points": [[0, 0], [1, 0, 0]]})").ok && !o.run("spline.add", R"({"points": []})").ok);
    JAGE_CHECK(!o.run("spline.info", R"({"id": "zzzzzz"})").ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.component_text(id, "Spline") == five);
    // an existing entity is given a Spline in place
    const ed::CommandResult plain = o.run("entity.create", R"({"name": "Plain"})");
    const std::string plain_id = field(plain.value, "created");
    JAGE_CHECK(o.run("spline.add", R"({"entity": ")" + plain_id + R"(", "points": [[0, 0, 0], [5, 0, 0]]})").ok && o.component_text(plain_id, "Spline") != "-" && o.component_text(plain_id, "Transform") != "-");
    (void)before;
}

// Acceptance: a sweep is the library's mesh (the same hash), a Static sweep brings its Mesh collider in the same edit, and a bad profile is refused.
JAGE_TEST(spline, sweeps_match_the_library_and_static_sweeps_bring_a_mesh_collider) {
    Open o("sweep");
    const std::string id = o.add("Road", "[[0, 0, 0], [10, 0, 5], [20, 0, 0], [30, 0, 5]]");
    JAGE_CHECK(!id.empty());
    const std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult sweep = o.run("spline.sweep", R"({"preset": "road", "step": 2, "v_scale": 4})");
    JAGE_CHECK(sweep.ok && o.s.edit_count() == edits + 1);
    sp::SweepParams params;
    bool closed = false;
    JAGE_CHECK(sp::profile_preset("road", params.profile, closed));
    params.closed = closed;
    params.step = 2;
    params.v_scale = 4;
    const std::vector<sp::Vec3d> four_points = {{0, 0, 0}, {10, 0, 5}, {20, 0, 0}, {30, 0, 5}};
    const sp::Curve curve = sp::Curve::build(four_points, false, 0.5, 32);
    const sp::SweepMesh mesh = sp::sweep_mesh(curve, params);
    char hash[24];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(mesh.hash()));
    JAGE_CHECK(field(sweep.value, "hash") == hash && number(sweep.value, "vertices") == static_cast<double>(mesh.positions.size()) && number(sweep.value, "triangles") == static_cast<double>(mesh.indices.size() / 3));
    const ed::CommandResult info = o.run("spline.info", "{}");
    JAGE_CHECK(info.ok && field(*info.value.find("sweep"), "hash") == hash && number(*info.value.find("sweep"), "rings") == static_cast<double>(mesh.ring_count));
    // Static: the Mesh collider comes with it, once
    const ed::CommandResult stat = o.run("spline.sweep", R"({"colliders": "Static"})");
    JAGE_CHECK(stat.ok && stat.value.find("collider_added")->as_bool() && o.component_text(id, "Collider").find("Mesh") != std::string::npos);
    JAGE_CHECK(o.run("spline.sweep", R"({"colliders": "Static"})").ok && !o.run("spline.sweep", R"({"colliders": "Static"})").value.find("collider_added")->as_bool());
    JAGE_CHECK(o.run("spline.info", "{}").value.find("validations")->as_array().empty());
    // the first Static edit is one step: undo takes the sweep change and the collider away together
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.run("edit.undo", "{}").ok && o.run("edit.undo", "{}").ok);
    JAGE_CHECK(o.component_text(id, "Collider") == "-" && o.component_text(id, "SplineSweep").find("Static") == std::string::npos);
    // explicit profiles, presets and the refusals
    JAGE_CHECK(o.run("spline.sweep", R"({"profile": [[-1, 0], [1, 0]], "step": 4})").ok);
    for (const char* preset : {"river", "pipe", "rail"}) JAGE_CHECK(o.run("spline.sweep", std::string(R"({"preset": ")") + preset + "\"}").ok);
    const ed::CommandResult bad_preset = o.run("spline.sweep", R"({"preset": "bridge"})");
    JAGE_CHECK(!bad_preset.ok && bad_preset.error.find("road, river, pipe or rail") != std::string::npos);
    JAGE_CHECK(!o.run("spline.sweep", R"({"profile": [[0, 0]]})").ok);
    JAGE_CHECK(!o.run("spline.sweep", R"({"preset": "road", "profile": [[0, 0], [1, 0]]})").ok);
    const ed::CommandResult caps = o.run("spline.sweep", R"({"preset": "road", "caps": true})");
    JAGE_CHECK(!caps.ok && caps.error.find("caps") != std::string::npos);
    JAGE_CHECK(!o.run("spline.sweep", R"({"step": 0})").ok && !o.run("spline.sweep", R"({"colliders": "Dynamic"})").ok && !o.run("spline.sweep", R"({"material": "materials/none.material.json"})").ok);
    // a spline without length cannot be swept
    const std::string dot = o.add("Dot", "[[1, 1, 1], [1, 1, 1]]");
    const ed::CommandResult empty = o.run("spline.sweep", R"({"id": ")" + dot + R"(", "preset": "road"})");
    JAGE_CHECK(!empty.ok && empty.error.find("zero length") != std::string::npos);
}

// Acceptance: an array places the module by interval, exactly N and surveyed positions; a count outside the band warns and stays; a prefab
// spawns Module entities, a re-run replaces them and one undo brings the earlier set back.
JAGE_TEST(spline, arrays_place_modules_and_spawn_prefab_instances_as_one_edit) {
    Open o("array");
    const std::string id = o.add("Fence", "[[0, 0, 0], [40, 0, 0]]");
    const double length = number(*o.run("spline.info", "{}").value.find("spline"), "length");
    JAGE_CHECK(std::fabs(length - 40) < 0.05);
    const ed::CommandResult no_module = o.run("spline.array", R"({"interval": 5})");
    JAGE_CHECK(!no_module.ok && no_module.error.find("nothing to repeat") != std::string::npos);
    const ed::CommandResult interval = o.run("spline.array", R"({"mesh": "00000000000000b2", "material": "00000000000000c3", "interval": 10})");
    JAGE_CHECK(interval.ok && number(interval.value, "placements") == 5);
    const ed::CommandResult exact = o.run("spline.array", R"({"placement": "Count", "count": 7})");
    JAGE_CHECK(exact.ok && number(exact.value, "placements") == 7 && exact.value.find("warnings")->as_array().empty());
    const ed::CommandResult band = o.run("spline.array", R"({"placement": "Count", "count": 3, "min_spacing": 1, "max_spacing": 5})");
    JAGE_CHECK(band.ok && number(band.value, "placements") == 3 && mentions(*band.value.find("warnings"), "spacing-out-of-band"));
    const ed::CommandResult surveyed = o.run("spline.array", R"({"positions": [1, 9.5, 30]})");
    JAGE_CHECK(surveyed.ok && number(surveyed.value, "placements") == 3 && o.run("spline.info", "{}").value.find("array")->find("distances")->as_array().size() == 3);
    JAGE_CHECK(!o.run("spline.array", R"({"placement": "Interval", "interval": 0})").ok && !o.run("spline.array", R"({"placement": "Count", "count": 0})").ok);
    JAGE_CHECK(!o.run("spline.array", R"({"placement": "Stack"})").ok && !o.run("spline.array", R"({"mesh": "models/none.glb"})").ok);
    // prefab modules
    JAGE_CHECK(o.run("scene.new", R"({"name": "post", "prefab": true})").ok);
    JAGE_CHECK(o.run("scene.activate", R"({"name": "main"})").ok);
    const ed::CommandResult nope = o.run("spline.array", R"({"id": ")" + id + R"(", "prefab": "ghost", "interval": 10})");
    if (nope.ok || nope.error.find("prefabs/ghost") == std::string::npos) std::printf("    ghost: %s\n", nope.error.c_str());
    JAGE_CHECK(!nope.ok && nope.error.find("prefabs/ghost") != std::string::npos);
    std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult spawn = o.run("spline.array", R"({"id": ")" + id + R"(", "placement": "Interval", "prefab": "post", "interval": 10})");
    if (!spawn.ok) std::printf("    spawn: %s\n", spawn.error.c_str());
    JAGE_CHECK(spawn.ok && number(spawn.value, "modules_spawned") == 5 && o.modules(id) == 5 && o.s.edit_count() == edits + 1);
    const jage::scene::Entity* first = o.entity(id)->children.empty() ? nullptr : o.s.active()->doc->find(o.entity(id)->children.front());
    JAGE_CHECK(first != nullptr && first->name == "Module 0" && first->prefab != nullptr && first->prefab->path == "prefabs/post" && first->components.contains("Transform"));
    // re-running replaces them (no growth), and a wider interval leaves fewer
    JAGE_CHECK(o.run("spline.array", R"({"id": ")" + id + R"(", "interval": 20})").ok && o.modules(id) == 3);
    JAGE_CHECK(number(*o.run("spline.info", R"({"id": ")" + id + R"("})").value.find("array"), "modules") == 3);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.modules(id) == 5);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.modules(id) == 0);
    JAGE_CHECK(o.run("edit.redo", "{}").ok && o.modules(id) == 5);
    // a mesh array in place of the prefab takes the modules away
    JAGE_CHECK(o.run("spline.array", R"({"id": ")" + id + R"(", "prefab": "", "mesh": "00000000000000b2", "interval": 10})").ok && o.modules(id) == 0);
}

// Acceptance: the corridor clamps 16-bit heightmaps by path through the spline's world matrix as one undoable edit: applying twice changes
// nothing, undo restores the files byte for byte and redo writes them again.
JAGE_TEST(spline, corridor_apply_writes_heightmaps_as_one_edit_and_undo_restores_the_files) {
    Open o("corridor");
    const std::string tile = p::join(o.root, "assets/terrain/a.png");
    JAGE_CHECK(write_flat(tile, 33, 30000));
    std::vector<std::uint8_t> original;
    JAGE_CHECK(p::read_file(tile, original));
    const ed::CommandResult add = o.run("spline.add", R"({"name": "Trail", "points": [[8, 0, 32], [56, 0, 32]], "position": [0, 10, 0]})");
    JAGE_CHECK(add.ok);
    const std::string id = field(add.value, "created");
    const std::string maps = R"("heightmaps": [{"path": "terrain/a.png", "origin": [0, 0], "spacing": 2}])";
    std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult first = o.run("spline.corridor.apply", "{" + maps + R"(, "width": 8, "shoulder": 12})");
    JAGE_CHECK(first.ok);
    if (!first.ok) std::printf("    %s\n", first.error.c_str());
    JAGE_CHECK(number(first.value, "files_written") == 1 && number(first.value, "changed") > 0 && o.s.edit_count() == edits + 1);
    std::vector<std::uint8_t> edited;
    JAGE_CHECK(p::read_file(tile, edited) && edited != original);
    sp::HeightGrid grid;
    std::string error;
    JAGE_CHECK(sp::read_height_png(tile, grid, error));
    // the bed takes the curve's height in the world (the entity sits 10 m up: 10 / 256 of the range), the far corner is untouched
    JAGE_CHECK(std::abs(static_cast<int>(grid.u16[16 * 33 + 16]) - 2560) <= 1 && grid.u16[0] == 30000);
    JAGE_CHECK(o.component_text(id, "SplineCorridor") != "-");
    // applying again changes nothing and writes nothing
    const ed::CommandResult again = o.run("spline.corridor.apply", "{" + maps + "}");
    JAGE_CHECK(again.ok && number(again.value, "files_written") == 0 && number(again.value, "changed") == 0);
    std::vector<std::uint8_t> twice;
    JAGE_CHECK(p::read_file(tile, twice) && twice == edited);
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    // undo of the first apply: the files and the component go back together
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    std::vector<std::uint8_t> restored;
    JAGE_CHECK(p::read_file(tile, restored) && restored == original && o.component_text(id, "SplineCorridor") == "-");
    JAGE_CHECK(o.run("edit.redo", "{}").ok);
    std::vector<std::uint8_t> redone;
    JAGE_CHECK(p::read_file(tile, redone) && redone == edited && o.component_text(id, "SplineCorridor") != "-");
    // refusals leave the files alone: no maps, a missing file, a corridor that misses the grid
    JAGE_CHECK(!o.run("spline.corridor.apply", "{}").ok);
    JAGE_CHECK(!o.run("spline.corridor.apply", R"({"heightmaps": [{"path": "terrain/none.png"}]})").ok);
    const ed::CommandResult misses = o.run("spline.corridor.apply", R"({"heightmaps": [{"path": "terrain/a.png", "origin": [1000, 1000], "spacing": 2}]})");
    JAGE_CHECK(!misses.ok && misses.error.find("does not overlap") != std::string::npos);
    JAGE_CHECK(!o.run("spline.corridor.apply", "{" + maps + R"(, "width": 0})").ok && !o.run("spline.corridor.apply", "{" + maps + R"(, "mode": "Dig"})").ok);
    std::vector<std::uint8_t> after_refusals;
    JAGE_CHECK(p::read_file(tile, after_refusals) && after_refusals == edited);
    // an 8-bit image is not a heightmap
    JAGE_CHECK(p::write_file(p::join(o.root, "assets/terrain/bad.png"), std::vector<std::uint8_t>{1, 2, 3}));
    JAGE_CHECK(!o.run("spline.corridor.apply", R"({"heightmaps": [{"path": "terrain/bad.png"}]})").ok);
}

// A heightmap path or a prefab outside the project is refused and the file outside stays as it was.
JAGE_TEST(spline, corridor_heightmaps_and_array_prefabs_outside_the_project_are_refused) {
    Open o("corridor-outside");
    const jage::test::TempDir outside_dir("corridor-outside-file");
    const std::string outside = p::join(outside_dir.path(), "h.png");
    JAGE_CHECK(write_flat(outside, 33, 30000) && write_flat(p::join(o.root, "assets/terrain/a.png"), 33, 30000));
    std::vector<std::uint8_t> original;
    JAGE_CHECK(p::read_file(outside, original));
    JAGE_CHECK(o.run("spline.add", R"({"name": "Trail", "points": [[8, 0, 32], [56, 0, 32]]})").ok);
    std::string esc;
    for (const char c : outside) { if (c == '\\' || c == '"') esc += '\\'; esc += c; }
    const std::string rel = "../../../../../../../../../.." + outside;
    for (const std::string& path : {esc, std::string("terrain/../../../a.png"), rel}) {
        const ed::CommandResult r = o.run("spline.corridor.apply", R"({"heightmaps": [{"path": ")" + path + R"(", "origin": [0, 0], "spacing": 2}], "width": 8})");
        JAGE_CHECK(!r.ok && r.error.starts_with("heightmaps: "));
    }
    std::vector<std::uint8_t> after;
    JAGE_CHECK(p::read_file(outside, after) && after == original);
    const ed::CommandResult array = o.run("spline.array", R"({"prefab": "../../outside", "count": 2})");
    JAGE_CHECK(!array.ok && array.error.find("prefab:") != std::string::npos);
}

// Acceptance: widths per control point are set by the sweep and per point, follow point edits in the same undo step, and are the library's mesh.
JAGE_TEST(spline, point_widths_follow_point_edits_in_one_undo_step) {
    Open o("widths");
    const std::string id = o.add("River", "[[0, 0, 0], [10, 0, 0], [20, 0, 0], [30, 0, 0]]");
    JAGE_CHECK(!id.empty() && o.run("spline.sweep", R"({"preset": "river"})").ok);
    auto widths = [&]() { std::string t = o.component_text(id, "SplineSweep"); std::erase_if(t, [](char c) { return c == ' ' || c == '\n'; }); const std::size_t at = t.find("\"widths\""); return at == std::string::npos ? std::string("-") : t.substr(at, t.find(']', at) - at + 1); };
    // the first width set gives the others the profile's 4 m
    std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult one = o.run("spline.point.width", R"({"index": 2, "width": 8})");
    JAGE_CHECK(one.ok && o.s.edit_count() == edits + 1 && flat(one.value.find("widths")) == "[4.0,4.0,8.0,4.0]");
    const ed::CommandResult all = o.run("spline.sweep", R"({"widths": [4, 6, 8, 6]})");
    JAGE_CHECK(all.ok);
    sp::SweepParams params;
    (void)sp::profile_preset("river", params.profile, params.closed);
    params.widths = {4, 6, 8, 6};
    const std::vector<sp::Vec3d> line = {{0, 0, 0}, {10, 0, 0}, {20, 0, 0}, {30, 0, 0}};
    char hash[24];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(sp::sweep_mesh(sp::Curve::build(line, false, 0.5, 32), params).hash()));
    JAGE_CHECK(field(all.value, "hash") == hash && flat(o.run("spline.info", "{}").value.find("sweep")->find("widths")) == "[4.0,6.0,8.0,6.0]");
    // a point on the curve at 15 m takes the 7 m the river had there, in the same step as the point; removing it takes its width along
    const std::string before = widths();
    edits = o.s.edit_count();
    const ed::CommandResult added = o.run("spline.point.add", R"({"distance": 15})");
    JAGE_CHECK(added.ok && o.s.edit_count() == edits + 1 && flat(added.value.find("widths")) == "[4.0,6.0,7.0,8.0,6.0]");
    JAGE_CHECK(o.run("edit.undo", "{}").ok && widths() == before && number(*o.run("spline.info", "{}").value.find("spline"), "points") == 4);
    JAGE_CHECK(o.run("spline.point.add", R"({"position": [40, 0, 0], "width": 9.5})").ok && widths().find("9.5") != std::string::npos);
    const ed::CommandResult removed = o.run("spline.point.remove", R"({"index": 1})");
    JAGE_CHECK(removed.ok && flat(removed.value.find("widths")) == "[4.0,8.0,6.0,9.5]");
    JAGE_CHECK(o.run("spline.info", "{}").value.find("validations")->as_array().empty());
    // refusals by name; [] goes back to the profile as authored
    JAGE_CHECK(!o.run("spline.point.width", R"({"index": 0, "width": 0})").ok && !o.run("spline.point.width", R"({"index": 9, "width": 3})").ok);
    const ed::CommandResult short_list = o.run("spline.sweep", R"({"widths": [4, 6]})");
    JAGE_CHECK(!short_list.ok && short_list.error.find("one width per point") != std::string::npos);
    JAGE_CHECK(o.run("spline.sweep", R"({"widths": []})").ok && widths() == "\"widths\":[]");
    const std::string bare = o.add("Bare", "[[0, 0, 0], [10, 0, 0]]");
    JAGE_CHECK(!o.run("spline.point.width", R"({"index": 0, "width": 3})").ok && !o.run("spline.point.add", R"({"distance": 5, "width": 3})").ok);
    (void)bare;
}

// A waterfall's lists follow the points of its river as the widths do: one undo step for both, the new point the value between its neighbours'.
JAGE_TEST(spline, a_waterfalls_values_follow_point_edits_in_one_undo_step) {
    Open o("falls");
    const std::string id = o.add("River", "[[0, 20, 0], [10, 20, 0], [20, 20, 0], [30, 20, 0]]");
    JAGE_CHECK(!id.empty() && !o.run("water.fall.point", R"({"index": 0, "strands": 1})").ok);  // no water yet
    JAGE_CHECK(o.run("water.add", R"({"kind": "River", "width": 6})").ok);
    std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult one = o.run("water.fall.point", R"({"index": 2, "water": 2})");
    JAGE_CHECK(one.ok && o.s.edit_count() == edits + 1 && flat(one.value.find("water")) == "[1.0,1.0,2.0,1.0]" && one.value.find("strands") == nullptr);
    const ed::CommandResult two = o.run("water.fall.point", R"({"indices": [0, 1], "strands": 0.25})");
    JAGE_CHECK(two.ok && flat(two.value.find("strands")) == "[0.25,0.25,0.5,0.5]");
    const std::string before = o.component_text(id, "WaterFall");
    edits = o.s.edit_count();
    JAGE_CHECK(o.run("spline.point.add", R"({"distance": 15})").ok && o.s.edit_count() == edits + 1);
    const j::Value added = parse(o.component_text(id, "WaterFall"));
    JAGE_CHECK(flat(added.find("water")) == "[1.0,1.0,1.5,2.0,1.0]" && flat(added.find("strands")) == "[0.25,0.25,0.375,0.5,0.5]");
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.component_text(id, "WaterFall") == before && number(*o.run("spline.info", "{}").value.find("spline"), "points") == 4);
    JAGE_CHECK(o.run("spline.point.remove", R"({"index": 1})").ok);
    const j::Value removed = parse(o.component_text(id, "WaterFall"));
    JAGE_CHECK(flat(removed.find("water")) == "[1.0,2.0,1.0]" && flat(removed.find("strands")) == "[0.25,0.5,0.5]");
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.component_text(id, "WaterFall") == before);
    // a drag of one value is one undo step
    edits = o.s.edit_count();
    JAGE_CHECK(o.run("water.fall.point", R"({"index": 3, "strands": 0.6, "merge": false})").ok && o.run("water.fall.point", R"({"index": 3, "strands": 0.9, "merge": true})").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.component_text(id, "WaterFall") == before);
    JAGE_CHECK(!o.run("water.fall.point", R"({"index": 0, "strands": 1.5})").ok && !o.run("water.fall.point", R"({"index": 0, "water": -1})").ok && !o.run("water.fall.point", R"({"index": 9, "water": 1})").ok);
    JAGE_CHECK(!o.run("water.fall.point", R"({"index": 0})").ok && o.component_text(id, "WaterFall") == before);
}

// Acceptance (D26 section 6): every spline command is an MCP tool and a `jage edit` command with the same answer, and the files they write agree.
JAGE_TEST(spline, every_command_is_an_mcp_tool_and_a_cli_command) {
    Open o("mcp");
    const jage::test::TempDir cli_root_dir = project("cli");
    const std::string& cli_root = cli_root_dir.path();
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    const char* const names[] = {"spline.add", "spline.point.add", "spline.point.move", "spline.point.remove", "spline.point.width", "spline.point.roll", "spline.point.select", "spline.point.drop", "spline.drag", "spline.sweep", "spline.array", "spline.corridor.apply", "spline.info", "tool.spline"};
    for (const char* n : names) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    JAGE_CHECK(write_flat(p::join(o.root, "assets/terrain/a.png"), 17, 30000) && write_flat(p::join(cli_root, "assets/terrain/a.png"), 17, 30000));
    const std::vector<std::pair<const char*, std::string>> calls = {
        {"spline.add", R"({"name": "Road", "id": "aaaaab", "stable": "00000000000000a1", "points": [[0, 0, 16], [10, 0, 21], [20, 0, 16], [30, 0, 21]]})"},
        {"spline.point.add", R"({"id": "aaaaab", "position": [15, 0, 20], "index": 2})"},
        {"spline.point.move", R"({"id": "aaaaab", "index": 1, "delta": [0, 0, 1]})"},
        {"spline.point.remove", R"({"id": "aaaaab", "index": 2})"},
        {"spline.sweep", R"({"id": "aaaaab", "preset": "road", "step": 2})"},
        {"spline.point.width", R"({"id": "aaaaab", "index": 1, "width": 12})"},
        {"spline.point.roll", R"({"id": "aaaaab", "indices": [0, 2], "roll": -8})"},
        {"spline.point.move", R"({"id": "aaaaab", "indices": [2, 0], "positions": [[21, 0, 15], [1, 0, 15.5]], "merge": false})"},
        {"spline.array", R"({"id": "aaaaab", "mesh": "00000000000000a1", "interval": 8})"},
        {"spline.corridor.apply", R"({"id": "aaaaab", "heightmaps": [{"path": "terrain/a.png", "origin": [0, 0], "spacing": 2}], "width": 6, "shoulder": 8})"},
        {"spline.info", R"({"id": "aaaaab"})"},
    };
    int id = 10;
    for (const auto& [name, json] : calls) {
        std::vector<std::string> args = {"edit", name, "--project", cli_root, "--scene", "main"};
        const j::Value params = parse(json);
        for (const auto& [k, v] : params.as_object()) {
            std::string text = v.type() == j::Type::String ? v.as_string() : j::write(v);
            std::erase_if(text, [](char ch) { return ch == '\n' || ch == ' '; });  // one shell word per pair
            args.push_back(k + "=" + text);
        }
        std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, res));
        j::Value cli = parse(res.stdout_text);
        const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":)" + std::to_string(id++) + R"(,"method":"tools/call","params":{"name":")" + name + R"(","arguments":)" + json + "}}");
        const j::Value r = parse(reply);
        const j::Value* content = r.find("result") != nullptr ? r.find("result")->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content == nullptr) { std::printf("    %s: %s\n      cli %s\n", name, reply.c_str(), res.stdout_text.c_str()); continue; }
        j::Value mcp = parse(content->as_array()[0].find("text")->as_string());
        for (j::Value* v : {&cli, &mcp}) v->erase("edits");
        JAGE_CHECK(j::write(cli) == j::write(mcp));
        if (j::write(cli) != j::write(mcp)) std::printf("    %s\n      cli %s\n      mcp %s\n", name, j::write(cli).c_str(), j::write(mcp).c_str());
    }
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(p::read_file(p::join(cli_root, "assets/terrain/a.png"), a) && p::read_file(p::join(o.root, "assets/terrain/a.png"), b) && a == b);
    JAGE_CHECK(a != std::vector<std::uint8_t>() && !a.empty());
    (void)p::remove_directory(cli_root);
}

// Undoing spline.corridor.apply heightmap writes goes through FileTransaction and refuses overwriting an external edit unattended.
JAGE_TEST(spline, corridor_apply_undo_refuses_outside_heightmap_edit_and_keeps_it_on_replace) {
    Open o("corridor-guarded");
    const std::string tile = p::join(o.root, "assets/terrain/a.png");
    JAGE_CHECK(write_flat(tile, 33, 30000));
    std::vector<std::uint8_t> original, foreign, now;
    JAGE_CHECK(p::read_file(tile, original));
    JAGE_CHECK(o.run("spline.add", R"({"name": "Trail", "points": [[8, 0, 32], [56, 0, 32]], "position": [0, 10, 0]})").ok);
    const std::string maps = R"("heightmaps": [{"path": "terrain/a.png", "origin": [0, 0], "spacing": 2}])";
    JAGE_CHECK(o.run("spline.corridor.apply", "{" + maps + R"(, "width": 8, "shoulder": 12})").ok);
    JAGE_CHECK(write_flat(tile, 33, 12345) && p::read_file(tile, foreign) && foreign != original);
    JAGE_CHECK(!o.run("edit.undo", "{}").ok && p::read_file(tile, now) && now == foreign);
    JAGE_CHECK(o.run("edit.undo", R"({"files": "replace"})").ok && p::read_file(tile, now) && now == original);
    JAGE_CHECK(o.run("edit.redo", "{}").ok && p::read_file(tile, now) && now == foreign);
}

// A ground patch as wide as its corridor's bed keeps the corridor in a built client's chunk, and so does a river, which falls over the
// corridor's drop there as on the server; a corridor alone stays out of it.
JAGE_TEST(spline, a_ground_patch_keeps_its_corridor_in_the_client_chunk) {
    namespace st = jage::streaming;
    sp::link_spline_components();
    jage::scene::Document doc;
    const auto trail = [&](const char* name, bool patch) {
        jage::scene::Entity& e = doc.create(name, {});
        e.components["Transform"] = j::Value(j::Object{});
        e.components["Spline"] = parse(R"({"points": [[0, 0, 0], [10, 0, 0], [20, 0, 0]]})");
        e.components["SplineCorridor"] = parse(R"({"width": 4})");
        if (patch) e.components["GroundPatch"] = parse(R"({"width": 0})");
    };
    trail("Trail", true);
    trail("Road", false);
    {
        jage::scene::Entity& e = doc.create("Beck", {});
        e.components["Transform"] = j::Value(j::Object{});
        e.components["Spline"] = parse(R"({"points": [[0, 4, 20], [10, 4, 20], [20, 0, 20], [30, 0, 20]]})");
        e.components["SplineSweep"] = parse(R"({"profile": [[-3, 0], [3, 0]]})");
        e.components["SplineCorridor"] = parse(R"({"width": 4, "mode": "Carve", "drops": [0, 1, 0, 0]})");
        e.components["Water"] = parse(R"({"kind": "River", "flow_speed": 2})");
    }
    jage::scene::WorldGrid grid;
    grid.cell = 64; grid.count_x = grid.count_z = 1;
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    std::vector<jage::scene::Issue> issues;
    st::ClientPackage pkg;
    std::string error;
    { const bool held = st::bake_client_package(doc, "trails", st::ChunkSlot::cell(grid, 0, 0), bytes, stats, issues) && st::decode_client_package(bytes, pkg, error); JAGE_CHECK(held); if (!held) return; }
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_client_package(world, pkg, rows, error));
    int beds = 0, patches = 0, rivers = 0;
    for (const jage::ecs::Entity e : rows) {
        const auto* bed = world.get_read<sp::SplineCorridor>(e);
        beds += bed != nullptr && bed->width == 4 ? 1 : 0;
        patches += world.has<sp::GroundPatch>(e) ? 1 : 0;
        const bool river = world.has<jage::water::Water>(e);
        JAGE_CHECK((bed != nullptr) == (river || world.has<sp::GroundPatch>(e)));
        if (!river) continue;
        ++rivers;
        const auto falls = jage::water::falls_of(world, e);
        JAGE_CHECK(falls != nullptr && falls->falls.size() == 1);
    }
    std::printf("    %d patch, %d river and %d corridors among %zu rows\n", patches, rivers, beds, rows.size());
    JAGE_CHECK(patches == 1 && rivers == 1 && beds == 2 && rows.size() == 3);
}
