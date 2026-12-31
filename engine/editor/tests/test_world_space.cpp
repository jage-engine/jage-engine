// The box of a graph chunk of a streamed world while its objects are edited (manual 41, "The box of a graph chunk"; manual 14, "Streamed worlds").
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value json(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

a::MeshData cube(const std::string& name, float half) {
    a::MeshPrimitive q;
    q.name = name;
    for (int i = 0; i < 8; ++i) {
        const a::Vec3 at{(i & 1) != 0 ? half : -half, (i & 2) != 0 ? half : -half, (i & 4) != 0 ? half : -half};
        const float n = 0.57735027f;
        q.positions.push_back(at);
        q.normals.push_back({at.x > 0 ? n : -n, at.y > 0 ? n : -n, at.z > 0 ? n : -n});
        q.uv0.push_back({(i & 1) != 0 ? 1.0f : 0.0f, (i & 2) != 0 ? 1.0f : 0.0f});
    }
    q.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    q.material = 0;
    q.bounds_min = {-half, -half, -half};
    q.bounds_max = {half, half, half};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

std::string placed(double x, double y, double z, double scale = 1) {
    char text[200];
    std::snprintf(text, sizeof text, R"({"position": [%.2f, %.2f, %.2f], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [%.2f, %.2f, %.2f]})", x, y, z, scale, scale, scale);
    return text;
}

// A world of one 64 m cell with a box in it, and the graph chunk "cabin" 20 x 10 x 20 m at (200, 100, 0) with its layer "blockout".
struct Cabin {
    jage::test::TempDir tmp;
    std::string dir, crate_mesh, hull_mesh, material;
    explicit Cabin(const char* tag) : tmp(tag, false), dir(tmp.path()) {
        std::string error;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::Project::create(dir, "World", error));
        a::Model model;
        model.meshes = {cube("Box", 0.5f), cube("Hull", 140.0f)};
        a::MaterialData grey;
        grey.name = "Grey";
        grey.base_color = {0.6f, 0.6f, 0.6f, 1};
        model.materials = {grey};
        JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::write_file(p::join(dir, "assets/models/box.glb"), a::save_glb(model)));
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records())
            for (const a::SubAsset& s : r.subassets) {
                if (s.name == "mesh:Box") crate_mesh = s.id.str();
                if (s.name == "mesh:Hull") hull_mesh = s.id.str();
                if (s.name == "material:Grey") material = s.id.str();
            }
        JAGE_CHECK(db.save() && !crate_mesh.empty() && !hull_mesh.empty() && !material.empty());
        sc::Document main;
        JAGE_CHECK(main.load(p::join(dir, "scenes/main"), issues));
        add(main, "Ground box", placed(32, 2, 32, 4), crate_mesh);
        JAGE_CHECK(main.save(p::join(dir, "scenes/main"), issues));
        sc::Project project;
        JAGE_CHECK(project.open(dir, error));
        jage::streaming::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = o.count_z = 1;
        jage::streaming::ConvertResult r;
        JAGE_CHECK(jage::streaming::convert_to_world(project, o, r, error));
        sc::Document world;
        JAGE_CHECK(world.load(p::join(dir, "scenes/w"), issues));
        world.set_layers({"base", "blockout"});
        JAGE_CHECK(world.save(p::join(dir, "scenes/w"), issues));
        chunk("cabin", {}, [&](sc::Document& d) { add(d, "Table", placed(210, 101, 10), crate_mesh); });
        chunk("cabin@blockout", "blockout", [&](sc::Document& d) { add(d, "Crate", placed(210, 102, 10, 2), crate_mesh); add(d, "Shell", placed(210, 105, 10), hull_mesh); });
    }
    template <typename Fill> void chunk(const std::string& name, std::string_view layer, const Fill& fill, double at_x = 200) {
        sc::Document d;
        std::vector<sc::Issue> issues;
        d.set_kind(sc::DocumentKind::Chunk);
        d.set_name("w/" + name);
        if (!layer.empty()) d.set_layer(layer);
        else d.set_bounds({true, {at_x, 100, 0}, {at_x + 20, 110, 20}});
        fill(d);
        JAGE_CHECK(d.save(p::join(dir, "scenes/w/chunks/" + name), issues));
    }
    void add(sc::Document& d, const char* name, const std::string& transform, const std::string& mesh) const {
        sc::Entity& e = d.create(name, {});
        e.components["Transform"] = json(transform);
        if (!mesh.empty()) e.components["MeshRenderer"] = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + material + "\"}");
    }
};

