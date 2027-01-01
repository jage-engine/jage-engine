// The Scene view's spline tool (manual 14, "Spline tool"): one test per acceptance line, driven by pointer and key events.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/project.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/element.hpp"
#include "jage/editor/scene_handles.hpp"
#include "spline_tool.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sp = jage::spline;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value vec(double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); }

struct Tool {
    jage::test::TempDir root;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    jage::scene::LocalId spline;
    bool ok = false;
    explicit Tool(const char* tag, const std::vector<std::array<double, 3>>& points) : root(std::string("spline-tool-") + tag, false) {
        std::string error;
        (void)jage::scene::Project::create(root.path(), "tool", error);
        s.autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(s, true);
        ok = app->init(error) && app->open_project(root.path(), error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr);
        if (!ok) { std::printf("    %s\n", error.c_str()); return; }
        app->set_size(1440, 900);
        // a greybox slab whose top is the ground at y 0
        ok = s.run("csg.combine.create", obj({{"position", vec(0, -10, 0)}})).ok && s.run("csg.brush.create", obj({{"parent", j::Value(s.primary().str())}, {"shape", j::Value("Box")}, {"size", vec(60, 20, 60)}})).ok;
        j::Array pts;
        for (const auto& q : points) pts.emplace_back(vec(q[0], q[1], q[2]));
        ok = ok && s.run("spline.add", obj({{"name", j::Value("River")}, {"points", j::Value(std::move(pts))}})).ok;
        spline = s.primary();
        ok = ok && s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(16.0)}, {"z", j::Value(16.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.8)}, {"fov", j::Value(60.0)}})).ok;
        ok = ok && s.run("view.snap", obj({{"enabled", j::Value(false)}})).ok;
        frames(2);
    }
    void frames(int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(app->frame(0.016f)); }
    jage::ui::Element* find(const char* name) { return app->main_window().doc->root().find(name); }
    jage::ui::Element& canvas() { return *find("viewport-canvas"); }
    std::array<float, 2> screen(double x, double y, double z) {
        const jage::ui::Rect r = canvas().box().world;
        const float w[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        float sx = 0, sy = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, w, sx, sy, depth));
        return {r.x + sx, r.y + sy};
    }
    void pointer(const char* kind, std::array<float, 2> at, bool shift = false, bool ctrl = false) {
        jage::ui::Element& c = canvas();
        c.on_pointer(c, jage::ui::PointerEventRef{kind, at[0], at[1], 1, 0, 0, shift, ctrl, false});
    }
    void click(std::array<float, 2> at, bool shift = false, bool ctrl = false) { pointer("down", at, shift, ctrl); pointer("up", at, shift, ctrl); frames(1); }
    void drag(std::array<float, 2> from, std::array<float, 2> to, bool shift = false, bool ctrl = false) {
        pointer("down", from, shift, ctrl);
        for (int i = 1; i <= 6; ++i) pointer("move", {from[0] + (to[0] - from[0]) * static_cast<float>(i) / 6, from[1] + (to[1] - from[1]) * static_cast<float>(i) / 6}, shift, ctrl);
        pointer("up", to, shift, ctrl);
        frames(1);
    }
    void key(p::Key k) { p::Event e; e.type = p::EventType::KeyDown; e.key = k; app->handle_event(e); frames(1); }
    const j::Value& component(const char* type) { return s.active()->doc->find(spline)->components.at(type); }
    std::vector<std::array<double, 3>> points() {
        std::vector<std::array<double, 3>> out;
        const j::Array& all = component("Spline").find("points")->as_array();
        for (const j::Value& q : all) out.push_back({q.as_array()[0].as_double(), q.as_array()[1].as_double(), q.as_array()[2].as_double()});
        return out;
    }
    std::vector<double> list(const char* field) { std::vector<double> out; const j::Array& all = component("SplineSweep").find(field)->as_array(); for (const j::Value& v : all) out.push_back(v.as_double()); return out; }
    std::array<float, 2> point(std::size_t i) { const auto q = points()[i]; return screen(q[0], q[1], q[2]); }
    // With JAGE_SPLINE_TOOL_STILLS set: the Scene panel at full resolution as <dir>/<name>.png, for the ticket's evidence.
    void still(const char* name) {
        std::string dir, error;
        if (!p::get_env("JAGE_SPLINE_TOOL_STILLS", dir) || dir.empty()) return;
        frames(2);
        std::vector<std::uint8_t> window;
        if (!app->screenshot(window, error) || window.size() % (std::size_t{1440} * 4) != 0) { std::printf("    still %s: %s\n", name, error.c_str()); return; }
        const jage::ui::Rect panel = find("panel-viewport")->box().world;
        if (panel.y + panel.height > static_cast<float>(window.size() / (std::size_t{1440} * 4))) { std::printf("    still %s: the Scene panel reaches past the window\n", name); return; }
        jage::assets::Image img;
        img.width = static_cast<std::uint32_t>(panel.width);
        img.height = static_cast<std::uint32_t>(panel.height);
        for (std::size_t y = static_cast<std::size_t>(panel.y); y < static_cast<std::size_t>(panel.y + panel.height); ++y)
            img.pixels.insert(img.pixels.end(), window.begin() + static_cast<std::ptrdiff_t>((y * 1440 + static_cast<std::size_t>(panel.x)) * 4), window.begin() + static_cast<std::ptrdiff_t>((y * 1440 + static_cast<std::size_t>(panel.x) + img.width) * 4));
        JAGE_CHECK(p::write_file(p::join(dir, std::string(name) + ".png"), jage::assets::encode_png(img)));
    }
};
bool near(double a, double b, double tolerance = 1e-4) { return std::fabs(a - b) <= tolerance; }
const std::vector<std::array<double, 3>> kRiver = {{-8, 1, 0}, {-3, 1, 2}, {2, 1, -2}, {7, 1, 0}};
}  // namespace

