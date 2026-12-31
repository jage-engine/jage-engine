#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;

namespace {
constexpr float kW = 800, kH = 600;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value vec(std::initializer_list<double> v) { j::Array a; for (const double x : v) a.emplace_back(x); return j::Value(std::move(a)); }
template <class A, class B> bool near(A a, B b, double tolerance = 1e-3) { return std::fabs(static_cast<double>(a) - static_cast<double>(b)) <= tolerance; }

struct Fixture {
    jage::test::TempDir dir_owner;
    std::string dir;
    ed::Session s;
    explicit Fixture(const std::string& tag) : dir_owner(tag, false), dir(dir_owner.path()) {
        std::string error;
        JAGE_CHECK(sc::Project::create(dir, "Gizmo", error) && s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
        s.autosave_enabled = false;
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(2.0)}, {"z", j::Value(8.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.2)}, {"fov", j::Value(60.0)}})).ok);
    }
    ~Fixture() { s.close_project(); }
    sc::LocalId entity(const char* name, std::initializer_list<double> position, sc::LocalId parent = {}) {
        j::Object args{{"name", j::Value(name)}};
        if (parent.valid()) args.emplace_back("parent", j::Value(parent.str()));
        JAGE_CHECK(s.run("entity.create", j::Value(std::move(args))).ok);
        const sc::LocalId id = s.primary();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
        set(id, "position", vec(position));
        return id;
    }
    void set(sc::LocalId id, const char* field, j::Value v) { JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value(field)}, {"value", std::move(v)}})).ok); }
    double get(sc::LocalId id, const char* field, std::size_t i) { return s.active()->doc->find(id)->components.at("Transform").find(field)->as_array()[i].as_double(); }
    std::size_t steps() { return s.active()->undo->undo_count(); }
    // a world point in viewport points
    void screen(float x, float y, float z, float& sx, float& sy) { const float w[3] = {x, y, z}; float d = 0; JAGE_CHECK(ed::world_to_view(s.camera, kW, kH, w, sx, sy, d)); }
    std::string pick(float x, float y) {
        const ed::CommandResult r = s.run("gizmo.pick", obj({{"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y))}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
        return r.ok ? r.value.find("handle")->as_string() : std::string("(") + r.error + ")";
    }
    bool drag(float x0, float y0, float x, float y, bool snap = false) {
        const ed::CommandResult r = s.run("gizmo.drag", obj({{"x0", j::Value(static_cast<double>(x0))}, {"y0", j::Value(static_cast<double>(y0))}, {"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y))},
            {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"snap", j::Value(snap)}}));
        if (!r.ok) std::printf("    gizmo.drag: %s\n", r.error.c_str());
        return r.ok;
    }
};
}  // namespace

// The move gizmo: an axis moves along it, a plane square in it, the centre in the view plane; every update of a drag applies from its start
// and merges into one undo step; snapping rounds to the step; a handle is hit within 8 points.
JAGE_TEST(gizmo, move_handles_drag_along_their_axis_and_plane_as_one_undo_step) {
    Fixture f("editor-gizmo-move");
    const sc::LocalId a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("tool.move").ok);
    const ed::GizmoFrame g = ed::gizmo_frame(f.s, kW, kH);
    JAGE_CHECK(g.valid && g.size > 0);
    float ox, oy, x0, y0, x1, y1, xh, yh;
    f.screen(0, 0, 0, ox, oy);
    JAGE_CHECK(f.pick(ox, oy) == "move-view");
    f.screen(0.6f * g.size, 0, 0, x0, y0);
    JAGE_CHECK(f.pick(x0, y0) == "move-x");
    // within the tolerance of 8 points across the axis, and not beyond it
    JAGE_CHECK(f.pick(x0, y0 + 6) == "move-x" && f.pick(x0, y0 + 12) != "move-x");
    const std::size_t steps = f.steps();
    f.screen(0.6f * g.size + 0.5f, 0, 0, xh, yh);
    f.screen(0.6f * g.size + 1.0f, 0, 0, x1, y1);
    JAGE_CHECK(f.drag(x0, y0, xh, yh) && f.drag(x0, y0, x1, y1));
    JAGE_CHECK(near(f.get(a, "position", 0), 1.0) && near(f.get(a, "position", 1), 0) && near(f.get(a, "position", 2), 0));
    JAGE_CHECK(f.steps() == steps + 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && near(f.get(a, "position", 0), 0));
    // snapping: Command held, steps of 0.25 m
    f.screen(0.6f * g.size + 0.6f, 0, 0, x1, y1);
    JAGE_CHECK(f.drag(x0, y0, x1, y1, true) && near(f.get(a, "position", 0), 0.5, 1e-5));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    // the xz square keeps the height
    f.screen(0.33f * g.size, 0, 0.33f * g.size, x0, y0);
    JAGE_CHECK(f.pick(x0, y0) == "move-xz");
    f.screen(0.33f * g.size + 1, 0, 0.33f * g.size - 1, x1, y1);
    JAGE_CHECK(f.drag(x0, y0, x1, y1) && near(f.get(a, "position", 0), 1.0) && near(f.get(a, "position", 1), 0) && near(f.get(a, "position", 2), -1.0));
}

// Rotate rings turn about their axis by a radian per gizmo radius along the ring, snapping to 15 degrees; scale handles scale their axis;
// the transform tool combines arrows, rings and uniform scale; inside the rings the rotate tool turns freely, outside them about the view.
JAGE_TEST(gizmo, rotate_rings_scale_handles_and_the_transform_tool) {
    Fixture f("editor-gizmo-rotate");
    const sc::LocalId a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("tool.rotate").ok);
    const ed::GizmoFrame g = ed::gizmo_frame(f.s, kW, kH);
    const float k = g.size / std::sqrt(2.0f);
    float gx, gy, tx, ty, ox, oy;
    f.screen(k, 0, k, gx, gy);
    JAGE_CHECK(f.pick(gx, gy) == "rotate-y");
    // the ring's tangent at the grabbed point on screen: 40 points along it are half a radian
    f.screen(k + 0.01f, 0, k - 0.01f, tx, ty);
    const float l = std::sqrt((tx - gx) * (tx - gx) + (ty - gy) * (ty - gy)), ux = (tx - gx) / l, uy = (ty - gy) / l;
    JAGE_CHECK(f.drag(gx, gy, gx + ux * 40, gy + uy * 40));
    JAGE_CHECK(near(f.get(a, "rotation", 1), std::sin(0.25), 2e-3) && near(f.get(a, "rotation", 3), std::cos(0.25), 2e-3) && near(f.get(a, "rotation", 0), 0, 1e-5) && near(f.get(a, "rotation", 2), 0, 1e-5));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.drag(gx, gy, gx + ux * 40, gy + uy * 40, true) && near(f.get(a, "rotation", 1), std::sin(15 * 3.14159265 / 180), 1e-4));  // 28.6 degrees snap to 30
    JAGE_CHECK(f.s.run("edit.undo").ok);
    f.screen(0, 0, 0, ox, oy);
    JAGE_CHECK(f.pick(ox + 20, oy) == "rotate-free" && f.pick(ox + ed::kGizmoPoints * 1.15f, oy) == "rotate-view");
    // scale: the x handle by half its screen length is a factor of 1.5, the centre scales uniformly
    JAGE_CHECK(f.s.run("tool.scale").ok);
    float ex, ey, sx, sy;
    f.screen(g.size, 0, 0, ex, ey);
    f.screen(0.9f * g.size, 0, 0, sx, sy);
    JAGE_CHECK(f.pick(sx, sy) == "scale-x" && f.pick(ox, oy) == "scale-uniform");
    JAGE_CHECK(f.drag(sx, sy, sx + (ex - ox) * 0.5f, sy + (ey - oy) * 0.5f) && near(f.get(a, "scale", 0), 1.5, 1e-3) && near(f.get(a, "scale", 1), 1) && near(f.get(a, "scale", 2), 1));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.drag(ox, oy, ox + 20, oy) && near(f.get(a, "scale", 0), std::exp(0.2), 1e-3) && near(f.get(a, "scale", 2), std::exp(0.2), 1e-3));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    // the transform tool: uniform scale at the centre, shorter arrows, the rings around them
    JAGE_CHECK(f.s.run("tool.transform").ok);
    const ed::GizmoFrame t = ed::gizmo_frame(f.s, kW, kH);
    float mx, my;
    f.screen(0.5f * t.size, 0, 0, mx, my);
    JAGE_CHECK(f.pick(ox, oy) == "scale-uniform" && f.pick(mx, my) == "move-x" && f.pick(gx, gy) == "rotate-y");
}

