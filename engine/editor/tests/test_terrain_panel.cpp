// The Terrain panel (manual 14, "Terrain panel"), clicked with pointer events on the laid-out page.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>

#include "../src/terrain_panel.hpp"
#include "../src/terrain_unsaved.hpp"
#include "edit_fixture.hpp"
#include "jage/assets/image.hpp"
#include "jage/scene/commands.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace ui = jage::ui;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace tr = jage::terrain;
namespace j = jage::core::json;

namespace {
void open(ed::Session& s, const terrain_test::World& w) {
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("world", error) != nullptr);
}
struct Page {
    explicit Page(ed::Session& session) : s(session), panel(ed::make_panel("terrain")) { rebuild(); }
    void rebuild() {
        doc = std::make_unique<ui::Document>();
        std::string theme;
        JAGE_CHECK(p::read_text(ed::editor_theme_path(), theme) && doc->add_stylesheet(theme, "editor"));
        doc->set_size(420, 640);
        panel->dirty = false;
        panel->build(s, doc->root());
        for (int i = 0; i < 4; ++i) (void)doc->update(0);
    }
    // A press and release in the middle of the element, then the rebuild the editor does after a change.
    bool click(std::string_view name) {
        ui::Element* e = doc->find(name);
        if (e == nullptr || e->box().rect.width <= 0) { std::printf("    nothing to click: %s\n", std::string(name).c_str()); return false; }
        const ui::Point at = e->local_to_world(ui::Point{e->box().rect.width / 2, e->box().rect.height / 2});
        ui::PointerEvent ev;
        ev.x = at.x; ev.y = at.y; ev.button = ui::PointerButton::Left;
        doc->pointer_move(ev); doc->pointer_down(ev); doc->pointer_up(ev);
        panel->tick(s, doc->root(), 0);
        if (panel->dirty) rebuild();
        return true;
    }
    // frames until the running check is done; how far it was is shown meanwhile
    void follow() {
        for (int i = 0; i < 5000 && doc->find("terrain-moved-cancel") != nullptr; ++i) {
            panel->tick(s, doc->root(), 0);
            if (panel->dirty) rebuild(); else p::sleep_ns(1'000'000);
        }
    }
    void type(std::string_view name, std::string_view text) {
        ui::Element* e = doc->find(name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        e->set_text(text);
        if (e->on_change) e->on_change(*e);
        if (panel->dirty) rebuild();
    }
    std::string text(std::string_view name) { const ui::Element* e = doc->find(name); return e == nullptr ? std::string() : e->text(); }
    std::vector<std::string> rows(std::string_view list) {
        std::vector<std::pair<float, std::string>> at;
        if (const ui::Element* e = doc->find(list)) for (const auto& c : e->children()) if (!c->children().empty()) at.emplace_back(c->box().rect.y, c->name());
        std::sort(at.begin(), at.end());
        std::vector<std::string> out;
        for (auto& [y, n] : at) out.push_back(n);
        return out;
    }
    ed::Session& s;
    std::unique_ptr<ed::Panel> panel;
    std::unique_ptr<ui::Document> doc;
};
}  // namespace

JAGE_TEST(terrain_panel, layers_are_chosen_found_kept_on_top_and_edited_with_their_refusals) {
    terrain_test::World w("editor-terrain-panel");
    ed::Session s;
    open(s, w);
    Page page(s);
    JAGE_CHECK((page.rows("terrain-layers") == std::vector<std::string>{"terrain-layer-0", "terrain-layer-1"}) && page.text("terrain-chosen-name") == "grass");
    JAGE_CHECK(page.click("terrain-layer-1") && ed::terrain_layer_choice(s).layer == 1 && page.text("terrain-chosen-name") == "rock");
    // rock is painted on every quad: the refusal stands in the panel, in the command's words
    JAGE_CHECK(page.click("terrain-layer-remove") && page.text("terrain-refusal").find("layer 1 is used by 256 quads in 4 tiles") != std::string::npos);
    JAGE_CHECK(page.click("terrain-layer-add"));
    page.type("terrain-name", "sand");
    JAGE_CHECK(page.click("terrain-name-ok") && page.text("terrain-refusal").empty() && ed::terrain_layer_choice(s).layer == 2 && page.text("terrain-chosen-name") == "sand");
    JAGE_CHECK(page.click("terrain-layer-rename"));
    page.type("terrain-name", "clay");
    JAGE_CHECK(page.click("terrain-name-ok") && page.text("terrain-chosen-name") == "clay");
    JAGE_CHECK(page.click("terrain-layer-up") && ed::terrain_layer_choice(s).layer == 1 && page.text("terrain-chosen-name") == "clay");
    std::string error;
    const auto& layers = s.document("world")->doc->terrain().layers;
    JAGE_CHECK((layers == std::vector<std::string>{"grass", "clay", "rock"}));
    // a favourite leads, then the layers painted last, then the table's order; a search shows the table's order
    ed::note_painted_layer(s, 1);
    page.rebuild();
    JAGE_CHECK(page.rows("terrain-layers").front() == "terrain-layer-1");
    JAGE_CHECK(page.click("terrain-favourite-2") && (page.rows("terrain-layers") == std::vector<std::string>{"terrain-layer-2", "terrain-layer-1", "terrain-layer-0"}));
    page.type("terrain-search", "GRA");
    JAGE_CHECK((page.rows("terrain-layers") == std::vector<std::string>{"terrain-layer-0"}));
    page.type("terrain-search", "nothing");
    JAGE_CHECK(page.doc->find("terrain-none") != nullptr);
}