// The tool and its shortcut: clicks select points (Shift adds), the move gizmo drags the selection with the move step, one undo step.
JAGE_TEST(spline_tool, clicks_select_points_and_the_gizmo_moves_them_with_snapping_as_one_undo_step) {
    if (!jage::test::require_native_backend("the spline tool in the scene view")) return;
    Tool t("select", kRiver);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    JAGE_CHECK(t.find("tool-spline") != nullptr && t.find("viewport-spline-bar") == nullptr);
    t.key(p::Key::U);
    JAGE_CHECK(t.s.tool == "spline" && ed::spline_tool_active(t.s) && t.find("tool-spline")->has_class("jage-seg--on") && t.find("viewport-spline-bar") != nullptr);
    t.click(t.point(1));
    JAGE_CHECK(ed::spline_tool_points(t.s) == std::vector<std::size_t>{1});
    t.click(t.point(2), true);
    JAGE_CHECK(ed::spline_tool_points(t.s) == (std::vector<std::size_t>{1, 2}));
    // the X arrow of the gizmo at the two points' centre, dragged along its screen direction with the 0.5 m move step
    JAGE_CHECK(t.s.run("view.snap", obj({{"enabled", j::Value(true)}, {"move", j::Value(0.5)}})).ok);
    t.frames(1);
    const auto before = t.points();
    const double cx = (before[1][0] + before[2][0]) / 2, cy = (before[1][1] + before[2][1]) / 2, cz = (before[1][2] + before[2][2]) / 2;
    const jage::ui::Rect r = t.canvas().box().world;
    const float origin[3] = {static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(cz)};
    const ed::GizmoFrame f = ed::gizmo_frame_at(t.s, origin, nullptr, r.height);
    const double size = static_cast<double>(f.size);
    const auto grab = t.screen(cx + size * 0.7, cy, cz), tip = t.screen(cx + size, cy, cz);
    const ed::SplineToolHit hit = ed::spline_tool_hit(t.s, r.width, r.height, grab[0] - r.x, grab[1] - r.y);
    JAGE_CHECK(hit.kind == ed::SplineToolHit::Kind::Gizmo && hit.handle == ed::GizmoHandle::MoveX);
    const std::uint64_t edits = t.s.edit_count();
    t.drag(grab, {grab[0] + (tip[0] - grab[0]) * 4, grab[1] + (tip[1] - grab[1]) * 4});
    const auto after = t.points();
    const double moved = after[1][0] - before[1][0];
    std::printf("    two points moved %.4f m along x\n", moved);
    JAGE_CHECK(moved > 0.4 && near(std::remainder(moved, 0.5), 0) && near(after[2][0] - before[2][0], moved));
    for (const std::size_t i : {std::size_t{1}, std::size_t{2}}) JAGE_CHECK(after[i][1] == before[i][1] && after[i][2] == before[i][2]);
    JAGE_CHECK(after[0] == before[0] && after[3] == before[3] && t.s.edit_count() > edits);
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points() == before);
    // one point grabbed by itself moves in the view plane; Escape during a drag puts it back
    t.click(t.point(0));
    JAGE_CHECK(ed::spline_tool_points(t.s) == std::vector<std::size_t>{0});
    const auto p0 = t.point(0);
    t.drag(p0, {p0[0] + 80, p0[1]});
    JAGE_CHECK(t.points()[0][0] > before[0][0] + 1 && t.s.run("edit.undo").ok && t.points() == before);
    t.pointer("down", p0);
    t.pointer("move", {p0[0] + 60, p0[1]});
    JAGE_CHECK(t.points()[0] != before[0]);
    t.key(p::Key::Escape);
    t.pointer("up", {p0[0] + 60, p0[1]});
    JAGE_CHECK(t.points() == before);
    // a step that wrote files during the drag is not what Escape takes back
    ed::FilePlan plan("Import");
    plan.write("data/made.json", "made");
    ed::FileResult files;
    t.pointer("down", p0);
    t.pointer("move", {p0[0] + 60, p0[1]});
    JAGE_CHECK(t.points()[0] != before[0] && t.s.apply_files(plan, files).ok);
    t.key(p::Key::Escape);
    t.pointer("up", {p0[0] + 60, p0[1]});
    JAGE_CHECK(t.points() == before && p::exists(p::join(t.root.path(), "data/made.json")));
}