// By value: rotation about the selection's centre or each pivot, local axes, a parent's rotation and scale, children carried by a selected
// parent; each command one undo step; `jage edit transform.move` is the CLI twin.
JAGE_TEST(gizmo, transform_commands_pivot_space_parents_and_the_cli_twin) {
    Fixture f("editor-gizmo-commands");
    const sc::LocalId a = f.entity("A", {-1, 0, 0}), b = f.entity("B", {1, 0, 0});
    f.s.select({a, b}, b);
    const std::size_t steps = f.steps();
    JAGE_CHECK(f.s.run("transform.rotate", obj({{"y", j::Value(90.0)}, {"pivot", j::Value("center")}})).ok && f.steps() == steps + 1);
    JAGE_CHECK(near(f.get(a, "position", 0), 0) && near(f.get(a, "position", 2), 1) && near(f.get(b, "position", 2), -1) && near(f.get(a, "rotation", 1), std::sin(3.14159265 / 4)));
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.run("transform.rotate", obj({{"y", j::Value(90.0)}, {"pivot", j::Value("pivot")}})).ok);
    JAGE_CHECK(near(f.get(a, "position", 0), -1) && near(f.get(b, "position", 0), 1) && near(f.get(b, "rotation", 1), std::sin(3.14159265 / 4)));
    // local space: B turned 90 degrees about y moves along its own x, which is world -z
    JAGE_CHECK(f.s.run("transform.move", obj({{"ids", j::Value(j::Array{j::Value(b.str())})}, {"x", j::Value(1.0)}, {"space", j::Value("local")}})).ok);
    JAGE_CHECK(near(f.get(b, "position", 0), 1) && near(f.get(b, "position", 2), -1));
    // under a parent turned and scaled 2x, a world move of 1 m moves the child 1 m in the world and 0.5 in its parent
    const sc::LocalId parent = f.entity("P", {0, 1, 0});
    f.set(parent, "rotation", vec({0, std::sin(3.14159265 / 4), 0, std::cos(3.14159265 / 4)}));
    f.set(parent, "scale", vec({2, 2, 2}));
    const sc::LocalId child = f.entity("K", {1, 0, 0}, parent);
    const sc::Mat4 before = sc::document_world_matrix(*f.s.active()->doc, child);
    JAGE_CHECK(f.s.run("transform.move", obj({{"ids", j::Value(j::Array{j::Value(child.str())})}, {"x", j::Value(1.0)}, {"space", j::Value("global")}})).ok);
    const sc::Mat4 after = sc::document_world_matrix(*f.s.active()->doc, child);
    JAGE_CHECK(near(after.at(0, 3) - before.at(0, 3), 1) && near(after.at(1, 3), before.at(1, 3)) && near(after.at(2, 3), before.at(2, 3)));
    // a selected parent carries its selected child: only the parent moves
    const double child_x = f.get(child, "position", 0);
    JAGE_CHECK(f.s.run("transform.move", obj({{"ids", j::Value(j::Array{j::Value(parent.str()), j::Value(child.str())})}, {"y", j::Value(2.0)}})).ok);
    JAGE_CHECK(near(f.get(parent, "position", 1), 3) && near(f.get(child, "position", 0), child_x));
    // scale by value: factors along the frame's axes, each entity's own axes take the factor they lie along
    JAGE_CHECK(f.s.run("transform.scale", obj({{"ids", j::Value(j::Array{j::Value(b.str())})}, {"x", j::Value(3.0)}, {"space", j::Value("global")}})).ok);
    JAGE_CHECK(near(f.get(b, "scale", 2), 3) && near(f.get(b, "scale", 0), 1));  // B's local z lies along world x
    std::string error;
    JAGE_CHECK(f.s.save_all(error));
    const std::string ids = "ids=[\"" + a.str() + "\"]";
    const std::string_view args[] = {"edit", "transform.move", "--project", f.dir, "--scene", "main", ids, "x=2"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.stdout_text.find("\"entities\"") != std::string::npos);
    sc::Document saved;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(saved.load(p::join(f.dir, "scenes/main"), issues) && near(saved.find(a)->components.at("Transform").find("position")->as_array()[0].as_double(), 1));
}

