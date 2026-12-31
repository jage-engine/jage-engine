#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/geo/geo.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}
j::Value vec(std::initializer_list<double> values) {
    j::Array arr;
    for (const double x : values) arr.emplace_back(x);
    return j::Value(std::move(arr));
}
bool near(double x, double y, double tol = 1e-3) { return std::fabs(x - y) <= tol; }

a::MeshData unit_box(const std::string& name) {
    a::MeshPrimitive q;
    q.name = name;
    const float normals[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& n : normals) {
        const a::Vec3 nn{n[0], n[1], n[2]};
        const a::Vec3 u = std::fabs(n[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) {
            for (const float t : {-1.0f, 1.0f}) {
                q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
                q.normals.push_back(nn);
                q.uv0.push_back({(s + 1.0f) * 0.5f, (t + 1.0f) * 0.5f});
            }
        }
        q.indices.insert(q.indices.end(), {base, base + 3, base + 1, base, base + 2, base + 3});
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

struct ArrangeFixture {
    jage::test::TempDir dir_owner;
    std::string dir;
    ed::Session s;
    std::string mesh_id, mat_id;

    explicit ArrangeFixture(const std::string& tag, bool with_mesh = false) : dir_owner(tag, false), dir(dir_owner.path()) {
        std::string error;
        JAGE_CHECK(sc::Project::create(dir, "Arrange", error));
        if (with_mesh) {
            sc::Project proj;
            JAGE_CHECK(proj.open(dir, error));
            j::Value& settings = proj.settings();
            if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
            j::Object renderer;
            renderer.emplace_back("scene_clipmap", j::Value("off"));
            settings.as_object().emplace_back("renderer", j::Value(std::move(renderer)));
            JAGE_CHECK(proj.save(error));

            a::Model model;
            model.meshes = {unit_box("Box")};
            a::MaterialData mat;
            mat.name = "Grey";
            mat.base_color = {0.6f, 0.6f, 0.6f, 1.0f};
            mat.roughness = 0.8f;
            model.materials = {mat};
            JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::write_file(p::join(dir, "assets/models/box.glb"), a::save_glb(model)));
            a::Database db(dir);
            JAGE_CHECK(db.open());
            db.scan();
            for (const a::AssetRecord& r : db.records()) {
                for (const a::SubAsset& sub : r.subassets) {
                    if (sub.name == "mesh:Box") mesh_id = sub.id.str();
                    if (sub.name == "material:Grey") mat_id = sub.id.str();
                }
            }
            JAGE_CHECK(db.save() && !mesh_id.empty() && !mat_id.empty());
        }
        JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
        s.autosave_enabled = false;
    }

    ~ArrangeFixture() { s.close_project(); }

    sc::LocalId add_entity(const char* name, std::initializer_list<double> pos, sc::LocalId parent = {}, std::initializer_list<double> scale = {1.0, 1.0, 1.0}, bool box_mesh = false) {
        j::Object args{{"name", j::Value(name)}};
        if (parent.valid()) args.emplace_back("parent", j::Value(parent.str()));
        JAGE_CHECK(s.run("entity.create", j::Value(std::move(args))).ok);
        const sc::LocalId id = s.primary();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec(pos)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("scale")}, {"value", vec(scale)}})).ok);
        if (box_mesh) {
            JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("MeshRenderer")},
                {"value", obj({{"mesh", j::Value(mesh_id)}, {"material", j::Value(mat_id)}})}})).ok);
        }
        return id;
    }

    double world_pos(sc::LocalId id, int axis) {
        const sc::Mat4 w = sc::document_world_matrix(*s.active()->doc, id);
        return static_cast<double>(w.at(axis, 3));
    }

    std::size_t undo_count() { return s.active()->undo->undo_count(); }
};
}  // namespace

JAGE_TEST(arrange, align_moves_selection_on_x_y_z_to_min_centre_max_and_primary_in_one_undo_step) {
    ArrangeFixture f("editor-arrange-align", true);
    const sc::LocalId a = f.add_entity("WallA", {0, 2, 1}, {}, {2, 1, 1}, true);   // X bounds [-1, 1]
    const sc::LocalId b = f.add_entity("WallB", {6, 5, 4}, {}, {4, 1, 1}, true);   // X bounds [4, 8]
    const sc::LocalId c = f.add_entity("WallC", {10, 8, -2}, {}, {2, 1, 1}, true); // X bounds [9, 11]

    f.s.select({a, b, c}, b);
    // bounds are the drawn ones; without a device the command aligns the positions: min 0, max 10
    const bool drawn = jage::test::require_native_backend("align by drawn bounds");
    // Align X min by bounds: all left faces move to -1 -> centres at 0, 1, 0
    const std::size_t u0 = f.undo_count();
    const ed::CommandResult r_min = f.s.run("transform.align", obj({{"axis", j::Value("x")}, {"to", j::Value("min")}, {"by", j::Value("bounds")}}));
    JAGE_CHECK(r_min.ok && f.undo_count() == u0 + 1);
    if (drawn) JAGE_CHECK(near(f.world_pos(a, 0), 0.0, 1e-2) && near(f.world_pos(b, 0), 1.0, 1e-2) && near(f.world_pos(c, 0), 0.0, 1e-2));
    else JAGE_CHECK(near(f.world_pos(a, 0), 0.0) && near(f.world_pos(b, 0), 0.0) && near(f.world_pos(c, 0), 0.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.world_pos(a, 0), 0.0) && near(f.world_pos(b, 0), 6.0) && near(f.world_pos(c, 0), 10.0));

    // Align X max by bounds: all right faces move to 11 -> centres at 10, 9, 10
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("x")}, {"to", j::Value("max")}, {"by", j::Value("bounds")}})).ok);
    if (drawn) JAGE_CHECK(near(f.world_pos(a, 0), 10.0, 1e-2) && near(f.world_pos(b, 0), 9.0, 1e-2) && near(f.world_pos(c, 0), 10.0, 1e-2));
    else JAGE_CHECK(near(f.world_pos(a, 0), 10.0) && near(f.world_pos(b, 0), 10.0) && near(f.world_pos(c, 0), 10.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // Align Y centre by position: midpoint of [2, 8] is 5
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("y")}, {"to", j::Value("centre")}, {"by", j::Value("position")}})).ok);
    JAGE_CHECK(near(f.world_pos(a, 1), 5.0) && near(f.world_pos(b, 1), 5.0) && near(f.world_pos(c, 1), 5.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // Align Z to primary (b at z=4)
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("z")}, {"to", j::Value("primary")}, {"by", j::Value("position")}})).ok);
    JAGE_CHECK(near(f.world_pos(a, 2), 4.0) && near(f.world_pos(b, 2), 4.0) && near(f.world_pos(c, 2), 4.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // Child under a 90-degree rotated parent aligns accurately in world space
    const sc::LocalId parent = f.add_entity("Parent", {10, 0, 0});
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(parent.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")},
        {"value", vec({0.0, std::sin(3.141592653589793 / 4.0), 0.0, std::cos(3.141592653589793 / 4.0)})}})).ok);
    const sc::LocalId child = f.add_entity("Child", {0, 0, 2}, parent);  // world x = 12, z = 0
    f.s.select({a, child}, a);
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("x")}, {"to", j::Value("primary")}, {"by", j::Value("position")}})).ok);
    JAGE_CHECK(near(f.world_pos(child, 0), 0.0, 1e-3) && near(f.world_pos(child, 2), 0.0, 1e-3));

    // Error cases
    f.s.select({a}, a);
    JAGE_CHECK(!f.s.run("transform.align").ok);
    f.s.select({a, b}, a);
    JAGE_CHECK(!f.s.run("transform.align", obj({{"axis", j::Value("w")}})).ok);
    JAGE_CHECK(!f.s.run("transform.align", obj({{"to", j::Value("side")}})).ok);
}