// A click on the curve inserts a point there, Ctrl-click on the ground appends at the nearer end, Delete removes the selection; widths follow.
JAGE_TEST(spline_tool, clicks_insert_on_the_curve_append_at_either_end_and_delete_removes_points) {
    if (!jage::test::require_native_backend("the spline tool in the scene view")) return;
    Tool t("insert", kRiver);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    JAGE_CHECK(t.s.run("spline.sweep", obj({{"preset", j::Value("river")}, {"widths", j::Value(j::Array{j::Value(4.0), j::Value(5.0), j::Value(6.0), j::Value(4.0)})}})).ok && t.s.run("tool.spline").ok);
    t.frames(1);
    std::vector<sp::Vec3d> local;
    for (const auto& q : kRiver) local.push_back({q[0], q[1], q[2]});
    const sp::Curve curve = sp::Curve::build(local, false, 0.5, 32);
    const double mid = (curve.distance_at_segment(1) + curve.distance_at_segment(2)) / 2;
    const sp::Vec3d on = curve.evaluate(mid).position;
    t.pointer("move", t.screen(on.x, on.y, on.z));
    t.still("insert-on-the-curve");
    t.click(t.screen(on.x, on.y, on.z));
    JAGE_CHECK(t.points().size() == 5 && ed::spline_tool_points(t.s) == std::vector<std::size_t>{2} && t.list("widths").size() == 5);
    JAGE_CHECK(near(t.points()[2][0], on.x, 0.05) && near(t.points()[2][2], on.z, 0.05) && t.list("widths")[2] > 5 && t.list("widths")[2] < 6);
    // Ctrl-click on the slab beyond each end: on the ground, at the end it is nearer to
    t.click(t.screen(12, 0, 0), false, true);
    JAGE_CHECK(t.points().size() == 6 && near(t.points()[5][0], 12, 0.05) && near(t.points()[5][1], 0, 0.01) && ed::spline_tool_points(t.s) == std::vector<std::size_t>{5});
    t.click(t.screen(-13, 0, 1), false, true);
    JAGE_CHECK(t.points().size() == 7 && near(t.points()[0][0], -13, 0.05) && near(t.points()[0][1], 0, 0.01) && t.list("widths").size() == 7);
    // Delete removes the selected points, their widths with them, in one undo step
    t.click(t.point(3));
    t.click(t.point(4), true);
    const auto before = t.points();
    t.key(p::Key::Delete);
    JAGE_CHECK(t.points().size() == 5 && t.list("widths").size() == 5 && ed::spline_tool_points(t.s).empty());
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points() == before);
}