// The rect tool: the bounds in the axis plane facing the camera, an edge resizes from the opposite one, inside moves, a corner's outside rotates.
JAGE_TEST(gizmo, rect_tool_resizes_from_the_opposite_edge_moves_and_rotates) {
    Fixture f("editor-gizmo-rect");
    const sc::LocalId a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("tool.rect").ok);
    const ed::GizmoFrame g = ed::gizmo_frame(f.s, kW, kH);
    JAGE_CHECK(g.valid && g.n == 2 && g.u == 0 && g.v == 1 && near(g.rect[0], -0.5) && near(g.rect[2], 0.5));  // the camera looks down -z: the xy plane, a 1 m box around the empty
    float x0, y0, x1, y1;
    f.screen(0.5f, 0, 0, x0, y0);
    JAGE_CHECK(f.pick(x0, y0) == "rect-right");
    f.screen(1.5f, 0, 0, x1, y1);
    JAGE_CHECK(f.drag(x0, y0, x1, y1));
    // twice as wide, its left edge stays: the centre moves half a metre right
    JAGE_CHECK(near(f.get(a, "scale", 0), 2, 2e-3) && near(f.get(a, "scale", 1), 1) && near(f.get(a, "position", 0), 0.5, 2e-3));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    f.screen(0.1f, 0.1f, 0, x0, y0);
    JAGE_CHECK(f.pick(x0, y0) == "rect-move");
    float cx, cy;
    f.screen(0.5f, 0.5f, 0, cx, cy);
    JAGE_CHECK(f.pick(cx + 12, cy - 12) == "rect-rotate");
}