JAGE_TEST(arrange, distribute_spaces_selection_evenly_by_positions_and_by_bounds_gaps_in_one_undo_step) {
    ArrangeFixture f("editor-arrange-distribute", true);
    const sc::LocalId a = f.add_entity("LampA", {0, 0, 0}, {}, {2, 1, 1}, true);   // [-1, 1] width 2
    const sc::LocalId b = f.add_entity("LampB", {3, 0, 0}, {}, {4, 1, 1}, true);   // [1, 5] width 4
    const sc::LocalId c = f.add_entity("LampC", {14, 0, 0}, {}, {2, 1, 1}, true);  // [13, 15] width 2

    // By positions: 0, 3, 14 -> 0, 7, 14 in one undo step
    f.s.select({a, b, c}, a);
    const std::size_t u0 = f.undo_count();
    const ed::CommandResult r_pos = f.s.run("transform.distribute", obj({{"axis", j::Value("x")}, {"mode", j::Value("positions")}}));
    JAGE_CHECK(r_pos.ok && f.undo_count() == u0 + 1);
    JAGE_CHECK(near(f.world_pos(a, 0), 0.0) && near(f.world_pos(b, 0), 7.0) && near(f.world_pos(c, 0), 14.0));
    JAGE_CHECK(f.s.run("edit.undo").ok && near(f.world_pos(b, 0), 3.0));

    // the gaps lie between drawn bounds; without a device every object is a point, and the gap is the pivots' spacing
    const bool drawn = jage::test::require_native_backend("distribute by gaps between drawn bounds");
    // By gaps: span = 15 - (-1) = 16, widths = 2 + 4 + 2 = 8 -> gap = 4.0 -> b bounds [5, 9] -> centre 7.0
    const ed::CommandResult r_gap = f.s.run("transform.distribute", obj({{"axis", j::Value("x")}, {"mode", j::Value("gaps")}}));
    JAGE_CHECK(r_gap.ok && near(r_gap.value.find("gap")->as_double(), drawn ? 4.0 : 7.0, 1e-2));
    JAGE_CHECK(near(f.world_pos(a, 0), 0.0, 1e-2) && near(f.world_pos(b, 0), 7.0, 1e-2) && near(f.world_pos(c, 0), 14.0, 1e-2));
    JAGE_CHECK(f.s.run("edit.undo").ok && near(f.world_pos(b, 0), 3.0));

    // Asymmetric widths so gaps differ from positions: widths 1, 4, 3 at x=0.5 ([0,1]), x=4 ([2,6]), x=13.5 ([12,15])
    // span = 15, widths = 8 -> gap = 3.5 -> b moves to [4.5, 8.5] (centre 6.5), whereas positions midpoint is 7.0
    const sc::LocalId p1 = f.add_entity("Box1", {0.5, 0, 5}, {}, {1, 1, 1}, true);
    const sc::LocalId p2 = f.add_entity("Box2", {4.0, 0, 5}, {}, {4, 1, 1}, true);
    const sc::LocalId p3 = f.add_entity("Box3", {13.5, 0, 5}, {}, {3, 1, 1}, true);
    f.s.select({p1, p2, p3}, p1);
    const ed::CommandResult r_asym = f.s.run("transform.distribute", obj({{"axis", j::Value("x")}, {"mode", j::Value("gaps")}}));
    JAGE_CHECK(r_asym.ok && near(r_asym.value.find("gap")->as_double(), drawn ? 3.5 : 6.5, 1e-2));
    JAGE_CHECK(near(f.world_pos(p2, 0), drawn ? 6.5 : 7.0, 1e-2));

    // Fewer than three entities refused
    f.s.select({a, b}, a);
    JAGE_CHECK(!f.s.run("transform.distribute").ok);
}