JAGE_TEST(terrain_panel, a_table_of_219_layers_builds_the_visible_rows_alone_with_their_textures) {
    terrain_test::World w("editor-terrain-panel-many");
    std::string error;
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.project.load_document("world", doc, issues, error));
    sc::WorldTerrain t = doc.terrain();
    t.layers.clear();
    std::string table = "{\"layers\":[";
    for (int i = 0; i < 219; ++i) {
        char name[16];
        std::snprintf(name, sizeof name, "layer-%03d", i);
        t.layers.emplace_back(name);
        table += std::string(i == 0 ? "" : ",") + "{\"index\":" + std::to_string(i) + ",\"albedo\":\"ground-" + std::to_string(i) + ".png\"}";
    }
    doc.set_terrain(t);
    JAGE_CHECK(doc.save(issues) && p::create_directories(p::join(w.folder, "assets/ground")) && p::write_text(p::join(w.folder, "assets/ground/layers.json"), table + "]}"));
    sc::Project project;
    JAGE_CHECK(project.open(w.folder, error));
    project.settings().set("streaming", j::Value(j::Object{{"client", j::Value(j::Object{{"terrain_layers", j::Value("assets/ground/layers.json")}})}}));
    JAGE_CHECK(project.save(error));
    ed::Session s;
    open(s, w);
    const auto t0 = std::chrono::steady_clock::now();
    Page page(s);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const std::size_t shown = page.rows("terrain-layers").size();
    std::printf("    219 layers: built and laid out in %.2f ms without thumbnails, %zu rows held\n", ms, shown);
    JAGE_CHECK(shown > 5 && shown < 40);
    const auto rows = ed::terrain_layer_rows(s, "ground-21", {});
    JAGE_CHECK(rows.size() == 10 && rows[0].index == 21 && rows[0].texture == "ground/ground-21.png");
    page.type("terrain-search", "218");
    JAGE_CHECK((page.rows("terrain-layers") == std::vector<std::string>{"terrain-layer-218"}));
}

JAGE_TEST(terrain_panel, objects_whose_ground_moved_are_listed_selected_and_dropped) {
    const jage::jobs::ScopedStart jobs(2);  // the check runs beside the frames
    terrain_test::World w("editor-terrain-panel-moved");
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document chunk;
    JAGE_CHECK(chunk.load(w.tile(0, 0), issues));
    for (std::uint32_t i = 1; i <= 2; ++i) {
        chunk.create(i == 1 ? "crate" : "barrel", {}, sc::LocalId{i}, sc::kFirstStableRef + i);
        j::Value v;
        j::ParseError pe;
        JAGE_CHECK(j::parse(i == 1 ? R"({"position":[-96,10,288]})" : R"({"position":[-90,10,290]})", v, pe) && sc::apply(chunk, sc::cmd_set_component(sc::LocalId{i}, "Transform", v)).ok);
    }
    JAGE_CHECK(chunk.save());
    ed::Session s;
    open(s, w);
    (void)s.begin_world_editing("world");
    j::Value raise;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"x":4,"z":4,"radius":16,"strength":2,"falloff":"constant"})", raise, pe) && s.run("terrain.raise", raise).ok);
    Page page(s);
    JAGE_CHECK(page.click("terrain-tab-moved") && page.doc->find("terrain-moved-none") != nullptr && page.click("terrain-moved-check"));
    page.follow();
    JAGE_CHECK(page.rows("terrain-moved").size() == 2);
    JAGE_CHECK(page.click("terrain-select-0") && s.active()->name == "world/000_000" && s.selection().size() == 1);
    JAGE_CHECK(page.click("terrain-drop-0") && page.rows("terrain-moved").size() == 1);
    const auto height = [&](std::uint32_t id) { return s.document("world/000_000")->doc->find(sc::LocalId{id})->components["Transform"].find("position")->as_array()[1].as_double(); };
    JAGE_CHECK(height(1) == 12 && height(2) == 10);
    JAGE_CHECK(page.click("terrain-drop-all") && height(2) == 12 && page.doc->find("terrain-moved-none") != nullptr);
    // what stands on the new ground is not offered again
    JAGE_CHECK(page.click("terrain-moved-check"));
    page.follow();
    JAGE_CHECK(page.rows("terrain-moved").empty() && page.doc->find("terrain-moved-none") != nullptr);
    JAGE_CHECK(s.undo().ok && height(2) == 10 && height(1) == 12);
    s.end_world_editing();
}