JAGE_TEST(gizmo, affine_transform_entity_drags_matrix_and_updates_nearest_trs) {
    Fixture f("editor-gizmo-affine");
    const sc::LocalId a = f.entity("Sheared", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(a.str())}, {"type", j::Value("AffineTransform")}})).ok);
    j::Array m;
    for (const double v : {1.0, 0.0, 0.0, 0.5, 1.0, 0.0, 0.0, 0.0, -1.0, 1.0, 2.0, 3.0}) m.emplace_back(v);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("AffineTransform")}, {"field", j::Value("matrix")}, {"value", j::Value(std::move(m))}})).ok);
    JAGE_CHECK(f.s.run("transform.move", obj({{"ids", j::Value(j::Array{j::Value(a.str())})}, {"x", j::Value(4.0)}, {"space", j::Value("global")}})).ok);
    const sc::Entity* e = f.s.active()->doc->find(a);
    JAGE_CHECK(e != nullptr && e->components.contains("AffineTransform"));
    const j::Array& out = e->components.at("AffineTransform").find("matrix")->as_array();
    // translation moved +4 on X, shear (0.5) and mirror (-1) preserved, sibling Transform refreshed
    JAGE_CHECK(out.size() == 12 && near(out[3].as_double(), 0.5) && near(out[8].as_double(), -1.0) && near(out[9].as_double(), 5.0) && near(out[10].as_double(), 2.0));
    JAGE_CHECK(near(f.get(a, "position", 0), 5.0) && near(f.get(a, "position", 1), 2.0));
    // far-from-origin double-precision move preserves sub-millimetre digits without single-precision float loss
    const sc::LocalId far_e = f.entity("FarAffine", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(far_e.str())}, {"type", j::Value("AffineTransform")}})).ok);
    j::Array fm;
    for (const double v : {0.0, 0.0, -1.0, 0.0, 1.0, 0.0, 1.0, 0.0, 0.0, 100000.125, 0.0, 0.0}) fm.emplace_back(v);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(far_e.str())}, {"type", j::Value("AffineTransform")}, {"field", j::Value("matrix")}, {"value", j::Value(std::move(fm))}})).ok);
    // space="local" uses AffineTransform's 90-deg Y rotation (+X local -> -Z world), not the stale identity sibling Transform
    JAGE_CHECK(f.s.run("transform.move", obj({{"ids", j::Value(j::Array{j::Value(far_e.str())})}, {"x", j::Value(0.25)}, {"space", j::Value("local")}})).ok);
    const j::Array& fout = f.s.active()->doc->find(far_e)->components.at("AffineTransform").find("matrix")->as_array();
    JAGE_CHECK(std::fabs(fout[9].as_double() - 100000.125) < 1e-9 && std::fabs(fout[11].as_double() + 0.25) < 1e-6);
}

JAGE_TEST(gizmo, a_gizmo_drag_batch_moves_the_running_entity) {
    Fixture f("editor-gizmo-play");
    const auto a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("play.start").ok && f.s.run("tool.move").ok);
    const auto g = ed::gizmo_frame(f.s, kW, kH);
    JAGE_CHECK(g.valid && g.size > 0);
    float x0, y0, x1, y1;
    f.screen(0.6f * g.size, 0, 0, x0, y0);
    f.screen(0.6f * g.size + 1, 0, 0, x1, y1);
    JAGE_CHECK(f.drag(x0, y0, x1, y1));
    const auto e = f.s.play_entity(a);
    JAGE_CHECK(near(f.s.world()->get_read<sc::Transform>(e)->position.x, 1));
    JAGE_CHECK(f.s.run("play.stop").ok && near(f.get(a, "position", 0), 0));
}

// Undo in Play takes back what was changed in Play, in the running world, and leaves the scene's own steps alone.
JAGE_TEST(gizmo, undo_in_play_takes_back_the_plays_edits_and_not_the_scenes) {
    Fixture f("editor-play-undo");
    const auto a = f.entity("A", {0, 0, 0});
    f.set(a, "position", vec({5, 0, 0}));
    const std::size_t scene_steps = f.s.active()->undo->undo_count();
    JAGE_CHECK(f.s.run("play.start").ok);
    const auto x = [&] { return f.s.world()->get_read<sc::Transform>(f.s.play_entity(a))->position.x; };
    const ed::CommandResult none = f.s.run("edit.undo");
    std::printf("    %s\n", none.error.c_str());
    JAGE_CHECK(!none.ok && none.error.find("nothing was changed in this Play") != std::string::npos && near(x(), 5) && near(f.get(a, "position", 0), 5));
    f.set(a, "position", vec({7, 0, 0}));
    f.set(a, "position", vec({9, 0, 0}));
    JAGE_CHECK(near(x(), 9) && f.s.run("edit.undo").ok && near(x(), 7) && f.s.run("edit.undo").ok && near(x(), 5));
    JAGE_CHECK(f.s.run("edit.redo").ok && near(x(), 7) && f.s.run("play.stop").ok);
    JAGE_CHECK(f.s.active()->undo->undo_count() == scene_steps && near(f.get(a, "position", 0), 5));
    JAGE_CHECK(f.s.run("edit.undo").ok && near(f.get(a, "position", 0), 0));
}