JAGE_TEST(arrange, align_to_view_and_view_to_selection_round_trip_pose_and_camera_fov) {
    ArrangeFixture f("editor-arrange-view");
    const sc::LocalId cam = f.add_entity("ShotCam", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(cam.str())}, {"type", j::Value("Camera")}, {"value", obj({{"fov", j::Value(45.0)}})}})).ok);
    const sc::LocalId prop = f.add_entity("Prop", {1, 2, 3});

    JAGE_CHECK(f.s.run("view.camera", obj({{"x", j::Value(12.5)}, {"y", j::Value(4.25)}, {"z", j::Value(-7.0)},
        {"yaw", j::Value(0.65)}, {"pitch", j::Value(-0.35)}, {"fov", j::Value(52.0)}})).ok);

    f.s.select({cam, prop}, cam);
    const std::size_t u0 = f.undo_count();
    const ed::CommandResult r_atv = f.s.run("transform.align_to_view");
    JAGE_CHECK(r_atv.ok && f.undo_count() == u0 + 1);
    JAGE_CHECK(near(f.world_pos(cam, 0), 12.5) && near(f.world_pos(cam, 1), 4.25) && near(f.world_pos(cam, 2), -7.0));
    JAGE_CHECK(near(f.world_pos(prop, 0), 12.5) && near(f.world_pos(prop, 1), 4.25) && near(f.world_pos(prop, 2), -7.0));
    const double cam_fov = f.s.active()->doc->find(cam)->components.find("Camera")->second.find("fov")->as_double();
    JAGE_CHECK(near(cam_fov, 52.0, 1e-3));

    // Move Scene view elsewhere, then run view.to_selection on ShotCam: exact round-trip of pose and fov
    JAGE_CHECK(f.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)},
        {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(75.0)}})).ok);
    f.s.select({cam}, cam);
    const ed::CommandResult r_vts = f.s.run("view.to_selection");
    JAGE_CHECK(r_vts.ok && r_vts.value.find("matched_camera")->as_bool());
    JAGE_CHECK(near(static_cast<double>(f.s.camera.x), 12.5) && near(static_cast<double>(f.s.camera.y), 4.25) && near(static_cast<double>(f.s.camera.z), -7.0));
    JAGE_CHECK(near(static_cast<double>(f.s.camera.yaw), 0.65, 1e-3) && near(static_cast<double>(f.s.camera.pitch), -0.35, 1e-3) && near(static_cast<double>(f.s.camera.fov), 52.0, 1e-3));

    // Undo restores both ShotCam (transform + fov) and Prop in one step
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.world_pos(cam, 0), 0.0) && near(f.world_pos(prop, 0), 1.0));
    JAGE_CHECK(near(f.s.active()->doc->find(cam)->components.find("Camera")->second.find("fov")->as_double(), 45.0, 1e-3));
}

JAGE_TEST(arrange, locked_entities_stay_put_and_are_named_across_align_distribute_and_align_to_view) {
    ArrangeFixture f("editor-arrange-locked");
    const sc::LocalId a = f.add_entity("LockedPillar", {0, 0, 0});
    const sc::LocalId b = f.add_entity("FreeLamp1", {3, 0, 0});
    const sc::LocalId c = f.add_entity("FreeLamp2", {12, 0, 0});
    ed::set_locked(f.s, a, true);

    // Align to min: LockedPillar stays at 0 and is named in locked; FreeLamp1 & 2 move to 0
    f.s.select({a, b, c}, a);
    const ed::CommandResult r_align = f.s.run("transform.align", obj({{"axis", j::Value("x")}, {"to", j::Value("min")}, {"by", j::Value("position")}}));
    JAGE_CHECK(r_align.ok);
    const j::Array& locked_align = r_align.value.find("locked")->as_array();
    JAGE_CHECK(locked_align.size() == 1 && locked_align[0].find("name")->as_string() == "LockedPillar");
    JAGE_CHECK(near(f.world_pos(a, 0), 0.0) && near(f.world_pos(b, 0), 0.0) && near(f.world_pos(c, 0), 0.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // Distribute with middle entity locked: middle stays at 3 and is named
    ed::set_locked(f.s, a, false);
    ed::set_locked(f.s, b, true);
    const sc::LocalId d = f.add_entity("FreeLamp3", {15, 0, 0});
    f.s.select({a, b, c, d}, a);
    const ed::CommandResult r_dist = f.s.run("transform.distribute", obj({{"axis", j::Value("x")}, {"mode", j::Value("positions")}}));
    JAGE_CHECK(r_dist.ok);
    const j::Array& locked_dist = r_dist.value.find("locked")->as_array();
    JAGE_CHECK(locked_dist.size() == 1 && locked_dist[0].find("name")->as_string() == "FreeLamp1");
    JAGE_CHECK(near(f.world_pos(a, 0), 0.0) && near(f.world_pos(b, 0), 3.0) && near(f.world_pos(c, 0), 10.0) && near(f.world_pos(d, 0), 15.0));

    // Align to view with one locked, one unlocked: locked stays, unlocked moves
    JAGE_CHECK(f.s.run("view.camera", obj({{"x", j::Value(20.0)}, {"y", j::Value(5.0)}, {"z", j::Value(10.0)}})).ok);
    f.s.select({b, c}, c);
    const ed::CommandResult r_atv = f.s.run("transform.align_to_view");
    JAGE_CHECK(r_atv.ok);
    JAGE_CHECK(r_atv.value.find("locked")->as_array().size() == 1 && r_atv.value.find("locked")->as_array()[0].find("name")->as_string() == "FreeLamp1");
    JAGE_CHECK(near(f.world_pos(b, 0), 3.0) && near(f.world_pos(c, 0), 20.0));

    // All selected locked: refused naming the locked entity
    f.s.select({b}, b);
    const ed::CommandResult r_all_locked = f.s.run("transform.align_to_view");
    JAGE_CHECK(!r_all_locked.ok && r_all_locked.error.find("FreeLamp1") != std::string::npos);

    // Viewing from a locked entity still works (does not edit the entity)
    const ed::CommandResult r_view = f.s.run("view.to_selection");
    JAGE_CHECK(r_view.ok && near(static_cast<double>(f.s.camera.x), 3.0));
}

JAGE_TEST(arrange, arrange_commands_appear_in_entity_menu_command_palette_mcp_and_cli_twin) {
    ArrangeFixture f("editor-arrange-surface");
    const sc::LocalId a = f.add_entity("P1", {0, 0, 0});
    const sc::LocalId b = f.add_entity("P2", {4, 0, 0});
    const sc::LocalId c = f.add_entity("P3", {10, 0, 0});

    // Palette visibility and MCP Open channel class
    for (const char* name : {"transform.align", "transform.distribute", "transform.align_to_view", "view.to_selection"}) {
        const ed::EditorCommand* cmd = ed::find_editor_command(name);
        JAGE_CHECK(cmd != nullptr && !cmd->title.empty());
        JAGE_CHECK(ed::channel_class(name) == ed::ChannelClass::Open);
        const std::vector<ed::PaletteHit> hits = ed::palette_search(cmd->title, 50);
        JAGE_CHECK(std::any_of(hits.begin(), hits.end(), [&](const ed::PaletteHit& h) { return h.command != nullptr && h.command->name == name; }));
    }

    // Entity menu rows and selection-count refusals
    const ed::CommandChoice noop = [](std::string_view, const j::Value&) {};
    f.s.clear_selection();
    const auto find_row = [&](const std::vector<jage::ui::MenuItem>& items, std::string_view name) -> const jage::ui::MenuItem* {
        for (const jage::ui::MenuItem& it : items) if (it.name == name) return &it;
        return nullptr;
    };
    const std::vector<jage::ui::MenuItem> empty_entity = ed::menu_items(f.s, ed::DockLayout{}, "Entity", noop);
    JAGE_CHECK(find_row(empty_entity, "transform.align_to_view") != nullptr && !find_row(empty_entity, "transform.align_to_view")->enabled);
    JAGE_CHECK(find_row(empty_entity, "view.to_selection") != nullptr && !find_row(empty_entity, "view.to_selection")->enabled);
    JAGE_CHECK(find_row(empty_entity, "Align") != nullptr && !find_row(empty_entity, "Align")->items.empty());
    JAGE_CHECK(find_row(empty_entity, "Distribute") != nullptr && !find_row(empty_entity, "Distribute")->items.empty());

    f.s.select({a, b, c}, a);
    const ed::EditorCommand* atv_cmd = ed::find_editor_command("transform.align_to_view");
    JAGE_CHECK(atv_cmd != nullptr && atv_cmd->shortcut == "Cmd+Shift+F");
    const std::vector<jage::ui::MenuItem> three_entity = ed::menu_items(f.s, ed::DockLayout{}, "Entity", noop);
    JAGE_CHECK(find_row(three_entity, "transform.align_to_view")->enabled && find_row(three_entity, "view.to_selection")->enabled);
    JAGE_CHECK(find_row(three_entity, "Align")->items.front().enabled && find_row(three_entity, "Distribute")->items.front().enabled);
    JAGE_CHECK(std::any_of(three_entity.begin(), three_entity.end(), [](const jage::ui::MenuItem& it) { return it.text == "Drop to Ground (Align to Normal)" && it.enabled; }));
    const std::vector<jage::ui::MenuItem> three_view = ed::menu_items(f.s, ed::DockLayout{}, "View", noop);
    JAGE_CHECK(find_row(three_view, "view.to_selection") != nullptr && find_row(three_view, "view.to_selection")->enabled);

    // CLI twin: jage edit transform.align on saved scene
    std::string error;
    JAGE_CHECK(f.s.save_all(error));
    const std::string ids_arg = "ids=[\"" + a.str() + "\",\"" + b.str() + "\",\"" + c.str() + "\"]";
    p::ProcessResult res;
    const std::string_view cli_args[] = {"edit", "transform.align", "--project", f.dir, "--scene", "main", "axis=x", "to=max", "by=position", ids_arg};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, res, 0));
    j::Value cli_out;
    j::ParseError perr;
    JAGE_CHECK(j::parse(res.stdout_text, cli_out, perr) && cli_out.find("target") != nullptr && near(cli_out.find("target")->as_double(), 10.0));
    // Verify CLI twin persisted the aligned positions to disk
    sc::Document saved;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(saved.load(p::join(f.dir, "scenes/main"), issues));
    JAGE_CHECK(near(static_cast<double>(sc::document_world_matrix(saved, a).at(0, 3)), 10.0));
    JAGE_CHECK(near(static_cast<double>(sc::document_world_matrix(saved, b).at(0, 3)), 10.0));
    JAGE_CHECK(near(static_cast<double>(sc::document_world_matrix(saved, c).at(0, 3)), 10.0));
}