// Width handles of a selected point drag across the curve; the bar sets width, roll and tension; each edit is one undo step.
JAGE_TEST(spline_tool, width_handles_drag_across_the_curve_and_the_bar_sets_width_roll_and_tension) {
    if (!jage::test::require_native_backend("the spline tool in the scene view")) return;
    Tool t("width", kRiver);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    JAGE_CHECK(t.s.run("spline.sweep", obj({{"preset", j::Value("river")}})).ok && t.s.run("tool.spline").ok);
    t.frames(1);
    t.click(t.point(2));
    const jage::ui::Rect r = t.canvas().box().world;
    // the right handle: 2 m from the point along the binormal of its frame
    std::vector<sp::Vec3d> local;
    for (const auto& q : t.points()) local.push_back({q[0], q[1], q[2]});
    const sp::Curve curve = sp::Curve::build(local, false, 0.5, 32);
    const double at[1] = {curve.distance_at_segment(2)};
    const sp::Frame f = sp::build_frames(curve, at).front();
    const auto handle = t.screen(local[2].x + f.binormal.x * 2, local[2].y + f.binormal.y * 2, local[2].z + f.binormal.z * 2);
    const auto outer = t.screen(local[2].x + f.binormal.x * 5, local[2].y + f.binormal.y * 5, local[2].z + f.binormal.z * 5);
    const ed::SplineToolHit hit = ed::spline_tool_hit(t.s, r.width, r.height, handle[0] - r.x, handle[1] - r.y);
    JAGE_CHECK(hit.kind == ed::SplineToolHit::Kind::Width && hit.index == 2 && hit.side == 1);
    t.drag(handle, outer);
    const std::vector<double> widths = t.list("widths");
    std::printf("    width after the drag %.4f m\n", widths.size() > 2 ? widths[2] : -1.0);
    JAGE_CHECK(widths.size() == 4 && near(widths[2], 10, 0.05) && widths[0] == 4 && widths[1] == 4);
    JAGE_CHECK(t.s.run("edit.undo").ok && t.list("widths").empty());
    // the bar's fields: width and roll of the selected point, tension of the spline
    const auto type = [&](const char* name, const char* text) { jage::ui::Element* e = t.find(name); JAGE_CHECK(e != nullptr); if (e == nullptr) return; e->set_text(text); e->on_change(*e); t.frames(1); };
    type("spline-width", "7");
    type("spline-roll", "15");
    type("spline-tension", "0.25");
    JAGE_CHECK(t.list("widths").size() == 4 && t.list("widths")[2] == 7 && t.list("rolls").size() == 4 && t.list("rolls")[2] == 15 && t.list("rolls")[0] == 0);
    JAGE_CHECK(near(t.component("Spline").find("tension")->as_double(), 0.25));
    t.click(t.point(2));
    t.still("width-roll-tension");
    for (int i = 0; i < 3; ++i) JAGE_CHECK(t.s.run("edit.undo").ok);
    JAGE_CHECK(t.list("widths").empty() && t.list("rolls").empty() && near(t.component("Spline").find("tension")->as_double(), 0.5));
}

// End sets the selected points onto the ground below; with Ground on, a dragged point stays on it.
JAGE_TEST(spline_tool, end_drops_points_onto_the_ground_and_ground_following_keeps_a_drag_on_it) {
    if (!jage::test::require_native_backend("the spline tool in the scene view")) return;
    Tool t("ground", {{-8, 3, 0}, {-3, 2, 2}, {2, 4, -2}, {7, 1.5, 0}});
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    JAGE_CHECK(t.s.run("tool.spline").ok && t.s.run("spline.point.select", obj({{"mode", j::Value("all")}})).ok);
    t.frames(1);
    const auto before = t.points();
    // the keys go to the tool with the pointer over the Scene view, not elsewhere
    t.pointer("leave", t.screen(0, 0, 0));
    const std::uint64_t edits = t.s.edit_count();
    t.key(p::Key::End);
    JAGE_CHECK(t.points() == before);
    if (t.s.edit_count() != edits) JAGE_CHECK(t.s.run("edit.undo").ok);  // the entity's own Drop to Ground took it
    t.pointer("move", t.screen(0, 0, 0));
    t.key(p::Key::End);
    for (const auto& q : t.points()) JAGE_CHECK(near(q[1], 0, 1e-3));
    JAGE_CHECK(t.points()[1][0] == before[1][0] && t.s.run("edit.undo").ok && t.points() == before);
    JAGE_CHECK(t.s.run("tool.spline", obj({{"ground", j::Value(true)}})).ok && ed::spline_tool_ground(t.s));
    t.frames(1);
    t.click(t.point(2));
    const auto from = t.point(2);
    t.drag(from, {from[0] - 70, from[1] + 30});
    JAGE_CHECK(t.points()[2][0] != before[2][0] && near(t.points()[2][1], 0, 1e-3));
}