void look(ed::Session& s, double x, double y, double z) {
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(x)}, {"y", j::Value(y)}, {"z", j::Value(z)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
}
void settle(ed::Session& s) {
    ed::SceneView& v = ed::scene_view(s);
    std::string error;
    const jage::test::HangDeadline deadline(120.0);
    while (v.stale() && deadline.open()) {
        JAGE_CHECK(v.render_now(error));
        if (v.stale()) { (void)v.hold_world(10.0); std::this_thread::yield(); }
    }
    JAGE_CHECK(!v.stale());
}
void look_from(ed::Session& s, double x, double y, double z) { look(s, x, y, z); settle(s); }

j::Value status(ed::Session& s, const char* key) { const j::Value all = s.run("world.status").value; const j::Value* v = all.find(key); return v != nullptr ? *v : j::Value(); }
bool lists(const j::Value& names, std::string_view one) { return names.type() == j::Type::Array && std::ranges::any_of(names.as_array(), [&](const j::Value& v) { return v.as_string() == one; }); }
bool resident(ed::Session& s, std::string_view unit) { return lists(status(s, "resident"), unit); }

// The world open with the camera in the cabin; `kept` 0 leaves every chunk to the camera.
bool open_cabin(ed::Session& s, const Cabin& c, int kept) {
    std::string error;
    s.autosave_enabled = false;
    bool ok = s.open_project(c.dir, error);
    const ed::CommandResult r = s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(205.0)}, {"y", j::Value(104.0)}, {"z", j::Value(18.0)}, {"activate", j::Value(0.0)}, {"load", j::Value(0.0)}, {"kept", j::Value(static_cast<double>(kept))}}));
    ok = ok && r.ok;
    if (!ok) std::printf("    %s %s\n", error.c_str(), r.error.c_str());
    JAGE_CHECK(ok);
    ed::scene_view(s).set_size(320, 180);
    if (ok) look_from(s, 205, 104, 18);
    return ok;
}

// The named object of a chunk's document selected there, as a pick leaves it: the document is not opened by its name.
void select(ed::Session& s, const std::string& document, std::string_view name) {
    std::string error;
    const ed::OpenDocument* d = s.load_scene(document, false, error);
    JAGE_CHECK(d != nullptr);
    if (d == nullptr) return;
    s.set_active(document);
    for (const sc::LocalId id : d->doc->all()) if (d->doc->find(id)->name == name) { s.select({id}, id); return; }
    JAGE_CHECK(false);
}
bool move(ed::Session& s, double x, double y, double z) { return s.run("transform.move", obj({{"x", j::Value(x)}, {"y", j::Value(y)}, {"z", j::Value(z)}})).ok; }

std::vector<double> box(ed::Session& s) {
    std::string error;
    const ed::OpenDocument* d = s.load_scene("w/cabin", false, error);
    if (d == nullptr) return {};
    const sc::ChunkBounds& b = d->doc->bounds();
    return {b.min[0], b.min[1], b.min[2], b.max[0], b.max[1], b.max[2]};
}
const std::vector<double> kBox{200, 100, 0, 220, 110, 20};

// How often the console says it; a line said twice in a row is one entry with its number.
int said(ed::Session& s, std::string_view text) {
    int n = 0;
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.contains(text)) n += static_cast<int>(e.count);
    return n;
}
// The engine's own lines go to the console of the session made after this, and to the test's output again behind it.
struct EngineLines { ~EngineLines() { jage::test::install_sink(); } };

}  // namespace