JAGE_TEST(arrange, buoyant_cargo_drops_past_the_lake_onto_the_hull_floor) {
    ArrangeFixture f("editor-arrange-dry-floor");
    const auto floor = f.add_entity("Floor", {0, -0.75, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(floor.str())}, {"type", j::Value("Collider")},
                                             {"value", obj({{"shape", j::Value("Box")}, {"size", vec({6, 0.5, 6})}})}})).ok);
    JAGE_CHECK(f.s.run("water.add", obj({{"position", vec({0, -1, 0})}, {"size", vec({20, 2, 20})}})).ok);
    JAGE_CHECK(f.s.run("water.excluder.add", obj({{"id", j::Value(floor.str())}, {"size", vec({6, 4, 6})}, {"waters", j::Value("All")}})).ok);
    const auto cargo = f.add_entity("Cargo", {0, 5, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(cargo.str())}, {"type", j::Value("Buoyant")}})).ok);
    f.s.select({cargo}, cargo);
    const auto result = f.s.run("transform.drop", obj({{"colliders", j::Value(true)}}));
    JAGE_CHECK(result.ok && near(f.world_pos(cargo, 1), -0.5, 1e-2));
}

JAGE_TEST(arrange, drop_to_ground_handles_water_buoyant_and_headless_colliders) {
    ArrangeFixture f("editor-arrange-drop-water");

    // Static collider seabed at y = -4 with size 40x2x40 -> top at y = -3
    const sc::LocalId floor = f.add_entity("Seabed", {0, -4, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(floor.str())}, {"type", j::Value("Collider")},
                                             {"value", obj({{"shape", j::Value("Box")}, {"size", vec({40, 2, 40})}})}})).ok);

    // Lake at y = -1 with size 20x2x20 -> water surface at y = 0 inside |x|<=10, |z|<=10
    const sc::LocalId lake = f.add_entity("Lake", {0, -1, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(lake.str())}, {"type", j::Value("Water")},
                                             {"value", obj({{"kind", j::Value("Lake")}, {"size", vec({20, 2, 20})}})}})).ok);

    // Calm ocean at y = -0.5 outside the lake
    const sc::LocalId ocean = f.add_entity("Ocean", {0, -0.5, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(ocean.str())}, {"type", j::Value("Ocean")},
                                             {"value", obj({{"preset", j::Value("Calm")}, {"weather", j::Value("Manual")}})}})).ok);

    const sc::LocalId crate = f.add_entity("Crate", {0, 5, 0});
    const sc::LocalId boat = f.add_entity("Boat", {2, 5, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(boat.str())}, {"type", j::Value("Buoyant")}})).ok);
    const sc::LocalId offshore = f.add_entity("OffshoreBoat", {15, 5, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(offshore.str())}, {"type", j::Value("Buoyant")}})).ok);
    const sc::LocalId sinker = f.add_entity("Sinker", {15, 5, 2});

    // Auto water mode: Buoyant lands on lake/ocean, non-buoyant drops through water to seabed collider
    f.s.select({crate, boat, offshore, sinker}, crate);
    const ed::CommandResult r_auto = f.s.run("transform.drop", obj({{"colliders", j::Value(true)}}));
    if (!r_auto.ok) std::printf("    %s\n", r_auto.error.c_str());
    JAGE_CHECK(r_auto.ok);
    JAGE_CHECK(r_auto.value.find("on_water") != nullptr && r_auto.value.find("on_water")->as_int() == 2);
    JAGE_CHECK(r_auto.value.find("without_ground") != nullptr && r_auto.value.find("without_ground")->as_int() == 0);
    JAGE_CHECK(near(f.world_pos(crate, 1), -3.0, 1e-2));
    JAGE_CHECK(near(f.world_pos(boat, 1), 0.0, 1e-2));
    JAGE_CHECK(near(f.world_pos(offshore, 1), -0.5, 0.5) && f.world_pos(offshore, 1) > -2.0);
    JAGE_CHECK(near(f.world_pos(sinker, 1), -3.0, 1e-2));

    // One undo restores all four objects
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.world_pos(crate, 1), 5.0) && near(f.world_pos(boat, 1), 5.0) && near(f.world_pos(offshore, 1), 5.0) && near(f.world_pos(sinker, 1), 5.0));

    // Explicit water=surface lands non-buoyant Crate on lake; water=through sinks Buoyant Boat to seabed
    f.s.select({crate}, crate);
    JAGE_CHECK(f.s.run("transform.drop", obj({{"colliders", j::Value(true)}, {"water", j::Value("surface")}})).ok);
    JAGE_CHECK(near(f.world_pos(crate, 1), 0.0, 1e-2));
    f.s.select({boat}, boat);
    JAGE_CHECK(f.s.run("transform.drop", obj({{"colliders", j::Value(true)}, {"water", j::Value("through")}})).ok);
    JAGE_CHECK(near(f.world_pos(boat, 1), -3.0, 1e-2));

    // Aliases: by=pivot for align and mode=pivots for distribute
    const sc::LocalId x1 = f.add_entity("X1", {0, 2, 0});
    const sc::LocalId x2 = f.add_entity("X2", {2, 4, 0});
    const sc::LocalId x3 = f.add_entity("X3", {12, 8, 0});
    f.s.select({x1, x2, x3}, x1);
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("y")}, {"to", j::Value("min")}, {"by", j::Value("pivot")}})).ok);
    JAGE_CHECK(near(f.world_pos(x1, 1), 2.0) && near(f.world_pos(x2, 1), 2.0) && near(f.world_pos(x3, 1), 2.0));
    JAGE_CHECK(f.s.run("transform.distribute", obj({{"axis", j::Value("x")}, {"mode", j::Value("pivots")}})).ok);
    JAGE_CHECK(near(f.world_pos(x1, 0), 0.0) && near(f.world_pos(x2, 0), 6.0) && near(f.world_pos(x3, 0), 12.0));
}