// A drag whose release never comes (the canvas's cancel) ends there: a later move without a button moves nothing, the panel holds no pointer.
JAGE_TEST(spline_tool, a_drag_ended_by_cancel_is_released_and_the_pointer_moves_nothing) {
    if (!jage::test::require_native_backend("the spline tool in the scene view")) return;
    Tool t("cancel", kRiver);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    JAGE_CHECK(t.s.run("tool.spline").ok);
    t.frames(1);
    t.click(t.point(1));
    const auto p1 = t.point(1);
    const auto before = t.points();
    t.pointer("down", p1);
    t.pointer("move", {p1[0] + 40, p1[1]});
    t.pointer("move", {p1[0] + 60, p1[1]});
    t.pointer("cancel", {p1[0] + 60, p1[1]});
    const auto held = t.points();
    JAGE_CHECK(held[1] != before[1] && !ed::spline_tool_dragging(t.s));
    t.pointer("move", {p1[0] + 200, p1[1] + 80});
    JAGE_CHECK(t.points() == held && !ed::spline_tool_dragging(t.s));
    // the drag is one undo step
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points() == before);
}

// A 200-point river dragged by its middle point: one undo step, the sweep rebuilt on every update, the frame times printed for the ticket.
JAGE_TEST(spline_tool, a_200_point_river_follows_a_drag_in_one_undo_step) {
    if (!jage::test::require_native_backend("the spline tool in the scene view")) return;
    std::vector<std::array<double, 3>> river;
    for (int i = 0; i < 200; ++i) river.push_back({-2000.0 + 20.0 * i, 0.5, 6.0 * std::sin(i * 0.4)});
    Tool t("river", river);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    j::Array widths;
    for (int i = 0; i < 200; ++i) widths.emplace_back(j::Value(6.0 + 3.0 * std::sin(i * 0.15)));
    JAGE_CHECK(t.s.run("spline.sweep", obj({{"preset", j::Value("river")}, {"widths", j::Value(std::move(widths))}})).ok);
    JAGE_CHECK(t.s.run("water.add", obj({{"kind", j::Value("River")}})).ok && t.s.run("tool.spline").ok);
    // the Inspector lists the 200 points and their widths; open, it stretches the dock row and the Scene view far past the window
    JAGE_CHECK(t.s.run("window.close", obj({{"panel", j::Value("inspector")}})).ok);
    JAGE_CHECK(t.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(40.0)}, {"z", j::Value(40.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.8)}, {"fov", j::Value(60.0)}})).ok);
    t.frames(3);
    // the scene view's first frame of the river, as the editor's loop draws it before a person presses
    std::string error;
    JAGE_CHECK(ed::scene_view(t.s).render_now(error));
    const jage::ui::Rect r = t.canvas().box().world;
    const auto at = t.point(100);
    j::Array path;
    for (int i = 0; i <= 40; ++i) path.emplace_back(j::Value(j::Array{j::Value(static_cast<double>(at[0] - r.x) + 4.0 * i), j::Value(static_cast<double>(at[1] - r.y) - 1.5 * i)}));
    const auto before = t.points();
    const j::Value args = obj({{"points", j::Value(std::move(path))}, {"width", j::Value(static_cast<double>(r.width))}, {"height", j::Value(static_cast<double>(r.height))}, {"frames", j::Value(true)}});
    // twice: the second drag is the one a person makes after the first; the first carries what a first press prepares
    ed::CommandResult d = t.s.run("spline.drag", args);
    JAGE_CHECK(d.ok);
    if (!d.ok) { std::printf("    %s\n", d.error.c_str()); return; }
    std::printf("    first drag %s\n", j::write(d.value).c_str());
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points() == before && t.s.run("spline.point.select", obj({{"mode", j::Value("clear")}})).ok);
    t.frames(1);
    d = t.s.run("spline.drag", args);
    JAGE_CHECK(d.ok);
    if (!d.ok) return;
    std::printf("    second drag %s\n", j::write(d.value).c_str());
    t.still("river-drag");
    const auto q = t.points()[100];
    JAGE_CHECK(t.s.run("view.camera", obj({{"x", j::Value(q[0])}, {"y", j::Value(q[1] + 18)}, {"z", j::Value(q[2] + 20)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.7)}, {"fov", j::Value(60.0)}})).ok);
    t.still("river-point");
    const j::Value* sweeps = d.value.find("sweeps");
    JAGE_CHECK(sweeps != nullptr && sweeps->find("full")->as_double() + sweeps->find("ranged")->as_double() >= 30);
    JAGE_CHECK(t.points()[100] != before[100] && t.points()[99] == before[99] && t.points()[101] == before[101]);
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points() == before);
}