JAGE_TEST(terrain_panel, failed_terrain_writes_show_retry_and_save_copies_banner) {
    terrain_test::World w("editor-terrain-panel-failed");
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    open(s, w);
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;

    Page page(s);
    JAGE_CHECK(page.doc->find("terrain-writes-failed") == nullptr);

    std::atomic<bool> fail_write{true};
    kept->before_files = [&](std::string& why) { if (fail_write.load()) { why = "disk full"; return false; } return true; };
    kept->behind = true;
    j::Value p_raise;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"x":2,"z":2,"radius":3,"strength":2,"falloff":"constant"})", p_raise, pe));
    JAGE_CHECK(s.run("terrain.raise", p_raise).ok);
    kept->behind = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1);

    page.panel->tick(s, page.doc->root(), 0);
    if (page.panel->dirty) page.rebuild();
    JAGE_CHECK(page.doc->find("terrain-writes-failed") != nullptr && page.text("terrain-writes-reason").find("disk full") != std::string::npos);
    JAGE_CHECK(page.click("terrain-writes-save-copies"));

    fail_write = false;
    JAGE_CHECK(page.click("terrain-writes-retry"));
    JAGE_CHECK(kept->failures("world").empty() && page.doc->find("terrain-writes-failed") == nullptr);
}

JAGE_TEST(terrain_panel, mask_and_material_depth_share_one_undo_step_and_validate_before_writing) {
    terrain_test::World w("editor-terrain-mask");
    std::string error;
    const std::string dir = p::join(w.folder, "assets/ground"), path = p::join(dir, "layers.json");
    const std::string before = R"({"layers":[{"index":1,"albedo":"stone.png","tile_x":2},{"index":0,"albedo":"sand.png"}]})";
    JAGE_CHECK(p::create_directories(dir) && p::write_text(path, before));
    jage::assets::Image img;
    img.width = img.height = 1;
    img.pixels = {0, 192, 230, 64};
    JAGE_CHECK(p::write_file(p::join(dir, "mask.png"), jage::assets::encode_png(img)));
    w.project.settings().set("streaming", j::Value(j::Object{{"client", j::Value(j::Object{{"terrain_layers", j::Value("assets/ground/layers.json")}})}}));
    JAGE_CHECK(w.project.save(error));
    ed::Session session;
    open(session, w);
    ed::choose_terrain_layer(session, 1);
    Page page(session);
    JAGE_CHECK(page.click("terrain-layer-mask"));
    JAGE_CHECK(page.doc->find("terrain-mask") != nullptr);
    if (page.doc->find("terrain-mask") == nullptr) return;
    page.type("terrain-mask", "mask.png");
    page.type("terrain-height-blend", "0.25");
    page.type("terrain-layer-depth", "0.12");
    page.type("terrain-layer-level", "0.33");
    JAGE_CHECK(page.click("terrain-mask-apply"));
    std::string after, text;
    JAGE_CHECK(p::read_text(path, after) && after != before);
    j::Value table;
    j::ParseError pe;
    JAGE_CHECK(j::parse(after, table, pe) && table.find("height_blend") && table.find("height_blend")->as_double() == 0.25);
    const auto& rock = table.find("layers")->as_array()[0];
    JAGE_CHECK(rock.find("mask") && rock.find("mask")->as_string() == "mask.png" && rock.find("tile_x")->as_int() == 2 && rock.find("depth") && rock.find("depth")->as_double() == 0.12 && rock.find("level") && rock.find("level")->as_double() == 0.33);
    JAGE_CHECK(session.undo().ok && p::read_text(path, text) && text == before);
    JAGE_CHECK(session.redo().ok && p::read_text(path, text) && text == after);
    const auto edit = [&](const char* mask, double depth) {
        return session.run("terrain.layer.mask", j::Value(j::Object{{"index", j::Value(std::int64_t{1})}, {"mask", j::Value(mask)}, {"height_blend", j::Value(depth)}})).ok;
    };
    JAGE_CHECK(!edit("../mask.png", 0) && !edit("missing.png", 0) && !edit("layers.json", 0));
    JAGE_CHECK(!edit("mask.png", 1.01) && !edit("mask.png", -0.01) && p::read_text(path, text) && text == after);
    const auto deep = [&](double metres) { return session.run("terrain.layer.mask", j::Value(j::Object{{"index", j::Value(std::int64_t{1})}, {"depth", j::Value(metres)}})).ok; };
    JAGE_CHECK(!deep(1.01) && !deep(-0.01) && p::read_text(path, text) && text == after);
    const auto level = [&](double height) { return session.run("terrain.layer.mask", j::Value(j::Object{{"index", j::Value(std::int64_t{1})}, {"level", j::Value(height)}})).ok; };
    JAGE_CHECK(!level(1.01) && p::read_text(path, text) && text == after);
    JAGE_CHECK(level(-1) && p::read_text(path, text) && text.find("\"level\"") == std::string::npos && text.find("\"depth\"") != std::string::npos);
    JAGE_CHECK(edit("", 0) && p::read_text(path, text) && text.find("\"mask\"") == std::string::npos);
    JAGE_CHECK(deep(0) && p::read_text(path, text) && text.find("\"depth\"") == std::string::npos);
}