namespace {
double element(const j::Value& component, const char* field, std::size_t i) { return component.find(field)->as_array()[i].as_double(); }

// How far the WorldPosition of `id` stands from its Transform in the level frame at `origin`: metres, and 1 - |dot| of the rotations.
struct Apart { double metres = 1e9, turn = 1e9; };
Apart apart(const sc::Document& doc, sc::LocalId id, const jage::core::Vec3d& origin) {
    const sc::Entity* e = doc.find(id);
    if (e == nullptr || !e->components.contains("WorldPosition") || !e->components.contains("Transform")) return {};
    const j::Value &world = e->components.at("WorldPosition"), &t = e->components.at("Transform");
    jage::geo::WorldPosition at;
    at.ecef = {element(world, "ecef", 0), element(world, "ecef", 1), element(world, "ecef", 2)};
    at.rotation = {element(world, "rotation", 0), element(world, "rotation", 1), element(world, "rotation", 2), element(world, "rotation", 3)};
    const jage::core::geo::LocalFrame frame = jage::core::geo::enu_frame_at(origin);
    const jage::core::Vec3d l = jage::core::geo::to_local(frame, at.ecef);
    const jage::core::Quatd q = jage::geo::local_rotation(frame, at);
    Apart out;
    out.metres = std::hypot(l.x - element(t, "position", 0), l.y - element(t, "position", 1), l.z - element(t, "position", 2));
    out.turn = 1 - std::fabs(q.x * element(t, "rotation", 0) + q.y * element(t, "rotation", 1) + q.z * element(t, "rotation", 2) + q.w * element(t, "rotation", 3));
    return out;
}
}  // namespace

// A root that moves to the top of a scene under the same origin keeps a place on the Earth that stands apart from its Transform.
JAGE_TEST(arrange, a_root_moved_to_a_scene_with_the_same_origin_keeps_its_place_on_the_earth) {
    ArrangeFixture f("editor-arrange-earth-move", true);
    ed::Session& s = f.s;
    std::string error;
    const jage::core::Vec3d home = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const auto origin = [&] {
        const sc::LocalId earth = f.add_entity("Earth", {0, 0, 0});
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(earth.str())}, {"type", j::Value("WorldOrigin")}, {"value", obj({{"ecef", vec({home.x, home.y, home.z})}})}})).ok);
    };
    origin();
    const sc::LocalId buoy = f.add_entity("Buoy", {3, 5, -2});
    const jage::core::Vec3d far = jage::core::geo::from_local(jage::core::geo::enu_frame_at(home), {503, 5, 2});
    s.document("main")->doc->find(buoy)->components["WorldPosition"] = obj({{"ecef", vec({far.x, far.y, far.z})}, {"rotation", vec({0, 0, 0, 1})}});
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    s.set_active("other");
    origin();
    JAGE_CHECK(s.save_all(error));
    const std::string before = j::write(s.document("main")->doc->find(buoy)->components.at("WorldPosition"));
    const ed::CommandResult moved = s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(buoy.str())})}, {"from", j::Value("main")}, {"to", j::Value("other")}}));
    std::printf("    %s\n", moved.error.c_str());
    const sc::Entity* there = s.document("other")->doc->find_name("Buoy");
    JAGE_CHECK(moved.ok && there != nullptr);
    if (there == nullptr) return;
    JAGE_CHECK(j::write(there->components.at("WorldPosition")) == before && element(there->components.at("Transform"), "position", 0) == 3.0);
}