// Bug: a hide in Play went onto the scene's own steps, so Undo and the line "N shown. Undo" took back the Play's newest edit instead
JAGE_TEST(gizmo, a_hide_in_play_is_undone_in_play_and_stays_a_step_of_the_scene_after_stop) {
    Fixture f("editor-play-hide");
    const auto a = f.entity("A", {5, 0, 0}), b = f.entity("B", {0, 0, 0});
    f.set(b, "position", vec({3, 0, 0}));
    const std::size_t scene_steps = f.s.active()->undo->undo_count();
    const auto x = [&] { return f.s.world()->get_read<sc::Transform>(f.s.play_entity(a))->position.x; };
    const auto hide = [&](sc::LocalId id) { return f.s.run("view.hide", obj({{"id", j::Value(id.str())}, {"on", j::Value(true)}})).ok; };
    const auto hidden = [&] { return f.s.edit_marks.hidden.size(); };
    const auto turn = [&](const char* command) { const ed::CommandResult r = f.s.run(command); if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str()); return r.ok; };
    ed::Seat client;
    client.name = "Claude (client 8)";
    JAGE_CHECK(f.s.run("play.start").ok);
    f.set(a, "position", vec({7, 0, 0}));
    JAGE_CHECK(hide(a) && hidden() == 1 && f.s.own_step_title(false) == "Hide" && f.s.active()->undo->undo_count() == scene_steps);
    JAGE_CHECK(turn("edit.undo") && hidden() == 0 && near(x(), 7) && turn("edit.redo") && hidden() == 1);
    JAGE_CHECK(f.s.run("view.show_all").ok && hidden() == 0 && ed::shown_step_is_next(f.s) && turn("edit.undo") && hidden() == 1 && near(x(), 7));
    // a client's hide stands in the way of no step of the person's but one of the same object
    { const ed::SeatScope scope(f.s, &client); JAGE_CHECK(hide(b)); }
    JAGE_CHECK(turn("edit.undo") && hidden() == 1 && near(x(), 7) && turn("edit.undo") && near(x(), 5) && hidden() == 1);
    JAGE_CHECK(turn("edit.redo") && near(x(), 7) && turn("edit.redo") && hidden() == 2);
    JAGE_CHECK(f.s.run("view.hide", obj({{"id", j::Value(b.str())}, {"on", j::Value(false)}})).ok && hidden() == 1);
    { const ed::SeatScope scope(f.s, &client); const ed::CommandResult r = f.s.run("edit.undo"); std::printf("    %s\n", r.error.c_str()); JAGE_CHECK(!r.ok && r.error.find("the window changed the same object since") != std::string::npos); }
    // what was hidden stays so after Stop, and each step goes on in the scene, where the edits of the Play are gone
    JAGE_CHECK(f.s.run("play.stop").ok && hidden() == 1 && f.s.active()->undo->undo_count() == scene_steps + 3 && near(f.get(a, "position", 0), 5));
    JAGE_CHECK(turn("edit.undo") && hidden() == 2 && turn("edit.undo") && hidden() == 1 && near(f.get(b, "position", 0), 3) && turn("edit.undo") && near(f.get(b, "position", 0), 0));
}

// Bug: a drag in Play was found by its place in the list, so Escape left it once a client had taken back an older change
JAGE_TEST(gizmo, a_drag_in_play_is_taken_back_after_a_client_undid_an_older_change) {
    Fixture f("editor-play-take-back");
    const auto a = f.entity("A", {5, 0, 0}), b = f.entity("B", {0, 0, 0});
    ed::Seat client;
    client.name = "Claude (client 8)";
    JAGE_CHECK(f.s.run("play.start").ok);
    const auto x = [&](sc::LocalId id) { return f.s.world()->get_read<sc::Transform>(f.s.play_entity(id))->position.x; };
    { const ed::SeatScope scope(f.s, &client); f.set(b, "position", vec({3, 0, 0})); }
    const ed::Session::EditMark press = f.s.edit_mark();
    { const ed::SeatScope scope(f.s, &client); JAGE_CHECK(near(x(b), 3) && f.s.run("edit.undo").ok && near(x(b), 0)); }
    f.set(a, "position", vec({9, 0, 0}));
    JAGE_CHECK(near(x(a), 9));
    f.s.take_back(press);
    JAGE_CHECK(near(x(a), 5) && near(x(b), 0) && f.s.play_steps(false) == 0);
    JAGE_CHECK(f.s.run("play.stop").ok);
}

JAGE_TEST(gizmo, play_adds_and_removes_live_components_and_reports_document_only_changes) {
    Fixture f("editor-play-component");
    const auto a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("play.start").ok);
    const auto e = f.s.play_entity(a);
    const auto args = obj({{"id", j::Value(a.str())}, {"type", j::Value("Transform")}});
    JAGE_CHECK(f.s.run("component.remove", args).ok && !f.s.world()->has<sc::Transform>(e));
    JAGE_CHECK(f.s.run("component.add", args).ok && f.s.world()->has<sc::Transform>(e));
    const auto made = f.s.run("entity.create", obj({{"name", j::Value("B")}}));
    JAGE_CHECK(made.ok && made.value.find("warning") && !f.s.play_entity(sc::LocalId::parse(made.value.find("created")->as_string())).valid());
    JAGE_CHECK(f.s.run("play.stop").ok && !f.s.active()->doc->find_name("B"));
}