// Bug: an object placed outside the box of its chunk vanished for a camera beside it, because no chunk lay there.
JAGE_TEST(world_space, the_box_grows_around_a_moved_object_in_its_undo_step_and_a_camera_beside_it_sees_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const Cabin c("editor-space-grow");
    ed::Session s;
    if (!open_cabin(s, c, 0)) return;
    JAGE_CHECK(resident(s, "cabin") && resident(s, "cabin@blockout") && box(s) == kBox);
    // six metres down in the layer's document: the box is the base document's, and one undo takes both back
    select(s, "w/cabin@blockout", "Crate");
    const std::int64_t steps = status(s, "undo_steps").as_int();
    JAGE_CHECK(move(s, 0, -6, 0));
    const std::vector<double> grown = box(s);
    std::printf("    the box from y %.2f to %.2f, undo steps %+lld\n", grown[1], grown[4], static_cast<long long>(status(s, "undo_steps").as_int() - steps));
    JAGE_CHECK(grown == (std::vector<double>{200, 93, 0, 220, 110, 20}) && status(s, "undo_steps").as_int() == steps + 1);
    look_from(s, 210, 96, 16);
    JAGE_CHECK(resident(s, "cabin@blockout") && status(s, "camera_chunk").as_string() == "cabin" && !status(s, "nothing_here").as_bool());
    JAGE_CHECK(s.run("viewport.pick", obj({{"x", j::Value(160.0)}, {"y", j::Value(90.0)}, {"mode", j::Value("replace")}, {"width", j::Value(320.0)}, {"height", j::Value(180.0)}})).ok);
    JAGE_CHECK(s.active()->name == "w/cabin@blockout" && s.selection().size() == 1);
    JAGE_CHECK(s.run("edit.undo").ok && box(s) == kBox);
    settle(s);
    JAGE_CHECK(!resident(s, "cabin@blockout"));
    JAGE_CHECK(s.run("edit.redo").ok && box(s) == grown);
    settle(s);
    JAGE_CHECK(resident(s, "cabin@blockout"));
    JAGE_CHECK(s.run("world.save").ok && s.run("world.close").ok);
    sc::Document saved;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(saved.load(p::join(c.dir, "scenes/w/chunks/cabin"), issues) && saved.bounds().min[1] == 93);
}

// An object's own mesh counts, never one far larger than the box, a collider or an object far away; and the box never shrinks by itself.
JAGE_TEST(world_space, a_hull_a_collider_and_a_far_object_do_not_blow_the_box_up) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const Cabin c("editor-space-hull");
    ed::Session s;
    if (!open_cabin(s, c, 0)) return;
    select(s, "w/cabin@blockout", "Shell");
    JAGE_CHECK(move(s, 0, 1, 0) && box(s) == kBox);
    // the mesh of a crate reaches half a metre out while its position is inside
    select(s, "w/cabin@blockout", "Crate");
    JAGE_CHECK(move(s, 9.5, 0, 0) && box(s) == (std::vector<double>{200, 100, 0, 223, 110, 20}));
    JAGE_CHECK(move(s, -9.5, 0, 0) && box(s) == (std::vector<double>{200, 100, 0, 223, 110, 20}));
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Work floor")}})).ok && s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(placed(210, 103, 10))}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Collider")}, {"value", json(R"({"shape": "Sphere", "radius": 41.0})")}})).ok && box(s) == (std::vector<double>{200, 100, 0, 223, 110, 20}));
    JAGE_CHECK(said(s, "stands too far outside chunk \"cabin\"") == 0 && move(s, 500, 0, 0));
    JAGE_CHECK(box(s) == (std::vector<double>{200, 100, 0, 223, 110, 20}) && said(s, "\"Work floor\" stands too far outside chunk \"cabin\"") == 1);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A box does not grow into another graph chunk's: up to it where the object fits, else not at all and a line says so.
JAGE_TEST(world_space, a_box_does_not_grow_into_another_chunks) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    Cabin c("editor-space-meets");
    c.chunk("shed", {}, [&](sc::Document& d) { c.add(d, "Rake", placed(231, 101, 10), c.crate_mesh); }, 221);
    ed::Session s;
    if (!open_cabin(s, c, 0)) return;
    select(s, "w/cabin@blockout", "Crate");
    JAGE_CHECK(move(s, 9.5, 0, 0) && box(s) == (std::vector<double>{200, 100, 0, 220.5, 110, 20}));
    JAGE_CHECK(move(s, 3, 0, 0) && box(s) == (std::vector<double>{200, 100, 0, 220.5, 110, 20}));
    JAGE_CHECK(said(s, "it would reach into chunk \"shed\"") == 1);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: the chunk being edited unloaded as soon as the camera left its box, with the selection in it.