// The floating origin writes the Transform of an entity on the Earth at play: every edit of its place writes its WorldPosition too.
JAGE_TEST(arrange, an_entity_on_the_earth_plays_where_every_edit_put_it) {
    ArrangeFixture f("editor-arrange-earth", true);
    const jage::core::Vec3d home = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const sc::LocalId earth = f.add_entity("Earth", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(earth.str())}, {"type", j::Value("WorldOrigin")}, {"value", obj({{"ecef", vec({home.x, home.y, home.z})}})}})).ok);
    const sc::LocalId floor = f.add_entity("Floor", {0, -4, 0}, {}, {80, 2, 80}, true);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(floor.str())}, {"type", j::Value("Collider")}, {"value", obj({{"shape", j::Value("Box")}})}})).ok);
    const sc::LocalId post = f.add_entity("Post", {-12, 0, 0}, {}, {1, 1, 1}, true);
    const sc::LocalId buoy = f.add_entity("Buoy", {3, 5, -2}, {}, {1, 1, 1}, true);
    // placed by latitude and longitude, its Transform follows
    const jage::core::geo::Geodetic at = jage::core::geo::to_geodetic(jage::core::geo::from_local(jage::core::geo::enu_frame_at(home), {20, 6, 10}));
    JAGE_CHECK(f.s.run("geo.place", obj({{"id", j::Value(buoy.str())}, {"lat", j::Value(at.lat)}, {"lon", j::Value(at.lon)}, {"height", j::Value(at.height)}, {"heading", j::Value(30.0)}})).ok);
    const auto doc = [&]() -> const sc::Document& { return *f.s.active()->doc; };
    const auto value = [&](sc::LocalId id, const char* component) { return j::write(doc().find(id)->components.at(component)); };
    JAGE_CHECK(near(f.world_pos(buoy, 0), 20) && near(f.world_pos(buoy, 1), 6) && near(f.world_pos(buoy, 2), 10) && apart(doc(), buoy, home).metres < 1e-3);
    const auto holds = [&](const char* what, sc::LocalId id) {
        const Apart d = apart(doc(), id, home);
        if (d.metres > 1e-3 || d.turn > 1e-6) std::printf("    after %s the WorldPosition is %.3f m and %.6f from the Transform\n", what, d.metres, d.turn);
        JAGE_CHECK(d.metres <= 1e-3 && d.turn <= 1e-6);
    };
    const auto edit = [&](const char* command, j::Value args, bool moves = true) {
        f.s.select({buoy}, buoy);
        const std::string place = value(buoy, "Transform"), world = value(buoy, "WorldPosition");
        const std::size_t steps = f.undo_count();
        const ed::CommandResult r = f.s.run(command, args);
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        JAGE_CHECK(r.ok && value(buoy, "Transform") != place && (value(buoy, "WorldPosition") != world) == moves);
        holds(command, buoy);
        const std::string placed = value(buoy, "WorldPosition");
        JAGE_CHECK(f.undo_count() == steps + 1 && f.s.run("edit.undo").ok && value(buoy, "Transform") == place && value(buoy, "WorldPosition") == world);
        JAGE_CHECK(f.s.run("edit.redo").ok && value(buoy, "WorldPosition") == placed);
    };
    edit("transform.move", obj({{"x", j::Value(4.0)}, {"y", j::Value(1.0)}}));
    edit("transform.rotate", obj({{"y", j::Value(40.0)}, {"x", j::Value(10.0)}}));
    edit("transform.scale", obj({{"x", j::Value(2.0)}}), false);
    edit("property.set", obj({{"id", j::Value(buoy.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position.0")}, {"value", j::Value(7.33)}}));
    edit("transform.drop", obj({}));
    JAGE_CHECK(f.world_pos(buoy, 1) < 0);
    edit("transform.snap", obj({}));
    f.s.select({buoy, post}, post);
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("z")}, {"to", j::Value("primary")}, {"by", j::Value("position")}})).ok && near(f.world_pos(buoy, 2), 0));
    holds("transform.align", buoy);
    // a drag: many edits of one field, one step
    const std::size_t steps = f.undo_count();
    for (int i = 1; i <= 5; ++i) JAGE_CHECK(f.s.apply(sc::cmd_set_property(buoy, "Transform", "position", vec({i < 4 ? 10.0 + i : 13.0, 2, 3})), i > 1).ok);
    JAGE_CHECK(f.undo_count() == steps + 1);
    holds("a drag", buoy);
    // a copy stands where it is put, and an entity that leaves its parent where it is then
    f.s.select({buoy}, buoy);
    JAGE_CHECK(f.s.run("entity.copy").ok && f.s.run("entity.paste").ok && f.s.primary() != buoy);
    const sc::LocalId copy = f.s.primary();
    holds("entity.paste", copy);
    JAGE_CHECK(f.s.run("transform.move", obj({{"z", j::Value(6.0)}})).ok);
    holds("the copy's move", copy);
    JAGE_CHECK(f.s.run("entity.reparent", obj({{"id", j::Value(copy.str())}, {"parent", j::Value(post.str())}})).ok && f.s.run("transform.move", obj({{"x", j::Value(2.0)}})).ok);
    JAGE_CHECK(f.s.run("entity.reparent", obj({{"id", j::Value(copy.str())}, {"parent", j::Value("")}})).ok);
    holds("entity.reparent", copy);
    // the component added in the inspector takes the place of the entity
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(post.str())}, {"type", j::Value("WorldPosition")}})).ok && near(f.world_pos(post, 0), -12));
    holds("component.add", post);
    // a place whose Transform was never written, far from it, takes a move as a move
    const sc::LocalId ship = f.add_entity("Ship", {1, 0, 0}, {}, {1, 1, 1}, true);
    const jage::core::Vec3d berth = jage::core::geo::from_local(jage::core::geo::enu_frame_at(home), {500, 0, -300});
    f.s.active()->doc->find(ship)->components["WorldPosition"] = obj({{"ecef", vec({berth.x, berth.y, berth.z})}, {"rotation", vec({0, 0, 0, 1})}});  // as a file from before has it
    const auto berth_x = [&] {
        const j::Value& w = doc().find(ship)->components.at("WorldPosition");
        return jage::core::geo::to_local(jage::core::geo::enu_frame_at(home), {element(w, "ecef", 0), element(w, "ecef", 1), element(w, "ecef", 2)}).x;
    };
    JAGE_CHECK(near(berth_x(), 500) && near(f.world_pos(ship, 0), 1));
    f.s.select({ship}, ship);
    JAGE_CHECK(f.s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok);
    std::printf("    a pair that stood apart, moved 1 m: the place at %.3f m east, the Transform at %.3f\n", berth_x(), f.world_pos(ship, 0));
    JAGE_CHECK(near(berth_x(), 501) && near(f.world_pos(ship, 0), 2));
    // the saved file has the new place, and Play starts there
    JAGE_CHECK(f.s.run("scene.save").ok);
    std::vector<sc::Issue> issues;
    sc::Document saved;
    JAGE_CHECK(saved.load(p::join(f.dir, "scenes/main"), issues) && apart(saved, buoy, home).metres < 1e-3 && near(element(saved.find(buoy)->components.at("Transform"), "position", 0), 13));
    JAGE_CHECK(f.s.run("play.start").ok && f.s.run("sim.step", obj({{"count", j::Value(2.0)}})).ok);
    const auto played = [&](std::size_t axis) {
        const sc::Transform* t = f.s.world()->get_read<sc::Transform>(f.s.play_entity(buoy));
        return t == nullptr ? 1e9 : static_cast<double>(axis == 0 ? t->position.x : axis == 1 ? t->position.y : t->position.z);
    };
    JAGE_CHECK(near(played(0), 13) && near(played(1), 2) && near(played(2), 3));
    // an edit while it plays stays too
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(buoy.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec({15, 4, 3})}})).ok && f.s.run("sim.step").ok);
    JAGE_CHECK(near(played(0), 15) && near(played(1), 4));
    f.s.stop();
}