JAGE_TEST(gizmo, editing_one_field_keeps_a_running_games_other_transform_values) {
    Fixture f("editor-play-live-transform");
    const auto a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("play.start").ok);
    const auto live = f.s.play_entity(a);
    f.s.world()->get<sc::Transform>(live)->scale.y = 3;
    f.set(a, "position", vec({2, 0, 0}));
    const auto* t = f.s.world()->get_read<sc::Transform>(live);
    JAGE_CHECK(t && t->position.x == 2 && t->scale.y == 3);
    const auto bad = sc::cmd_batch({sc::cmd_set_property(a, "Transform", "position", vec({5, 0, 0})), sc::cmd_set_property(a, "Transform", "missing", vec({1, 0, 0}))});
    JAGE_CHECK(!f.s.apply(bad).ok && f.s.world()->get_read<sc::Transform>(live)->position.x == 2);
    JAGE_CHECK(f.s.run("play.stop").ok && near(f.get(a, "scale", 1), 1));
}

JAGE_TEST(gizmo, editing_one_field_of_another_component_keeps_a_running_games_other_values) {
    Fixture f("editor-play-live-component");
    const auto a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(a.str())}, {"type", j::Value("Camera")}})).ok);
    JAGE_CHECK(f.s.run("play.start").ok);
    const auto live = f.s.play_entity(a);
    auto* camera = f.s.world()->get<jage::renderer::Camera>(live);
    JAGE_CHECK(camera != nullptr);
    if (!camera) return;
    camera->fov = 30;
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("Camera")}, {"field", j::Value("priority")}, {"value", j::Value(5)}})).ok);
    const auto* now = f.s.world()->get_read<jage::renderer::Camera>(live);
    JAGE_CHECK(now && now->priority == 5 && now->fov == 30);
    JAGE_CHECK(f.s.run("play.stop").ok && f.s.active()->doc->find(a)->components.at("Camera").find("priority")->as_int() == 0);
}