JAGE_TEST(world_space, an_edited_or_open_chunk_stays_loaded_away_from_the_camera_up_to_a_named_number) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const Cabin c("editor-space-kept");
    ed::Session s;
    if (!open_cabin(s, c, 1)) return;
    // the selection's chunk
    select(s, "w/cabin", "Table");
    look_from(s, 900, 104, 18);
    JAGE_CHECK(resident(s, "cabin") && lists(status(s, "kept"), "cabin") && !resident(s, "cabin@blockout") && said(s, "stay loaded away from the camera") == 0);
    // an unsaved one, another document active; saved, it is the one written last
    JAGE_CHECK(move(s, 0.5, 0, 0));
    s.set_active("w");
    settle(s);
    JAGE_CHECK(resident(s, "cabin"));
    JAGE_CHECK(s.run("world.save").ok);
    look_from(s, 901, 104, 18);
    JAGE_CHECK(resident(s, "cabin"));
    // a second one is past the number: it goes with the camera, its edit stays, and one line says so
    select(s, "w/000_000", "Ground box");
    look_from(s, 32, 10, 50);
    JAGE_CHECK(move(s, 0, 1, 0));
    look_from(s, 900, 104, 18);
    JAGE_CHECK(resident(s, "000_000") && !resident(s, "cabin"));
    // the cabin, written last, was past the number while the ground's chunk was selected; the edit there made that the last one written
    const auto left_out = [&](const char* chunk) { return said(s, "more would fill the memory: \"" + std::string(chunk) + "\" loads and unloads with the camera"); };
    std::printf("    lines for the cabin %d, for the ground %d\n", left_out("cabin"), left_out("000_000"));
    JAGE_CHECK(left_out("cabin") == 1 && left_out("000_000") == 0);
    select(s, "w/cabin", "Table");
    look_from(s, 901, 104, 18);
    look_from(s, 902, 104, 18);
    JAGE_CHECK(resident(s, "cabin") && !resident(s, "000_000") && s.document("w/000_000")->dirty);
    // to and fro with the camera says nothing again
    look_from(s, 32, 10, 50);
    look_from(s, 900, 104, 18);
    std::printf("    lines for the cabin %d, for the ground %d\n", left_out("cabin"), left_out("000_000"));
    JAGE_CHECK(left_out("cabin") == 1 && left_out("000_000") == 1 && said(s, "stay loaded away from the camera") == 2);
    JAGE_CHECK(s.run("world.save").ok);
    // one opened by its name, while another scene is active and another chunk was written last
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("w/cabin@blockout")}})).ok && s.run("world.close").ok);
    ed::Session t;
    if (!open_cabin(t, c, 16)) return;
    JAGE_CHECK(t.run("scene.open", obj({{"name", j::Value("w/cabin@blockout")}})).ok);
    t.set_active("w");
    look_from(t, 900, 104, 18);
    JAGE_CHECK(resident(t, "cabin@blockout") && !resident(t, "cabin"));
    JAGE_CHECK(t.run("world.close").ok);
}