// The same in a Flat world: a Transform's coordinates are the world's in the document and the world's less the origin in Play.
JAGE_TEST(arrange, an_entity_in_a_flat_world_plays_where_every_edit_put_it) {
    ArrangeFixture f("editor-arrange-flat", true);
    const sc::LocalId space = f.add_entity("Space", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(space.str())}, {"type", j::Value("WorldSpaceConfig")}, {"value", obj({{"space", j::Value("Flat")}})}})).ok);
    const sc::LocalId buoy = f.add_entity("Buoy", {3000, 5, -2}, {}, {1, 1, 1}, true);
    const auto placed = [&](const char* component, const char* field, std::size_t axis) { return element(f.s.active()->doc->find(buoy)->components.at(component), field, axis); };
    const auto stands = [&](double x, double y, double z) {
        return near(placed("WorldPosition", "ecef", 0), x) && near(placed("WorldPosition", "ecef", 1), y) && near(placed("WorldPosition", "ecef", 2), z) && near(f.world_pos(buoy, 0), x) &&
               near(f.world_pos(buoy, 1), y) && near(f.world_pos(buoy, 2), z);
    };
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(buoy.str())}, {"type", j::Value("WorldPosition")}})).ok && stands(3000, 5, -2));
    f.s.select({buoy}, buoy);
    JAGE_CHECK(f.s.run("transform.move", obj({{"x", j::Value(4.0)}, {"y", j::Value(1.0)}})).ok && stands(3004, 6, -2));
    JAGE_CHECK(f.s.run("transform.rotate", obj({{"y", j::Value(40.0)}})).ok && stands(3004, 6, -2));
    for (std::size_t i = 0; i < 4; ++i) JAGE_CHECK(near(placed("WorldPosition", "rotation", i), placed("Transform", "rotation", i)));
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(buoy.str())}, {"type", j::Value("WorldPosition")}, {"field", j::Value("ecef")}, {"value", vec({2500, 7, -20})}})).ok && stands(2500, 7, -20));
    JAGE_CHECK(f.s.run("play.start").ok && f.s.run("geo.origin", obj({{"x", j::Value(1000.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}})).ok && f.s.run("sim.step").ok);
    const auto played = [&] { return f.s.world()->get_read<sc::Transform>(f.s.play_entity(buoy))->position; };
    JAGE_CHECK(near(static_cast<double>(played().x), 1500) && near(static_cast<double>(played().z), -20));
    // an edit while it plays, under the moved origin
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(buoy.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec({1510, 8, -20})}})).ok && f.s.run("sim.step").ok);
    const jage::core::Vec3d now = f.s.world()->get_read<sc::WorldPosition>(f.s.play_entity(buoy))->ecef;
    std::printf("    in Play at %.3f, %.3f, %.3f of the world, drawn at x %.3f\n", now.x, now.y, now.z, static_cast<double>(played().x));
    JAGE_CHECK(near(now.x, 2510) && near(now.y, 8) && near(now.z, -20) && near(static_cast<double>(played().x), 1510));
    f.s.stop();
}

// Bug: a WorldPosition whose file lacks the rotation made two undo steps of one drag: its first edit set the component whole, the next ones a field.
JAGE_TEST(arrange, a_drag_of_a_place_on_the_earth_without_its_rotation_is_one_step) {
    ArrangeFixture f("editor-arrange-earth-drag");
    const jage::core::Vec3d home = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const sc::LocalId earth = f.add_entity("Earth", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(earth.str())}, {"type", j::Value("WorldOrigin")}, {"value", obj({{"ecef", vec({home.x, home.y, home.z})}})}})).ok);
    const sc::LocalId ship = f.add_entity("Ship", {50, 0, -30});
    const jage::core::Vec3d berth = jage::core::geo::from_local(jage::core::geo::enu_frame_at(home), {50, 0, -30});
    f.s.active()->doc->find(ship)->components["WorldPosition"] = obj({{"ecef", vec({berth.x, berth.y, berth.z})}});
    const auto value = [&](const char* component) { return j::write(f.s.active()->doc->find(ship)->components.at(component)); };
    const std::string place = value("Transform"), world = value("WorldPosition");
    const std::size_t steps = f.undo_count();
    for (int i = 1; i <= 5; ++i) JAGE_CHECK(f.s.apply(sc::cmd_set_property(ship, "Transform", "position", vec({50.0 + i, 1, -30})), i > 1).ok);
    const Apart d = apart(*f.s.active()->doc, ship, home);
    std::printf("    five edits of one drag: %zu undo steps, %.4f m and %.7f from the Transform\n", f.undo_count() - steps, d.metres, d.turn);
    JAGE_CHECK(f.undo_count() == steps + 1 && d.metres < 1e-3 && d.turn < 1e-6);
    const std::string moved = value("WorldPosition");
    JAGE_CHECK(f.s.run("edit.undo").ok && value("Transform") == place && value("WorldPosition") == world);
    JAGE_CHECK(f.s.run("edit.redo").ok && value("WorldPosition") == moved && near(f.world_pos(ship, 0), 55));
    // the next drag is a step of its own
    JAGE_CHECK(f.s.apply(sc::cmd_set_property(ship, "Transform", "position", vec({60, 1, -30})), false).ok && f.undo_count() == steps + 2);
}