// Bug: a drag along one axis rewrote every number through the parent's 32 bit inverse, so axes nobody moved changed their last digits.
// Bug: the step was taken from the 32 bit world position and added to the document's number, so a snap of 0.6 saved 0.49999997.
JAGE_TEST(gizmo, snap_drop_and_move_save_the_exact_number) {
    Fixture f("editor-gizmo-grid");
    const sc::LocalId floor = f.entity("Floor", {0, -1, 0});
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(floor.str())}, {"type", j::Value("Collider")}, {"value", obj({{"shape", j::Value("Box")}, {"size", vec({40, 2, 40})}})}})).ok);
    const sc::LocalId box = f.entity("Box", {0, 0, 0});
    // from the number a command stores (the float's own digits) and from the one a scene file holds
    const auto place = [&](std::initializer_list<double> at, bool file) {
        f.set(box, "position", vec(at));
        if (file) f.s.active()->doc->find(box)->components.at("Transform").set("position", vec(at));
        f.s.select({box}, box);
    };
    const auto saved = [&](std::initializer_list<double> from, const char* command, j::Value args = obj({})) {
        std::string both[2];
        for (const bool file : {false, true}) {
            place(from, file);
            const ed::CommandResult r = f.s.run(command, args);
            if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
            for (std::size_t i = 0; i < 3; ++i) {
                const double v = f.get(box, "position", i);
                both[file] += (i == 0 ? "" : " ") + (static_cast<double>(static_cast<float>(v)) == v ? j::shortest_number(static_cast<float>(v)) : j::shortest_number(v));
            }
        }
        std::printf("    %s: %s, from a file's numbers %s\n", command, both[0].c_str(), both[1].c_str());
        return both[0] == both[1] ? both[0] : std::string("differ");
    };
    const auto step = [&](double v) { JAGE_CHECK(f.s.run("view.snap", obj({{"move", j::Value(v)}, {"world", j::Value(true)}})).ok); };
    step(0.5);
    JAGE_CHECK(saved({0.13, 0.6, 0.3}, "transform.snap") == "0 0.5 0.5");
    step(0.25);
    JAGE_CHECK(saved({0.13, 0.6, 0.3}, "transform.snap") == "0.25 0.5 0.25" && saved({0.12, -0.6, 0.1}, "transform.snap") == "0 -0.5 0");
    step(0.1);
    JAGE_CHECK(saved({0.13, 0.6, 0.3}, "transform.snap") == "0.1 0.6 0.3" && saved({14000.13, 0.62, -9000.28}, "transform.snap") == "14000.1 0.6 -9000.3");
    const j::Value ground = obj({{"colliders", j::Value(true)}, {"align", j::Value(false)}});
    for (const double y : {0.13, 0.6, 0.3}) {
        char want[32];
        (void)std::snprintf(want, sizeof want, "%g 0 0.3", y);
        JAGE_CHECK(saved({y, y, 0.3}, "transform.drop", ground) == want);
    }
    const auto by = [&](double x, double y, double z) { return obj({{"x", j::Value(x)}, {"y", j::Value(y)}, {"z", j::Value(z)}, {"space", j::Value("global")}}); };
    JAGE_CHECK(saved({-0.1, 0.6, 0.3}, "transform.move", by(0.1, -0.6, 0.1)) == "0 0 0.4");
    JAGE_CHECK(saved({0, 0, 0.3}, "transform.move", by(20000, 0, 0.01)) == "20000 0 0.31");  // a centimetre beside 20 km
    // along an own axis of a turned object the other axes keep their numbers
    f.set(box, "rotation", vec({0, std::sin(3.14159265358979 / 4), 0, std::cos(3.14159265358979 / 4)}));
    const auto own = [&](double x, double z) { return obj({{"x", j::Value(x)}, {"z", j::Value(z)}, {"space", j::Value("local")}}); };
    JAGE_CHECK(saved({0.3, 0, 0}, "transform.move", own(10, 0)) == "0.3 0 -10" && saved({0.3, 0, 0}, "transform.move", own(250, 0)) == "0.3 0 -250");
    JAGE_CHECK(saved({0, 0, 0}, "transform.move", own(20000, 0.01)) == "0.01 0 -20000");
    JAGE_CHECK(f.s.run("view.space", obj({{"mode", j::Value("local")}})).ok);
    f.s.tool = "move";
    for (const bool file : {false, true}) {
        place({0.3, 0, 0}, file);
        const double x0 = f.get(box, "position", 0);
        JAGE_CHECK(f.s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(380.0)}, {"y0", j::Value(280.0)}, {"x", j::Value(455.0)}, {"y", j::Value(240.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}})).ok);
        std::printf("    move-x along the own axis: %.9g %.9g %.9g\n", f.get(box, "position", 0), f.get(box, "position", 1), f.get(box, "position", 2));
        JAGE_CHECK(static_cast<float>(f.get(box, "position", 0)) == static_cast<float>(x0) && f.get(box, "position", 1) == 0 && f.get(box, "position", 2) != 0);
    }
    JAGE_CHECK(f.s.run("view.space", obj({{"mode", j::Value("global")}})).ok);
    f.set(box, "rotation", vec({0, 0, 0, 1}));
    // a snapped drag stands on the grid as exactly
    step(0.5);
    f.s.tool = "move";
    for (const double x : {0.13, 0.6, 0.3}) for (const bool file : {false, true}) {
        place({x, 0.6, 0.3}, file);
        const double y0 = f.get(box, "position", 1), z0 = f.get(box, "position", 2);
        const auto drag = [&](double to) {
            return f.s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(380.0)}, {"y0", j::Value(280.0)}, {"x", j::Value(to)}, {"y", j::Value(280.0)}, {"snap", j::Value(!f.s.snap.enabled)},
                {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}})).ok;
        };
        for (const double to : {381.0, 420.0, 330.0}) {
            JAGE_CHECK(drag(to));
            const double at = f.get(box, "position", 0);
            if (at * 2 != std::round(at * 2)) std::printf("    move-x from %g: %.9g\n", x, at);
            const auto held = [&](std::size_t i, double was) { return static_cast<float>(f.get(box, "position", i)) == static_cast<float>(was); };
            JAGE_CHECK(at * 2 == std::round(at * 2) && held(1, y0) && held(2, z0));
        }
    }
}

