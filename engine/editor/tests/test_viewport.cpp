#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "jage/editor/edit_systems.hpp"
#include "scene_tool.hpp"
#include "script_compile.hpp"
#include "thread_reads.hpp"
#include "view_waits.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/gizmos.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/view_tool.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_lock.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/jage_store_range.hpp"
#include "jage/test/reference.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/window_host.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/weather/render.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;

namespace {
constexpr std::uint32_t kW = 320, kH = 180;
constexpr float kWf = 320, kHf = 180;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value json(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

// A unit cube around the origin, a face per four vertices.
a::MeshData box(const std::string& name) {
    a::MeshPrimitive q;
    q.name = name;
    const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& f : n) {
        const a::Vec3 nn{f[0], f[1], f[2]};
        const a::Vec3 u = std::fabs(f[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) for (const float t : {-1.0f, 1.0f}) {
            q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
            q.normals.push_back(nn);
            q.uv0.push_back({(s + 1) / 2, (t + 1) / 2});
        }
        q.indices.insert(q.indices.end(), {base, base + 3, base + 1, base, base + 2, base + 3});
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

a::MaterialData material(const std::string& name, a::Vec4 base) {
    a::MaterialData m;
    m.name = name;
    m.base_color = base;
    m.metallic = 0;
    m.roughness = 0.8f;
    m.emissive = {base.x * 0.25f, base.y * 0.25f, base.z * 0.25f};
    m.double_sided = true;
    return m;
}

std::string sub_id(const a::Database& db, const std::string& name) {
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& s : r.subassets) if (s.name == name) return s.id.str();
    return {};
}

// Three boxes on the ground (the blue one with a small box as its child), a directional light, a camera and an empty.
// The viewport's references pin its own drawing: the project draws without the scene clipmap, whose view is viewport.clipmap's test.
void clipmap_off(const std::string& dir) {
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(dir, error));
    j::Value& settings = project.settings();
    if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
    j::Object renderer;
    renderer.emplace_back("scene_clipmap", j::Value("off"));
    settings.as_object().emplace_back("renderer", j::Value(std::move(renderer)));
    JAGE_CHECK(project.save(error));
}

struct Fixture {
    std::optional<jage::test::TempDir> dir_owner;
    std::string dir;
    sc::LocalId red, green, blue, child, light, camera, empty;
};
Fixture make_project(const std::string& tag, bool transparent = false) {
    Fixture f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(f.dir, "Viewport", error));
    clipmap_off(f.dir);
    a::Model model;
    model.meshes = {box("Box")};
    model.materials = {material("Red", {0.9f, 0.15f, 0.1f, 1}), material("Green", {0.15f, 0.8f, 0.2f, 1}), material("Blue", {0.15f, 0.3f, 0.9f, 1})};
    if (transparent) {
        model.materials[1].alpha = a::MaterialData::Alpha::Blend;
        model.materials[1].base_color.w = 0;
    }
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/models")) && p::write_file(p::join(f.dir, "assets/models/shapes.glb"), a::save_glb(model)));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string mesh = sub_id(db, "mesh:Box"), red = sub_id(db, "material:Red"), green = sub_id(db, "material:Green"), blue = sub_id(db, "material:Blue");
    JAGE_CHECK(db.save() && !mesh.empty() && !red.empty() && !green.empty() && !blue.empty());
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    const auto at = [](float x, float y, float z, float s) { char buf[200]; std::snprintf(buf, sizeof buf, R"({"position": [%g, %g, %g], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [%g, %g, %g]})", static_cast<double>(x), static_cast<double>(y), static_cast<double>(z), static_cast<double>(s), static_cast<double>(s), static_cast<double>(s)); return json(buf); };
    const auto shape = [&](const char* name, sc::LocalId parent, const std::string& mat, float x, float y, float z, float s) {
        sc::Entity& e = doc.create(name, parent);
        e.components["Transform"] = at(x, y, z, s);
        e.components["MeshRenderer"] = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + mat + "\"}");
        return e.id;
    };
    f.red = shape("Red box", {}, red, -1.5f, 0.5f, 0, 1);
    f.green = shape("Green box", {}, green, 0, 0.5f, 0, 1);
    f.blue = shape("Blue box", {}, blue, 1.5f, 0.5f, 0, 1);
    f.child = shape("Child box", f.blue, red, 0, 0.75f, 0, 0.5f);
    sc::Entity& light = doc.create("Sun", {});
    light.components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.2})");
    light.components["Transform"] = json(R"({"position": [-2.0, 3.0, 1.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})");
    f.light = light.id;
    sc::Entity& cam = doc.create("Shot", {});
    cam.components["Camera"] = json(R"({"fov": 50.0, "main": true})");
    cam.components["Transform"] = at(2.5f, 1.2f, 2.5f, 1);
    f.camera = cam.id;
    sc::Entity& empty = doc.create("Spawn", {});
    empty.components["Transform"] = at(-2.5f, 0, 1.5f, 1);
    f.empty = empty.id;
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    return f;
}

// The session's camera 6 m out on +z, 1.5 m up, looking slightly down at the boxes.
void frame_boxes(ed::Session& s) { JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.5)}, {"z", j::Value(6.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.2)}, {"fov", j::Value(60.0)}, {"focus", j::Value(6.0)}})).ok); }

void pixel_of(const ed::Session& s, float x, float y, float z, double& px, double& py) {
    const float w[3] = {x, y, z};
    float sx = 0, sy = 0, depth = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, w, sx, sy, depth));
    px = std::floor(static_cast<double>(sx)); py = std::floor(static_cast<double>(sy));
}

ed::CommandResult pick(ed::Session& s, double x, double y, const char* mode, double w = 1, double h = 1) {
    return s.run("viewport.pick", obj({{"x", j::Value(x)}, {"y", j::Value(y)}, {"rect_width", j::Value(w)}, {"rect_height", j::Value(h)}, {"mode", j::Value(mode)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
}

bool selected(const ed::Session& s, std::initializer_list<sc::LocalId> ids) {
    if (s.selection().size() != ids.size()) return false;
    for (const sc::LocalId id : ids) if (std::find(s.selection().begin(), s.selection().end(), id) == s.selection().end()) return false;
    return true;
}
}  // namespace

JAGE_TEST(viewport, quitting_just_after_stop_keeps_the_tail_of_the_play_recording) {
    const jage::test::TempDir root("trace-quit", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(root.path(), "Trace", error));
    auto& recorder = p::play_recorder();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    ed::Session s;
    s.autosave_enabled = false;
    {
        ed::EditorApp app(s, true);
        const bool opened = app.init(error) && app.open_project(root.path(), error) && app.frame(.016f);
        JAGE_CHECK(opened);
        if (!opened) return;
        s.record_play_starts = true;
        JAGE_CHECK(s.run("game.configure", obj({{"show_on_play", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("window.close", obj({{"panel", j::Value("game")}})).ok && app.frame(.016f));
        JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
        for (const jage::test::HangDeadline wait; !s.play_frames() && wait.open();) JAGE_CHECK(app.frame(.016f));
        for (int i = 0; i < 16; ++i) JAGE_CHECK(app.frame(.016f));
        JAGE_CHECK(s.play_frames() && !s.awaiting_profile_picture() && recorder.recording_play());
        jage::core::profile_point(jage::core::TraceKind::Step, "Before Stop", "Play");
        JAGE_CHECK(s.run("play.stop").ok);
    }
    s.shutdown();
    p::Recording capture;
    JAGE_CHECK(!recorder.busy() && p::read_recording(recorder.path(), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Complete);
    JAGE_CHECK(std::ranges::any_of(capture.rows, [](const auto& row) { return std::string_view(row.name) == "Before Stop"; }));
}

// Clicks through viewport.pick: the box drawn at a pixel, shift adds, command toggles, an empty pixel clears; markers pick lights and empties.
JAGE_TEST(viewport, pick_selects_what_the_renderer_drew_and_selection_changes_undo) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-pick");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);  // the green box's front face
    ed::CommandResult r = pick(s, x, y, "replace");
    JAGE_CHECK(r.ok && selected(s, {f.green}) && s.primary() == f.green);
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    pixel_of(s, -1.5f, 0.5f, 0.5f, x, y);
    JAGE_CHECK(pick(s, x, y, "add").ok && selected(s, {f.green, f.red}) && s.primary() == f.red);
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    JAGE_CHECK(pick(s, x, y, "toggle").ok && selected(s, {f.red}));
    // the child above the blue box is its own pick; the blue box below it the parent's
    pixel_of(s, 1.5f, 1.125f, 0.25f, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.child}));
    pixel_of(s, 1.5f, 0.3f, 0.5f, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.blue}));
    // the empty sky clears the selection; "none" only reports
    JAGE_CHECK(pick(s, 2, 2, "replace").ok && s.selection().empty());
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    r = pick(s, x, y, "none");
    JAGE_CHECK(r.ok && s.selection().empty() && r.value.find("hits")->as_array().size() == 1 && r.value.find("hits")->as_array()[0].as_string() == f.green.str());
    // markers: the light and the empty, picked by their icon
    pixel_of(s, -2.0f, 3.0f, 1.0f, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.light}));
    pixel_of(s, -2.5f, 0, 1.5f, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.empty}));
    // a marquee over the three boxes selects them and the child
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    pixel_of(s, -2.1f, 1.6f, 0.5f, x0, y0);
    pixel_of(s, 2.1f, 0.0f, 0.5f, x1, y1);
    JAGE_CHECK(pick(s, x0, y0, "replace", x1 - x0, y1 - y0).ok && selected(s, {f.red, f.green, f.blue, f.child}));
    // selection changes are undo steps of their own and edit nothing
    const std::uint64_t edits = s.edit_count();
    JAGE_CHECK(s.run("edit.undo").ok && selected(s, {f.empty}) && s.edit_count() == edits);
    JAGE_CHECK(s.run("edit.undo").ok && selected(s, {f.light}));
    JAGE_CHECK(s.run("edit.redo").ok && selected(s, {f.empty}));
    JAGE_CHECK(!s.active()->dirty);
    (void)p::remove_directory(f.dir);
}

// Bug: without a recording, and for a view that draws no more, the report had no row for the renderer's lists.
JAGE_TEST(viewport, the_memory_report_counts_the_lists_of_a_view_that_stands_still) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-memory");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    JAGE_CHECK(pick(s, x, y, "none").ok && ed::scene_view(s).renderer() != nullptr);
    const ed::CommandResult shown = s.run("memory.show");
    const j::Value* parts = shown.ok ? shown.value.find("parts") : nullptr;
    std::int64_t lists = 0;
    if (parts != nullptr) for (const j::Value& part : parts->as_array()) if (part.find("name")->as_string() == "renderer-lists") lists = part.find("bytes")->as_int();
    std::printf("    renderer-lists: %lld bytes after the view's last frame\n", static_cast<long long>(lists));
    JAGE_CHECK(lists > 0);
    (void)p::remove_directory(f.dir);
}

// The id pass draws without the jitter: under the temporal method and under a reference offset of three pixels the boxes' edge pixels
// pick what they pick without either.
JAGE_TEST(viewport, picking_takes_no_jitter) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-pick-jitter");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    // a row through the green box's front face: what each pixel picks
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    auto row = [&]() {
        std::vector<std::string> hits;
        for (double px = x - 40; px <= x + 40; px += 1) {
            const ed::CommandResult r = pick(s, px, y, "none");
            JAGE_CHECK(r.ok);
            const j::Value* h = r.ok ? r.value.find("hits") : nullptr;
            hits.push_back(h != nullptr && !h->as_array().empty() ? h->as_array()[0].as_string() : std::string());
        }
        return hits;
    };
    const std::vector<std::string> plain = row();
    view.set_jitter(jage::renderer::AaMethod::None, true, 3.0f, 0.0f);
    const std::vector<std::string> shifted = row();
    view.set_jitter(jage::renderer::AaMethod::Temporal, false, 0, 0);
    std::size_t temporal_apart = 0;
    for (int f2 = 0; f2 < 8; ++f2) { view.redraw(); if (row() != plain) ++temporal_apart; }
    view.set_jitter(jage::renderer::AaMethod::None, false, 0, 0);
    std::size_t shifted_apart = 0, hits = 0;
    for (std::size_t i = 0; i < plain.size(); ++i) { if (plain[i] != shifted[i]) ++shifted_apart; if (!plain[i].empty()) ++hits; }
    std::printf("    %zu of %zu pixels of the row hit; %zu pick otherwise under a 3-pixel reference offset, %zu of 8 temporal rows differ\n", hits, plain.size(), shifted_apart, temporal_apart);
    JAGE_CHECK(hits > 0 && hits < plain.size());
    JAGE_CHECK(shifted_apart == 0 && temporal_apart == 0);
    (void)p::remove_directory(f.dir);
}

JAGE_TEST(viewport, the_project_upscaler_leaves_scene_picking_at_the_views_scale) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-upscaler");
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(f.dir, error));
    j::Value renderer = *project.settings().find("renderer");
    renderer.set("upscaler", j::Value("fsr"));
    project.settings().set("renderer", renderer);
    JAGE_CHECK(project.save(error));
    ed::Session s;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    s.view_scale = 50;
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error, true));
    JAGE_CHECK(view.renderer() && view.renderer()->upscaler_status().requested == jage::renderer::UpscalerBackend::None);
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    const auto hit = pick(s, x, y, "none");
    JAGE_CHECK(hit.ok && hit.value.find("hits") && !hit.value.find("hits")->as_array().empty());
    (void)p::remove_directory(f.dir);
}

JAGE_TEST(viewport, temporal_preview_reports_its_method_history_and_sharpness) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-temporal-preview");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    const ed::CommandResult r = s.run("viewport.aa", obj({{"method", j::Value("temporal")}, {"sharpness", j::Value(0.4)}, {"frames", j::Value(8.0)}}));
    JAGE_CHECK(r.ok);
    if (r.ok) {
        JAGE_CHECK(r.value.find("method") != nullptr && r.value.find("method")->as_string() == "temporal");
        JAGE_CHECK(r.value.find("sharpness") != nullptr && std::fabs(r.value.find("sharpness")->as_double() - 0.4) < 1e-6);
        JAGE_CHECK(r.value.find("history_bytes") != nullptr && r.value.find("history_bytes")->as_int() > 0);
        JAGE_CHECK(r.value.find("history_resets") != nullptr && r.value.find("history_resets")->as_int() == 1);
    }
    const ed::CommandResult text_value = s.run("viewport.aa", obj({{"sharpness", j::Value("0.2")}}));
    JAGE_CHECK(text_value.ok && std::fabs(text_value.value.find("sharpness")->as_double() - 0.2) < 1e-6);
    const ed::CommandResult project_value = s.run("viewport.aa", obj({{"method", j::Value("project")}, {"sharpness", j::Value("project")}}));
    JAGE_CHECK(project_value.ok);
    ed::McpServer mcp(s);
    const std::string listed = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    JAGE_CHECK(listed.find("viewport.aa") != std::string::npos);
    const std::string called = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"viewport.aa","arguments":{"method":"temporal","sharpness":0.3,"frames":2}}})");
    JAGE_CHECK(called.find("\"isError\":false") != std::string::npos && called.find("temporal") != std::string::npos);
    const std::array<std::string_view, 9> cli = {"edit", "viewport.aa", "--project", f.dir, "--scene", "main", "method=temporal", "sharpness=0.3", "frames=2"};
    jage::platform::ProcessResult result;
    JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, JAGE_CLI_BINARY, cli, result) && result.exit_code == 0 && result.stdout_text.find("temporal") != std::string::npos);
    (void)p::remove_directory(f.dir);
}

// A prefab instance whose path climbs out of the project draws nothing in the viewport, and the console names the refusal.
JAGE_TEST(viewport, a_prefab_path_that_climbs_out_draws_nothing_and_names_the_refusal) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-climb");
    std::string mesh, green;
    {
        a::Database db(f.dir);
        JAGE_CHECK(db.open());
        mesh = sub_id(db, "mesh:Box");
        green = sub_id(db, "material:Green");
    }
    const std::string outside_name = std::string(p::file_name(f.dir)) + "-outside";
    const std::string outside = p::join(p::parent_path(f.dir), outside_name);
    sc::Document crate;
    crate.set_name("crate");
    crate.set_prefab(true);
    sc::Entity& top = crate.create("Crate", {});
    top.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    const sc::LocalId top_id = top.id;
    // the drawn part sits beside the instance's own marker, so a pick there sees only the prefab's box
    sc::Entity& lid = crate.create("Lid", top_id);
    lid.components["Transform"] = json(R"({"position": [2.5, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    lid.components["MeshRenderer"] = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + green + "\"}");
    std::vector<sc::Issue> issues;
    JAGE_CHECK(crate.save(p::join(outside, "crate"), issues));
    sc::Document doc;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    sc::Entity& inst = doc.create("Climber", {});
    inst.components["Transform"] = json(R"({"position": [0.0, 2.4, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [0.6, 0.6, 0.6]})");
    inst.prefab = std::make_unique<sc::PrefabInstance>();
    inst.prefab->path = "../" + outside_name + "/crate";
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    ed::Session s;
    s.install_console_sink();
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    double x = 0, y = 0;
    pixel_of(s, 1.5f, 2.4f, 0.3f, x, y);
    const ed::CommandResult r = pick(s, x, y, "none");
    JAGE_CHECK(r.ok && r.value.find("hits") != nullptr && r.value.find("hits")->as_array().empty());
    bool named = false;
    for (const ed::ConsoleEntry& e : s.console()) named = named || e.message.find("climbs out") != std::string::npos;
    JAGE_CHECK(named);
    (void)p::remove_directory(outside);
    (void)p::remove_directory(f.dir);
}

// A scene whose lamp carries a cookie says once where the platform Build And Run last built for draws it plain (manual 15, "Light cookies").
JAGE_TEST(viewport, a_shaped_lamp_is_named_once_for_a_platform_that_draws_it_plain) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-lamps");
    std::vector<sc::Issue> issues;
    sc::Document doc;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    doc.create("Torch", {}).components["Light"] = json(R"({"kind": "Spot", "cookie": "00000000000000a1"})");
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    ed::Session s;
    s.install_console_sink();
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.build_and_run = json(R"({"platform": "web"})");
    double x = 0, y = 0;
    for (int i = 0; i < 2; ++i) {
        frame_boxes(s);
        pixel_of(s, 1.5f, 2.4f, 0.3f, x, y);
        JAGE_CHECK(pick(s, x, y, "none").ok);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Other")}})).ok);
    }
    std::size_t said = 0;
    for (const ed::ConsoleEntry& e : s.console()) said += e.message.find("carry a light cookie or an IES profile. Not drawn with WebGPU, WebGL") != std::string::npos ? 1u : 0u;
    JAGE_CHECK(said == 1);
    (void)p::remove_directory(f.dir);
}

// The frame: the boxes through the engine's renderer with the green one outlined, the grid behind them; Metal's file, D3D12 and Vulkan their own.
JAGE_TEST(viewport, renders_the_scene_with_selection_outline_and_redraws_only_on_change) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-render");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    s.select({f.green}, f.green);
    ed::SceneView& view = ed::scene_view(s);
    ed::set_scene_gizmo_icons_visible(s, false);  // the scene alone, badges have their own reference
    view.set_size(kW, kH);
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(view.read_display(pixels, error) && pixels.size() == std::size_t{kW} * kH * 4);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(view.stats().id_draws >= 1 && view.stats().instances >= 4);
    // a history that converges settles in a few frames, then nothing changed draws nothing
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(!view.stale());
    JAGE_CHECK(view.read_display(pixels, error));
    const std::uint64_t renders = view.stats().renders;
    JAGE_CHECK(view.render_now(error) && view.render_now(error) && view.stats().renders == renders);
    s.camera.yaw += 0.01f;
    s.camera_moved();
    JAGE_CHECK(view.stale() && view.render_now(error) && view.stats().renders == renders + 1);
    s.camera.yaw -= 0.01f;
    s.camera_moved();
    // an edit reaches the mirror in place: the frame redraws, and undoing it brings the same frame back
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.red.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[-1.5, 1.5, 0.0]")}})).ok);
    JAGE_CHECK(view.stale() && view.render_now(error));
    JAGE_CHECK(s.run("edit.undo").ok && view.stale());
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    std::vector<std::uint8_t> again;
    JAGE_CHECK(view.read_display(again, error) && jage::rhi::compare_reference(again, pixels, 0) == 0);
    const auto backend = view.device()->capabilities().backend;
    const std::string ref_file = std::string(JAGE_EDITOR_REFS) + "/viewport" + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    const bool owns = jage::renderer::owns_reference(backend);
    if (jage::test::load_reference(ref_file, pixels, ref, owns)) {
        const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 3);
        if (diff != 0) { std::printf("    %zu bytes differ from the reference\n", diff); jage::test::keep_actual(ref_file, pixels); }
        JAGE_CHECK(diff == 0);
    }
    // the outline: an orange ring around the green box, none around the red one
    double gx = 0, gy = 0, rx = 0, ry = 0;
    {
        const float top[3] = {0, 1.0f, 0.5f}, red_top[3] = {-1.5f, 1.0f, 0.5f};
        float sx, sy, d;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, top, sx, sy, d)); gx = static_cast<double>(sx); gy = static_cast<double>(sy);
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, red_top, sx, sy, d)); rx = static_cast<double>(sx); ry = static_cast<double>(sy);
    }
    const auto orange_near = [&](double cx, double cy) {
        for (int dy = -3; dy <= 3; ++dy) {
            const auto yy = static_cast<std::size_t>(std::clamp(cy + dy, 0.0, kH - 1.0));
            const auto xx = static_cast<std::size_t>(std::clamp(cx, 0.0, kW - 1.0));
            const std::uint8_t* px = &pixels[(yy * kW + xx) * 4];
            if (px[0] > 200 && px[1] > 100 && px[1] < 180 && px[2] < 80) return true;
        }
        return false;
    };
    JAGE_CHECK(orange_near(gx, gy) && !orange_near(rx, ry));
    (void)p::remove_directory(f.dir);
}

// Frame selected fits the selection's drawn bounds; orbit keeps the pivot; fly moves in the camera's frame; each scene keeps its camera.
JAGE_TEST(viewport, camera_commands_frame_orbit_fly_and_stay_per_scene) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-camera");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}})).ok);
    s.select({f.blue}, f.blue);
    JAGE_CHECK(s.run("view.focus").ok);
    // the blue box and its child fill the view about its middle
    const float centre[3] = {1.5f, 0.75f, 0};
    float sx = 0, sy = 0, d = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, centre, sx, sy, d) && std::fabs(sx - kWf / 2) < 2 && std::fabs(sy - kHf / 2) < 2 && d > 0.6f && d < 3.0f);
    std::printf("    framed: centre at %.1f %.1f, %.2f m away\n", static_cast<double>(sx), static_cast<double>(sy), static_cast<double>(d));
    const float focus = s.camera.focus;
    JAGE_CHECK(s.run("view.orbit", obj({{"yaw", j::Value(0.8)}, {"pitch", j::Value(-0.2)}})).ok);
    JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, centre, sx, sy, d) && std::fabs(sx - kWf / 2) < 2 && std::fabs(sy - kHf / 2) < 2 && std::fabs(d - focus) < 0.01f);
    const ed::Camera before = s.camera;
    JAGE_CHECK(s.run("view.fly", obj({{"forward", j::Value(1.0)}, {"up", j::Value(0.5)}})).ok);
    float rt[3], up[3], fw[3];
    ed::camera_axes(before, rt, up, fw);
    JAGE_CHECK(std::fabs(s.camera.x - (before.x + fw[0])) < 1e-4f && std::fabs(s.camera.y - (before.y + fw[1] + 0.5f)) < 1e-4f && std::fabs(s.camera.z - (before.z + fw[2])) < 1e-4f);
    // a second scene has a camera of its own, and the first gets its own back
    const ed::Camera main_camera = s.camera;
    JAGE_CHECK(s.create_scene("second", false, error) != nullptr);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(9.0)}})).ok && s.camera.x == 9.0f);
    s.set_active("main");
    JAGE_CHECK(s.camera.x == main_camera.x && s.camera.yaw == main_camera.yaw);
    s.set_active("second");
    JAGE_CHECK(s.camera.x == 9.0f);
    // and both come back with the preferences
    JAGE_CHECK(s.save_preferences(error));
    ed::Session t;
    JAGE_CHECK(t.open_project(f.dir, error) && t.open_scene("main", error) != nullptr && t.open_scene("second", error) != nullptr);
    t.set_active("main");
    JAGE_CHECK(std::fabs(t.camera.x - main_camera.x) < 1e-4f);
    (void)p::remove_directory(f.dir);
}

// A client's viewport.render in an open window: its own camera and size, the person's view, camera and history as before.
JAGE_TEST(viewport, a_clients_picture_is_drawn_beside_the_persons_view) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-client");
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr && s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        ed::SceneView& view = ed::scene_view(s);
        // two objects picked by their markers alone: from the client's place one stands before the blue box, one behind it
        const auto marker = [&](const char* name, const char* position) {
            JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
            const sc::LocalId id = s.primary();
            JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
            JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json(position)}})).ok);
            return id;
        };
        const sc::LocalId front = marker("Front", "[1.75, 1.5, 2.5]"), behind = marker("Behind", "[1.35, -0.1, -1.5]");
        JAGE_CHECK(s.run("selection.clear").ok);  // a selected marker is picked through what covers it
        // the picture as the person would see it from the client's place
        const j::Value place = obj({{"x", j::Value(2.0)}, {"y", j::Value(2.5)}, {"z", j::Value(5.0)}, {"yaw", j::Value(0.4)}, {"pitch", j::Value(-0.4)}, {"fov", j::Value(50.0)}});
        view.set_size(160, 120);
        JAGE_CHECK(s.run("view.camera", place).ok);
        std::vector<std::uint8_t> expected, before, after;
        for (int i = 0; i < 16 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(expected, error));
        const j::Value pixel = obj({{"x", j::Value(20.0)}, {"y", j::Value(20.0)}, {"rect_width", j::Value(120.0)}, {"rect_height", j::Value(80.0)}, {"width", j::Value(160.0)}, {"height", j::Value(120.0)}});
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(true)}})).ok);
        const ed::CommandResult seen = s.run("viewport.pick", pixel);
        const std::vector<jage::scene::LocalId> seen_there = s.selection();
        JAGE_CHECK(seen.ok && std::ranges::find(seen_there, front) != seen_there.end() && std::ranges::find(seen_there, behind) == seen_there.end());
        JAGE_CHECK(s.run("selection.clear").ok);
        frame_boxes(s);
        view.set_size(kW, kH);
        for (int i = 0; i < 16 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(before, error));
        const float x = s.camera.x, yaw = s.camera.yaw;
        const std::uint32_t resets = view.render_stats()->history_resets;
        s.frame_loop = true;
        ed::McpServer mcp(s);
        mcp.take_seat(1);
        const auto call = [&](int id, const char* tool, j::Value args) {
            return mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(id)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}})));
        };
        JAGE_CHECK(!call(1, "view.camera", place).empty() && s.camera.x == x);
        JAGE_CHECK(call(2, "viewport.render", obj({{"width", j::Value(160.0)}, {"height", j::Value(120.0)}, {"out", j::Value("client.png")}})).empty());
        std::vector<std::string> answers;
        const jage::test::HangDeadline wait(60);
        while (answers.empty() && wait.open()) {
            s.tick(0.016f);
            for (std::string& a : mcp.poll()) answers.push_back(std::move(a));
            JAGE_CHECK(s.camera.x == x && s.camera.yaw == yaw && view.width() == kW && view.height() == kH);
            p::sleep_ns(1'000'000);
        }
        for (const std::string& a : answers) std::printf("    %.300s\n", a.c_str());
        JAGE_CHECK(answers.size() == 1 && answers[0].find("\"isError\":false") != std::string::npos);
        std::vector<std::uint8_t> bytes;
        jage::assets::Image img;
        JAGE_CHECK(p::read_file(p::join(f.dir, "client.png"), bytes) && jage::assets::decode_png(bytes, img, error) && img.width == 160 && img.height == 120 && img.pixels.size() == expected.size());
        double sum = 0;
        for (std::size_t i = 0; i < std::min(img.pixels.size(), expected.size()); ++i) sum += std::abs(static_cast<int>(img.pixels[i]) - static_cast<int>(expected[i]));
        const double mean = expected.empty() ? 255 : sum / static_cast<double>(expected.size());
        std::printf("    mean difference to the person's picture from there: %.2f of 255\n", mean);
        for (const std::size_t at : {std::size_t{0}, expected.size() / 2 + 320, expected.size() - 4}) if (at + 4 <= std::min(expected.size(), img.pixels.size()))
            std::printf("    at byte %zu: %d %d %d, there %d %d %d\n", at, img.pixels[at], img.pixels[at + 1], img.pixels[at + 2], expected[at], expected[at + 1], expected[at + 2]);
        JAGE_CHECK(mean < 4);
        // its pick sees from the same place and selects on its own side
        const std::uint64_t drawn = view.stats().renders;
        JAGE_CHECK(call(3, "viewport.pick", pixel).empty() && view.stats().renders == drawn);
        answers.clear();
        while (answers.empty() && wait.open()) { s.tick(0.016f); for (std::string& a : mcp.poll()) answers.push_back(std::move(a)); p::sleep_ns(1'000'000); }
        for (const std::string& a : answers) std::printf("    %.300s\n", a.c_str());
        JAGE_CHECK(answers.size() == 1 && answers[0].find("\"isError\":false") != std::string::npos && s.selection().empty());
        if (answers.size() == 1) {
            const j::Value answer = json(answers[0]);
            const j::Value *result = answer.find("result"), *content = result != nullptr ? result->find("content") : nullptr;
            JAGE_CHECK(content != nullptr && !content->as_array().empty());
            const j::Value picked = content != nullptr && !content->as_array().empty() ? json(content->as_array()[0].find("text")->as_string()) : j::Value();
            const j::Value *hits = picked.find("hits"), *there = seen.value.find("hits");
            JAGE_CHECK(hits != nullptr && there != nullptr && j::write(*hits) == j::write(*there));
        }
        JAGE_CHECK(view.width() == kW && view.height() == kH);
        // commands about the view's frame take the person's, whoever calls; an exposure the client chose is its own camera's
        JAGE_CHECK(!call(4, "viewport.shadow_levels", obj({})).empty());
        const std::string exposed = call(5, "view.exposure", obj({{"mode", j::Value("fixed")}, {"ev100", j::Value(4.0)}}));
        JAGE_CHECK(exposed.find("fixed_ev100") != std::string::npos && exposed.find("exposure_mode") == std::string::npos && s.camera.x == x);
        JAGE_CHECK(view.read_display(after, error, false) && after.size() == before.size());
        int apart = 0;
        std::size_t differing = 0, first = 0, last = 0;
        for (std::size_t i = 0; i < std::min(before.size(), after.size()); ++i) {
            const int d = std::abs(static_cast<int>(before[i]) - static_cast<int>(after[i]));
            if (d > 2) { if (differing++ == 0) first = i / 4; last = i / 4; }
            apart = std::max(apart, d);
        }
        std::printf("    the person's picture: %d of 255 apart at most, %zu bytes from pixel %zu %zu to %zu %zu, %u history resets\n", apart, differing, first % kW, first / kW, last % kW, last / kW,
                    view.render_stats()->history_resets - resets);
        JAGE_CHECK(apart <= 2 && view.render_stats()->history_resets == resets);
    }
    if (!started) jage::jobs::stop();
}

// viewport.clipmap through the CLI: the project's tier (off here) draws no clipmap; a tier asked for builds, settles and shows its views.
JAGE_TEST(viewport, the_clipmap_command_switches_tier_and_view_and_reports_the_state) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-clipmap");
    const auto run = [&](std::initializer_list<std::string_view> extra, p::ProcessResult& res) {
        std::vector<std::string_view> args = {"edit", "viewport.clipmap", "--project", f.dir, "--scene", "main"};
        args.insert(args.end(), extra.begin(), extra.end());
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.exit_code == 0;
        if (!ok) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
        return ok;
    };
    p::ProcessResult res;
    const auto has = [](std::string text, std::string_view key) { std::erase(text, ' '); return text.find(key) != std::string::npos; };
    JAGE_CHECK(run({"view=visibility"}, res) && has(res.stdout_text, "\"tier\":\"off\""));
    const std::string lit = p::join(f.dir, "lit.png"), vis = p::join(f.dir, "visibility.png");
    const std::string lit_arg = "out=" + lit, vis_arg = "out=" + vis;
    JAGE_CHECK(run({"tier=low", "view=lit", "frames=1200", lit_arg}, res));
    if (!has(res.stdout_text, "\"settled\":true")) std::printf("%s\n", res.stdout_text.c_str());
    JAGE_CHECK(has(res.stdout_text, "\"tier\":\"low\"") && has(res.stdout_text, "\"settled\":true") && has(res.stdout_text, "\"levels\":4"));
    JAGE_CHECK(run({"tier=low", "view=visibility", "frames=1200", vis_arg}, res) && has(res.stdout_text, "\"debug_view\":15"));
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(p::read_file(lit, a) && p::read_file(vis, b) && !a.empty() && a != b);
    JAGE_CHECK(run({"tier=low", "view=bounce", "frames=900"}, res) && has(res.stdout_text, "\"debug_view\":45"));
    JAGE_CHECK(has(res.stdout_text, "\"light_walks_owed\":0") && has(res.stdout_text, "\"light_active\":") && has(res.stdout_text, "\"light_events\":"));
    JAGE_CHECK(!run({"view=ao"}, res) && !run({"tier=ultra"}, res));
    (void)p::remove_directory(f.dir);
}

JAGE_TEST(viewport, indirect_lighting_view_reports_the_active_path) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-gi");
    const auto run = [&](std::string_view view, std::string_view tier, int mode, std::string_view path) {
        p::ProcessResult res;
        const std::vector<std::string_view> args = {"edit", "viewport.gi", "--project", f.dir, "--scene", "main", "width=160", "height=90", view, tier, "frames=3"};
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.exit_code == 0;
        if (!ok) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
        if (mode < 0) return !ok;
        std::erase(res.stdout_text, ' ');
        return ok && res.stdout_text.contains("\"debug_view\":" + std::to_string(mode)) &&
               res.stdout_text.contains("\"final_gather\":\"" + std::string(path) + "\"") &&
               (mode == 45 || (res.stdout_text.contains("\"trace_width\":40") && res.stdout_text.contains("\"history_used\":true")));
    };
    JAGE_CHECK(run("view=irradiance", "tier=medium", 42, "medium"));
    JAGE_CHECK(run("view=rays", "tier=medium", 43, "medium"));
    JAGE_CHECK(run("view=history", "tier=medium", 44, "medium"));
    JAGE_CHECK(run("view=bounce", "tier=low", 45, "off"));
    JAGE_CHECK(run("view=levels", "tier=medium", -1, ""));
}

// viewport.reflections: a project that names its tier (high: full) traces, off does not, a tier asked for traces after its first frame and shows its views.
JAGE_TEST(viewport, the_reflections_command_switches_tier_and_view_and_reports_the_state) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-reflections");
    std::string error;
    {
        sc::Project named;  // a project without a tier of its own keeps the picture without them
        JAGE_CHECK(named.open(f.dir, error));
        named.settings().as_object().emplace_back("quality", json(R"({"default": "high"})"));
        JAGE_CHECK(named.save(error));
    }
    ed::Session s;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::scene_view(s).set_size(320, 180);
    const auto text = [](const ed::CommandResult& r, std::string_view key) { const j::Value* v = r.value.find(key); return v != nullptr ? std::string(v->as_string()) : std::string(); };
    const auto args = [](std::initializer_list<std::pair<const char*, const char*>> list) {
        j::Object o;
        for (const auto& [name, value] : list) o.emplace_back(name, j::Value(std::string(value)));
        return j::Value(std::move(o));
    };
    const ed::CommandResult project = s.run("viewport.reflections");
    std::printf("    project: %s (%s) %s\n", text(project, "tier").c_str(), text(project, "reason").c_str(), project.error.c_str());
    JAGE_CHECK(project.ok && text(project, "tier") == "full");
    const ed::CommandResult off = s.run("viewport.reflections", args({{"tier", "off"}}));
    JAGE_CHECK(off.ok && text(off, "tier") == "off" && off.value.find("gpu_bytes")->as_int() == 0);
    const ed::CommandResult half = s.run("viewport.reflections", args({{"tier", "half"}, {"view", "source"}, {"frames", "3"}}));
    if (!half.ok) std::printf("    %s\n", half.error.c_str());
    JAGE_CHECK(half.ok && text(half, "tier") == "half" && half.value.find("width")->as_int() == 160);
    JAGE_CHECK(ed::scene_view(s).debug_view() == jage::renderer::kReflectionSourceDebugView);
    JAGE_CHECK(!s.run("viewport.reflections", args({{"tier", "ultra"}})).ok && !s.run("viewport.reflections", args({{"view", "ao"}})).ok);
    (void)p::remove_directory(f.dir);
}

// The sun's levels of the viewport's frame: radii that at least double, texels of the radius over the tile, tiles in half the atlas, one record each; the CLI twin agrees.
JAGE_TEST(viewport, the_shadow_levels_command_shows_the_suns_levels_and_its_cli_twin_agrees) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-shadow-levels");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::scene_view(s).set_size(320, 180);
    const ed::CommandResult r = s.run("viewport.shadow_levels");
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    %s\n", r.error.c_str()); return; }
    const j::Value* suns = r.value.find("suns");
    JAGE_CHECK(suns != nullptr && suns->as_array().size() == 1);
    if (suns == nullptr || suns->as_array().size() != 1) return;
    const j::Array& levels = suns->as_array()[0].find("levels")->as_array();
    const double atlas = static_cast<double>(r.value.find("atlas")->as_int());
    double share = 0, last_radius = 0;
    bool texels = true, doubling = true, records = true;
    for (std::size_t k = 0; k < levels.size(); ++k) {
        const j::Value& l = levels[k];
        const double radius = l.find("radius")->as_double(), size = static_cast<double>(l.find("size")->as_int());
        texels = texels && std::fabs(l.find("texel")->as_double() - 2 * radius / size) < 1e-6 * radius;
        doubling = doubling && (k == 0 ? radius >= 8 : radius >= 2 * last_radius - 1e-6);
        records = records && l.find("record")->as_int() == static_cast<std::int64_t>(k);
        share += l.find("atlas_share")->as_double();
        last_radius = radius;
        std::printf("    level %zu: radius %.2f m, texel %.1f mm, %d texels, share %.4f\n", k, radius, l.find("texel")->as_double() * 1000, static_cast<int>(size), l.find("atlas_share")->as_double());
    }
    JAGE_CHECK(!levels.empty() && texels && doubling && records && share <= 0.5 + 1e-9 && std::fabs(share - r.value.find("sun_share")->as_double()) < 1e-9 && atlas >= 256);
    JAGE_CHECK(r.value.find("level_records")->as_int() == static_cast<std::int64_t>(levels.size()) && !suns->as_array()[0].find("texel_at")->as_array().empty());
    // the CLI twin of the same scene and camera
    const std::string_view args[] = {"edit", "viewport.shadow_levels", "--project", f.dir, "--scene", "main"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.stdout_text.find("\"level_records\"") != std::string::npos && res.stdout_text.find("\"atlas_share\"") != std::string::npos);
    if (res.stdout_text.find("\"level_records\"") == std::string::npos) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
    (void)p::remove_directory(f.dir);
}

// viewport.local_shadows through the CLI: a shadowed lamp's six faces draw in the first frame and keep their depths after; the faces view and the atlas map are written.
JAGE_TEST(viewport, the_local_shadows_command_reports_faces_tiles_and_what_drew) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-local-shadows");
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
        sc::Entity& lamp = doc.create("Lamp", {});
        lamp.components["Light"] = json(R"({"kind": "Point", "unit": "Lumen", "intensity": 600.0, "range": 5.0, "shadows": true})");
        lamp.components["Transform"] = json(R"({"position": [0.4, 2.2, 0.8], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    }
    const auto run = [&](std::initializer_list<std::string_view> extra, j::Value& out) {
        std::vector<std::string_view> args = {"edit", "viewport.local_shadows", "--project", f.dir, "--scene", "main"};
        args.insert(args.end(), extra.begin(), extra.end());
        p::ProcessResult res;
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.exit_code == 0;
        j::ParseError error;
        if (!ok || !j::parse(res.stdout_text, out, error)) { std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return false; }
        return true;
    };
    const auto number = [](const j::Value& v, std::string_view key) { const j::Value* m = v.find(key); return m != nullptr && m->is_number() ? m->as_double() : -1.0; };
    const auto flag = [](const j::Value& v, std::string_view key) { const j::Value* m = v.find(key); return m != nullptr && m->type() == j::Type::Bool && m->as_bool(); };
    const std::string lit = p::join(f.dir, "lit.png"), faces = p::join(f.dir, "faces.png"), atlas = p::join(f.dir, "atlas.png");
    const std::string lit_arg = "out=" + lit, faces_arg = "out=" + faces, atlas_arg = "atlas_out=" + atlas;
    j::Value first, later;
    JAGE_CHECK(run({"view=lit", lit_arg}, first));
    JAGE_CHECK(run({"view=faces", "frames=3", faces_arg, atlas_arg}, later));
    const j::Value* a = first.find("lights");
    const j::Value* b = later.find("lights");
    JAGE_CHECK(a != nullptr && a->type() == j::Type::Array && a->as_array().size() == 1 && b != nullptr && b->type() == j::Type::Array && b->as_array().size() == 1);
    if (a == nullptr || b == nullptr || a->type() != j::Type::Array || b->type() != j::Type::Array || a->as_array().size() != 1 || b->as_array().size() != 1) { (void)p::remove_directory(f.dir); return; }
    const j::Value& lamp = a->as_array()[0];
    const double face = number(lamp, "face");
    std::printf("    lamp: face %.0f (asked %.0f), atlas %.0f of %.0f, %.0f views drawn first, %.0f after two more frames\n", face, number(lamp, "asked"), number(first, "atlas"), number(first, "atlas_cap"),
                number(first, "views_drawn"), number(later, "views_drawn"));
    JAGE_CHECK(lamp.find("kind") != nullptr && lamp.find("kind")->as_string() == "point" && lamp.find("tiles") != nullptr && lamp.find("tiles")->as_array().size() == 6);
    // the view stands inside the lamp's range: it asks for the cap, 1024, and six faces of 1024 do not fit the 2048 atlas
    JAGE_CHECK(number(lamp, "asked") == 1024 && face == 512 && flag(lamp, "shrunk") && number(first, "atlas_cap") == 2048 && lamp.find("entity") != nullptr && !lamp.find("entity")->as_string().empty());
    JAGE_CHECK(flag(lamp, "drawn") && number(first, "views_drawn") == 6 && number(first, "texels_drawn") == 6 * face * face && number(first, "debug_view") == 0);
    JAGE_CHECK(!flag(b->as_array()[0], "drawn") && number(later, "views_drawn") == 0 && number(later, "views_cached") == 6 && number(later, "debug_view") == 20);
    JAGE_CHECK(number(first, "update_texels") > 0 && number(first, "moving_interval") >= 1 && number(first, "lights_folded") == 0);
    std::vector<std::uint8_t> lit_png, faces_png, atlas_png;
    JAGE_CHECK(p::read_file(lit, lit_png) && p::read_file(faces, faces_png) && p::read_file(atlas, atlas_png) && !lit_png.empty() && !atlas_png.empty() && lit_png != faces_png);
    j::Value bad;
    JAGE_CHECK(!run({"view=tiles"}, bad));
    (void)p::remove_directory(f.dir);
}

// viewport.shadow_cache and its twins: the CLI and MCP answer the same levels, the sun's levels draw in the first frame and keep their depths after; `cli.shadow`
// of `jage-dev mcp` writes the same `shadow cache still` report as `jage-dev`.
JAGE_TEST(viewport, the_shadow_cache_command_and_its_cli_and_mcp_twins_report_the_suns_levels) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-shadow-cache");
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
        sc::Entity* sun = doc.find(f.light);
        JAGE_CHECK(sun != nullptr);
        if (sun != nullptr) sun->components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.2, "shadows": true})");
        JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    }
    j::ParseError perr;
    const auto number = [](const j::Value& v, std::string_view key) { const j::Value* m = v.find(key); return m != nullptr && m->is_number() ? m->as_double() : -1.0; };
    const auto cli = [&](std::initializer_list<std::string_view> extra, j::Value& out) {
        std::vector<std::string_view> args = {"edit", "viewport.shadow_cache", "--project", f.dir, "--scene", "main"};
        args.insert(args.end(), extra.begin(), extra.end());
        p::ProcessResult res;
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.exit_code == 0;
        if (!ok || !j::parse(res.stdout_text, out, perr)) { std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return false; }
        return true;
    };
    const std::string lit = p::join(f.dir, "lit.png"), levels_png = p::join(f.dir, "levels.png");
    const std::string lit_arg = "out=" + lit, levels_arg = "out=" + levels_png;
    j::Value first, later;
    JAGE_CHECK(cli({"view=lit", lit_arg}, first));
    JAGE_CHECK(cli({"view=levels", "frames=3", levels_arg}, later));
    const j::Value* a = first.find("suns");
    const j::Value* b = later.find("suns");
    JAGE_CHECK(a != nullptr && a->type() == j::Type::Array && a->as_array().size() == 1 && b != nullptr && b->type() == j::Type::Array && b->as_array().size() == 1);
    if (a == nullptr || b == nullptr || a->type() != j::Type::Array || b->type() != j::Type::Array || a->as_array().size() != 1 || b->as_array().size() != 1) { (void)p::remove_directory(f.dir); return; }
    const j::Value* la = a->as_array()[0].find("levels");
    const j::Value* lb = b->as_array()[0].find("levels");
    const double n = la != nullptr ? static_cast<double>(la->as_array().size()) : 0;
    std::printf("    sun of %s: %.0f levels, %.0f drawn in the first frame; after three frames %.0f drawn, %.0f kept\n", a->as_array()[0].find("entity")->as_string().c_str(), n, number(first, "levels_drawn"), number(later, "levels_drawn"),
                number(later, "levels_kept"));
    JAGE_CHECK(n >= 1 && lb != nullptr && lb->as_array().size() == la->as_array().size() && a->as_array()[0].find("entity")->as_string() == f.light.str());
    JAGE_CHECK(number(first, "levels_drawn") == n && number(first, "debug_view") == 0 && number(first, "casters") > 0 && number(first, "texels") > 0 && first.find("cache")->as_bool());
    JAGE_CHECK(number(later, "levels_drawn") == 0 && number(later, "levels_kept") == n && number(later, "casters") == 0 && number(later, "debug_view") == 22);
    for (const j::Value& l : la->as_array()) JAGE_CHECK(l.find("draw")->as_string() == "drawn" && l.find("size")->as_int() > 0);
    for (const j::Value& l : lb->as_array()) JAGE_CHECK(l.find("draw")->as_string() == "kept");
    std::vector<std::uint8_t> lit_bytes, levels_bytes;
    JAGE_CHECK(p::read_file(lit, lit_bytes) && p::read_file(levels_png, levels_bytes) && !lit_bytes.empty() && lit_bytes != levels_bytes);
    p::ProcessResult refused;
    const std::string_view bad[] = {"edit", "viewport.shadow_cache", "--project", f.dir, "--scene", "main", "view=faces"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad, refused, 1) && refused.stdout_text.find("view must be lit or levels") != std::string::npos);
    // the MCP twin in `jage mcp`: the editor command answers what the CLI answered
    p::Process proc;
    const std::string_view margs[] = {"mcp", "--project", f.dir};
    JAGE_CHECK(proc.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, margs, f.dir));
    const auto reply = [](p::Process& server, int id, std::string& line) {
        std::string buf;
        const std::string tag = "\"id\":" + std::to_string(id) + ",";
        while (server.read_until(buf, "\n", 120000)) {
            const std::size_t end = buf.find('\n');
            line = buf.substr(0, end);
            buf.erase(0, end + 1);
            if (line.find(tag) != std::string::npos) return true;
        }
        return false;
    };
    std::string line;
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") && reply(proc, 1, line));
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"scene.open\",\"arguments\":{\"name\":\"main\"}}}\n") && reply(proc, 2, line) && line.find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"viewport.shadow_cache\",\"arguments\":{\"view\":\"levels\",\"frames\":3}}}\n") && reply(proc, 3, line) &&
               line.find("\"isError\":false") != std::string::npos);
    j::Value rv, mcp;
    JAGE_CHECK(j::parse(line, rv, perr) && rv.find("result") != nullptr);
    const j::Value* content = rv.find("result") != nullptr ? rv.find("result")->find("content") : nullptr;
    JAGE_CHECK(content != nullptr && content->type() == j::Type::Array && !content->as_array().empty() && j::parse(content->as_array()[0].find("text")->as_string(), mcp, perr));
    later.erase("out");
    JAGE_CHECK(j::write(later) == j::write(mcp));
    if (j::write(later) != j::write(mcp)) std::printf("    cli %s\n    mcp %s\n", j::write(later).c_str(), j::write(mcp).c_str());
    proc.close_stdin();
    JAGE_CHECK(proc.wait(30000) == 0);
    // the developer program: cli.shadow writes the report the command line writes
    const std::string by_cli = p::join(f.dir, "cache-cli.json"), by_mcp = p::join(f.dir, "cache-mcp.json");
    const std::string_view still[] = {"shadow", "cache", "still", "--size", "160x90", "--frames", "3", "--walk", "--report", by_cli};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_DEV_CLI_BINARY, still, res));
    p::Process developer;
    JAGE_CHECK(developer.start(p::ProgramClass::Engine, JAGE_DEV_CLI_BINARY, margs, f.dir));
    JAGE_CHECK(developer.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") && reply(developer, 1, line));
    JAGE_CHECK(developer.write("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"cli.shadow\",\"arguments\":{\"args\":\"cache still --size 160x90 --frames 3 --walk --report " + by_mcp + "\"}}}\n") &&
               reply(developer, 2, line) && line.find("\"isError\":false") != std::string::npos);
    std::string from_cli, from_mcp;
    JAGE_CHECK(p::read_text(by_cli, from_cli) && p::read_text(by_mcp, from_mcp) && !from_cli.empty() && from_cli == from_mcp);
    std::printf("    cli.shadow over MCP: %s report\n", from_cli == from_mcp ? "the same" : "another");
    developer.close_stdin();
    JAGE_CHECK(developer.wait(30000) == 0);
    (void)p::remove_directory(f.dir);
}

// The CLI twin: `jage edit viewport.pick` renders offscreen and reports the box at the pixel.
JAGE_TEST(viewport, cli_twin_picks_and_renders) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-cli");
    ed::Session s;  // the camera of a session without preferences, as the CLI's
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    const std::string xs = "x=" + std::to_string(static_cast<int>(x)), ys = "y=" + std::to_string(static_cast<int>(y));
    const std::string_view args[] = {"edit", "viewport.pick", "--project", f.dir, "--scene", "main", xs, ys, "width=320", "height=180", "mode=none"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.stdout_text.find(f.green.str()) != std::string::npos);
    if (res.stdout_text.find(f.green.str()) == std::string::npos) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
    const std::string out = p::join(f.dir, "frame.png");
    const std::string outarg = "out=" + out;
    const std::string_view render[] = {"edit", "viewport.render", "--project", f.dir, "--scene", "main", "width=320", "height=180", "frames=3", outarg};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, res) && res.stdout_text.find("frame_ms_median") != std::string::npos && p::exists(out));
    if (std::getenv("JAGE_VIEWPORT_KEEP") != nullptr) { std::printf("    kept %s\n", f.dir.c_str()); return; }  // a project to measure `viewport.render` on
    (void)p::remove_directory(f.dir);
}

// A thousand aimed clicks pick alike on the CPU and the GPU cull stage, the outlined frames are equal, the outline lists the selection's slots.
JAGE_TEST(viewport, a_thousand_random_clicks_pick_alike_on_both_cull_stages_and_the_outline_is_the_same) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-stages");
    std::vector<sc::LocalId> field;
    std::vector<std::array<float, 3>> centres = {{-1.5f, 0.5f, 0}, {0, 0.5f, 0}, {1.5f, 0.5f, 0}, {1.5f, 1.125f, 0}};
    {
        // a field of 400 small boxes behind the three
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
        const j::Value renderer = doc.find(f.red)->components.at("MeshRenderer");
        for (int x = 0; x < 20; ++x) for (int z = 0; z < 20; ++z) {
            char name[32], at[200];
            std::snprintf(name, sizeof name, "Field %d %d", x, z);
            std::snprintf(at, sizeof at, R"({"position": [%g, 0.15, %g], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [0.3, 0.3, 0.3]})", static_cast<double>(x) * 0.45 - 4.3, -1.0 - static_cast<double>(z) * 0.45);
            centres.push_back({static_cast<float>(x) * 0.45f - 4.3f, 0.15f, -1.0f - static_cast<float>(z) * 0.45f});
            sc::Entity& e = doc.create(name, {});
            e.components["Transform"] = json(at);
            e.components["MeshRenderer"] = renderer;
            field.push_back(e.id);
        }
        JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    std::vector<sc::LocalId> chosen{f.green, f.blue};
    for (std::size_t k = 0; k < field.size(); k += 7) chosen.push_back(field[k]);
    s.select(chosen, f.green);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    // a fixed scale: Auto steps down after slow frames, so a slow GPU would draw the two stages at different scales
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value(100.0)}})).ok);
    struct Run { std::vector<std::uint8_t> image; std::vector<std::vector<sc::LocalId>> picks; std::uint32_t outlined = 0, gpu_words = 0; };
    const auto run = [&](jage::renderer::CullStage stage) {
        Run r;
        view.set_culling(stage, false);
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(r.image, error));
        r.outlined = view.stats().selected_slots;
        r.gpu_words = view.render_stats() != nullptr ? view.render_stats()->cull_words : 0;
        // nine of ten clicks aimed at a box's centre within 3 pixels, the tenth anywhere
        std::uint32_t seed = 0x5EEDu;
        const auto next = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
        for (int k = 0; k < 1000; ++k) {
            std::uint32_t x = next() % kW, y = next() % kH;
            if (k % 10 != 0) {
                const std::array<float, 3>& c = centres[next() % centres.size()];
                double px = 0, py = 0;
                pixel_of(s, c[0], c[1], c[2], px, py);
                x = static_cast<std::uint32_t>(std::clamp(px + static_cast<double>(next() % 7) - 3.0, 0.0, kW - 1.0));
                y = static_cast<std::uint32_t>(std::clamp(py + static_cast<double>(next() % 7) - 3.0, 0.0, kH - 1.0));
            }
            std::vector<sc::LocalId> hit;
            JAGE_CHECK(view.pick(x, y, 1, 1, hit, error));
            r.picks.push_back(std::move(hit));
        }
        return r;
    };
    const Run cpu = run(jage::renderer::CullStage::Cpu);
    JAGE_CHECK(view.renderer() != nullptr);
    if (view.renderer() == nullptr) return;
    jage::renderer::StoreRangeTest::limit(*view.renderer(), 64 * 1024);
    const Run gpu = run(jage::renderer::CullStage::Gpu);
    JAGE_CHECK(view.render_stats() != nullptr && view.render_stats()->store_unreachable == 0);
    const Run split = run(jage::renderer::CullStage::Cpu);
    JAGE_CHECK(split.picks == cpu.picks && split.image == cpu.image && split.outlined == cpu.outlined);
    std::size_t hits = 0, same = 0;
    for (std::size_t k = 0; k < cpu.picks.size(); ++k) { hits += cpu.picks[k].empty() ? 0 : 1; same += cpu.picks[k] == gpu.picks[k] ? 1 : 0; }
    const std::size_t differ = jage::rhi::compare_reference(cpu.image, gpu.image, 0);
    std::printf("    1000 clicks: %zu on an entity, %zu alike; outline list %u slots; GPU stage %u words; frames differ in %zu bytes\n", hits, same, cpu.outlined, gpu.gpu_words, differ);
    JAGE_CHECK(hits > 500 && same == 1000 && differ == 0 && cpu.outlined == gpu.outlined && cpu.outlined == chosen.size() + 1);  // the blue box's child outlined with it
    JAGE_CHECK(gpu.gpu_words > 0 || !jage::renderer::gpu_cull_capable(view.device()->capabilities()));
    // the CLI and MCP twin: the stage, the freeze and the counters
    const std::string_view args[] = {"edit", "viewport.culling", "--project", f.dir, "--scene", "main", "stage=gpu", "freeze=true"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    const std::size_t frozen_at = res.stdout_text.find("culling_frozen");
    JAGE_CHECK(frozen_at != std::string::npos && res.stdout_text.substr(frozen_at, 24).find("true") != std::string::npos && res.stdout_text.find("store_records") != std::string::npos);
    if (res.stdout_text.find("store_records") == std::string::npos) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
    (void)p::remove_directory(f.dir);
}

// A play-mode origin shift reaches the viewport's renderer as an announced move (no velocity) and the editor camera moves with the scene.
JAGE_TEST(viewport, a_floating_origin_shift_in_play_mode_moves_the_renderer_and_the_camera_with_the_scene) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    namespace g = jage::core::geo;
    const Fixture f = make_project("editor-viewport-origin");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    // the three boxes on the earth, 1.5 m apart towards the east
    for (const auto& [id, metres] : {std::pair{f.red, 0.0}, std::pair{f.green, 1.5}, std::pair{f.blue, 3.0}}) {
        const g::GeodesicDirect d = g::geodesic_direct(54.5, 10.5, 90, metres);
        JAGE_CHECK(s.run("geo.place", obj({{"id", j::Value(id.str())}, {"lat", j::Value(d.lat2)}, {"lon", j::Value(d.lon2)}})).ok);
    }
    JAGE_CHECK(s.run("play.start").ok && s.origin() != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(s.run("sim.step").ok);  // the first step's transforms settle before the shift
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    s.camera.yaw -= 0.001f;
    s.camera_moved();
    JAGE_CHECK(view.stale() && view.render_now(error) && view.render_stats() != nullptr && view.render_stats()->store_written == 0);
    const std::uint32_t records = view.render_stats()->store_records;
    const ed::Camera before = s.camera;
    // the origin 300 m north: the next step moves it
    const g::GeodesicDirect north = g::geodesic_direct(54.5, 10.5, 0, 300);
    JAGE_CHECK(s.run("geo.origin", obj({{"lat", j::Value(north.lat2)}, {"lon", j::Value(north.lon2)}})).ok && s.run("sim.step").ok);
    JAGE_CHECK(s.run("geo.origin").value.find("shifts")->as_int() == 1);
    JAGE_CHECK(view.stale() && view.render_now(error));
    const std::uint64_t bytes = view.render_stats()->store_bytes;
    const double moved = std::hypot(static_cast<double>(s.camera.x - before.x), static_cast<double>(s.camera.y - before.y), static_cast<double>(s.camera.z - before.z));
    s.camera.yaw += 0.001f;  // a frame more: the view turns, the records stay
    s.camera_moved();
    JAGE_CHECK(view.stale() && view.render_now(error));
    std::printf("    shift of 300 m: %llu of %u records uploaded once, the camera moved %.2f m and turned %.2e rad, %u records written the frame after\n",
                static_cast<unsigned long long>(bytes / 240), records, moved, static_cast<double>(std::fabs(s.camera.yaw - before.yaw)), view.render_stats()->store_written);
    JAGE_CHECK(records >= 4 && bytes == std::uint64_t{records} * 240 && view.render_stats()->store_written == 0 && std::fabs(moved - 300) < 1);
    s.stop();
    (void)p::remove_directory(f.dir);
}

namespace {
// The animation fixture's adventurer as a model entity in a scene, an entity per mesh below it (skinned by the pose), and a light.
struct Animated { std::optional<jage::test::TempDir> dir_owner; std::string dir; sc::LocalId hero; };
Animated make_animated(const std::string& tag) {
    Animated f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->path();
    std::string error;
    JAGE_CHECK(sc::Project::create(f.dir, "Preview", error));
    clipmap_off(f.dir);
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/animation/tests/fixtures/adventurer.glb", glb));
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/models")) && p::write_file(p::join(f.dir, "assets/models/adventurer.glb"), glb));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    std::vector<std::pair<std::string, std::string>> meshes;
    std::string material;
    for (const a::AssetRecord& r : db.records()) {
        if (r.path != "models/adventurer.glb") continue;
        for (const a::SubAsset& sub : r.subassets) {
            if (material.empty() && sub.name.starts_with("material:")) material = sub.id.str();
            if (sub.name.starts_with("mesh:")) meshes.emplace_back(sub.name, sub.id.str());
        }
    }
    JAGE_CHECK(db.save() && meshes.size() > 10);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    sc::Entity& hero = doc.create("Adventurer", {});
    hero.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    f.hero = hero.id;
    for (const auto& [name, id] : meshes) {
        sc::Entity& part = doc.create(name.substr(5), f.hero);
        part.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        part.components["MeshRenderer"] = json("{\"mesh\": \"" + id + "\", \"material\": \"" + material + "\"}");
        part.components["SkinnedMesh"] = json("{}");
    }
    sc::Entity& light = doc.create("Sun", {});
    light.components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.2})");
    light.components["Transform"] = json(R"({"position": [-2.0, 3.0, 1.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})");
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    return f;
}
}  // namespace

// Bug: nothing bound a project's particle assets, so a ParticleEffect naming one spawned and drew nothing in the editor's play.
JAGE_TEST(viewport, a_scene_effect_of_a_project_particle_asset_spawns_and_draws_in_play) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    jage::test::TempDir dir_owner("editor-viewport-particles", false);
    const std::string dir = dir_owner.path();
    const std::string fixture = std::string(JAGE_REPO_ROOT) + "/engine/player/tests/fixtures/particles";
    for (const char* file : {"project.json", "assets.manifest.json", "assets/vfx/drip.particles.json", "assets/materials/drip.material.json", "scenes/Main/scene.json",
                             "scenes/Main/objects/aaaaab.json", "scenes/Main/objects/aaaaac.json", "scenes/Empty/scene.json", "scenes/Empty/objects/aaaaab.json"}) {
        std::vector<std::uint8_t> bytes;
        const std::string to = p::join(dir, file);
        JAGE_CHECK(p::read_file(p::join(fixture, file), bytes) && p::create_directories(p::parent_path(to)) && p::write_file(to, bytes));
    }
    clipmap_off(dir);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("Main", error) != nullptr);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(4.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(50.0)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error));
    // the fire's orange and red sprites over the grey ground and sky
    const auto fire_pixels = [&] {
        std::vector<std::uint8_t> px;
        JAGE_CHECK(view.read_display(px, error) && px.size() == std::size_t{kW} * kH * 4);
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) if (px[i] > 150 && px[i] > px[i + 1] + 40 && px[i + 2] < 100) ++n;
        return n;
    };
    JAGE_CHECK(s.run("play.start").ok);
    for (int i = 0; i < 60; ++i) s.tick(1.0f / 60);  // a second of play frames: steps and the VFX presentation
    for (int i = 0; i < 4; ++i) JAGE_CHECK(view.render_now(error));
    const ed::CommandResult stats = s.run("vfx.stats");
    JAGE_CHECK(stats.ok);
    const auto stat = [&](const char* key) -> std::int64_t { const j::Value* v = stats.ok ? stats.value.find(key) : nullptr; return v != nullptr ? v->as_int() : -1; };
    const std::int64_t emitters = stat("emitters"), particles = stat("particles");
    const std::size_t drawn = fire_pixels();
    std::printf("    play: %lld emitters, %lld particles, %zu fire pixels\n", static_cast<long long>(emitters), static_cast<long long>(particles), drawn);
    JAGE_CHECK(emitters == 1 && particles >= 20 && drawn >= 200);
    s.stop();
}

// Editing a .particles.json file during editor play rebinds it and replaces the spawned effect's emitters within one frame.
JAGE_TEST(viewport, editing_a_particle_asset_during_play_rebinds_within_one_frame) {
    if (!jage::test::require_native_backend("editor viewport particle hot reload")) return;
    jage::test::TempDir dir_owner("editor-viewport-particles-reload", false);
    const std::string dir = dir_owner.path();
    const std::string fixture = std::string(JAGE_REPO_ROOT) + "/engine/player/tests/fixtures/particles";
    for (const char* file : {"project.json", "assets.manifest.json", "assets/vfx/drip.particles.json", "assets/materials/drip.material.json", "scenes/Main/scene.json",
                             "scenes/Main/objects/aaaaab.json", "scenes/Main/objects/aaaaac.json", "scenes/Empty/scene.json", "scenes/Empty/objects/aaaaab.json"}) {
        std::vector<std::uint8_t> bytes;
        const std::string to = p::join(dir, file);
        JAGE_CHECK(p::read_file(p::join(fixture, file), bytes) && p::create_directories(p::parent_path(to)) && p::write_file(to, bytes));
    }
    clipmap_off(dir);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("Main", error) != nullptr);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(s.run("play.start").ok);
    for (int i = 0; i < 15; ++i) s.tick(1.0f / 60);
    JAGE_CHECK(view.render_now(error));
    auto emitter_count = [&]() -> std::int64_t {
        const ed::CommandResult stats = s.run("vfx.stats");
        const j::Value* v = stats.ok ? stats.value.find("emitters") : nullptr;
        return v != nullptr ? v->as_int() : -1;
    };
    const std::int64_t before_emitters = emitter_count();
    JAGE_CHECK(before_emitters == 1);
    // Add a second emitter node to assets/vfx/drip.particles.json while playing.
    std::string text;
    const std::string drip_path = p::join(dir, "assets/vfx/drip.particles.json");
    JAGE_CHECK(p::read_text(drip_path, text));
    j::Value doc = json(text);
    j::Value* nodes = doc.find("nodes");
    JAGE_CHECK(nodes != nullptr && nodes->type() == j::Type::Array && !nodes->as_array().empty());
    j::Value second = nodes->as_array()[0];
    if (j::Value* nm = second.find("name")) *nm = j::Value("drip-second");
    if (j::Value* par = second.find("parent")) *par = j::Value(std::int64_t{0});
    nodes->as_array().push_back(std::move(second));
    JAGE_CHECK(p::write_text(drip_path, j::write(doc)));
    s.poll_assets();
    JAGE_CHECK(view.render_now(error));
    s.tick(1.0f / 60);
    const std::int64_t after_emitters = emitter_count();
    std::printf("    editor play particle reload: before=%lld after=%lld (expected 2)\n", static_cast<long long>(before_emitters), static_cast<long long>(after_emitters));
    JAGE_CHECK(after_emitters == 2);
    s.stop();
}

// The id pass draws a GPU emitter's live quads only: its lifetimes end within 0.3 s while its window holds 5 s, and once they are dead the id
// pass holds what it held before play, not the vertices earlier frames left in the buffer.
JAGE_TEST(viewport, the_id_pass_draws_only_the_live_quads_of_a_gpu_emitter) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    jage::test::TempDir dir_owner("editor-viewport-gpu-ids", false);
    const std::string dir = dir_owner.path();
    const std::string fixture = std::string(JAGE_REPO_ROOT) + "/engine/player/tests/fixtures/particles";
    for (const char* file : {"project.json", "assets.manifest.json", "assets/vfx/drip.particles.json", "assets/materials/drip.material.json", "scenes/Main/scene.json",
                             "scenes/Main/objects/aaaaab.json", "scenes/Main/objects/aaaaac.json", "scenes/Empty/scene.json", "scenes/Empty/objects/aaaaab.json"}) {
        std::vector<std::uint8_t> bytes;
        const std::string to = p::join(dir, file);
        JAGE_CHECK(p::read_file(p::join(fixture, file), bytes) && p::create_directories(p::parent_path(to)) && p::write_file(to, bytes));
    }
    // the fire entity carries the drip's components itself, on the GPU path, once over 1 s: 300 a second until 0.8 s, each living 0.3 s,
    // the lifetime's maximum 5 s
    std::string text;
    JAGE_CHECK(p::read_text(p::join(dir, "assets/vfx/drip.particles.json"), text));
    j::Value components = *json(text).find("nodes")->as_array()[0].find("components");
    j::Value* emitter = components.find("ParticleEmitter");
    JAGE_CHECK(emitter != nullptr);
    if (emitter == nullptr) return;
    *emitter->find("path") = j::Value("Gpu");
    *emitter->find("loop") = j::Value(false);
    *emitter->find("duration") = j::Value(1.0);
    *emitter->find("max_particles") = j::Value(std::int64_t{400});
    const auto keys = [](j::Value& curve, std::initializer_list<std::array<double, 2>> points) {
        *curve.find("mode") = j::Value("Curve");
        *curve.find("count") = j::Value(static_cast<std::int64_t>(points.size()));
        *curve.find("multiplier") = j::Value(1.0);
        std::size_t k = 0;
        for (const std::array<double, 2>& pt : points) {
            j::Value& key = curve.find("keys")->as_array()[k++];
            *key.find("time") = j::Value(pt[0]);
            *key.find("value") = j::Value(pt[1]);
            *key.find("in_tangent") = j::Value(0.0);
            *key.find("out_tangent") = j::Value(0.0);
        }
    };
    keys(*emitter->find("start_lifetime"), {{0.0, 0.3}, {0.9, 0.3}, {1.0, 5.0}});
    keys(*emitter->find("emission_rate"), {{0.0, 300.0}, {0.8, 300.0}, {0.81, 0.0}, {1.0, 0.0}});
    const std::string fire_file = p::join(dir, "scenes/Main/objects/aaaaac.json");
    JAGE_CHECK(p::read_text(fire_file, text));
    j::Value fire_doc = json(text);
    components.as_object().emplace_back("Transform", *fire_doc.find("components")->find("Transform"));
    *fire_doc.find("components") = components;
    JAGE_CHECK(p::write_text(fire_file, j::write(fire_doc)));
    clipmap_off(dir);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("Main", error) != nullptr);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(4.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(50.0)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error));
    // the compacted draw's arguments on every device, software ones included
    JAGE_CHECK(view.renderer() != nullptr && jage::vfx::set_gpu_compaction(*view.renderer(), jage::vfx::GpuCompaction::On));
    // pixels of the id pass that hold a store slot
    const auto drawn_ids = [&] {
        std::vector<std::uint32_t> ids;
        std::uint32_t w = kW + 16, h = kH;
        JAGE_CHECK(view.read_ids(0, 0, w, h, ids, error) && w == kW && h == kH && ids.size() == std::size_t{kW} * kH);
        std::size_t n = 0;
        for (const std::uint32_t id : ids) n += id != 0 ? 1u : 0u;
        const ed::CommandResult stats = s.run("vfx.stats");
        std::printf("    %zu id pixels; vfx.stats %s", n, stats.ok ? j::write_line(stats.value).c_str() : "refused\n");
        return n;
    };
    const std::size_t before = drawn_ids();
    JAGE_CHECK(s.run("play.start").ok);
    // a frame drawn per step: the renderer offers the GPU path from its first frame on
    const auto play = [&](int frames) { for (int i = 0; i < frames; ++i) { s.tick(1.0f / 60); JAGE_CHECK(view.render_now(error)); } };
    play(30);
    const std::size_t alive = drawn_ids();
    play(90);  // 2 s: every particle dead, the window still open
    const std::size_t dead = drawn_ids();
    std::printf("    id pixels before play %zu, with live particles %zu, after they died %zu\n", before, alive, dead);
    JAGE_CHECK(alive > before && dead == before);
    s.stop();
}

// The clip preview: the model's clips listed, a clip stepped through the command poses as the runtime's sampler does, the frame at a known
// clip time is the reference, and neither the document nor its undo stack changes.
JAGE_TEST(viewport, clip_preview_starts_when_the_import_arrives_without_a_second_click) {
    const Animated f = make_animated("preview-import");
    ed::Session s;
    std::string error;
    if (!s.open_project(f.dir, error) || !s.open_scene("main", error)) { JAGE_CHECK(false); return; }
    const auto model = s.assets()->find_path("models/adventurer.glb");
    if (!model || !model->imported) { JAGE_CHECK(false); return; }
    JAGE_CHECK(p::remove_directory(model->intermediate_dir) && s.assets()->open());
    s.select({f.hero}, f.hero);
    const auto hash = s.active()->doc->content_hash();
    jage::test::HeldImport held(model->path);
    ed::CommandResult request;
    {
        const jage::core::FrameThread frame("play clip");
        request = s.run("preview.clip", obj({{"clip", j::Value("Walk")}}));
    }
    JAGE_CHECK(request.ok && request.later && held.entered() && ed::scene_view(s).reads_models());
    held.release();
    const jage::test::HangDeadline deadline(20);
    bool done = false;
    ed::CommandResult answer;
    while (request.later && !done && deadline.open()) {
        const jage::core::FrameThread frame("finish clip");
        s.tick(0.016f);
        done = request.later(s, answer);
        if (!done) p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(done && answer.ok && ed::scene_view(s).preview().clip == "Walk");
    JAGE_CHECK(s.active()->doc->content_hash() == hash && jage::core::frame_load_waits().count == 0);
}

JAGE_TEST(viewport, clip_preview_steps_a_clip_poses_the_model_and_never_writes_the_scene) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Animated f = make_animated("editor-viewport-preview");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    const std::uint64_t hash = s.active()->doc->content_hash();
    const std::size_t steps = s.active()->undo->undo_count();
    s.select({f.hero}, f.hero);
    const ed::CommandResult listed = s.run("preview.clips");
    JAGE_CHECK(listed.ok && listed.value.find("model")->as_string() == "models/adventurer.glb");
    if (!listed.ok) { std::printf("    %s\n", listed.error.c_str()); (void)p::remove_directory(f.dir); return; }
    std::vector<std::string> names;
    for (const j::Value& c : listed.value.find("clips")->as_array()) names.push_back(c.find("name")->as_string());
    JAGE_CHECK(std::find(names.begin(), names.end(), "Walk") != names.end() && std::find(names.begin(), names.end(), "Idle") != names.end());
    // the camera in front of the adventurer, a frame in its rest pose
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(3.2)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.1)}, {"fov", j::Value(50.0)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    std::vector<std::uint8_t> rest, posed;
    for (int i = 0; i < 60 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(view.read_display(rest, error));
    // Walk, stepped to 0.5 s in two steps through the command: the pose is the runtime sampler's at that time
    ed::CommandResult r = s.run("preview.clip", obj({{"clip", j::Value("Walk")}}));
    JAGE_CHECK(r.ok && r.value.find("time")->as_double() == 0 && !r.value.find("playing")->as_bool());
    JAGE_CHECK(s.run("preview.step", obj({{"seconds", j::Value(0.25)}})).ok && s.run("preview.step", obj({{"seconds", j::Value(0.25)}})).ok);
    const ed::CommandResult pose = s.run("preview.pose");
    JAGE_CHECK(pose.ok && std::fabs(pose.value.find("time")->as_double() - 0.5) < 1e-6);
    const ed::CommandResult runtime = s.run("anim.pose", obj({{"clip", j::Value("models/adventurer.glb")}, {"name", j::Value("Walk")}, {"time", j::Value(0.5)}}));
    JAGE_CHECK(runtime.ok && pose.ok && pose.value.find("bones")->as_array().size() == runtime.value.find("bones")->as_array().size());
    if (pose.ok && runtime.ok) {
        const j::Array& mine = pose.value.find("bones")->as_array();
        const j::Array& theirs = runtime.value.find("bones")->as_array();
        double worst = 0;
        for (std::size_t b = 0; b < std::min(mine.size(), theirs.size()); ++b)
            for (std::size_t c = 0; c < 3; ++c) worst = std::max(worst, std::fabs(mine[b].find("position")->as_array()[c].as_double() - theirs[b].find("position")->as_array()[c].as_double()));
        JAGE_CHECK(worst < 1e-5);
    }
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(view.read_display(posed, error));
    // the mesh moved: the frame at 0.5 s of Walk is not the rest pose's
    std::size_t moved = 0;
    for (std::size_t i = 0; i < std::min(rest.size(), posed.size()); i += 4) moved += rest[i] != posed[i] || rest[i + 1] != posed[i + 1] || rest[i + 2] != posed[i + 2] ? 1 : 0;
    std::printf("    %zu pixels differ from the rest pose\n", moved);
    JAGE_CHECK(moved > 200);
    const auto backend = view.device()->capabilities().backend;
    const std::string ref_file = std::string(JAGE_EDITOR_REFS) + "/viewport-clip" + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    const bool owns = jage::renderer::owns_reference(backend);
    if (jage::test::load_reference(ref_file, posed, ref, owns)) {
        const std::size_t diff = jage::rhi::compare_reference(posed, ref, 3);
        if (diff != 0) { std::printf("    %zu bytes differ from the reference\n", diff); jage::test::keep_actual(ref_file, posed); }
        JAGE_CHECK(diff == 0);
    }
    // advancing a clip preview on a still camera must keep AO and exposure temporal history intact
    if (view.renderer() != nullptr) {
        jage::renderer::AmbientOcclusionSettings ao_cfg;
        ao_cfg.max_form = jage::renderer::AmbientOcclusionForm::Full;
        ao_cfg.temporal = true;
        auto ao = std::make_unique<jage::renderer::AmbientOcclusionFeature>(ao_cfg);
        const jage::renderer::AmbientOcclusionFeature* ao_ptr = ao.get();
        view.renderer()->add_feature(std::move(ao));
        JAGE_CHECK(s.run("preview.step", obj({{"seconds", j::Value(0.05)}})).ok);
        JAGE_CHECK(view.render_now(error) && view.render_now(error));
        JAGE_CHECK(ao_ptr->history_used());
        JAGE_CHECK(s.run("preview.step", obj({{"seconds", j::Value(0.05)}})).ok);
        JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(ao_ptr->history_used());
        JAGE_CHECK(s.run("preview.step", obj({{"seconds", j::Value(-0.10)}})).ok);
    }
    // looping wraps past the end, without loop the preview stops on the last frame
    const double duration = s.run("preview.clip").value.find("duration")->as_double();
    JAGE_CHECK(s.run("preview.step", obj({{"seconds", j::Value(duration)}})).ok && std::fabs(view.preview().time - 0.5f) < 1e-3f);
    JAGE_CHECK(s.run("preview.clip", obj({{"loop", j::Value(false)}, {"play", j::Value(true)}})).ok && view.advance_preview(static_cast<float>(duration)));
    JAGE_CHECK(std::fabs(static_cast<double>(view.preview().time) - duration) < 1e-6 && !view.preview().playing);
    // the scene document never changed
    JAGE_CHECK(s.run("preview.stop").ok && !view.preview().entity.valid());
    JAGE_CHECK(s.active()->doc->content_hash() == hash && s.active()->undo->undo_count() == steps && !s.active()->dirty);
    if (std::getenv("JAGE_VIEWPORT_KEEP") != nullptr) { std::printf("    kept %s\n", f.dir.c_str()); return; }
    (void)p::remove_directory(f.dir);
}

// A model placed with its take plays it in play mode: a step shows the stepped pose, the take keeps playing past its end (a cycle
// loops), two clip times differ in the legs, and each play frame is the clip preview's at the same clip time.
JAGE_TEST(viewport, a_placed_model_plays_its_take_in_play_mode_as_the_clip_preview_shows_it) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    jage::animation::link_animation_components();
    const jage::test::TempDir dir_owner("editor-viewport-play-take", false);
    const std::string& dir = dir_owner.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "PlayTake", error));
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/animation/tests/fixtures/adventurer.glb", glb));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::write_file(p::join(dir, "assets/models/adventurer.glb"), glb));
    { a::Database db(dir); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    // a cycle offset: play and the preview both sample the take a quarter later
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("models/adventurer.glb")}, {"field", j::Value("clips.Walk")}, {"value", obj({{"cycle_offset", j::Value(0.25)}})}})).ok);
    const ed::CommandResult placed = s.run("model.place", obj({{"path", j::Value("models/adventurer.glb")}, {"clip", j::Value("Walk")}}));
    JAGE_CHECK(placed.ok);
    if (!placed.ok) { std::printf("    %s\n", placed.error.c_str()); return; }
    const sc::LocalId root = sc::LocalId::parse(placed.value.find("created")->as_string());
    const ed::CommandResult sun = s.run("entity.create", obj({{"name", j::Value("Sun")}}));
    const std::string sun_id = sun.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(sun_id)}, {"type", j::Value("Light")}, {"value", json(R"({"$v": 1, "kind": "Directional", "intensity": 1.2})")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(sun_id)}, {"type", j::Value("Transform")}, {"value", json(R"({"position": [-2.0, 3.0, 1.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})")}})).ok);
    const j::Value camera = obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(3.2)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.1)}, {"fov", j::Value(50.0)}});
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok && s.run("view.camera", camera).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto frame = [&](std::vector<std::uint8_t>& out) {
        for (int i = 0; i < 60 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(out, error));
    };
    // the model's box on screen: its import bounds (rest pose, the primitives' boxes; the adventurer's nodes carry no transform) projected,
    // widened by a quarter for the swinging limbs
    j::Value box_value;
    {
        const auto rec = s.assets()->find_path("models/adventurer.glb");
        std::vector<std::uint8_t> bytes;
        jage::assets::Model m;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        if (rec != nullptr && !rec->intermediate_files.empty() && p::read_file(p::join(rec->intermediate_dir, rec->intermediate_files[0]), bytes) && jage::assets::deserialize_model(bytes, m))
            for (const jage::assets::MeshData& md : m.meshes)
                for (const jage::assets::MeshPrimitive& pr : md.primitives) {
                    const float a[3] = {pr.bounds_min.x, pr.bounds_min.y, pr.bounds_min.z}, b[3] = {pr.bounds_max.x, pr.bounds_max.y, pr.bounds_max.z};
                    for (int c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], a[c]); hi[c] = std::max(hi[c], b[c]); }
                }
        if (lo[0] <= hi[0])
            box_value = j::Value(j::Object{{"min", j::Value(j::Array{j::Value(static_cast<double>(lo[0])), j::Value(static_cast<double>(lo[1])), j::Value(static_cast<double>(lo[2]))})},
                                           {"max", j::Value(j::Array{j::Value(static_cast<double>(hi[0])), j::Value(static_cast<double>(hi[1])), j::Value(static_cast<double>(hi[2]))})}});
    }
    const j::Value* bounds = box_value.type() == j::Type::Object ? &box_value : nullptr;
    JAGE_CHECK(bounds != nullptr);
    if (bounds == nullptr) return;
    const int W = static_cast<int>(kW), H = static_cast<int>(kH);
    int x0 = W, y0 = H, x1 = 0, y1 = 0;
    for (int corner = 0; corner < 8; ++corner) {
        float at[3];
        for (int c = 0; c < 3; ++c) {
            const double lo = bounds->find("min")->as_array()[static_cast<std::size_t>(c)].as_double(), hi = bounds->find("max")->as_array()[static_cast<std::size_t>(c)].as_double();
            const double pad = (hi - lo) / 4;
            at[c] = static_cast<float>((corner >> c & 1) != 0 ? hi + pad : lo - pad);
        }
        float sx = 0, sy = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, static_cast<float>(kW), static_cast<float>(kH), at, sx, sy, depth));
        x0 = std::min(x0, static_cast<int>(sx)); x1 = std::max(x1, static_cast<int>(sx) + 1);
        y0 = std::min(y0, static_cast<int>(sy)); y1 = std::max(y1, static_cast<int>(sy) + 1);
    }
    x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, W); y1 = std::min(y1, H);
    JAGE_CHECK(x0 < x1 && y0 < y1);
    const auto boxed = [&](const std::vector<std::uint8_t>& img) {
        std::vector<std::uint8_t> out;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                for (int c = 0; c < 4; ++c) out.push_back(img[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(c)]);
        return out;
    };
    // play: 13 steps, then 38 (past the one-second take's end); a stepped frame shows the state after the step
    JAGE_CHECK(s.run("play.start").ok && s.world() != nullptr);
    if (s.world() == nullptr) return;
    const jage::ecs::Entity hero = s.play_entity(root);
    const auto clip_time = [&] {
        const auto* st = s.world()->get_read<jage::animation::AnimatorState>(hero);
        return st != nullptr && st->layers.size() > 0 ? jage::animation::normalized(st->layers[0].time) : -1.0;
    };
    std::vector<std::uint8_t> first, second, preview;
    double times[2] = {0, 0};
    int stepped = 0;
    for (int k = 0; k < 2; ++k) {
        for (const int until = k == 0 ? 13 : 38; stepped < until; ++stepped) JAGE_CHECK(s.run("play.step").ok);
        times[k] = clip_time();
        frame(k == 0 ? first : second);
    }
    std::printf("    clip times %.4f and %.4f (normalised), model box %d,%d to %d,%d\n", times[0], times[1], x0, y0, x1, y1);
    JAGE_CHECK(times[0] > 0 && times[1] > 1);
    JAGE_CHECK(s.run("play.stop").ok);
    // every pixel that moves between the two clip times is the model's: inside its box, and its lower half holds the legs
    std::size_t moved = 0, outside = 0, legs = 0;
    for (std::size_t i = 0; i + 3 < std::min(first.size(), second.size()); i += 4) {
        const bool differs = std::abs(first[i] - second[i]) + std::abs(first[i + 1] - second[i + 1]) + std::abs(first[i + 2] - second[i + 2]) > 24;
        const int x = static_cast<int>((i / 4) % kW), y = static_cast<int>((i / 4) / kW);
        const bool inside = x >= x0 && x < x1 && y >= y0 && y < y1;
        moved += differs ? 1 : 0;
        outside += differs && !inside ? 1 : 0;
        legs += differs && inside && y >= (y0 + y1) / 2 ? 1 : 0;
    }
    std::printf("    %zu pixels differ between the clip times, %zu outside the model's box, %zu in its lower half\n", moved, outside, legs);
    JAGE_CHECK(moved > 300 && outside == 0 && legs > 150);
    // the clip preview at each frame's clip time draws the same pixels inside the box: none over 8 of 255
    const double duration = s.run("anim.pose", obj({{"clip", j::Value("models/adventurer.glb")}, {"name", j::Value("Walk")}})).value.find("duration")->as_double();
    s.select({root}, root);
    for (int k = 0; k < 2; ++k) {
        const double t = (times[k] - std::floor(times[k])) * duration;
        JAGE_CHECK(s.run("preview.clip", obj({{"clip", j::Value("Walk")}, {"time", j::Value(t)}})).ok);
        frame(preview);
        const jage::renderer::ImageDifference d = jage::renderer::image_difference(boxed(k == 0 ? first : second), boxed(preview), 8);
        const jage::renderer::ImageDifference other = jage::renderer::image_difference(boxed(k == 0 ? second : first), boxed(preview), 8);
        std::printf("    play against the preview at %.4f s in the box: mean %.4f, max %u, over 8 %.5f; the other clip time over 8 %.5f\n", t, d.mean, d.max, d.over, other.over);
        JAGE_CHECK(d.over == 0 && other.over > 0.01);
    }
    JAGE_CHECK(s.run("preview.stop").ok);
    (void)p::remove_directory(dir);
}

namespace {

// A sheet of three 16 x 16 sprites: "solid" in one opaque colour; "ring", a magenta border of 4 texels around texels of alpha 0;
// "tile", a green border of 4 texels (its sprite border) around a centre whose left half is opaque and right half of alpha 0.
std::vector<std::uint8_t> sprite_sheet_png(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    a::Image img;
    img.width = 48; img.height = 16; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(48u * 16u * 4u, 0);
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 48; ++x) {
            std::uint8_t* t = &img.pixels[(static_cast<std::size_t>(y) * 48 + x) * 4];
            const std::uint32_t lx = x % 16;
            const bool edge = lx < 4 || lx >= 12 || y < 4 || y >= 12;
            if (x < 16) { t[0] = r; t[1] = g; t[2] = b; t[3] = 255; }
            else if (x < 32 && edge) { t[0] = 255; t[1] = 0; t[2] = 255; t[3] = 255; }
            else if (x >= 32 && (edge || lx < 8)) { t[0] = 0; t[1] = 200; t[2] = 0; t[3] = 255; }
        }
    return a::encode_png(img);
}

// The solid sprite 1 unit wide at (0, 1, -1) behind the ring drawn 2 units wide at (0, 1, 0): through the ring's hole the solid shows.
struct SpriteFixture {
    std::optional<jage::test::TempDir> dir_owner;
    std::string dir;
    sc::LocalId back, front, mask, inside;
    std::uint64_t sheet = 0;
    std::string tile;  // the tile sprite's id
};
SpriteFixture make_sprite_project(const std::string& tag, bool with_mask = false, bool animated = false) {
    SpriteFixture f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(f.dir, "Sprites", error));
    clipmap_off(f.dir);
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/sprites")) && p::write_file(p::join(f.dir, "assets/sprites/sheet.png"), sprite_sheet_png(255, 255, 0)));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("sprites/sheet.png");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return f;
    JAGE_CHECK(db.set_entry_settings(rec->id, json(R"({"sprite_mode": "multiple", "pixels_per_unit": 16, "filter_mode": "point", "sprites": [{"name": "solid", "rect": [0, 0, 16, 16]}, {"name": "ring", "rect": [16, 0, 16, 16]}, {"name": "tile", "rect": [32, 0, 16, 16], "border": [4, 4, 4, 4]}]})")));
    db.scan();
    JAGE_CHECK(db.save());
    f.sheet = rec->id.value;
    const std::string solid = a::AssetId::sub(rec->id, a::sprite_subasset_name("solid")).str(), ring = a::AssetId::sub(rec->id, a::sprite_subasset_name("ring")).str();
    f.tile = a::AssetId::sub(rec->id, a::sprite_subasset_name("tile")).str();
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    sc::Entity& back = doc.create("Back", {});
    back.components["Transform"] = json(R"({"position": [0.0, 1.0, -1.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    back.components["SpriteRenderer"] = json("{\"sprite\": \"" + solid + "\"}");
    f.back = back.id;
    sc::Entity& front = doc.create("Front", {});
    front.components["Transform"] = json(R"({"position": [0.0, 1.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 1.0]})");
    front.components["SpriteRenderer"] = json("{\"sprite\": \"" + ring + "\"}");
    f.front = front.id;
    if (animated) {
        front.components["SpriteAnimator"] = json(R"({"clip":"strike"})");
        auto key = [&](const char* name, int order, const std::string& sprite) {
            doc.create(name, f.front).components["SpriteFrame2D"] = obj({{"clip", j::Value(std::string(name))}, {"index", j::Value(static_cast<std::int64_t>(order))},
                {"ticks", j::Value(std::int64_t{3})}, {"sprite", j::Value(sprite)}});
        };
        key("strike", 1, solid);
        key("strike", 0, ring);
        key("idle", 0, ring);
    }
    if (with_mask) {
        // a solid mask 1.4 units wide left of the ring's hole (x -1.9 to -0.5), in front of all; its events draw no id
        sc::Entity& mask = doc.create("Mask", {});
        mask.components["Transform"] = json(R"({"position": [-1.2, 1.0, 0.5], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.4, 1.4, 1.0]})");
        mask.components["SpriteMask"] = json("{\"sprite\": \"" + solid + "\"}");
        f.mask = mask.id;
        // a solid sprite three units wide in front of the ring, shown only inside the mask
        sc::Entity& inside = doc.create("Inside", {});
        inside.components["Transform"] = json(R"({"position": [0.0, 1.0, 0.2], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [3.0, 3.0, 1.0]})");
        inside.components["SpriteRenderer"] = json("{\"sprite\": \"" + solid + "\", \"mask_interaction\": \"VisibleInsideMask\"}");
        f.inside = inside.id;
    }
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    return f;
}

void face_sprites(ed::Session& s) { JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(5.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}, {"focus", j::Value(5.0)}})).ok); }

}  // namespace

// The id pass draws a sprite run through its page and leaves out texels of alpha below 0.5, and sprites carry no marker (D329
// section 8.5): a click in the ring's hole picks the solid sprite behind it, a click on the ring's border the ring.
JAGE_TEST(viewport, a_click_picks_the_opaque_sprite_not_a_transparent_margin) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const SpriteFixture f = make_sprite_project("editor-viewport-sprite-pick");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    face_sprites(s);
    JAGE_CHECK(!ed::marked_entity(*s.active()->doc->find(f.front)) && !ed::marked_entity(*s.active()->doc->find(f.back)));
    double x = 0, y = 0;
    pixel_of(s, 0, 1, 0, x, y);
    ed::CommandResult r = pick(s, x, y, "replace");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    std::printf("    the ring's hole picks %s (back %s, front %s)\n", s.selection().empty() ? "nothing" : s.selection()[0].str().c_str(), f.back.str().c_str(), f.front.str().c_str());
    JAGE_CHECK(r.ok && selected(s, {f.back}));
    pixel_of(s, 0.8f, 1, 0, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.front}));
    JAGE_CHECK(ed::scene_view(s).stats().id_draws >= 1);
    (void)p::remove_directory(f.dir);
    // a sprite mask draws no id and carries a marker that picks it; the id pass tests the mask's stencil as the frame does, so an
    // inside-mask sprite takes a click only inside the mask and the same clicks outside it pick the same sprites (D329 section 8.5)
    const SpriteFixture m = make_sprite_project("editor-viewport-sprite-mask-pick", true);
    ed::Session sm;
    JAGE_CHECK(sm.open_project(m.dir, error) && sm.open_scene("main", error) != nullptr);
    face_sprites(sm);
    JAGE_CHECK(ed::marked_entity(*sm.active()->doc->find(m.mask)) && !ed::marked_entity(*sm.active()->doc->find(m.inside)));
    ed::SceneView& view = ed::scene_view(sm);
    std::vector<std::uint8_t> pixels;
    view.set_size(kW, kH);
    JAGE_CHECK(view.read_display(pixels, error));
    const bool stencil = view.renderer() != nullptr && view.renderer()->stencil_active();
    pixel_of(sm, 0, 1, 0, x, y);
    r = pick(sm, x, y, "replace");
    std::printf("    beside a mask (stencil %d, %u mask draws) the ring's hole picks %s (back %s, inside %s)\n", stencil ? 1 : 0, view.renderer() != nullptr ? view.renderer()->mask_draws() : 0u, sm.selection().empty() ? "nothing" : sm.selection()[0].str().c_str(), m.back.str().c_str(), m.inside.str().c_str());
    JAGE_CHECK(stencil && view.renderer()->mask_draws() == 2);
    JAGE_CHECK(r.ok && selected(sm, {m.back}));
    pixel_of(sm, 0.8f, 1, 0, x, y);
    JAGE_CHECK(pick(sm, x, y, "replace").ok && selected(sm, {m.front}));
    pixel_of(sm, -0.7f, 1, 0, x, y);
    JAGE_CHECK(pick(sm, x, y, "replace").ok && selected(sm, {m.inside}));
    // a click on the mask's marker picks the mask, and the inside sprite the id pass drew under it
    pixel_of(sm, -1.2f, 1, 0.5f, x, y);
    r = pick(sm, x, y, "replace");
    std::printf("    the mask's marker picks %zu entities, the first %s (mask %s)\n", sm.selection().size(), sm.selection().empty() ? "nothing" : sm.selection()[0].str().c_str(), m.mask.str().c_str());
    JAGE_CHECK(r.ok && selected(sm, {m.mask, m.inside}));
    JAGE_CHECK(sm.run("selection.clear").ok);
    const auto marker = sm.run("gizmo.pick", obj({{"x", j::Value(x)}, {"y", j::Value(y)}}));
    JAGE_CHECK(marker.ok && marker.value.find("entity") && marker.value.find("entity")->as_string() == m.mask.str());
    // sprite.mask_fit: the mask's one-unit sprite covers the ring's two units about (0, 1), one undo step
    const ed::CommandResult fit = sm.run("sprite.mask_fit", obj({{"id", j::Value(m.mask.str())}, {"sprites", j::Value(j::Array{j::Value(m.front.str())})}}));
    if (!fit.ok) std::printf("    %s\n", fit.error.c_str());
    JAGE_CHECK(fit.ok);
    const j::Value* scale = fit.ok ? fit.value.find("scale") : nullptr;
    const j::Value* position = fit.ok ? fit.value.find("position") : nullptr;
    JAGE_CHECK(scale != nullptr && position != nullptr && std::abs(scale->as_array()[0].as_double() - 2.0) < 1e-5 && std::abs(scale->as_array()[1].as_double() - 2.0) < 1e-5);
    JAGE_CHECK(position != nullptr && std::abs(position->as_array()[0].as_double()) < 1e-5 && std::abs(position->as_array()[1].as_double() - 1.0) < 1e-5 && std::abs(position->as_array()[2].as_double() - 0.5) < 1e-5);
    JAGE_CHECK(sm.run("edit.undo", obj({})).ok);
    const j::Value* undone = sm.active()->doc->find(m.mask)->components.at("Transform").find("scale");
    JAGE_CHECK(undone != nullptr && std::abs(undone->as_array()[0].as_double() - 1.4) < 1e-5);
    (void)p::remove_directory(m.dir);
}

// A changed sheet re-derives its page off the frame after the edits pause and swaps it in at a frame start (D329 section 8.5): the
// page takes a new texture key, and the solid sprite seen through the ring's hole turns from yellow to cyan.
JAGE_TEST(viewport, an_edited_sprite_sheet_swaps_its_page_at_a_frame_start) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const SpriteFixture f = make_sprite_project("editor-viewport-sprite-reload");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    face_sprites(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(view.read_display(pixels, error) && pixels.size() == std::size_t{kW} * kH * 4);
    double x = 0, y = 0;
    pixel_of(s, 0, 1, 0, x, y);
    const auto colour = [&](const std::vector<std::uint8_t>& px) { const std::uint8_t* c = &px[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4]; return std::array<int, 3>{c[0], c[1], c[2]}; };
    const std::array<int, 3> before = colour(pixels);
    JAGE_CHECK(view.renderer() != nullptr);
    if (view.renderer() == nullptr) return;
    const std::string key = std::string(view.renderer()->sprite_page_texture(f.sheet));
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/sprites/sheet.png"), sprite_sheet_png(0, 255, 255)));
    // the next polls import it again; the page swaps once the edits paused for half a second
    std::string swapped = key;
    const std::int64_t t0 = p::monotonic_ns();
    int frames = 0;
    while (swapped == key && p::monotonic_ns() - t0 < 20'000'000'000LL) {
        s.poll_assets();
        JAGE_CHECK(view.render_now(error));
        ++frames;
        swapped = std::string(view.renderer()->sprite_page_texture(f.sheet));
        if (swapped == key) p::sleep_ns(20'000'000);
    }
    const double waited = static_cast<double>(p::monotonic_ns() - t0) / 1e9;
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(view.read_display(pixels, error));
    const std::array<int, 3> after = colour(pixels);
    std::printf("    page %s -> %s after %.2f s and %d frames; through the hole %d %d %d -> %d %d %d\n", key.c_str(), swapped.c_str(), waited, frames, before[0], before[1], before[2], after[0], after[1], after[2]);
    JAGE_CHECK(!key.empty() && swapped != key && waited >= 0.5);
    JAGE_CHECK(before[0] > 150 && before[2] < 60 && after[0] < 60 && after[2] > 150);
    (void)p::remove_directory(f.dir);
}

// An ordinary picture given to a sprite field shows in the Scene view once it imported as a sprite.
JAGE_TEST(viewport, an_own_picture_given_to_a_sprite_field_shows_in_the_scene_view) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const SpriteFixture f = make_sprite_project("editor-viewport-own-picture");
    a::Image img;
    img.width = 100; img.height = 100; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    for (int i = 0; i < 100 * 100; ++i) img.pixels.insert(img.pixels.end(), {0, 0, 255, 255});
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/sprites/own.png"), a::encode_png(img)));
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr && s.run("asset.scan").ok);
    face_sprites(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    std::vector<std::uint8_t> pixels;
    double x = 0, y = 0;
    pixel_of(s, 0, 1, 0, x, y);
    const auto colour = [&] {
        JAGE_CHECK(view.read_display(pixels, error) && pixels.size() == std::size_t{kW} * kH * 4);
        const std::uint8_t* c = &pixels[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4];
        return std::array<int, 3>{c[0], c[1], c[2]};
    };
    const std::array<int, 3> before = colour();
    const ed::CommandResult r = s.run("property.assign", obj({{"id", j::Value(f.front.str())}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"assets", j::Value(j::Array{j::Value("sprites/own.png")})}}));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok);
    for (int i = 0; i < 60 && (i < 2 || view.stale()); ++i) { s.poll_assets(); JAGE_CHECK(view.render_now(error)); }
    const std::array<int, 3> after = colour();
    std::printf("    in the middle %d %d %d -> %d %d %d\n", before[0], before[1], before[2], after[0], after[1], after[2]);
    JAGE_CHECK(before[0] > 150 && before[2] < 60 && after[0] < 60 && after[2] > 150);
}

namespace {

void set_front(ed::Session& s, const SpriteFixture& f, const char* type, const char* field, j::Value v) {
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.front.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(v)}})).ok);
}

j::Value pair(double x, double y) { return j::Value(j::Array{j::Value(x), j::Value(y)}); }

// The entity a click at (x, 1, 0) picks: the front sprite, the solid behind it, or none.
sc::LocalId pick_at(ed::Session& s, float x) {
    double px = 0, py = 0;
    pixel_of(s, x, 1, 0, px, py);
    if (!pick(s, px, py, "replace").ok || s.selection().empty()) return {};
    return s.selection()[0];
}

// The colour drawn through the ring's hole at (0, 1, 0).
std::array<int, 3> hole_colour(ed::Session& s, ed::SceneView& view) {
    std::vector<std::uint8_t> pixels;
    std::string error;
    double x = 0, y = 0;
    pixel_of(s, 0, 1, 0, x, y);
    if (!view.read_display(pixels, error) || pixels.size() != std::size_t{kW} * kH * 4) return {-1, -1, -1};
    const std::uint8_t* c = &pixels[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4];
    return {c[0], c[1], c[2]};
}

}  // namespace

// The id pass places and samples a sprite as the draw does (D329 section 8.5): the tile sprite's centre, opaque on its left half,
// stretched by Sliced, repeated three times by Tiled and mirrored by flip_x, picks the front sprite only where its texel is opaque.
JAGE_TEST(viewport, sliced_tiled_and_flipped_sprites_pick_by_the_texels_they_draw) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const SpriteFixture f = make_sprite_project("editor-viewport-sprite-modes");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    face_sprites(s);
    set_front(s, f, "SpriteRenderer", "sprite", j::Value(f.tile));
    // Simple at scale 2: the centre's texel columns 4 to 7 opaque over x -0.5 to 0, 8 to 11 transparent over 0 to 0.5
    const sc::LocalId simple_left = pick_at(s, -0.2f), simple_right = pick_at(s, 0.2f);
    set_front(s, f, "SpriteRenderer", "flip_x", j::Value(true));
    const sc::LocalId flipped_left = pick_at(s, -0.2f), flipped_right = pick_at(s, 0.2f);
    set_front(s, f, "SpriteRenderer", "flip_x", j::Value(false));
    set_front(s, f, "Transform", "scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)}));
    set_front(s, f, "SpriteRenderer", "size", pair(2, 2));
    // Sliced 2 x 2: the borders keep 0.25 units, the centre's 8 texels stretch over 1.5 units
    set_front(s, f, "SpriteRenderer", "draw_mode", j::Value("Sliced"));
    const sc::LocalId sliced_left = pick_at(s, -0.375f), sliced_right = pick_at(s, 0.375f);
    // Tiled 2 x 2: the centre repeats three times, 0.5 units each, so x 0.375 lies on the third repeat's opaque half
    set_front(s, f, "SpriteRenderer", "draw_mode", j::Value("Tiled"));
    const sc::LocalId tiled_left = pick_at(s, -0.375f), tiled_right = pick_at(s, 0.375f);
    std::printf("    front %s back %s: simple %s %s, flipped %s %s, sliced %s %s, tiled %s %s\n", f.front.str().c_str(), f.back.str().c_str(), simple_left.str().c_str(), simple_right.str().c_str(),
                flipped_left.str().c_str(), flipped_right.str().c_str(), sliced_left.str().c_str(), sliced_right.str().c_str(), tiled_left.str().c_str(), tiled_right.str().c_str());
    JAGE_CHECK(simple_left == f.front && simple_right == f.back);
    JAGE_CHECK(flipped_left == f.back && flipped_right == f.front);
    JAGE_CHECK(sliced_left == f.front && sliced_right == f.back);
    JAGE_CHECK(tiled_left == f.back && tiled_right == f.front);
    (void)p::remove_directory(f.dir);
}

// The page read runs half a second after the last change of a burst (D329 section 8.5): two writes 300 ms apart give one read, and
// none before 500 ms after the second write's import.
JAGE_TEST(viewport, a_burst_of_sheet_edits_reads_the_page_once_after_the_last) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const SpriteFixture f = make_sprite_project("editor-viewport-sprite-burst");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    face_sprites(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error));
    const std::uint64_t reads = view.sprite_page_reads();
    std::int64_t first_change = 0, last_change = 0, first_read = 0;
    int changes = 0;
    // frames until `end`, or until a change is seen when `end` is 0 (at most 5 s)
    const auto frames_until = [&](std::int64_t end) {
        const std::int64_t give_up = p::monotonic_ns() + 5'000'000'000LL;
        const int seen = changes;
        while (end != 0 ? p::monotonic_ns() < end : changes == seen && p::monotonic_ns() < give_up) {
            const std::uint64_t serial = s.asset_change_serial();
            s.poll_assets();
            if (s.asset_change_serial() != serial) { last_change = p::monotonic_ns(); if (first_change == 0) first_change = last_change; ++changes; }
            JAGE_CHECK(view.render_now(error));
            if (first_read == 0 && view.sprite_page_reads() != reads) first_read = p::monotonic_ns();
            p::sleep_ns(10'000'000);
        }
    };
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/sprites/sheet.png"), sprite_sheet_png(0, 255, 255)));
    frames_until(0);
    frames_until(first_change + 300'000'000);
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/sprites/sheet.png"), sprite_sheet_png(0, 0, 255)));
    frames_until(0);
    frames_until(p::monotonic_ns() + 2'000'000'000);
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    std::array<int, 3> after = hole_colour(s, view);
    // a loaded host imports and reads late: the second edit's colour ends the wait, 60 s at most
    for (const std::int64_t give_up = p::monotonic_ns() + 60'000'000'000LL; !(after[0] < 60 && after[1] < 60 && after[2] > 150) && p::monotonic_ns() < give_up;) {
        frames_until(p::monotonic_ns() + 200'000'000);
        after = hole_colour(s, view);
    }
    const double gap = static_cast<double>(last_change - first_change) / 1e9;
    const double after_last = first_read == 0 ? -1 : static_cast<double>(first_read - last_change) / 1e9;
    std::printf("    %d imports, %.2f s from the first to the last; %llu reads, the first %.2f s after the last import; through the hole %d %d %d\n", changes, gap, static_cast<unsigned long long>(view.sprite_page_reads() - reads), after_last, after[0], after[1], after[2]);
    // a slow second import may legitimately come after the first read: one read after the pause is pinned only when the imports came within it
    JAGE_CHECK(first_read != 0 && changes >= 2 && gap >= 0.3);
    if (gap < 0.5) JAGE_CHECK(view.sprite_page_reads() - reads == 1 && after_last >= 0.5);
    JAGE_CHECK(after[0] < 60 && after[1] < 60 && after[2] > 150);
    (void)p::remove_directory(f.dir);
}

// A play start shows the sheet as edited (D329 section 8.5): play reads the pending pages on the frame thread before its first frame
// and never waits for a job, so a read job held up by the services lock the frame thread holds cannot stall it.
JAGE_TEST(viewport, a_play_start_draws_its_first_frame_with_the_edited_sheet) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const SpriteFixture f = make_sprite_project("editor-viewport-sprite-play");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    face_sprites(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error));
    const std::array<int, 3> before = hole_colour(s, view);
    const auto import = [&](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        JAGE_CHECK(p::write_file(p::join(f.dir, "assets/sprites/sheet.png"), sprite_sheet_png(r, g, b)));
        // the polls record the change and then the import's end
        const std::uint64_t serial = s.asset_change_serial();
        for (const jage::test::HangDeadline deadline(60); deadline.open() && s.asset_change_serial() < serial + 2;) { s.poll_assets(); p::sleep_ns(10'000'000); }
        JAGE_CHECK(s.asset_change_serial() >= serial + 2);
    };
    // a read job in flight that waits for the lock the frame thread holds: play reads the page itself
    import(0, 255, 255);
    JAGE_CHECK(view.render_now(error));
    p::sleep_ns(600'000'000);
    std::array<int, 3> held{};
    {
        const auto hold = s.asset_lock();
        JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(s.run("play.start").ok && s.run("play.step").ok);
        JAGE_CHECK(view.render_now(error));
        held = hole_colour(s, view);
    }
    JAGE_CHECK(s.run("play.stop").ok);
    // no job yet: the edit's change is read before the first play frame
    import(0, 0, 255);
    JAGE_CHECK(s.run("play.start").ok && s.run("play.step").ok);
    JAGE_CHECK(view.render_now(error));
    const std::array<int, 3> first = hole_colour(s, view);
    JAGE_CHECK(s.run("play.stop").ok);
    std::printf("    through the hole: %d %d %d, held lock %d %d %d, first play frame %d %d %d\n", before[0], before[1], before[2], held[0], held[1], held[2], first[0], first[1], first[2]);
    JAGE_CHECK(before[0] > 150 && before[2] < 60);
    JAGE_CHECK(held[0] < 60 && held[1] > 150 && held[2] > 150);
    JAGE_CHECK(first[0] < 60 && first[1] < 60 && first[2] > 150);
    (void)p::remove_directory(f.dir);
}

// sprite.reset_size sets a Sliced or Tiled renderer's size in one undo step and refuses a Simple one, which keeps its size.
JAGE_TEST(viewport, sprite_reset_size_is_one_undo_step_and_refuses_a_simple_renderer) {
    const SpriteFixture f = make_sprite_project("editor-viewport-sprite-reset");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    const auto size = [&] {
        const sc::Entity* e = s.active()->doc->find(f.front);
        const j::Value* v = e != nullptr ? e->components.at("SpriteRenderer").find("size") : nullptr;
        return v != nullptr && v->type() == j::Type::Array && v->as_array().size() == 2 ? std::array<double, 2>{v->as_array()[0].as_double(), v->as_array()[1].as_double()} : std::array<double, 2>{-1, -1};
    };
    const ed::CommandResult simple = s.run("sprite.reset_size", obj({{"id", j::Value(f.front.str())}}));
    set_front(s, f, "SpriteRenderer", "size", pair(3, 2));
    set_front(s, f, "SpriteRenderer", "draw_mode", j::Value("Sliced"));
    JAGE_CHECK(s.run("sprite.reset_size", obj({{"id", j::Value(f.front.str())}})).ok);
    const std::array<double, 2> reset = size();
    JAGE_CHECK(s.run("edit.undo").ok);
    const std::array<double, 2> undone = size();
    std::printf("    simple: %s; reset %.2f x %.2f, undone %.2f x %.2f\n", simple.ok ? "ok" : simple.error.c_str(), reset[0], reset[1], undone[0], undone[1]);
    JAGE_CHECK(!simple.ok && simple.error.find("Simple") != std::string::npos);
    // 16 texels at 16 pixels per unit
    JAGE_CHECK(reset[0] == 1.0 && reset[1] == 1.0 && undone[0] == 3.0 && undone[1] == 2.0);
    (void)p::remove_directory(f.dir);
}

namespace {
// The fixture's camera "Shot" becomes MainCamera, a screen camera of priority 0 with `shot` as its component; with `more`, a camera of priority 1 (EV 9),
// a disabled one of priority 5 (EV 2) and one that renders into a texture of priority 9 (EV 12) join it.
void exposure_cameras(const Fixture& f, const std::string& shot, bool more) {
    std::string texture;
    if (more) {
        JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/textures")) && p::write_text(p::join(f.dir, "assets/textures/target.rendertexture.json"), R"({ "jage-render-texture": 1, "width": 32, "height": 16 })"));
        a::Database db(f.dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec = db.find_path("textures/target.rendertexture.json");
        JAGE_CHECK(rec != nullptr && db.save());
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
        texture = hex;
    }
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    sc::Entity* camera = doc.find(f.camera);
    JAGE_CHECK(camera != nullptr);
    camera->name = "MainCamera";
    camera->components["Camera"] = json(shot);
    camera->components["Transform"] = json(R"({"position": [0.0, 1.5, 6.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    if (more) {
        doc.create("Second", {}).components["Camera"] = json(R"({"$v": 2, "priority": 1, "ev100": 9})");
        sc::Entity& off = doc.create("Disabled", {});
        off.components["Camera"] = json(R"({"$v": 2, "priority": 5, "ev100": 2})");
        off.components["Enabled"] = json(R"({"value": false})");
        doc.create("Target", {}).components["Camera"] = json(R"({"$v": 2, "priority": 9, "ev100": 12, "target_texture": ")" + texture + "\"}");
    }
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
}

double mean_luminance(const std::string& png) {
    std::vector<std::uint8_t> bytes;
    a::Image img;
    std::string error;
    JAGE_CHECK(p::read_file(png, bytes) && a::decode_png(bytes, img, error));
    double sum = 0;
    const std::size_t n = img.pixels.size() / 4;
    for (std::size_t i = 0; i < n; ++i) sum += 0.2126 * img.pixels[i * 4] + 0.7152 * img.pixels[i * 4 + 1] + 0.0722 * img.pixels[i * 4 + 2];
    return n != 0 ? sum / static_cast<double>(n) : 0;
}

void view_from_the_scene_camera(ed::Session& s) {
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.5)}, {"z", j::Value(6.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
}

j::Value size_args() { return obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}); }
}  // namespace

// The Scene view draws at the exposure and with the post-processing of the scene's frame camera: its frame has the luminance `jage render` gives through that camera.
JAGE_TEST(viewport, the_viewport_takes_the_frame_cameras_exposure_and_post_processing) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure");
    exposure_cameras(f, R"({"$v": 2, "fov": 60.0, "main": true, "ev100": 13, "post_processing": true})", false);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    const std::string view_png = p::join(f.dir, "view.png"), camera_png = p::join(f.dir, "camera.png");
    j::Value args = size_args();
    args.as_object().emplace_back("out", j::Value("view.png"));
    const ed::CommandResult r = s.run("viewport.render", args);
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    %s\n", r.error.c_str()); return; }
    JAGE_CHECK(r.value.find("ev100") != nullptr && r.value.find("ev100")->as_double() == 13.0 && r.value.find("post_processing")->as_bool() && r.value.find("exposure_mode")->as_string() == "fixed");
    const std::string size = std::to_string(kW) + "x" + std::to_string(kH);
    const std::string_view cli[] = {"render", f.dir, "main", "--camera", "MainCamera", "--size", size, "--out", camera_png};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli, res) && p::exists(camera_png));
    if (!p::exists(camera_png)) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
    const double mine = mean_luminance(view_png), theirs = mean_luminance(camera_png);
    std::printf("    mean luminance: viewport %.2f, render %.2f\n", mine, theirs);
    JAGE_CHECK(theirs > 0 && std::fabs(mine - theirs) <= 0.02 * theirs);
    (void)p::remove_directory(f.dir);
}

// The frame camera is the last enabled screen camera in render order: a disabled one and one with a render texture do not count.
JAGE_TEST(viewport, the_frame_camera_is_the_last_enabled_screen_camera) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-order");
    exposure_cameras(f, R"({"$v": 2, "fov": 60.0, "main": true, "ev100": 5})", true);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    const ed::CommandResult r = s.run("viewport.render", size_args());
    JAGE_CHECK(r.ok && r.value.find("ev100") != nullptr && r.value.find("ev100")->as_double() == 9.0);
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    (void)p::remove_directory(f.dir);
}

namespace {
// One `viewport.render` of a session without a window: its `complete`, and what `lacks` names.
struct Rendered { bool whole = false; std::string lacks; };
Rendered render_without_a_window(ed::Session& s, double frames, const char* out = nullptr) {
    j::Value args = size_args();
    args.as_object().emplace_back("frames", j::Value(frames));
    if (out != nullptr) args.as_object().emplace_back("out", j::Value(out));
    const ed::CommandResult r = s.run("viewport.render", args);
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    %s\n", r.error.c_str()); return {}; }
    const j::Value* lacks = r.value.find("lacks");
    const Rendered picture{r.value.find("complete")->as_bool(), lacks != nullptr ? lacks->as_string() : std::string()};
    JAGE_CHECK(picture.whole == picture.lacks.empty());
    return picture;
}
constexpr const char* kFixedShot = R"({"$v": 2, "fov": 60.0, "main": true, "ev100": 13, "post_processing": true})";
}  // namespace

// Bug: the command turns the camera and turns it back, so its last frame always starts the histories again, and `complete` was false for good.
JAGE_TEST(viewport, a_render_without_a_window_is_complete_while_its_histories_converge) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-complete");
    exposure_cameras(f, kFixedShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    JAGE_CHECK(s.run("viewport.aa", obj({{"method", j::Value("temporal")}})).ok);
    ed::SceneView& v = ed::scene_view(s);
    int calls = 1;
    for (const jage::test::HangDeadline deadline(120.0); !render_without_a_window(s, 1).whole && deadline.open();) ++calls;
    std::printf("    complete at call %d, a still of this view takes %u frames\n", calls, v.renderer() != nullptr ? v.renderer()->still_frames() : 0u);
    JAGE_CHECK(v.renderer() != nullptr && v.renderer()->still_frames() > 2);
    for (const double frames : {8.0, 1.0, 40.0}) {
        const Rendered picture = render_without_a_window(s, frames);
        std::printf("    %.0f frames: complete %d, the view %s\n", frames, picture.whole ? 1 : 0, v.stale() ? "draws on" : "rests");
        JAGE_CHECK(picture.whole && v.stale());
    }
    JAGE_CHECK(render_without_a_window(s, 8, "complete.png").whole && p::exists(p::join(f.dir, "complete.png")));
}

// What the picture needs and lacks keeps `complete` false and is named: a program that is being made, what a source of the sky makes, the sky's light.
JAGE_TEST(viewport, a_render_without_a_window_names_what_its_picture_lacks) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-lacks");
    exposure_cameras(f, kFixedShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr && s.create_scene("empty", false, error, false) != nullptr);
    ed::SceneView& v = ed::scene_view(s);
    JAGE_CHECK(v.render_now(error) && v.renderer() != nullptr);
    if (v.renderer() == nullptr) return;
    jage::renderer::Renderer& r = *v.renderer();
    const jage::test::HangDeadline deadline(300.0);
    const auto until_whole = [&] {
        int calls = 1;
        while (!render_without_a_window(s, 8).whole && deadline.open()) ++calls;
        return calls;
    };
    const auto lacks = [&](const char* what) {
        const Rendered picture = render_without_a_window(s, 1);
        std::printf("    complete %d, lacks: %s\n", picture.whole ? 1 : 0, picture.lacks.c_str());
        return !picture.whole && picture.lacks.find(what) != std::string::npos;
    };
    // the boxes' programs are asked for, and the worker makes none before it is told to
    r.set_threaded_pipelines(true, 0, jage::renderer::Renderer::kWorkerSteps);
    s.set_active("main");
    view_from_the_scene_camera(s);
    JAGE_CHECK(lacks("shaders") && lacks("shaders") && r.off_frame_work().unfinished > 0);
    while ((r.step_threaded_pipelines() || r.off_frame_work().unfinished != 0) && deadline.open()) JAGE_CHECK(v.render_now(error));
    r.set_threaded_pipelines(false);
    std::printf("    whole %d calls after the last program was made\n", until_whole());

    struct Busy final : jage::renderer::ProceduralSource {
        bool busy = true;
        void collect(jage::renderer::Renderer&, const jage::renderer::ProceduralView&, std::vector<jage::renderer::ProceduralDraw>&) override {}
        void record(jage::renderer::Renderer&, const jage::renderer::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
        bool unsettled() const noexcept override { return busy; }
    } source;
    r.add_procedural_source(&source);
    JAGE_CHECK(lacks("what the sky still makes"));
    source.busy = false;
    JAGE_CHECK(render_without_a_window(s, 1).whole);
    r.remove_procedural_source(&source);

    JAGE_CHECK(s.run("viewport.clipmap", obj({{"tier", j::Value("low")}})).ok && lacks("the sky's light"));
    const int calls = until_whole();
    std::printf("    whole %d calls after the sky's light was asked for, the clipmap %s\n", calls, r.scene_clipmap() != nullptr && r.scene_clipmap()->stats().settled ? "settled" : "still builds");
    JAGE_CHECK(deadline.open());
}

// view.exposure: the view's own choice overrides the scene camera, `scene` gives it back, and the choice is kept with the camera in the preferences.
JAGE_TEST(viewport, view_exposure_fixed_auto_and_post_off_override_the_scene) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-choice");
    exposure_cameras(f, R"({"$v": 2, "fov": 60.0, "main": true, "ev100": 5, "post_processing": true})", false);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    const auto set = [&](std::initializer_list<std::pair<const char*, j::Value>> fields) {
        j::Value args = size_args();
        for (const auto& [k, v] : fields) args.as_object().emplace_back(k, v);
        const ed::CommandResult r = s.run("view.exposure", args);
        JAGE_CHECK(r.ok);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r.value;
    };
    const auto number = [](const j::Value& v, const char* key) { const j::Value* x = v.find(key); return x != nullptr ? x->as_double() : -1000.0; };
    const auto text = [](const j::Value& v, const char* key) { const j::Value* x = v.find(key); return x != nullptr ? x->as_string() : std::string(); };
    const auto post = [](const j::Value& v) { const j::Value* x = v.find("post_processing"); return x != nullptr && x->as_bool(); };
    j::Value v = set({});
    JAGE_CHECK(text(v, "mode") == "scene" && number(v, "ev100") == 5.0 && post(v) && text(v, "exposure_mode") == "fixed");
    v = set({{"mode", j::Value("fixed")}, {"ev100", j::Value(8.0)}});
    JAGE_CHECK(number(v, "ev100") == 8.0 && number(v, "fixed_ev100") == 8.0 && post(v));
    v = set({{"post", j::Value("off")}});
    JAGE_CHECK(!post(v) && v.find("post_processing") != nullptr && text(v, "post") == "off" && number(v, "ev100") == 8.0);
    const ed::CommandResult bad = s.run("view.exposure", obj({{"mode", j::Value("bright")}}));
    JAGE_CHECK(!bad.ok);
    v = set({{"mode", j::Value("auto")}});
    JAGE_CHECK(text(v, "exposure_mode") == "auto");
    v = set({{"mode", j::Value("fixed")}, {"ev100", j::Value(8.0)}, {"post", j::Value("off")}});
    JAGE_CHECK(s.save_preferences(error));
    {
        ed::Session t;
        t.autosave_enabled = false;
        JAGE_CHECK(t.open_project(f.dir, error) && t.active() != nullptr && t.camera.exposure == ed::ExposureChoice::Fixed && t.camera.ev100 == 8.0f && t.camera.post == ed::PostChoice::Off);
    }
    v = set({{"mode", j::Value("scene")}, {"post", j::Value("scene")}});
    JAGE_CHECK(number(v, "ev100") == 5.0 && post(v) && text(v, "exposure_mode") == "fixed" && text(v, "mode") == "scene" && text(v, "post") == "scene");
    (void)p::remove_directory(f.dir);
}

namespace {
// A frame of the editor's loop: what ended beside the frames, the asset index's write among it, is taken in before the view draws.
bool loop_frame(ed::Session& s, ed::SceneView& view, std::string& error) {
    s.finish_ended_background();
    return view.render_now(error, false);
}
// Draws until nothing is left to come, as the editor's loop does, and answers the exposure of the last frame.
double drawn_ev100(ed::SceneView& view, std::string& error, ed::Session* window = nullptr) {
    for (int i = 0; i < 400 && (i < 8 || view.stale()); ++i) JAGE_CHECK(window != nullptr ? loop_frame(*window, view, error) : view.render_now(error, false));
    return static_cast<double>(view.renderer()->stats().exposure_ev100);
}
// What the picture that stands is metered at. Bug: back from a fixed exposure the view drew one frame and stayed at the camera's own ev100, unmetered.
double metered_ev100(ed::Session& s, ed::SceneView& view, std::string& error) {
    JAGE_CHECK(s.run("view.exposure", obj({{"mode", j::Value("fixed")}, {"ev100", j::Value(3.0)}})).ok);
    (void)drawn_ev100(view, error, &s);
    JAGE_CHECK(s.run("view.exposure", obj({{"mode", j::Value("scene")}})).ok);
    return drawn_ev100(view, error, &s);
}
constexpr const char* kMeteringShot = R"({"$v": 2, "fov": 60.0, "main": true, "exposure_mode": "Auto", "ev100": 14.5, "post_processing": true})";
}  // namespace

// Bug: a view whose time stands never adapts, so Animate switched off kept the exposure of whatever its last running frame showed.
JAGE_TEST(viewport, animate_off_meters_the_still_picture) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-animate");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const double before = drawn_ev100(view, error);
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.light.str())}, {"type", j::Value("Light")}, {"value", json(R"({"$v": 1, "kind": "Directional", "intensity": 120000.0})")}})).ok);
    for (int i = 0; i < 6; ++i) { view.advance_clock(1.0f / 60); JAGE_CHECK(view.render_now(error, false)); }
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(false)}})).ok);
    const double held = drawn_ev100(view, error), metered = metered_ev100(s, view, error);
    std::printf("    before %.3f, held after Animate %.3f, the still picture %.3f\n", before, held, metered);
    JAGE_CHECK(std::fabs(metered - before) > 1 && std::fabs(held - metered) < 0.02);
}

// A camera that goes from the open into the dark takes the exposure of where it is, though the view's time stands.
JAGE_TEST(viewport, a_still_view_meters_the_place_its_camera_goes_to) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-place");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const double boxes = drawn_ev100(view, error);
    JAGE_CHECK(std::fabs(boxes - metered_ev100(s, view, error)) < 0.02);
    // close to the red box's face, which fills the view
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(-1.5)}, {"y", j::Value(0.5)}, {"z", j::Value(0.9)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}})).ok);
    const double face = drawn_ev100(view, error), metered = metered_ev100(s, view, error);
    view_from_the_scene_camera(s);
    const double back = drawn_ev100(view, error);
    std::printf("    the boxes %.3f, the face %.3f (metered %.3f), back %.3f\n", boxes, face, metered, back);
    JAGE_CHECK(std::fabs(face - boxes) > 0.1 && std::fabs(face - metered) < 0.02 && std::fabs(back - boxes) < 0.02);
}

// Bug: in a window the first frames leave out what still compiles, and the exposure stayed at what the first metered one of them showed.
JAGE_TEST(viewport, a_window_ends_at_the_exposure_of_its_whole_picture) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-window");
    exposure_cameras(f, kMeteringShot, false);
    struct CacheBack { std::string dir = jage::shaders::cache_directory(); ~CacheBack() { jage::shaders::set_cache_directory(dir); } } const cache_back;
    jage::shaders::set_cache_directory(p::join(f.dir, "no-shaders"));
    std::string error;
    double held[2] = {}, metered[2] = {};
    int unfinished[2] = {};
    // an empty cache, then the filled one: both starts end at one value
    for (int run = 0; run < 2; ++run) {
        ed::Session s;
        s.autosave_enabled = false;
        s.frame_loop = s.open_world_in_background = true;
        JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
        s.view_look = {};  // a window starts without effects, at a brightness that is not metered
        view_from_the_scene_camera(s);
        ed::SceneView& view = ed::scene_view(s);
        view.set_size(kW, kH);
        const jage::test::HangDeadline deadline(300.0);
        for (int i = 0; (i < 8 || view.stale()) && deadline.open(); ++i) {
            JAGE_CHECK(loop_frame(s, view, error));
            unfinished[run] += view.shader_wait().waiting() ? 1 : 0;
        }
        JAGE_CHECK(deadline.open());
        held[run] = static_cast<double>(view.renderer()->stats().exposure_ev100);
        metered[run] = metered_ev100(s, view, error);
        std::printf("    %s cache: %d unfinished frames, held %.3f, the whole picture %.3f\n", run == 0 ? "empty" : "filled", unfinished[run], held[run], metered[run]);
    }
    JAGE_CHECK(unfinished[0] > 0 && std::fabs(held[0] - metered[0]) < 0.02 && std::fabs(held[1] - metered[1]) < 0.02 && std::fabs(held[0] - held[1]) < 0.02);
}

namespace {
// The part of an exposure's step that `seconds` of the default volume's adaptation do not allow; the last hundredth goes in one step.
double beyond_adaptation(double before, double now, double target, double seconds) {
    return std::fabs(now - before) - std::fabs(target - before) * (1 - std::exp(-seconds / (target > before ? 0.4 : 1.5))) - 0.0101;
}
}  // namespace

// Bug: a view whose time stands took every metering at once, so the light of a flight jumped from frame to frame.
JAGE_TEST(viewport, the_exposure_follows_a_flight_over_real_time_and_ends_at_the_still_pictures) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-flight");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.view_look = {};  // a window starts without effects, at a brightness that is not metered
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const jage::test::HangDeadline deadline(300.0);
    constexpr double kFrame = 1.0 / 60;
    double ev = 0, target = 0, widest = 0, beyond = -1, low = 1e9, high = -1e9;
    const auto frame = [&] {
        view.advance_clock(static_cast<float>(kFrame));
        JAGE_CHECK(loop_frame(s, view, error));
        const double before = std::exchange(ev, static_cast<double>(view.renderer()->stats().exposure_ev100));
        target = static_cast<double>(view.renderer()->stats().exposure_target_ev100);
        widest = std::max(widest, std::fabs(ev - before));
        beyond = std::max(beyond, beyond_adaptation(before, ev, target, kFrame));
        low = std::min(low, target);
        high = std::max(high, target);
    };
    const auto rest = [&] { int n = 0; do frame(); while ((++n < 8 || view.stale()) && deadline.open()); return n; };
    (void)rest();
    const double still = metered_ev100(s, view, error);
    (void)rest();
    const double start = ev;
    JAGE_CHECK(std::fabs(start - still) < 0.02);
    // six quick flights between the boxes and the green one's bright face, which fills the view
    widest = 0; beyond = -1; low = 1e9; high = -1e9;
    for (int leg = 0; leg < 6; ++leg) {
        const double way = leg % 2 == 0 ? 0.25 : -0.25;
        for (int i = 0; i < 12; ++i) {
            if (i < 4) JAGE_CHECK(s.run("view.fly", obj({{"up", j::Value(-1.0 * way)}, {"forward", j::Value(5.1 * way)}})).ok);
            frame();
        }
    }
    const int frames = rest();
    std::printf("    a flight between EV100 %.3f and %.3f: widest step %.4f, beyond the adaptation %.4f; it began at %.3f and landed at %.3f after %d frames at rest\n", low, high, widest, std::max(0.0, beyond), start, ev, frames);
    JAGE_CHECK(high - low > 0.3 && beyond <= 0 && std::fabs(ev - start) < 0.02);
    // the metering of a camera that stands does not swing
    low = 1e9; high = -1e9;
    for (int i = 0; i < 40; ++i) {
        view.redraw();
        frame();
        low = std::min(low, static_cast<double>(view.renderer()->stats().exposure_metered_ev100));
        high = std::max(high, static_cast<double>(view.renderer()->stats().exposure_metered_ev100));
    }
    std::printf("    metered at rest %.4f to %.4f\n", low, high);
    JAGE_CHECK(high - low < 0.02);
    // a camera set to another place is there at once
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.5)}, {"z", j::Value(0.9)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}})).ok);
    for (int i = 0; i < 8; ++i) frame();
    std::printf("    a jump: %.3f, metered %.3f\n", ev, target);
    JAGE_CHECK(std::fabs(ev - start) > 0.3 && std::fabs(ev - target) < 0.05 && deadline.open());
}

// The Game tab's Edit Mode picture has no running time either: its exposure follows its camera over real time.
JAGE_TEST(viewport, the_game_tabs_exposure_follows_its_camera_in_edit_mode) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-game");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    JAGE_CHECK(app->init(error) && app->open_project(f.dir, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    app->set_size(640, 400);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok);
    s.open_world_in_background = true;
    ed::GameView& game = ed::game_view(s);
    const jage::test::HangDeadline deadline(300.0);
    double ev = 0, widest = 0, beyond = -1, low = 1e9, high = -1e9;
    const auto frame = [&] {
        JAGE_CHECK(app->frame(0.016f));
        if (game.host() == nullptr || game.host()->renderer() == nullptr) return false;
        const auto& drawn = game.host()->renderer()->stats();
        const double before = std::exchange(ev, static_cast<double>(drawn.exposure_ev100)), target = static_cast<double>(drawn.exposure_target_ev100);
        widest = std::max(widest, std::fabs(ev - before));
        // a frame counts a tenth of a second at most, and two meterings may come in with one
        beyond = std::max(beyond, beyond_adaptation(before, ev, target, 0.2));
        low = std::min(low, target);
        high = std::max(high, target);
        return drawn.exposure_auto;
    };
    const auto rest = [&] { for (int n = 0; (n < 8 || game.stale()) && deadline.open();) n += frame() ? 1 : 0; };
    rest();
    const double start = ev;
    widest = 0; beyond = -1; low = 1e9; high = -1e9;
    for (int place = 0; place < 4; ++place) {
        const char* at = place % 2 == 0 ? R"({"position": [0.0, 0.5, 0.9], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})" : R"({"position": [0.0, 1.5, 6.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})";
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.camera.str())}, {"type", j::Value("Transform")}, {"value", json(at)}})).ok);
        for (int i = 0; i < 12; ++i) (void)frame();
    }
    rest();
    std::printf("    the Game tab between EV100 %.3f and %.3f: widest step %.4f, beyond the adaptation %.4f; it began at %.3f and ended at %.3f\n", low, high, widest, std::max(0.0, beyond), start, ev);
    JAGE_CHECK(high - low > 0.3 && beyond <= 0 && std::fabs(ev - start) < 0.02);
    app.reset();
    s.shutdown();
}

namespace {
// Fills the picture before it is metered, dark in one frame and bright in the next.
struct SwingingPicture final : jage::renderer::RendererFeature {
    std::uint32_t frames = 0;
    [[nodiscard]] std::string_view name() const noexcept override { return "swinging picture"; }
    [[nodiscard]] jage::renderer::RenderPassEvent event() const noexcept override { return jage::renderer::RenderPassEvent::BeforeRenderingPostProcessing; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    void record(jage::renderer::FeatureFrame& f) override {
        jage::rendergraph::PassAttachment a;
        a.texture = f.color;
        a.clear[0] = a.clear[1] = a.clear[2] = (++frames % 2 == 0 ? 0.04f : 0.08f) * f.renderer.frame_pre_exposure();
        jage::rendergraph::PassDesc fill;
        fill.name = "swinging-picture";
        fill.colors = {a};
        fill.execute = [](jage::rendergraph::PassContext&) {};
        (void)f.graph.add_pass(std::move(fill));
    }
};
}  // namespace

namespace {
// Marks every picture as one that still lacks something.
struct UnfinishedPictures final : jage::renderer::RendererFeature {
    [[nodiscard]] std::string_view name() const noexcept override { return "unfinished pictures"; }
    [[nodiscard]] jage::renderer::RenderPassEvent event() const noexcept override { return jage::renderer::RenderPassEvent::AfterRendering; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    void record(jage::renderer::FeatureFrame& f) override { f.renderer.note_partial_picture(); }
};
}  // namespace

// An open whose camera is put to its kept place after the first pictures stands at that place's brightness at once.
JAGE_TEST(viewport, a_camera_set_to_its_place_among_unfinished_pictures_starts_there_while_the_clock_runs) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-set");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.view_look = {};  // a window starts at a brightness that is not metered
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(true)}})).ok);
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const jage::test::HangDeadline deadline(120.0);
    const auto frame = [&] {
        view.advance_clock(1.0f / 60);
        s.finish_ended_background();
        JAGE_CHECK(view.render_now(error, false));
    };
    // until a whole picture is metered: one with stand-in surfaces has another brightness
    for (int i = 0; (i < 8 || view.renderer()->stats().exposure_waits) && deadline.open(); ++i) frame();
    JAGE_CHECK(!view.renderer()->stats().exposure_waits);
    view.renderer()->add_feature(std::make_unique<UnfinishedPictures>());
    view.renderer()->reset_exposure();
    const auto& st = view.renderer()->stats();
    do frame(); while (st.exposure_unmetered && deadline.open());
    for (int i = 0; i < 4; ++i) frame();
    const float before = st.exposure_ev100;
    JAGE_CHECK(st.exposure_waits);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.5)}, {"z", j::Value(0.9)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}})).ok);
    for (int i = 0; i < 8; ++i) frame();
    std::printf("    from EV100 %.3f to a place metered at %.3f: %.3f eight pictures after\n", static_cast<double>(before), static_cast<double>(st.exposure_target_ev100), static_cast<double>(st.exposure_ev100));
    JAGE_CHECK(std::fabs(st.exposure_target_ev100 - before) > 0.3f && std::fabs(st.exposure_ev100 - st.exposure_target_ev100) < 0.05f && deadline.open());
}

// Bug: a view that stands drew on for minutes with a volume that adapts slowly, and without end while its metering swung.
JAGE_TEST(viewport, a_view_that_stands_rests_with_a_slow_volume_and_with_a_metering_that_swings) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-rest");
    exposure_cameras(f, kMeteringShot, false);
    JAGE_CHECK(p::write_text(p::join(f.dir, "assets/slow.volume.json"),
                             R"({"format": "jage-volume-profile", "version": 1, "name": "Slow", "effects": {"Exposure": {"adaptBrighter": {"value": 60.0, "override": true}, "adaptDarker": {"value": 60.0, "override": true}}}})"));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const auto slow = db.find_path("slow.volume.json");
    JAGE_CHECK(slow != nullptr && db.save());
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    doc.create("Slow", {}).components["Volume"] = json("{\"profile\": \"" + (slow != nullptr ? slow->id.str() : std::string()) + "\"}");
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.view_look = {};  // a window starts at a brightness that is not metered
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const jage::test::HangDeadline deadline(240.0);
    // the clock runs once shaders, light and index are there
    for (int i = 0; (i < 8 || view.stale()) && deadline.open(); ++i) JAGE_CHECK(loop_frame(s, view, error));
    double low = 1e9, high = -1e9;
    // the seconds of whole pictures until the view rests, 20 at most
    const auto rest = [&] {
        constexpr double kFrame = 0.05;
        double seconds = 0;
        do {
            view.advance_clock(static_cast<float>(kFrame));
            JAGE_CHECK(loop_frame(s, view, error));
            low = std::min(low, static_cast<double>(view.renderer()->stats().exposure_target_ev100));
            high = std::max(high, static_cast<double>(view.renderer()->stats().exposure_target_ev100));
            if (!view.renderer()->stats().exposure_waits && !view.shader_wait().waiting()) seconds += kFrame;
        } while (seconds < 20 && view.stale() && deadline.open());
        return seconds;
    };
    // by hand from the boxes to the green one's bright face, which fills the view
    JAGE_CHECK(s.run("view.fly", obj({{"up", j::Value(-1.0)}, {"forward", j::Value(5.1)}})).ok);
    const double flight = rest(), ev = static_cast<double>(view.renderer()->stats().exposure_ev100), way = high - low;
    const double still = metered_ev100(s, view, error);
    std::printf("    a volume of 60 s: at rest after %.2f s at EV100 %.3f, the still picture %.3f, a way of %.3f\n", flight, ev, still, way);
    JAGE_CHECK(way > 0.3 && flight < 12 && std::fabs(ev - still) < 0.02);
    view.renderer()->add_feature(std::make_unique<SwingingPicture>());
    view.redraw();
    for (int i = 0; i < 6; ++i) { view.redraw(); JAGE_CHECK(view.render_now(error, false)); }
    low = 1e9; high = -1e9;
    const double swung = rest(), held = static_cast<double>(view.renderer()->stats().exposure_ev100);
    std::printf("    a metering between EV100 %.3f and %.3f: at rest after %.2f s at %.3f\n", low, high, swung, held);
    JAGE_CHECK(high - low > 0.9 && swung < 12 && held > low - 0.001 && held < high + 0.001 && !view.stale() && deadline.open());
}

JAGE_TEST(viewport, the_game_tab_rests_with_a_metering_that_swings) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-game-rest");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    JAGE_CHECK(app->init(error) && app->open_project(f.dir, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    app->set_size(640, 400);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok);
    s.open_world_in_background = true;
    ed::GameView& game = ed::game_view(s);
    const jage::test::HangDeadline deadline(300.0);
    for (int n = 0; (n < 8 || game.stale()) && deadline.open();) {
        JAGE_CHECK(app->frame(0.016f));
        n += game.host() != nullptr && game.host()->renderer() != nullptr && game.host()->renderer()->stats().exposure_auto ? 1 : 0;
    }
    JAGE_CHECK(deadline.open());
    if (game.host() == nullptr || game.host()->renderer() == nullptr) return;
    game.host()->renderer()->add_feature(std::make_unique<SwingingPicture>());
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.camera.str())}, {"type", j::Value("Transform")}, {"value", json(R"({"position": [0.0, 1.5, 5.9], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})")}})).ok);
    const jage::test::HangDeadline standing(120.0);
    double low = 1e9, high = -1e9;
    int frames = 0;
    while ((++frames < 16 || game.stale()) && standing.open()) {
        JAGE_CHECK(app->frame(0.016f));
        if (frames < 8) continue;
        low = std::min(low, static_cast<double>(game.host()->renderer()->stats().exposure_target_ev100));
        high = std::max(high, static_cast<double>(game.host()->renderer()->stats().exposure_target_ev100));
    }
    std::printf("    the Game tab's metering between EV100 %.3f and %.3f: at rest after %d frames\n", low, high, frames);
    JAGE_CHECK(high - low > 0.9 && standing.open() && !game.stale());
    app.reset();
    s.shutdown();
}

namespace {
// What the Game tab samples, read between two frames.
std::vector<std::uint8_t> target_pixels(jage::rhi::Device& device, jage::rhi::TextureHandle target) {
    namespace r = jage::rhi;
    const r::TextureDesc d = device.texture_desc(target);
    const std::uint32_t row = d.width * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * d.height;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = device.create_buffer(bd);
    r::CommandList* cl = device.create_command_list(r::QueueType::Graphics, "game-target");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{target, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, pitch);
    const r::TextureBarrier back[] = {{target, r::ResourceState::CopySource, r::ResourceState::ShaderRead}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    device.wait(r::QueueType::Graphics, device.submit(r::QueueType::Graphics, lists));
    std::vector<std::uint8_t> px(static_cast<std::size_t>(row) * d.height);
    if (const auto* bytes = static_cast<const std::uint8_t*>(device.map(readback)); bytes != nullptr)
        for (std::uint32_t y = 0; y < d.height; ++y) std::memcpy(px.data() + static_cast<std::size_t>(y) * row, bytes + static_cast<std::size_t>(y) * pitch, row);
    device.unmap(readback);
    device.destroy_command_list(cl);
    device.destroy(readback);
    return px;
}
// The exposures of the pictures a tab showed until it stood, one for each that differs from the one before it.
struct Shown {
    std::vector<double> evs, lights;
    double rest = 0;
    [[nodiscard]] double widest() const {
        double w = evs.empty() ? 99 : 0;
        for (const double ev : evs) w = std::max(w, std::fabs(ev - rest));
        return w;
    }
    // how far the mean light of a picture lies from the last one's, in parts of it
    [[nodiscard]] double off() const {
        double w = lights.empty() ? 99 : 0;
        for (const double l : lights) w = std::max(w, std::fabs(l / std::max(lights.back(), 1e-6) - 1));
        return w;
    }
};
double light_of(const std::vector<std::uint8_t>& px) {
    double sum = 0;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) sum += 0.2126 * px[i] + 0.7152 * px[i + 1] + 0.0722 * px[i + 2];
    return px.empty() ? 0 : sum / static_cast<double>(px.size() / 4);
}
// The metering is far from this camera's own ev100, which no picture may show.
constexpr const char* kFarFromItsOwn = R"({"$v": 2, "fov": 60.0, "main": true, "exposure_mode": "Auto", "ev100": 6.0, "post_processing": true})";
}  // namespace

// Bug: after an open, Play and Stop a tab showed pictures at the camera's own ev100, dark or bright, until the first metering came back.
JAGE_TEST(viewport, the_tabs_first_picture_after_open_play_and_stop_has_the_brightness_it_rests_at) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    for (const bool game_tab : {false, true}) {
        const Fixture f = make_project(game_tab ? "editor-exposure-start-game" : "editor-exposure-start-scene");
        exposure_cameras(f, kFarFromItsOwn, false);
        // the second open finds the value the first one stored
        for (const char* open : {"first open", "second open"}) {
            ed::Session s;
            s.autosave_enabled = false;
            s.open_world_in_background = true;
            auto app = std::make_unique<ed::EditorApp>(s, true);
            std::string error;
            JAGE_CHECK(app->init(error) && app->open_project(f.dir, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
            app->set_size(640, 400);
            JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value(game_tab ? "game" : "viewport")}})).ok);
            view_from_the_scene_camera(s);
            s.view_look = {};  // a window starts at a brightness that is not metered
            ed::SceneView& scene = ed::scene_view(s);
            ed::GameView& game = ed::game_view(s);
            const jage::test::HangDeadline deadline(300.0);
            std::vector<std::uint8_t> before;
            const auto until_it_stands = [&](int least) {
                Shown out;
                for (int n = 0; (n < least || s.play_starting() || (!s.playing() && (game_tab ? game.stale() : scene.stale()))) && deadline.open();) {
                    JAGE_CHECK(app->frame(0.016f));
                    // the Game tab's host is made beside the frames
                    n += !game_tab || (game.host() != nullptr && game.host()->renderer() != nullptr && game.host()->renderer()->stats().exposure_auto) ? 1 : 0;
                    std::vector<std::uint8_t> px;
                    if (game_tab) {
                        if (game.target().valid() && game.device() != nullptr && !game.picture_waits()) px = target_pixels(*game.device(), game.target());
                    } else {
                        s.finish_ended_background();
                        JAGE_CHECK(scene.render_now(error, false));
                        if (scene.display().valid()) (void)scene.read_display(px, error, false);
                    }
                    const jage::renderer::Renderer* r = !game_tab ? scene.renderer() : game.host() != nullptr ? game.host()->renderer() : nullptr;
                    if (r == nullptr) continue;
                    out.rest = static_cast<double>(r->stats().exposure_ev100);
                    if (px.empty() || px == before) continue;
                    out.lights.push_back(light_of(px));
                    before = std::move(px);
                    out.evs.push_back(out.rest);
                }
                return out;
            };
            const Shown opened = until_it_stands(12);
            const auto step = [&](const char* command) {
                JAGE_CHECK(s.run(command).ok);
                return until_it_stands(60);
            };
            const Shown play = step("play.start"), stop = step("play.stop"), again = step("play.start"), end = step("play.stop");
            const bool stored = open[0] == 's';
            std::printf("    %s tab, %s: %zu pictures, at rest at EV100 %.3f, the widest from it %.3f, the light %.1f %% off\n", game_tab ? "Game" : "Scene", open, opened.evs.size(), opened.rest, opened.widest(), opened.off() * 100);
            JAGE_CHECK(opened.rest > 10 && opened.widest() < (stored ? 0.05 : 4.0));
            for (const auto& [name, shown] : {std::pair{"Play", &play}, std::pair{"Stop", &stop}, std::pair{"Play again", &again}, std::pair{"Stop again", &end}}) {
                std::printf("    %s: %zu pictures, at rest at EV100 %.3f, the widest from it %.3f, the light %.1f %% off\n", name, shown->evs.size(), shown->rest, shown->widest(), shown->off() * 100);
                // an unchanged picture is the one before the press
                JAGE_CHECK(std::fabs(shown->rest - opened.rest) < 0.05 && (shown->evs.empty() || (shown->widest() < 0.05 && shown->off() < 0.03)));
            }
            JAGE_CHECK(s.save_preferences(error));
            app.reset();
            s.shutdown();
        }
    }
}

// The same without a window: the picture a command draws first is the one it draws last.
JAGE_TEST(viewport, a_commands_first_picture_after_open_play_and_stop_has_the_exposure_it_rests_at) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-exposure-start-session");
    exposure_cameras(f, kFarFromItsOwn, false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    ed::SceneView& scene = ed::scene_view(s);
    scene.set_size(kW, kH);
    ed::GameView& game = ed::game_view(s);
    for (const char* command : {"", "play.start", "play.stop", "play.start", "play.stop"}) {
        JAGE_CHECK(command[0] == 0 || s.run(command).ok);
        double first[2] = {}, last[2] = {};
        for (int i = 0; i < 14; ++i) {
            std::vector<std::uint8_t> px;
            std::uint32_t w = 0, h = 0;
            scene.redraw();
            JAGE_CHECK(scene.render_now(error) && game.render_now(error, &px, &w, &h) && game.host() != nullptr && game.host()->renderer() != nullptr);
            if (game.host() == nullptr || game.host()->renderer() == nullptr) return;
            last[0] = static_cast<double>(scene.renderer()->stats().exposure_ev100);
            last[1] = static_cast<double>(game.host()->renderer()->stats().exposure_ev100);
            if (i == 0) { first[0] = last[0]; first[1] = last[1]; }
        }
        std::printf("    %s: Scene view EV100 %.3f, at rest %.3f; Game view %.3f, at rest %.3f\n", command[0] == 0 ? "open" : command, first[0], last[0], first[1], last[1]);
        JAGE_CHECK(last[0] > 10 && last[1] > 10 && std::fabs(first[0] - last[0]) < 0.05 && std::fabs(first[1] - last[1]) < 0.05);
    }
    s.shutdown();
}

// Bug: a data mode meters nothing, so one chosen while the exposure adapted kept the view drawing for ever.
JAGE_TEST(viewport, a_data_mode_chosen_while_the_exposure_adapts_comes_to_rest) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-mode-rests");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.view_look = {};  // a window starts at a brightness that is not metered
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto rest = [&] {
        const jage::test::HangDeadline deadline(60.0);
        int n = 0;
        do JAGE_CHECK(loop_frame(s, view, error)); while ((++n < 8 || view.stale()) && deadline.open());
        return deadline.open() ? n : -1;
    };
    JAGE_CHECK(rest() > 0);
    const auto apart = [&] { return static_cast<double>(std::fabs(view.renderer()->stats().exposure_ev100 - view.renderer()->stats().exposure_target_ev100)); };
    for (int i = 0; i < 40 && apart() < 0.1; ++i) {
        if (i < 4) JAGE_CHECK(s.run("view.fly", obj({{"up", j::Value(-0.25)}, {"forward", j::Value(1.275)}})).ok);
        JAGE_CHECK(loop_frame(s, view, error));
    }
    const double chosen = apart();
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("normals")}})).ok);
    const int frames = rest();
    std::printf("    chosen %.3f EV from the target, at rest after %d frames, %.3f EV from it\n", chosen, frames, apart());
    JAGE_CHECK(chosen >= 0.1 && frames > 0);
    // back in the lit picture the exposure goes the rest of its way
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("shaded")}})).ok);
    JAGE_CHECK(rest() > 0 && apart() == 0);
}

// Bug: a mode's first frames in a window showed the empty sky where the scene stands, until the surface that stands for its programs was made.
JAGE_TEST(viewport, a_mode_in_a_window_keeps_the_picture_before_it_until_its_surfaces_stand) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-mode-window");
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    // close to the red box's face, which fills the view
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(-1.5)}, {"y", j::Value(0.5)}, {"z", j::Value(0.9)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    using Pixel = std::array<int, 3>;
    const auto near = [](const Pixel& a, const Pixel& b) { return std::abs(a[0] - b[0]) < 12 && std::abs(a[1] - b[1]) < 12 && std::abs(a[2] - b[2]) < 12; };
    const jage::test::HangDeadline deadline(300.0);
    int kept = 0, silent = 0;
    // the middle pixel of each frame until the view rests; the frames that show `before` count
    const auto frames = [&](const Pixel* before) {
        std::vector<Pixel> drawn;
        std::vector<std::uint8_t> px;
        while ((drawn.size() < 8 || view.stale()) && deadline.open()) {
            JAGE_CHECK(loop_frame(s, view, error));
            // the renderer's start has the first frames, which show nothing yet
            if (!view.read_display(px, error, false)) { JAGE_CHECK(drawn.empty() && before == nullptr); p::sleep_ns(1'000'000); continue; }
            const std::uint8_t* c = &px[(std::size_t{kH / 2} * kW + kW / 2) * 4];
            drawn.push_back({c[0], c[1], c[2]});
            if (before == nullptr || !near(drawn.back(), *before)) continue;
            ++kept;
            silent += view.mode_waiting() == 0 || !view.shader_wait().waiting() ? 1 : 0;
        }
        JAGE_CHECK(deadline.open() && !drawn.empty());
        return drawn.empty() ? std::vector<Pixel>{Pixel{}} : drawn;
    };
    const Pixel lit = frames(nullptr).back();
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("normals")}})).ok);
    const std::vector<Pixel> drawn = frames(&lit);
    const Pixel normal = drawn.back();  // the stand-in shows the face's normal as the mode does
    const auto holes = std::ranges::count_if(drawn, [&](const Pixel& c) { return !near(c, lit) && !near(c, normal); });
    std::printf("    %zu frames, %d of the picture before, %td without the face; lit %d %d %d, normal %d %d %d, first %d %d %d\n", drawn.size(), kept, holes, lit[0], lit[1], lit[2], normal[0], normal[1], normal[2],
                drawn[0][0], drawn[0][1], drawn[0][2]);
    JAGE_CHECK(holes == 0 && kept > 0 && silent == 0 && !near(lit, normal) && normal[2] > 200);
}

// Neutral light: without the sky and the effects the lit draw modes show one picture whatever the scene is lit by, the scene and the data modes stay as they are.
JAGE_TEST(viewport, neutral_light_draws_the_same_picture_whatever_lights_the_scene) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-neutral");
    exposure_cameras(f, kMeteringShot, false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    ed::set_scene_gizmo_icons_visible(s, false);  // the scene alone, badges have their own reference
    view.set_size(kW, kH);
    JAGE_CHECK(s.run("view.effects", obj({{"on", j::Value(false)}})).ok && s.run("view.brightness", obj({{"mode", j::Value("fixed")}})).ok);
    const auto shot = [&](const char* light, const char* mode) {
        JAGE_CHECK(s.run("view.light", obj({{"light", j::Value(light)}})).ok && s.run("view.draw_mode", obj({{"mode", j::Value(mode)}})).ok);
        (void)drawn_ev100(view, error);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(view.read_display(px, error) && !px.empty());
        return px;
    };
    constexpr const char* kLit[] = {"shaded", "shaded-wireframe", "lighting"};
    std::vector<std::vector<std::uint8_t>> game, neutral;
    for (const char* mode : kLit) { game.push_back(shot("game", mode)); neutral.push_back(shot("neutral", mode)); }
    JAGE_CHECK(shot("game", "normals") == shot("neutral", "normals") && !s.run("view.light").value.find("lit")->as_bool());
    JAGE_CHECK(!s.has_unsaved_changes() && !s.run("view.light", obj({{"light", j::Value("noon")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.light.str())}, {"type", j::Value("Light")}, {"value", json(R"({"kind": "Directional", "color": [1.0, 0.3, 0.1, 1.0], "intensity": 9000.0})")}})).ok);
    for (std::size_t i = 0; i < std::size(kLit); ++i) JAGE_CHECK(shot("neutral", kLit[i]) == neutral[i] && neutral[i] != game[i] && shot("game", kLit[i]) != game[i]);
    // no channel at its end: a white wall and a black one both keep their shape
    std::size_t burnt = 0;
    for (std::size_t i = 0; i + 3 < neutral[0].size(); i += 4) burnt += neutral[0][i] == 255 || neutral[0][i + 1] == 255 || neutral[0][i + 2] == 255 ? 1 : 0;
    std::printf("    %zu burnt pixels of %zu\n", burnt, neutral[0].size() / 4);
    JAGE_CHECK(burnt < neutral[0].size() / 400);
    // kept per project and user
    JAGE_CHECK(s.run("view.light", obj({{"light", j::Value("neutral")}})).ok && s.save_preferences(error));
    ed::Session t;
    t.autosave_enabled = false;
    JAGE_CHECK(t.open_project(f.dir, error) && t.view_neutral && t.run("view.light").value.find("light")->as_string() == "neutral");
    JAGE_CHECK(t.view_look.on == ed::ViewEffectSet{} && t.view_look.chosen == ed::kAllViewEffects && ed::view_brightness_fixed(t));
}

// Acceptance: the neutral light turns around the up axis and to a height, its fill with it; at its default it is the light it was, and it is kept per project and user.
JAGE_TEST(viewport, the_neutral_light_turns_with_its_fill_and_stands_as_before_at_its_default) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-neutral-turn");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    view_from_the_scene_camera(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(s.run("view.effects", obj({{"on", j::Value(false)}})).ok && s.run("view.brightness", obj({{"mode", j::Value("fixed")}})).ok);
    struct Shown { std::vector<std::uint8_t> px; jage::schema::Vec3 key, fill; };
    const auto shot = [&](j::Value args) {
        const ed::CommandResult set = s.run("view.light", std::move(args));
        JAGE_CHECK(set.ok);
        (void)drawn_ev100(view, error);
        Shown out;
        JAGE_CHECK(view.read_display(out.px, error) && !out.px.empty());
        const auto& lights = view.renderer()->lights();
        JAGE_CHECK(lights.size() == 2);
        if (lights.size() == 2) { out.key = lights[0].direction; out.fill = lights[1].direction; }
        return out;
    };
    // the scene's own light has nothing to turn
    const ed::CommandResult refused = s.run("view.light", obj({{"turn", j::Value(30.0)}}));
    JAGE_CHECK(!refused.ok && !refused.error.empty() && !refused.error.contains('\n') && !s.view_neutral && s.view_neutral_light == ed::NeutralLight{});
    const Shown first = shot(obj({{"light", j::Value("neutral")}}));
    JAGE_CHECK(first.key.x == 0.399f && first.key.y == -0.766f && first.key.z == -0.503f && first.fill.x == -0.588f && first.fill.y == -0.342f && first.fill.z == 0.733f);
    // a quarter turn, counter-clockwise from above
    const Shown turned = shot(obj({{"turn", j::Value(90.0)}}));
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
    JAGE_CHECK(turned.px != first.px && near(turned.key.x, -0.503f) && near(turned.key.y, -0.766f) && near(turned.key.z, -0.399f) && near(turned.fill.x, 0.733f) && near(turned.fill.z, 0.588f));
    // straight above the scene, the fill at the same angle to it as before
    const Shown above = shot(obj({{"turn", j::Value(0.0)}, {"height", j::Value(90.0)}}));
    const auto between = [](const Shown& v) { return v.key.x * v.fill.x + v.key.y * v.fill.y + v.key.z * v.fill.z; };
    JAGE_CHECK(above.px != first.px && std::hypot(above.key.x, above.key.z) < 2e-3f && above.key.y < -0.99f && near(between(above), between(first)));
    JAGE_CHECK(shot(obj({{"turn", j::Value(-360.0)}, {"height", j::Value(50.0)}})).px == first.px);
    JAGE_CHECK(!s.run("view.light", obj({{"height", j::Value(91.0)}})).ok && !s.run("view.light", obj({{"turn", j::Value("east")}})).ok && s.view_neutral_light == ed::NeutralLight{});
    JAGE_CHECK(s.run("view.light", obj({{"turn", j::Value(-30.0)}, {"height", j::Value(20.0)}})).ok && !s.has_unsaved_changes() && s.save_preferences(error));
    ed::Session t;
    t.autosave_enabled = false;
    JAGE_CHECK(t.open_project(f.dir, error));
    const j::Value kept = t.run("view.light").value;
    JAGE_CHECK(kept.find("light")->as_string() == "neutral" && kept.find("turn")->as_double() == 330 && kept.find("height")->as_double() == 20);
}

// Bug: a client's view.animate without arguments switched the clock of a person's editor on. A call that sets nothing only reads.
JAGE_TEST(viewport, a_switch_without_arguments_only_reads) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-switches");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.red.str())})}})).ok);
    const auto state = [&] {
        std::string out = std::string(s.view_animate ? "a" : "-") + (s.view_frame_time ? "f" : "-") + (s.view_neutral ? "n" : "-") + (ed::view_effects_on(s) ? "e" : "-") + (ed::view_brightness_fixed(s) ? "b" : "-") + (s.overlays ? "o" : "-") + (s.pivot_center ? "c" : "-") + (s.space_local ? "l" : "-") + (s.camera.orthographic ? "p" : "-") + (s.camera.mode_2d ? "2" : "-") + (s.view_game_pixels ? "g" : "-") + (s.inspector_lock() != nullptr ? "i" : "-");
        for (const bool on : s.helpers.on) out += on ? '1' : '0';
        return out + ":" + std::to_string(s.edit_marks.hidden.size()) + ":" + std::to_string(s.edit_marks.locked.size());
    };
    int switches = 0;
    for (const ed::EditorCommand& c : ed::editor_commands()) {
        if (std::ranges::none_of(c.params, [](const ed::CommandParam& q) { return q.name == "toggle"; })) continue;
        ++switches;
        const std::string was = state();
        const std::uint64_t steps = s.active()->undo->sequence();
        JAGE_CHECK(s.run(c.name).ok && state() == was && s.active()->undo->sequence() == steps);
        // a person's choice of the same command turns it over
        const j::Value person = ed::person_params(c.name, j::Value(j::Object{}));
        JAGE_CHECK(person.find("toggle") != nullptr);
        if (c.name == "nav.view") continue;  // its state is the navigation view's own
        if (c.name == "view.game_pixels") {
            // Without a Camera2D in the scene, turning Game Pixels on fails cleanly without changing state.
            const ed::CommandResult r = s.run(c.name, person);
            JAGE_CHECK(!r.ok && r.error.find("2D camera") != std::string::npos && state() == was);
            continue;
        }
        JAGE_CHECK(s.run(c.name, person).ok && state() != was);
        if (state() == was) std::printf("    %s turned nothing over\n", std::string(c.name).c_str());
        JAGE_CHECK(s.run(c.name, person).ok && state() == was);
    }
    JAGE_CHECK(switches == 17);
    JAGE_CHECK(ed::person_params("view.animate", obj({{"on", j::Value(false)}})).find("toggle") == nullptr && ed::person_params("view.scale", j::Value(j::Object{})).find("toggle") == nullptr);
}

// The CLI twin: `jage edit view.exposure` answers the same JSON as the command in a session.
JAGE_TEST(viewport, cli_twin_sets_and_reads_the_exposure) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const Fixture f = make_project("editor-viewport-exposure-cli");
    exposure_cameras(f, R"({"$v": 2, "fov": 60.0, "main": true, "ev100": 5})", false);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    j::Value args = size_args();
    args.as_object().emplace_back("mode", j::Value("fixed"));
    args.as_object().emplace_back("ev100", j::Value(8.0));
    const ed::CommandResult mine = s.run("view.exposure", args);
    JAGE_CHECK(mine.ok);
    const std::string_view cli[] = {"edit", "view.exposure", "--project", f.dir, "--scene", "main", "width=320", "height=180", "mode=fixed", "ev100=8"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli, res));
    j::Value theirs;
    j::ParseError perr;
    JAGE_CHECK(j::parse(res.stdout_text, theirs, perr));
    if (theirs.type() == j::Type::Object && theirs.find("result") != nullptr) theirs = *theirs.find("result");
    if (!mine.ok || theirs.type() != j::Type::Object) { std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return; }
    JAGE_CHECK(j::write(theirs) == j::write(mine.value));
    if (j::write(theirs) != j::write(mine.value)) std::printf("    session %s\n    cli     %s\n", j::write(mine.value).c_str(), j::write(theirs).c_str());
    (void)p::remove_directory(f.dir);
}

// A re-import under other settings reaches the open scene view: the next frame is the frame of a freshly opened scene.
JAGE_TEST(viewport, a_changed_import_setting_shows_in_the_open_scene_view_as_in_a_reopened_scene) {
    if (!jage::test::require_native_backend("editor viewport rendering")) return;
    const jage::test::TempDir dir_owner("editor-viewport-reimport", false);
    const std::string& dir = dir_owner.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "Reimport", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/" + f, bytes) && p::write_file(p::join(dir, std::string("assets/models/") + f), bytes));
    }
    // the crate's metallic-roughness map is an image file of its own: a checker of smooth metal and rough plastic
    a::Image checker;
    checker.width = checker.height = 64;
    checker.pixels.resize(64 * 64 * 4, 255);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const bool metal = ((x / 8) + (y / 8)) % 2 == 0;
            checker.pixels[(y * 64 + x) * 4 + 1] = metal ? 0 : 255;
            checker.pixels[(y * 64 + x) * 4 + 2] = metal ? 255 : 0;
        }
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/crate_mr.png"), a::encode_png(checker)));
    std::string gltf;
    JAGE_CHECK(p::read_text(p::join(dir, "assets/models/scene.gltf"), gltf));
    for (const auto& [from, to] : {std::pair<std::string_view, std::string_view>{"\"metallicFactor\":0.10000000149011612", "\"metallicRoughnessTexture\":{\"index\":1},\n\t\t\t\t\"metallicFactor\":1"},
                                   {"\t\t{\n\t\t\t\"sampler\":0,\n\t\t\t\"source\":0\n\t\t}\n", "\t\t{\n\t\t\t\"sampler\":0,\n\t\t\t\"source\":0\n\t\t},\n\t\t{\"sampler\":0, \"source\":1}\n"},
                                   {"\"uri\":\"crate_albedo.png\"\n\t\t}\n", "\"uri\":\"crate_albedo.png\"\n\t\t},\n\t\t{\"mimeType\":\"image/png\", \"name\":\"crate_mr\", \"uri\":\"crate_mr.png\"}\n"}}) {
        const std::size_t at = gltf.find(from);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) gltf.replace(at, from.size(), to);
    }
    JAGE_CHECK(p::write_text(p::join(dir, "assets/models/scene.gltf"), gltf));
    { a::Database db(dir); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    sc::LocalId model_root;
    const j::Value camera = obj({{"x", j::Value(3.0)}, {"y", j::Value(4.0)}, {"z", j::Value(9.0)}, {"yaw", j::Value(0.3)}, {"pitch", j::Value(-0.4)}, {"fov", j::Value(50.0)}});
    {
        ed::Session setup;
        JAGE_CHECK(setup.open_project(dir, error) && setup.open_scene("main", error) != nullptr);
        const ed::CommandResult placed = setup.run("model.place", obj({{"path", j::Value("models/scene.gltf")}}));
        JAGE_CHECK(placed.ok);
        if (placed.ok) model_root = sc::LocalId::parse(placed.value.find("created")->as_string());
        const ed::CommandResult sun = setup.run("entity.create", obj({{"name", j::Value("Sun")}}));
        const std::string sun_id = sun.value.find("created")->as_string();
        JAGE_CHECK(setup.run("component.add", obj({{"id", j::Value(sun_id)}, {"type", j::Value("Light")}, {"value", json(R"({"$v": 1, "kind": "Directional", "intensity": 1.2})")}})).ok);
        JAGE_CHECK(setup.run("component.add", obj({{"id", j::Value(sun_id)}, {"type", j::Value("Transform")}, {"value", json(R"({"position": [-2.0, 3.0, 1.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})")}})).ok);
        JAGE_CHECK(setup.run("scene.save").ok);
    }
    const auto open = [&](ed::Session& s) {
        JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok && s.run("view.camera", camera).ok);
        // the imports are what is compared here, not a reflection history that still settles
        JAGE_CHECK(s.run("viewport.reflections", obj({{"tier", j::Value("off")}})).ok);
        ed::scene_view(s).set_size(kW, kH);
    };
    const auto frame = [&](ed::Session& s, std::vector<std::uint8_t>& out) {
        ed::SceneView& view = ed::scene_view(s);
        for (int i = 0; i < 60 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(out, error));
    };
    const auto differing = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < std::min(x.size(), y.size()); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 12 ? 1 : 0;
        return n;
    };
    ed::Session s;
    open(s);
    std::vector<std::uint8_t> before, after, fresh;
    frame(s, before);
    // a model no entity draws comes in: the open view keeps its renderer and its frame
    {
        const jage::renderer::Renderer* kept = ed::scene_view(s).renderer();
        std::vector<std::uint8_t> glb, same;
        JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/scene.glb", glb) && p::write_file(p::join(dir, "assets/models/unplaced.glb"), glb));
        for (const jage::test::HangDeadline deadline(60); deadline.open() && (s.assets()->find_path("models/unplaced.glb") == nullptr || !s.assets()->find_path("models/unplaced.glb")->imported);) { s.poll_assets(); p::sleep_ns(10'000'000); }
        JAGE_CHECK(s.assets()->find_path("models/unplaced.glb") != nullptr);
        frame(s, same);
        std::printf("    an unplaced model imported: the renderer %s, %zu pixels differ\n", ed::scene_view(s).renderer() == kept ? "kept" : "replaced", differing(before, same));
        JAGE_CHECK(ed::scene_view(s).renderer() == kept && differing(before, same) == 0);
    }
    // an empty path rewrites the model's source through the watcher; play compares with a reopened scene in play
    struct Change { const char* path; const char* field; j::Value value; bool play; };
    const Change changes[] = {{"models/crate_mr.png", "max_size", j::Value(static_cast<std::int64_t>(2)), false}, {"models/crate_albedo.png", "max_size", j::Value(static_cast<std::int64_t>(2)), false},
                              {"models/scene.gltf", "scale_factor", j::Value(1.5), false}, {"", "", j::Value(), false}, {"models/scene.gltf", "scale_factor", j::Value(1.0), true}};
    for (const Change& c : changes) {
        if (c.play) { JAGE_CHECK(s.run("play.start").ok); frame(s, before); }
        if (*c.path != 0) {
            JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value(c.path)}, {"field", j::Value(c.field)}, {"value", c.value}})).ok);
        } else {
            // the metallic factor shows under any light, the roughness alone may not
            for (const auto& [from, to] : {std::pair<std::string_view, std::string_view>{"\"roughnessFactor\":0.6000000238418579", "\"roughnessFactor\":0.05"},
                                           {"\"metallicFactor\":1", "\"metallicFactor\":0"}}) {
                const std::size_t at = gltf.find(from);
                JAGE_CHECK(at != std::string::npos);
                if (at != std::string::npos) gltf.replace(at, from.size(), to);
            }
            JAGE_CHECK(p::write_text(p::join(dir, "assets/models/scene.gltf"), gltf));
            // while the import runs the open view keeps drawing the model it has
            const auto ended = [&] { const auto r = s.assets()->find_path("models/scene.gltf"); return r != nullptr && r->imported && !r->in_flight && r->content_hash == jage::core::sha256(gltf); };
            const auto flying = [&] { return s.assets()->in_flight() > 0; };
            for (const jage::test::HangDeadline deadline(10); deadline.open() && !flying() && !ended();) { s.poll_assets(); if (!flying() && !ended()) p::sleep_ns(20'000'000); }
            JAGE_CHECK(flying() || ended());
            if (flying()) {
                std::vector<std::uint8_t> during;
                frame(s, during);
                const std::size_t kept = differing(before, during);
                std::printf("    source rewritten, import in flight: %zu pixels differ from the frame before\n", kept);
                JAGE_CHECK(kept == 0);
            } else {
                std::printf("    source rewritten, its import began and ended inside one poll: no frame in between to compare\n");
            }
            for (const jage::test::HangDeadline deadline(60); deadline.open() && s.assets()->in_flight() > 0;) { p::sleep_ns(10'000'000); s.poll_assets(); }
            s.poll_assets();
        }
        frame(s, after);
        ed::Session reopened;
        open(reopened);
        if (reopened.assets() != nullptr) reopened.assets()->scan();
        if (c.play) JAGE_CHECK(reopened.run("play.start").ok);
        frame(reopened, fresh);
        if (c.play) { JAGE_CHECK(s.run("play.stop").ok); JAGE_CHECK(reopened.run("play.stop").ok); }
        const std::size_t changed = differing(before, after), off = differing(after, fresh);
        std::printf("    %s %s%s: %zu pixels changed in the open view, %zu differ from a reopened scene\n", *c.path != 0 ? c.path : "models/scene.gltf", *c.path != 0 ? c.field : "source", c.play ? " in play" : "", changed, off);
        JAGE_CHECK(changed > 50 && off == 0);
        before = after;
    }
    // a running clip preview poses the re-imported rig, as a preview started in a reopened scene does
    const auto preview = [&](ed::Session& v) {
        v.select({model_root}, model_root);
        JAGE_CHECK(v.run("preview.clip", obj({{"clip", j::Value("Wave")}, {"time", j::Value(0.5)}})).ok);
    };
    preview(s);
    frame(s, before);
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("models/scene.gltf")}, {"field", j::Value("scale_factor")}, {"value", j::Value(1.5)}})).ok);
    frame(s, after);
    {
        ed::Session reopened;
        open(reopened);
        if (reopened.assets() != nullptr) reopened.assets()->scan();
        preview(reopened);
        frame(reopened, fresh);
        const std::size_t changed = differing(before, after), off = differing(after, fresh);
        std::printf("    models/scene.gltf scale_factor under a clip preview: %zu pixels changed in the open view, %zu differ from a reopened scene\n", changed, off);
        JAGE_CHECK(changed > 50 && off == 0);
    }
}

namespace {
// A combine of one box, `size` metres a side, its centre at x, y, z; the selection stays empty.
sc::LocalId greybox(ed::Session& s, double x, double y, double z, double size) {
    const ed::CommandResult made = s.run("csg.combine.create", obj({{"position", j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)})}}));
    JAGE_CHECK(made.ok);
    const sc::LocalId id = s.primary();
    JAGE_CHECK(s.run("csg.brush.create", obj({{"parent", j::Value(id.str())}, {"shape", j::Value("Box")}, {"size", j::Value(j::Array{j::Value(size), j::Value(size), j::Value(size)})}})).ok);
    s.select({}, {});
    return id;
}
sc::LocalId brush_of(const ed::Session& s, sc::LocalId combine) { return const_cast<ed::Session&>(s).active()->doc->find(combine)->children.front(); }
void show(ed::Session& s, sc::LocalId id, bool on) { JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Enabled")}, {"value", obj({{"value", j::Value(on)}})}})).ok); }
// One frame as the editor's loop draws it: nothing waits for the greybox.
void loop_frame(ed::SceneView& v) {
    std::string error;
    v.device()->begin_frame();
    JAGE_CHECK(v.render_in_frame(error));
    v.device()->end_frame();
    v.device()->wait_idle();
}
float hill(std::int64_t sx, std::int64_t sz, const void*) { return sx >= 34 && sx <= 42 && sz >= 26 && sz <= 30 ? 3.0f : 0.0f; }
}  // namespace

JAGE_TEST(viewport, a_click_selects_the_water_ocean_or_ground_patch_unless_a_mesh_stands_in_front) {
    if (!jage::test::require_native_backend("picking surfaces in the Scene view")) return;
    const Fixture f = make_project("editor-pick-surfaces");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    const std::string scene = p::join(f.dir, "scenes/main");
    JAGE_CHECK(doc.load(scene, issues));
    const auto surface = [&](const char* type, const char* position, j::Value data) {
        auto& e = doc.create(type, {});
        e.components["Transform"] = obj({{"position", json(position)}});
        e.components[type] = std::move(data);
        return e.id;
    };
    const auto lake = surface("Water", "[0,-0.7,0]", json(R"({"size":[4,2,4]})"));
    const auto ocean = surface("Ocean", "[0,-1,0]", json("{}"));
    const auto patch = surface("GroundPatch", "[3,0,0]", obj({{"width", j::Value(1.5)}, {"material", *doc.find(f.red)->components.at("MeshRenderer").find("material")}}));
    JAGE_CHECK(doc.save(scene, issues));

    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    ed::EditorApp app(s, true);
    if (!app.init(error) || !app.open_project(f.dir, error) || (!s.active() && !s.open_scene("main", error))) { JAGE_CHECK(false); return; }
    frame_boxes(s);
    s.camera.y = 4;
    s.camera.pitch = -0.55f;
    auto& view = ed::scene_view(s);
    view.set_size(kW, kH);
    for (const jage::test::HangDeadline limit; view.stale() && limit.open();) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(view.renderer() && view.renderer()->water_frame().front_depth != 0);
    if (!view.renderer()) return;
    const auto click = [&](float x, float y, float z) {
        double px = 0, py = 0;
        pixel_of(s, x, y, z, px, py);
        JAGE_CHECK(pick(s, px, py, "replace").ok);
        return s.primary();
    };
    JAGE_CHECK(click(-3, -1, -1) == ocean);
    JAGE_CHECK(click(0, 0.6f, 0.5f) == f.green);
    JAGE_CHECK(click(0, 0.1f, 0.5f) == lake);
    sc::WorldTerrain t;
    t.set = true; t.samples = 65; t.quantum = 1.0 / 1024.0; t.layers = {"a"};
    sc::WorldGrid g;
    g.origin_x = g.origin_z = -32; g.cell = 64;
    jage::terrain::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(t, g, &hill, nullptr, error));
    auto terrain = jage::terrain::TerrainRenderer::create(*view.renderer(), t, g, 1, jage::terrain::TerrainMaterial{}, error);
    jage::terrain::RenderTile tile;
    JAGE_CHECK(terrain && tiles.bake(0, 0, tile, error) && terrain->add(std::move(tile), error));
    view.redraw();
    JAGE_CHECK(click(3.2f, 0, 0) == patch);
    JAGE_CHECK(click(0.7f, 0.3f, 1.4f) == lake);
    if (const char* dir = std::getenv("JAGE_EDITOR_EVIDENCE")) {
        app.set_size(1280, 800);
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
        a::Image image;
        image.width = 1280; image.height = 800;
        JAGE_CHECK(app.screenshot(image.pixels, error) && p::write_file(p::join(dir, "pick.png"), a::encode_png(image)));
    }
}

// The greybox was painted over the finished frame: one behind a mesh or a terrain showed through it.
JAGE_TEST(viewport, a_greybox_behind_a_mesh_or_a_terrain_is_hidden_and_one_in_front_is_drawn) {
    if (!jage::test::require_native_backend("the greybox in the scene view")) return;
    const Fixture f = make_project("editor-viewport-greybox");
    {
        // no shadow of a hidden greybox reaches the ground in view
        std::string error;
        sc::Project project;
        JAGE_CHECK(project.open(f.dir, error));
        j::Value renderer = *project.settings().find("renderer");
        renderer.set("shadows", j::Value(false));
        project.settings().set("renderer", renderer);
        JAGE_CHECK(project.save(error));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    JAGE_CHECK(app->init(error) && app->open_project(f.dir, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    app->set_size(1280, 800);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    frame_boxes(s);
    s.overlays = false;  // the grid reads the id pass's depth, which holds no terrain
    const sc::LocalId behind_mesh = greybox(s, -1.8, 0.5, -1.5, 0.5), behind_hill = greybox(s, 6, 0.6, -8, 0.8), front = greybox(s, 0.4, 0.5, 2, 0.4);
    ed::SceneView& view = ed::scene_view(s);
    const auto picture = [&](std::vector<std::uint8_t>& out) {
        std::vector<std::uint8_t> rgba;
        for (int i = 0; i < 64 && (i < 2 || view.stale()); ++i) { if (i < 2 && view.renderer() != nullptr) view.redraw(); JAGE_CHECK(app->frame(0.016f)); }
        JAGE_CHECK(app->screenshot(rgba, error) && rgba.size() == std::size_t{1280} * 800 * 4);
        const jage::ui::Element* canvas = app->main_window().doc->root().find("viewport-canvas");
        JAGE_CHECK(canvas != nullptr);
        out.clear();
        if (canvas == nullptr || rgba.empty()) return;
        const jage::ui::Rect r = canvas->box().world;
        for (auto y = static_cast<std::size_t>(r.y) + 1; y + 1 < static_cast<std::size_t>(r.y + r.height); ++y)
            out.insert(out.end(), rgba.begin() + static_cast<std::ptrdiff_t>((y * 1280 + static_cast<std::size_t>(r.x) + 1) * 4), rgba.begin() + static_cast<std::ptrdiff_t>((y * 1280 + static_cast<std::size_t>(r.x + r.width) - 1) * 4));
    };
    const auto differing = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        std::size_t n = a.size() == b.size() ? 0 : a.size();
        for (std::size_t i = 0; n < a.size() && i + 3 < a.size(); i += 4) n += std::abs(a[i] - b[i]) > 3 || std::abs(a[i + 1] - b[i + 1]) > 3 || std::abs(a[i + 2] - b[i + 2]) > 3 ? 1u : 0u;
        return n;
    };
    std::vector<std::uint8_t> bare, all, no_hill, no_mesh, no_front;
    picture(bare);
    show(s, behind_hill, false);
    picture(no_hill);
    const std::size_t uncovered = differing(bare, no_hill);  // seen while nothing stands before it
    show(s, behind_hill, true);
    {
        jage::scene::WorldTerrain t;
        t.set = true; t.samples = 65; t.quantum = 1.0 / 1024.0; t.layers = {"a"};
        jage::scene::WorldGrid g;
        g.origin_x = g.origin_z = -32; g.cell = 64;
        jage::terrain::WorldTiles tiles;
        JAGE_CHECK(tiles.open_function(t, g, &hill, nullptr, error));
        auto terrain = jage::terrain::TerrainRenderer::create(*view.renderer(), t, g, 1, jage::terrain::TerrainMaterial{}, error);
        jage::terrain::RenderTile tile;
        const bool placed = terrain != nullptr && tiles.bake(0, 0, tile, error) && terrain->add(std::move(tile), error);
        JAGE_CHECK(placed);
        if (!placed) std::printf("    %s\n", error.c_str());
        picture(all);
        show(s, behind_hill, false);
        picture(no_hill);
        show(s, behind_hill, true);
        show(s, behind_mesh, false);
        picture(no_mesh);
        show(s, behind_mesh, true);
        show(s, front, false);
        picture(no_front);
        if (s.close_device_frame) s.close_device_frame();
        app->device()->wait_idle();
    }
    std::printf("    pixels that change with the greybox: %zu without the hill, %zu behind it, %zu behind the box, %zu in front\n", uncovered, differing(all, no_hill), differing(all, no_mesh), differing(all, no_front));
    JAGE_CHECK(uncovered > 100 && differing(all, no_hill) == 0 && differing(all, no_mesh) == 0 && differing(all, no_front) > 100);
    app.reset();
    s.shutdown();
}

// The id buffer holds the greybox: a click picks its combine, the outline and the framing take its mesh; a removed or hidden combine leaves none.
JAGE_TEST(viewport, a_greybox_picks_outlines_and_leaves_no_mesh_behind) {
    if (!jage::test::require_native_backend("the greybox in the scene view")) return;
    const Fixture f = make_project("editor-viewport-greybox-pick");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    const sc::LocalId combine = greybox(s, 0.4, 0.5, 2, 0.4);
    ed::SceneView& view = ed::scene_view(s);
    double x = 0, y = 0;
    pixel_of(s, 0.4f, 0.5f, 2.2f, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {combine}));
    JAGE_CHECK(view.render_now(error) && view.stats().selected_slots == 1);
    float lo[3], hi[3];
    JAGE_CHECK(view.selection_bounds(lo, hi) && std::fabs(hi[0] - lo[0] - 0.4f) < 0.01f);
    const auto gone = [&] {
        s.select({}, {});
        std::vector<sc::LocalId> hits;
        const bool missed = view.pick(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), 1, 1, hits, error) && std::find(hits.begin(), hits.end(), combine) == hits.end();
        return std::pair{missed, jage::csg::render_meshes(*ed::edit_mirror(s).world()).size()};
    };
    show(s, combine, false);
    JAGE_CHECK((gone() == std::pair<bool, std::size_t>{true, 0}));
    JAGE_CHECK(s.run("edit.undo").ok && pick(s, x, y, "replace").ok && selected(s, {combine}));
    const std::size_t meshes = view.renderer()->asset_counts().meshes;
    JAGE_CHECK(s.run("component.remove", obj({{"id", j::Value(combine.str())}, {"type", j::Value("CsgCombine")}})).ok);
    const auto left = gone();
    std::printf("    removed: missed %d, %zu render meshes, %zu GPU meshes of %zu\n", left.first ? 1 : 0, left.second, view.renderer()->asset_counts().meshes, meshes);
    JAGE_CHECK((left == std::pair<bool, std::size_t>{true, 0}) && view.renderer()->asset_counts().meshes < meshes);
}

JAGE_TEST(viewport, editing_a_diffusion_profile_updates_the_skin_already_in_view) {
    if (!jage::test::require_native_backend("skin in the scene view")) return;
    const Fixture f = make_project("editor-viewport-skin");
    const std::string path = "wax.diffusion.json";
    JAGE_CHECK(p::write_text(p::join(f.dir, "assets/" + path), jage::renderer::DiffusionProfile{}.to_canonical_json()));
    JAGE_CHECK(p::write_text(p::join(f.dir, "assets/wax.material.json"),
        R"({"format":"jage-material","version":3,"name":"Wax","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"skin":true,"diffusion_profile":"wax.diffusion.json"},"textures":{}})"));
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    JAGE_CHECK(s.run("asset.scan").ok);
    JAGE_CHECK(s.run("material.assign", obj({{"id", j::Value(f.green.str())}, {"path", j::Value("wax.material.json")}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    JAGE_CHECK(view.render_now(error));
    auto* renderer = view.renderer();
    const auto mat = s.assets()->find_path("wax.material.json");
    JAGE_CHECK(renderer && mat);
    if (!renderer || !mat) return;
    const auto drawn = [&](float distance) {
        const auto* record = renderer->materials().record(renderer->bound_material(mat->id.value));
        jage::renderer::DiffusionProfile expected;
        expected.scatter_distance = distance;
        return record && (record->features & jage::renderer::GpuMaterial::kFeatureSkin) != 0u &&
               jage::renderer::read_skin_overlay(*record).d[0] == expected.effective_d()[0];
    };
    JAGE_CHECK(drawn(jage::renderer::DiffusionProfile{}.scatter_distance));
    JAGE_CHECK(s.run("diffusion.set", obj({{"path", j::Value(path)}, {"field", j::Value("scatter_distance")}, {"value", j::Value(0.02)}})).ok);
    JAGE_CHECK(view.render_now(error) && view.renderer() == renderer && drawn(0.02f));
}

// Materials tried out on one box: each leaves the view's renderer once no entity names it, at once or after the keep time; an undo binds its material again.
JAGE_TEST(viewport, a_material_no_entity_names_any_more_leaves_the_scene_view) {
    if (!jage::test::require_native_backend("the scene view's asset release")) return;
    const Fixture f = make_project("editor-viewport-release");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    constexpr int kRounds = 12;
    for (int i = 0; i < kRounds + 3; ++i) JAGE_CHECK(s.run("material.new", obj({{"name", j::Value("Try" + std::to_string(i))}})).ok);
    JAGE_CHECK(s.run("asset.scan").ok);
    ed::SceneView& view = ed::scene_view(s);
    const auto assign = [&](int i) {
        const ed::CommandResult r = s.run("material.assign", obj({{"id", j::Value(f.green.str())}, {"path", j::Value("materials/Try" + std::to_string(i) + ".material.json")}}));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r.ok && view.render_now(error);
    };
    JAGE_CHECK(assign(0));
    if (view.renderer() == nullptr) { JAGE_CHECK(false); return; }
    const auto counts = [&] { return view.renderer()->asset_counts(); };
    const jage::renderer::Renderer::AssetCounts a = counts();
    for (int i = 1; i < kRounds; ++i) JAGE_CHECK(assign(i));
    const jage::renderer::Renderer::AssetCounts b = counts();
    JAGE_CHECK(s.run("edit.undo").ok && view.render_now(error) && view.assets_loading() == 0);
    const jage::renderer::Renderer::AssetCounts c = counts();
    std::printf("    materials %zu -> %zu -> %zu after an undo, freed %llu -> %llu -> %llu, releases %llu\n", a.materials, b.materials, c.materials, static_cast<unsigned long long>(a.freed_materials),
                static_cast<unsigned long long>(b.freed_materials), static_cast<unsigned long long>(c.freed_materials), static_cast<unsigned long long>(view.stats().asset_releases));
    JAGE_CHECK(b.materials == a.materials && b.freed_materials == a.freed_materials + kRounds - 1 && view.stats().asset_releases >= kRounds - 1);
    JAGE_CHECK(c.materials == b.materials && c.freed_materials == b.freed_materials + 1);
    // within the keep time nothing goes; after it all of it does
    view.set_asset_keep_ns(3'600'000'000'000);
    JAGE_CHECK(view.render_now(error));
    for (int i = kRounds; i < kRounds + 3; ++i) JAGE_CHECK(assign(i));
    const jage::renderer::Renderer::AssetCounts kept = counts();
    view.set_asset_keep_ns(0);
    JAGE_CHECK(view.render_now(error));
    const jage::renderer::Renderer::AssetCounts gone = counts();
    std::printf("    kept %zu, then %zu\n", kept.materials, gone.materials);
    JAGE_CHECK(kept.materials == c.materials + 3 && gone.materials == c.materials);
    // a material only a draw call names stays while it is drawn, and goes two frames after the last draw
    std::uint64_t box = 0, drawn = 0;
    {
        const auto lock = s.asset_lock();
        for (const a::AssetRecord& r : s.assets()->records()) {
            if (r.path == "materials/Try0.material.json") drawn = r.id.value;
            for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Box") box = sub.id.value;
        }
    }
    JAGE_CHECK(box != 0 && drawn != 0 && assign(0));
    const std::uint64_t freed_before = counts().freed_materials;
    jage::renderer::DrawParams call;
    call.mesh = box;
    call.material = drawn;
    view.renderer()->draw_mesh(call, jage::renderer::Mat4{});
    JAGE_CHECK(assign(1));
    const std::uint64_t freed_drawn = counts().freed_materials;
    for (int i = 0; i < 3; ++i) { view.set_asset_keep_ns(0); JAGE_CHECK(view.render_now(error)); }
    std::printf("    drawn by a call: freed %llu -> %llu, then %llu\n", static_cast<unsigned long long>(freed_before), static_cast<unsigned long long>(freed_drawn), static_cast<unsigned long long>(counts().freed_materials));
    JAGE_CHECK(freed_drawn == freed_before && counts().freed_materials == freed_before + 1);
    const jage::renderer::Renderer::AssetCounts gone_again = counts();
    // a second scene shown while the first stays open frees nothing the first names
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("Other")}})).ok && view.render_now(error));
    const jage::renderer::Renderer::AssetCounts other = counts();
    std::printf("    with another scene shown: materials %zu, freed %llu -> %llu\n", other.materials, static_cast<unsigned long long>(gone_again.freed_materials), static_cast<unsigned long long>(other.freed_materials));
    JAGE_CHECK(other.freed_materials == gone_again.freed_materials && other.freed_meshes == gone_again.freed_meshes && other.materials >= gone_again.materials);
}

// A changed greybox is rebuilt beside the frames: the earlier result stays, also through an edit that rebuilds the mirror's world.
JAGE_TEST(viewport, the_earlier_greybox_stays_until_the_changed_one_is_ready) {
    if (!jage::test::require_native_backend("the greybox in the scene view")) return;
    const Fixture f = make_project("editor-viewport-greybox-drag");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    const sc::LocalId combine = greybox(s, 0.4, 0.5, 2, 0.4), brush = brush_of(s, combine);
    // spheres enough that a rebuild takes longer than starting it
    for (int i = 0; i < 12; ++i)
        JAGE_CHECK(s.run("csg.brush.create", obj({{"parent", j::Value(combine.str())}, {"shape", j::Value("Sphere")}, {"operation", j::Value("Subtract")}, {"segments", j::Value(64.0)}, {"size", json("[0.15, 0.15, 0.15]")}, {"position", j::Value(j::Array{j::Value(-0.2 + 0.035 * i), j::Value(0.2), j::Value(0.0)})}})).ok);
    s.select({}, {});
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    for (int i = 0; i < 32 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    const auto drawn = [&]() -> std::uint64_t {
        jage::ecs::World& w = *ed::edit_mirror(s).world();
        const jage::ecs::Entity e = ed::edit_mirror(s).entity(combine);
        std::uint64_t hash = 0;
        return jage::csg::combine_result(w, e, &hash) != nullptr && !jage::csg::render_children(w, e).empty() ? hash : 0;
    };
    const std::uint64_t first = drawn();
    JAGE_CHECK(first != 0 && !view.stale());
    const auto edit = [&](double size, bool structural) {
        const std::uint64_t before = drawn();
        if (structural) { JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Other")}})).ok); s.select({}, {}); }
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(brush.str())}, {"type", j::Value("CsgBrush")}, {"field", j::Value("size")}, {"value", j::Value(j::Array{j::Value(size), j::Value(size), j::Value(size)})}})).ok);
        loop_frame(view);
        JAGE_CHECK(drawn() == before && view.stale());
        for (int i = 0; i < 4000 && view.stale(); ++i) loop_frame(view);
        JAGE_CHECK(!view.stale() && drawn() != before && drawn() != 0);
    };
    edit(0.5, false);
    edit(0.6, true);
}

// Collider wires, brush wires and markers stood over the finished frame: the part behind a mesh draws faint, a hidden marker not at all.
JAGE_TEST(viewport, overlays_behind_a_mesh_draw_faint_and_a_hidden_marker_neither_shows_nor_picks) {
    if (!jage::test::require_native_backend("the overlays in the scene view")) return;
    const Fixture f = make_project("editor-viewport-overlays");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    s.overlays = false;
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    // a red line and a dot across the green box's middle, before its face and behind it: a bundle of hidden lines is as faint as one
    double gx = 0, gy = 0;
    pixel_of(s, 0, 0.5f, 0.5f, gx, gy);
    const auto x = static_cast<float>(gx) + 0.5f, y = static_cast<float>(gy) + 0.5f;
    const auto frame = [&](std::vector<ed::OverlayMark> marks) {
        std::vector<std::uint8_t> rgba;
        view.set_overlay(std::move(marks), kW, kH);
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(rgba, error) && rgba.size() == std::size_t{kW} * kH * 4);
        return rgba;
    };
    const auto at = [&](const std::vector<std::uint8_t>& rgba, float px, float py) { return rgba.data() + (static_cast<std::size_t>(py) * kW + static_cast<std::size_t>(px)) * 4; };
    const auto line = [&](float depth) { return ed::OverlayMark{x - 6, y, depth, 1, x + 6, y, depth, 0.15f, {1, 0, 0, 1}}; };
    const auto dot = [&](float depth) { return ed::OverlayMark{x, y, depth, 4, x, y, depth, 0, {1, 0, 0, 1}}; };
    const std::vector<std::uint8_t> bare = frame({});
    const std::vector<std::uint8_t> near_line = frame({line(1)}), far_line = frame(std::vector<ed::OverlayMark>(12, line(100))), near_dot = frame({dot(1)}), far_dot = frame({dot(100)});
    const auto expect = [&](const std::uint8_t* px, float opacity) {
        const std::uint8_t* under = at(bare, x, y);
        const float want[3] = {static_cast<float>(under[0]) * (1 - opacity) + 255 * opacity, static_cast<float>(under[1]) * (1 - opacity), static_cast<float>(under[2]) * (1 - opacity)};
        bool ok = true;
        for (int c = 0; c < 3; ++c) ok = ok && std::fabs(static_cast<float>(px[c]) - want[c]) <= 3;
        if (!ok) std::printf("    %u %u %u over %u %u %u at opacity %.2f\n", px[0], px[1], px[2], under[0], under[1], under[2], static_cast<double>(opacity));
        return ok;
    };
    JAGE_CHECK(expect(at(near_line, x, y), 1) && expect(at(far_line, x, y), 0.15f) && expect(at(near_dot, x, y), 1) && expect(at(far_dot, x, y), 0));
    // the marker of an empty behind the box is hidden from a click, selected it answers
    s.overlays = true;
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.empty.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[0.0, 0.3, -2.0]")}})).ok);
    double ex = 0, ey = 0;
    pixel_of(s, 0, 0.3f, -2, ex, ey);
    s.select({}, {});
    JAGE_CHECK(pick(s, ex, ey, "replace").ok && selected(s, {f.green}));
    s.select({f.empty}, f.empty);
    JAGE_CHECK(pick(s, ex, ey, "replace").ok && s.primary() == f.empty);
}

namespace {
// Prefab instances in a row below one group, left of the fixture's boxes; the last one's prefab holds only an instance itself.
std::vector<sc::LocalId> place_stones(const Fixture& f, int count) {
    std::string error;
    std::vector<sc::Issue> issues;
    sc::Project project;
    sc::Document main, stone;
    JAGE_CHECK(project.open(f.dir, error) && main.load(p::join(f.dir, "scenes/main"), issues));
    stone.set_name("Stone");
    stone.set_prefab(true);
    const sc::LocalId root = stone.create("Stone", {}).id;
    stone.find(root)->components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    sc::Entity& body = stone.create("Body", root);
    body.components["Transform"] = json(R"({"position": [0.0, 0.3, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [0.1, 0.1, 0.1]})");
    body.components["MeshRenderer"] = main.find(f.green)->components.at("MeshRenderer");
    sc::Document pile;
    pile.set_name("Pile");
    pile.set_prefab(true);
    const sc::LocalId heap = pile.create("Pile", {}).id;
    pile.find(heap)->components["Transform"] = stone.find(root)->components.at("Transform");
    sc::Entity& held = pile.create("Stone", heap);
    held.components["Transform"] = pile.find(heap)->components.at("Transform");
    held.prefab = std::make_unique<sc::PrefabInstance>();
    held.prefab->path = "prefabs/Stone";
    JAGE_CHECK(project.add_document("Stone", "prefab") && stone.save(p::join(f.dir, "prefabs/Stone"), issues));
    JAGE_CHECK(project.add_document("Pile", "prefab") && pile.save(p::join(f.dir, "prefabs/Pile"), issues) && project.save(error));
    std::vector<sc::LocalId> stones;
    const sc::LocalId group = main.create("Stones", {}).id;
    main.find(group)->components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    for (int i = 0; i < count; ++i) {
        sc::Entity& e = main.create("Stone", group);
        char at[160];
        std::snprintf(at, sizeof at, R"({"position": [%g, 0.0, 1.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", -6.0 + 0.3 * i);
        e.components["Transform"] = json(at);
        e.prefab = std::make_unique<sc::PrefabInstance>();
        e.prefab->path = i + 1 < count ? "prefabs/Stone" : "prefabs/Pile";
        stones.push_back(e.id);
    }
    JAGE_CHECK(main.save(p::join(f.dir, "scenes/main"), issues));
    return stones;
}

// The editor's window around the Scene view: the panel's paint hands over the marks, the view draws in the same frame, the canvas shows its picture.
struct ViewWindow {
    static constexpr std::uint32_t kWide = 1280, kHigh = 800;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    std::unique_ptr<jage::ui::CanvasRenderer> canvas;
    std::unique_ptr<jage::ui::Document> doc;
    jage::rhi::TextureHandle target;
    jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
    std::string error;
    explicit ViewWindow(const std::string& dir) {
        s.autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(s, true);
        JAGE_CHECK(app->init(error) && app->open_project(dir, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
        app->set_size(kWide, kHigh);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app->frame(0.016f));
        doc = std::make_unique<jage::ui::Document>();
        doc->set_size(static_cast<float>(kWide), static_cast<float>(kHigh));
        jage::ui::Element& all = ed::add_child(doc->root(), "Canvas", "window", "");
        all.set_inline_property("width", "100%");
        all.set_inline_property("height", "100%");
        all.on_paint = [this](jage::ui::Element&, jage::ui::DrawList& out, const jage::ui::Rect& r) {
            jage::ui::Element* const panel = app->main_window().doc->root().find("viewport-canvas");
            JAGE_CHECK(panel != nullptr && panel->on_paint);
            if (panel != nullptr && panel->on_paint) panel->on_paint(*panel, out, r);
        };
        (void)doc->update();
    }
    ~ViewWindow() {
        if (canvas != nullptr) { ed::scene_view(s).device()->wait_idle(); ed::scene_view(s).device()->destroy(target); }
        canvas.reset();
        app.reset();
        s.shutdown();
    }
    // What the window shows after one more frame.
    std::vector<std::uint8_t> frame() {
        namespace r = jage::rhi;
        ed::SceneView& view = ed::scene_view(s);
        JAGE_CHECK(app->frame(1.0f / 60));
        jage::ui::DrawList list;
        app->host().painter().paint(*doc, list);
        if (canvas == nullptr) {
            JAGE_CHECK(view.render_now(error));
            canvas = std::make_unique<jage::ui::CanvasRenderer>(*view.device());
            canvas->register_fonts(app->host().painter().fonts());
            r::TextureDesc td;
            td.width = kWide; td.height = kHigh;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource | r::TextureUsage::Sampled;
            td.name = "view-window";
            target = view.device()->create_texture(td);
        }
        r::Device& device = *view.device();
        device.begin_frame();
        canvas->begin_frame();
        JAGE_CHECK(view.render_in_frame(error));
        canvas->set_external_image(ed::kViewportImageKey, view.shown_picture());
        r::CommandList* cl = device.create_command_list(r::QueueType::Graphics, "view-window");
        cl->begin();
        (void)canvas->textures().record(*cl, r::FrameUploads::Mode::Unbounded);
        const r::TextureBarrier to_rt[] = {{target, state, r::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "view-window";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        cl->begin_render_pass(rp);
        canvas->render(list, *cl, kWide, kHigh);
        cl->end_render_pass();
        const r::TextureBarrier to_read[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead}};
        cl->barrier(to_read, {});
        state = r::ResourceState::ShaderRead;
        cl->end();
        r::CommandList* lists[] = {cl};
        (void)device.submit(r::QueueType::Graphics, lists);
        std::vector<std::uint8_t> px = target_pixels(device, target);
        device.end_frame();
        device.destroy_command_list(cl);
        return px;
    }
    // Whether the pixel at a world point has the colour of an entity's dot.
    bool dot(const std::vector<std::uint8_t>& px, const float at[3]) const {
        float x = 0, y = 0, d = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, static_cast<float>(kWide), static_cast<float>(kHigh), at, x, y, d) && x >= 0 && y >= 0 && x < static_cast<float>(kWide) && y < static_cast<float>(kHigh));
        const std::uint8_t* c = px.data() + (static_cast<std::size_t>(y) * kWide + static_cast<std::size_t>(x)) * 4;
        return std::abs(c[0] - 115) <= 6 && std::abs(c[1] - 153) <= 6 && std::abs(c[2] - 242) <= 6;
    }
};
}  // namespace

// Bug: every prefab instance had an empty's dot, and a window's pass read the view's picture before its marks were drawn into it, so they flickered.
JAGE_TEST(viewport, a_view_at_rest_shows_the_same_marks_in_every_frame_and_none_on_a_prefab_instance) {
    if (!jage::test::require_native_backend("the marks in the editor's window")) return;
    const Fixture f = make_project("editor-viewport-dots");
    const std::vector<sc::LocalId> stones = place_stones(f, 12);
    ViewWindow w(f.dir);
    JAGE_CHECK(w.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(6.0)}, {"z", j::Value(7.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.6)}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(w.s.run("view.animate", obj({{"on", j::Value(true)}})).ok);
    w.s.select({}, {});
    for (int i = 0; i < 20; ++i) (void)w.frame();
    std::size_t with = 0, lowest = ~std::size_t{0}, highest = 0;
    std::string runs;
    const std::uint64_t renders = ed::scene_view(w.s).stats().renders;
    for (int i = 0; i < 60; ++i) {
        const std::vector<std::uint8_t> px = w.frame();
        std::size_t dots = 0;
        for (const sc::LocalId id : stones) { float at[3]; ed::entity_position(w.s, *w.s.active()->doc, id, at); dots += w.dot(px, at) ? 1 : 0; }
        float at[3];
        ed::entity_position(w.s, *w.s.active()->doc, f.empty, at);
        const bool empty = w.dot(px, at);
        with += empty ? 1 : 0;
        lowest = std::min(lowest, dots);
        highest = std::max(highest, dots);
        runs += empty ? 'x' : '.';
    }
    const std::uint64_t drawn = ed::scene_view(w.s).stats().renders - renders;
    std::printf("    %zu instances, 60 frames (%llu drawn): the empty's dot in %zu, dots on instances %zu to %zu\n    %s\n", stones.size(),
                static_cast<unsigned long long>(drawn), with, lowest, highest, runs.c_str());
    JAGE_CHECK(drawn == 60 && with == 60 && highest == 0);
    // what has no dot is not picked by one
    std::size_t picked = 0;
    const auto at_dot = [&](sc::LocalId id) {
        float at[3], x = 0, y = 0, d = 0;
        ed::entity_position(w.s, *w.s.active()->doc, id, at);
        JAGE_CHECK(ed::world_to_view(w.s.camera, static_cast<float>(ViewWindow::kWide), static_cast<float>(ViewWindow::kHigh), at, x, y, d));
        const std::vector<sc::LocalId> hits = ed::pick_markers(w.s, static_cast<float>(ViewWindow::kWide), static_cast<float>(ViewWindow::kHigh), x, y, 1, 1, 2);
        return std::find(hits.begin(), hits.end(), id) != hits.end();
    };
    for (const sc::LocalId id : stones) picked += at_dot(id) ? 1 : 0;
    JAGE_CHECK(picked == 0 && at_dot(f.empty));
}

// Hidden and locked while editing: the picture and the picks change, the document, its undo stack and another view of it do not.
// Acceptance: one material slot leaves the Scene view while the rest of its object stays; a pick goes through it, undo brings it back, and only the preferences keep it.
JAGE_TEST(viewport, a_hidden_material_slot_leaves_the_scene_view_and_a_pick_goes_through_it) {
    if (!jage::test::require_native_backend("a hidden material slot in the scene view")) return;
    const Fixture f = make_project("editor-viewport-slot");
    std::string error, mesh, front, back;
    {
        // slot 0 a box, slot 1 a wider one behind it
        a::Model model;
        model.meshes = {box("Double")};
        std::vector<a::MeshPrimitive>& parts = model.meshes[0].primitives;
        parts.push_back(parts[0]);
        for (auto& p : parts[1].positions) { p.x *= 3; p.y *= 3; p.z -= 1.5f; }
        parts[0].material = 0;
        parts[1].material = 1;
        model.materials = {material("Front", {0.15f, 0.8f, 0.2f, 1}), material("Back", {0.15f, 0.3f, 0.9f, 1})};
        JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/double.glb"), a::save_glb(model)));
        a::Database db(f.dir);
        JAGE_CHECK(db.open());
        db.scan();
        mesh = sub_id(db, "mesh:Double"), front = sub_id(db, "material:Front"), back = sub_id(db, "material:Back");
        JAGE_CHECK(db.save() && !mesh.empty() && !front.empty() && !back.empty());
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    s.overlays = false;
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("MeshRenderer")}, {"value", json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + front + "\", \"materials\": [\"" + front + "\", \"" + back + "\"]}")}})).ok);
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    const auto frame = [&] {
        std::vector<std::uint8_t> rgba;
        for (int i = 0; i < 60 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(rgba, error));
        return rgba;
    };
    const auto at = [&](const std::vector<std::uint8_t>& rgba) { const std::uint8_t* c = &rgba[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4]; return std::array<int, 3>{c[0], c[1], c[2]}; };
    const auto part = [&] {
        const j::Value hit = s.run("viewport.surface", obj({{"x", j::Value(x)}, {"y", j::Value(y)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}})).value;
        return hit.find("part") != nullptr ? hit.find("part")->as_int() : std::int64_t{-1};
    };
    const auto hide = [&](int slot) { return s.run("view.hide", obj({{"id", j::Value(f.green.str())}, {"slot", j::Value(slot)}, {"on", j::Value(true)}})); };
    const std::vector<std::uint8_t> before = frame();
    const std::uint64_t hash = s.active()->doc->content_hash();
    JAGE_CHECK(at(before)[1] > at(before)[2] + 40 && part() == 0);
    JAGE_CHECK(!hide(2).ok && hide(0).ok);
    const std::vector<std::uint8_t> behind = frame();
    JAGE_CHECK(at(behind)[2] > at(behind)[1] + 40 && part() == 1 && pick(s, x, y, "none").value.find("hits")->as_array().size() == 1);
    // the sign and its list name the slot
    const j::Value groups = *s.run("view.hidden").value.find("groups");
    JAGE_CHECK(groups.as_array().size() == 1 && groups.as_array()[0].find("entities")->as_array()[0].find("slot")->as_int() == 0);
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("viewport");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    JAGE_CHECK(doc.root().find("viewport-hidden") != nullptr);
    JAGE_CHECK(s.save_preferences(error));
    {
        ed::Session t;
        t.autosave_enabled = false;
        JAGE_CHECK(t.open_project(f.dir, error) && t.edit_marks.slots.size() == 1 && t.edit_marks.slots.begin()->first.slot == 0);
    }
    JAGE_CHECK(hide(1).ok);
    (void)frame();
    JAGE_CHECK(part() == -1 && pick(s, x, y, "none").value.find("hits")->as_array().empty());
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && s.edit_marks.slots.empty() && s.active()->doc->content_hash() == hash);
    const std::array<int, 3> shown = at(frame());
    JAGE_CHECK(shown[1] > shown[2] + 40 && part() == 0);
}

JAGE_TEST(viewport, a_hidden_object_leaves_the_scene_view_alone_and_a_locked_one_lets_a_click_through) {
    if (!jage::test::require_native_backend("hide and lock in the scene view")) return;
    const Fixture f = make_project("editor-viewport-marks");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    s.overlays = false;
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto frame = [&] {
        std::vector<std::uint8_t> rgba;
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(rgba, error));
        return rgba;
    };
    const auto mark = [&](const char* command, sc::LocalId id, bool on) { JAGE_CHECK(s.run(command, obj({{"id", j::Value(id.str())}, {"on", j::Value(on)}})).ok); };
    const std::uint64_t hash = s.active()->doc->content_hash(), revision = s.active()->revision, edits = s.edit_count();
    double bx = 0, by = 0, cx = 0, cy = 0;
    pixel_of(s, 1.5f, 0.3f, 0.5f, bx, by);
    pixel_of(s, 1.5f, 1.125f, 0.25f, cx, cy);
    const std::vector<std::uint8_t> before = frame();
    // the blue box goes with its child, the green one stays
    mark("view.hide", f.blue, true);
    const std::vector<std::uint8_t> hidden = frame();
    const auto at = [&](const std::vector<std::uint8_t>& rgba, double x, double y) { return rgba.data() + (static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4; };
    const auto moved = [&](double x, double y) { int d = 0; for (int c = 0; c < 3; ++c) d += std::abs(at(before, x, y)[c] - at(hidden, x, y)[c]); return d; };
    double gx = 0, gy = 0;
    pixel_of(s, -0.2f, 0.6f, 0.5f, gx, gy);
    JAGE_CHECK(moved(bx, by) > 60 && moved(cx, cy) > 60 && moved(gx, gy) <= 12);
    JAGE_CHECK(pick(s, bx, by, "none").value.find("hits")->as_array().empty() && pick(s, cx, cy, "none").value.find("hits")->as_array().empty());
    // another renderer of the same mirror draws it still: the hold is the Scene view's own
    jage::ecs::World& world = *ed::edit_mirror(s).world();
    const jage::ecs::Entity blue = ed::edit_mirror(s).entity(f.blue);
    JAGE_CHECK(world.enabled(blue) && view.renderer()->is_entity_held(world.id(), blue.id()));
    JAGE_CHECK(s.run("view.show_all").ok && jage::rhi::compare_reference(frame(), before, 3) == 0);
    // a locked box draws as before and a click takes what lies behind it
    JAGE_CHECK(s.active()->doc->content_hash() == hash && s.active()->revision == revision && s.edit_count() == edits);
    const sc::LocalId behind = greybox(s, 0, 0.5, -1.5, 0.9);
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    const std::vector<std::uint8_t> unlocked = frame();
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.green}));
    s.select({}, {});
    mark("view.lock", f.green, true);
    JAGE_CHECK(jage::rhi::compare_reference(frame(), unlocked, 3) == 0);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {behind}));
    // both come back with the project
    mark("view.hide", f.red, true);
    JAGE_CHECK(s.save_preferences(error));
    ed::Session t;
    t.autosave_enabled = false;
    JAGE_CHECK(t.open_project(f.dir, error) && t.edit_marks.hidden == s.edit_marks.hidden && t.edit_marks.locked == s.edit_marks.locked && t.edit_marks.hidden.size() == 1);
    // isolating the child hides the others, again it shows all
    JAGE_CHECK(s.run("view.isolate", obj({{"id", j::Value(f.child.str())}})).ok);
    const sc::Document& doc = *s.active()->doc;
    JAGE_CHECK(ed::mark_of(s.edit_marks.hidden, doc, f.red) == ed::Mark::Own && ed::mark_of(s.edit_marks.hidden, doc, f.blue) == ed::Mark::None && ed::mark_of(s.edit_marks.hidden, doc, f.child) == ed::Mark::None);
    JAGE_CHECK(s.run("view.isolate", obj({{"id", j::Value(f.child.str())}})).ok && s.edit_marks.hidden.empty());
    JAGE_CHECK(s.run("view.unlock_all").ok && s.edit_marks.locked.empty());
}

namespace {
// The fixture with a tilted slab, ten more boxes in the air and a greybox block, in the offscreen editor.
struct Placing {
    Fixture f;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    sc::LocalId slope, block;
    std::vector<sc::LocalId> props;
    float n[3] = {0, 1, 0}, top[3] = {0, 0, 0};  // the slab's upper face: normal and middle
    bool ok = false;
    std::string error;
    explicit Placing(const char* tag) : f(make_project(tag)) {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
        const j::Value drawn = doc.find(f.green)->components.at("MeshRenderer");
        const float angle = 0.35f, at[3] = {5, 1, -4};
        sc::Entity& e = doc.create("Slope", {});
        char buf[240];
        std::snprintf(buf, sizeof buf, R"({"position": [5.0, 1.0, -4.0], "rotation": [0.0, 0.0, %.9g, %.9g], "scale": [6.0, 1.0, 6.0]})", std::sin(static_cast<double>(angle) / 2), std::cos(static_cast<double>(angle) / 2));
        e.components["Transform"] = json(buf);
        e.components["MeshRenderer"] = drawn;
        slope = e.id;
        n[0] = -std::sin(angle);
        n[1] = std::cos(angle);
        for (int c = 0; c < 3; ++c) top[c] = at[c] + 0.5f * n[c];
        for (int i = 0; i < 10; ++i) {
            sc::Entity& b = doc.create("Prop", {});
            std::snprintf(buf, sizeof buf, R"({"position": [%g, 5.0, %g], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [0.5, 0.5, 0.5]})", 3.5 + 0.7 * (i % 5), -5.0 + 1.5 * (i / 5));
            b.components["Transform"] = json(buf);
            b.components["MeshRenderer"] = drawn;
            props.push_back(b.id);
        }
        JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
        s.autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(s, true);
        ok = app->init(error) && app->open_project(f.dir, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr);
        JAGE_CHECK(ok);
        if (!ok) return;
        app->set_size(1280, 800);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
        block = greybox(s, -4, 0.5, -4, 1);
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(1.0)}, {"y", j::Value(4.0)}, {"z", j::Value(9.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.25)}, {"fov", j::Value(60.0)}})).ok);
        frames(4);
        JAGE_CHECK(ed::scene_view(s).render_now(error));
    }
    ~Placing() { app.reset(); s.shutdown(); }
    void frames(int count) { for (int i = 0; i < count; ++i) JAGE_CHECK(app->frame(0.016f)); }
    // the panel sizes the view as it presents, which an offscreen window does not
    void size_view() {
        const jage::ui::Rect r = app->main_window().doc->root().find("viewport-canvas")->box().world;
        ed::scene_view(s).set_size(static_cast<std::uint32_t>(r.width), static_cast<std::uint32_t>(r.height));
    }
    [[nodiscard]] std::array<float, 3> position(sc::LocalId id) const {
        const j::Array& v = const_cast<ed::Session&>(s).active()->doc->find(id)->components.at("Transform").find("position")->as_array();
        return {static_cast<float>(v[0].as_double()), static_cast<float>(v[1].as_double()), static_cast<float>(v[2].as_double())};
    }
    [[nodiscard]] float above_slope(const std::array<float, 3>& at) const { return (at[0] - top[0]) * n[0] + (at[1] - top[1]) * n[1] + (at[2] - top[2]) * n[2]; }
    // A world point in window points.
    [[nodiscard]] std::array<float, 2> screen(const float at[3]) const {
        const jage::ui::Rect r = app->main_window().doc->root().find("viewport-canvas")->box().world;
        float x = 0, y = 0, d = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, at, x, y, d));
        return {r.x + x, r.y + y};
    }
    void send(p::EventType type, float x, float y, bool shift = false) {
        p::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        e.button = p::MouseButton::Left;
        e.mods.shift = shift;
        app->handle_event(e);
        JAGE_CHECK(app->frame(0.016f));
    }
    // The move gizmo's centre from the entity to a world point, through window events.
    void drag_to(sc::LocalId id, const float to[3], bool shift) {
        const std::array<float, 3> at = position(id);
        const std::array<float, 2> a = screen(at.data()), b = screen(to);
        send(p::EventType::MouseDown, a[0], a[1], shift);
        for (int i = 1; i <= 4; ++i) send(p::EventType::MouseMove, a[0] + (b[0] - a[0]) * static_cast<float>(i) / 4, a[1] + (b[1] - a[1]) * static_cast<float>(i) / 4);
        send(p::EventType::MouseUp, b[0], b[1]);
    }
};
}  // namespace

// A free drag of the move gizmo's centre with Shift sets the base onto what is under the pointer, a mesh or a greybox, never onto itself.
JAGE_TEST(viewport, a_surface_snap_sets_the_base_on_the_slope_upright_or_along_its_normal) {
    if (!jage::test::require_native_backend("surface snapping in the scene view")) return;
    Placing t("editor-viewport-surface");
    if (!t.ok) return;
    const std::uint64_t edits = t.s.active()->undo->sequence();
    const std::array<float, 3> home = t.position(t.f.green);
    t.s.select({t.f.green}, t.f.green);
    JAGE_CHECK(t.s.run("tool.move").ok);
    t.frames(2);
    // a mesh not read yet stands in by its bounds, and the drag goes on by itself once its triangles are there
    const std::array<float, 2> from = t.screen(home.data()), over = t.screen(t.top);
    t.send(p::EventType::MouseDown, from[0], from[1], true);
    t.send(p::EventType::MouseMove, over[0], over[1]);
    const bool bounds = ed::drag_pending(t.s);
    int waited = 0;
    for (; waited < 2000 && ed::drag_pending(t.s); ++waited) { JAGE_CHECK(ed::scene_view(t.s).render_now(t.error)); t.frames(1); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    std::array<float, 3> at = t.position(t.f.green);
    std::printf("    on the bounds first: %s, the mesh after %d frames\n", bounds ? "yes" : "no", waited);
    JAGE_CHECK(!ed::drag_pending(t.s) && std::fabs(t.above_slope({at[0], at[1] - 0.5f, at[2]})) < 1e-3f);
    t.send(p::EventType::MouseUp, over[0], over[1]);
    at = t.position(t.f.green);
    const float upright = t.above_slope({at[0], at[1] - 0.5f, at[2]});
    std::printf("    upright: the base %.5f m off the slope at %.3f %.3f %.3f\n", static_cast<double>(upright), static_cast<double>(at[0]), static_cast<double>(at[1]), static_cast<double>(at[2]));
    JAGE_CHECK(std::fabs(upright) < 1e-3f && std::fabs(at[0] - t.top[0]) < 0.05f && std::fabs(at[2] - t.top[2]) < 0.05f);
    // a second drag over the object itself goes to what lies behind it, here the slope again; the switch replaces Shift
    JAGE_CHECK(t.s.run("view.snap", obj({{"surface", j::Value(true)}, {"align", j::Value(true)}})).ok);
    t.frames(2);
    const float near_top[3] = {t.top[0] + 0.3f * t.n[1], t.top[1] - 0.3f * t.n[0], t.top[2]};
    t.drag_to(t.f.green, near_top, false);
    at = t.position(t.f.green);
    const float aligned = t.above_slope(at);
    const j::Array& q = t.s.active()->doc->find(t.f.green)->components.at("Transform").find("rotation")->as_array();
    std::printf("    aligned: the middle %.5f m above the slope, turned %.4f about z\n", static_cast<double>(aligned), 2 * std::asin(q[2].as_double()));
    JAGE_CHECK(std::fabs(aligned - 0.5f) < 1e-3f && std::fabs(2 * std::asin(q[2].as_double()) - 0.35) < 1e-3);
    // one undo step a drag
    JAGE_CHECK(t.s.run("edit.undo").ok && std::fabs(t.above_slope({t.position(t.f.green)[0], t.position(t.f.green)[1] - 0.5f, t.position(t.f.green)[2]})) < 1e-3f);
    JAGE_CHECK(t.s.run("edit.undo").ok && t.position(t.f.green) == home && t.s.active()->undo->sequence() != edits);
    // onto a greybox
    JAGE_CHECK(t.s.run("view.snap", obj({{"align", j::Value(false)}})).ok);
    t.frames(2);
    const float roof[3] = {-4, 1, -4};
    t.drag_to(t.f.green, roof, false);
    at = t.position(t.f.green);
    JAGE_CHECK(std::fabs(at[1] - 1.5f) < 1e-3f && std::fabs(at[0] + 4) < 0.05f);
    JAGE_CHECK(t.s.run("view.snap", obj({{"surface", j::Value(false)}})).ok);
}

// End sets every selected object down onto what lies below it, each for itself or all together, in one undo step.
JAGE_TEST(viewport, end_drops_ten_objects_onto_the_slope_in_one_step) {
    if (!jage::test::require_native_backend("dropping objects in the scene view")) return;
    Placing t("editor-viewport-drop");
    if (!t.ok) return;
    std::vector<std::array<float, 3>> before;
    for (const sc::LocalId id : t.props) before.push_back(t.position(id));
    t.s.select(t.props, t.props.front());
    t.frames(2);
    const auto end = [&] { p::Event e; e.type = p::EventType::KeyDown; e.key = p::Key::End; t.app->handle_event(e); t.frames(1); };
    end();
    // the first touch is the edge up the slope: a half edge of 0.25 m, the samples 2 % inside it
    const float edge = 0.24f * std::tan(0.35f);
    float worst = 0;
    for (std::size_t i = 0; i < t.props.size(); ++i) {
        const std::array<float, 3> at = t.position(t.props[i]);
        const float plane = t.top[1] - (at[0] - t.top[0]) * t.n[0] / t.n[1];
        worst = std::max(worst, std::fabs(at[1] - 0.25f - (plane + edge)));
        JAGE_CHECK(at[0] == before[i][0] && at[2] == before[i][2] && at[1] < before[i][1]);
    }
    std::printf("    ten objects at most %.5f m off their first touch\n", static_cast<double>(worst));
    JAGE_CHECK(worst < 1e-3f);
    JAGE_CHECK(t.s.run("edit.undo").ok);
    for (std::size_t i = 0; i < t.props.size(); ++i) JAGE_CHECK(t.position(t.props[i]) == before[i]);
    // together they keep their places to each other, and one sunk into the slope comes up onto it
    JAGE_CHECK(t.s.run("transform.drop", obj({{"together", j::Value(true)}})).ok);
    const float fall = before[0][1] - t.position(t.props[0])[1];
    for (std::size_t i = 0; i < t.props.size(); ++i) JAGE_CHECK(std::fabs(before[i][1] - t.position(t.props[i])[1] - fall) < 1e-4f);
    JAGE_CHECK(fall > 1 && t.s.run("edit.undo").ok);
    t.s.select({t.props[7]}, t.props[7]);
    JAGE_CHECK(t.s.run("transform.move", obj({{"y", j::Value(-3.1)}})).ok);
    end();
    const std::array<float, 3> risen = t.position(t.props[7]);
    JAGE_CHECK(std::fabs(risen[1] - 0.25f - (t.top[1] - (risen[0] - t.top[0]) * t.n[0] / t.n[1] + edge)) < 1e-3f);
    // a hidden slope is no ground
    JAGE_CHECK(t.s.run("view.hide", obj({{"id", j::Value(t.slope.str())}})).ok);
    t.frames(2);
    JAGE_CHECK(!t.s.run("transform.drop").ok && t.position(t.props[7]) == risen);
    // nothing below: refused, nothing moves
    t.s.select({t.f.red}, t.f.red);
    JAGE_CHECK(!t.s.run("transform.drop").ok);
}

// Drop to Ground with align=true tilts every dropped object's up axis to the slope normal, skips locked objects and undoes in one step.
JAGE_TEST(viewport, drop_to_ground_aligns_to_surface_normal_and_undoes_in_one_step) {
    if (!jage::test::require_native_backend("aligned drop to ground in the scene view")) return;
    Placing t("editor-viewport-drop-align");
    if (!t.ok) return;
    const auto rotation = [&](sc::LocalId id) {
        const j::Array& q = t.s.active()->doc->find(id)->components.at("Transform").find("rotation")->as_array();
        return std::array<double, 4>{q[0].as_double(), q[1].as_double(), q[2].as_double(), q[3].as_double()};
    };
    std::vector<std::array<float, 3>> before_pos;
    std::vector<std::array<double, 4>> before_rot;
    for (const sc::LocalId id : t.props) { before_pos.push_back(t.position(id)); before_rot.push_back(rotation(id)); }

    t.s.select(t.props, t.props.front());
    t.frames(2);
    const ed::CommandResult aligned = t.s.run("transform.drop", obj({{"align", j::Value(true)}}));
    if (!aligned.ok) std::printf("    %s\n", aligned.error.c_str());
    JAGE_CHECK(aligned.ok && aligned.value.find("aligned") != nullptr && aligned.value.find("aligned")->as_bool());
    JAGE_CHECK(aligned.value.find("without_ground") != nullptr && aligned.value.find("without_ground")->as_int() == 0);
    t.frames(1);

    float worst_gap = 0;
    double worst_angle = 0;
    for (std::size_t i = 0; i < t.props.size(); ++i) {
        const std::array<float, 3> at = t.position(t.props[i]);
        const std::array<double, 4> q = rotation(t.props[i]);
        worst_gap = std::max(worst_gap, std::fabs(t.above_slope(at) - 0.25f));
        worst_angle = std::max(worst_angle, std::fabs(2.0 * std::asin(q[2]) - 0.35));
    }
    std::printf("    aligned drop: 10 props at most %.5f m off flush, %.4f rad off slope normal\n", static_cast<double>(worst_gap), worst_angle);
    JAGE_CHECK(worst_gap < 1e-3f && worst_angle < 1e-3);

    if (const char* stills = std::getenv("JAGE_EDITOR_ALIGN_STILLS"); stills != nullptr && *stills != 0) {
        (void)p::create_directories(stills);
        t.app->set_dpi(2.0f);
        t.app->set_size(1280, 720);
        JAGE_CHECK(t.s.run("view.camera", obj({{"x", j::Value(4.9)}, {"y", j::Value(3.8)}, {"z", j::Value(2.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.35)}, {"fov", j::Value(50.0)}})).ok);
        t.frames(4);
        const auto save = [&](const char* name) {
            std::vector<std::uint8_t> pixels;
            std::string err;
            if (!t.app->screenshot(pixels, err)) { std::printf("    still %s: %s\n", name, err.c_str()); return; }
            jage::assets::Image img;
            img.width = t.app->main_window().width;
            img.height = t.app->main_window().height;
            img.pixels = std::move(pixels);
            const std::string out = p::join(stills, std::string(name) + ".png");
            if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
        };
        save("drop_align_on_slope");
        JAGE_CHECK(t.app->open_menu("Entity"));
        t.frames(2);
        save("entity_menu");
        t.app->set_dpi(1.0f);
        t.app->set_size(1280, 800);
        t.frames(1);
    }

    JAGE_CHECK(t.s.run("edit.undo").ok);
    for (std::size_t i = 0; i < t.props.size(); ++i) {
        JAGE_CHECK(t.position(t.props[i]) == before_pos[i] && rotation(t.props[i]) == before_rot[i]);
    }

    // End obeys view.snap align when align is omitted
    JAGE_CHECK(t.s.run("view.snap", obj({{"align", j::Value(true)}})).ok);
    t.frames(2);
    {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.key = p::Key::End;
        t.app->handle_event(e);
        t.frames(1);
    }
    for (std::size_t i = 0; i < t.props.size(); ++i) {
        JAGE_CHECK(std::fabs(t.above_slope(t.position(t.props[i])) - 0.25f) < 1e-3f);
        JAGE_CHECK(std::fabs(2.0 * std::asin(rotation(t.props[i])[2]) - 0.35) < 1e-3);
    }
    JAGE_CHECK(t.s.run("edit.undo").ok);

    // Locked entities are skipped and named in locked while unlocked entities still drop
    JAGE_CHECK(t.s.run("view.lock", obj({{"id", j::Value(t.props[0].str())}})).ok);
    t.s.select(t.props, t.props.front());
    t.frames(1);
    const ed::CommandResult partial = t.s.run("transform.drop", obj({{"align", j::Value(true)}}));
    JAGE_CHECK(partial.ok && partial.value.find("locked") != nullptr && partial.value.find("locked")->as_array().size() == 1);
    JAGE_CHECK(t.position(t.props[0]) == before_pos[0]);
    JAGE_CHECK(std::fabs(t.above_slope(t.position(t.props[1])) - 0.25f) < 1e-3f);
}

// Escape while a handle is dragged: the object stands where it stood, stays selected, and the rest of the press does nothing.
JAGE_TEST(viewport, escape_in_a_drag_puts_the_object_back_and_keeps_the_selection) {
    if (!jage::test::require_native_backend("a drag in the scene view")) return;
    Placing t("editor-viewport-escape");
    if (!t.ok) return;
    ed::Session& s = t.s;
    const sc::LocalId id = t.props[5];
    s.select({id}, id);
    JAGE_CHECK(s.run("tool.move").ok && s.save_all(t.error));
    t.frames(2);
    const std::string was = j::write(s.active()->doc->find(id)->components.at("Transform"));
    const std::size_t steps = s.active()->undo->undo_count(), entities = s.active()->doc->entity_count();
    const std::array<float, 3> home = t.position(id);
    const std::array<float, 2> at = t.screen(home.data());
    const auto now = [&] { return j::write(s.active()->doc->find(id)->components.at("Transform")); };
    const auto pointer = [&](p::EventType type, float dx, bool alt) {
        p::Event e;
        e.type = type; e.x = at[0] + dx; e.y = at[1]; e.button = p::MouseButton::Left; e.mods.alt = alt;
        t.app->handle_event(e);
        t.frames(1);
    };
    for (const bool copies : {false, true}) {
        pointer(p::EventType::MouseDown, 0, copies);
        for (const float dx : {10.0f, 40.0f}) pointer(p::EventType::MouseMove, dx, copies);
        std::printf("    %s: %zu entities, %zu steps in the drag\n", copies ? "Alt" : "plain", s.active()->doc->entity_count(), s.active()->undo->undo_count());
        JAGE_CHECK(copies ? s.active()->doc->entity_count() == entities + 1 : now() != was);
        p::Event esc;
        esc.type = p::EventType::KeyDown;
        esc.key = p::Key::Escape;
        t.app->handle_event(esc);
        t.frames(1);
        const auto back = [&] { return now() == was && s.selection() == std::vector<sc::LocalId>{id} && s.active()->doc->entity_count() == entities && s.active()->undo->undo_count() == steps && s.active()->undo->redo_count() == 0 && !s.active()->dirty; };
        JAGE_CHECK(back());
        pointer(p::EventType::MouseMove, 80, copies);
        pointer(p::EventType::MouseUp, 80, copies);
        JAGE_CHECK(back());
    }
    // the next drag works, and Escape without one still deselects
    pointer(p::EventType::MouseDown, 0, false);
    pointer(p::EventType::MouseMove, 40, false);
    pointer(p::EventType::MouseUp, 40, false);
    JAGE_CHECK(now() != was && s.active()->undo->undo_count() == steps + 1);
    p::Event esc;
    esc.type = p::EventType::KeyDown;
    esc.key = p::Key::Escape;
    t.app->handle_event(esc);
    JAGE_CHECK(s.selection().empty() && now() != was);
}

// A material dropped on a shape made of brushes colours it, by the pointer and by any of its rows; an entity without a surface refuses with the reason.
JAGE_TEST(viewport, a_material_dropped_on_a_new_shape_colours_it) {
    if (!jage::test::require_native_backend("a drop in the scene view")) return;
    Placing t("editor-viewport-shape-material");
    if (!t.ok) return;
    ed::Session& s = t.s;
    JAGE_CHECK(s.run("material.new", obj({{"name", j::Value("Paint")}})).ok && s.run("asset.scan").ok);
    s.select({}, {});
    t.frames(3);
    t.size_view();
    JAGE_CHECK(ed::scene_view(s).render_now(t.error));
    const auto materials = [&] { const j::Value* v = s.active()->doc->find(t.block)->components.at("CsgCombine").find("materials"); return v != nullptr && v->type() == j::Type::Array ? v->as_array().size() : std::size_t{0}; };
    const std::array<float, 3> at = t.position(t.block);
    const std::array<float, 2> over = t.screen(at.data());
    const jage::ui::Rect r = t.app->main_window().doc->root().find("viewport-canvas")->box().world;
    ed::SceneDrop drop;
    jage::ui::DragData held;
    held.type = "assets";
    held.items = {"materials/Paint.material.json"};
    jage::ui::DragEvent e{held, over[0], over[1], false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
    drop.over(s, r, e);
    std::printf("    over the shape: %s\n", e.verb.c_str());
    jage::ui::DrawList frame;
    drop.paint(s, frame, r);
    JAGE_CHECK(e.accepted && !e.refused && e.verb == "Set the material of " + s.active()->doc->find(t.block)->name && !frame.vertices().empty());
    drop.drop(s, r, e);
    JAGE_CHECK(materials() == 1 && ed::editable_materials(s, *s.active()->doc->find(t.block)) == e.data.items);
    JAGE_CHECK(s.run("edit.undo").ok && materials() == 0);
    const sc::LocalId brush = s.active()->doc->find(t.block)->children.front();
    const auto args = [&](sc::LocalId id) { return obj({{"id", j::Value(id.str())}, {"path", j::Value(e.data.items.front())}}); };
    const ed::CommandResult row = s.run("material.assign", args(brush));
    if (!row.ok) std::printf("    %s\n", row.error.c_str());
    JAGE_CHECK(row.ok && materials() == 1);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Nothing")}})).ok);
    const ed::CommandResult none = s.run("material.assign", args(s.primary()));
    JAGE_CHECK(!none.ok && none.error.find("Nothing has no surface for a material") != std::string::npos);
    e.accepted = e.refused = false;
    e.x = r.x + 4;
    e.y = r.y + 4;
    drop.over(s, r, e);
    JAGE_CHECK(!e.accepted && e.refused && e.verb == "No object here");
}

// A further click on the same spot goes to the object behind, also through the gizmo of the one it selected; after the last the first again.
JAGE_TEST(viewport, a_further_click_on_the_same_spot_selects_the_object_behind) {
    if (!jage::test::require_native_backend("a click in the scene view")) return;
    Placing t("editor-viewport-behind");
    if (!t.ok) return;
    ed::Session& s = t.s;
    // one prop of the nearer row and another moved behind it on the line of sight
    const std::array<float, 3> front = t.position(t.props[5]);
    const float eye[3] = {s.camera.x, s.camera.y, s.camera.z};
    j::Array behind;
    for (std::size_t i = 0; i < 3; ++i) behind.emplace_back(static_cast<double>(eye[i] + (front[i] - eye[i]) * 1.4f));
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(t.props[1].str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(std::move(behind))}})).ok);
    JAGE_CHECK(s.run("tool.move").ok);
    s.select({}, {});
    t.frames(4);
    t.size_view();
    const std::array<float, 2> at = t.screen(front.data());
    const auto click = [&](float dx) { t.send(p::EventType::MouseDown, at[0] + dx, at[1]); t.send(p::EventType::MouseUp, at[0] + dx, at[1]); t.frames(2); return s.primary(); };
    const std::size_t steps = s.active()->undo->undo_count();
    const sc::LocalId first = click(0);
    JAGE_CHECK(first == t.props[5]);
    std::vector<sc::LocalId> seen{first};
    for (int i = 0; i < 16; ++i) {
        const sc::LocalId next = click(i % 2 == 0 ? 1.0f : 0.0f);
        JAGE_CHECK(s.selection().size() == 1);
        if (next == first) break;
        seen.push_back(next);
    }
    std::printf("    %zu objects under the spot\n", seen.size());
    JAGE_CHECK(seen.size() >= 2 && std::ranges::find(seen, t.props[1]) != seen.end() && s.primary() == first);
    JAGE_CHECK(t.position(t.props[5]) == front && s.active()->undo->undo_count() == steps + seen.size() + 1);  // selections alone, no drag
    // a look around starts at the front again, and a locked object is no target
    JAGE_CHECK(s.run("view.lock", obj({{"id", j::Value(t.props[1].str())}})).ok);
    t.frames(2);
    JAGE_CHECK(click(0) != t.props[1]);
}

// The Scene view's menu through window events: the right button's short click opens it, everything else of that button flies as before.
struct SceneMenu {
    Placing t;
    explicit SceneMenu(const char* tag) : t(tag) {
        if (!t.ok) return;
        t.s.select({}, {});
        t.frames(3);
        t.size_view();
    }
    void event(p::EventType type, float x, float y, p::MouseButton button = p::MouseButton::Right, p::Key key = p::Key::Unknown, bool control = false) {
        p::Event e;
        e.type = type; e.x = x; e.y = y; e.button = button; e.key = key; e.mods.control = control;
        t.app->handle_event(e);
    }
    void down(std::array<float, 2> at) { event(p::EventType::MouseDown, at[0], at[1]); t.frames(1); }
    void up(std::array<float, 2> at) { event(p::EventType::MouseUp, at[0], at[1]); t.frames(3); }
    void click(std::array<float, 2> at) { down(at); up(at); }
    [[nodiscard]] std::array<float, 2> over(sc::LocalId id) const { const std::array<float, 3> at = t.position(id); return t.screen(at.data()); }
    [[nodiscard]] jage::ui::Document& doc() { return *t.app->main_window().doc; }
    [[nodiscard]] bool open() { return doc().menu().is_open(); }
    void close() { doc().menu().close(); t.frames(1); }
    [[nodiscard]] const jage::ui::Element* row(const std::string& name) { return doc().root().find("menu-item-" + name); }
    [[nodiscard]] std::string text(const std::string& name, std::size_t part) { const jage::ui::Element* e = row(name); return e != nullptr && e->child_count() > part ? std::string(e->child(part)->text()) : std::string("(none)"); }
    [[nodiscard]] bool grey(const std::string& name) { const jage::ui::Element* e = row(name); return e != nullptr && !e->enabled(); }
    void press(const std::string& name) {
        const jage::ui::Element* e = row(name);
        if (e == nullptr) std::printf("    no row %s\n", name.c_str());
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const jage::ui::Rect r = e->box().world;
        for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) t.send(type, r.x + 20, r.y + r.height / 2);
        t.frames(3);
    }
    [[nodiscard]] const sc::Entity* primary() { return t.s.active()->doc->find(t.s.primary()); }
};

JAGE_TEST(viewport, a_short_right_click_opens_the_menu_and_a_held_or_moved_one_flies) {
    if (!jage::test::require_native_backend("the scene view's menu")) return;
    SceneMenu m("editor-viewport-menu-click");
    if (!m.t.ok) return;
    ed::Session& s = m.t.s;
    const std::array<float, 2> at = m.over(m.t.props[5]);
    const ed::Camera before = s.camera;
    m.down(at);
    JAGE_CHECK(!m.open() && ed::scene_view(s).fly.active && p::cursor_captured(0));  // the press flies at once, nothing waits for the click
    m.up(at);
    JAGE_CHECK(m.open() && !p::cursor_captured(0) && !ed::scene_view(s).fly.active && s.camera.yaw == before.yaw && s.camera.pitch == before.pitch && s.camera.x == before.x);
    JAGE_CHECK(s.selection() == std::vector<sc::LocalId>{m.t.props[5]});
    m.close();
    // the trembling of a click: two points, there and back
    m.down(at);
    for (const float dx : {1.0f, 1.0f, -2.0f}) m.event(p::EventType::MouseMove, dx, 0);
    m.up(at);
    JAGE_CHECK(m.open());
    m.close();
    // a look: as far as before, and no menu; also when the pointer comes back to where it began
    const float yaw = s.camera.yaw;
    m.down(at);
    for (int i = 0; i < 10; ++i) m.event(p::EventType::MouseMove, 4, 0);
    JAGE_CHECK(std::fabs(s.camera.yaw - yaw - 0.2f) < 1e-4f);
    for (int i = 0; i < 10; ++i) m.event(p::EventType::MouseMove, -4, 0);
    m.up(at);
    JAGE_CHECK(!m.open());
    // moved before the frame that captures the pointer
    m.event(p::EventType::MouseDown, at[0], at[1]);
    m.event(p::EventType::MouseMove, at[0] + 9, at[1]);
    m.up(at);
    JAGE_CHECK(!m.open());
    // a tap on a fly key and a turn of the wheel are flights
    m.down(at);
    m.event(p::EventType::KeyDown, 0, 0, p::MouseButton::Right, p::Key::W);
    m.t.frames(1);
    m.event(p::EventType::KeyUp, 0, 0, p::MouseButton::Right, p::Key::W);
    m.up(at);
    JAGE_CHECK(!m.open());
    m.down(at);
    m.event(p::EventType::MouseScroll, 0, 1);
    m.up(at);
    JAGE_CHECK(!m.open());
    // held still for longer than half a second
    m.down(at);
    m.t.frames(40);
    m.up(at);
    JAGE_CHECK(!m.open());
    // a click over one slow frame is a click
    m.event(p::EventType::MouseDown, at[0], at[1]);
    JAGE_CHECK(m.t.app->frame(0.9f));
    m.up(at);
    JAGE_CHECK(m.open());
    m.close();
    // a second press before the frame that would have opened it
    m.event(p::EventType::MouseDown, at[0], at[1]);
    m.t.frames(1);
    m.event(p::EventType::MouseUp, at[0], at[1]);
    m.event(p::EventType::MouseDown, at[0], at[1]);
    m.t.frames(2);
    JAGE_CHECK(!m.open());
    m.up(at);
    m.close();
    // the game holds the pointer
    p::set_cursor_captured(0, true);
    m.event(p::EventType::MouseDown, at[0], at[1]);
    m.t.frames(1);
    p::set_cursor_captured(0, false);
    m.up(at);
    JAGE_CHECK(!m.open());
#if defined(__APPLE__)
    // the left button with Control, a Mac's right click
    m.event(p::EventType::MouseDown, at[0], at[1], p::MouseButton::Left, p::Key::Unknown, true);
    m.t.frames(1);
    m.event(p::EventType::MouseUp, at[0], at[1], p::MouseButton::Left, p::Key::Unknown, true);
    m.t.frames(3);
    JAGE_CHECK(m.open());
    m.close();
#endif
}

JAGE_TEST(viewport, the_menu_picks_and_acts_on_the_object_under_the_pointer) {
    if (!jage::test::require_native_backend("the scene view's menu")) return;
    SceneMenu m("editor-viewport-menu-object");
    if (!m.t.ok) return;
    ed::Session& s = m.t.s;
    const sc::LocalId a = m.t.props[5], b = m.t.props[6];
    // a selected object keeps the whole selection, another one takes it
    s.select({a, b}, b);
    m.click(m.over(a));
    JAGE_CHECK(s.selection().size() == 2 && s.primary() == a);
    m.press("duplicate");
    const std::size_t count = s.active()->doc->entity_count();
    JAGE_CHECK(s.selection().size() == 2 && s.active()->doc->find(a) != nullptr && s.primary() != a && s.run("edit.undo").ok && s.active()->doc->entity_count() == count - 2);
    m.t.frames(3);
    m.click(m.over(m.t.props[9]));
    JAGE_CHECK(s.selection() == std::vector<sc::LocalId>{m.t.props[9]});
    for (const char* name : {"rename", "duplicate", "copy", "paste", "delete", "focus", "hide", "isolate", "lock", "create", "create-here", "prefab", "drop", "align", "material", "reveal", "properties", "play-here"}) {
        if (m.row(name) == nullptr) std::printf("    no row %s\n", name);
        JAGE_CHECK(m.row(name) != nullptr);
    }
    // shortcuts stand at the right, a grey row says why
    JAGE_CHECK(m.text("duplicate", 2) == ed::shortcut_label("Cmd+D") && m.text("focus", 2) == ed::shortcut_label("F") && m.text("drop", 2) == ed::shortcut_label("End"));
    JAGE_CHECK(m.grey("paste") && m.row("paste")->attribute("tooltip") == "nothing is copied" && m.grey("material") && !m.row("material")->attribute("tooltip").empty() && !m.grey("drop"));
    m.press("hide");
    const std::uint64_t stable = s.active()->doc->find(m.t.props[9])->stable;
    JAGE_CHECK(s.edit_marks.hidden.contains(stable) && s.run("view.hide", obj({{"toggle", j::Value(true)}})).ok && !s.edit_marks.hidden.contains(stable));
    m.t.frames(3);
    const float high = m.t.position(m.t.props[9])[1];
    m.click(m.over(m.t.props[9]));
    m.press("drop");
    JAGE_CHECK(m.t.position(m.t.props[9])[1] < high - 1 && s.run("edit.undo").ok && m.t.position(m.t.props[9])[1] == high);
    m.t.frames(3);
    m.click(m.over(a));
    m.press("create");
    JAGE_CHECK(m.primary() != nullptr && m.primary()->parent == a && m.primary()->components.contains("Transform"));
    m.click(m.over(a));
    m.press("rename");
    JAGE_CHECK(m.doc().root().find("picker-field") != nullptr);
    m.event(p::EventType::KeyDown, 0, 0, p::MouseButton::Left, p::Key::Escape);
    m.t.frames(2);
    // the material of the project opens in the Inspector
    JAGE_CHECK(s.run("material.new", obj({{"name", j::Value("Paint")}})).ok && s.run("asset.scan").ok && s.run("material.assign", obj({{"id", j::Value(b.str())}, {"path", j::Value("materials/Paint.material.json")}})).ok);
    m.t.frames(4);
    m.click(m.over(b));
    m.press("material");
    JAGE_CHECK(s.inspected_material == "materials/Paint.material.json");
    // and the one a greybox draws with
    const std::string paint = s.active()->doc->find(b)->components.at("MeshRenderer").find("material")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(m.t.block.str())}, {"type", j::Value("CsgCombine")}, {"field", j::Value("materials")}, {"value", j::Value(j::Array{j::Value(paint)})}})).ok);
    JAGE_CHECK(ed::editable_materials(s, *s.active()->doc->find(m.t.block)) == std::vector<std::string>{"materials/Paint.material.json"});
}

JAGE_TEST(viewport, the_menu_lists_every_object_under_the_pointer) {
    if (!jage::test::require_native_backend("the scene view's menu")) return;
    SceneMenu m("editor-viewport-menu-under");
    if (!m.t.ok) return;
    ed::Session& s = m.t.s;
    const std::array<float, 3> front = m.t.position(m.t.props[5]);
    const float eye[3] = {s.camera.x, s.camera.y, s.camera.z};
    for (const std::size_t i : {std::size_t{1}, std::size_t{2}}) {
        j::Array to;
        for (std::size_t c = 0; c < 3; ++c) to.emplace_back(static_cast<double>(front[c] + (front[c] - eye[c]) * 0.2f * static_cast<float>(i)));
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(m.t.props[i + 5].str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(std::move(to))}})).ok);
        JAGE_CHECK(s.run("entity.rename", obj({{"id", j::Value(m.t.props[i + 5].str())}, {"name", j::Value(i == 1 ? "Middle" : "Back")}})).ok);
    }
    s.select({}, {});
    m.t.frames(4);
    m.click(m.over(m.t.props[5]));
    JAGE_CHECK(s.primary() == m.t.props[5]);
    m.press("select");
    JAGE_CHECK(m.text("select-" + m.t.props[6].str(), 1) == "Middle" && m.text("select-" + m.t.props[7].str(), 1) == "Back" && m.row("select-" + m.t.props[5].str()) != nullptr);
    m.press("select-" + m.t.props[7].str());
    JAGE_CHECK(!m.open() && s.selection() == std::vector<sc::LocalId>{m.t.props[7]} && s.run("edit.undo").ok && s.primary() == m.t.props[5]);
    // one locked against picking is in no list
    JAGE_CHECK(s.run("view.lock", obj({{"id", j::Value(m.t.props[6].str())}})).ok);
    m.t.frames(4);
    m.click(m.over(m.t.props[5]));
    m.press("select");
    JAGE_CHECK(m.row("select-" + m.t.props[6].str()) == nullptr && m.row("select-" + m.t.props[7].str()) != nullptr);
}

JAGE_TEST(viewport, the_menu_on_the_ground_makes_things_where_the_pointer_is) {
    if (!jage::test::require_native_backend("the scene view's menu")) return;
    SceneMenu m("editor-viewport-menu-ground");
    if (!m.t.ok) return;
    ed::Session& s = m.t.s;
    const float ground[3] = {-3, 0, 3};
    const std::array<float, 2> at = m.t.screen(ground);
    const auto there = [&](const char* what) {
        const sc::Entity* e = m.primary();
        if (e == nullptr) return false;
        const std::array<float, 3> p3 = m.t.position(e->id);
        std::printf("    %s at %.3f %.3f %.3f\n", what, static_cast<double>(p3[0]), static_cast<double>(p3[1]), static_cast<double>(p3[2]));
        return std::fabs(p3[0] - ground[0]) < 0.05f && std::fabs(p3[1]) < 0.01f && std::fabs(p3[2] - ground[2]) < 0.05f;
    };
    s.select({m.t.props[3]}, m.t.props[3]);
    JAGE_CHECK(s.run("entity.copy").ok && s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok);
    m.t.frames(4);
    s.select({m.t.props[3]}, m.t.props[3]);
    const std::size_t count = s.active()->doc->entity_count();
    m.click(at);
    JAGE_CHECK(m.open() && s.selection() == std::vector<sc::LocalId>{m.t.props[3]} && m.row("delete") == nullptr);  // the ground changes no selection
    m.press("object.create:empty");
    JAGE_CHECK(there("empty") && s.active()->doc->entity_count() == count + 1 && s.run("edit.undo").ok && s.active()->doc->entity_count() == count);
    m.t.frames(3);
    m.click(at);
    m.press("object.create:cube");
    JAGE_CHECK(there("cube") && s.run("edit.undo").ok && s.active()->doc->entity_count() == count);
    m.t.frames(3);
    m.click(at);
    m.press("object.create:point-light");
    JAGE_CHECK(there("light") && s.run("edit.undo").ok);
    m.t.frames(3);
    m.click(at);
    m.press("paste");
    JAGE_CHECK(there("pasted") && m.primary()->components.contains("MeshRenderer") && s.run("edit.undo").ok && s.active()->doc->entity_count() == count);
    m.t.frames(3);
    m.click(at);
    m.press("prefab.instantiate");
    const jage::ui::Element* item = m.doc().root().find("picker-item-prefabs/Crate");
    JAGE_CHECK(item != nullptr);
    if (item == nullptr) return;
    const jage::ui::Rect r = item->box().world;
    for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) m.t.send(type, r.x + r.width / 2, r.y + r.height / 2);
    m.t.frames(3);
    JAGE_CHECK(m.primary() != nullptr && m.primary()->components.contains("Transform") && m.primary()->components.at("Transform").find("scale") != nullptr && m.primary()->components.at("Transform").find("scale")->as_array()[0].as_double() == 0.5);
    for (const j::Value& kept : s.recent_commands) JAGE_CHECK(kept.find("params") == nullptr || (kept.find("params")->find("position") == nullptr && kept.find("params")->find("id") == nullptr));
    JAGE_CHECK(there("prefab") && m.primary()->prefab != nullptr && s.run("edit.undo").ok && s.active()->doc->entity_count() == count);
    m.t.frames(3);
    m.click(at);
    m.press("play-here");
    const auto start = [](std::uint32_t what) { return static_cast<float>(std::bit_cast<double>(jage::scripting::api().app_get(what))); };
    JAGE_CHECK(s.playing() && std::hypot(start(JAGE_APP_START_X) - ground[0], start(JAGE_APP_START_Z) - ground[2]) < 0.07f && std::fabs(start(JAGE_APP_START_Y) - 1.7f) < 0.01f);
    s.stop();
}

JAGE_TEST(viewport, show_in_hierarchy_opens_the_rows_above_the_object) {
    if (!jage::test::require_native_backend("the scene view's menu")) return;
    SceneMenu m("editor-viewport-menu-reveal");
    if (!m.t.ok) return;
    ed::Session& s = m.t.s;
    const sc::LocalId parent = m.t.props[5], child = m.t.props[9];
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(child.str())}, {"parent", j::Value(parent.str())}})).ok);
    s.select({parent}, parent);
    m.t.frames(3);
    const auto shown = [&](sc::LocalId id) { return m.doc().root().find("row-" + id.str()); };
    JAGE_CHECK(shown(child) != nullptr && shown(parent) != nullptr);
    if (shown(parent) == nullptr) return;
    const jage::ui::Rect arrow = shown(parent)->child(0)->box().world;
    for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) m.t.send(type, arrow.x + arrow.width / 2, arrow.y + arrow.height / 2);
    m.t.frames(3);
    JAGE_CHECK(shown(child) == nullptr);
    s.select({child}, child);
    m.t.frames(3);
    float w[3];
    ed::entity_position(s, *s.active()->doc, child, w);
    m.click(m.t.screen(w));
    JAGE_CHECK(s.primary() == child && shown(child) == nullptr);
    m.press("reveal");
    JAGE_CHECK(shown(child) != nullptr);
    // the Hierarchy's menu is the same list
    const jage::ui::Element* line = shown(child);
    if (line == nullptr) return;
    m.click({line->box().world.x + 60, line->box().world.y + line->box().world.height / 2});
    for (const char* name : {"rename", "duplicate", "copy", "paste", "delete", "focus", "hide", "isolate", "lock", "create", "prefab", "drop", "align", "material", "properties"}) JAGE_CHECK(m.row(name) != nullptr);
    m.press("prefab");
    JAGE_CHECK(m.row("prefab.create") != nullptr && m.row("prefab.replace") != nullptr);
    m.close();
    // of several selected ones the clicked one leads
    s.select({parent, child}, parent);
    m.t.frames(3);
    line = shown(child);
    JAGE_CHECK(line != nullptr);
    if (line != nullptr) m.click({line->box().world.x + 60, line->box().world.y + line->box().world.height / 2});
    JAGE_CHECK(m.open() && s.selection().size() == 2 && s.primary() == child);
}

// Colliders draw for the selected object alone until the bar's Helpers menu says all or none; a kind switched off stays away.
JAGE_TEST(viewport, helper_wires_show_for_the_selected_objects_for_all_or_none) {
    if (!jage::test::require_native_backend("helper wires in the scene view")) return;
    Placing t("editor-viewport-helpers");
    if (!t.ok) return;
    const sc::LocalId own = t.props[0], other = t.props[4];
    for (const sc::LocalId id : {own, other}) {
        t.s.select({id}, id);
        JAGE_CHECK(t.s.run("component.add", obj({{"type", j::Value("Collider")}, {"value", json(R"({"shape": "Box", "size": [2.0, 2.0, 2.0]})")}})).ok);
    }
    t.s.select({own}, own);
    t.frames(3);
    std::string error;
    const auto picture = [&] { std::vector<std::uint8_t> rgba; t.frames(3); JAGE_CHECK(t.app->screenshot(rgba, error)); for (int i = 0; i < 400 && ed::scene_view(t.s).stale(); ++i) JAGE_CHECK(ed::scene_view(t.s).render_now(error)); JAGE_CHECK(!ed::scene_view(t.s).stale() && t.app->screenshot(rgba, error)); return rgba; };
    const auto press = [&](std::string_view name) {
        const jage::ui::Element* e = t.app->main_window().doc->root().find(name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const jage::ui::Rect r = e->box().world;
        t.send(p::EventType::MouseMove, r.x + r.width / 2, r.y + r.height / 2);
        t.send(p::EventType::MouseDown, r.x + r.width / 2, r.y + r.height / 2);
        t.send(p::EventType::MouseUp, r.x + r.width / 2, r.y + r.height / 2);
        t.frames(1);
    };
    const auto choose = [&](std::string_view row) { press("scene-helpers"); press("menu-item-view.helpers:" + std::string(row)); t.send(p::EventType::MouseMove, 2, 790); };
    JAGE_CHECK(t.s.helpers.show == ed::HelperShow::Selected && !ed::helper_kind_on(t.s, ed::HelperKind::Chunks));
    (void)picture();  // settled, so that nothing but the wires changes
    const std::vector<std::uint8_t> selected = picture();
    choose("None");
    const std::vector<std::uint8_t> none = picture();
    choose("All");
    const std::vector<std::uint8_t> all = picture();
    // the pixels that differ from no wires at all around an object
    const auto wires = [&](const std::vector<std::uint8_t>& rgba, sc::LocalId id) {
        const std::array<float, 3> at = t.position(id);
        const std::array<float, 2> c = t.screen(at.data());
        std::size_t n = 0;
        for (int y = static_cast<int>(c[1]) - 30; y < static_cast<int>(c[1]) + 30; ++y)
            for (int x = static_cast<int>(c[0]) - 30; x < static_cast<int>(c[0]) + 30; ++x) { const std::size_t i = (static_cast<std::size_t>(y) * 1280 + static_cast<std::size_t>(x)) * 4; for (std::size_t k = 0; k < 3; ++k) if (std::abs(rgba[i + k] - none[i + k]) > 12) { ++n; break; } }
        return n;
    };
    std::printf("    wire pixels of the selected and the other collider: %zu %zu by default, %zu %zu with All\n", wires(selected, own), wires(selected, other), wires(all, own), wires(all, other));
    JAGE_CHECK(none.size() == std::size_t{1280} * 800 * 4 && wires(selected, own) > 40 && wires(selected, other) == 0 && wires(all, own) > 40 && wires(all, other) > 40);
    choose("Colliders");
    const std::vector<std::uint8_t> off = picture();
    JAGE_CHECK(t.s.helpers.show == ed::HelperShow::All && wires(off, own) == 0 && wires(off, other) == 0);
    choose("Selected");
    const std::vector<std::uint8_t> sel_off = picture();
    JAGE_CHECK(t.s.helpers.show == ed::HelperShow::Selected && wires(sel_off, own) == 0 && wires(sel_off, other) == 0);
    // the marker of the empty draws and picks in all three settings
    const std::array<float, 3> spawn = t.position(t.f.empty);
    const std::array<float, 2> m = t.screen(spawn.data());
    const std::size_t i = (static_cast<std::size_t>(m[1]) * 1280 + static_cast<std::size_t>(m[0])) * 4;
    for (const std::vector<std::uint8_t>* rgba : {&selected, &none, &all}) JAGE_CHECK((*rgba)[i + 2] > 200 && (*rgba)[i + 2] > (*rgba)[i] + 60);
    for (const std::string_view mode : {"Selected", "None", "All"}) {
        choose(mode);
        t.s.select({own}, own);
        t.frames(2);
        t.send(p::EventType::MouseMove, m[0], m[1]);
        t.send(p::EventType::MouseDown, m[0], m[1]);
        t.send(p::EventType::MouseUp, m[0], m[1]);
        t.frames(1);
        JAGE_CHECK(t.s.primary() == t.f.empty);
    }
    // kept with the project
    JAGE_CHECK(t.s.save_preferences(error));
    t.s.helpers = ed::Helpers{};
    JAGE_CHECK(t.s.load_preferences() && t.s.helpers.show == ed::HelperShow::All && !ed::helper_kind_on(t.s, ed::HelperKind::Colliders) && ed::helper_kind_on(t.s, ed::HelperKind::Splines));
    JAGE_CHECK(!t.s.run("view.helpers", obj({{"show", j::Value("some")}})).ok && !t.s.run("view.helpers", obj({{"kind", j::Value("fog")}})).ok && !t.s.run("view.helpers", obj({{"on", j::Value(true)}})).ok);
}

// The steps beside the snap button, moves that count from the drag's start or land on the world grid, and Snap to Grid.
JAGE_TEST(viewport, moves_snap_by_the_toolbars_step_from_the_start_or_onto_the_world_grid) {
    if (!jage::test::require_native_backend("grid snapping in the scene view")) return;
    Placing t("editor-viewport-grid");
    if (!t.ok) return;
    const auto place = [&](double x) { JAGE_CHECK(t.s.run("property.set", obj({{"id", j::Value(t.f.green.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.5), j::Value(0.0)})}})).ok); t.frames(2); };
    t.s.select({t.f.green}, t.f.green);
    JAGE_CHECK(t.s.run("tool.move").ok && t.s.run("view.snap", obj({{"enabled", j::Value(true)}})).ok);
    place(0.1);
    // the step typed into its field
    jage::ui::Element* step = t.app->main_window().doc->root().find("snap-move");
    JAGE_CHECK(step != nullptr && step->text() == "0.25");
    if (step == nullptr) return;
    step->set_text("0.5");
    step->on_change(*step);
    t.frames(1);
    JAGE_CHECK(t.s.snap.move == 0.5f);
    // the x arrow dragged about 1.2 m to the right through window events
    const auto drag_x = [&] {
        const jage::ui::Rect r = t.app->main_window().doc->root().find("viewport-canvas")->box().world;
        const ed::GizmoFrame f = ed::gizmo_frame(t.s, r.width, r.height);
        JAGE_CHECK(f.valid);
        const std::array<float, 3> at = t.position(t.f.green);
        const float from[3] = {at[0] + f.size * 0.7f, at[1], at[2]}, to[3] = {from[0] + 1.2f, at[1], at[2]};
        const std::array<float, 2> a = t.screen(from), b = t.screen(to);
        t.send(p::EventType::MouseDown, a[0], a[1]);
        t.send(p::EventType::MouseMove, (a[0] + b[0]) / 2, (a[1] + b[1]) / 2);
        t.send(p::EventType::MouseMove, b[0], b[1]);
        t.send(p::EventType::MouseUp, b[0], b[1]);
        return t.position(t.f.green)[0];
    };
    const float relative = drag_x();
    place(0.1);
    JAGE_CHECK(t.s.run("view.snap", obj({{"world", j::Value(true)}})).ok);
    t.frames(1);
    const float world = drag_x();
    std::printf("    from 0.1 m by steps of 0.5 m: %.4f counted from the start, %.4f on the world grid\n", static_cast<double>(relative), static_cast<double>(world));
    JAGE_CHECK(std::fabs(relative - 1.1f) < 1e-4f && std::fabs(world - 1.5f) < 1e-4f);
    // Snap to Grid: every selected object to its nearest grid point, one undo step
    place(0.1);
    t.s.select({t.f.green, t.f.red}, t.f.green);
    const std::array<float, 3> red = t.position(t.f.red);
    JAGE_CHECK(t.s.run("transform.move", obj({{"x", j::Value(0.2)}, {"y", j::Value(0.1)}, {"z", j::Value(-0.3)}})).ok && t.s.run("transform.snap").ok);
    JAGE_CHECK((t.position(t.f.green) == std::array<float, 3>{0.5f, 0.5f, -0.5f}) && (t.position(t.f.red) == std::array<float, 3>{-1.5f, 0.5f, -0.5f}));
    JAGE_CHECK(t.s.run("edit.undo").ok && t.s.run("edit.undo").ok && t.position(t.f.red) == red);
    // kept with the project
    std::string error;
    JAGE_CHECK(t.s.save_preferences(error));
    t.s.snap = ed::Session::Snap{};
    JAGE_CHECK(t.s.load_preferences() && t.s.snap.enabled && t.s.snap.world && t.s.snap.move == 0.5f);
}

// V held: the selection's vertex by the pointer goes onto the vertex under the pointer, so two pieces join without a gap.
JAGE_TEST(viewport, a_vertex_drag_with_v_joins_two_boxes_without_a_gap) {
    if (!jage::test::require_native_backend("vertex snapping in the scene view")) return;
    Placing t("editor-viewport-vertex");
    if (!t.ok) return;
    t.s.select({t.f.green}, t.f.green);
    t.frames(2);
    const auto key = [&](p::EventType type) { p::Event e; e.type = type; e.key = p::Key::V; t.app->handle_event(e); t.frames(1); };
    const auto drag = [&](const float from[3], const float to[3]) {
        const std::array<float, 2> a = t.screen(from), b = t.screen(to);
        key(p::EventType::KeyDown);
        t.send(p::EventType::MouseMove, a[0] + 2, a[1] + 1);
        t.send(p::EventType::MouseDown, a[0] + 2, a[1] + 1);
        t.send(p::EventType::MouseMove, (a[0] + b[0]) / 2, (a[1] + b[1]) / 2);
        t.send(p::EventType::MouseMove, b[0] + 3, b[1] - 2);
        t.send(p::EventType::MouseUp, b[0] + 3, b[1] - 2);
        key(p::EventType::KeyUp);
    };
    // the green box's upper front left corner onto the red box's upper front right one
    const float own[3] = {-0.5f, 1, 0.5f}, other[3] = {-1, 1, 0.5f};
    drag(own, other);
    std::array<float, 3> at = t.position(t.f.green);
    std::printf("    the boxes' faces are %.6f m apart\n", static_cast<double>(at[0] - 0.5f + 1));
    JAGE_CHECK(std::fabs(at[0] + 0.5f) < 1e-6f && std::fabs(at[1] - 0.5f) < 1e-6f && std::fabs(at[2]) < 1e-6f);
    JAGE_CHECK(!ed::scene_view(t.s).vertex_snap && t.s.run("edit.undo").ok && t.position(t.f.green)[0] == 0.0f);
    // onto a greybox's corner
    const float block[3] = {-3.5f, 1, -3.5f};
    drag(own, block);
    at = t.position(t.f.green);
    JAGE_CHECK(std::fabs(at[0] + 3) < 1e-6f && std::fabs(at[1] - 0.5f) < 1e-6f && std::fabs(at[2] + 4) < 1e-6f);
}

// Under Auto below 1:1 with keeps_both_sets(), the Scene View keeps both its moving and 1:1 graph target sets pooled across move and rest.
JAGE_TEST(viewport, two_scale_sets_stay_pooled_across_move_and_rest) {
    if (!jage::test::require_native_backend("editor viewport two-scale pooling")) return;
    struct TextureCountDevice final : jage::rhi::Device {
        std::unique_ptr<Device> inner;
        std::uint64_t graph_textures_created = 0;
        bool track = false;
        explicit TextureCountDevice(std::unique_ptr<Device> d) : inner(std::move(d)) {}
        const jage::rhi::Capabilities& capabilities() const noexcept override { return inner->capabilities(); }
        bool validation() const noexcept override { return inner->validation(); }
        bool supports_format(jage::rhi::Format f, std::uint32_t u) const noexcept override { return inner->supports_format(f, u); }
        void begin_frame() override { inner->begin_frame(); }
        void end_frame() override { inner->end_frame(); }
        void reclaim_deferred() override { inner->reclaim_deferred(); }
        std::uint64_t frame_index() const noexcept override { return inner->frame_index(); }
        std::uint32_t frames_in_flight() const noexcept override { return inner->frames_in_flight(); }
        jage::rhi::FrameStats frame_stats() const noexcept override { return inner->frame_stats(); }
        jage::rhi::BufferHandle create_buffer(const jage::rhi::BufferDesc& d, std::span<const std::uint8_t> i) override { return inner->create_buffer(d, i); }
        jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> i) override {
            // Renderer-owned temporal history resizes on scale switches; the render graph's two pooled target sets must not recreate.
            if (track && d.name != "contact-shadows-main" && d.name != "contact-shadows-local" && d.name != "contact-shadows-still" && d.name != "contact-shadows-still-local" &&
                !d.name.starts_with("reflections") && !d.name.starts_with("lit-history")) {
                ++graph_textures_created;
                std::printf("      recreated graph texture: %.*s (%ux%u)\n", static_cast<int>(d.name.size()), d.name.data(), d.width, d.height);
            }
            return inner->create_texture(d, i);
        }
        bool clear_at_creation(jage::rhi::TextureHandle t, jage::rhi::ResourceState a) override { return inner->clear_at_creation(t, a); }
        jage::rhi::SamplerHandle create_sampler(const jage::rhi::SamplerDesc& d) override { return inner->create_sampler(d); }
        std::unique_ptr<jage::rhi::ShaderObject> create_shader(const jage::rhi::ShaderDesc& d) override { return inner->create_shader(d); }
        jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override { return inner->create_graphics_pipeline(d); }
        jage::rhi::PipelineHandle create_compute_pipeline(const jage::rhi::ComputePipelineDesc& d) override { return inner->create_compute_pipeline(d); }
        void keep_ahead(jage::rhi::PipelineHandle h) override { inner->keep_ahead(h); }
        void keep_ahead(const jage::rhi::ShaderDesc& d, std::unique_ptr<jage::rhi::ShaderObject> sh) override { inner->keep_ahead(d, std::move(sh)); }
        std::size_t kept_ahead() const noexcept override { return inner->kept_ahead(); }
        jage::rhi::QueryPoolHandle create_query_pool(std::uint32_t n) override { return inner->create_query_pool(n); }
        void destroy(jage::rhi::BufferHandle h) override { inner->destroy(h); }
        void destroy(jage::rhi::TextureHandle h) override { inner->destroy(h); }
        void destroy(jage::rhi::SamplerHandle h) override { inner->destroy(h); }
        void destroy(jage::rhi::PipelineHandle h) override { inner->destroy(h); }
        void destroy(jage::rhi::QueryPoolHandle h) override { inner->destroy(h); }
        bool alive(jage::rhi::BufferHandle h) const noexcept override { return inner->alive(h); }
        bool alive(jage::rhi::TextureHandle h) const noexcept override { return inner->alive(h); }
        bool alive(jage::rhi::SamplerHandle h) const noexcept override { return inner->alive(h); }
        bool alive(jage::rhi::PipelineHandle h) const noexcept override { return inner->alive(h); }
        std::uint32_t bindless_index(jage::rhi::BufferHandle h) const noexcept override { return inner->bindless_index(h); }
        std::uint32_t bindless_index(jage::rhi::TextureHandle h) const noexcept override { return inner->bindless_index(h); }
        std::uint32_t bindless_index(jage::rhi::SamplerHandle h) const noexcept override { return inner->bindless_index(h); }
        std::uint32_t bindless_alias(std::uint32_t idx, std::uint32_t w) override { return inner->bindless_alias(idx, w); }
        std::uint32_t bindless_alias_again(std::uint32_t idx, std::uint32_t w) override { return inner->bindless_alias_again(idx, w); }
        void bindless_unalias(std::uint32_t a) override { inner->bindless_unalias(a); }
        void bindless_window_release(std::uint32_t w) override { inner->bindless_window_release(w); }
        std::uint32_t bindless_free(std::uint32_t w) const noexcept override { return inner->bindless_free(w); }
        bool rebind_bindless(std::uint32_t idx, jage::rhi::TextureHandle to) override { return inner->rebind_bindless(idx, to); }
        jage::rhi::TextureDesc texture_desc(jage::rhi::TextureHandle h) const noexcept override { return inner->texture_desc(h); }
        std::uint64_t buffer_size(jage::rhi::BufferHandle h) const noexcept override { return inner->buffer_size(h); }
        void* map(jage::rhi::BufferHandle h) override { return inner->map(h); }
        void unmap(jage::rhi::BufferHandle h) override { inner->unmap(h); }
        jage::rhi::CommandList* create_command_list(jage::rhi::QueueType q, std::string_view n) override { return inner->create_command_list(q, n); }
        void destroy_command_list(jage::rhi::CommandList* l) override { inner->destroy_command_list(l); }
        std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> l) override { return inner->submit(q, l); }
        std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return inner->completed_value(q); }
        std::uint64_t submitted_value(jage::rhi::QueueType q) const noexcept override { return inner->submitted_value(q); }
        void wait(jage::rhi::QueueType q, std::uint64_t v) override { inner->wait(q, v); }
        void queue_wait(jage::rhi::QueueType a, jage::rhi::QueueType b, std::uint64_t v) override { inner->queue_wait(a, b, v); }
        void wait_idle() override { inner->wait_idle(); }
        std::uint64_t gpu_errors() const noexcept override { return inner->gpu_errors(); }
        std::string lost_reason() const override { return inner->lost_reason(); }
        std::uint64_t gpu_recovery_errors() const noexcept override { return inner->gpu_recovery_errors(); }
        std::uint64_t refused_submits() const noexcept override { return inner->refused_submits(); }
        jage::rhi::TimelineObjects timeline_objects() const override { return inner->timeline_objects(); }
        std::vector<jage::rhi::MemoryUse> memory_by_name() const override { return inner->memory_by_name(); }
        void set_frame_gpu_span_enabled(bool on) noexcept override { inner->set_frame_gpu_span_enabled(on); }
        bool frame_gpu_span(std::uint64_t f, std::uint64_t& ns) const override { return inner->frame_gpu_span(f, ns); }
        bool resolve_timestamps(jage::rhi::QueryPoolHandle qp, std::span<std::uint64_t> o) override { return inner->resolve_timestamps(qp, o); }
        jage::rhi::SwapchainHandle create_swapchain(const jage::rhi::SwapchainDesc& d) override { return inner->create_swapchain(d); }
        void resize_swapchain(jage::rhi::SwapchainHandle sc, std::uint32_t w, std::uint32_t h) override { inner->resize_swapchain(sc, w, h); }
        void set_vsync_count(jage::rhi::SwapchainHandle sc, std::uint32_t c) override { inner->set_vsync_count(sc, c); }
        std::uint32_t vsync_count(jage::rhi::SwapchainHandle sc) const noexcept override { return inner->vsync_count(sc); }
        void destroy_swapchain(jage::rhi::SwapchainHandle sc) override { inner->destroy_swapchain(sc); }
        jage::rhi::TextureHandle acquire_image(jage::rhi::SwapchainHandle sc) override { return inner->acquire_image(sc); }
        std::uint32_t swapchain_quarter_turns(jage::rhi::SwapchainHandle sc) const noexcept override { return inner->swapchain_quarter_turns(sc); }
        void present(jage::rhi::SwapchainHandle sc) override { inner->present(sc); }
        std::string pipeline_cache_directory() const override { return inner->pipeline_cache_directory(); }
        void pipeline_cache_flush() override { inner->pipeline_cache_flush(); }
    };
    const Fixture f = make_project("editor-viewport-two-sets");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    s.view_scale = 0;
    jage::rhi::DeviceDesc dd;
    std::unique_ptr<jage::rhi::Device> native = jage::test::create_native_device(dd, "viewport two-scale pooling");
    if (native == nullptr) { (void)p::remove_directory(f.dir); return; }
    TextureCountDevice dev(std::move(native));
    ed::SceneView& sv = ed::scene_view(s);
    sv.use_device(&dev);
    sv.set_clipmap_tier(0);
    sv.set_reflections_tier(0);  // the sets are what is counted, not a history that still gathers
    sv.set_sun_visibility(1);  // its target is the renderer's own and stays with the sets
    sv.set_size(4096, 2304);
    JAGE_CHECK(sv.render_now(error, true));
    if (!sv.keeps_both_sets() || sv.moving_scale() >= 1.0f) {
        std::printf("    device keeps_both_sets=%d moving_scale=%.3f: skipped\n", sv.keeps_both_sets() ? 1 : 0, static_cast<double>(sv.moving_scale()));
        ed::release_scene_view(s);
        dev.wait_idle();
        (void)p::remove_directory(f.dir);
        return;
    }
    // a synthetic 20 ms measure after each frame keeps Auto's step and the resting 1:1 bound off the device's speed
    const auto frame = [&] {
        dev.begin_frame();
        JAGE_CHECK(sv.render_in_frame(error));
        dev.end_frame();
        sv.auto_scale_frame(20);
    };
    const auto converge = [&] {
        for (int i = 0; i < 60 && sv.stale(); ++i) frame();
        JAGE_CHECK(!sv.stale());
    };
    // the frame that moves draws at the moving scale; frames converging after it go 1:1 once the camera stood for kSharpAfterNs
    const auto move = [&] {
        s.camera.yaw += 0.05f;
        frame();
        const float scale = sv.stats().render_scale;
        converge();
        return scale;
    };
    // First cycle populates both the moving-scale set and the 1:1 resting set in the graph's pool.
    const float moving_scale = move();
    JAGE_CHECK(moving_scale < 1.0f && moving_scale == sv.moving_scale());
    p::sleep_ns(ed::kSharpAfterNs + 50'000'000);
    converge();
    JAGE_CHECK(sv.stats().render_scale == 1.0f);
    JAGE_CHECK(move() < 1.0f);
    // Second cycle (rest -> 1:1 -> move): zero render-graph target textures recreated across both transitions.
    dev.track = true;
    p::sleep_ns(ed::kSharpAfterNs + 50'000'000);
    converge();
    const float rest_scale2 = sv.stats().render_scale;
    const float move_scale2 = move();
    dev.track = false;
    std::printf("    two-scale pooling (4096x2304): moving=%.3f rest=%.3f move2=%.3f graph_textures_created=%llu\n",
                static_cast<double>(moving_scale), static_cast<double>(rest_scale2), static_cast<double>(move_scale2),
                static_cast<unsigned long long>(dev.graph_textures_created));
    JAGE_CHECK(rest_scale2 == 1.0f && move_scale2 == moving_scale);
    JAGE_CHECK(dev.graph_textures_created == 0 && sv.renderer()->stats().sun_visibility);
    ed::release_scene_view(s);
    dev.wait_idle();
    (void)p::remove_directory(f.dir);
}

// Bug: Auto added the passes' times up, so a pass that waited for the frame before made a frame of 25 ms one of 35 and the moving view lost pixels it had time for.
JAGE_TEST(viewport, auto_scale_takes_a_frames_own_gpu_time_and_not_what_its_passes_waited) {
    const Fixture f = make_project("editor-viewport-own-time");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.view_scale = 0;
    ed::SceneView& sv = ed::scene_view(s);
    sv.set_size(kW, kH);
    const auto frames = [&](double waits_ms, double works_ms) {
        jage::rendergraph::FrameData d;
        const auto ns = [](double ms) { return static_cast<std::uint64_t>(ms * 1e6); };
        d.passes.resize(2);
        d.passes[0].gpu_ns = ns(waits_ms + 1);
        d.passes[0].beside_ns = ns(waits_ms);
        d.passes[1].gpu_ns = ns(works_ms - 1);
        d.gpu_own_ns = ns(works_ms);
        for (std::uint32_t i = 0; i < ed::kAutoSlowFrames; ++i) sv.auto_scale_frame(ed::scene_gpu_ms(d));
        return sv.moving_scale();
    };
    JAGE_CHECK(frames(10, 25) == 1.0f);
    JAGE_CHECK(std::fabs(frames(10, 40) - ed::kAutoStep) < 1e-4f);  // over the bound without the wait too
    ed::release_scene_view(s);
    (void)p::remove_directory(f.dir);
}

// Play From Scene View: the main camera stands at the view, the game reads the pose, Stop gives the unsaved edit back and Play starts as authored.
JAGE_TEST(play_from_view, play_starts_at_the_scene_views_camera_and_stop_keeps_the_edits) {
    const Fixture f = make_project("editor-play-from-view");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(3.0)}, {"y", j::Value(2.0)}, {"z", j::Value(-5.0)}, {"yaw", j::Value(0.7)}, {"pitch", j::Value(-0.3)}, {"fov", j::Value(55.0)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.red.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[9.0, 0.5, 0.0]")}})).ok);
    const std::uint64_t sequence = s.active()->undo->sequence();
    const auto stands = [&](const sc::LocalToWorld& at) {
        const float cy = std::cos(s.camera.yaw), sy = std::sin(s.camera.yaw), cp = std::cos(s.camera.pitch), sp = std::sin(s.camera.pitch);
        const auto p = at.position(), d = at.forward();
        return std::hypot(p.x - 3, p.y - 2, p.z + 5) < 1e-3f && std::hypot(d.x - sy * cp, d.y - sp, d.z + cy * cp) < 1e-3f;
    };
    const auto camera = [&] { return *s.world()->get_read<sc::LocalToWorld>(jage::renderer::main_camera(*s.world())); };
    JAGE_CHECK(s.run("play.from_view").ok && s.playing() && stands(camera()));
    const auto app = [](std::uint32_t what) { return jage::scripting::api().app_get(what); };
    JAGE_CHECK(app(JAGE_APP_START_POSE) == 1 && std::fabs(std::bit_cast<double>(app(JAGE_APP_START_Z)) + 5) < 1e-6 && std::bit_cast<double>(app(JAGE_APP_START_FOV)) == 55 && std::fabs(std::bit_cast<double>(app(JAGE_APP_START_YAW)) - 0.7) < 1e-6);
    JAGE_CHECK(s.run("play.stop").ok && app(JAGE_APP_START_POSE) == 0 && s.active()->undo->sequence() == sequence && s.has_unsaved_changes());
    JAGE_CHECK(s.run("play.start").ok && app(JAGE_APP_START_POSE) == 0);
    s.tick(1.0f / 60);
    JAGE_CHECK(!stands(camera()));
    s.stop();

    // at a point: the camera stands at eye height over it, looking the view's way, level
    JAGE_CHECK(!s.run("play.from_view", obj({{"position", json("[1, 2]")}})).ok && !s.playing());
    JAGE_CHECK(s.run("play.from_view", obj({{"position", json("[4.0, 1.0, -2.0]")}})).ok && s.playing());
    s.tick(1.0f / 60);
    const auto over = camera().position();
    JAGE_CHECK(std::hypot(over.x - 4, over.y - 2.7f, over.z + 2) < 1e-3f && std::fabs(camera().forward().y) < 1e-3f);
    JAGE_CHECK(app(JAGE_APP_START_GROUND) == 1 && std::fabs(std::bit_cast<double>(app(JAGE_APP_START_GROUND_Y)) - 1) < 1e-6);
    s.stop();

    // over the void a camera alone just hangs there; what walks or streams is told so in the view
    const auto starts = [&] { JAGE_CHECK(s.run("play.from_view").ok); s.tick(1.0f / 60); const bool there = stands(camera()); s.stop(); return there; };
    JAGE_CHECK(starts() && s.unmoved_count == 0);
    // nor does a roof above draw it up: only terrain does
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.empty.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[3.0, 8.0, -5.0]")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.empty.str())}, {"type", j::Value("Collider")}})).ok && starts() && s.unmoved_count == 0);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.empty.str())}, {"type", j::Value("StreamingSource")}})).ok && starts());
    JAGE_CHECK(s.unmoved_count == 1 && s.unmoved.find("No ground") != std::string::npos);
}

// A camera on a character: the character stands on the ground below the view, upright, looking its way; without ground it stays in the air.
JAGE_TEST(play_from_view, a_character_starts_on_the_ground_below_the_view) {
    jage::ecs::World w;
    const auto body = w.create<sc::Transform, jage::physics::CharacterMotor>(), head = w.create<sc::Transform, jage::renderer::Camera>();
    w.get<sc::Transform>(body)->position = {40, 0, 0};
    w.get<sc::Transform>(head)->position = {0, 1.6f, 0.4f};
    w.get<jage::renderer::Camera>(head)->main = true;
    JAGE_CHECK(jage::ecs::set_parent(w, head, body));
    const auto slab = [&](float y) {
        const auto e = w.create<sc::Transform, jage::physics::Collider>();
        w.get<sc::Transform>(e)->position = {0, y - 0.5f, 0};
        w.get<jage::physics::Collider>(e)->size = {40, 1, 40};
    };
    ed::PlayStart from;
    from.view.x = 3; from.view.y = 12; from.view.z = -5; from.view.yaw = 0.7f; from.view.pitch = -0.4f;
    const auto feet = [&] { return w.get_read<sc::LocalToWorld>(body)->position(); };
    const auto app = [](std::uint32_t what) { return jage::scripting::api().app_get(what); };
    bool grounded = false;
    const auto start = [&](float y) {
        ed::place_play_start(w, from);
        grounded = ed::ground_play_start(w, from);
        const auto at = feet();
        const auto* m = w.get_read<sc::LocalToWorld>(body);
        std::printf("    feet at %.3f %.3f %.3f\n", static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z));
        return std::hypot(at.x - 3, at.y - y, at.z + 5) < 2e-3f && m->up().y > 0.9999f && std::fabs(m->forward().x - std::sin(0.7f)) < 1e-3f;
    };
    // nothing below: the camera's height, in the air
    JAGE_CHECK(start(12 - 1.6f) && app(JAGE_APP_START_GROUND) == 0 && !grounded);
    slab(2);
    JAGE_CHECK(start(2) && app(JAGE_APP_START_GROUND) == 1 && std::fabs(std::bit_cast<double>(app(JAGE_APP_START_GROUND_Y)) - 2) < 1e-3);
    // a click on the lower floor starts there, not on the upper one
    slab(5);
    JAGE_CHECK(start(5));
    // a cellar: its floor wins over what lies above; below every floor: up onto the nearest
    from.view.y = 3.5f;
    JAGE_CHECK(start(2) && grounded);
    from.view.y = -30;
    JAGE_CHECK(start(2) && grounded && std::fabs(std::bit_cast<double>(app(JAGE_APP_START_Y)) - 3.7) < 1e-3);
    from.point = {3, 2, -5};
    JAGE_CHECK(start(2));
    jage::scripting::bindings::set_start_pose({});
}

// The project's shader globals in the Scene view: the graph's default, the file's value by command and from the disk, and none again.
JAGE_TEST(shader_globals, the_scene_view_draws_with_the_values_of_the_projects_file) {
    if (!jage::test::require_native_backend("the scene view's shader globals")) return;
    namespace sg = jage::shadergraph;
    const Fixture f = make_project("editor-shader-globals");
    std::string error, property, node, block;
    sg::Graph g = sg::new_graph("tint", sg::TargetMaterial::Unlit);
    JAGE_CHECK(sg::add_property(g, "vector4", "Tint", "_TestTint", property, error) && sg::set_property(g, property, "declaration", j::Value("global"), error));
    JAGE_CHECK(sg::set_property(g, property, "value", json("[0.0, 1.0, 0.0, 1.0]"), error));
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, obj({{"property", j::Value(property)}}), node, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") block = b;
    JAGE_CHECK(sg::connect(g, node, 0, block, 0, error) && sg::save_graph(p::join(f.dir, "assets/tint.shadergraph.json"), g, error));
    JAGE_CHECK(p::write_text(p::join(f.dir, "assets/tint.material.json"), R"({"format": "jage-material", "version": 1, "name": "tint", "shader": "ShaderGraph", "graph": "tint.shadergraph.json"})"));
    std::string id;
    {
        a::Database db(f.dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) if (r.path == "tint.material.json") id = r.id.str();
        JAGE_CHECK(db.save() && !id.empty());
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
        doc.find(f.green)->components.at("MeshRenderer").set("material", j::Value(id));
        JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    double x = 0, y = 0;
    pixel_of(s, 0, 0.5f, 0.5f, x, y);
    const auto colour = [&] {
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        std::vector<std::uint8_t> px;
        JAGE_CHECK(view.read_display(px, error));
        const std::uint8_t* c = &px[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4];
        return std::array<int, 3>{c[0], c[1], c[2]};
    };
    const auto shows = [&](int channel) { const auto c = colour(); return c[static_cast<std::size_t>(channel)] > c[static_cast<std::size_t>((channel + 1) % 3)] + 80 && c[static_cast<std::size_t>(channel)] > c[static_cast<std::size_t>((channel + 2) % 3)] + 80; };
    JAGE_CHECK(shows(1) && s.run("shader_globals.list").value.find("globals")->as_object().empty());
    JAGE_CHECK(s.run("shader_globals.set", obj({{"name", j::Value("_TestTint")}, {"value", json(R"({"vector": [1.0, 0.0, 0.0, 1.0]})")}})).ok && view.stale() && shows(0));
    // another program writes the file: a wrong entry leaves the others in force
    JAGE_CHECK(p::write_text(p::join(f.dir, "shader-globals.json"), R"({"format": "jage-shader-globals", "version": 1, "globals": {"_Bad": {"vector": [1]}, "_TestTint": {"vector": [0.0, 0.0, 1.0, 1.0]}}})"));
    p::sleep_ns(600'000'000);
    s.tick(0.016f);
    JAGE_CHECK(view.stale() && shows(2) && !s.run("shader_globals.clear", obj({{"name", j::Value("_TestTint")}})).ok);
    JAGE_CHECK(p::write_text(p::join(f.dir, "shader-globals.json"), R"({"format": "jage-shader-globals", "version": 1, "globals": {"_TestTint": {"vector": [0.0, 0.0, 1.0, 1.0]}}})"));
    JAGE_CHECK(s.run("shader_globals.clear", obj({{"name", j::Value("_TestTint")}})).ok && shows(1) && !s.has_unsaved_changes());

    // a command changes its entry alone, and waits for no other writer of the project
    const std::string file = p::join(f.dir, "shader-globals.json");
    JAGE_CHECK(p::write_text(file, R"({"format": "jage-shader-globals", "note": "by hand", "version": 1, "globals": {"_Z": {"float": 0.3}, "_A": {"vector": [0.1, 0, 0, 1]}}})"));
    const j::Value one = json(R"({"float": 0.7})");
    JAGE_CHECK(s.run("shader_globals.set", obj({{"name", j::Value("_M")}, {"value", one}})).ok);
    std::string text;
    JAGE_CHECK(p::read_text(file, text));
    std::erase_if(text, [](char c) { return c == ' ' || c == '\n'; });
    JAGE_CHECK(text == R"({"format":"jage-shader-globals","note":"byhand","version":1,"globals":{"_Z":{"float":0.3},"_A":{"vector":[0.1,0,0,1]},"_M":{"float":0.7}}})");
    std::atomic<int> held{0};
    std::thread other([&] {
        sc::ProjectLock lock;
        std::string refusal;
        held = lock.acquire(f.dir, "another writer", refusal) ? 1 : -1;
        while (held == 1) p::sleep_ns(1'000'000);
    });
    while (held == 0) p::sleep_ns(1'000'000);
    const ed::CommandResult refused = s.run("shader_globals.set", obj({{"name", j::Value("_M")}, {"value", one}}));
    JAGE_CHECK(held == 1 && !refused.ok && refused.error.find("another writer") != std::string::npos);
    held = 2;
    other.join();
    JAGE_CHECK(s.run("shader_globals.clear", obj({{"name", j::Value("_M")}})).ok);

    // a name that stands twice has no one value to change
    JAGE_CHECK(p::write_text(file, R"({"format": "jage-shader-globals", "version": 1, "globals": {"_Z": {"float": 0.3}, "_Z": {"float": 0.4}}})"));
    const ed::CommandResult twice = s.run("shader_globals.set", obj({{"name", j::Value("_Z")}, {"value", one}}));
    JAGE_CHECK(!twice.ok && twice.error.find("_Z twice") != std::string::npos);
}

// Bug: align or surface switched off in the middle of a drag left the object turned, and the drag was two undo steps.
JAGE_TEST(viewport, align_switched_in_the_middle_of_a_surface_drag_counts_for_the_whole_drag) {
    if (!jage::test::require_native_backend("surface snapping in the scene view")) return;
    Placing t("editor-viewport-midway");
    if (!t.ok) return;
    t.s.select({t.f.green}, t.f.green);
    JAGE_CHECK(t.s.run("tool.move").ok);
    t.frames(2);
    const std::array<float, 3> home = t.position(t.f.green);
    const auto turn = [&] { return std::fabs(t.s.active()->doc->find(t.f.green)->components.at("Transform").find("rotation")->as_array()[2].as_double()); };
    const std::size_t steps = t.s.active()->undo->undo_count();
    const std::array<float, 2> from = t.screen(home.data()), over = t.screen(t.top);
    const auto align = [&](bool on) { JAGE_CHECK(t.s.run("view.snap", obj({{"surface", j::Value(true)}, {"align", j::Value(on)}})).ok); };
    align(true);
    t.send(p::EventType::MouseDown, from[0], from[1]);
    t.send(p::EventType::MouseMove, over[0], over[1]);
    for (int i = 0; i < 2000 && ed::drag_pending(t.s); ++i) { JAGE_CHECK(ed::scene_view(t.s).render_now(t.error)); t.frames(1); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    t.send(p::EventType::MouseMove, over[0], over[1] + 1);
    const double aligned = turn();
    align(false);
    t.send(p::EventType::MouseMove, over[0], over[1]);
    const double upright = turn();
    align(true);
    t.send(p::EventType::MouseMove, over[0], over[1] + 1);
    const double again = turn();
    JAGE_CHECK(t.s.run("view.snap", obj({{"surface", j::Value(false)}, {"align", j::Value(false)}})).ok);
    t.send(p::EventType::MouseMove, over[0], over[1]);
    t.send(p::EventType::MouseUp, over[0], over[1]);
    std::printf("    turned %.4f aligned, %.4f upright, %.4f aligned again, %.4f without the surface, %zu steps\n", aligned, upright, again, turn(), t.s.active()->undo->undo_count() - steps);
    JAGE_CHECK(aligned > 0.1 && upright < 1e-6 && std::fabs(again - aligned) < 1e-3 && turn() < 1e-6);
    JAGE_CHECK(t.s.active()->undo->undo_count() == steps + 1 && t.s.run("edit.undo").ok && t.position(t.f.green) == home && turn() < 1e-6);
}

namespace {
// Three systems of a game in the Scene view: one lifts what is drawn, one casts a ray, one throws where the camera stands far out.
std::string look_source(const char* lift, const char* extra = "") {
    return std::string("using System.Collections.Generic;\nusing System.IO;\nusing Jage;\nusing Jage.Components;\n[assembly: Jage.Game(typeof(EditLook.Game))]\n[assembly: Jage.EditModeSetup(typeof(EditLook.Look))]\nnamespace EditLook {\n") +
           "public sealed class Game : IGame { public void Setup(GameSetup game) { game.Add(new Ray()); } }\n"
           "public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) { systems.Add(new Lift()); systems.Add(new Ray()); systems.Add(new Far()); } }\n"
           "public sealed class Lift : IChunkSystem {\n"
           "    public void Declare(SystemBuilder b) => b.Name(\"look-lift\").Group(SystemGroup.Presentation).Write<Transform>().With<MeshRenderer>();\n"
           "    private readonly Dictionary<ulong, float> _left = new Dictionary<ulong, float>(64);\n"
           "    public void Execute(ref SystemContext ctx, in Chunk chunk) {\n"
           "        var at = chunk.Read<Transform>();\n"
           "        for (int i = 0, rows = chunk.Count; i < rows; ++i) {\n"
           "            if (_left.TryGetValue(chunk.Entities[i].Id, out float y) && y == at[i].position.y) continue;\n"
           "            var to = chunk.Get<Transform>();\n"
           "            to[i].position.y += " + lift + " * Maths.Cos(0f) * TextFormat.Number(\"en\", 1L).Length;\n"
           "            _left[chunk.Entities[i].Id] = to[i].position.y;\n"
           "        }\n"
           "    }\n"
           "}\n"
           "public sealed class Ray : ISystem {\n"
           "    private float _last = float.NaN;\n"
           "    public void Declare(SystemBuilder b) => b.Name(\"look-ray\").Group(SystemGroup.Presentation).Order(1);\n"
           "    public void OnUpdate(ref SystemContext ctx) {\n"
           "        float now = Physics.Raycast(ctx.World, new Vec3(0, 20, 0), new Vec3(0, -1, 0), 50, out var hit) ? hit.Point.y : -1;\n"
           "        if (now != _last) Log.Info(\"look\", $\"ray {now:F2}\");\n"
           "        _last = now;\n"
           "    }\n"
           "}\n"
           "public sealed class Far : ISystem {\n"
           "    public void Declare(SystemBuilder b) => b.Name(\"look-far\").Group(SystemGroup.Presentation).Order(2);\n"
           "    public void OnUpdate(ref SystemContext ctx) { if (ctx.View.Position.x > 50) throw new System.InvalidOperationException(\"too far out\"); " + extra + " }\n"
           "}\n"
           "public static class Unreached { public static void Save() => File.WriteAllText(\"never.txt\", \"\"); }\n"
           "}\n";
}
std::size_t console_lines(const ed::Session& s, std::string_view text) {
    std::size_t n = 0;
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.find(text) != std::string::npos) n += e.count;
    return n;
}
}  // namespace

// The game's systems in the Scene view: what they write is in the picture and in no document, a fault ends one of them, a build takes the next.
JAGE_TEST(edit_systems, the_scene_view_runs_the_games_presentation_systems_and_keeps_the_document) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("editor-edit-systems");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), look_source("1f")));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("Collider")}})).ok && s.run("scene.save").ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto draw = [&] {
        ed::edit_systems(s).wait_checked();
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(!view.stale());
    };
    const auto green_at = [&](float height) {
        draw();
        double x = 0, y = 0;
        pixel_of(s, 0, height, 0.5f, x, y);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(view.read_display(px, error));
        const std::uint8_t* c = &px[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4];
        return c[1] > c[0] + 40 && c[1] > c[2] + 40;
    };
    const auto system = [&](std::string_view name, const char* key) {
        const ed::CommandResult listed = s.run("view.systems");  // the rows live in it
        for (const j::Value& row : listed.value.find("systems")->as_array()) if (row.find("name")->as_string() == name) return row.find(key)->as_string();
        return std::string("no such system");
    };
    JAGE_CHECK(green_at(0.5f) && !green_at(1.5f) && s.run("view.systems").value.find("state")->as_string() == "none");

    // the systems run; the document, its undo and its dirty flag stand
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    const std::uint64_t sequence = s.active()->undo->sequence();
    JAGE_CHECK(loaded.ok && green_at(1.5f) && !green_at(0.5f));
    std::printf("    systems: %s, %.3f ms\n", s.run("view.systems").value.find("state")->as_string().c_str(), s.run("view.systems").value.find("cpu_ms")->as_double());
    JAGE_CHECK(system("look-lift", "state") == "running" && system("look-ray", "state") == "running" && console_lines(s, "ray 1.00") == 1);
    JAGE_CHECK(s.active()->undo->sequence() == sequence && !s.has_unsaved_changes());
    const auto* mirrored = ed::edit_mirror(s).world()->get_read<sc::LocalToWorld>(ed::edit_mirror(s).entity(f.green));
    JAGE_CHECK(mirrored != nullptr && std::fabs(mirrored->position().y - 0.5f) < 1e-5f);

    // an edit meets the systems: the picture and the ray follow it, the ray at the new place only
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[0.0, 1.25, 0.0]")}})).ok);
    JAGE_CHECK(green_at(2.25f) && !green_at(1.2f) && console_lines(s, "ray 1.75") == 1);

    // a system that throws goes with one line, the others stay
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(60.0)}})).ok);
    draw();
    frame_boxes(s);
    JAGE_CHECK(green_at(2.25f) && system("look-far", "state") == "failed" && system("look-lift", "state") == "running");
    JAGE_CHECK(system("look-far", "reason").find("too far out") != std::string::npos && console_lines(s, "look-far is off in the Scene view") == 1);

    // another build takes over with the unsaved edit in place, the failed system runs again
    JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), look_source("0.5f")));
    const auto builds = [&] {
        const ed::CommandResult built = run_compile(s, "script.build");
        if (!built.ok) std::printf("    %s\n", built.error.c_str());
        return built.ok;
    };
    JAGE_CHECK(builds() && green_at(1.75f) && !green_at(2.5f) && s.has_unsaved_changes() && system("look-far", "state") == "running");

    // the switches: one system, all of them
    JAGE_CHECK(s.run("view.system", obj({{"name", j::Value("look-lift")}})).ok && green_at(1.0f) && system("look-lift", "state") == "off" && system("look-ray", "state") == "running");
    JAGE_CHECK(s.run("view.system", obj({{"name", j::Value("look-lift")}})).ok && green_at(1.95f));
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(false)}})).ok && green_at(1.0f) && !green_at(1.95f) && system("look-ray", "state") == "off");
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(true)}})).ok && green_at(1.95f));

    // a frame for a client without project code runs none of them, the next one of the person does
    const auto moved = [&] { JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.5)}})).ok); draw(); frame_boxes(s); };
    {
        ed::McpRoots closed;
        closed.no_code = true;
        const ed::McpRootsScope client(&closed);
        moved();
        JAGE_CHECK(green_at(1.0f) && !green_at(1.95f));
    }
    moved();
    JAGE_CHECK(green_at(1.95f));

    // Play gives the same ray the same answer
    const std::size_t rays = console_lines(s, "ray 1.75");
    JAGE_CHECK(s.run("play.start").ok);
    for (int i = 0; i < 5; ++i) s.tick(1.0f / 60);
    JAGE_CHECK(console_lines(s, "ray 1.75") == rays + 1 && s.run("play.stop").ok && s.has_unsaved_changes());

    // an engine call that changes the world ends its system; the code of a file write refuses the setup and names the way to it
    JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), look_source("0.5f", "ctx.World.Destroy(default);")) && builds() && green_at(1.95f));
    std::printf("    %s\n", system("look-far", "reason").c_str());
    JAGE_CHECK(system("look-far", "state") == "failed" && system("look-lift", "state") == "running");
    JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), look_source("0.5f", "Unreached.Save();")) && builds() && green_at(1.0f) && !green_at(1.95f));
    const std::string refused = s.run("view.systems").value.find("state")->as_string();
    std::printf("    %s\n", refused.c_str());
    JAGE_CHECK(refused.find("Unreached.Save") != std::string::npos && refused.find("WriteAllText") != std::string::npos && !p::exists(p::join(f.dir, "never.txt")));

    // threads and the other writers of files are named the same way
    const std::pair<const char*, const char*> kNamed[] = {
        {"kPage.Save(\"never.txt\"); } private static readonly System.Xml.Linq.XDocument kPage = new(); private static void Unused() {", "XDocument.Save"},
        {"System.IO.Compression.ZipFile.CreateFromDirectory(\".\", \"never.txt\");", "ZipFile.CreateFromDirectory"},
        {"System.Threading.Tasks.Task.CompletedTask.ContinueWith(_ => { });", "Task.ContinueWith"},
        {"Jobs.Schedule(new Nothing()); } private struct Nothing : IJob { public void Execute() { }", "Jobs.Schedule"},
        {"\n#pragma warning disable JAGE0001\n_ = Later(); } private static async System.Threading.Tasks.Task Later() { await System.Threading.Tasks.Task.Delay(1);", "await"},
    };
    for (const auto& [code, name] : kNamed) {
        JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), look_source("0.5f", code)) && builds());
        draw();
        const std::string why = s.run("view.systems").value.find("state")->as_string();
        std::printf("    %s\n", why.c_str());
        JAGE_CHECK(why.find(name) != std::string::npos && !view.stale());
    }
    s.shutdown();
}

namespace {
// One system per part of the runtime an Edit Mode system may use; each walks its part once and says so.
constexpr const char* kPathsSource = R"cs(using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Rendering;
[assembly: Jage.Game(typeof(EditPaths.Game))]
[assembly: Jage.EditModeSetup(typeof(EditPaths.Look))]
namespace EditPaths {
public sealed class Game : IGame { public void Setup(GameSetup game) { } }
[Component("EditShelf")]
public partial struct EditShelf { public Buffer<float> items; }
public sealed class Look : IEditModeSetup {
    public void Setup(EditModeSystems systems) {
        systems.Add(new MathsPath());
        systems.Add(new BuffersPath());
        systems.Add(new HashPath());
        systems.Add(new TextPath());
        systems.Add(new MaterialsPath());
        systems.Add(new TexturesPath());
        systems.Add(new MeshesPath());
        systems.Add(new CollidersPath());
    }
}
public abstract class Path : ISystem {
    private readonly string _name;
    private bool _walked;
    protected Path(string name) { _name = name; }
    public void Declare(SystemBuilder b) => b.Name(_name).Group(SystemGroup.Presentation);
    public void OnUpdate(ref SystemContext ctx) {
        if (_walked) return;
        _walked = true;
        Walk(ctx.World);
        Log.Info("paths", $"{_name} walked");
    }
    protected abstract void Walk(World world);
    protected static void Want(bool holds, string what) { if (!holds) throw new InvalidOperationException(what); }
}
public sealed class MathsPath : Path {
    public MathsPath() : base("path-maths") { }
    protected override void Walk(World world) {
        float x = 0.3f;
        float sum = Maths.Sin(x) + Maths.Cos(x) + Maths.Tan(x) + Maths.Asin(x) + Maths.Acos(x) + Maths.Atan(x) + Maths.Atan2(x, 0.4f) + Maths.Pow(2.5f, 1.3f) + Maths.Exp(x) + Maths.Exp2(x) + Maths.Log(x) + Maths.Log2(x) + Maths.Sqrt(x);
        Maths.SinCos(x, out float s, out float c);
        var turned = Quat.Slerp(Quat.Euler(0.1f, 0.2f, 0.3f), Quat.LookRotation(new Vec3(1, 0, 1)), 0.5f) * new Vec3(1, 2, 3);
        Want(sum > 1 && s < c && turned.y > 0, "a sum of functions is " + sum);
        Want(Color.FromHsv(0.3f, 0.5f, 0.5f).g > 0, "a colour from hue has no green");
    }
}
public sealed class BuffersPath : Path {
    public BuffersPath() : base("path-buffers") { }
    protected override void Walk(World world) {
        Want(world.TryGetSingletonEntity<EditShelf>(out var shelf), "no shelf in the scene");
        ref var items = ref Unsafe.AsRef(in world.Read<EditShelf>(shelf)).items;
        var view = new BufferRef<float>(ref items);
        Want(view.AsNativeArray().Length == view.Length && view.AsSpan().Length == view.Length, "a view has another length than its buffer");
        using var copy = view.ToArray(Allocator.Temp);
        Want(copy.Length == view.Length, "a copy has another length than its buffer");
    }
}
public sealed class HashPath : Path {
    public HashPath() : base("path-hash") { }
    protected override void Walk(World world) {
        var whole = ContentHash.Compute("paths");
        using var stream = new ContentHashStream();
        Want(stream.IsCreated && stream.Append("pa") && stream.Append("ths"), "a hash stream takes no text");
        Want(stream.Finish() == whole && ContentHash.Parse(whole.ToString()) == whole, "two hashes of one text differ");
        Want(stream.Reset(), "a hash stream does not start again");
    }
}
public sealed class TextPath : Path {
    public TextPath() : base("path-text") { }
    protected override void Walk(World world) {
        string all = Application.Name + Application.Version + Application.EngineVersion + Application.BuildId + Application.ContentId + Application.CodeId + Application.DataPath + Application.AssetsPath + Application.PlatformName;
        all += SystemInfo.DeviceModel + SystemInfo.OperatingSystem + SystemInfo.GraphicsApi + Scenes.Active(world).Name + Preferences.GetString("edit-paths", "none") + Quality.Tier + Quality.Tiers.Length + Screen.Resolutions.Length;
        foreach (var scene in Scenes.Loaded(world)) all += scene.Name;
        var id = EngineMemory.Intern("edit-paths");
        Want(EngineMemory.Text(id) == "edit-paths" && all.Length > 0, "an interned text reads back as another");
        var note = Assets.FindPath("data/note.txt");
        Want(note.id != 0 && Assets.Text(note) == "a note" && Assets.Name(note) == "note" && TextAsset.Load(note) != null, "the note is not what the file says");
    }
}
public sealed class MaterialsPath : Path {
    public MaterialsPath() : base("path-materials") { }
    protected override void Walk(World world) {
        Want(Shader.Find("Lit") is { HasError: false }, "no Lit shader");
        var material = new Material("Lit") { Name = "edit-paths", RenderQueue = 2450 };
        material.SetFloat("_Smoothness", 0.25f);
        material.SetColor("_BaseColor", new Color(0, 1, 0, 1));
        material.SetTexture("_BaseMap", null);
        material.EnableKeyword("_ALPHATEST_ON");
        material.DisableKeyword("_ALPHATEST_ON");
        _ = material.IsKeywordEnabled("_ALPHATEST_ON");
        material.SetString("diffusion_profile", "");
        _ = material.GetString("diffusion_profile") + material.Shader?.Name;
        Want(material.HasProperty("_Smoothness") && material.GetFloat("_Smoothness") == 0.25f && material.GetColor("_BaseColor").g == 1 && material.RenderQueue == 2450, "a material forgets what it was given");
        var copy = new Material(material);
        Want(copy.GetFloat("_Smoothness") == 0.25f, "a copy of a material has other values");
        copy.Destroy();
        material.Destroy();
        ShaderGlobals.SetVector("_edit_paths", new Vec4(1, 2, 3, 4));
        ShaderGlobals.SetVectorArray("_edit_paths_list", new[] { new Vec4(1, 2, 3, 4) });
        ShaderGlobals.SetTexture("_edit_paths_map", null);
    }
}
public sealed class TexturesPath : Path {
    public TexturesPath() : base("path-textures") { }
    protected override void Walk(World world) {
        var texture = new RuntimeTexture(4, 4, name: "edit-paths");
        texture.SetPixels(new Color[16]);
        texture.SetPixel(1, 2, new Color(1, 0, 0, 1));
        texture.Apply();
        texture.Apply(0, 0, 2, 2);
        Want(texture.GetPixel(1, 2).r == 1 && texture.GetPixels().Length == 16 && texture.GetRawTextureData<byte>().Length == 64, "a texture forgets its pixels");
        byte[] png = texture.EncodeToPng();
        Want(png.Length > 0 && texture.EncodeToJpg().Length > 0 && texture.LoadImage(png) && texture.Width == 4, "a texture does not read its own picture");
        Want(texture.Resize(8, 8) && texture.Width == 8, "a texture keeps its size");
        texture.Destroy();
        var target = new RenderTexture(8, 8, "edit-paths-target");
        Want(target.Resize(16, 16), "a render texture keeps its size");
        target.Release();
        target.Destroy();
    }
}
public sealed class MeshesPath : Path {
    public MeshesPath() : base("path-meshes") { }
    protected override void Walk(World world) {
        var mesh = new Mesh("edit-paths");
        mesh.SetVertices(new[] { new Vec3(0, 0, 0), new Vec3(0, 0, 1), new Vec3(1, 0, 0) });
        mesh.SetUVs(0, new[] { new Vec2(0, 0), new Vec2(0, 1), new Vec2(1, 0) });
        mesh.SetColors(new[] { new Color(1, 0, 0, 1), new Color(0, 1, 0, 1), new Color(0, 0, 1, 1) });
        mesh.SetTriangles(new[] { 0, 1, 2 });
        mesh.RecalculateNormals();
        mesh.RecalculateTangents();
        mesh.RecalculateBounds();
        mesh.UploadMeshData(false);
        Want(mesh.VertexCount == 3 && mesh.SubMeshCount == 1 && mesh.GetTriangles(0).Length == 3 && mesh.Vertices.Length == 3 && mesh.Normals.Length == 3, "a mesh forgets its triangle");
        _ = mesh.LodCount + mesh.GetIndexCount(0) + mesh.Lods(0).Length;
        mesh.Clear();
        mesh.Destroy();
    }
}
public sealed class CollidersPath : Path {
    public CollidersPath() : base("path-colliders") { }
    protected override void Walk(World world) {
        Vec3 above = new Vec3(0, 20, 0), down = new Vec3(0, -1, 0), one = new Vec3(1, 1, 1);
        Want(Physics.Raycast(world, above, down, 50, out var hit), "a ray meets no box");
        var ray = new Physics.RayQuery(above, down, 50);
        var shape = new Physics.ShapeQuery(Physics.QueryShape.Sphere, one, Quat.Identity, above, down, 50);
        var hits = new Physics.Hit[4];
        var results = new Physics.QueryResult[1];
        var totals = new uint[1];
        Want(Physics.RaycastAny(world, ray) && Physics.RaycastAll(world, ray, hits) > 0 && Physics.Sweep(world, shape, out _), "a query meets no box");
        Want(Physics.RaycastBody(world, hit.Collider, ray, out _) && Physics.OverlapSphere(world, hit.Point, 1).Count > 0 && Physics.OverlapBox(world, hit.Point, one, Quat.Identity, hits) > 0, "an overlap finds no box");
        _ = Physics.CapsuleCast(world, above, 0.5f, 2, Quat.Identity, down, 50, out _) | Physics.BoxCast(world, above, one, Quat.Identity, down, 50, out _) | Physics.SphereCast(world, above, 0.5f, down, 50, out _);
        _ = Physics.ClosestPoints(world, shape, hits) + Physics.ClosestPoints(world, hit.Collider, 1, hits) + Physics.ShapeTriangles(world, hit.Collider, new Vec3[64]);
        _ = Physics.RaycastBatch(world, new[] { ray }, results) + Physics.RaycastAnyBatch(world, new[] { ray }, new byte[1]) + Physics.RaycastAllBatch(world, new[] { ray }, hits, 4, totals);
        _ = Physics.SweepBatch(world, new[] { shape }, results) + Physics.OverlapBatch(world, new[] { shape }, hits, 4, totals) + Physics.RaycastBodyBatch(world, new[] { hit.Collider }, new[] { ray }, results) + Physics.ClosestPointsBatch(world, new[] { shape }, hits, 4, totals);
        _ = Physics.MaterialOf(world, hit).Friction + Physics.TerrainMaterials(world, 0, 0).Length + Physics.GravityOf(world).y + Physics.VelocityAt(world, hit.Collider, hit.Point).y;
        _ = Physics.TryGetState(world, hit.Collider, out _) | Physics.TryGetJointState(world, hit.Collider, out _);
    }
}
}
)cs";
}  // namespace

// Bug, three times in two days: a new row the runtime itself calls was in none of Edit Mode's lists, and a project's own system stopped with it.
JAGE_TEST(edit_systems, a_project_system_walks_every_legal_part_of_the_runtime_and_meets_no_refused_row) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("editor-edit-paths");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), kPathsSource));
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/data")) && p::write_text(p::join(f.dir, "assets/data/note.txt"), "a note"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr && s.run("asset.scan").ok);
    frame_boxes(s);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("Collider")}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    JAGE_CHECK(loaded.ok && s.run("component.add", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("EditShelf")}})).ok);
    ed::edit_systems(s).wait_checked();
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    const ed::CommandResult listed = s.run("view.systems");  // the rows live in it
    std::size_t running = 0;
    for (const j::Value& row : listed.value.find("systems")->as_array()) {
        const std::string name = row.find("name")->as_string(), state = row.find("state")->as_string();
        const j::Value* reason = row.find("reason");
        if (state != "running") std::printf("    %s is %s: %s\n", name.c_str(), state.c_str(), reason != nullptr ? reason->as_string().c_str() : "");
        running += state == "running" && console_lines(s, name + " walked") > 0 ? 1 : 0;
    }
    if (running != 8) std::printf("    %zu of 8 walked, the view's systems are: %s\n", running, listed.value.find("state")->as_string().c_str());
    JAGE_CHECK(running == 8);
    s.shutdown();
}

namespace {
// Two systems that hide by the layer mask and work only on a change: the second one reads what the first wrote.
constexpr const char* kMaskSource = R"cs(using Jage;
using Jage.Components;
[assembly: Jage.Game(typeof(EditMask.Game))]
[assembly: Jage.EditModeSetup(typeof(EditMask.Look))]
namespace EditMask {
public sealed class Game : IGame { public void Setup(GameSetup game) { game.Add(new Loud()); } }
public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) { systems.SettleFrames = 8; systems.Add(new Follow()); systems.Add(new Near()); } }
public sealed class Loud : ISystem {
    public void Declare(SystemBuilder b) => b.Name("mask-loud").Group(SystemGroup.Presentation);
    public void OnUpdate(ref SystemContext ctx) => Log.Info("look", "loud runs");
}
public abstract class Mask : ISystem {
    private Query _boxes;
    private long _count = -1;
    private int _frames;
    public abstract void Declare(SystemBuilder b);
    protected abstract bool Hides(in Transform at, bool green);
    public void OnCreate(World world) => _boxes = world.Query<MeshRenderer, Transform>();
    public void OnDestroy() => _boxes.Dispose();
    public void OnUpdate(ref SystemContext ctx) {
        if (_boxes.EntityCount == _count && ++_frames % 8 != 0) return;
        _count = _boxes.EntityCount;
        bool green = false;
        foreach (var chunk in _boxes.Chunks)
            for (int i = 0; i < chunk.Count; ++i) green |= Green(chunk.Read<Transform>()[i]) && chunk.Read<MeshRenderer>()[i].layers == 0;
        foreach (var chunk in _boxes.Chunks)
            for (int i = 0; i < chunk.Count; ++i)
                if (Hides(chunk.Read<Transform>()[i], green) && chunk.Read<MeshRenderer>()[i].layers != 0) chunk.Get<MeshRenderer>()[i].layers = 0;
    }
    protected static bool Green(in Transform at) => at.position.x == 0 && at.position.y == 0.5f;
}
public sealed class Near : Mask {
    public override void Declare(SystemBuilder b) => b.Name("mask-near").Group(SystemGroup.LateSimulation).Order(20).Read<Transform>().Write<MeshRenderer>();
    protected override bool Hides(in Transform at, bool green) => Green(at);
}
public sealed class Follow : Mask {
    public override void Declare(SystemBuilder b) => b.Name("mask-follow").Group(SystemGroup.LateSimulation).Order(30).Read<Transform>().Write<MeshRenderer>();
    protected override bool Hides(in Transform at, bool green) => green && at.position.x == -1.5f;
}
}
)cs";

// The text of every file below `dir` whose path holds one of `parts`, without spaces.
std::map<std::string, std::string> texts_below(const std::string& dir, std::initializer_list<std::string_view> parts) {
    std::map<std::string, std::string> out;
    std::vector<std::string> pending{dir};
    while (!pending.empty()) {
        const std::string at = pending.back();
        pending.pop_back();
        std::vector<p::FileInfo> files;
        (void)p::list_directory(at, files);
        for (const p::FileInfo& fi : files) {
            const std::string path = p::join(at, fi.name);
            if (fi.directory) { pending.push_back(path); continue; }
            if (std::none_of(parts.begin(), parts.end(), [&](std::string_view part) { return path.find(part, dir.size()) != std::string::npos; })) continue;
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(path, bytes));
            std::string text(bytes.begin(), bytes.end());
            std::erase_if(text, [](char c) { return c == ' ' || c == '\n'; });
            out[path.substr(dir.size())] = std::move(text);
        }
    }
    return out;
}
}  // namespace

// A layer mask the game's systems write while editing hides in the picture and reaches no document, copy, prefab, autosave or file.
JAGE_TEST(edit_systems, a_mask_written_while_editing_hides_in_the_picture_and_reaches_no_file) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("editor-edit-mask");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), kMaskSource));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    const auto set = [&](sc::LocalId id, const char* type, const char* field, const char* value) {
        return s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", json(value)}})).ok;
    };
    JAGE_CHECK(set(f.green, "MeshRenderer", "lod_bias", "0.25") && s.run("scene.save").ok);
    const std::map<std::string, std::string> files = texts_below(f.dir, {"scenes/"});
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    int frames = 0;
    const auto shown = [&](float x) {  // which of red, green and blue the pixel at a box is; -1: none
        ed::edit_systems(s).wait_checked();
        for (frames = 0; frames < 60 && view.stale(); ++frames) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(!view.stale());
        double px = 0, py = 0;
        pixel_of(s, x, 0.5f, 0.5f, px, py);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(view.read_display(rgba, error));
        const std::uint8_t* c = &rgba[(static_cast<std::size_t>(py) * kW + static_cast<std::size_t>(px)) * 4];
        for (int i = 0; i < 3; ++i) if (c[i] > c[(i + 1) % 3] + 40 && c[i] > c[(i + 2) % 3] + 40) return i;
        return -1;
    };
    const auto masked = [&] { return shown(0) == -1 && shown(-1.5f) == -1 && shown(1.5f) == 2; };
    const auto document_mask = [&](sc::LocalId id) {
        const j::Value* layers = s.active()->doc->find(id)->components.at("MeshRenderer").find("layers");
        return layers != nullptr && layers->is_number() && layers->as_double() == 0;
    };
    JAGE_CHECK(shown(0) == 1 && shown(-1.5f) == 0);

    // the pair runs without the rest of the game, in its order and not in the setup's
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    const std::uint64_t sequence = s.active()->undo->sequence();
    JAGE_CHECK(loaded.ok && masked() && console_lines(s, "loud runs") == 0);
    const ed::CommandResult listed = s.run("view.systems");
    for (const j::Value& row : listed.value.find("systems")->as_array()) std::printf("    %s %s %s\n", row.find("name")->as_string().c_str(), row.find("state")->as_string().c_str(), row.find("reason")->as_string().c_str());
    JAGE_CHECK(s.active()->undo->sequence() == sequence && !s.has_unsaved_changes() && !document_mask(f.green) && !document_mask(f.red));

    // the mask stays while the view draws without a change, and a still view comes to rest after the setup's frames
    for (int i = 0; i < 20; ++i) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(masked() && set(f.green, "MeshRenderer", "receive_shadows", "false"));
    (void)shown(0);
    std::printf("    %d frames after an edit\n", frames);
    JAGE_CHECK(frames >= 8 && frames <= 20 && masked() && !document_mask(f.green));
    JAGE_CHECK(s.run("edit.undo").ok && s.run("scene.save").ok && texts_below(f.dir, {"scenes/"}) == files && masked());

    // what copies an object reads the document
    s.select({f.green}, f.green);
    JAGE_CHECK(s.run("entity.duplicate").ok && masked());
    s.select({f.green}, f.green);
    JAGE_CHECK(s.run("entity.copy").ok && s.run("entity.paste").ok && masked());
    s.select({f.green}, f.green);
    JAGE_CHECK(s.run("prefab.create", obj({{"name", j::Value("Masked")}})).ok && masked());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("lod_bias")}, {"value", json("0.5")}})).ok && masked());
    const ed::CommandResult applied = s.run("prefab.apply");
    if (!applied.ok) std::printf("    %s\n", applied.error.c_str());
    JAGE_CHECK(applied.ok && masked());
    s.autosave_enabled = true;
    s.autosave_step(0);
    s.autosave_step(s.autosave_quiet_seconds + 1);
    s.autosave_enabled = false;
    JAGE_CHECK(!texts_below(f.dir, {"recovery/"}).empty() && s.run("scene.save").ok);
    const std::map<std::string, std::string> written = texts_below(f.dir, {"scenes/", "prefab", "recovery/"});
    std::size_t prefabs = 0;
    for (const auto& [path, text] : written) {
        if (text.find("\"layers\":0") != std::string::npos) std::printf("    a mask in %s\n", path.c_str());
        JAGE_CHECK(text.find("\"layers\":0") == std::string::npos);
        prefabs += path.find("asked") != std::string::npos ? 1 : 0;
    }
    JAGE_CHECK(prefabs != 0);

    // the switch gives every mask back, and hides again
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(false)}})).ok && shown(0) == 1 && shown(-1.5f) == 0);
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(true)}})).ok && masked());
    s.shutdown();
}

namespace {
// Two systems by distance: one moves every box by an amount of its own, one hides the green box.
constexpr const char* kFarSource = R"cs(using System.Collections.Generic;
using Jage;
using Jage.Components;
[assembly: Jage.Game(typeof(EditFar.Game))]
[assembly: Jage.EditModeSetup(typeof(EditFar.Look))]
namespace EditFar {
public sealed class Game : IGame { public void Setup(GameSetup game) { } }
public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) { systems.Add(new Sink()); systems.Add(new Cull()); } }
public sealed class Sink : IChunkSystem {
    public void Declare(SystemBuilder b) => b.Name("far-sink").Group(SystemGroup.Presentation).Write<Transform>().With<MeshRenderer>();
    private readonly Dictionary<ulong, float> _left = new Dictionary<ulong, float>(64);
    public void Execute(ref SystemContext ctx, in Chunk chunk) {
        var at = chunk.Read<Transform>();
        for (int i = 0, rows = chunk.Count; i < rows; ++i) {
            if (_left.TryGetValue(chunk.Entities[i].Id, out float y) && y == at[i].position.y) continue;
            ref var to = ref chunk.Get<Transform>()[i];
            float by = 0.25f + 0.125f * (chunk.Entities[i].Id % 5);
            to.position = new Vec3(to.position.x + by, to.position.y + 2 * by, to.position.z - by);
            _left[chunk.Entities[i].Id] = to.position.y;
        }
    }
}
public sealed class Cull : IChunkSystem {
    public void Declare(SystemBuilder b) => b.Name("far-cull").Group(SystemGroup.Presentation).Order(1).Write<MeshRenderer>().Read<Transform>();
    public void Execute(ref SystemContext ctx, in Chunk chunk) {
        for (int i = 0; i < chunk.Count; ++i) if (chunk.Read<MeshRenderer>()[i].lod_bias == 0.25f && chunk.Read<MeshRenderer>()[i].layers != 0) chunk.Get<MeshRenderer>()[i].layers = 0;
    }
}
}
)cs";
}  // namespace

// Edits that measure what is drawn: a drop, an align, a turn about the centre and a surface snap save the same scene with the systems running.
JAGE_TEST(edit_systems, edits_save_the_same_scene_while_a_distance_system_moves_the_picture) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("editor-edit-far");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), kFarSource));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    const auto set = [&](sc::LocalId id, const char* type, const char* field, const char* value) {
        return s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", json(value)}})).ok;
    };
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto draw = [&] {
        ed::edit_systems(s).wait_checked();
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(!view.stale());
    };
    const auto drawn_at = [&](sc::LocalId id) {
        const sc::Mat4 m = sc::document_world_matrix(*s.active()->doc, id);
        return std::array<float, 3>{m.at(0, 3), m.at(1, 3), m.at(2, 3)};
    };
    std::vector<std::string> steps;
    const auto step = [&](const char* name) {
        JAGE_CHECK(s.run("scene.save").ok);
        std::string all;
        for (const auto& [path, text] : texts_below(f.dir, {"scenes/"})) all += path + "=" + text + ";";
        const auto r = drawn_at(f.red), b = drawn_at(f.blue);
        std::printf("    %s: red %.4f %.4f %.4f, blue %.4f %.4f %.4f\n", name, static_cast<double>(r[0]), static_cast<double>(r[1]), static_cast<double>(r[2]), static_cast<double>(b[0]), static_cast<double>(b[1]), static_cast<double>(b[2]));
        steps.push_back(std::move(all));
        draw();
    };
    const auto edits = [&] {
        steps.clear();
        frame_boxes(s);
        JAGE_CHECK(s.run("view.snap", obj({{"surface", j::Value(false)}})).ok);
        JAGE_CHECK(set(f.red, "Transform", "position", "[0.2, 3.0, 0.0]"));
        draw();
        s.select({f.red}, f.red);
        JAGE_CHECK(s.run("transform.drop").ok);
        step("drop");
        JAGE_CHECK(std::fabs(drawn_at(f.red)[1] - 1.5f) < 1e-3f);  // on the green box, which the systems hide
        s.select({f.red, f.blue}, f.red);
        JAGE_CHECK(s.run("transform.align", obj({{"axis", j::Value("y")}, {"to", j::Value("max")}, {"by", j::Value("bounds")}})).ok);
        step("align");
        JAGE_CHECK(s.run("transform.rotate", obj({{"y", j::Value(30.0)}, {"pivot", j::Value("center")}})).ok);
        step("turn");
        JAGE_CHECK(s.run("tool.move").ok && s.run("view.snap", obj({{"enabled", j::Value(false)}, {"surface", j::Value(true)}, {"align", j::Value(false)}})).ok);
        s.select({f.blue}, f.blue);
        draw();
        const std::array<float, 3> from = drawn_at(f.blue), to{0.0f, 0.4f, 0.5f};
        float x0 = 0, y0 = 0, x = 0, y = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, from.data(), x0, y0, depth) && ed::world_to_view(s.camera, kWf, kHf, to.data(), x, y, depth));
        const auto num = [](float v) { return j::Value(static_cast<double>(v)); };
        const ed::CommandResult dragged = s.run("gizmo.drag", obj({{"handle", j::Value("move-view")}, {"width", num(kWf)}, {"height", num(kHf)}, {"x0", num(x0)}, {"y0", num(y0)}, {"x", num(x)}, {"y", num(y)}}));
        if (!dragged.ok) std::printf("    %s\n", dragged.error.c_str());
        JAGE_CHECK(dragged.ok);
        step("surface snap");
    };
    const auto taken_back = [&] {
        for (int i = 0; i < 5; ++i) JAGE_CHECK(s.run("edit.undo").ok);
        JAGE_CHECK(s.run("scene.save").ok);
        return texts_below(f.dir, {"scenes/"});
    };
    JAGE_CHECK(set(f.green, "MeshRenderer", "lod_bias", "0.25") && s.run("scene.save").ok);
    edits();  // the first save of an edited object writes its defaults out
    const std::map<std::string, std::string> before = taken_back();
    edits();
    const std::vector<std::string> plain = steps;
    JAGE_CHECK(taken_back() == before);
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    JAGE_CHECK(loaded.ok);
    draw();
    JAGE_CHECK(ed::edit_systems(s).wrote());
    edits();
    JAGE_CHECK(ed::edit_systems(s).wrote() && steps.size() == plain.size());
    for (std::size_t i = 0; i < steps.size() && i < plain.size(); ++i) JAGE_CHECK(steps[i] == plain[i]);
    s.shutdown();
}

// What an OnCreate writes is the picture's as an update's is: the edited value stands between frames and after the end, a throw included.
JAGE_TEST(edit_systems, a_write_in_on_create_is_given_back) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("editor-edit-create");
    const auto source = [](const char* end) {
        return std::string("using Jage;\nusing Jage.Components;\n[assembly: Jage.Game(typeof(EditFirst.Game))]\n[assembly: Jage.EditModeSetup(typeof(EditFirst.Look))]\nnamespace EditFirst {\n") +
               "public sealed class Game : IGame { public void Setup(GameSetup game) { } }\n"
               "public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new First()); }\n"
               "public sealed class First : ISystem {\n"
               "    public void Declare(SystemBuilder b) => b.Name(\"first\").Group(SystemGroup.Presentation).Write<MeshRenderer>();\n"
               "    public void OnCreate(World world) {\n"
               "        using var boxes = world.Query<MeshRenderer>();\n"
               "        foreach (var chunk in boxes.Chunks) for (int i = 0; i < chunk.Count; ++i) chunk.Get<MeshRenderer>()[i].layers = 0;\n"
               "        " + end + "\n    }\n"
               "    public void OnUpdate(ref SystemContext ctx) { }\n}\n}\n";
    };
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), source("")));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto green_shows = [&] {
        ed::edit_systems(s).wait_checked();
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(!view.stale());
        double x = 0, y = 0;
        pixel_of(s, 0, 0.5f, 0.5f, x, y);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(view.read_display(px, error));
        const std::uint8_t* c = &px[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4];
        return c[1] > c[0] + 40 && c[1] > c[2] + 40;
    };
    const auto edited = [&] { return ed::edit_mirror(s).world()->get_read<jage::renderer::MeshRenderer>(ed::edit_mirror(s).entity(f.green))->layers; };
    JAGE_CHECK(green_shows() && edited() != 0);
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    JAGE_CHECK(loaded.ok && !green_shows() && edited() != 0);
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(false)}})).ok && green_shows() && edited() != 0);
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(true)}})).ok && !green_shows());

    JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), source("throw new System.InvalidOperationException(\"not today\");")) && run_compile(s, "script.build").ok);
    JAGE_CHECK(green_shows() && edited() != 0 && console_lines(s, "first is off in the Scene view") == 1 && console_lines(s, "not today") == 1);
    s.shutdown();
}

// A shader global an Edit Mode system set goes back to the default its graph gives, not to 0.
JAGE_TEST(edit_systems, a_global_a_system_set_ends_at_its_graphs_default) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    const Fixture f = make_project("editor-edit-globals");
    ed::Session s;
    std::string error;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error) && view.renderer() != nullptr);
    jage::renderer::Renderer& r = *view.renderer();
    const std::array<std::uint32_t, 4> initial = {0x3f800000u, 0x3f000000u, 0x3f800000u, 0x3f800000u};
    (void)r.materials().global_slot("_EditTint", 1, initial);
    const auto now = [&] { const auto w = r.materials().global_words("_EditTint"); return std::vector<std::uint32_t>(w.begin(), w.end()); };
    const std::vector<std::uint32_t> as_given(initial.begin(), initial.end());
    JAGE_CHECK(now() == as_given);
    const float tint[] = {0.25f, 0.5f, 0.75f, 1};
    jage::scripting::bindings::edit_stage_begin(r, r.device(), 1);
    JAGE_CHECK(jage::scripting::api().render_set_global("_EditTint", 9, tint) != 0);
    jage::scripting::bindings::edit_stage_end();
    JAGE_CHECK(now() != as_given);
    jage::scripting::bindings::edit_stage_release();
    JAGE_CHECK(now() == as_given);
    s.shutdown();
}

// Bug: a re-import dropped the renderer before the systems that still held it stopped, and a scene that changed its objects freed the world
// they stopped on.
JAGE_TEST(edit_systems, a_reimport_and_a_new_object_end_the_systems_while_their_renderer_and_world_stand) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("editor-edit-reimport");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), R"cs(using Jage;
using Jage.Components;
[assembly: Jage.Game(typeof(EditLeave.Game))]
[assembly: Jage.EditModeSetup(typeof(EditLeave.Look))]
namespace EditLeave {
public sealed class Game : IGame { public void Setup(GameSetup game) { } }
public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Hide()); }
public sealed class Hide : ISystem {
    private Query _boxes;
    public void Declare(SystemBuilder b) => b.Name("hide").Group(SystemGroup.Presentation).Write<MeshRenderer>();
    public void OnCreate(World world) => _boxes = world.Query<MeshRenderer>();
    public void OnDestroy() { Log.Info("leave", $"left {_boxes.EntityCount} boxes"); _boxes.Dispose(); }
    public void OnUpdate(ref SystemContext ctx) {
        foreach (var chunk in _boxes.Chunks) for (int i = 0; i < chunk.Count; ++i) if (chunk.Read<MeshRenderer>()[i].layers != 0) chunk.Get<MeshRenderer>()[i].layers = 0;
    }
}
}
)cs"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto green_shows = [&] {
        ed::edit_systems(s).wait_checked();
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(!view.stale());
        double x = 0, y = 0;
        pixel_of(s, 0, 0.5f, 0.5f, x, y);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(view.read_display(px, error));
        const std::uint8_t* c = &px[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4];
        return c[1] > c[0] + 40 && c[1] > c[2] + 40;
    };
    JAGE_CHECK(green_shows() && run_compile(s, "script.schemas").ok && !green_shows() && ed::edit_systems(s).state() == "running");
    // a scene of another size is a scene of new meshes: the view draws it with a fresh renderer
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("models/shapes.glb")}, {"field", j::Value("scale_factor")}, {"value", j::Value(1.5)}})).ok);
    JAGE_CHECK(!green_shows() && ed::edit_systems(s).state() == "running");
    JAGE_CHECK(s.run("entity.duplicate", obj({{"id", j::Value(f.red.str())}})).ok && !green_shows() && ed::edit_systems(s).state() == "running");
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(false)}})).ok && green_shows());
    JAGE_CHECK(console_lines(s, "left 4 boxes") >= 2 && console_lines(s, "left 5 boxes") >= 1 && console_lines(s, "is off in the Scene view") == 0);
    s.shutdown();
}

JAGE_TEST(edit_systems, the_first_headless_window_picture_shows_what_the_system_moved) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_native_backend("a picture with Edit Mode systems") || !jage::test::require_csharp(tc)) return;
    const Fixture f = make_project("edit-systems-picture");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), look_source("1f")));
    std::string error;
    jage::scripting::CodeBuild build;
    jage::scripting::CodeResult code;
    build.project = f.dir;
    JAGE_CHECK(jage::scripting::build_project_code(build, code, error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error) && !s.edit_schemas().empty());
    frame_boxes(s);
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f));
    a::Image image;
    image.width = app.main_window().width;
    image.height = app.main_window().height;
    JAGE_CHECK(app.screenshot(image.pixels, error));
    if (const char* dir = std::getenv("JAGE_EDITOR_EVIDENCE")) JAGE_CHECK(p::write_file(p::join(dir, "scene.png"), a::encode_png(image)));
    auto& view = ed::scene_view(s);
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(view.read_display(pixels, error, false));
    const float lifted[] = {0, 1.5f, 0.5f};
    float x = 0, y = 0, depth = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, static_cast<float>(view.width()), static_cast<float>(view.height()), lifted, x, y, depth));
    const auto i = (static_cast<std::size_t>(y) * view.width() + static_cast<std::size_t>(x)) * 4;
    std::printf("    Edit Mode in the first picture: %s\n", ed::edit_systems(s).state().c_str());
    JAGE_CHECK(ed::edit_systems(s).state() == "running");
    JAGE_CHECK(i + 2 < pixels.size() && pixels[i + 1] > pixels[i] + 40 && pixels[i + 1] > pixels[i + 2] + 40);
}

// Ten thousand renderers held: a frame that writes nothing stamps no chunk, an edited row keeps its edit, lists and rows that moved included.
JAGE_TEST(edit_systems, ten_thousand_written_masks_change_places_without_a_stamp) {
    namespace e = jage::ecs;
    namespace r = jage::renderer;
    r::link_renderer_components();
    const e::TypeId type = e::type_id<r::MeshRenderer>();
    e::World w;
    std::vector<e::Entity> all;
    for (std::uint32_t i = 0; i < 10000; ++i) {
        r::MeshRenderer mr;
        mr.layers = 1 + i % 7;
        for (std::uint32_t k = 0; k < i % 7; ++k) mr.materials.push_back({k + 1});  // above four on the heap
        all.push_back(w.create());
        JAGE_CHECK(w.set(all.back(), mr));
    }
    const auto layers = [&](std::uint32_t i) { return w.get_read<r::MeshRenderer>(all[i])->layers; };
    const auto lists = [&](std::uint32_t i) { const auto& m = w.get_read<r::MeshRenderer>(all[i])->materials; return m.size() == i % 7 && (m.empty() || m[m.size() - 1].id == i % 7); };
    e::QueryDesc d;
    d.present = {type};
    e::Query q(w, d);
    jage::scripting::EditedValues values;
    (void)values.show(w);
    for (e::ChunkView& v : q.chunks()) {
        values.hold(v, type);
        for (r::MeshRenderer& mr : v.get<r::MeshRenderer>()) mr.layers = 0;
    }
    JAGE_CHECK(values.rows() == all.size() && layers(5) == 0);
    (void)values.hide(w);
    JAGE_CHECK(layers(5) == 6 && layers(9999) == 1 + 9999 % 7);
    const auto stamps = [&] { std::uint64_t n = 0; for (e::ChunkView& v : q.chunks()) n += v.write_stamp(type); return n; };
    const std::uint64_t before = stamps();
    const std::int64_t t0 = p::monotonic_ns();
    for (int i = 0; i < 100; ++i) { (void)values.show(w); if (layers(5) != 0) JAGE_CHECK(false); (void)values.hide(w); }
    std::printf("    %zu rows of %zu bytes shown and hidden in %.3f ms a frame\n", values.rows(), sizeof(r::MeshRenderer), static_cast<double>(p::monotonic_ns() - t0) / 1e8);
    JAGE_CHECK(stamps() == before && layers(5) == 6);

    // an edit of one row, a row that leaves and one that moves to another archetype
    w.get<r::MeshRenderer>(all[5])->layers = 40;
    w.destroy(all[3]);
    w.add(all[13], e::type_id<sc::Transform>());
    (void)values.show(w);
    std::printf("    layers of 4, 5, 13 and 9999: %u %u %u %u\n", layers(4), layers(5), layers(13), layers(9999));
    JAGE_CHECK(layers(5) == 40 && layers(4) == 0 && layers(13) == 0 && layers(9999) == 0 && lists(5) && lists(13) && lists(6));
    (void)values.hide(w);
    JAGE_CHECK(layers(5) == 40 && layers(4) == 5 && layers(13) == 7 && stamps() != before);
    (void)values.show(w);
    (void)values.restore(w);
    bool intact = values.rows() == 0;
    for (std::uint32_t i = 0; i < all.size(); ++i) if (i != 3) intact = intact && lists(i) && layers(i) == (i == 5 ? 40 : 1 + i % 7);
    JAGE_CHECK(intact);
}

JAGE_TEST(scene_tool, saved_surfaces_and_drops_keep_level_zero_while_picks_follow_the_impostor) {
    namespace rn = jage::renderer;
    if (!jage::test::require_native_backend("group surfaces")) return;
    const Fixture f = make_project("editor-group-surfaces");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    if (!s.open_project(f.dir, error) || !s.open_scene("main", error)) { JAGE_CHECK(false); return; }
    frame_boxes(s);
    auto& view = ed::scene_view(s);
    view.set_size(kW, kH);
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    auto* world = view.shown_world();
    auto* r = view.renderer();
    if (!world || !r) { JAGE_CHECK(false); return; }
    const auto fine = ed::edit_mirror(s).entity(f.green);
    const auto coarse = ed::edit_mirror(s).entity(f.red);
    JAGE_CHECK(world->add(fine, jage::ecs::type_id<rn::LodGroup>()));
    for (auto e : {fine, coarse}) {
        JAGE_CHECK(world->add(e, jage::ecs::type_id<rn::LodMember>()));
        *world->get<rn::LodMember>(e) = {{fine.id()}, e.id() == fine.id() ? 0u : 1u};
    }
    auto* group = world->get<rn::LodGroup>(fine);
    group->size = 1;
    group->levels.push_back({0.5f, 0});
    group->levels.push_back({0.001f, 0});
    rn::ExtractedCamera camera;
    camera.valid = true;
    camera.world = rn::Mat4::translation(0, 0.5f, 6);
    rn::RenderSettings settings;
    settings.view = &camera;
    settings.width = kW;
    settings.height = kH;
    settings.shadows = false;
    std::vector<std::uint8_t> image;
    const auto check_geometry = [&](std::uint32_t shown) {
        world->advance_tick();
        JAGE_CHECK(r->render_to_image(*world, settings, image, error));
        JAGE_CHECK(r->lod_choice(fine.id()).drawn == shown);
        ed::TriangleQuery q;
        q.lo = {-0.6f, -0.1f, -0.6f};
        q.hi = {0.6f, 1.1f, 0.6f};
        ed::SurfaceTriangle triangles[16];
        const auto answer = ed::triangles_in_box(s, q, triangles);
        JAGE_CHECK(answer.total == 12 && triangles[0].entity == fine.id());
        const ed::DropQueryItem items[] = {{{-0.1f, 3, -0.1f}, {0.1f, 4, 0.1f}}};
        std::vector<ed::DropQueryResult> results;
        ed::batch_drop_ground(s, {}, items, {}, results);
        JAGE_CHECK(results.size() == 1 && results[0].hit && results[0].entity == fine.id());
        ed::SurfaceHit hit;
        JAGE_CHECK(ed::surface_ray(s, {0, 3, 0}, {0, -1, 0}, 5, {}, hit) && hit.entity == fine.id());
    };
    check_geometry(1);
    JAGE_CHECK(world->add(fine, jage::ecs::type_id<rn::Impostor>()));
    auto& imp = *world->get<rn::Impostor>(fine);
    imp.screen_fraction = 0.25f;
    imp.frames = 4;
    imp.frame_size = 32;
    a::ImpostorPart part;
    part.mesh = rn::make_cube(1);
    a::ImpostorBlob blob;
    if (!a::bake_impostor(std::span(&part, 1), rn::impostor_settings(imp, settings), blob, error)) { JAGE_CHECK(false); return; }
    const auto key = rn::group_impostor_key(rn::impostor_part_hash(*world->get_read<rn::MeshRenderer>(fine), 0), imp);
    r->bind_impostor(key, r->add_impostor("surface/group", blob));
    check_geometry(2);
    ed::SurfaceHit hit;
    JAGE_CHECK(ed::surface_ray(s, {0, 0.5f, 6}, {0, 0, -1}, 10, {}, hit, true, true) && hit.entity == fine.id());
}

// A box around one drawn object gives its triangles alone, drawn side out, in pages that join, and none of an object left out.
// A library as small as one can be: a sheet before the red box whose upper right corner is a handle, kept in a file of the project.
namespace {
constexpr const char* kSheetFile = "assets/sheet.json";
struct Sheet {
    bool on = false;
    std::string material;
    std::array<jage::schema::Vec3, 4> at{}, pressed{};
    std::array<std::array<float, 2>, 4> uv{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    std::array<std::uint32_t, 6> indices{0, 1, 2, 0, 2, 3};
    ed::ToolMesh::Part part;
    std::uint64_t revision = 1;
    ed::ToolPress press;
    std::vector<ed::ToolInput> given;
    std::vector<jage::schema::Vec4> colours;
    int drags = 0, presses = 0, releases = 0, cancels = 0, hovers = 0;
    std::optional<ed::ToolInput> over;  // what the last hover told
    bool scene = false;            // takes a press on the scene as well
    bool played = false;           // a call came while Play ran
    std::string moves;             // an object each drag of the corner moves too, as a tool that records while it drags
};
Sheet g_sheet;
void read_sheet(const ed::Session& s) {
    g_sheet.at = {jage::schema::Vec3{-0.4f, 0.1f, 0.8f}, {0.4f, 0.1f, 0.8f}, {0.4f, 0.9f, 0.8f}, {-0.4f, 0.9f, 0.8f}};
    std::string text;
    if (p::read_text(p::join(s.project()->folder(), kSheetFile), text)) {
        const j::Value kept = json(text);
        g_sheet.at[2].x = static_cast<float>(kept.find("x")->as_double());
        g_sheet.at[2].y = static_cast<float>(kept.find("y")->as_double());
    }
    ++g_sheet.revision;
}
void show_sheet(ed::Session&, bool, ed::ToolPicture& out) {
    if (!g_sheet.on) return;
    g_sheet.part = {g_sheet.indices, g_sheet.material};
    ed::ToolMesh m;
    m.id = 1;
    m.revision = g_sheet.revision;
    m.positions = g_sheet.at;
    m.uv = g_sheet.uv;
    m.colours = g_sheet.colours;
    m.parts = {&g_sheet.part, 1};
    out.meshes.push_back(m);
    ed::SceneHandle corner;
    corner.id = 7;
    corner.position = {static_cast<double>(g_sheet.at[2].x), static_cast<double>(g_sheet.at[2].y), static_cast<double>(g_sheet.at[2].z)};
    corner.colour = {1, 1, 1, 1};
    out.handles.push_back(corner);
}
bool press_sheet(ed::Session&, const ed::ToolPress& press) {
    g_sheet.press = press;
    g_sheet.pressed = g_sheet.at;
    ++g_sheet.presses;
    return press.on_handle || press.input.mesh == 1 || g_sheet.scene;
}
void drag_sheet(ed::Session& s, const ed::ToolDrag& drag) {
    ++g_sheet.drags;
    g_sheet.given.insert(g_sheet.given.end(), drag.inputs.begin(), drag.inputs.end());
    if (drag.handles.empty()) return;
    if (!g_sheet.moves.empty()) JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(g_sheet.moves)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[-1.5, 2.5, 0.0]")}})).ok);
    g_sheet.at[2] = {static_cast<float>(drag.handles.back().position.x), static_cast<float>(drag.handles.back().position.y), static_cast<float>(drag.handles.back().position.z)};
    ++g_sheet.revision;
}
void release_sheet(ed::Session& s) {
    ++g_sheet.releases;
    g_sheet.played = g_sheet.played || s.playing();
    if (!g_sheet.press.on_handle) return;
    ed::FilePlan plan("Drag Corner");
    plan.write(kSheetFile, "{\"x\": " + std::to_string(g_sheet.at[2].x) + ", \"y\": " + std::to_string(g_sheet.at[2].y) + "}\n");
    s.run_files(std::move(plan), std::nullopt, [](ed::Session&, const sc::Result& r, const ed::FileResult&) { JAGE_CHECK(r.ok); });
}
void cancel_sheet(ed::Session& s) { ++g_sheet.cancels; g_sheet.played = g_sheet.played || s.playing(); g_sheet.at = g_sheet.pressed; ++g_sheet.revision; }
JAGE_EDITOR_VIEW_TOOL(.id = "test.sheet", .title = "Test Sheet", .offered = [](const ed::Session&) { return g_sheet.on; }, .show = &show_sheet, .revision = [](const ed::Session&) { return g_sheet.revision; },
                      .press = &press_sheet, .drag = &drag_sheet, .release = &release_sheet, .cancel = &cancel_sheet,
                      .hover = [](ed::Session&, const ed::ToolInput* input) { ++g_sheet.hovers; g_sheet.over = input != nullptr ? std::optional(*input) : std::nullopt; });
JAGE_EDITOR_SESSION_HOOK(.name = "test sheet", .after_edit = [](ed::Session& s, std::string_view command, const ed::Session::EditMark&) { if (g_sheet.on && (command == "edit.undo" || command == "edit.redo")) read_sheet(s); });

// The boxes' project with the sheet before the red one, in the Scene view's own panel.
struct SheetView {
    Fixture f = make_project("editor-view-tool");
    ed::Session s;
    std::unique_ptr<ed::Panel> panel = ed::make_panel("viewport");
    jage::ui::Document doc;
    jage::ui::Element* canvas = nullptr;
    explicit SheetView() {
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
        frame_boxes(s);
        ed::scene_view(s).set_size(kW, kH);
        g_sheet = {};
        g_sheet.on = true;
        a::Database db(f.dir);
        JAGE_CHECK(db.open());
        g_sheet.material = sub_id(db, "material:Green");
        read_sheet(s);
        JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("test.sheet")}})).ok);
        panel->build(s, doc.root());
        canvas = doc.root().find("viewport-canvas");
        if (canvas == nullptr) return;
        canvas->set_inline_style("width: 800px; height: 600px; flex-shrink: 0");
        doc.set_size(800, 700);
        (void)doc.update();
    }
    ~SheetView() { g_sheet = {}; }
    // An event of the mouse, or of the pen with a pressure, at a place of the world.
    void send(const char* kind, float x, float y, float z, float pressure = -1, bool eraser = false) {
        const jage::ui::Rect r = canvas->box().world;
        const float w[3] = {x, y, z};
        float px = 0, py = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, w, px, py, depth));
        jage::ui::PointerEventRef ev{kind, r.x + px, r.y + py, 1};
        if (pressure >= 0) { ev.pointer_type = jage::ui::PointerType::Pen; ev.pressure = pressure; ev.tilt_x = 0.25f; ev.turn = 1; ev.eraser = eraser; ev.barrel = eraser; }
        canvas->on_pointer(*canvas, ev);
    }
    std::array<int, 3> pixel(float x, float y, float z) {
        ed::SceneView& view = ed::scene_view(s);
        std::string error;
        for (int i = 0; i < 60 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        std::vector<std::uint8_t> px;
        double at_x = 0, at_y = 0;
        pixel_of(s, x, y, z, at_x, at_y);
        JAGE_CHECK(view.read_display(px, error) && px.size() == std::size_t{kW} * kH * 4);
        const std::uint8_t* c = &px[(static_cast<std::size_t>(at_y) * kW + static_cast<std::size_t>(at_x)) * 4];
        return {c[0], c[1], c[2]};
    }
};
}  // namespace

JAGE_TEST(view_tool, a_sheets_corner_is_dragged_in_the_scene_view_and_one_undo_takes_it_back) {
    if (!jage::test::require_native_backend("a library's mesh in the Scene view")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    const std::array<int, 3> sheet = v.pixel(0, 0.5f, 0.8f);
    std::printf("    the sheet before the red box: %d %d %d\n", sheet[0], sheet[1], sheet[2]);
    JAGE_CHECK(sheet[1] > sheet[0] + 40);
    const std::size_t steps = v.s.active()->undo->undo_count();
    const std::string file = p::join(v.f.dir, kSheetFile);
    v.send("down", 0.4f, 0.9f, 0.8f);
    JAGE_CHECK(g_sheet.press.on_handle && g_sheet.press.handle == 7);
    v.send("move", 0.6f, 1.0f, 0.8f);
    v.send("move", 0.9f, 1.3f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(std::fabs(g_sheet.at[2].x - 0.9f) < 0.04f && std::fabs(g_sheet.at[2].y - 1.3f) < 0.04f);
    v.send("up", 0.9f, 1.3f, 0.8f);
    const std::array<int, 3> pulled = v.pixel(0.75f, 1.05f, 0.8f);
    JAGE_CHECK(pulled[1] > pulled[0] + 40 && p::exists(file) && v.s.active()->undo->undo_count() == steps + 1);
    JAGE_CHECK(v.s.run("edit.undo").ok && !p::exists(file) && std::fabs(g_sheet.at[2].x - 0.4f) < 1e-4f);
    const std::array<int, 3> back = v.pixel(0.75f, 1.05f, 0.8f);
    JAGE_CHECK(!(back[1] > back[0] + 40));
    // Escape in the middle of a drag leaves neither a step nor a place
    v.send("down", 0.4f, 0.9f, 0.8f);
    v.send("move", 0.9f, 1.3f, 0.8f);
    v.s.tick(1.0f / 60);
    v.send("escape", 0.9f, 1.3f, 0.8f);
    v.send("up", 0.9f, 1.3f, 0.8f);
    JAGE_CHECK(std::fabs(g_sheet.at[2].x - 0.4f) < 1e-4f && v.s.active()->undo->undo_count() == steps && !p::exists(file));
    // the same by command, as an agent drags it
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    pixel_of(v.s, 0.4f, 0.9f, 0.8f, x0, y0);
    pixel_of(v.s, 0.9f, 1.3f, 0.8f, x1, y1);
    const ed::CommandResult dragged = v.s.run("tool.drag", obj({{"points", j::Value(j::Array{j::Value(j::Array{j::Value(x0), j::Value(y0)}), j::Value(j::Array{j::Value(x1), j::Value(y1)})})},
                                                                {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    std::printf("    %s%s\n", dragged.error.c_str(), j::write_line(dragged.value).c_str());
    JAGE_CHECK(dragged.ok && dragged.value.find("taken")->as_bool() && dragged.value.find("steps")->as_int() == 1 && p::exists(file));
    // a drag that moves an object and writes a file is one step too
    JAGE_CHECK(v.s.run("edit.undo").ok && !p::exists(file) && v.s.active()->undo->undo_count() == steps);
    g_sheet.moves = v.f.red.str();
    const auto hash = v.s.active()->doc->content_hash();
    v.send("down", 0.4f, 0.9f, 0.8f);
    v.send("move", 0.9f, 1.3f, 0.8f);
    v.s.tick(1.0f / 60);
    v.send("up", 0.9f, 1.3f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(p::exists(file) && v.s.active()->doc->content_hash() != hash && v.s.active()->undo->undo_count() == steps + 1);
    JAGE_CHECK(v.s.run("edit.undo").ok && !p::exists(file) && v.s.active()->doc->content_hash() == hash);
}

// Acceptance: a library's tool is told of the eraser end, the turn and the side button with every point.
JAGE_TEST(view_tool, the_eraser_end_and_the_turn_reach_the_tool) {
    if (!jage::test::require_native_backend("the points of a pen")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    (void)v.pixel(0, 0.5f, 0.8f);
    v.send("down", -0.3f, 0.2f, 0.8f, 0.5f, true);
    v.send("move", -0.2f, 0.2f, 0.8f, 0.5f, true);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.press.input.eraser && g_sheet.given.size() == 1 && g_sheet.given[0].eraser && g_sheet.given[0].barrel && g_sheet.given[0].turn == 1);
    v.send("cancel", -0.2f, 0.2f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.releases == 1);
}

// Acceptance: a tool hears of a pointer that holds no button once a frame, not again while nothing changed, not within a stroke, and when it leaves.
JAGE_TEST(view_tool, a_pointer_that_holds_no_button_is_told_once_a_frame_and_when_it_leaves) {
    if (!jage::test::require_native_backend("the pointer over the Scene view")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    (void)v.pixel(0, 0.5f, 0.8f);
    for (const float x : {-0.3f, -0.2f, -0.1f}) v.send("move", x, 0.2f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.hovers == 1 && g_sheet.over && g_sheet.over->mesh == 1 && std::fabs(g_sheet.over->surface.point.x + 0.1f) < 0.02f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.hovers == 1);
    v.send("down", -0.1f, 0.2f, 0.8f);
    v.send("move", 0.0f, 0.2f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.hovers == 1 && g_sheet.given.size() == 1);
    v.send("up", 0.0f, 0.2f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.hovers == 2 && g_sheet.over && std::fabs(g_sheet.over->surface.point.x) < 0.02f);
    v.send("leave", 0.0f, 0.2f, 0.8f);
    JAGE_CHECK(g_sheet.hovers == 3 && !g_sheet.over);
}

// A tool that asks for the right button and turns the neutral light with it.
namespace {
struct Lamp {
    bool on = false;
    int presses = 0;
    float from = 0;
    std::vector<ed::ToolInput> given;
    ed::ToolButton released = ed::ToolButton::None;
};
Lamp g_lamp;
JAGE_EDITOR_VIEW_TOOL(.id = "test.lamp", .title = "Test Lamp", .offered = [](const ed::Session&) { return g_lamp.on; },
                      .press = [](ed::Session&, const ed::ToolPress& press) { ++g_lamp.presses; g_lamp.from = press.input.x; return press.input.button == ed::ToolButton::Right; },
                      .drag = [](ed::Session& s, const ed::ToolDrag& drag) {
                          g_lamp.given.insert(g_lamp.given.end(), drag.inputs.begin(), drag.inputs.end());
                          const float by = drag.inputs.back().x - std::exchange(g_lamp.from, drag.inputs.back().x);
                          JAGE_CHECK(s.run("view.light", obj({{"turn", j::Value(static_cast<double>(s.view_neutral_light.turn + by / 2))}})).ok);
                      },
                      .release = [](ed::Session& s) { g_lamp.released = ed::tool_button(s); }, .right_button = true, .outline = false);
}  // namespace

// Acceptance: the right button with Shift reaches a tool that asks for it with every point and its name, and is the camera's for any other tool and without the key.
JAGE_TEST(view_tool, the_right_button_with_shift_is_the_tools_that_asks_for_it_and_turns_the_neutral_light) {
    if (!jage::test::require_native_backend("the right button in the Scene view")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    (void)v.pixel(0, 0.5f, 0.8f);
    const auto send = [&](const char* kind, float x, bool shift, int button = 2) {
        const jage::ui::Rect r = v.canvas->box().world;
        jage::ui::PointerEventRef ev{kind, r.x + x, r.y + 200, button};
        ev.shift = shift;
        v.canvas->on_pointer(*v.canvas, ev);
    };
    const ed::FlyKeys& fly = ed::scene_view(v.s).fly;
    const j::Value points = json("[[300, 200], [320, 200], [340, 200]]");
    send("down", 300, true);
    JAGE_CHECK(fly.active && g_sheet.presses == 0);
    send("up", 300, true);
    JAGE_CHECK(!fly.active && !v.s.run("tool.drag", obj({{"points", points}, {"button", j::Value("right")}, {"shift", j::Value(true)}})).ok);
    g_lamp = {};
    g_lamp.on = true;
    JAGE_CHECK(v.s.run("tool.scene", obj({{"tool", j::Value("test.lamp")}})).ok && v.s.run("view.light", obj({{"light", j::Value("neutral")}})).ok);
    (void)v.pixel(0, 0.5f, 0.8f);
    const std::size_t steps = v.s.active()->undo->undo_count();
    const float yaw = v.s.camera.yaw;
    send("down", 300, true);
    JAGE_CHECK(!fly.active && !fly.menu_press && g_lamp.presses == 1 && ed::scene_view(v.s).drag_held);
    for (const float x : {310.0f, 320.0f, 330.0f}) send("move", x, false);  // the key is let go, the button is not
    send("down", 330, false, 1);
    send("up", 330, false, 1);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_lamp.presses == 1 && g_lamp.given.size() == 3 && std::ranges::all_of(g_lamp.given, [](const ed::ToolInput& in) { return in.button == ed::ToolButton::Right; }));
    JAGE_CHECK(v.s.view_neutral_light.turn == 15 && v.s.camera.yaw == yaw && g_lamp.released == ed::ToolButton::None);
    send("up", 330, false);
    JAGE_CHECK(g_lamp.released == ed::ToolButton::Right && !ed::scene_view(v.s).drag_held && ed::tool_button(v.s) == ed::ToolButton::None && v.s.active()->undo->undo_count() == steps);
    // without the key the camera has it
    send("down", 300, false);
    JAGE_CHECK(fly.active && g_lamp.presses == 1);
    send("up", 300, false);
    // and by command
    const ed::CommandResult dragged = v.s.run("tool.drag", obj({{"points", points}, {"button", j::Value("right")}, {"shift", j::Value(true)}}));
    JAGE_CHECK(dragged.ok && dragged.value.find("taken")->as_bool() && dragged.value.find("steps")->as_int() == 0 && v.s.view_neutral_light.turn == 35);
    JAGE_CHECK(!v.s.run("tool.drag", obj({{"points", points}, {"button", j::Value("right")}})).ok);
    g_lamp = {};
}

// Acceptance: a tool that wants no outline draws none around the selection, which stays, and the next tool brings it back.
JAGE_TEST(view_tool, a_tool_without_an_outline_hides_that_of_the_selection_while_it_is_chosen) {
    if (!jage::test::require_native_backend("a tool without an outline in the Scene view")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    g_lamp = {};
    g_lamp.on = true;
    JAGE_CHECK(v.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(v.f.red.str())})}})).ok);
    const auto outlined = [&](const char* tool) {
        JAGE_CHECK(v.s.run("tool.scene", obj({{"tool", j::Value(tool)}})).ok);
        (void)v.pixel(0, 0.5f, 0.8f);
        return ed::scene_view(v.s).stats().selected_slots;
    };
    const std::uint32_t with = outlined("test.sheet");
    JAGE_CHECK(with > 0 && outlined("test.lamp") == 0 && v.s.primary() == v.f.red && outlined("test.sheet") == with);
    g_lamp = {};
}

JAGE_TEST(view_tool, twelve_pen_points_of_one_frame_arrive_as_twelve_with_their_pressure) {
    if (!jage::test::require_native_backend("the points of a pen")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    (void)v.pixel(0, 0.5f, 0.8f);
    v.send("down", -0.3f, 0.2f, 0.8f, 0.05f);
    JAGE_CHECK(!g_sheet.press.on_handle && g_sheet.press.input.mesh == 1 && g_sheet.press.input.pen);
    for (int i = 1; i <= 12; ++i) v.send("move", -0.3f + 0.04f * static_cast<float>(i), 0.2f + 0.02f * static_cast<float>(i), 0.8f, static_cast<float>(i) / 12);
    JAGE_CHECK(g_sheet.given.empty());
    v.s.tick(1.0f / 60);
    std::printf("    %zu points in %d calls\n", g_sheet.given.size(), g_sheet.drags);
    JAGE_CHECK(g_sheet.given.size() == 12 && g_sheet.drags == 1);
    for (std::size_t i = 0; i < g_sheet.given.size(); ++i) {
        const ed::ToolInput& in = g_sheet.given[i];
        const float n = static_cast<float>(i + 1), u = (0.1f + 0.04f * n) / 0.8f, w = (0.1f + 0.02f * n) / 0.8f;
        JAGE_CHECK(in.pen && in.pressure == n / 12 && in.tilt_x == 0.25f && in.hits && in.mesh == 1);
        JAGE_CHECK(std::fabs(in.place.uv[0] - u) < 0.01f && std::fabs(in.place.uv[1] - w) < 0.01f && in.place.triangle == (w > u ? 1u : 0u));
    }
    v.send("up", 0.18f, 0.44f, 0.8f, 0);
    JAGE_CHECK(g_sheet.given.size() == 12);
}

namespace {
const ed::ViewTool& view_tool_named(std::string_view id) { return *std::ranges::find(ed::view_tool_registry.all(), id, &ed::ViewTool::id); }
// The background workers stand still until `go`: a mesh asked for meanwhile stays unread.
class HeldReads {
public:
    HeldReads() {
        for (unsigned i = 0; i < jage::jobs::worker_count(); ++i) {
            jage::jobs::JobDesc d;
            d.name = "test.held";
            d.subsystem = "test";
            d.background = true;
            d.signal = &done_;
            d.fn = [this] { while (!open_.load()) p::sleep_ns(100'000); };
            jage::jobs::run(std::move(d));
        }
    }
    ~HeldReads() { open_.store(true); jage::jobs::wait(done_); }
    HeldReads(const HeldReads&) = delete;
    HeldReads& operator=(const HeldReads&) = delete;
private:
    std::atomic<bool> open_{false};
    jage::jobs::Counter done_;
};
// A stroke of two moves over the red box.
void stroke_red(SheetView& v, float y) {
    v.send("down", -1.7f, y, 0.5f);
    v.send("move", -1.5f, y, 0.5f);
    v.send("move", -1.3f, y, 0.5f);
    v.send("up", -1.3f, y, 0.5f);
}
}  // namespace

JAGE_TEST(view_tool, strokes_over_a_mesh_that_is_still_read_wait_whole_and_a_read_mesh_is_kept) {
    if (!jage::test::require_native_backend("a stroke before its mesh")) return;
    const jage::jobs::ScopedStart pool(4);
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    g_sheet.scene = true;
    (void)v.pixel(0, 0.5f, 0.8f);
    {
        const HeldReads held;
        stroke_red(v, 0.4f);
        stroke_red(v, 0.6f);
        JAGE_CHECK(g_sheet.presses == 0 && g_sheet.given.empty());
    }
    for (const jage::test::HangDeadline deadline(60); deadline.open() && g_sheet.releases < 2;) { v.s.tick(1.0f / 60); p::sleep_ns(1'000'000); }
    JAGE_CHECK(g_sheet.presses == 2 && g_sheet.releases == 2 && g_sheet.cancels == 0 && g_sheet.given.size() == 4 && g_sheet.press.input.hits);
    for (const ed::ToolInput& in : g_sheet.given) JAGE_CHECK(in.hits && in.place.mesh != 0 && in.place.object == v.f.red);
    // another asset changed: the next press finds the mesh read
    v.s.touch("assets");
    const HeldReads held;
    stroke_red(v, 0.5f);
    JAGE_CHECK(g_sheet.presses == 3 && g_sheet.releases == 3);
}

JAGE_TEST(view_tool, another_tool_ends_a_finished_stroke_and_play_takes_a_held_drag_back_before_it_runs) {
    if (!jage::test::require_native_backend("the end of a stroke")) return;
    const jage::jobs::ScopedStart pool(4);
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    g_sheet.scene = true;
    (void)v.pixel(0, 0.5f, 0.8f);
    {
        const HeldReads held;
        stroke_red(v, 0.4f);
    }
    JAGE_CHECK(v.s.run("tool.move").ok);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.releases == 1 && g_sheet.cancels == 0 && g_sheet.given.size() == 2);
    JAGE_CHECK(v.s.run("tool.scene", obj({{"tool", j::Value("test.sheet")}})).ok);
    (void)v.pixel(0, 0.5f, 0.8f);
    const std::size_t steps = v.s.active()->undo->undo_count();
    const auto hash = v.s.active()->doc->content_hash();
    g_sheet.moves = v.f.red.str();
    v.send("down", 0.4f, 0.9f, 0.8f);
    v.send("move", 0.9f, 1.3f, 0.8f);
    v.s.tick(1.0f / 60);
    JAGE_CHECK(g_sheet.press.on_handle && v.s.active()->undo->undo_count() == steps + 1);
    JAGE_CHECK(v.s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
    JAGE_CHECK(v.s.playing() && g_sheet.cancels == 1 && !g_sheet.played && std::fabs(g_sheet.at[2].x - 0.4f) < 1e-4f);
    JAGE_CHECK(v.s.active()->undo->undo_count() == steps && v.s.active()->doc->content_hash() == hash);
    JAGE_CHECK(v.s.run("play.stop").ok);
}

JAGE_TEST(view_tool, a_tools_mesh_takes_a_material_the_index_meets_later_and_loses_colours_it_no_longer_gives) {
    if (!jage::test::require_native_backend("a library's mesh in the Scene view")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    g_sheet.material = "materials/Late.material.json";
    g_sheet.colours.assign(4, {1, 0, 0, 1});
    ++g_sheet.revision;
    const std::array<int, 3> behind = v.pixel(0, 0.5f, 0.8f);
    JAGE_CHECK(v.s.run("material.new", obj({{"name", j::Value("Late")}, {"shader", j::Value("Flat")}})).ok);
    JAGE_CHECK(v.s.run("asset.scan").ok);
    const std::array<int, 3> red = v.pixel(0, 0.5f, 0.8f);
    g_sheet.colours.clear();
    ++g_sheet.revision;
    const std::array<int, 3> white = v.pixel(0, 0.5f, 0.8f);
    std::printf("    without its material %d %d %d, with colours %d %d %d, without %d %d %d\n", behind[0], behind[1], behind[2], red[0], red[1], red[2], white[0], white[1], white[2]);
    JAGE_CHECK(behind[1] > behind[0] + 40 && red[0] > red[1] + 40 && std::abs(white[0] - white[1]) < 40);
}

JAGE_TEST(view_tool, another_button_in_a_stroke_turns_no_camera_and_the_stroke_ends_with_its_own) {
    if (!jage::test::require_native_backend("two buttons")) return;
    SheetView v;
    if (v.canvas == nullptr) { JAGE_CHECK(false); return; }
    (void)v.pixel(0, 0.5f, 0.8f);
    using Button = jage::ui::PointerButton;
    const jage::ui::Rect r = v.canvas->box().world;
    const auto at = [&](float x, Button button) {
        const float w[3] = {x, 0.3f, 0.8f};
        float px = 0, py = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(v.s.camera, r.width, r.height, w, px, py, depth));
        return jage::ui::PointerEvent{r.x + px, r.y + py, button};
    };
    const float yaw = v.s.camera.yaw;
    int strokes = 0;
    for (const Button first : {Button::Left, Button::Right}) {
        v.doc.pointer_down(at(-0.3f, Button::Left));
        v.doc.pointer_down(at(-0.3f, Button::Right));
        v.doc.pointer_move(at(0, Button::None));
        v.doc.pointer_up(at(0, first));
        v.doc.pointer_up(at(0, first == Button::Left ? Button::Right : Button::Left));
        v.s.tick(1.0f / 60);
        const std::size_t given = g_sheet.given.size();
        v.doc.pointer_move(at(0.2f, Button::None));
        v.s.tick(1.0f / 60);
        ++strokes;
        JAGE_CHECK(g_sheet.presses == strokes && g_sheet.releases == strokes && given == static_cast<std::size_t>(strokes) && g_sheet.given.size() == given && v.s.camera.yaw == yaw);
    }
}

JAGE_TEST(view_tool, a_saved_scene_holds_nothing_of_a_tools_mesh) {
    if (!jage::test::require_native_backend("the edit stage")) return;
    SheetView v;
    const std::map<std::string, std::string> files = texts_below(v.f.dir, {"scenes/"});
    const auto hash = v.s.active()->doc->content_hash();
    const std::array<int, 3> sheet = v.pixel(0, 0.5f, 0.8f);
    JAGE_CHECK(sheet[1] > sheet[0] + 40 && v.s.active()->doc->content_hash() == hash && !v.s.active()->dirty);
    JAGE_CHECK(v.s.run("scene.save").ok && texts_below(v.f.dir, {"scenes/"}) == files);
}

// The picture of the figures is the judge: where it shows one in its step a ray meets one, and what it met is named in the rest form.
JAGE_TEST(view_tool, a_hit_on_a_walking_figure_names_its_triangle_and_its_place_at_rest) {
    if (!jage::test::require_native_backend("a posed figure")) return;
    const Animated f = make_animated("editor-view-tool-pose");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    s.select({f.hero}, f.hero);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(3.2)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.1)}, {"fov", j::Value(50.0)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(view.render_now(error) && s.run("preview.clip", obj({{"clip", j::Value("Walk")}})).ok && s.run("preview.step", obj({{"seconds", j::Value(0.5)}})).ok);
    for (int i = 0; i < 60 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
    int shown = 0, met = 0, other = 0;
    float moved = 0;
    ed::ToolInput soon;
    for (double y = 20; y < 176; y += 8)
        for (double x = 120; x < 200; x += 8) {
            const ed::CommandResult drawn = pick(s, x, y, "none");
            const bool figure = drawn.ok && !drawn.value.find("hits")->as_array().empty();
            const ed::CommandResult r = s.run("viewport.surface", obj({{"x", j::Value(x + 0.5)}, {"y", j::Value(y + 0.5)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
            JAGE_CHECK(r.ok);
            const bool hit = r.ok && r.value.find("hit")->as_bool();
            shown += figure ? 1 : 0;
            met += figure && hit ? 1 : 0;
            other += figure != hit ? 1 : 0;
            if (!hit) continue;
            soon.x = static_cast<float>(x + 0.5);
            soon.y = static_cast<float>(y + 0.5);
            const j::Array &at = r.value.find("position")->as_array(), &rest = r.value.find("rest")->as_array(), &w = r.value.find("weights")->as_array();
            double way = 0;
            for (std::size_t c = 0; c < 3; ++c) way += (at[c].as_double() - rest[c].as_double()) * (at[c].as_double() - rest[c].as_double());
            moved = std::max(moved, static_cast<float>(std::sqrt(way)));
            JAGE_CHECK(std::fabs(w[0].as_double() + w[1].as_double() + w[2].as_double() - 1) < 1e-4 && r.value.find("object") != nullptr && r.value.find("mesh") != nullptr);
        }
    std::printf("    the picture shows the figure at %d points, a ray meets it at %d; they differ at %d; the farthest place is %.2f m from its rest\n", shown, met, other, static_cast<double>(moved));
    JAGE_CHECK(shown > 30 && other <= shown / 10 && moved > 0.1f);
    // a ray that does not wait has the last finished pose, and the figure's own one as soon as a job made it
    const ed::ViewTool& tool = view_tool_named("test.sheet");
    JAGE_CHECK(s.run("preview.step", obj({{"seconds", j::Value(0.02)}})).ok && ed::tool_surface(s, tool, kWf, kHf, soon, false) && soon.hits);
    ed::ToolInput sure = soon;
    for (const jage::test::HangDeadline deadline(60); deadline.open();) {
        (void)ed::tool_surface(s, tool, kWf, kHf, soon, false);
        (void)ed::tool_surface(s, tool, kWf, kHf, sure, true);
        if (soon.hits == sure.hits && soon.surface.distance == sure.surface.distance) break;
    }
    JAGE_CHECK(soon.hits && soon.surface.distance == sure.surface.distance && soon.place.triangle == sure.place.triangle);
}

JAGE_TEST(scene_tool, the_triangles_in_a_box_come_in_pages_with_their_drawn_side) {
    if (!jage::test::require_native_backend("the drawn triangles")) return;
    const Fixture f = make_project("editor-triangles");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    frame_boxes(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    ed::TriangleQuery q;
    q.lo = {-0.6f, -0.1f, -0.6f};
    q.hi = {0.6f, 1.1f, 0.6f};
    std::vector<ed::SurfaceTriangle> all(64);
    const ed::TriangleAnswer whole = ed::triangles_in_box(s, q, all);
    std::printf("    %zu of %zu triangles\n", whole.written, whole.total);
    JAGE_CHECK(whole.written == 12 && whole.total == 12 && !whole.pending);
    if (whole.written != 12) return;
    all.resize(12);
    for (const ed::SurfaceTriangle& t : all) {
        const float u[3] = {t.b.x - t.a.x, t.b.y - t.a.y, t.b.z - t.a.z}, v[3] = {t.c.x - t.a.x, t.c.y - t.a.y, t.c.z - t.a.z};
        const float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        const float out[3] = {(t.a.x + t.b.x + t.c.x) / 3, (t.a.y + t.b.y + t.c.y) / 3 - 0.5f, (t.a.z + t.b.z + t.c.z) / 3};
        JAGE_CHECK(n[0] * out[0] + n[1] * out[1] + n[2] * out[2] > 0);
        JAGE_CHECK(t.entity != 0 && t.entity == all[0].entity && t.flags == (ed::SurfaceTriangle::kTwoSided | ed::SurfaceTriangle::kStatic));
    }
    std::vector<ed::SurfaceTriangle> paged, page(5);
    for (;;) {
        q.first = paged.size();
        const ed::TriangleAnswer a = ed::triangles_in_box(s, q, page);
        JAGE_CHECK(a.total == 12);
        if (a.written == 0) break;
        paged.insert(paged.end(), page.begin(), page.begin() + static_cast<std::ptrdiff_t>(a.written));
    }
    bool same = paged.size() == all.size();
    for (std::size_t i = 0; same && i < all.size(); ++i) same = paged[i].a.x == all[i].a.x && paged[i].b.y == all[i].b.y && paged[i].c.z == all[i].c.z;
    JAGE_CHECK(same);
    q.first = 0;
    const std::uint64_t green = all[0].entity;
    q.skip = {&green, 1};
    JAGE_CHECK(ed::triangles_in_box(s, q, page).total == 0);
    q.skip = {};
    q.lo = {-3, 0, -1};
    q.hi = {3, 2, 1};
    JAGE_CHECK(ed::triangles_in_box(s, q, page).total == 48);
    q.only = {&green, 1};
    JAGE_CHECK(ed::triangles_in_box(s, q, page).total == 12);
    q.only = {};
    q.lo = {0.4f, 0.45f, 0.1f};
    q.hi = {0.6f, 0.55f, 0.2f};
    const std::size_t side = ed::triangles_in_box(s, q, page).total;
    JAGE_CHECK(side == 1 || side == 2);
}

// Bug: with no input after the scene opened the view came to rest on the layer clouds, or half way through the fade; a picture showed them too.
JAGE_TEST(viewport, the_view_draws_on_until_the_clouds_stand_and_a_picture_takes_them_whole) {
    if (!jage::test::require_native_backend("the Scene View's clouds")) return;
    namespace wk = jage::weather;
    const Fixture f = make_project("viewport-clouds");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("sky.set", obj({{"time_of_day", j::Value(11.0)}})).ok && s.run("weather.set", obj({{"preset", j::Value("Scattered")}, {"cloud_tier", j::Value("Volumetric")}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    // an empty cache per run: the noises take longer than the first frames
    struct Cache {
        std::string dir;
        explicit Cache(std::string at) : dir(std::move(at)) { wk::set_cloud_noise_directory(dir); }
        ~Cache() { wk::set_cloud_noise_directory({}); }
    } const cache(f.dir_owner->child("noise"));
    JAGE_CHECK(view.render_now(error, false));
    if (view.renderer() == nullptr) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    const wk::RenderStats first = wk::render_stats(*view.renderer());
    JAGE_CHECK(first.layer_clouds && !first.volumetric_clouds && view.stale());
    // a picture at once: whole clouds, whatever the window's frames show
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(view.picture(&rgba, false, true, error) && rgba.size() == std::size_t{kW} * kH * 4);
    const wk::RenderStats taken = wk::render_stats(*view.renderer());
    JAGE_CHECK(taken.volumetric_clouds && taken.cloud_fade == 1);
    // a new renderer over another empty cache, frames as a window draws them and no input: it rests on whole clouds
    const Cache again(f.dir_owner->child("noise-2"));
    ed::Session t;
    JAGE_CHECK(t.open_project(f.dir, error) && t.open_scene("main", error) != nullptr);
    JAGE_CHECK(t.run("sky.set", obj({{"time_of_day", j::Value(11.0)}})).ok && t.run("weather.set", obj({{"preset", j::Value("Scattered")}, {"cloud_tier", j::Value("Volumetric")}})).ok);
    ed::SceneView& live = ed::scene_view(t);
    live.set_size(kW, kH);
    std::size_t frames = 0, layer = 0;
    const std::int64_t until = p::monotonic_ns() + 120'000'000'000;
    do {
        JAGE_CHECK(live.render_now(error, false));
        ++frames;
        if (live.renderer() != nullptr && wk::render_stats(*live.renderer()).layer_clouds) ++layer;
    } while (live.stale() && p::monotonic_ns() < until);
    const wk::RenderStats rest = live.renderer() != nullptr ? wk::render_stats(*live.renderer()) : wk::RenderStats{};
    std::printf("    at rest after %zu frames, %zu of them on the layer: volumetric %d, fade %.2f\n", frames, layer, rest.volumetric_clouds ? 1 : 0, static_cast<double>(rest.cloud_fade));
    JAGE_CHECK(!live.stale() && rest.volumetric_clouds && rest.cloud_fade == 1);
}

JAGE_TEST(viewport, an_unrigged_face_previews_the_same_in_between_from_slider_and_clip) {
    if (!jage::test::require_native_backend("shape preview")) return;
    jage::animation::link_animation_components();
    const jage::test::TempDir project("jage-face-preview", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(project.path(), "Face", error));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/face.fbx", bytes));
    JAGE_CHECK(p::write_file(p::join(project.path(), "assets/face.fbx"), bytes));
    { a::Database db(project.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    JAGE_CHECK(s.open_project(project.path(), error) && s.open_scene("main", error) != nullptr);
    const auto placed = s.run("model.place", obj({{"path", j::Value("face.fbx")}}));
    if (!placed.ok) { JAGE_CHECK(false); return; }
    const auto id = *placed.value.find("created");
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", json(R"({"x":0.5,"y":0.5,"z":2,"yaw":0,"pitch":0,"fov":50})")).ok);
    auto& view = ed::scene_view(s);
    view.set_size(kW, kH);
    auto frame = [&] {
        std::vector<std::uint8_t> image;
        for (int i = 0; i < 16 && (i == 0 || view.stale()); ++i) JAGE_CHECK(view.render_now(error));
        JAGE_CHECK(view.read_display(image, error));
        return image;
    };
    const auto set = [&](double value) {
        JAGE_CHECK(s.run("anim.shape.set", obj({{"id", id}, {"name", j::Value("Smile")}, {"weight", j::Value(value)}})).ok);
        return frame();
    };
    const auto half = set(0.5);
    const auto middle = set(0.75);
    const auto full = set(1);
    JAGE_CHECK(jage::rhi::compare_reference(half, middle, 4) > 50);
    JAGE_CHECK(jage::rhi::compare_reference(middle, full, 4) > 50);
    JAGE_CHECK(s.run("anim.shape.set", obj({{"id", id}, {"name", j::Value("Smile")}})).ok);
    JAGE_CHECK(s.run("preview.clip", obj({{"id", id}, {"clip", j::Value("Grin")}, {"time", j::Value(0.75)}})).ok);
    JAGE_CHECK(jage::rhi::compare_reference(middle, frame(), 4) == 0);
}

namespace {
// A tool that lays leaves along its strokes, near ones closer together; where an eraser point reaches nothing grows.
constexpr const char* kVineSource = R"cs(using System.Collections.Generic;
using Jage;
using Jage.Components;
[assembly: Jage.Game(typeof(Vines.Game))]
namespace Vines {
public sealed class Game : IGame { public void Setup(GameSetup game) { } }
[Component("VineSettings")] public partial struct VineSettings { public float width; public int bend; }
[SceneTool("Vine", Version = 2, Reach = 0.5f)]
public sealed class Vine : SceneTool<VineSettings> {
    public override void Compute(SceneToolWork work, in VineSettings settings) {
        if (work.Surface.Length == 0 || System.IO.File.ReadAllText(work.ProjectFile("assets/materials/leaf.material.json")).Length == 0) return;
        float half = settings.width > 0 ? settings.width / 2 : 0.1f;
        work.LevelHeights(0.05f, 0.001f);
        uint strokes = 0;
        foreach (var p in work.Points) strokes = p.stroke + 1 > strokes ? p.stroke + 1 : strokes;
        for (int level = 0; level < 2; ++level) {
            var at = new List<Vec3>();
            var up = new List<Vec3>();
            var indices = new List<int>();
            for (uint stroke = 0; stroke < strokes; ++stroke)
                foreach (var p in work.Line(stroke, level == 0 ? 0.05f : 0.2f)) {
                    if (work.Cancelled) return;
                    bool grows = !p.erase;
                    foreach (var e in work.Points) if (e.erase && (e.position - p.position).Length < e.radius) grows = false;
                    if (!grows) continue;
                    var side = Vec3.Cross(p.normal, new Vec3(0.3f, 0.9f, 0.1f)).Normalized * half;
                    var along = Vec3.Cross(p.normal, side);
                    var middle = p.position + p.normal * 0.02f;
                    int first = at.Count;
                    foreach (var corner in new[] { middle - side - along, middle + side - along, middle + side + along, middle - side + along }) { at.Add(corner); up.Add(p.normal); }
                    foreach (int i in new[] { 0, 1, 2, 0, 2, 3 }) indices.Add(first + i);
                }
            var mesh = work.Mesh(0, level);
            mesh.Positions = at.ToArray();
            mesh.Normals = up.ToArray();
            mesh.Part("materials/leaf.material.json", indices.ToArray());
        }
    }
}
}
)cs";

// A second tool that asks the engine what a run beside the frame may not.
constexpr const char* kAskSource = R"cs(using Jage;
using Jage.Components;
using Jage.Input;
namespace Vines {
[SceneTool("Asks")]
public sealed class Asks : SceneTool<VineSettings> {
    public override void Compute(SceneToolWork work, in VineSettings settings) { if (Keyboard.Current != null) work.Mesh(); }
}
}
)cs";

// Two more whose stroke does not end well before a repair: one that throws, one that never looks whether it is still wanted.
std::string bad_tool(const char* name, const char* body) {
    return "using Jage;\nusing Jage.Components;\nnamespace Vines {\n[SceneTool(\"" + std::string(name) + "\", Reach = 0.5f)]\npublic sealed class " + name +
           " : SceneTool<VineSettings> {\n    public override void Compute(SceneToolWork work, in VineSettings settings) { " + body + " }\n}\n}\n";
}
constexpr const char* kFailsBody = "throw new System.InvalidOperationException(\"no leaf today\");";
constexpr const char* kEndlessBody = "var since = System.Diagnostics.Stopwatch.StartNew(); while (since.Elapsed.TotalSeconds < 900 && !System.IO.File.Exists(work.ProjectFile(\"stop\"))) { }";
constexpr const char* kRepairedBody = "new Vine().Compute(work, settings);";

constexpr double kStrokeWait = 180;  // seconds, a limit only a hang reaches

struct VineFixture {
    Fixture f;
    ed::Session s;
    std::string error;
    bool hung = false;
    explicit VineFixture(const char* tag) : f(make_project(tag)) {
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/materials")) && p::create_directories(p::join(f.dir, "source")));
        JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), kVineSource));
        JAGE_CHECK(p::write_text(p::join(f.dir, "assets/materials/leaf.material.json"), R"({"format": "jage-material", "version": 2, "name": "Leaf", "shader": "Lit", "schema": "UrpSurfaceMaterial", "properties": {"_BaseColor": [0.95, 0.9, 0.05, 1.0], "_Cull": 0.0}, "textures": {}})"));
        JAGE_CHECK(s.open_project(f.dir, error) && s.run("asset.scan").ok && s.open_scene("main", error) != nullptr);
        frame_boxes(s);
        ed::scene_view(s).set_size(kW, kH);
        build();
    }
    void build() {
        const ed::CommandResult loaded = run_compile(s, "script.schemas");
        if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
        JAGE_CHECK(loaded.ok);
        draw();
    }
    ed::SceneTools& tools() { return ed::scene_tools(s); }
    bool frame() {
        s.tick(1.0f / 60);
        ed::edit_systems(s).wait_checked();
        if (!ed::scene_view(s).stale() || ed::scene_view(s).render_now(error)) return true;
        std::printf("    %s\n", error.c_str());
        return false;
    }
    // Steps until `over`, their time printed from a second on; false where the limit or a failed step ended them. After a hang the next waits are short.
    bool wait(const char* what, const std::function<bool()>& over, const std::function<bool()>& step) {
        const std::int64_t start = p::monotonic_ns();
        bool reached = false;
        for (const jage::test::HangDeadline limit(hung ? 5.0 : kStrokeWait); step() && !(reached = over()) && limit.open();) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const double took = static_cast<double>(p::monotonic_ns() - start) / 1e9;
        if (took >= 1) std::printf("    %s took %.1f s\n", what, took);
        if (!reached) std::printf("    still: %s, %zu drafts; %s\n", tools().status().c_str(), tools().growing(), view_waits(s).c_str());
        hung = hung || !reached;
        return reached;
    }
    // Frames until no stroke is on its way and the picture is still. Without `strokes` one that failed may stay.
    bool rest(bool strokes = true) {
        return wait("the rest", [&] {
            return !ed::scene_view(s).stale() && !tools().waiting() && (!strokes || tools().growing() == 0) && (tools().status().empty() || (!strokes && tools().outdated()));
        }, [&] { return frame(); });
    }
    void draw() { JAGE_CHECK(rest(false)); }
    bool frames_until(const char* what, const std::function<bool()>& over) { return wait(what, over, [&] { return frame(); }); }
    // Frames until the one stroke's Compute runs, or nothing but another step holds it.
    bool computes() { return frames_until("the start of its Compute", [&] { return tools().growing() == 1 && !tools().waiting(); }); }
    // Frames for a time, whatever the strokes do.
    void run_for(double seconds) {
        for (const std::int64_t until = p::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9); p::monotonic_ns() < until; std::this_thread::sleep_for(std::chrono::milliseconds(2))) JAGE_CHECK(frame());
    }
    void in_window(bool on) { s.frame_loop = s.watch_in_background = s.open_world_in_background = on; }
    // Ticks alone, the Scene view behind another tab or without a window, until `over`.
    bool ticks(const char* what, const std::function<bool()>& over) { return wait(what, over, [&] { s.tick(1.0f / 60); return true; }); }
    // As a frame of the editor starts a held Play.
    bool plays() { if (ed::scene_view(s).shaders_ready() && s.play_written()) (void)s.start_ready_play(); return s.playing(); }
    bool set_width(const std::string& of, double w) { return s.run("property.set", obj({{"id", j::Value(of)}, {"type", j::Value("VineSettings")}, {"field", j::Value("width")}, {"value", j::Value(w)}})).ok; }
    // One across the green box, the pointer released at its end.
    void stroke() { JAGE_CHECK(event("down", -0.3f, 0.5f, 0.5f) && event("move", 0, 0.5f, 0.5f) && event("move", 0.3f, 0.5f, 0.5f) && event("up", 0.3f, 0.5f, 0.5f)); }
    bool said(std::string_view text) const { return std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.find(text) != std::string::npos; }); }
    // The colour at a point of the world: 0 red, 1 green, 2 blue, 3 the leaf's yellow, -1 none.
    int shown(float x, float y, float z) {
        double px = 0, py = 0;
        pixel_of(s, x, y, z, px, py);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(ed::scene_view(s).read_display(rgba, error));
        const std::uint8_t* c = &rgba[(static_cast<std::size_t>(py) * kW + static_cast<std::size_t>(px)) * 4];
        if (c[0] > c[2] + 60 && c[1] > c[2] + 60) return 3;
        for (int i = 0; i < 3; ++i) if (c[i] > c[(i + 1) % 3] + 40 && c[i] > c[(i + 2) % 3] + 40) return i;
        return -1;
    }
    bool event(const char* kind, float x, float y, float z, bool ctrl = false) {
        double px = 0, py = 0;
        pixel_of(s, x, y, z, px, py);
        jage::ui::PointerEventRef ev{kind, static_cast<float>(px), static_cast<float>(py), 1, 0, 0, false, ctrl, false};
        return tools().pointer(ev, static_cast<float>(px), static_cast<float>(py), kWf, kHf);
    }
    // The project's scenes and what the tools made, without cache/, where the undo keeps the bytes a step replaced.
    std::map<std::string, std::string> files() const {
        std::map<std::string, std::string> out = texts_below(f.dir, {"scenes/", "generated/"});
        std::erase_if(out, [](const auto& file) { return file.first.starts_with("/cache/"); });
        return out;
    }
    std::vector<std::string> models() const {
        std::vector<std::string> out;
        for (const auto& [path, text] : files()) if (path.ends_with(".glb")) out.push_back(path);
        return out;
    }
    // Whether the tools made `count` models; else prints them and the Console's last lines.
    bool holds(std::size_t count) {
        const std::vector<std::string> made = models();
        if (made.size() == count) return true;
        std::printf("    %zu models instead of %zu:", made.size(), count);
        for (const std::string& path : made) std::printf(" %s", path.c_str());
        std::printf("; %zu drafts, status '%s'\n", tools().growing(), tools().status().c_str());
        for (std::size_t n = s.console().size(), at = n > 12 ? n - 12 : 0; at < n; ++at) std::printf("    console: %s\n", s.console()[at].message.c_str());
        return false;
    }
    std::string bytes(const std::string& path) {
        std::vector<std::uint8_t> b;
        JAGE_CHECK(p::read_file(f.dir + path, b));
        return std::string(b.begin(), b.end());
    }
};
bool vine_ready() {
    jage::scripting::Toolchain tc;
    return jage::test::require_native_backend("the project's scene tools") && jage::test::require_csharp(tc);
}
}  // namespace

// A stroke shows its meshes while it runs and touches no document; its end is one step with one model, which an undo takes back whole.
JAGE_TEST(stroke_tools, a_stroke_shows_while_it_runs_and_ends_as_one_step) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke");
    ed::Session& s = v.s;
    JAGE_CHECK(s.run("scene.save").ok);
    const std::map<std::string, std::string> before = v.files();
    const ed::CommandResult chosen = s.run("tool.scene", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}}));
    if (!chosen.ok) std::printf("    %s\n", chosen.error.c_str());
    JAGE_CHECK(chosen.ok && s.tool == "scene:Vines.Vine" && v.shown(0, 0.5f, 0.5f) == 1);
    const std::size_t steps = s.undo_mark();
    const std::uint64_t revision = s.active()->revision;
    JAGE_CHECK(v.event("move", -0.3f, 0.5f, 0.5f) && v.event("down", -0.3f, 0.5f, 0.5f) && v.event("move", 0, 0.5f, 0.5f) && v.event("move", 0.3f, 0.5f, 0.5f));
    JAGE_CHECK(v.rest(false) && v.tools().growing() == 1 && v.shown(0, 0.5f, 0.5f) == 3);
    JAGE_CHECK(s.active()->revision == revision && s.undo_mark() == steps && v.files() == before);
    JAGE_CHECK(v.event("up", 0.3f, 0.5f, 0.5f) && v.rest() && v.shown(0, 0.5f, 0.5f) == 3);
    JAGE_CHECK(s.undo_mark() == steps + 1 && v.models() == std::vector<std::string>{"/assets/generated/vine/vine-1.glb"});
    const sc::LocalId made = s.primary();
    const sc::Entity* e = s.active()->doc->find(made);
    JAGE_CHECK(e != nullptr && e->name == "Vine" && e->components.contains("VineSettings") && e->children.size() == 1);
    if (e == nullptr || e->children.size() != 1) return;
    const sc::Entity* patch = s.active()->doc->find(e->children[0]);
    JAGE_CHECK(patch->components.contains("LodGroup") && patch->children.size() == 2);
    const j::Value recipe = s.run("tool.recipe").value;
    JAGE_CHECK(recipe.find("current")->as_bool() && recipe.find("version")->as_double() == 2);
    std::printf("    %zu points\n", recipe.find("points")->as_array().size());
    JAGE_CHECK(recipe.find("points")->as_array().size() >= 2 && recipe.find("points")->as_array().size() <= 4);  // a straight run keeps its ends

    // Ctrl erases in the selected object
    JAGE_CHECK(v.event("down", 0, 0.5f, 0.5f, true) && v.event("up", 0, 0.5f, 0.5f, true) && v.rest());
    JAGE_CHECK(v.shown(0, 0.5f, 0.5f) == 1 && v.shown(-0.3f, 0.5f, 0.5f) == 3 && s.undo_mark() == steps + 2 && v.models().size() == 1);
    JAGE_CHECK(s.run("edit.undo").ok && v.rest() && v.shown(0, 0.5f, 0.5f) == 3);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("scene.save").ok && v.rest() && v.shown(0, 0.5f, 0.5f) == 1);
    JAGE_CHECK(v.files() == before && s.active()->doc->find(made) == nullptr);
    s.shutdown();
}

// A change of the settings grows the object again and is one step with it; a changed copy gets a model of its own.
JAGE_TEST(stroke_tools, settings_grow_the_object_again_and_a_changed_copy_gets_its_own_model) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-settings");
    ed::Session& s = v.s;
    const j::Value points = json("[[-0.3, 0.5, 0.5], [0.3, 0.5, 0.5]]");
    const ed::CommandResult made = s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"points", points}, {"radius", j::Value(0.2)}, {"seed", j::Value(7)}}));
    if (!made.ok) std::printf("    %s\n", made.error.c_str());
    JAGE_CHECK(made.ok && v.models().size() == 1);
    if (!made.ok) return;
    const std::string first = "/assets/generated/vine/vine-1.glb", id = made.value.find("id")->as_string();
    const std::string narrow = v.bytes(first);
    const auto width = [&](const std::string& of, double w) { return s.run("property.set", obj({{"id", j::Value(of)}, {"type", j::Value("VineSettings")}, {"field", j::Value("width")}, {"value", j::Value(w)}})).ok; };
    const auto current = [&] { const ed::CommandResult r = s.run("tool.recipe"); return r.ok && r.value.find("current")->as_bool(); };
    JAGE_CHECK(v.rest() && current());
    const std::size_t steps = s.undo_mark();
    JAGE_CHECK(width(id, 0.35) && v.rest() && current() && s.undo_mark() == steps + 1);
    const std::string wide = v.bytes(first);
    JAGE_CHECK(wide != narrow && v.models().size() == 1);
    JAGE_CHECK(s.run("edit.undo").ok && v.rest() && current() && v.bytes(first) == narrow && s.undo_mark() == steps);
    JAGE_CHECK(s.run("edit.redo").ok && v.rest() && current() && v.bytes(first) == wide);

    JAGE_CHECK(s.run("entity.duplicate").ok && v.rest() && s.primary().str() != id && v.models().size() == 1);
    JAGE_CHECK(width(s.primary().str(), 0.1) && v.rest() && current() && v.models().size() == 2 && v.bytes(first) == wide);
    s.select({sc::LocalId::parse(id), s.primary()}, s.primary());  // of several selected objects each one grows by its own settings
    JAGE_CHECK(v.rest() && width(id, 0.15) && v.rest() && v.bytes(first) != wide && v.models().size() == 2);
    // a client's change of an object nobody selected grows it as well, and an undo brings both back
    s.select({});
    JAGE_CHECK(v.rest());
    const std::string unselected = v.bytes(first);
    { const ed::Session::Unattended client(s); JAGE_CHECK(width(id, 0.3)); }
    JAGE_CHECK(v.rest() && v.bytes(first) != unselected && s.selection().empty() && s.run("edit.undo").ok && v.rest() && v.bytes(first) == unselected);

    // the same points, settings and seed give the same bytes, at another place too
    const ed::CommandResult again = s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"points", points}, {"radius", j::Value(0.2)}, {"seed", j::Value(7)}, {"settings", json(R"({"width": 0.0})")}}));
    if (!again.ok) std::printf("    %s\n", again.error.c_str());
    JAGE_CHECK(again.ok && v.bytes("/assets/" + again.value.find("path")->as_string()) == narrow);

    // a preset takes the settings along, as a file of its own
    JAGE_CHECK(s.run("tool.preset", obj({{"name", j::Value("Thin")}, {"save", j::Value(true)}})).ok && p::exists(p::join(v.f.dir, "presets/Vine/Thin.json")));
    JAGE_CHECK(s.run("edit.undo").ok && !p::exists(p::join(v.f.dir, "presets/Vine/Thin.json")));
    s.shutdown();
}

// A tool that asks the engine is named and stops no other; a stroke whose tool throws waits for the build that repairs it, and a close names it.
JAGE_TEST(stroke_tools, a_failing_tool_is_named_and_its_stroke_waits_for_the_repair) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-refused");
    ed::Session& s = v.s;
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Asks.cs"), kAskSource) && p::write_text(p::join(v.f.dir, "source/Fails.cs"), bad_tool("Fails", kFailsBody)));
    v.build();
    JAGE_CHECK(v.tools().list().size() == 3);
    const j::Value points = json("[[-0.3, 0.5, 0.5], [0.3, 0.5, 0.5]]");
    const ed::CommandResult r = s.run("tool.stroke", obj({{"tool", j::Value("Asks")}, {"points", points}}));
    std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(!r.ok && r.error.find("Asks") != std::string::npos && r.error.find("Keyboard") != std::string::npos);
    JAGE_CHECK(s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"points", points}})).ok && s.run("edit.undo").ok && s.run("scene.save").ok && v.rest());

    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Fails")}, {"radius", j::Value(0.2)}})).ok);
    v.stroke();
    JAGE_CHECK(v.frames_until("the failure", [&] { return v.said("no leaf today"); }));
    JAGE_CHECK(v.tools().growing() == 1 && !v.tools().waiting() && v.tools().status().find("no leaf today") != std::string::npos && v.said("no leaf today") && v.models().empty());
    const ed::CommandResult close = s.run("project.close");
    std::printf("    %s\n", close.error.c_str());
    JAGE_CHECK(!close.ok && close.error.find("a stroke of Fails") != std::string::npos);
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Fails.cs"), bad_tool("Fails", kRepairedBody)));
    v.build();
    JAGE_CHECK(v.rest() && v.models() == std::vector<std::string>{"/assets/generated/fails/fails-1.glb"} && s.active()->doc->find_name("Fails") != nullptr);
    s.shutdown();
}

// Bug: a Compute that never asks Cancelled held the window at the rebuild that repairs it, unsaved work with it.
JAGE_TEST(stroke_tools, a_tool_that_does_not_stop_holds_no_rebuild) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-endless");
    ed::Session& s = v.s;
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Endless.cs"), bad_tool("Endless", kEndlessBody)));
    v.build();
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Endless")}, {"radius", j::Value(0.2)}})).ok);
    v.stroke();
    JAGE_CHECK(v.computes() && v.tools().status() == "Growing" && v.models().empty());
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Endless.cs"), bad_tool("Endless", kRepairedBody)));
    const std::int64_t start = p::monotonic_ns();
    v.build();
    std::printf("    the rebuild took %.1f s\n", static_cast<double>(p::monotonic_ns() - start) / 1e9);
    JAGE_CHECK(v.said("Endless does not stop") && !v.said("was not collected"));
    // no build starts it again by itself, since nothing says that it repairs the tool
    v.run_for(0.5);
    JAGE_CHECK(v.tools().growing() == 1 && v.models().empty() && v.tools().status().find("Grow Again") != std::string::npos && v.tools().outdated());
    v.tools().grow_again();
    JAGE_CHECK(v.rest() && v.models().size() == 1 && s.active()->doc->find_name("Endless") != nullptr);
    // in a window the frame that unloads the scripts does not wait for it at all
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Endless.cs"), bad_tool("Endless", kEndlessBody)));
    v.build();
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Endless")}, {"radius", j::Value(0.2)}})).ok);
    v.stroke();
    JAGE_CHECK(v.computes());
    v.in_window(true);
    const std::size_t told = console_lines(s, "Endless does not stop");
    s.unload_edit_schemas();
    JAGE_CHECK(s.edit_schemas().empty() && console_lines(s, "Endless does not stop") == told);
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "stop"), ""));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    s.shutdown();
}

// Bug: in a window the run a rebuild left behind switched the repaired tool off, and Grow Again did nothing.
JAGE_TEST(stroke_tools, a_repaired_tool_grows_beside_the_run_its_rebuild_left_behind) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-repaired");
    ed::Session& s = v.s;
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Endless.cs"), bad_tool("Endless", kEndlessBody)));
    v.build();
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Endless")}, {"radius", j::Value(0.2)}})).ok);
    v.stroke();
    JAGE_CHECK(v.computes());
    v.in_window(true);
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Endless.cs"), bad_tool("Endless", kRepairedBody)));
    JAGE_CHECK(run_compile(s, "script.schemas").ok && v.ticks("the end of its wait", [&] { return v.said("Endless does not stop"); }));
    v.run_for(0.5);
    JAGE_CHECK(v.tools().growing() == 1 && v.models().empty() && v.tools().status().find("Grow Again") != std::string::npos);
    v.tools().grow_again();
    JAGE_CHECK(v.rest() && v.holds(1));
    s.select({});  // a press on the first point of the selected object moves that point
    v.stroke();
    JAGE_CHECK(v.rest() && v.holds(2));
    JAGE_CHECK(p::write_text(p::join(v.f.dir, "stop"), ""));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    s.finish_background();
    v.in_window(false);
    s.shutdown();
}

// Bug: a stroke released while another step changed the project's files was refused, and dropped.
JAGE_TEST(stroke_tools, a_stroke_released_beside_a_file_step_lands_after_it) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-files");
    ed::Session& s = v.s;
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}})).ok && v.rest());
    const std::size_t steps = s.undo_mark();
    std::atomic<bool> go{false};
    v.in_window(true);
    JAGE_CHECK(s.look_beside_frame("Rename", [&go](jage::core::Work&) { while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }, [](ed::Session&, bool) {}, v.error));
    v.stroke();
    v.run_for(1.5);
    JAGE_CHECK(v.computes() && !s.files_running().empty() && s.undo_mark() == steps && v.models().empty());
    go = true;
    JAGE_CHECK(v.rest() && s.undo_mark() == steps + 1 && v.models().size() == 1);
    s.finish_background();
    v.in_window(false);
    s.shutdown();
}

// Bug: a new object went into whatever plain scene was in front when its growth ended.
JAGE_TEST(stroke_tools, a_stroke_lands_in_the_scene_it_was_painted_in) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-scenes");
    ed::Session& s = v.s;
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}})).ok && v.rest());
    v.stroke();
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("second")}})).ok && s.active()->name == "second");
    JAGE_CHECK(v.frames_until("the wait for its scene", [&] { return v.tools().status() == "Waits for main"; }) && v.tools().growing() == 1 && !v.tools().waiting() && v.models().empty() && s.active()->doc->find_name("Vine") == nullptr);
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("main")}})).ok && v.rest() && v.models().size() == 1);
    JAGE_CHECK(s.document("main")->doc->find_name("Vine") != nullptr && s.document("second")->doc->find_name("Vine") == nullptr);
    // a client that closes the other scene leaves the stroke a person holds
    JAGE_CHECK(v.event("down", -0.3f, 0.3f, 0.5f));
    v.tools().settle([](const std::string& d) { return d == "second"; }, 0);
    JAGE_CHECK(v.tools().stroking());
    v.tools().settle([](const std::string& d) { return d == "main"; }, 0);
    JAGE_CHECK(!v.tools().stroking());
    s.shutdown();
}

// Bug: Play dropped a released stroke that still grew, and a close did not know of it.
JAGE_TEST(stroke_tools, play_and_a_close_wait_for_a_released_stroke) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-play");
    ed::Session& s = v.s;
    ed::SceneView& view = ed::scene_view(s);
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}})).ok && v.rest());
    v.in_window(true);
    v.stroke();
    s.play_waits_ns = static_cast<std::int64_t>(kStrokeWait * 1e9);
    const ed::CommandResult play = s.run("play.start", obj({{"compile", j::Value(false)}}));
    if (!play.ok) std::printf("    %s\n", play.error.c_str());
    JAGE_CHECK(play.ok && !s.playing() && s.play_ready());
    bool stands = false;
    for (const jage::test::HangDeadline limit(kStrokeWait); s.play_ready() && limit.open(); std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
        s.tick(1.0f / 60);
        if (view.stale()) JAGE_CHECK(view.render_now(v.error));
        if (!view.shaders_ready() || !s.play_written()) continue;
        stands = v.models().size() == 1 && s.active()->doc->find_name("Vine") != nullptr;
        (void)s.start_ready_play();
    }
    JAGE_CHECK(s.playing() && stands && s.play_document()->find_name("Vine") != nullptr);
    JAGE_CHECK(!s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"points", json("[[0, 0.5, 0.5]]")}})).ok);
    JAGE_CHECK(s.run("play.stop").ok && s.run("scene.save").ok && v.rest());
    s.finish_background();
    v.in_window(false);
    s.select({});
    v.stroke();
    const ed::CommandResult close = s.run("project.close");
    JAGE_CHECK(!close.ok && close.error.find("main") != std::string::npos && v.tools().growing() <= 1 && v.models().size() == 2);
    s.shutdown();
}

// Bug: a Compute ran while a tick freed the memory of the stopped game, its own arrays with it.
JAGE_TEST(stroke_tools, a_stroke_after_a_stop_grows_once_the_games_code_is_unloaded) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-code-leaves");
    ed::Session& s = v.s;
    v.in_window(true);
    JAGE_CHECK(s.run("play.start").ok && v.ticks("the start of Play", [&] { return v.plays() && s.scripts() != nullptr && !s.scripts()->units().empty(); }));
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.game_code_leaves());
        v.run_for(1);
        // the tools are types of the scripts, which load after that
        JAGE_CHECK(s.game_code_leaves() && s.script_types_loading() && s.edit_schemas().empty() && !v.tools().waiting());
    }
    JAGE_CHECK(v.ticks("the load of the script types", [&] { return s.schema_work() == 0 && !s.edit_schemas().empty(); }) && !s.game_code_leaves());
    JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}})).ok && v.rest(false));
    v.stroke();
    JAGE_CHECK(v.rest() && v.models().size() == 1 && s.active()->doc->find_name("Vine") != nullptr);
    s.finish_background();
    v.in_window(false);
    s.shutdown();
}

// Bug: tool.recipe's points given back to tool.stroke lost their strokes and their erasers.
JAGE_TEST(stroke_tools, a_recipe_given_back_makes_the_same_object) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-recipe");
    ed::Session& s = v.s;
    const ed::CommandResult made = s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}, {"seed", j::Value(7)}, {"points", json(R"([{"position": [-0.4, 0.5, 0.5]}, {"position": [-0.1, 0.5, 0.5]},
        {"position": [0.1, 0.3, 0.5], "stroke": 1}, {"position": [0.4, 0.3, 0.5], "stroke": 1}, {"position": [0.25, 0.3, 0.5], "stroke": 2, "erase": true, "radius": 0.05}])")}}));
    if (!made.ok) std::printf("    %s\n", made.error.c_str());
    JAGE_CHECK(made.ok && v.rest() && v.models().size() == 1);
    if (!made.ok || v.models().size() != 1) return;
    const std::string was = v.bytes(v.models()[0]);
    const j::Value first = s.run("tool.recipe").value;
    const ed::CommandResult again = s.run("tool.stroke", obj({{"id", j::Value("primary")}, {"replace", j::Value(true)}, {"points", *first.find("points")}}));
    if (!again.ok) std::printf("    %s\n", again.error.c_str());
    JAGE_CHECK(again.ok && v.rest());
    const j::Value second = s.run("tool.recipe").value;
    JAGE_CHECK(second.find("points")->as_array().size() == 5);
    for (std::size_t i = 0; i < 5; ++i) {
        const j::Value &a = first.find("points")->as_array()[i], &b = second.find("points")->as_array()[i];
        JAGE_CHECK(a.find("stroke")->as_double() == b.find("stroke")->as_double() && a.find("erase")->as_bool() == b.find("erase")->as_bool() && a.find("erase")->as_bool() == (i == 4));
    }
    JAGE_CHECK(v.models().size() == 1 && v.bytes(v.models()[0]).size() == was.size());
    s.shutdown();
}

// Bug: with another tab over the Scene view a pressed Play waited for good for a stroke only that view's frames let grow.
JAGE_TEST(stroke_tools, play_under_another_tab_draws_for_the_stroke_it_waits_for) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-hidden");
    ed::Session& s = v.s;
    const ed::CommandResult made = s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}, {"points", json("[[-0.3, 0.5, 0.5], [0.3, 0.5, 0.5]]")}}));
    JAGE_CHECK(made.ok && v.rest() && v.models().size() == 1);
    if (!made.ok) return;
    const std::string narrow = v.bytes(v.models()[0]);
    v.in_window(true);
    ed::scene_view(s).set_visible(false);
    s.play_waits_ns = static_cast<std::int64_t>(kStrokeWait * 1e9);
    JAGE_CHECK(v.set_width(made.value.find("id")->as_string(), 0.35) && v.tools().growing() == 0);
    s.tick(1.0f / 60);
    JAGE_CHECK(v.tools().growing() == 1 && s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
    JAGE_CHECK(v.ticks("the start of Play", [&] { return v.plays(); }) && v.bytes(v.models()[0]) != narrow && !v.said("Play starts without"));
    JAGE_CHECK(s.run("play.stop").ok);
    s.finish_background();
    v.in_window(false);
    s.shutdown();
}

// Bug: in an editor without a window no frame drew the Scene view, so a client's stroke ended after 20 s and its Play never came.
JAGE_TEST(stroke_tools, a_clients_stroke_draws_for_itself_where_no_frame_does) {
    if (!vine_ready()) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        VineFixture v("editor-stroke-headless");
        ed::Session& s = v.s;
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("later")}})).ok);  // an edit no frame has drawn
        s.frame_loop = true;
        ed::CommandResult answer;
        const auto as_client = [&](const char* name, j::Value params) { const ed::Session::Unattended client(s); return s.run(name, params); };
        const auto answered = [&](const ed::CommandResult& r) {
            return r.later && v.ticks("the answer", [&] { (void)v.plays(); const ed::Session::Unattended client(s); return r.later(s, answer); });
        };
        const ed::CommandResult stroke = as_client("tool.stroke", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(0.2)}, {"points", json("[[-0.3, 0.5, 0.5], [0.3, 0.5, 0.5]]")}}));
        JAGE_CHECK(stroke.ok && answered(stroke) && answer.ok && v.models().size() == 1);
        JAGE_CHECK(v.set_width(s.primary().str(), 0.35));
        s.tick(1.0f / 60);
        const ed::CommandResult play = as_client("play.start", obj({{"compile", j::Value(false)}, {"wait", j::Value(true)}}));
        JAGE_CHECK(play.ok && answered(play) && answer.ok && s.playing());
        JAGE_CHECK(s.run("play.stop").ok);
        s.finish_background();
        s.frame_loop = false;
        s.shutdown();
    }
    if (!started) jage::jobs::stop();
}

// Bug: a command waited without a limit for a Compute that never ends, the session's unsaved work with it, and so did a client's answer and Play.
JAGE_TEST(stroke_tools, every_wait_for_a_compute_that_never_ends_has_a_limit_and_names_the_tool) {
    if (!vine_ready()) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        VineFixture v("editor-stroke-limit");
        ed::Session& s = v.s;
        JAGE_CHECK(p::write_text(p::join(v.f.dir, "source/Endless.cs"), bad_tool("Endless", kEndlessBody)));
        v.build();
        const j::Value endless = obj({{"tool", j::Value("Endless")}, {"radius", j::Value(0.2)}, {"timeout", j::Value(1)}, {"points", json("[[-0.3, 0.5, 0.5], [0.3, 0.5, 0.5]]")}});
        const auto named = [](const ed::CommandResult& r) { std::printf("    %s\n", r.error.c_str()); return !r.ok && r.error.find("Endless did not end within 1 s") != std::string::npos; };
        // the program ends too, the run it left behind with it
        JAGE_CHECK(s.save_all(v.error));
        const std::vector<std::string_view> args{"edit", "tool.stroke", "--project", v.f.dir, "--scene", "main", "tool=Endless", "timeout=1", "points=[[-0.3,0.5,0.5],[0.3,0.5,0.5]]"};
        p::ProcessResult ran;
        const bool ended = jage::test::run_process(JAGE_CLI_BINARY, args, ran, 1);
        std::printf("    %s\n", ran.stdout_text.c_str());
        JAGE_CHECK(ended && ran.exit_code == 1 && ran.stdout_text.find("Endless did not end within 1 s") != std::string::npos);

        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("unsaved")}})).ok);
        JAGE_CHECK(named(s.run("tool.stroke", endless)) && s.active()->doc->find_name("unsaved") != nullptr && s.active()->dirty && v.tools().growing() == 0);
        v.build();  // the tool is off until then, also when nothing changed
        v.in_window(true);
        ed::CommandResult later, answer;
        { const ed::Session::Unattended client(s); later = s.run("tool.stroke", endless); }
        JAGE_CHECK(later.ok && later.later && v.ticks("the answer", [&] { const ed::Session::Unattended client(s); return later.later(s, answer); }) && named(answer));

        v.in_window(false);
        v.build();
        v.in_window(true);
        JAGE_CHECK(s.run("tool.scene", obj({{"tool", j::Value("Endless")}, {"radius", j::Value(0.2)}})).ok);
        v.stroke();
        s.play_waits_ns = 1'000'000'000;
        JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok && !s.playing());
        JAGE_CHECK(v.ticks("the start of Play", [&] { return v.plays(); }) && v.said("Play waits for Endless") && v.said("Play starts without Endless, whose strokes still grow"));
        JAGE_CHECK(s.run("play.stop").ok && v.tools().growing() == 1);
        // Escape takes the stroke back while its Compute runs, and that one is named and left
        JAGE_CHECK(v.tools().key(p::Key::Escape));
        s.tick(1.0f / 60);
        JAGE_CHECK(v.tools().growing() == 0 && v.models().empty());
        JAGE_CHECK(p::write_text(p::join(v.f.dir, "stop"), ""));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        s.finish_background();
        v.in_window(false);
        s.shutdown();
    }
    if (!started) jage::jobs::stop();
}

// Bug: a log replayed in a window ran the entries after a stroke before its object was there.
JAGE_TEST(stroke_tools, a_replay_in_a_window_ends_each_stroke_before_the_next_entry) {
    if (!vine_ready()) return;
    VineFixture v("editor-stroke-replay");
    ed::Session& s = v.s;
    const std::string log = p::join(v.f.dir, "strokes.jsonl");
    JAGE_CHECK(p::write_text(log, "{\"command\": \"tool.stroke\", \"params\": {\"tool\": \"Vine\", \"radius\": 0.2, \"points\": [[-0.3, 0.5, 0.5], [0.3, 0.5, 0.5]]}}\n"
                                  "{\"command\": \"tool.stroke\", \"params\": {\"id\": \"primary\", \"settings\": {\"width\": 0.35}}}\n"));
    v.in_window(true);
    std::size_t applied = 0;
    const bool ok = s.replay(log, applied, v.error);
    if (!ok) std::printf("    %s\n", v.error.c_str());
    JAGE_CHECK(ok && applied == 2 && v.holds(1) && s.active()->doc->find_name("Vine") != nullptr);
    const ed::CommandResult recipe = s.run("tool.recipe");
    JAGE_CHECK(recipe.ok && recipe.value.find("current")->as_bool() && std::fabs(recipe.value.find("settings")->find("width")->as_double() - 0.35) < 1e-6);
    s.finish_background();
    v.in_window(false);
    s.shutdown();
}

// Bug: a stroke that had waited long for another tool or for Play gave up at its first picture that did not hold the edits yet.
JAGE_TEST(stroke_tools, only_the_time_a_stroke_waits_for_a_picture_counts) {
    constexpr std::int64_t s = 1'000'000'000;
    ed::PictureWait w;
    JAGE_CHECK(w.asks(7, 100 * s) == 0 && w.asks(8, 101 * s) == s);
    JAGE_CHECK(w.asks(9000, 160 * s) == 0 && w.asks(9001, 170 * s) == 10 * s && w.asks(9002, 181 * s) == 21 * s);
}

// A client's stroke with the widest brush is answered later, and what it needs of the surface is found in slices.
JAGE_TEST(stroke_tools, a_wide_stroke_of_a_client_takes_little_of_each_frame) {
    if (!vine_ready()) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        VineFixture v("editor-stroke-wide");
        ed::Session& s = v.s;
        ed::SceneView& view = ed::scene_view(s);
        j::Array points;
        for (int i = 0; i <= 60; ++i) points.push_back(json("[" + std::to_string(i * 10 - 300) + ", 0.5, 0.5]"));
        v.in_window(true);
        ed::CommandResult r, answer;
        { const ed::Session::Unattended client(s); r = s.run("tool.stroke", obj({{"tool", j::Value("Vine")}, {"radius", j::Value(64)}, {"points", j::Value(std::move(points))}})); }
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && r.later);
        std::int64_t slowest = 0;
        std::size_t blocks = 0;
        bool over = false;
        for (const jage::test::HangDeadline limit(kStrokeWait); r.later && !over && limit.open(); std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
            const std::int64_t start = p::monotonic_ns();
            v.tools().tick();
            slowest = std::max(slowest, p::monotonic_ns() - start);
            blocks = std::max(blocks, v.tools().blocks());
            s.tick(1.0f / 60);
            if (view.stale()) JAGE_CHECK(view.render_now(v.error));
            const ed::Session::Unattended client(s);
            over = r.later(s, answer);
        }
        std::printf("    %zu blocks, the longest tick %.2f ms; %s\n", blocks, static_cast<double>(slowest) / 1e6, answer.ok ? j::write(answer.value).c_str() : answer.error.c_str());
        JAGE_CHECK(over && answer.ok && blocks > 0 && blocks < 4096 && v.models().size() == 1);
        s.finish_background();
        v.in_window(false);
        s.shutdown();
    }
    if (!started) jage::jobs::stop();
}

namespace {
// Every streamer's reader parks the assets it takes while one lives.
struct ParkedReads {
    ParkedReads() { jage::renderer::StreamedAssets::hold_reads(true); }
    ~ParkedReads() { jage::renderer::StreamedAssets::hold_reads(false); }
    ParkedReads(const ParkedReads&) = delete;
    ParkedReads& operator=(const ParkedReads&) = delete;
};

// The boxes' project with an unused asset of each kind a scene places beside a mesh: a rigged model, a decal, a particle effect, a sprite, a sky, a volume profile.
struct PlacedKinds {
    Fixture f;
    std::string skinned, skin_material, decal, effect, effect_material, sprite, sky, profile, brick, game_effect, box, lamp, target, around;
};
PlacedKinds make_kinds(const std::string& tag) {
    PlacedKinds k;
    k.f = make_project(tag);
    const std::string assets = p::join(k.f.dir, "assets");
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(k.f.dir, error));
    project.settings().find("renderer")->set("features", json(R"([{"type": "Decal", "settings": {"technique": "DBuffer"}}])"));
    JAGE_CHECK(project.save(error));
    for (const char* folder : {"models", "materials", "sprites", "vfx", "lights", "textures"}) JAGE_CHECK(p::create_directories(p::join(assets, folder)));
    const auto copy = [&](const char* from, const char* to) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + from, bytes) && p::write_file(p::join(assets, to), bytes));
    };
    copy("/engine/animation/tests/fixtures/adventurer.glb", "models/adventurer.glb");
    copy("/engine/renderer/tests/fixtures/cube.gltf", "models/box.gltf");
    JAGE_CHECK(p::write_text(p::join(assets, "lights/lamp.ies"), "IESNA:LM-63-1995\n[TEST] 1\nTILT=NONE\n1, 1000, 1.0, 3, 1, 1, 1, 0.1, 0.1, 0\n1.0 1.0 40\n0, 45,\n90\n0\n100\n50 0\n"));
    copy("/engine/player/tests/fixtures/particles/assets/vfx/drip.particles.json", "vfx/drip.particles.json");
    copy("/engine/player/tests/fixtures/particles/assets/vfx/drip.particles.json", "vfx/game.particles.json");  // bound assets outlive a test: one names this
    copy("/engine/player/tests/fixtures/particles/assets/materials/drip.material.json", "materials/drip.material.json");
    a::Image white;
    white.width = white.height = 16; white.format = a::PixelFormat::RGBA8; white.srgb = true;
    white.pixels.assign(16u * 16u * 4u, 255);
    JAGE_CHECK(p::write_file(p::join(assets, "sprites/plain.png"), a::encode_png(white)) && p::write_file(p::join(assets, "sprites/scorch.png"), a::encode_png(white)) && p::write_file(p::join(assets, "textures/around.png"), a::encode_png(white)));
    JAGE_CHECK(p::write_text(p::join(assets, "textures/screen.rendertexture.json"), R"({"jage-render-texture": 1, "width": 64, "height": 32})"));
    JAGE_CHECK(p::write_text(p::join(assets, "materials/scorch.material.json"), R"({"format": "jage-material", "version": 2, "name": "Scorch", "shader": "Decal", "textures": {"Base_Map": "sprites/scorch.png"}})"));
    JAGE_CHECK(p::write_text(p::join(assets, "materials/brick.material.json"),
                             R"({"format": "jage-material", "version": 2, "name": "Brick", "shader": "Lit", "schema": "UrpLitMaterial", "properties": {"_BaseColor": [0.9, 0.1, 0.1, 1.0]}, "textures": {"_BaseMap": "sprites/scorch.png"}})"));
    JAGE_CHECK(p::write_text(p::join(assets, "materials/dusk.skybox.json"),
                             R"({"format": "jage-material", "version": 1, "name": "Dusk", "shader": "JAGE/PhysicalSky", "properties": {"exposure": 0.2, "tint": [0.9, 0.2, 0.2, 1.0]}, "textures": {}})"));
    JAGE_CHECK(p::write_text(p::join(assets, "materials/dark.volume.json"),
                             R"({"format": "jage-volume-profile", "version": 1, "name": "Dark", "effects": {"ColorAdjustments": {"postExposure": {"value": -3.0, "override": true}}}})"));
    a::Database db(k.f.dir);
    JAGE_CHECK(db.open());
    // the effect names its material by the fixture's id
    std::string manifest;
    j::Value entries;
    j::ParseError perr;
    JAGE_CHECK(db.save() && p::read_text(p::join(k.f.dir, "assets.manifest.json"), manifest) && j::parse(manifest, entries, perr));
    for (const auto& [id, path] : {std::pair{"5f1a2e0000000001", "vfx/drip.particles.json"}, std::pair{"5f1a2e0000000002", "materials/drip.material.json"}, std::pair{"5f1a2e0000000003", "vfx/game.particles.json"}})
        entries.find("entries")->as_array().push_back(obj({{"id", j::Value(id)}, {"path", j::Value(path)}, {"licence", j::Value("proprietary")}, {"settings", j::Value(j::Object{})}}));
    JAGE_CHECK(p::write_text(p::join(k.f.dir, "assets.manifest.json"), j::write(entries)) && db.open());
    db.scan();
    if (const auto sheet = db.find_path("sprites/plain.png"); sheet != nullptr) JAGE_CHECK(db.set_entry_settings(sheet->id, json(R"({"sprite_mode": "single", "pixels_per_unit": 16})")));
    if (const auto around = db.find_path("textures/around.png"); around != nullptr) JAGE_CHECK(db.set_entry_settings(around->id, json(R"({"cube_mapping": "spheremap"})")));
    db.scan();
    JAGE_CHECK(db.save());
    const auto id_of = [&](const char* path) { const auto r = db.find_path(path); return r != nullptr ? r->id.str() : std::string(); };
    k.decal = id_of("materials/scorch.material.json");
    k.effect = id_of("vfx/drip.particles.json");
    k.effect_material = id_of("materials/drip.material.json");
    k.game_effect = id_of("vfx/game.particles.json");
    k.sprite = id_of("sprites/plain.png");
    k.sky = id_of("materials/dusk.skybox.json");
    k.profile = id_of("materials/dark.volume.json");
    k.brick = id_of("materials/brick.material.json");
    k.lamp = id_of("lights/lamp.ies");
    k.target = id_of("textures/screen.rendertexture.json");
    k.around = id_of("textures/around.png");
    for (const a::AssetRecord& r : db.records()) {
        if (r.path == "models/box.gltf") for (const a::SubAsset& sub : r.subassets) if (k.box.empty() && sub.name.starts_with("mesh:")) k.box = sub.id.str();
        if (r.path != "models/adventurer.glb") continue;
        for (const a::SubAsset& sub : r.subassets) {
            a::MeshSkin skin;
            if (k.skinned.empty() && sub.name.starts_with("mesh:") && sub.name.find("Torso") != std::string::npos && a::load_model_skin(db, sub.id, skin, error)) k.skinned = sub.id.str();
            if (k.skin_material.empty() && sub.name.starts_with("material:")) k.skin_material = sub.id.str();
        }
    }
    JAGE_CHECK(!k.skinned.empty() && !k.skin_material.empty() && !k.decal.empty() && k.effect == "5f1a2e0000000001" && k.effect_material == "5f1a2e0000000002" && !k.sprite.empty() && !k.sky.empty() && !k.profile.empty() && !k.brick.empty());
    return k;
}

// One kind placed and brought back by an undo after its assets left the renderer, each with the reader's files held: the frames draw without
// them, and the resting view draws them by itself once they are in. A picture asked for meanwhile waits for them.
struct KindScene {
    enum class In { View, App, Window };  // the view alone, in an offscreen editor, or in one whose frames wait for nothing as a window's do
    PlacedKinds k;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    std::string error;
    ed::SceneView* view = nullptr;
    std::vector<std::uint8_t> before;
    bool batch = p::batch_mode();

    explicit KindScene(const std::string& tag, In in = In::View) : k(make_kinds(tag)) {
        s.autosave_enabled = false;
        if (in != In::View) {
            if (in == In::Window) p::set_batch_mode(false);
            app = std::make_unique<ed::EditorApp>(s, true);
            JAGE_CHECK(app->init(error));
            s.open_world_in_background = in == In::Window;
        }
        JAGE_CHECK(s.in_window() == (in == In::Window) && s.open_project(k.f.dir, error) && s.open_scene("main", error) != nullptr);
        frame_boxes(s);
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);  // a selected object's marks are there before its files
        view = &ed::scene_view(s);
        view->set_in_window(in == In::Window);
        view->set_size(kW, kH);
        if (in == In::View) JAGE_CHECK(view->render_now(error));
    }
    ~KindScene() {
        if (app == nullptr) return;
        app.reset();
        s.shutdown();
        p::set_batch_mode(batch);
    }
    KindScene(const KindScene&) = delete;
    KindScene& operator=(const KindScene&) = delete;
    bool frames(int n) {
        for (int i = 0; i < n; ++i) {
            if (app != nullptr && !app->frame(1.0f / 60)) return false;
            if (app == nullptr || (view->visible() && view->shaders_ready())) if (!view->render_now(error, false)) return false;
        }
        return true;
    }
    bool rests() {
        // the shaders first: a view that prepares them is not stale, and the preparation may end between the two questions
        const auto works = [&] { return !view->shaders_ready() || view->stale() || s.writing_assets(); };
        for (const jage::test::HangDeadline deadline; works() && deadline.open();) { if (!frames(1)) return false; p::sleep_ns(200'000); }
        if (!works() && view->assets_loading() == 0) return true;
        std::printf("    not at rest: shaders ready %d, stale %d, index being written %d, %zu loading, %zu documents awaited\n", view->shaders_ready() ? 1 : 0, view->stale() ? 1 : 0, s.writing_assets() ? 1 : 0,
                    view->assets_loading(), view->renderer() != nullptr ? view->renderer()->documents_awaited() : 0);
        return false;
    }
    // in a window the scan runs beside the frames and answers later
    bool rescans() {
        ed::CommandResult r = s.run("asset.scan");
        for (const jage::test::HangDeadline deadline; r.later != nullptr && deadline.open();) {
            const auto later = r.later;
            if (later(s, r)) break;
            if (!frames(1)) return false;
            p::sleep_ns(200'000);
        }
        return r.ok && r.later == nullptr && frames(2) && rests();
    }
    bool show(const char* panel) { return s.run("window.show", obj({{"panel", j::Value(panel)}})).ok && frames(2); }
    std::vector<std::uint8_t> picture() { std::vector<std::uint8_t> px; JAGE_CHECK(view->read_display(px, error, false) && px.size() == std::size_t{kW} * kH * 4); return px; }
    static std::size_t differing(const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
        if (x.size() != y.size()) return static_cast<std::size_t>(-1);
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < x.size(); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 24 ? 1u : 0u;
        return n;
    }
    sc::LocalId place(const char* name, const std::string& transform, const char* component, const std::string& value) {
        const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value(name)}}));
        JAGE_CHECK(made.ok);
        const std::string id = made.ok ? made.value.find("created")->as_string() : std::string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", json(transform)}})).ok);
        const ed::CommandResult added = s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value(component)}, {"value", json(value)}}));
        if (!added.ok) std::printf("    %s\n", added.error.c_str());
        JAGE_CHECK(added.ok);
        return sc::LocalId::parse(id);
    }

    // `put` places the kind and `take` removes it in one undo step; `there`: its assets are bound; `least` pixels it changes, `apart` two pictures of it may differ by.
    void check(const char* kind, const std::function<void()>& put, const std::function<void()>& take, const std::function<bool()>& there, std::size_t least, std::size_t apart = 60) {
        JAGE_CHECK(rests() && !there());
        before = picture();
        std::size_t loading = 0;
        {
            const ParkedReads parked;
            put();
            JAGE_CHECK(frames(3));
            loading = view->assets_loading();
            const bool early = there();
            const std::size_t meanwhile = differing(before, picture());
            std::printf("    %s placed with its files held: %zu assets loading, bound %d, %zu pixels changed\n", kind, loading, early ? 1 : 0, meanwhile);
            JAGE_CHECK(!early && loading > 0 && view->stale() && meanwhile < least);
        }
        JAGE_CHECK(rests() && there());
        const std::vector<std::uint8_t> placed = picture();
        std::printf("    its files in: %zu pixels changed\n", differing(before, placed));
        JAGE_CHECK(differing(before, placed) >= least);
        // removed: its assets leave the renderer with the next release
        take();
        for (int i = 0; i < 6 && there(); ++i) { view->set_asset_keep_ns(0); JAGE_CHECK(frames(1)); }
        JAGE_CHECK(rests() && !there() && differing(before, picture()) < least);
        {
            const ParkedReads parked;
            JAGE_CHECK(s.run("edit.undo").ok && frames(3));
            const bool early = there();
            std::printf("    brought back by an undo with its files held: %zu assets loading, bound %d\n", view->assets_loading(), early ? 1 : 0);
            JAGE_CHECK(!early && view->assets_loading() > 0 && view->stale());
        }
        JAGE_CHECK(rests() && there());
        const std::vector<std::uint8_t> back = picture();
        std::printf("    %zu pixels changed, %zu apart from the first picture of it\n", differing(before, back), differing(placed, back));
        JAGE_CHECK(differing(before, back) >= least && differing(placed, back) <= apart);
        // a saved picture waits: asked for while the files are held, it shows what the settled view shows
        JAGE_CHECK(s.run("edit.redo").ok);
        for (int i = 0; i < 6 && there(); ++i) { view->set_asset_keep_ns(0); JAGE_CHECK(frames(1)); }
        JAGE_CHECK(!there());
        std::vector<std::uint8_t> saved;
        jage::renderer::StreamedAssets::hold_reads(true);
        JAGE_CHECK(s.run("edit.undo").ok && frames(2) && !there());
        std::thread later([] { p::sleep_ns(200'000'000); jage::renderer::StreamedAssets::hold_reads(false); });
        JAGE_CHECK(view->read_display(saved, error) && there() && view->assets_loading() == 0);
        later.join();
        std::printf("    a saved picture of it: %zu pixels changed, %zu apart\n", differing(before, saved), differing(placed, saved));
        JAGE_CHECK(differing(before, saved) >= least && differing(placed, saved) <= apart);
    }
    std::uint64_t id(const std::string& hex) const { return std::strtoull(hex.c_str(), nullptr, 16); }
};
constexpr const char* kFront = R"({"position": [0.0, 0.0, 1.5], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})";
}  // namespace

// Bug: a kind of object placed for the first time, or brought back after its assets were given back, read its files on the window's thread.
JAGE_TEST(asset_reads, a_skinned_mesh_placed_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-skin");
    sc::LocalId id;
    const jage::renderer::Renderer& r = *t.view->renderer();
    t.check("a skinned mesh",
            [&] {
                id = t.place("Adventurer", kFront, "MeshRenderer", "{\"mesh\": \"" + t.k.skinned + "\", \"material\": \"" + t.k.skin_material + "\"}");
                JAGE_CHECK(t.s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("SkinnedMesh")}})).ok);
            },
            [&] { JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(id.str())}})).ok); },
            [&] { return r.mesh_parts_bound(t.id(t.k.skinned)) && r.has_skin(t.id(t.k.skinned)); }, 100);
}

JAGE_TEST(asset_reads, a_decal_placed_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-decal");
    sc::LocalId id;
    t.check("a decal", [&] { id = t.place("Scorch", R"({"position": [-1.5, 0.5, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", "DecalProjector",
                                          "{\"material\": \"" + t.k.decal + "\", \"size\": [4, 4, 4], \"pivot\": [0, 0, 0]}"); },
            [&] { JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(id.str())}})).ok); }, [&] { return t.view->renderer()->asset_bound_now(t.id(t.k.decal)); }, 100);
}

// The clock stands at a set time: the effect plays up to it once its files are in.
JAGE_TEST(asset_reads, a_particle_effect_placed_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-effect");
    JAGE_CHECK(t.s.run("view.clock", obj({{"time", j::Value(1.0)}})).ok);
    sc::LocalId id;
    t.check("a particle effect", [&] { id = t.place("Fire", R"({"position": [0.0, 1.5, 1.5], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", "ParticleEffect", "{\"asset\": \"" + t.k.effect + "\"}"); },
            [&] { JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(id.str())}})).ok); }, [&] { return t.view->renderer()->bound_material(t.id(t.k.effect_material)) != 0xFFFFFFFFu; }, 100, 400);
}

JAGE_TEST(asset_reads, a_sprite_placed_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-sprite");
    sc::LocalId id;
    t.check("a sprite", [&] { id = t.place("Plain", R"({"position": [0.0, 1.8, 1.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", "SpriteRenderer", "{\"sprite\": \"" + t.k.sprite + "\"}"); },
            [&] { JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(id.str())}})).ok); }, [&] { return t.view->renderer()->asset_bound_now(t.id(t.k.sprite)); }, 200);
}

// A combine names its materials in slots, and its render children draw them.
JAGE_TEST(asset_reads, a_greybox_material_placed_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-greybox");
    sc::LocalId id;
    t.check("a greybox's material",
            [&] {
                id = greybox(t.s, 0.0, 1.0, 1.5, 1.0);
                JAGE_CHECK(t.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("CsgCombine")}, {"field", j::Value("materials")}, {"value", j::Value(j::Array{j::Value(t.k.brick)})}})).ok);
            },
            [&] { JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(id.str())}})).ok); }, [&] { return t.view->renderer()->bound_material(t.id(t.k.brick)) != 0xFFFFFFFFu; }, 200);
}

// A sky that is read leaves the earlier one shown.
JAGE_TEST(asset_reads, a_sky_set_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-sky");
    const auto set = [&](const std::string& sky) { JAGE_CHECK(t.s.run("environment.set", obj({{"field", j::Value("skybox")}, {"value", j::Value(sky)}})).ok); };
    set({});  // an environment without a sky: a scene without one shows the default sky, which no set of the field brings back
    t.check("a sky", [&] { set(t.k.sky); }, [&] { set({}); }, [&] { return t.view->renderer()->skybox_bound(t.id(t.k.sky)); }, 1000);
}

// What no row draws comes with the document's rest: a profile darkens the view once it is read.
JAGE_TEST(asset_reads, a_volume_profile_placed_or_undone_waits_for_no_file) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-profile");
    JAGE_CHECK(t.s.run("view.exposure", obj({{"post", j::Value("on")}})).ok);
    sc::LocalId id;
    t.check("a volume's profile", [&] { id = t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}"); },
            [&] { JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(id.str())}})).ok); }, [&] { return t.view->renderer()->volumes().profile(t.id(t.k.profile)) != nullptr; }, 1000);
}

// A light's cookie and profile and a carved body's source mesh are named by no row either; the body, built without its mesh, is built again.
JAGE_TEST(asset_reads, a_lights_files_and_a_carved_bodys_mesh_come_beside_the_frames) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-light");
    JAGE_CHECK(!t.k.lamp.empty() && !t.k.box.empty() && t.rests());
    const auto cookie = [&] { return t.view->renderer()->textures().find(jage::renderer::light_cookie_key("sprites/plain.png")) != 0; };
    const auto profile = [&] { return t.view->renderer()->light_profile_bound(t.id(t.k.lamp)); };
    const auto mesh = [&] { jage::csg::Solid solid; return jage::csg::find_mesh(t.id(t.k.box), solid); };
    {
        const ParkedReads parked;
        (void)t.place("Lamp", kFront, "Light", "{\"kind\": \"Spot\", \"cookie\": \"" + t.k.sprite + "\", \"profile\": \"" + t.k.lamp + "\"}");
        JAGE_CHECK(t.frames(3) && t.view->assets_loading() > 0);
        std::printf("    a light placed with its files held: cookie %d, profile %d\n", cookie() ? 1 : 0, profile() ? 1 : 0);
        JAGE_CHECK(!cookie() && !profile());
    }
    JAGE_CHECK(t.rests() && cookie() && profile());
    const std::vector<std::uint8_t> before = t.picture();
    {
        const ParkedReads parked;
        (void)t.place("Carved", kFront, "CsgBody", "{\"source\": {\"kind\": \"Mesh\", \"mesh\": \"" + t.k.box + "\"}, \"material\": \"" + t.k.brick + "\"}");
        JAGE_CHECK(t.frames(3) && t.view->assets_loading() > 0 && !mesh());
    }
    JAGE_CHECK(t.rests() && mesh());
    const std::size_t changed = KindScene::differing(before, t.picture());
    std::printf("    the carved body once its mesh is in: %zu pixels changed\n", changed);
    JAGE_CHECK(changed >= 1000);
}

// No row draws these either. Bug: an edit that named one asset more read all of them again, and the mesh placed next waited behind them.
JAGE_TEST(asset_reads, probes_targets_cloth_impostors_and_the_far_field_come_beside_the_frames_and_once) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-rest");
    const auto r = [&]() -> jage::renderer::Renderer& { return *t.view->renderer(); };  // a changed import makes a new one
    JAGE_CHECK(!t.k.target.empty() && !t.k.around.empty());
    const auto set = [&](sc::LocalId id, const char* type, const char* field, j::Value value) {
        const ed::CommandResult done = t.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(value)}}));
        if (!done.ok) std::printf("    %s\n", done.error.c_str());
        JAGE_CHECK(done.ok);
    };
    for (const sc::LocalId id : {t.k.f.red, t.k.f.green}) set(id, "MeshRenderer", "is_static", j::Value(true));
    JAGE_CHECK(t.s.run("scene.save").ok);
    const ed::CommandResult baked = t.s.run("hlod.bake", obj({{"scene", j::Value("main")}}));
    if (!baked.ok) std::printf("    %s\n", baked.error.c_str());
    JAGE_CHECK(baked.ok && t.rests());
    const auto worn = [&](sc::LocalId id, const char* field) { return t.id(t.s.active()->doc->find(id)->components.at("MeshRenderer").find(field)->as_string()); };
    jage::renderer::Impostor far;
    far.frames = 4;
    far.frame_size = 32;
    const std::uint64_t impostor = jage::renderer::impostor_key(worn(t.k.f.green, "mesh"), worn(t.k.f.green, "material"), far);
    std::uint64_t cloth = 0;
    const auto there = [&] {
        return std::array{r().reflection_probe_bound(t.id(t.k.around)), r().render_texture_size(t.id(t.k.target))[0] == 64, cloth != 0 && r().cloth_bound(cloth), r().impostor_bound(impostor), r().has_hlod_proxies("scene:main")};
    };
    const auto told = [&](const char* when) { const auto b = there(); std::printf("    %s: probe %d, target %d, cloth %d, impostor %d, far field %d\n", when, b[0], b[1], b[2], b[3], b[4]); return b; };
    {
        const ParkedReads parked;
        (void)t.place("Probe", kFront, "ReflectionProbe", "{\"type\": \"Custom\", \"custom_cubemap\": \"" + t.k.around + "\"}");
        (void)t.place("Screen", kFront, "Camera", "{\"priority\": 9, \"target_texture\": \"" + t.k.target + "\"}");
        JAGE_CHECK(t.s.run("component.add", obj({{"id", j::Value(t.k.f.green.str())}, {"type", j::Value("Impostor")}, {"value", json(R"({"frames": 4, "frame_size": 32})")}})).ok);
        const ed::CommandResult sewn = t.s.run("cloth.new", obj({{"id", j::Value(t.k.f.blue.str())}, {"path", j::Value("blue.cloth.json")}}));
        if (!sewn.ok) std::printf("    %s\n", sewn.error.c_str());
        JAGE_CHECK(sewn.ok);
        cloth = t.id(t.s.active()->doc->find(t.k.f.blue)->components.at("Cloth").find("asset")->as_string());
        JAGE_CHECK(t.frames(3) && t.view->assets_loading() > 0);
        const auto early = told("placed with their files held");
        JAGE_CHECK(std::ranges::none_of(std::span(early).first(4), [](bool b) { return b; }));
        p::sleep_ns(50'000'000);  // a file written in the same instant as its read is read once more
    }
    JAGE_CHECK(t.rests());
    const auto in = told("their files in");
    JAGE_CHECK(std::ranges::all_of(in, [](bool b) { return b; }));
    // one more asset is named: it is read, and nothing beside it
    const jage::renderer::StreamedAssetCounters before = t.view->asset_reads();
    const sc::LocalId dark = t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests());
    const jage::renderer::StreamedAssetCounters after = t.view->asset_reads();
    const auto profile = [&] { return r().volumes().profile(t.id(t.k.profile)); };
    std::printf("    one more asset named: %llu read, %llu passed by\n", static_cast<unsigned long long>(after.document_items_read - before.document_items_read), static_cast<unsigned long long>(after.document_items_held - before.document_items_held));
    JAGE_CHECK(after.document_items_read == before.document_items_read + 1 && after.document_items_held >= before.document_items_held + there().size());
    JAGE_CHECK(profile() != nullptr && profile()->settings.color_adjustments.post_exposure.value == -3.0f);
    const auto kept = told("after it");
    JAGE_CHECK(std::ranges::all_of(kept, [](bool b) { return b; }));
    // a file changed by another program is read with the next edit
    JAGE_CHECK(p::write_text(p::join(t.k.f.dir, "assets/materials/dark.volume.json"),
                             R"({"format": "jage-volume-profile", "version": 1, "name": "Dark", "effects": {"ColorAdjustments": {"postExposure": {"value": -1.0, "override": true}}}})"));
    JAGE_CHECK(t.s.run("asset.scan").ok);
    (void)t.place("Bright", kFront, "MeshRenderer", "{\"mesh\": \"" + t.k.box + "\", \"material\": \"" + t.k.brick + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests() && profile() != nullptr && profile()->settings.color_adjustments.post_exposure.value == -1.0f);
    // what a release freed is read again once it is named again
    JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(dark.str())}})).ok);
    for (int i = 0; i < 6 && profile() != nullptr; ++i) { t.view->set_asset_keep_ns(0); JAGE_CHECK(t.frames(1)); }
    JAGE_CHECK(t.rests() && profile() == nullptr && t.s.run("edit.undo").ok && t.frames(2) && t.rests() && profile() != nullptr);
}

// Bug: an edit that brought an asset took a scene's baked far field away, and the view drew for ever because the rest of the scene was read without end.
JAGE_TEST(asset_reads, an_edit_keeps_the_far_field_and_the_view_comes_to_rest) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-far");
    for (const sc::LocalId id : {t.k.f.red, t.k.f.green}) JAGE_CHECK(t.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("is_static")}, {"value", j::Value(true)}})).ok);
    JAGE_CHECK(t.s.run("scene.save").ok && t.s.run("hlod.bake", obj({{"scene", j::Value("main")}})).ok);
    // the edit that asks for the baked set
    (void)t.place("Near", kFront, "MeshRenderer", "{\"mesh\": \"" + t.k.box + "\", \"material\": \"" + t.k.brick + "\"}");
    const auto far = [&] { return t.view->renderer()->has_hlod_proxies("scene:main"); };
    JAGE_CHECK(t.frames(2) && t.rests() && far());
    (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    int frames = 0, without = 0;
    for (const jage::test::HangDeadline deadline(30.0); (frames < 2 || t.view->stale()) && deadline.open(); ++frames) {
        JAGE_CHECK(t.frames(1));
        without += far() ? 0 : 1;
        p::sleep_ns(200'000);
    }
    std::printf("    the far field after the edit: %d, missing in %d of %d frames, %zu assets loading\n", far() ? 1 : 0, without, frames, t.view->assets_loading());
    JAGE_CHECK(far() && without == 0 && !t.view->stale() && t.view->assets_loading() == 0 && t.view->renderer()->volumes().profile(t.id(t.k.profile)) != nullptr);
}

// Bug: a part that passed an asset by which was freed before the part's upload went back to the reader, and passed it by again without end.
JAGE_TEST(asset_reads, an_asset_freed_while_an_edit_passes_it_by_is_read_again) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-freed");
    const auto bound = [&] { return t.view->renderer()->volumes().profile(t.id(t.k.profile)) != nullptr; };
    (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests() && bound());
    {
        const ParkedReads parked;
        (void)t.place("Lamp", kFront, "Light", "{\"kind\": \"Spot\", \"profile\": \"" + t.k.lamp + "\"}");
        JAGE_CHECK(t.frames(2) && bound());
        JAGE_CHECK(t.view->renderer()->volumes().unbind_profile(t.id(t.k.profile)));  // as a release does
    }
    JAGE_CHECK(t.rests() && bound());
}

// A release counts what an effect names, also after an edit whose reading passed the effect by.
JAGE_TEST(asset_reads, a_release_keeps_what_an_effect_names_until_the_effect_goes) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-release");
    JAGE_CHECK(t.s.run("view.clock", obj({{"time", j::Value(1.0)}})).ok);  // at its first moment an effect shows no particle and no material
    const auto material = [&] { return t.view->renderer()->bound_material(t.id(t.k.effect_material)) != 0xFFFFFFFFu; };
    const auto release = [&] { for (int i = 0; i < 6; ++i) { t.view->set_asset_keep_ns(0); JAGE_CHECK(t.frames(1)); } JAGE_CHECK(t.rests()); };
    const sc::LocalId fire = t.place("Fire", kFront, "ParticleEffect", "{\"asset\": \"" + t.k.effect + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests() && material());
    const sc::LocalId dark = t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests());
    JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(dark.str())}})).ok);  // its profile is what the release gives back
    release();
    std::printf("    another asset placed, deleted and released: the effect's material bound %d\n", material() ? 1 : 0);
    JAGE_CHECK(t.view->stats().asset_releases > 0 && material());
    JAGE_CHECK(t.s.run("entity.delete", obj({{"id", j::Value(fire.str())}})).ok);
    release();
    JAGE_CHECK(!material());
}

// Play pressed while the scene's files are read: the frames go on, and the game begins with them.
JAGE_TEST(asset_reads, a_play_started_while_files_are_read_begins_once_they_are_in) {
    if (!jage::test::require_native_backend("the Game view")) return;
    KindScene t("editor-reads-play", KindScene::In::Window);
    JAGE_CHECK(t.rests() && t.show("game"));
    ed::GameView& g = ed::game_view(t.s);
    const auto bound = [&] { const auto* r = g.host() != nullptr ? g.host()->renderer() : nullptr; return r != nullptr && r->mesh_parts_bound(t.id(t.k.box)); };
    {
        const ParkedReads parked;
        (void)t.place("Crate", kFront, "MeshRenderer", "{\"mesh\": \"" + t.k.box + "\", \"material\": \"" + t.k.brick + "\"}");
        JAGE_CHECK(t.s.run("play.start").ok && t.frames(30));
        std::printf("    Play with the files held: starting %d, bound %d, %zu assets loading\n", t.s.play_starting() ? 1 : 0, bound() ? 1 : 0, g.assets_loading());
        JAGE_CHECK(!bound() && (!t.s.playing() || t.s.play_starting()));
    }
    for (const jage::test::HangDeadline deadline; (!t.s.playing() || t.s.play_starting() || g.assets_loading() > 0) && deadline.open();) { JAGE_CHECK(t.frames(1)); p::sleep_ns(200'000); }
    JAGE_CHECK(t.s.playing() && !t.s.play_starting() && bound() && g.assets_loading() == 0);
    JAGE_CHECK(t.s.run("play.stop").ok && t.frames(2) && !t.s.playing());
}

// Bug: each step of a profile's drag, and an effect another program changed, read their file on the window's thread.
JAGE_TEST(asset_reads, a_profiles_drag_and_a_changed_effect_are_read_beside_the_frames) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-drag", KindScene::In::Window);
    (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    (void)t.place("Fire", kFront, "ParticleEffect", "{\"asset\": \"" + t.k.effect + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests());
    const auto exposure = [&] { const auto* v = t.view->renderer()->volumes().profile(t.id(t.k.profile)); return v != nullptr ? v->settings.color_adjustments.post_exposure.value : 0.0f; };
    ed::test::ThreadReads all;
    for (const double value : {-2.5, -2.0, -1.5}) {
        JAGE_CHECK(t.s.run("volume.set", obj({{"path", j::Value("materials/dark.volume.json")}, {"effect", j::Value("ColorAdjustments")}, {"param", j::Value("postExposure")}, {"value", j::Value(value)}})).ok);
        all += ed::test::thread_reads([&] { JAGE_CHECK(t.view->render_now(t.error, false)); });
    }
    JAGE_CHECK(t.frames(2) && t.rests());
    std::printf("    three steps of a drag: %zu files read by the view's frames, exposure %.1f\n", all.files, static_cast<double>(exposure()));
    JAGE_CHECK(all.files == 0 && exposure() == -1.5f);
    const auto was = jage::vfx::bound_asset(t.id(t.k.effect));
    const std::string file = p::join(t.k.f.dir, "assets/vfx/drip.particles.json");
    std::string text;
    JAGE_CHECK(p::read_text(file, text));
    const std::size_t at = text.find("\"duration\": 5.0");
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.replace(at, 15, "\"duration\": 6.0");
    JAGE_CHECK(p::write_text(file, text) && t.s.run("asset.scan").ok);
    bool beside = false;
    for (const jage::test::HangDeadline deadline; (jage::vfx::bound_asset(t.id(t.k.effect)) == was || t.s.reads_changed_effects()) && deadline.open();) { JAGE_CHECK(t.frames(1)); beside = beside || t.s.reads_changed_effects(); p::sleep_ns(200'000); }
    std::printf("    a changed effect: read beside the frames %d\n", beside ? 1 : 0);
    JAGE_CHECK(beside && was != nullptr && jage::vfx::bound_asset(t.id(t.k.effect)) != was && t.rests());
}

// Bug: each edit that binds assets read the prefabs of every open scene from disk on the window's thread, for the materials they draw mirrored.
JAGE_TEST(asset_reads, an_edit_beside_a_prefab_reads_no_document_on_the_windows_thread) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-prefab", KindScene::In::Window);
    const std::string brick = "{\"mesh\": \"" + t.k.box + "\", \"material\": \"" + t.k.brick + "\"}";
    t.s.select({t.place("Crate", kFront, "MeshRenderer", brick)});
    JAGE_CHECK(t.s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok);
    for (const jage::test::HangDeadline deadline; t.s.commands_wait() && deadline.open();) JAGE_CHECK(t.frames(1));
    JAGE_CHECK(t.frames(2) && t.rests());
    const sc::Document& doc = *t.s.active()->doc;
    JAGE_CHECK(std::ranges::any_of(doc.all(), [&](sc::LocalId id) { return doc.find(id)->prefab != nullptr; }));
    ed::test::ThreadReads all;
    for (const char* name : {"Second", "Third"}) {
        all += ed::test::thread_reads([&] { (void)t.place(name, kFront, "MeshRenderer", brick); });
        const jage::test::HangDeadline deadline;
        for (int i = 0; (i < 4 || t.view->stale()) && deadline.open(); ++i) all += ed::test::thread_reads([&] { JAGE_CHECK(t.frames(1)); });
    }
    std::printf("    two objects beside a prefab: %zu documents read on the window's thread\n", all.documents);
    JAGE_CHECK(t.rests() && all.documents == 0);
}

// Bug: an edit of one profile read every profile of the project, in each view and at each step of a drag.
JAGE_TEST(asset_reads, a_profile_edit_reads_no_profile_the_scene_does_not_name) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-profile-edit");
    const auto edit = [&](double exposure) {
        JAGE_CHECK(t.s.run("volume.set", obj({{"path", j::Value("materials/dark.volume.json")}, {"effect", j::Value("ColorAdjustments")}, {"param", j::Value("postExposure")}, {"value", j::Value(exposure)}})).ok);
        JAGE_CHECK(t.frames(2) && t.rests());
    };
    const auto bound = [&] { return t.view->renderer()->volumes().profile(t.id(t.k.profile)); };
    edit(-2.0);
    JAGE_CHECK(bound() == nullptr);
    (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    JAGE_CHECK(t.frames(2) && t.rests());
    const auto* named = bound();
    JAGE_CHECK(named != nullptr);
    const std::string placed = named != nullptr ? j::write_line(named->to_json()) : std::string();
    edit(-1.0);
    named = bound();
    JAGE_CHECK(named != nullptr && j::write_line(named->to_json()) != placed);
}

// Bug: a volume made and placed by one command never reached the Scene view of a window. Its document was read with the index from before the
// profile and asked for no more, and an edit of the profile passed it by.
JAGE_TEST(asset_reads, a_profile_made_and_placed_at_once_shows_and_follows_its_edits) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-made", KindScene::In::Window);
    JAGE_CHECK(t.s.run("view.exposure", obj({{"post", j::Value("on")}})).ok && t.rests());
    const std::vector<std::uint8_t> before = t.picture();
    // the new index arrives long after the frame that asks for the scene's document, when the picture has converged and nothing else is due
    // the job is held, not the window: a command that makes a file writes the index itself
    struct Held { std::atomic<int> frame{0}, frames{120}; const std::thread::id window = std::this_thread::get_id(); } held;
    a::detail::set_save_index_pause([](void* user) {
        const Held& h = *static_cast<const Held*>(user);
        for (const int from = h.frame.load(); std::this_thread::get_id() != h.window && h.frame.load() < from + h.frames.load();) p::sleep_ns(1'000'000);
    }, &held);
    const ed::CommandResult made = t.s.run("object.create", obj({{"kind", j::Value("volume")}}));
    JAGE_CHECK(made.ok && t.frames(3) && t.s.writing_assets());
    // each of the index's jobs lasts 120 frames, also the one an import brings after the first
    for (const jage::test::HangDeadline deadline; (t.view->stale() || t.s.writing_assets()) && deadline.open(); ++held.frame) JAGE_CHECK(t.frames(1));
    held.frames = 0;
    std::printf("    the index came after %d frames\n", held.frame.load());
    JAGE_CHECK(t.rests());
    a::detail::set_save_index_pause(nullptr, nullptr);
    std::uint64_t id = 0;
    for (const sc::LocalId e : t.s.active()->doc->all())
        if (const auto& c = t.s.active()->doc->find(e)->components; c.contains("Volume")) id = t.id(c.find("Volume")->second.find("profile")->as_string());
    std::string path;
    {
        const auto lock = t.s.asset_lock();
        const auto manifest = t.s.assets()->manifest_snapshot();
        for (const a::ManifestEntry& e : manifest->entries()) if (e.id.value == id) path = e.path;
    }
    const auto bound = [&] { return t.view->renderer()->volumes().profile(id); };
    std::printf("    %s made and placed: bound %d\n", path.c_str(), bound() != nullptr ? 1 : 0);
    JAGE_CHECK(id != 0 && !path.empty() && bound() != nullptr);
    JAGE_CHECK(t.s.run("volume.set", obj({{"path", j::Value(path)}, {"effect", j::Value("ColorAdjustments")}, {"param", j::Value("postExposure")}, {"value", j::Value(-3.0)}})).ok);
    JAGE_CHECK(t.frames(2) && t.rests());
    const std::size_t changed = KindScene::differing(before, t.picture());
    std::printf("    its exposure set: %zu pixels changed\n", changed);
    JAGE_CHECK(bound() != nullptr && bound()->settings.color_adjustments.post_exposure.value == -3.0f && changed >= 1000);
}

// Bug: the word that an effect's files come is one for both views, and a hidden Game view, which draws no frame, never ended its own.
JAGE_TEST(asset_reads, a_hidden_game_view_holds_no_effect_of_the_scene_view_back) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-hidden", KindScene::In::App);
    JAGE_CHECK(t.s.run("view.clock", obj({{"time", j::Value(1.0)}})).ok && t.show("viewport") && t.rests());
    ed::GameView& g = ed::game_view(t.s);
    const auto spawned = [&] {
        jage::ecs::World* w = ed::edit_mirror(t.s).world();
        bool any = false;
        if (w != nullptr) {
            jage::ecs::Query q(*w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::vfx::ParticleEffect>()}, {}, {}, {}, false});
            for (jage::ecs::ChunkView& v : q.chunks()) for (const jage::vfx::ParticleEffect& e : v.get_read<jage::vfx::ParticleEffect>()) any = any || e.spawned;
        }
        return any;
    };
    {
        const ParkedReads parked;
        (void)t.place("Fire", kFront, "ParticleEffect", "{\"asset\": \"" + t.k.effect + "\"}");
        JAGE_CHECK(t.show("game") && g.host() != nullptr && g.assets_loading() > 0);
        JAGE_CHECK(t.show("viewport") && t.frames(2) && !g.visible() && !spawned());
    }
    JAGE_CHECK(t.rests() && t.frames(2) && t.rests());
    std::printf("    the reads released: spawned %d, %zu assets loading in the hidden Game view\n", spawned() ? 1 : 0, g.assets_loading());
    JAGE_CHECK(spawned() && g.assets_loading() > 0);
    JAGE_CHECK(t.show("game"));
    for (const jage::test::HangDeadline deadline; g.assets_loading() > 0 && deadline.open();) { JAGE_CHECK(t.frames(1)); p::sleep_ns(200'000); }
    JAGE_CHECK(g.assets_loading() == 0 && spawned());
}

// Bug: the Game tab's first show while editing read every effect of the scene on the window's thread, as only a play has to.
JAGE_TEST(asset_reads, the_game_tab_shown_while_editing_waits_for_no_effect_file) {
    if (!jage::test::require_native_backend("the Game view")) return;
    KindScene t("editor-reads-game", KindScene::In::App);
    (void)t.place("Fire", kFront, "ParticleEffect", "{\"asset\": \"" + t.k.game_effect + "\"}");
    ed::GameView& g = ed::game_view(t.s);
    const auto bound = [&] { return jage::vfx::bound_asset(t.id(t.k.game_effect)) != nullptr; };
    {
        const ParkedReads parked;
        // the first frame sets the layout, with the Scene view in front
        JAGE_CHECK(t.frames(2) && !bound() && t.show("game") && g.visible());
        std::printf("    the Game tab's first frames with the files held: bound %d, %zu assets loading\n", bound() ? 1 : 0, g.assets_loading());
        JAGE_CHECK(g.host() != nullptr && g.stats().renders > 0 && !bound() && g.assets_loading() > 0);
    }
    for (const jage::test::HangDeadline deadline; (!bound() || g.assets_loading() > 0) && deadline.open();) { JAGE_CHECK(t.frames(1)); p::sleep_ns(200'000); }
    JAGE_CHECK(bound() && g.assets_loading() == 0);
}

// Bug: a streamer whose index did not open left the document it was given open for good: nothing bound the scene's profile any more.
JAGE_TEST(asset_reads, a_streamer_that_does_not_open_leaves_the_document_to_the_frame) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-unopened", KindScene::In::Window);
    (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    const std::string file = p::join(t.k.f.dir, "project.json");
    std::string project;
    // the session holds its project open, the view's reader opens it once more
    JAGE_CHECK(p::read_text(file, project) && p::write_text(file, "{") && t.rests());
    jage::renderer::Renderer* r = t.view->renderer();
    JAGE_CHECK(p::write_text(file, project) && r != nullptr);
    if (r == nullptr) return;
    std::printf("    the reader did not open: awaiting %d, profile bound %d\n", r->awaiting_assets() ? 1 : 0, r->volumes().profile(t.id(t.k.profile)) != nullptr ? 1 : 0);
    JAGE_CHECK(!r->awaiting_assets() && r->documents_awaited() == 0 && r->volumes().profile(t.id(t.k.profile)) != nullptr);
}

// The view and its project close while the reader still holds what they asked for; the next project's view loads its own.
JAGE_TEST(asset_reads, a_project_closed_while_its_files_are_read_leaves_nothing_behind) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    {
        KindScene t("editor-reads-closed", KindScene::In::Window);
        JAGE_CHECK(t.rests());
        jage::renderer::StreamedAssets::hold_reads(true);
        (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
        (void)t.place("Drip", kFront, "ParticleEffect", "{\"asset\": \"" + t.k.effect + "\"}");
        JAGE_CHECK(t.frames(3) && t.view->assets_loading() > 0);
        std::thread later([] { p::sleep_ns(100'000'000); jage::renderer::StreamedAssets::hold_reads(false); });
        t.s.close_project();
        later.join();
    }
    KindScene next("editor-reads-after", KindScene::In::Window);
    (void)next.place("Dark", kFront, "Volume", "{\"profile\": \"" + next.k.profile + "\"}");
    JAGE_CHECK(next.rests() && next.view->renderer()->volumes().profile(next.id(next.k.profile)) != nullptr);
}

// A file that is damaged or gone ends its read: the view rests without it, names it once, and shows it after the repair.
JAGE_TEST(asset_reads, a_damaged_profile_ends_its_read_and_comes_with_the_repair) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-damaged", KindScene::In::Window);
    t.s.install_console_sink();  // the renderer's lines come to the console it counts in
    const std::string file = p::join(t.k.f.dir, "assets/materials/dark.volume.json");
    std::string good;
    JAGE_CHECK(t.rests() && p::read_text(file, good) && p::write_text(file, "{\"format\""));
    (void)t.place("Dark", kFront, "Volume", "{\"profile\": \"" + t.k.profile + "\"}");
    JAGE_CHECK(t.rests() && t.view->renderer()->documents_awaited() == 0);
    std::size_t named = 0;
    for (const auto& line : t.s.console()) named += line.message.find("dark.volume.json") != std::string::npos ? 1u : 0u;
    const bool without = t.view->renderer()->volumes().profile(t.id(t.k.profile)) == nullptr;
    JAGE_CHECK(p::write_text(file, good) && t.rescans());
    const bool with = t.view->renderer()->volumes().profile(t.id(t.k.profile)) != nullptr;
    std::printf("    damaged: named %zu times, bound %d; repaired: bound %d\n", named, without ? 0 : 1, with ? 1 : 0);
    JAGE_CHECK(without && with && named >= 1 && named <= 4);
}

// Bug: an edit passed by a profile that was not bound, although the shown scene names it: here one whose index is still being written.
JAGE_TEST(asset_reads, an_edit_of_a_profile_the_scene_names_binds_it_before_its_index_is_there) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    KindScene t("editor-reads-named", KindScene::In::Window);
    JAGE_CHECK(t.rests());
    static std::atomic<bool> written{false};
    static std::thread::id window;
    written = false;
    window = std::this_thread::get_id();
    // the job is held, not the window: a command that makes a file writes the index itself
    a::detail::set_save_index_pause([](void*) { while (std::this_thread::get_id() != window && !written.load()) p::sleep_ns(1'000'000); }, nullptr);
    std::string path;
    JAGE_CHECK(t.s.run("object.create", obj({{"kind", j::Value("volume")}})).ok);
    jage::renderer::Renderer& r = *t.view->renderer();
    const jage::test::HangDeadline deadline;
    do { JAGE_CHECK(t.frames(1)); p::sleep_ns(1'000'000); } while (r.documents_awaited() != 0 && deadline.open());
    std::uint64_t id = 0;
    for (const sc::LocalId e : t.s.active()->doc->all())
        if (const auto& c = t.s.active()->doc->find(e)->components; c.contains("Volume")) id = t.id(c.find("Volume")->second.find("profile")->as_string());
    {
        const auto lock = t.s.asset_lock();
        const auto manifest = t.s.assets()->manifest_snapshot();
        for (const a::ManifestEntry& e : manifest->entries()) if (e.id.value == id) path = e.path;
    }
    JAGE_CHECK(id != 0 && !path.empty() && t.s.writing_assets() && r.volumes().profile(id) == nullptr);
    JAGE_CHECK(t.s.run("volume.set", obj({{"path", j::Value(path)}, {"effect", j::Value("ColorAdjustments")}, {"param", j::Value("postExposure")}, {"value", j::Value(-3.0)}})).ok);
    do { JAGE_CHECK(t.frames(1)); p::sleep_ns(1'000'000); } while (r.volumes().profile(id) == nullptr && deadline.open());
    const jage::renderer::VolumeProfile* now = r.volumes().profile(id);
    std::printf("    edited while its index is written: bound %d\n", now != nullptr ? 1 : 0);
    JAGE_CHECK(now != nullptr && now->settings.color_adjustments.post_exposure.value == -3.0f && t.s.writing_assets());
    written = true;
    JAGE_CHECK(t.rests());
    a::detail::set_save_index_pause(nullptr, nullptr);
    now = r.volumes().profile(id);
    JAGE_CHECK(now != nullptr && now->settings.color_adjustments.post_exposure.value == -3.0f);
}

JAGE_TEST(viewport, sprite_clip_list_and_scrub_change_drawn_pixels_and_leave_the_document_alone) {
    if (!jage::test::require_native_backend("sprite preview")) return;
    const auto f = make_sprite_project("sprite-preview", false, true);
    ed::Session s;
    std::string error;
    const bool ready = s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr;
    JAGE_CHECK(ready);
    if (!ready) return;
    face_sprites(s);
    s.select({f.front}, f.front);
    const auto hash = s.active()->doc->content_hash();
    const auto list = s.run("preview.clips");
    if (!list.ok) std::printf("    %s\n", list.error.c_str());
    JAGE_CHECK(list.ok);
    if (!list.ok) return;
    const auto& clips = list.value.find("clips")->as_array();
    JAGE_CHECK(clips.size() == 2 && clips.front().find("name")->as_string() == "idle");
    JAGE_CHECK(!s.run("preview.clip", obj({{"clip", j::Value("missing")}})).ok);
    JAGE_CHECK(s.run("preview.clip", obj({{"clip", j::Value("strike")}})).ok);
    double x = 0, y = 0;
    pixel_of(s, 0, 1, 0, x, y);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.back}));
    s.select({f.front}, f.front);
    JAGE_CHECK(s.run("preview.clip", obj({{"clip", j::Value("strike")}, {"time", j::Value(4.0 / s.sim_base_hz)}})).ok);
    JAGE_CHECK(ed::scene_view(s).preview().clip == "strike");
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.front}));
    JAGE_CHECK(s.run("preview.stop").ok);
    JAGE_CHECK(pick(s, x, y, "replace").ok && selected(s, {f.back}));
    JAGE_CHECK(hash == s.active()->doc->content_hash());
    (void)p::remove_directory(f.dir);
}

// A captain who stands by a WorldPosition starts at the view too: the place in doubles would otherwise put him back at the first step.
JAGE_TEST(play_from_view, a_character_with_a_world_position_starts_at_the_view) {
    jage::ecs::World w;
    const auto body = w.create<sc::Transform, sc::WorldPosition, jage::physics::CharacterMotor>(), head = w.create<sc::Transform, jage::renderer::Camera>();
    w.get<sc::Transform>(body)->position = {40, 0, 0};
    w.get<sc::WorldPosition>(body)->ecef = {40, 0, 0};
    w.get<sc::Transform>(head)->position = {0, 1.6f, 0.4f};
    w.get<jage::renderer::Camera>(head)->main = true;
    JAGE_CHECK(jage::ecs::set_parent(w, head, body));
    ed::PlayStart from;
    from.view.x = 3; from.view.y = 12; from.view.z = -5; from.view.yaw = 0.7f;
    ed::place_play_start(w, from);
    const auto& t = *w.get_read<sc::Transform>(body);
    const auto& at = *w.get_read<sc::WorldPosition>(body);
    JAGE_CHECK(std::hypot(t.position.x - 3, t.position.y - 10.4f, t.position.z + 5) < 2e-3f);
    JAGE_CHECK(at.ecef.x == static_cast<double>(t.position.x) && at.ecef.y == static_cast<double>(t.position.y) && at.ecef.z == static_cast<double>(t.position.z));
    JAGE_CHECK(at.rotation.y == static_cast<double>(t.rotation.y) && at.rotation.w == static_cast<double>(t.rotation.w));
    jage::scripting::bindings::set_start_pose({});
}

namespace {
void why_box(const std::string& fault) {
    if (!jage::test::require_native_backend("the frame for Why")) return;
    const auto f = make_project("why-viewport", fault == "material.transparent");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    if (fault == "material.failed")
        JAGE_CHECK(p::write_text(p::join(f.dir, "assets/broken.material.json"), "{bad"));
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error));
    if (!s.active()) return;
    auto& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const auto set = [&](sc::LocalId id, const char* type, const char* field, j::Value value) {
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok);
    };
    JAGE_CHECK(s.run("view.camera", json(R"({"x":0,"y":0.5,"z":6,"yaw":0,"pitch":0,"fov":60})")).ok);
    s.select({f.green}, f.green);
    if (fault == "camera.behind") set(f.red, "Transform", "position", json("[0,0.5,2]"));
    if (fault == "camera.outside") set(f.green, "Transform", "position", json("[80,0.5,0]"));
    if (fault == "camera.layers") set(f.green, "MeshRenderer", "layers", j::Value(0));
    if (fault == "camera.level") {
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("LodGroup")},
            {"value", json(R"({"size":0.01,"levels":[{"screen_height":0.8}]})")}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("LodMember")},
            {"value", obj({{"group", j::Value(f.green.str())}, {"level", j::Value(0)}})}})).ok);
    }
    if (fault == "material.missing") set(f.green, "MeshRenderer", "material", j::Value("19304e7128bd3f56"));
    if (fault == "material.failed") {
        (void)s.run("asset.scan");
        const auto bad = s.assets()->find_path("broken.material.json");
        JAGE_CHECK(bad && !bad->error.empty());
        if (bad) set(f.green, "MeshRenderer", "material", j::Value(bad->id.str()));
    }
    if (fault == "view.hidden") JAGE_CHECK(s.run("view.hide", obj({{"id", j::Value(f.green.str())}, {"on", j::Value(true)}})).ok);
    if (fault == "transform.scale") set(f.green, "Transform", "scale", json("[0,1,1]"));
    if (fault == "object.off") show(s, f.green, false);
    const auto ask = [&] { return s.run("object.why", obj({{"id", j::Value(f.green.str())}, {"question", j::Value("visible")}})); };
    if (!fault.empty()) {
        auto result = ask();
        const auto* rows = result.value.find("findings");
        JAGE_CHECK(result.ok && rows && !rows->as_array().empty());
        if (!rows || rows->as_array().empty()) return;
        const auto& row = rows->as_array().front();
        JAGE_CHECK(row.find("id") && row.find("id")->as_string() == fault);
        if (fault == "camera.behind") {
            JAGE_CHECK(row.find("select") && row.find("select")->as_string() == f.red.str());
            JAGE_CHECK(result.value.find("proof") && result.value.find("proof")->find("alone") && result.value.find("proof")->find("alone")->as_int() > 0);
        }
        const auto* command = row.find("command");
        if (!command || command->as_string().empty()) return;
        JAGE_CHECK(s.run(command->as_string(), *row.find("params")).ok);
        if (command->as_string() == "view.focus" && fault != "camera.outside") return;
    }
    const auto result = ask();
    const auto* proof = result.value.find("proof");
    JAGE_CHECK(result.ok && result.value.find("state") && result.value.find("state")->as_string() == "ok");
    JAGE_CHECK(proof && proof->find("pixels") && proof->find("pixels")->as_int() > 0 && proof->find("x")->as_int() < kW && proof->find("y")->as_int() < kH);
    JAGE_CHECK(proof && proof->find("alone") && proof->find("pixels") && proof->find("alone")->as_int() >= proof->find("pixels")->as_int());
    if (!fault.empty() && fault != "camera.outside") {
        JAGE_CHECK(s.run("edit.undo").ok);
        const auto again = ask();
        JAGE_CHECK(j::write_line(again.value).contains(fault));
    }
}
}  // namespace

JAGE_TEST(object_why, a_visible_object_has_pixels_and_a_place) { why_box(""); }
JAGE_TEST(object_why, an_occluder_wins_the_same_pixels) { why_box("camera.behind"); }
JAGE_TEST(object_why, frame_the_object_outside_the_picture) { why_box("camera.outside"); }
JAGE_TEST(object_why, add_one_layer_the_camera_draws) { why_box("camera.layers"); }
JAGE_TEST(object_why, below_the_last_level) { why_box("camera.level"); }
JAGE_TEST(object_why, a_missing_material) { why_box("material.missing"); }
JAGE_TEST(object_why, a_failed_material) { why_box("material.failed"); }
JAGE_TEST(object_why, a_fully_transparent_material) { why_box("material.transparent"); }
JAGE_TEST(object_why, show_draws_the_hidden_object) { why_box("view.hidden"); }
JAGE_TEST(object_why, scale_draws_the_flat_object) { why_box("transform.scale"); }
JAGE_TEST(object_why, enable_draws_the_object) { why_box("object.off"); }

JAGE_TEST(viewport, hidden_gizmo_wires_do_not_accumulate_or_take_the_surface_pick) {
    if (!jage::test::require_native_backend("covered Scene wires")) return;
    const auto f = make_project("editor-gizmo-behind");
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(f.dir, error) && session.open_scene("main", error));
    session.camera = {0,0.5f,6,0,0,60,6};
    auto& view = ed::scene_view(session);
    view.set_size(kW, kH);
    int copies = 0;
    const ed::GizmoDrawer table[] = {{"Covered", "MeshRenderer", [](const ed::GizmoChunk& chunk, ed::GizmoWriter& w) {
        w.width = 4;
        w.rgba = 0xff0000ff;
        w.pickable = 1;
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            w.row = i;
            const int copies_here = *static_cast<int*>(chunk.context);
            if (copies_here < 0) {
                w.rgba = 0x800000ff;
                w.line({-0.4f,0,1}, {0,0,1});
                w.line({0,0,1}, {0.4f,0,1});
            }
            for (int n = 0; n < copies_here; ++n) w.line({-0.4f,0,0}, {0.4f,0,0});
        }
    }, 100, true, 1, &copies}};
    JAGE_CHECK(ed::set_gizmo_drawers(session, table));
    const auto middle = [&](int n) {
        copies = n;
        view.redraw();
        for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(view.read_display(pixels, error) && pixels.size() == kW*kH*4);
        return pixels.empty() ? 0 : static_cast<int>(pixels[(kH/2*kW+kW/2)*4]);
    };
    const int bare = middle(0), one = middle(1), twelve = middle(12);
    JAGE_CHECK(std::abs(one - (bare*0.85 + 255*0.15)) <= 3 && one > bare);
    JAGE_CHECK(std::abs(one - twelve) <= 1);
    std::uint32_t w = 1, h = 1;
    std::vector<std::uint32_t> ids;
    JAGE_CHECK(view.read_ids(kW/2, kH/2, w, h, ids, error) && !ids.empty() && ids.front() && !(ids.front() & 0x80000000u));
    const int joint = middle(-1);
    JAGE_CHECK(std::abs(joint - (bare*0.5 + 255*0.5)) <= 3);
    JAGE_CHECK(ed::set_gizmo_drawers(session, {}));
}