// Bug: an instance of a prefab whose root has both components stood at the prefab's Transform, and its place on the Earth was written over.
JAGE_TEST(arrange, an_instance_stands_at_its_prefabs_place_on_the_earth) {
    ArrangeFixture f("editor-arrange-earth-prefab");
    const jage::core::Vec3d home = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const sc::LocalId earth = f.add_entity("Earth", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(earth.str())}, {"type", j::Value("WorldOrigin")}, {"value", obj({{"ecef", vec({home.x, home.y, home.z})}})}})).ok);
    const jage::core::Vec3d at = jage::core::geo::from_local(jage::core::geo::enu_frame_at(home), {40, 2, -60});
    sc::Document light;
    light.set_name("Light");
    light.set_prefab(true);
    sc::Entity& root = light.create("Light", {});
    root.components["Transform"] = obj({{"position", vec({7, 0, 0})}, {"rotation", vec({0, 0, 0, 1})}, {"scale", vec({1, 1, 1})}});
    root.components["WorldPosition"] = obj({{"ecef", vec({at.x, at.y, at.z})}, {"rotation", vec({0, 0, 0, 1})}});
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(f.s.project()->add_document("Light", "prefab", false, false, &error) && f.s.project()->save_document("Light", light, issues, error));
    const std::size_t steps = f.undo_count();
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("Light")}, {"path", j::Value("prefabs/Light")}})).ok && f.undo_count() == steps + 1);
    const sc::LocalId id = f.s.primary();
    const auto written = [&](std::string_view path) -> const j::Value* {
        const sc::Entity* e = f.s.active()->doc->find(id);
        if (e == nullptr || e->prefab == nullptr) return nullptr;
        for (const sc::Override& o : e->prefab->overrides) if (o.path == path) return &o.value;
        return nullptr;
    };
    const j::Value* place = written("Transform/position");
    const auto axis = [&](std::size_t i) { return place != nullptr && place->as_array().size() == 3 ? place->as_array()[i].as_double() : 1e9; };
    std::printf("    the instance stands at %.3f, %.3f, %.3f\n", axis(0), axis(1), axis(2));
    JAGE_CHECK(near(axis(0), 40) && near(axis(1), 2) && near(axis(2), -60) && written("WorldPosition/ecef") == nullptr);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->find(id) == nullptr);
}

// The first drop of a session on a machine without a graphics driver: the view finds out there, and the drop goes on over the colliders.
JAGE_TEST(arrange, the_first_drop_without_a_graphics_device_lands_on_a_collider) {
    std::string before;
    const bool was_set = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before);
    JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    {
        ArrangeFixture f("editor-arrange-drop-no-device");
        const sc::LocalId floor = f.add_entity("Floor", {0, -4, 0});
        JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(floor.str())}, {"type", j::Value("Collider")},
                                                 {"value", obj({{"shape", j::Value("Box")}, {"size", vec({40, 2, 40})}})}})).ok);
        const sc::LocalId crate = f.add_entity("Crate", {0, 5, 0});
        f.s.select({crate}, crate);
        const ed::CommandResult first = f.s.run("transform.drop");
        if (!first.ok) std::printf("    %s\n", first.error.c_str());
        JAGE_CHECK(first.ok && near(f.world_pos(crate, 1), -3.0, 1e-2) && ed::scene_view(f.s).renderer() == nullptr);
        JAGE_CHECK(f.s.run("edit.undo").ok && f.s.run("transform.drop").ok && near(f.world_pos(crate, 1), -3.0, 1e-2));
    }
    JAGE_CHECK(was_set ? p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", before) : p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
}

JAGE_TEST(arrange, align_and_distribute_stills) {
    const char* stills = std::getenv("JAGE_EDITOR_ALIGN_STILLS");
    if (stills == nullptr || *stills == 0) return;
    if (!jage::test::require_native_backend("editor align stills")) return;
    ArrangeFixture f("editor-arrange-stills", true);
    (void)f.add_entity("Ground", {0, -0.5, 0}, {}, {16.0, 0.2, 10.0}, true);
    (void)f.add_entity("CrateA", {-4.0, 1.2, -1.6}, {}, {1.2, 1.2, 1.2}, true);
    (void)f.add_entity("CrateB", {-1.8, 2.4, 1.4}, {}, {0.8, 1.8, 0.8}, true);
    (void)f.add_entity("CrateC", {1.0, 0.9, -0.8}, {}, {1.6, 1.0, 1.2}, true);
    (void)f.add_entity("CrateD", {4.4, 2.0, 1.8}, {}, {1.0, 1.4, 1.0}, true);
    std::string err;
    JAGE_CHECK(f.s.save_all(err));
    f.s.close_project();

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(err) && app.open_project(f.dir, err));
    if (s.active() == nullptr) JAGE_CHECK(s.open_scene("main", err) != nullptr);
    (void)p::create_directories(stills);
    app.set_dpi(2.0f);
    app.set_size(1280, 720);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.2)}, {"y", j::Value(4.2)}, {"z", j::Value(9.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.34)}, {"fov", j::Value(50.0)}})).ok);
    const auto by_name = [&](std::string_view name) {
        for (const sc::LocalId id : s.active()->doc->all()) if (s.active()->doc->find(id)->name == name) return id;
        return sc::LocalId{};
    };
    const std::vector<sc::LocalId> crates = {by_name("CrateA"), by_name("CrateB"), by_name("CrateC"), by_name("CrateD")};
    s.select(crates, crates.front());
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    const auto save = [&](const char* name) {
        std::vector<std::uint8_t> pixels;
        if (!app.screenshot(pixels, err)) { std::printf("    still %s: %s\n", name, err.c_str()); return; }
        jage::assets::Image img;
        img.width = app.main_window().width;
        img.height = app.main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(stills, std::string(name) + ".png");
        if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
    };
    save("before_align");
    JAGE_CHECK(app.open_menu("Entity/Align"));
    for (int i = 0; i < 2; ++i) JAGE_CHECK(app.frame(0.016f));
    save("entity_align_submenu");
    {
        p::Event esc;
        esc.type = p::EventType::KeyDown;
        esc.key = p::Key::Escape;
        app.handle_event(esc);
        app.handle_event(esc);
    }
    JAGE_CHECK(s.run("transform.align", obj({{"axis", j::Value("z")}, {"to", j::Value("center")}})).ok);
    JAGE_CHECK(s.run("transform.distribute", obj({{"axis", j::Value("x")}, {"mode", j::Value("gaps")}})).ok);
    JAGE_CHECK(s.run("transform.drop").ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    save("after_align_distribute_drop");
}