JAGE_TEST(gizmo, a_drag_changes_only_what_it_moves_and_back_is_the_start) {
    Fixture f("editor-gizmo-exact");
    const sc::LocalId parent = f.entity("P", {14000.3, 3.7, -9000.1});
    f.set(parent, "rotation", vec({0, std::sin(3.14159265358979 / 4), 0, std::cos(3.14159265358979 / 4)}));
    f.set(parent, "scale", vec({1.7, 1.7, 1.7}));
    const sc::LocalId child = f.entity("K", {28.4, 1.1, -3.3}, parent);
    f.set(child, "rotation", vec({0.1825742, 0.3651484, 0.5477226, 0.7302967}));
    f.set(child, "scale", vec({0.3, 0.7, 1.1}));
    const auto text = [&](const char* field, int axis = -1) { const j::Value& v = *f.s.active()->doc->find(child)->components.at("Transform").find(field); return j::write(axis < 0 ? v : v.as_array()[static_cast<std::size_t>(axis)]); };
    const std::string start[3] = {text("position", 0), text("position", 1), text("position", 2)};
    const std::string p0 = text("position"), q0 = text("rotation"), s0 = text("scale");
    const sc::Mat4 at = sc::document_world_matrix(*f.s.active()->doc, child);
    JAGE_CHECK(f.s.run("view.camera", obj({{"x", j::Value(static_cast<double>(at.at(0, 3)) + 3)}, {"y", j::Value(static_cast<double>(at.at(1, 3)) + 2)}, {"z", j::Value(static_cast<double>(at.at(2, 3)) + 8)}, {"yaw", j::Value(0.3)}, {"pitch", j::Value(-0.2)}})).ok);
    f.s.select({child}, child);
    const auto drag = [&](const char* handle, float x, float y) {
        const ed::CommandResult r = f.s.run("gizmo.drag", obj({{"handle", j::Value(handle)}, {"x0", j::Value(380.0)}, {"y0", j::Value(280.0)}, {"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y))},
            {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
        if (!r.ok) std::printf("    %s: %s\n", handle, r.error.c_str());
        return r.ok;
    };
    for (const char* space : {"global", "local"}) {
        JAGE_CHECK(f.s.run("view.space", obj({{"mode", j::Value(space)}})).ok);
        for (const char* handle : {"move-x", "move-y", "rotate-y", "scale-x"}) {
            f.s.tool = "transform";
            const std::size_t steps = f.steps();
            const std::string kind(handle);
            for (int i = 1; i <= 7; ++i) JAGE_CHECK(drag(handle, 380 + 7.3f * static_cast<float>(i), 280 - 3.1f * static_cast<float>(i)));
            const bool moves = kind.starts_with("move"), turns = kind.starts_with("rotate");
            JAGE_CHECK((text("position") == p0) == !moves && (text("rotation") == q0) == !turns && (text("scale") == s0) == !(kind == "scale-x"));
            // the parent's quarter turn lays the world's x along the child's z, its y along y
            if (moves && std::string(space) == "global")
                for (int a = 0; a < 3; ++a) JAGE_CHECK((text("position", a) == start[a]) == (a != (kind == "move-x" ? 2 : 1)));
            JAGE_CHECK(drag(handle, 380, 280));
            JAGE_CHECK(text("position") == p0 && text("rotation") == q0 && text("scale") == s0 && f.steps() == steps + 1);
            if (text("position") != p0 || text("rotation") != q0 || text("scale") != s0) std::printf("    %s %s: %s %s %s\n", space, handle, text("position").c_str(), text("rotation").c_str(), text("scale").c_str());
            JAGE_CHECK(f.s.run("edit.undo").ok && text("position") == p0);
        }
    }
    // align writes the one axis it aligns
    const sc::LocalId other = f.entity("O", {14010, 40, -9000}, {});
    f.s.select({child, other}, other);
    JAGE_CHECK(f.s.run("transform.align", obj({{"axis", j::Value("y")}, {"to", j::Value("max")}, {"by", j::Value("position")}})).ok);
    JAGE_CHECK(text("position", 0) == start[0] && text("position", 2) == start[2] && text("position", 1) != start[1]);
}

// Bug: Alt pressed or let go in the middle of a rect drag left the position written before it, and one drag was two undo steps.
JAGE_TEST(gizmo, alt_changed_in_the_middle_of_a_rect_drag_counts_for_the_whole_drag_in_one_step) {
    Fixture f("editor-gizmo-midway");
    const sc::LocalId a = f.entity("A", {0, 0, 0});
    JAGE_CHECK(f.s.run("tool.rect").ok);
    float x0, y0, x1, y1;
    f.screen(0.5f, 0, 0, x0, y0);
    f.screen(1.5f, 0, 0, x1, y1);
    const auto at = [&](float x, bool alt) {
        return f.s.run("gizmo.drag", obj({{"x0", j::Value(static_cast<double>(x0))}, {"y0", j::Value(static_cast<double>(y0))}, {"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y1))},
            {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"handle", j::Value("rect-right")}, {"symmetric", j::Value(alt)}})).ok;
    };
    const std::size_t steps = f.s.active()->undo->undo_count();
    const std::string start = j::write(f.s.active()->doc->find(a)->components.at("Transform"));
    for (const bool alt_last : {true, false}) {
        JAGE_CHECK(at((x0 + x1) / 2, !alt_last) && at(x1, !alt_last) && at(x1, alt_last));
        std::printf("    Alt %s last: width %.4f, middle %.4f, %zu steps\n", alt_last ? "held" : "let go", f.get(a, "scale", 0), f.get(a, "position", 0), f.s.active()->undo->undo_count() - steps);
        JAGE_CHECK(near(f.get(a, "scale", 0), alt_last ? 3 : 2, 2e-3) && near(f.get(a, "position", 0), alt_last ? 0 : 0.5, 2e-3));
        JAGE_CHECK(f.s.active()->undo->undo_count() == steps + 1 && f.s.run("edit.undo").ok);
        JAGE_CHECK(j::write(f.s.active()->doc->find(a)->components.at("Transform")) == start);
        JAGE_CHECK(f.s.run("edit.redo").ok && near(f.get(a, "scale", 0), alt_last ? 3 : 2, 2e-3) && f.s.run("edit.undo").ok);
    }
}