JAGE_TEST(spline_tool, a_region_outline_accepts_mouse_insertion_drag_and_undo) {
    if (!jage::test::require_native_backend("the region polygon in the scene view")) return;
    Tool t("region", kRiver);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const auto xz = [](double x, double z) { return j::Value(j::Array{j::Value(x), j::Value(z)}); };
    const j::Value ring(j::Array{xz(-4, -4), xz(4, -4), xz(4, 4), xz(-4, 4)});
    const auto added = t.s.run("region.add", obj({{"points", ring}, {"min_y", j::Value(-1.0)}, {"max_y", j::Value(3.0)}}));
    JAGE_CHECK(added.ok);
    if (!added.ok) return;
    t.spline = t.s.primary();
    t.key(p::Key::U);
    JAGE_CHECK(ed::spline_tool_active(t.s) && t.find("spline-blend") && !t.find("spline-tension"));
    t.click(t.screen(0, 0, 4));
    const auto inserted = t.points();
    JAGE_CHECK(inserted.size() == 5);
    if (inserted.size() != 5) return;
    const auto at = t.point(3);
    t.drag(at, {at[0] + 30, at[1] + 25});
    JAGE_CHECK(t.points() != inserted);
    t.still("environment-region");
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points() == inserted);
    JAGE_CHECK(t.s.run("edit.undo").ok && t.points().size() == 4);
}

JAGE_TEST(spline_tool, scene_handles_are_hit_nearest_first_and_dragged_on_what_they_were_grabbed_on) {
    ed::Session s;
    s.camera.x = 0; s.camera.y = 0; s.camera.z = 10; s.camera.yaw = 0; s.camera.pitch = 0;
    const float w = 800, h = 600;
    const auto seen = [&](double x, double y, double z) { const float at[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}; std::array<float, 2> out{}; float depth = 0; JAGE_CHECK(ed::world_to_view(s.camera, w, h, at, out[0], out[1], depth)); return out; };
    using Kind = ed::SceneHandle::Kind;
    const ed::SceneHandle handles[] = {{7, Kind::Point, {-2, 0, 0}, {}, {}, {}}, {8, Kind::Axis, {2, 0, 0}, {0, 0, 0}, {1, 0, 0}, {}}, {9, Kind::Direction, {0, 2, 0}, {0, 0, 0}, {}, {}}, {10, Kind::Axis, {2, 0, 0}, {0, 0, 0}, {1, 0, 0}, {}}};
    const auto axis = seen(2, 0, 0), nothing = seen(0, 0, 0);
    JAGE_CHECK(ed::scene_handle_hit(s, handles, w, h, axis[0] + 3, axis[1]) == 1 && ed::scene_handle_hit(s, handles, w, h, nothing[0], nothing[1]) == -1);
    std::string error;
    ed::SceneHandleDrag drag;
    // beside the line the value is the nearest place on it, and it goes below 0 on the other side
    const auto left = seen(-3, 0, 0), point = seen(1, 1, 0), right = seen(2, 0, 0);
    JAGE_CHECK(ed::scene_handle_drag(s, handles[1], w, h, left[0], left[1], drag, error) && std::fabs(drag.value + 3) < 1e-3);
    JAGE_CHECK(ed::scene_handle_drag(s, handles[0], w, h, point[0], point[1], drag, error) && std::fabs(drag.position.x - 1) < 1e-3 && std::fabs(drag.position.y - 1) < 1e-3 && std::fabs(drag.position.z) < 1e-3);
    JAGE_CHECK(ed::scene_handle_drag(s, handles[2], w, h, right[0], right[1], drag, error));
    const double length = std::sqrt(drag.direction.x * drag.direction.x + drag.direction.y * drag.direction.y + drag.direction.z * drag.direction.z);
    JAGE_CHECK(std::fabs(length - 1) < 1e-9 && drag.direction.x > 0.9 && std::fabs(drag.direction.y) < 1e-3);
    // a line the view looks along gives no value
    const ed::SceneHandle away{11, Kind::Axis, {0, 0, 2}, {0, 0, 0}, {0, 0, 1}, {}};
    JAGE_CHECK(!ed::scene_handle_drag(s, away, w, h, nothing[0], nothing[1], drag, error) && !error.empty());
}