// Where nothing is loaded the Scene view says so after a second, with a button back; with something there, or on its way, it does not.
JAGE_TEST(world_space, a_view_with_nothing_around_the_camera_says_so_and_goes_to_the_nearest_chunk) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const Cabin c("editor-space-nothing");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    {
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(c.dir, error));
        if (!open_cabin(s, c, 0)) return;
        app.set_size(1280, 800);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
        const auto frames = [&](int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(app.frame(0.1f)); };
        const auto line = [&]() -> std::string {
            jage::ui::Element* at = app.main_window().doc->root().find("viewport-nothing");
            jage::ui::Element* text = app.main_window().doc->root().find("viewport-nothing-text");
            return at == nullptr || text == nullptr || at->box().world.width <= 0 ? std::string() : text->text();
        };
        settle(s);
        frames(20);
        JAGE_CHECK(line().empty() && !status(s, "nothing_here").as_bool());
        look_from(s, 210, 88, 10);
        frames(5);
        JAGE_CHECK(line().empty());
        frames(15);
        std::printf("    %s\n", line().c_str());
        JAGE_CHECK(line() == "Nothing is loaded here. The nearest part of the world is \"cabin\", 12 m away.");
        const j::Value nearest = status(s, "nearest");
        JAGE_CHECK(status(s, "nothing_here").as_bool() && nearest.find("chunk")->as_string() == "cabin" && nearest.find("distance")->as_double() == 12.0);
        jage::ui::Element* go = app.main_window().doc->root().find("viewport-nothing-go");
        JAGE_CHECK(go != nullptr && go->text() == "Go there" && go->on_click);
        if (go != nullptr && go->on_click) go->on_click(*go);
        JAGE_CHECK(s.camera.y >= 100.0f && s.camera.y <= 110.0f && s.camera.x == 210.0f);
        settle(s);
        frames(20);
        JAGE_CHECK(line().empty() && resident(s, "cabin") && !status(s, "nothing_here").as_bool());
        JAGE_CHECK(!s.run("world.go_to", obj({{"chunk", j::Value("attic")}})).ok && s.run("world.go_to", obj({{"chunk", j::Value("000_000")}})).ok);
        settle(s);
        JAGE_CHECK(resident(s, "000_000"));
        s.close_project();
    }
    s.shutdown();
}

// In a window a camera that trembles on the edge of a box neither loads nor unloads the chunk at each frame.
JAGE_TEST(world_space, a_camera_on_the_edge_of_a_box_does_not_unload_the_chunk_at_each_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const Cabin c("editor-space-edge");
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = s.frame_loop = true;
    std::string error;
    JAGE_CHECK(s.open_project(c.dir, error));
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(320, 180);
    const auto frame = [&] { s.tick(1.0f / 60.0f); if (s.world_editing() != nullptr) JAGE_CHECK(v.render_now(error, false)); };
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(210.0)}, {"y", j::Value(100.1)}, {"z", j::Value(10.0)}, {"activate", j::Value(0.0)}, {"load", j::Value(0.0)}, {"kept", j::Value(0)}})).ok);
    const jage::test::HangDeadline deadline(120.0);
    while ((s.world_editing() == nullptr || v.stale() || !resident(s, "cabin")) && deadline.open()) frame();
    JAGE_CHECK(resident(s, "cabin"));
    const std::int64_t before = status(s, "unloads").as_int();
    for (int i = 0; i < 60; ++i) { look(s, 210, i % 2 == 0 ? 99.9 : 100.1, 10); frame(); JAGE_CHECK(resident(s, "cabin")); }
    JAGE_CHECK(status(s, "unloads").as_int() == before);
    // and away from it the chunk goes
    look(s, 210, 60, 10);
    while (resident(s, "cabin") && deadline.open()) frame();
    JAGE_CHECK(!resident(s, "cabin"));
    JAGE_CHECK(s.run("world.close").ok);
    s.shutdown();
}

// The fit shows the box and the one around the objects, and sets it only when told to.
JAGE_TEST(world_space, the_fit_shows_both_boxes_and_sets_the_new_one_only_when_told_to) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    Cabin c("editor-space-fit");
    c.chunk("cabin@blockout", "blockout", [&](sc::Document& d) { c.add(d, "Cellar", placed(210, 95, 10, 2), c.crate_mesh); c.add(d, "Shell", placed(210, 105, 10), c.hull_mesh); c.add(d, "Lost", placed(900, 105, 10), {}); });
    const EngineLines back;
    ed::Session s;
    s.install_console_sink();
    if (!open_cabin(s, c, 0)) return;
    // the warning names the directory and the numbers, at the open and in the validation of either document
    s.tick(1.0f / 60.0f);  // the lines of other threads arrive
    JAGE_CHECK(said(s, "w/cabin@blockout: objects of this chunk stand outside its box") == 1);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("w/cabin")}})).ok);
    const j::Value issues = s.run("scene.validate").value;
    const bool named = std::ranges::any_of(issues.find("issues")->as_array(), [](const j::Value& v) { return v.as_string().starts_with("w/cabin@blockout: ") && v.as_string().contains("\"Cellar\" at y 95.00, 5.00 m before its box begins at 100.00") && v.as_string().contains("\"Lost\" at x 900.00, 680.00 m past its box's end at 220.00"); });
    for (const j::Value& v : issues.find("issues")->as_array()) std::printf("    %s\n", v.as_string().c_str());
    JAGE_CHECK(named);
    const ed::CommandResult shown = s.run("world.fit_bounds");
    if (!shown.ok) std::printf("    %s\n", shown.error.c_str());
    JAGE_CHECK(shown.ok && !shown.value.find("applied")->as_bool() && shown.value.find("changes")->as_bool() && box(s) == kBox && status(s, "undo_steps").as_int() == 0);
    if (!shown.ok) return;
    JAGE_CHECK(lists(*shown.value.find("by_position"), "Shell") && lists(*shown.value.find("left_out"), "Lost") && shown.value.find("sides")->find("min")->as_array()[1].as_string() == "Cellar");
    {
        // a window reads the closed documents beside its frames and says the same
        const jage::test::HangDeadline deadline(120.0);
        s.frame_loop = s.watch_in_background = true;
        ed::CommandResult beside = s.run("world.fit_bounds");
        JAGE_CHECK(beside.ok && beside.later);
        for (bool over = !beside.later; !over && deadline.open();) {
            s.tick(1.0f / 60.0f);
            const auto later = beside.later;
            if (ed::CommandResult out; later(s, out)) { beside = std::move(out); over = true; }
        }
        s.frame_loop = s.watch_in_background = false;
        JAGE_CHECK(beside.ok && j::write(beside.value) == j::write(shown.value));
    }
    // the table's mesh to y 101.5, the shell by its position at y 105: two metres beside each
    const std::vector<double> fitted{207, 92, 7, 213, 107, 13};
    JAGE_CHECK(s.run("world.fit_bounds", obj({{"apply", j::Value(true)}})).value.find("applied")->as_bool() && box(s) == fitted && status(s, "undo_steps").as_int() == 1);
    JAGE_CHECK(s.run("edit.undo").ok && box(s) == kBox);
    // the person's answer counts as the word
    std::string asked;
    s.ask_fit_bounds = [&](const std::string& text) { asked = text; return true; };
    JAGE_CHECK(s.run("world.fit_bounds", obj({{"far", j::Value(true)}})).value.find("applied")->as_bool() && box(s)[3] == 902 && asked.contains("now 200.00, 100.00, 0.00 to 220.00, 110.00, 20.00"));
    s.ask_fit_bounds = nullptr;
    JAGE_CHECK(!s.run("world.fit_bounds", obj({{"chunk", j::Value("000_000")}})).ok);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Play says at its start which chunk's objects stand outside its box, naming the directory: a player there finds nothing.
JAGE_TEST(world_space, the_start_of_play_names_a_chunk_whose_objects_stand_outside_its_box) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    Cabin c("editor-space-play");
    c.chunk("cabin@blockout", "blockout", [&](sc::Document& d) { c.add(d, "Cellar", placed(210, 95, 10, 2), c.crate_mesh); });
    sc::Document world;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world.load(p::join(c.dir, "scenes/w"), issues));
    c.add(world, "Player eye", placed(205, 104, 18), {});
    for (const sc::LocalId id : world.all()) if (world.find(id)->name == "Player eye") world.find(id)->components["Camera"] = json("{}");
    JAGE_CHECK(world.save(p::join(c.dir, "scenes/w"), issues));
    const EngineLines back;
    ed::Session s;
    s.install_console_sink();
    if (!open_cabin(s, c, 0)) return;
    constexpr std::string_view kLine = "w/cabin@blockout: objects of this chunk stand outside its box";
    s.tick(1.0f / 60.0f);  // the lines of other threads arrive
    JAGE_CHECK(said(s, kLine) == 1);
    std::string error;
    ed::game_view(s).set_visible(true);
    const bool played = s.play(error);
    if (!played) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(played);
    const jage::test::HangDeadline deadline(60.0);
    while (s.playing() && said(s, kLine) < 2 && deadline.open()) { s.tick(1.0f / 60.0f); (void)ed::game_view(s).render_now(error); }
    JAGE_CHECK(s.playing() && said(s, kLine) == 2);
    s.stop();
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}
