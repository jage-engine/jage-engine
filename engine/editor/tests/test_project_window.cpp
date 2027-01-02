// The Project window driven by pointer and keys: order, folding, selection, search (manual 14, "Project window").
#include <algorithm>
#include <array>
#include <functional>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/audio/audio.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/post.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace ui = jage::ui;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }

// a project in a headless editor, and what a person does to it
struct Editor {
    jage::test::TempDir dir;
    ed::Session s;
    ed::EditorApp app{s, true};
    bool ok = false;
    explicit Editor(const char* tag, std::initializer_list<const char*> files = {}) : dir(tag, false) {
        std::string error;
        s.autosave_enabled = false;
        ok = jage::scene::Project::create(dir.path(), "window", error);
        for (const char* f : files) write(f, std::string("{\"file\": \"") + f + "\"}");
        ok = ok && app.init(error);
        app.set_size(1280, 1400);
        ok = ok && app.open_project(dir.path(), error) && s.run("asset.scan").ok;
        frames(2);
        if (!ok) std::printf("    %s\n", error.c_str());
    }
    void write(std::string_view path, std::string_view text) const {
        const std::string full = p::join(p::join(dir.path(), "assets"), path);
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(full))) && p::write_text(full, text));
    }
    void frames(int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(app.frame(0.016f)); }
    // A command, and the frames until it has answered and the files it changes beside them are in place.
    ed::CommandResult settled(const char* command, const j::Value& params = j::Value(j::Object{})) {
        ed::CommandResult r = s.run(command, params);
        const jage::test::HangDeadline wait(60);
        while (((r.later != nullptr && !r.later(s, r)) || !s.files_running().empty()) && wait.open()) { frames(1); p::sleep_ns(1'000'000); }
        JAGE_CHECK(r.later == nullptr && s.files_running().empty());
        return r;
    }
    ui::Document& doc() { return *app.main_window().doc; }
    ui::Element* find(std::string_view name) { return doc().root().find(name); }
    // the element a row of the window carries: data-folder in the tree, data-asset in the list
    ui::Element* row(std::string_view attribute, std::string_view value) {
        ui::Element* out = nullptr;
        doc().root().visit([&](ui::Element& e) { if (e.attributes().contains(attribute) && e.attribute(attribute) == value && e.box().world.width > 0) out = &e; });
        return out;
    }
    std::vector<std::string> rows(std::string_view attribute) {
        std::vector<std::pair<float, std::string>> at;
        doc().root().visit([&](ui::Element& e) { if (e.attributes().contains(attribute)) at.emplace_back(e.box().world.y, e.attribute(attribute)); });
        std::sort(at.begin(), at.end());
        std::vector<std::string> out;
        for (auto& [y, name] : at) out.push_back(std::move(name));
        return out;
    }
    void press(ui::Element* e, bool shift = false, bool ctrl = false) {
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        ui::PointerEvent ev;
        ev.x = e->box().world.x + std::min(e->box().world.width * 0.5f, 60.0f);
        ev.y = e->box().world.y + e->box().world.height * 0.5f;
        ev.button = ui::PointerButton::Left;
        ev.shift = shift;
        ev.ctrl = ctrl;
        doc().pointer_move(ev);
        doc().pointer_down(ev);
        doc().pointer_up(ev);
        frames(2);
    }
    static ui::PointerEvent at(const ui::Element& e) {
        ui::PointerEvent ev;
        ev.x = e.box().world.x + std::min(e.box().world.width * 0.5f, 60.0f);
        ev.y = e.box().world.y + e.box().world.height * 0.5f;
        ev.button = ui::PointerButton::Left;
        return ev;
    }
    // a press on `from`, a move in steps with a frame each, and the release on `to`
    void drag(ui::Element* from, ui::Element* to, const char* picture = nullptr) {
        JAGE_CHECK(from != nullptr && to != nullptr);
        if (from == nullptr || to == nullptr) return;
        const ui::PointerEvent a = at(*from), b = at(*to);
        doc().pointer_move(a);
        doc().pointer_down(a);
        for (int i = 1; i <= 4; ++i) {
            ui::PointerEvent m = a;
            m.x += (b.x - a.x) * static_cast<float>(i) / 4;
            m.y += (b.y - a.y) * static_cast<float>(i) / 4;
            doc().pointer_move(m);
            frames(1);
        }
        if (picture != nullptr) still(picture);
        doc().pointer_up(b);
        frames(2);
    }
    // the right button on an element, then the menu row of that name
    void choose(ui::Element* e, const char* item) {
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        ui::PointerEvent ev = at(*e);
        ev.button = ui::PointerButton::Right;
        doc().pointer_move(ev);
        doc().pointer_down(ev);
        doc().pointer_up(ev);
        frames(2);
        press(find(std::string("menu-item-") + item));
    }
    [[nodiscard]] std::vector<std::string> children(std::string_view parent) {
        std::vector<std::string> out;
        const jage::scene::Document& d = *s.active()->doc;
        const jage::scene::Entity* p = parent.empty() ? nullptr : d.find_name(std::string(parent));
        for (const jage::scene::LocalId c : p != nullptr ? p->children : d.roots()) out.push_back(d.find(c)->name);
        return out;
    }
    [[nodiscard]] ui::Element* entity_row(std::string_view name) {
        const jage::scene::Entity* e = s.active()->doc->find_name(std::string(name));
        return e != nullptr ? find("row-" + e->id.str()) : nullptr;
    }
    [[nodiscard]] std::string material_of(std::string_view name) {
        const jage::scene::Entity* e = s.active()->doc->find_name(std::string(name));
        const auto c = e != nullptr ? e->components.find("MeshRenderer") : std::map<std::string, j::Value>::const_iterator{};
        const j::Value* v = e != nullptr && c != e->components.end() ? c->second.find("material") : nullptr;
        return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
    }
    [[nodiscard]] std::string id(std::string_view path) { const auto r = s.assets()->find_path(path); return r != nullptr ? r->id.str() : std::string(); }
    [[nodiscard]] bool on_disk(std::string_view path) const { return p::exists(p::join(p::join(dir.path(), "assets"), path)); }
    void key(p::Key k, bool shift = false, bool super = false) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.window = app.main_window().window;
        e.key = k;
        e.mods.shift = shift;
        e.mods.super = super;
        app.handle_event(e);
        e.type = p::EventType::KeyUp;
        app.handle_event(e);
        frames(2);
    }
    void type(std::string_view text) {
        for (const char c : text) {
            p::Event e;
            e.type = p::EventType::Text;
            e.window = app.main_window().window;
            e.codepoint = static_cast<std::uint32_t>(c);
            app.handle_event(e);
            frames(1);
        }
    }
    // Headless frames lay out and paint nothing: the Scene view has a size and a scene to pick in once the window was drawn.
    bool paint(jage::assets::Image* out = nullptr) {
        jage::assets::Image img;
        std::string error;
        if (!app.screenshot(img.pixels, error)) return false;
        img.width = app.main_window().width;
        img.height = app.main_window().height;
        if (out != nullptr) *out = std::move(img);
        return true;
    }
    // A picture of the editor, drawn on every run; JAGE_PROJECT_WINDOW_STILLS names the folder it is written to (evidence, nothing reads it).
    void still(const char* name) {
        jage::assets::Image img;
        const bool drawn = paint(&img);
        const char* folder = std::getenv("JAGE_PROJECT_WINDOW_STILLS");
        if (folder == nullptr || *folder == 0) return;
        if (!drawn) { std::printf("    still %s: the window was not drawn\n", name); return; }
        (void)p::write_file(p::join(folder, std::string(name) + ".png"), jage::assets::encode_png(img));
    }
};
// a cube of one metre, one mesh part
constexpr const char* kCube = R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0, "name": "Cube"}], "meshes": [{"name": "Cube", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}], "accessors": [{"bufferView": 0, "componentType": 5126, "count": 8, "type": "VEC3", "min": [-0.5, -0.5, -0.5], "max": [0.5, 0.5, 0.5]}, {"bufferView": 1, "componentType": 5123, "count": 36, "type": "SCALAR"}], "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 96}, {"buffer": 0, "byteOffset": 96, "byteLength": 72}], "buffers": [{"byteLength": 168, "uri": "data:application/octet-stream;base64,AAAAvwAAAL8AAAC/AAAAPwAAAL8AAAC/AAAAPwAAAD8AAAC/AAAAvwAAAD8AAAC/AAAAvwAAAL8AAAA/AAAAPwAAAL8AAAA/AAAAPwAAAD8AAAA/AAAAvwAAAD8AAAA/AAACAAEAAAADAAIABAAFAAYABAAGAAcAAAABAAUAAAAFAAQAAwAHAAYAAwAGAAIAAAAEAAcAAAAHAAMAAQACAAYAAQAGAAUA"}]})";
using Names = std::vector<std::string>;
void print(const char* what, const Names& names) { std::string line; for (const std::string& n : names) line += " " + n; std::printf("    %s:%s\n", what, line.c_str()); }
}  // namespace

// Names without case and numbers by value, umlauts beside their letter, a folder's children under it, folders before assets.
JAGE_TEST(project_window, tree_and_list_are_in_natural_order_and_the_sort_is_kept) {
    Editor e("pw-order", {"ui/x/a.json", "ui-old/b.json", "Zoo/c.json", "art/d.json", "lod10.json", "lod2.json", "\xC3\x84pfel.json", "apfelmus.json", "Auto.json", "zebra.material.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    JAGE_CHECK(e.s.run("asset.view", obj({{"unfold", j::Value("ui")}})).ok);
    e.frames(2);
    const Names tree = e.rows("data-folder"), list = e.rows("data-asset");
    print("tree", tree);
    print("list", list);
    JAGE_CHECK(tree == Names({"*", "", "art", "ui", "ui/x", "ui-old", "Zoo", "#prefabs", "#scripts"}));
    JAGE_CHECK(list == Names({"art/", "ui/", "ui-old/", "Zoo/", "\xC3\x84pfel.json", "apfelmus.json", "Auto.json", "lod2.json", "lod10.json", "zebra.material.json"}));
    // a click on the column head turns the order round, and another session of the project finds it so
    e.press(e.find("assets-sort-name"));
    JAGE_CHECK(e.rows("data-asset").front() == "Zoo/" && e.rows("data-asset").back() == "\xC3\x84pfel.json");
    ed::Session again;
    again.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(again.open_project(e.dir.path(), error) && ed::asset_view(again).descending && ed::asset_view(again).open("ui"));
    // one sort per change of the database, not per rebuild of the panel
    const std::uint64_t built = ed::asset_index(e.s).rebuilds();
    for (int i = 0; i < 3; ++i) { e.s.touch("change"); e.frames(1); }
    JAGE_CHECK(ed::asset_index(e.s).rebuilds() == built);
}

JAGE_TEST(project_window, a_narrow_list_keeps_the_file_name_beside_the_details) {
    Editor e("pw-narrow", {"art/a.json", "ui/b.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    constexpr const char* file = "Sweet Flower.png";
    jage::assets::Image img;
    img.width = img.height = 1;
    img.pixels = {244, 179, 72, 255};
    JAGE_CHECK(p::write_file(p::join(e.dir.path(), "assets/Sweet Flower.png"), jage::assets::encode_png(img)));
    e.app.set_size(1280, 800);
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(2);
    e.press(e.row("data-asset", file));
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("build")}})).ok);
    e.frames(3);
    e.still("narrow");
    auto* body = e.find("assets-body");
    auto* detail = e.find("assets-detail");
    auto* head = e.find("assets-columns");
    if (!body || !detail || !head) { JAGE_CHECK(false); return; }
    const auto check = [&](int width, std::size_t visible) {
        body->set_inline_property("width", std::to_string(width) + "px");
        e.frames(2);
        auto* row = e.row("data-asset", file);
        if (!row) { JAGE_CHECK(false); return; }
        std::printf("    body %.0f list %.0f name %.0f\n", static_cast<double>(body->box().world.width), static_cast<double>(head->box().world.width), static_cast<double>(row->child(2)->box().world.width));
        JAGE_CHECK(row->child(2)->text() == file && row->child(2)->box().world.width >= 120);
        for (std::size_t i = 0; i < 4; ++i) {
            const auto& column = *head->child(i);
            JAGE_CHECK((column.style().display != ui::Display::None) == (i < visible));
            if (i > 0) JAGE_CHECK((row->child(i + 4)->style().display != ui::Display::None) == (i < visible));
            if (i >= visible) continue;
            const auto r = column.box().world;
            JAGE_CHECK(r.x + r.width <= detail->box().world.x);
            if (i > 0) JAGE_CHECK(std::abs(r.x - row->child(i + 4)->box().world.x) < 1);
        }
    };
    check(960, 4);
    check(890, 3);
    check(800, 2);
    check(730, 1);
    check(615, 1);
    check(960, 4);
}

// A script another program puts below source/ comes into the open Scripts folder while nobody touches the editor.
JAGE_TEST(project_window, a_script_another_program_adds_comes_into_the_open_folder) {
    Editor e("foreign-script");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const std::string source = p::join(p::resolved_path(e.dir.path()), "source");
    const auto comes = [&](const char* name) {
        const std::string row = std::string("assets-script-") + name;
        const jage::test::HangDeadline wait(60);
        while (e.find(row) == nullptr && wait.open()) { e.frames(1); p::sleep_ns(1'000'000); }
        return e.find(row) != nullptr;
    };
    JAGE_CHECK(p::create_directories(source) && p::write_text(p::join(source, "First.cs"), "// one"));
    e.s.watch_in_background = true;
    JAGE_CHECK(e.s.run("asset.view", obj({{"folder", j::Value("#scripts")}, {"thumbnails", j::Value(false)}})).ok && comes("First.cs"));
    JAGE_CHECK(p::write_text(p::join(source, "Second.cs"), "// two") && comes("Second.cs"));
}

// Bug: the folder tree was always unfolded. The arrow, a double click and the arrow keys fold it, empty folders show, the state is kept.
// A library's document in the Inspector: an asset chosen afterwards takes its place.
JAGE_EDITOR_INSPECTOR_CONTENT("test-project-window", [](ed::Session&) { return std::uint64_t{1}; }, [](ed::Session&, ui::Element& parent) { parent.add(ui::make_element("Label")).set_name("library-document"); });

JAGE_TEST(project_window, an_asset_chosen_takes_the_inspector_from_a_librarys_document) {
    Editor e("pw-inspector", {"a1.json", "a2.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    JAGE_CHECK(ed::show_in_inspector(e.s, "test-project-window") && e.app.frame(0.016f) && e.app.frame(0.016f) && e.find("library-document") != nullptr);
    e.press(e.row("data-asset", "a1.json"));
    JAGE_CHECK(e.app.frame(0.016f) && e.app.frame(0.016f));
    JAGE_CHECK(e.s.inspected_content.empty() && e.find("library-document") == nullptr && e.s.asset_selection == "a1.json");
}

JAGE_TEST(project_window, folders_fold_by_arrow_double_click_and_keys) {
    Editor e("pw-fold", {"art/rocks/big/a.json", "art/trees/b.json", "ui/c.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    JAGE_CHECK(p::create_directories(p::join(e.dir.path(), "assets/art/empty")));
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(2);
    JAGE_CHECK(e.rows("data-folder") == Names({"*", "", "art", "ui", "#prefabs", "#scripts"}));
    e.press(e.row("data-folder", "art") != nullptr ? e.row("data-folder", "art")->child(0) : nullptr);
    JAGE_CHECK(e.rows("data-folder") == Names({"*", "", "art", "art/empty", "art/rocks", "art/trees", "ui", "#prefabs", "#scripts"}));
    e.press(e.row("data-folder", "art"));
    e.press(e.row("data-folder", "art"));  // the second click within half a second folds
    JAGE_CHECK(e.rows("data-folder") == Names({"*", "", "art", "ui", "#prefabs", "#scripts"}));
    e.key(p::Key::Right);
    e.key(p::Key::Right);
    e.key(p::Key::Down);
    e.key(p::Key::Right);
    JAGE_CHECK(ed::asset_view(e.s).folder == "art/rocks" && e.row("data-folder", "art/rocks/big") != nullptr);
    e.still("tree-unfolded");
    e.key(p::Key::Left);
    e.key(p::Key::Left);
    JAGE_CHECK(ed::asset_view(e.s).folder == "art" && e.row("data-folder", "art/rocks/big") == nullptr);
    // the splitter drags
    ui::Element* handle = e.find("assets-splitter");
    JAGE_CHECK(handle != nullptr);
    if (handle == nullptr) return;
    ui::PointerEvent ev;
    ev.x = handle->box().world.x + 1; ev.y = handle->box().world.y + 10; ev.button = ui::PointerButton::Left;
    e.doc().pointer_down(ev);
    ev.x += 60;
    e.doc().pointer_move(ev);
    e.doc().pointer_up(ev);
    e.frames(1);
    JAGE_CHECK(std::abs(ed::asset_view(e.s).tree_width - 261) < 2 && std::abs(e.find("assets-folders")->box().rect.width - 261) < 2);
    ed::Session again;
    again.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(again.open_project(e.dir.path(), error) && ed::asset_view(again).open("art") && std::abs(ed::asset_view(again).tree_width - 261) < 2);
}

// Shift and Cmd select several, the arrow keys walk, typing finds; none of it reaches the scene's shortcuts.
JAGE_TEST(project_window, several_assets_are_selected_by_pointer_and_keys) {
    Editor e("pw-select", {"a1.json", "a2.json", "a3.json", "b1.json", "wood.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    const auto selected = [&] {
        Names out;
        e.doc().root().visit([&](ui::Element& el) { if (el.attributes().contains("data-asset") && el.has_class("jage-row--selected")) out.push_back(el.attribute("data-asset")); });
        std::sort(out.begin(), out.end());
        return out;
    };
    e.press(e.row("data-asset", "a1.json"));
    e.press(e.row("data-asset", "a3.json"), true);
    JAGE_CHECK(selected() == Names({"a1.json", "a2.json", "a3.json"}));
    e.press(e.row("data-asset", "a2.json"), false, true);
    JAGE_CHECK(selected() == Names({"a1.json", "a3.json"}));
    e.press(e.row("data-asset", "a1.json"));
    e.key(p::Key::Down);
    JAGE_CHECK(selected() == Names({"a2.json"}) && e.s.asset_selection == "a2.json");
    e.key(p::Key::Down, true);
    JAGE_CHECK(selected() == Names({"a2.json", "a3.json"}));
    const std::string tool = e.s.tool;
    e.key(p::Key::W);  // the move tool's key
    e.type("wo");
    JAGE_CHECK(selected() == Names({"wood.json"}) && e.s.tool == tool);
    // Delete in the Project window leaves the scene's selection alone
    const ed::CommandResult made = e.s.run("entity.create", obj({{"name", j::Value("Hero")}}));
    JAGE_CHECK(made.ok);
    const std::size_t entities = e.s.active()->doc->entity_count();
    e.frames(2);
    e.press(e.row("data-asset", "a1.json"));
    e.key(p::Key::Delete);
    JAGE_CHECK(e.s.active()->doc->entity_count() == entities);
#if defined(__APPLE__)
    // the delete key of a Mac keyboard asks as Delete does, with Command and without
    for (const bool command : {false, true}) {
        p::clear_dialog_answers();
        p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Cancel});
        e.key(p::Key::Backspace, false, command);
        e.frames(4);
        JAGE_CHECK(p::dialog_answers_pending() == 0 && e.on_disk("a1.json") && e.s.active()->doc->entity_count() == entities);
    }
    p::clear_dialog_answers();
#endif
    e.key(p::Key::A, false, true);
    JAGE_CHECK(selected().size() == 5);
}

// Bug: each typed character took the focus off the search field, and the search knew one substring with its case.
JAGE_TEST(project_window, search_takes_words_and_types_and_keeps_the_focus) {
    Editor e("pw-search", {"oak/bark.material.json", "props/Oak Table.json", "props/table.material.json", "walls/brick.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.press(e.find("assets-filter"));
    e.type("oak");
    JAGE_CHECK(e.doc().focused() != nullptr && e.doc().focused()->name() == "assets-filter" && e.doc().focused()->text() == "oak");
    JAGE_CHECK(e.rows("data-asset") == Names({"props/Oak Table.json", "oak/bark.material.json"}));  // the name before the path
    e.type(" t:mat");
    JAGE_CHECK(e.rows("data-asset") == Names({"oak/bark.material.json"}));
    const ed::CommandResult listed = e.s.run("asset.list", obj({{"query", j::Value("TABLE prop")}}));
    JAGE_CHECK(listed.ok && listed.value.find("assets")->as_array().size() == 2);
    e.still("search");
}

// A word with * or ? is a pattern: of the whole name, or of the whole path when it holds a slash.
JAGE_TEST(project_window, search_takes_patterns) {
    Editor e("pw-glob", {"oak/bark.material.json", "oak/note.json", "props/Oak Table.json", "props/deep/table2.json", "props/table.material.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.press(e.find("assets-filter"));
    e.type("*.material.json");
    JAGE_CHECK(e.rows("data-asset") == Names({"oak/bark.material.json", "props/table.material.json"}));
    const auto found = [&](const char* query) {
        std::set<std::string> out;
        const ed::CommandResult r = e.s.run("asset.list", obj({{"query", j::Value(query)}}));
        JAGE_CHECK(r.ok);
        if (r.ok) for (const j::Value& a : r.value.find("assets")->as_array()) out.insert(a.find("path")->as_string());
        return out;
    };
    using Set = std::set<std::string>;
    JAGE_CHECK(found("table?.json") == Set({"props/deep/table2.json"}) && found("TABLE*") == Set({"props/deep/table2.json", "props/table.material.json"}));
    JAGE_CHECK(found("props/*table*") == Set({"props/Oak Table.json", "props/deep/table2.json", "props/table.material.json"}));
    JAGE_CHECK(found("*.json oak") == Set({"oak/bark.material.json", "oak/note.json", "props/Oak Table.json"}) && found("t:material props/*") == Set({"props/table.material.json"}));
    JAGE_CHECK(found("bark").size() == 1 && found("bark?").empty());
}

// In the window the cache is cleared beside the frame, and the caller's answer comes when that is done.
JAGE_TEST(project_window, the_cache_is_cleared_beside_the_frame) {
    Editor e("pw-cache");
    if (!e.ok) { JAGE_CHECK(false); return; }
    const std::string state = p::join(e.dir.path(), "cache/build/state-test/one.bin");
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(state))) && p::write_text(state, "0123456789"));
    // a person is asked once, by name, and No keeps every file
    std::string asked;
    std::size_t questions = 0;
    bool yes = false;
    e.s.ask_clear_cache = [&](const std::string& text) { asked = text; ++questions; return yes; };
    const ed::CommandResult kept = e.s.run("cache.clear");
    JAGE_CHECK(!kept.ok && !kept.later && questions == 1 && !e.s.clearing_cache() && p::exists(state));
    for (const char* named : {"cache/derived", "cache/thumbnails", "cache/build", "take longer once"}) JAGE_CHECK(asked.find(named) != std::string::npos);
    yes = true;
    ed::CommandResult r = e.s.run("cache.clear");
    JAGE_CHECK(questions == 2);
    e.s.ask_clear_cache = nullptr;
    const auto later = r.later;
    JAGE_CHECK(r.ok && later);
    if (!later) return;
    // no build and no Play begins under it
    for (const char* name : {"build.run", "build.and-run", "play.start"}) {
        const ed::CommandResult refused = e.s.run(name);
        JAGE_CHECK(!refused.ok && refused.error.find("the project cache is being cleared") != std::string::npos);
    }
    const jage::test::HangDeadline wait(60);
    bool ended = later(e.s, r);
    while (!ended && wait.open()) { e.frames(1); ended = later(e.s, r); }
    JAGE_CHECK(ended && r.ok && !p::exists(state) && r.value.find("files") != nullptr && r.value.find("files")->as_int() >= 1);
}

// The wheel with Ctrl (Cmd) sizes the pictures: the tile shows the whole texture before and after, larger, and the list does not scroll.
JAGE_TEST(project_window, the_wheel_with_ctrl_zooms_the_pictures) {
    if (!jage::test::require_native_backend("pictures of the Project window")) return;
    Editor e("pw-zoom");
    if (!e.ok) { JAGE_CHECK(false); return; }
    // four quarters of one colour each
    constexpr std::uint32_t kSide = 256;
    const auto colour = [](float u, float v) -> std::array<int, 3> { return u < 0.5f ? (v < 0.5f ? std::array{255, 0, 0} : std::array{0, 0, 255}) : (v < 0.5f ? std::array{0, 255, 0} : std::array{255, 255, 0}); };
    jage::assets::Image quarters;
    quarters.width = quarters.height = kSide;
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            for (const int c : colour((static_cast<float>(x) + 0.5f) / kSide, (static_cast<float>(y) + 0.5f) / kSide)) quarters.pixels.push_back(static_cast<std::uint8_t>(c));
            quarters.pixels.push_back(255);
        }
    JAGE_CHECK(p::create_directories(p::join(e.dir.path(), "assets")) && p::write_file(p::join(e.dir.path(), "assets/quarters.png"), jage::assets::encode_png(quarters)));
    JAGE_CHECK(e.s.run("asset.scan").ok && e.s.run("asset.view", obj({{"thumbnails", j::Value(true)}, {"thumb", j::Value(96.0)}})).ok);
    e.frames(3);
    // the picture's square in the window against the texture drawn at that size; a pixel beside an edge is a blend and is left out
    const auto off = [&](float side) {
        const ui::Element* cell = e.row("data-asset", "quarters.png");
        jage::assets::Image img;
        if (cell == nullptr || !e.paint(&img)) return 1.0;
        const ui::Rect box = cell->child(0)->child(1)->box().world;
        const float left = box.x + (box.width - side) / 2, top = box.y + (box.height - side) / 2;
        std::size_t seen = 0, wrong = 0;
        for (int y = 2; y < static_cast<int>(side) - 2; ++y)
            for (int x = 2; x < static_cast<int>(side) - 2; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) / side, v = (static_cast<float>(y) + 0.5f) / side;
                if (std::fabs(u - 0.5f) * side < 3 || std::fabs(v - 0.5f) * side < 3) continue;
                const std::size_t at = (static_cast<std::size_t>(top + static_cast<float>(y)) * img.width + static_cast<std::size_t>(left + static_cast<float>(x))) * 4;
                const std::array<int, 3> want = colour(u, v);
                ++seen;
                for (std::size_t c = 0; c < 3; ++c) if (std::abs(static_cast<int>(img.pixels[at + c]) - want[c]) > 24) { ++wrong; break; }
            }
        return seen == 0 ? 1.0 : static_cast<double>(wrong) / static_cast<double>(seen);
    };
    const auto shows = [&](float side) {
        const jage::test::HangDeadline wait(60);
        double wrong = off(side);
        while (wrong > 0.01 && wait.open()) { p::sleep_ns(5'000'000); wrong = off(side); }
        std::printf("    %.1f px: %.4f of the picture's pixels differ\n", static_cast<double>(side), wrong);
        return wrong <= 0.01;
    };
    JAGE_CHECK(shows(96));
    const auto wheel = [&](float notches, bool ctrl) {
        ui::Element* cell = e.row("data-asset", "quarters.png");
        JAGE_CHECK(cell != nullptr);
        if (cell == nullptr) return;
        ui::PointerEvent ev = Editor::at(*cell);
        ev.button = ui::PointerButton::None;
        ev.wheel_y = notches * ui::kWheelUnitsPerNotch;
        ev.ctrl = ctrl;
        e.doc().pointer_wheel(ev);
        e.frames(2);
    };
    const auto thumb = [&] { return e.s.run("asset.view").value.find("thumb")->as_double(); };
    wheel(1, false);
    JAGE_CHECK(thumb() == 96.0);
    wheel(1, true);
    JAGE_CHECK(thumb() == 120.0 && e.find("assets-thumb-size")->value() == 120.0 && shows(120));
    wheel(-1, true);
    JAGE_CHECK(std::fabs(thumb() - 96.0) < 0.01);
    wheel(20, true);
    JAGE_CHECK(thumb() == 192.0);
    wheel(-20, true);
    JAGE_CHECK(thumb() == 48.0);
    // the size is in the preferences once the wheel rests, not at the close alone
    std::string kept;
    e.frames(40);
    JAGE_CHECK(p::read_text(e.s.preferences_file(), kept));
    j::Value preferences;
    j::ParseError why;
    JAGE_CHECK(j::parse(kept, preferences, why) && preferences.find("project_window") != nullptr && preferences.find("project_window")->find("thumb")->as_double() == 48.0);
}

// A folder dragged onto another takes its assets along: the ids, the material a renderer binds and the markup's stylesheet hold, one undo brings all back.
JAGE_TEST(project_window, a_dragged_folder_moves_with_every_reference) {
    Editor e("pw-move", {"looks/red.material.json", "looks/blue.material.json", "kept/note.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.write("ui/hud.xml", "<UI><Style src=\"../looks/hud.uss\"/><Label text=\"hud\"/></UI>");
    e.write("looks/hud.uss", ".a { color: red; }");
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(2);
    const std::string red = e.id("looks/red.material.json");
    const ed::CommandResult made = e.s.run("entity.create", obj({{"name", j::Value("Box")}}));
    JAGE_CHECK(made.ok && e.s.run("component.add", obj({{"id", *made.value.find("created")}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"material", j::Value(red)}})}})).ok);
    e.frames(2);
    const std::string markup = p::join(e.dir.path(), "assets/ui/hud.xml");
    std::string before, after;
    JAGE_CHECK(p::read_text(markup, before));
    e.drag(e.row("data-folder", "looks"), e.row("data-folder", "kept"), "drag-folder");
    JAGE_CHECK(e.on_disk("kept/looks/red.material.json") && !e.on_disk("looks") && e.id("kept/looks/red.material.json") == red);
    JAGE_CHECK(p::read_text(markup, after) && after.find("../kept/looks/hud.uss") != std::string::npos);
    const std::vector<ed::AssetUser> users = ed::asset_users(e.s, {"kept/looks/red.material.json"}).users;
    JAGE_CHECK(users.size() == 1 && users.front().user == "scenes/main");
    JAGE_CHECK(e.settled("edit.undo").ok);
    e.frames(2);
    JAGE_CHECK(e.on_disk("looks/red.material.json") && !e.on_disk("kept/looks") && e.id("looks/red.material.json") == red && p::read_text(markup, after) && after == before);
    JAGE_CHECK(e.settled("edit.redo").ok && e.id("kept/looks/red.material.json") == red);
    // onto itself and into its own content nothing moves, and Escape ends a drag
    JAGE_CHECK(e.s.run("asset.view", obj({{"unfold", j::Value("kept")}})).ok);
    e.frames(2);
    e.drag(e.row("data-folder", "kept"), e.row("data-folder", "kept/looks"));
    JAGE_CHECK(e.on_disk("kept/looks") && e.doc().drag().data() == nullptr);
}

// The end of a step beside the frame: the manifest is on disk before the window's part runs, and the Project window binds its rows in
// view again in place, so the frame that ends it builds no panel.
JAGE_TEST(project_window, a_move_beside_the_frame_ends_without_a_build_of_the_window) {
    const jage::jobs::ScopedStart pool;
    Editor e("pw-follow", {"looks/red.material.json", "kept/note.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.s.watch_in_background = true;
    std::atomic<bool> go{false};
    bool saved_first = false;
    const std::string manifest = p::join(e.dir.path(), "assets.manifest.json");
    ed::set_file_fault([&](std::string_view at) {
        if (at == "beside 0") { const jage::test::HangDeadline wait(60); while (!go.load() && wait.open()) std::this_thread::yield(); }
        if (at == "state 0") { std::string text; saved_first = p::read_text(manifest, text) && text.find("kept/looks/red.material.json") != std::string::npos; }
        return ed::FileFault::None;
    });
    e.drag(e.row("data-folder", "looks"), e.row("data-folder", "kept"));
    e.frames(2);
    ui::Element* tree = e.find("assets-tree");
    JAGE_CHECK(tree != nullptr && !e.s.files_running().empty());
    if (tree != nullptr) tree->set_attribute("data-probe", "kept");
    go = true;
    const jage::test::HangDeadline wait(60);
    while (wait.open() && !e.s.files_running().empty()) e.frames(1);
    ed::set_file_fault({});
    e.frames(2);
    print("tree", e.rows("data-folder"));
    JAGE_CHECK(saved_first);
    JAGE_CHECK(e.on_disk("kept/looks/red.material.json") && e.row("data-folder", "looks") == nullptr);
    JAGE_CHECK(e.find("assets-tree") == tree && tree != nullptr && tree->attribute("data-probe") == "kept");
}

// While a walk's share left sources unread, the window, an asset field and the progress line say so, and nobody calls an asset missing.
JAGE_TEST(project_window, sources_not_read_yet_are_named_instead_of_a_missing_asset) {
    Editor e("pw-unread", {"art/a.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    namespace a = jage::assets;
    a::Database& db = *e.s.assets();
    for (const char* name : {"art/b.json", "art/c.json", "art/d.json"}) e.write(name, "{}");
    (void)db.poll(db.walker(a::ScanMode::Stamps, {.stop = nullptr, .sources = 1})(), false);
    JAGE_CHECK(db.sources_left() == 2);
    e.s.touch("assets");
    e.frames(1);
    const auto field = [&] { return ed::asset_field_name(&db, j::Value("00000000000000aa"), jage::core::fnv1a64("material")); };
    const auto works = [] { std::string all; for (const jage::core::WorkState& w : jage::core::running_work()) all += w.title + ": " + w.step + "|"; return all; };
    const auto count = [&] { const ui::Element* at = e.find("assets-count"); return at != nullptr ? std::string(at->text()) : std::string(); };
    std::printf("    %s; %s; %s\n", count().c_str(), field().reason.c_str(), works().c_str());
    JAGE_CHECK(count().ends_with(", 2 sources not read yet") && works().find("Import assets: ") != std::string::npos && works().find("2 sources not read yet") != std::string::npos);
    JAGE_CHECK(field().state == ed::AssetFieldName::State::Unread && field().text == "Not read yet (Material) 00000000000000aa" && field().reason.starts_with("2 sources of the project not read yet"));
    (void)db.poll();
    e.s.touch("assets");
    e.frames(1);
    JAGE_CHECK(db.sources_left() == 0 && count().find("not read yet") == std::string::npos && works().find("not read yet") == std::string::npos);
    JAGE_CHECK(field().state == ed::AssetFieldName::State::Missing && field().reason == "no asset of the project has the id 00000000000000aa");
}

// Bug: the watcher's passes overtook the walk of a rescan, which was then made again on the window's thread.
JAGE_TEST(project_window, a_rescan_beside_a_watcher_that_asks_every_frame_lists_every_new_source) {
    const jage::jobs::ScopedStart pool;
    Editor e("pw-rescan-beside", {"art/a.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.s.frame_loop = e.s.watch_in_background = e.s.open_world_in_background = true;
    for (int i = 0; i < 40; ++i) e.write("new/b" + std::to_string(i) + ".json", std::to_string(i));
    bool ended = false;
    ed::Session::AssetScan result;
    e.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { ended = true; result = r; });
    const jage::test::HangDeadline wait(60);
    while (wait.open() && !ended) { e.s.request_asset_poll(); e.frames(1); }
    std::printf("    %zu sources before, %zu after%s\n", result.before, result.after, result.error.c_str());
    JAGE_CHECK(ended && result.error.empty() && result.after == result.before + 40);
    for (int i = 0; i < 40; ++i) JAGE_CHECK(!e.id("new/b" + std::to_string(i) + ".json").empty());
    e.s.frame_loop = e.s.watch_in_background = e.s.open_world_in_background = false;
}

// A model whose import rebased its roots moves the placed copies in the open scene along, one undo step, and leaves the others as they are.
JAGE_TEST(project_window, a_rebased_model_moves_its_copies_in_the_open_scene_along) {
    namespace a = jage::assets;
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp;
        imp.name = "test_rebased_model";
        imp.extensions = {".jage_rebased"};
        imp.kind = a::Kind::Model;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            (void)p::write_file(p::join(in.intermediate_dir, "m"), in.bytes);
            out.kind = a::Kind::Model;
            out.files = {"m"};
            out.subassets = {"mesh:Hull"};
            j::ParseError error;
            (void)j::parse(R"({"rebased":{"roots":[{"node":"Hull","basis":[1,-0.7071067811865475,0,0,0.7071067811865476],"transform":{"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}}]}})", out.metadata, error);
        };
        a::register_importer(std::move(imp));
    });
    Editor e("pw-rebased", {"art/hull.jage_rebased", "art/other.jage_rebased"});
    if (!e.ok || e.s.active() == nullptr) { JAGE_CHECK(false); return; }
    jage::scene::Document& doc = *e.s.active()->doc;
    const auto place = [&](const char* name, const std::string& mesh) {
        j::Value v;
        j::ParseError error;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(j::parse(std::string(R"({"id":"","name":")") + name + R"(","components":{"Transform":{}},"children":[{"id":"","name":"Hull","components":{"Transform":{"rotation":[-0.7071067811865475,0,0,0.7071067811865476]},"MeshRenderer":{"mesh":")" + mesh + R"("}},"children":[]}]})", v, error));
        JAGE_CHECK(doc.entity_from_json(v, {}, "test", issues));
    };
    const a::AssetId hull = a::AssetId::parse(e.id("art/hull.jage_rebased"));
    place("placed", a::AssetId::sub(hull, "mesh:Hull").str());
    place("strange", "00000000000000aa");
    const auto turned = [&](const char* name) {
        const jage::scene::Entity* at = doc.find_name(name);
        const jage::scene::Entity* mesh = at != nullptr && !at->children.empty() ? doc.find(at->children.front()) : nullptr;
        return mesh != nullptr && std::abs(mesh->components.at("Transform").find("rotation")->as_array()[0].as_double()) > 0.5;
    };
    JAGE_CHECK(turned("placed") && turned("strange"));
    e.write("art/hull.jage_rebased", "another content");
    e.write("art/other.jage_rebased", "another content too");
    JAGE_CHECK(e.s.run("asset.scan").ok);
    JAGE_CHECK(!turned("placed") && turned("strange"));
    JAGE_CHECK(e.s.run("edit.undo").ok && turned("placed"));
    // an edit that goes in part by part has its rest made first, so the copies' step is the newer one and takes nothing of it along
    ed::Session& s = e.s;
    const std::size_t steps = s.undo_mark();
    const jage::scene::LocalId strange = doc.find_name("strange")->id;
    const auto part = [&](const char* name) { return s.apply_open(*s.active(), jage::scene::cmd_rename(strange, name)).ok; };
    std::string error;
    JAGE_CHECK(s.begin_open_edit(s.active()->name, s.side(), [&] { JAGE_CHECK(part("strange whole")); }, error) && part("strange half"));
    e.write("art/hull.jage_rebased", "a third content");
    const jage::test::HangDeadline wait(60);
    while (wait.open() && turned("placed")) { s.poll_assets(); e.frames(1); }
    JAGE_CHECK(!turned("placed") && doc.find(strange)->name == "strange whole" && s.undo_mark() == steps + 2);
    JAGE_CHECK(s.run("edit.undo").ok && turned("placed") && doc.find(strange)->name == "strange whole");
    JAGE_CHECK(s.run("edit.undo").ok && doc.find(strange)->name == "strange" && s.undo_mark() == steps);
}

JAGE_TEST(project_window, a_meshless_model_reports_the_applied_level_setting) {
    const jage::jobs::ScopedStart pool;
    Editor e("pw-meshless");
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.write("nodes.gltf", R"({"asset":{"version":"2.0"},"nodes":[{"name":"Pivot"}]})");
    JAGE_CHECK(e.s.run("asset.scan").ok);
    JAGE_CHECK(e.settled("asset.settings.set", obj({{"path", j::Value("nodes.gltf")}, {"field", j::Value("generate_lods")}, {"value", j::Value(false)}})).ok);
    const auto nodes = e.settled("asset.report", obj({{"path", j::Value("nodes.gltf")}}));
    const auto* applied = nodes.value.find("applied");
    JAGE_CHECK(nodes.ok && applied && applied->find("generate_lods") && !applied->find("generate_lods")->as_bool() &&
               nodes.value.find("generate_lods") && !nodes.value.find("generate_lods")->as_bool());
}

JAGE_TEST(project_window, a_take_shows_its_sample_rate_beside_the_override) {
    namespace a = jage::assets;
    const jage::jobs::ScopedStart pool;
    Editor e("take-rate");
    if (!e.ok) { JAGE_CHECK(false); return; }
    a::Model m;
    m.nodes.resize(1);
    m.nodes.front().name = "Root";
    m.roots = {0};
    auto& clip = m.clips.emplace_back();
    clip.name = "Turn";
    clip.duration = 1;
    auto& ch = clip.channels.emplace_back();
    ch.node = 0;
    for (int i = 0; i <= 60; ++i) {
        const float time = static_cast<float>(i) / 60;
        ch.times.push_back(time);
        ch.values.insert(ch.values.end(), {0, 0, time});
    }
    JAGE_CHECK(p::write_file(e.dir.child("assets/turn.glb"), a::save_glb(m)));
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(2);
    e.press(e.row("data-asset", "turn.glb"));
    const auto* rate = e.find("model-take-sample_rate-Turn");
    const auto* label = e.find("model-take-rate-origin-Turn");
    JAGE_CHECK(e.find("model-import-sample_rate") && rate && rate->text().empty());
    JAGE_CHECK(label && label->text() == "60, from the source");
}

JAGE_TEST(project_window, keep_in_memory_edits_the_audio_import_setting_and_undo_restores_it) {
    const jage::jobs::ScopedStart pool;
    Editor e("pw-clip");
    if (!e.ok) { JAGE_CHECK(false); return; }
    jage::assets::AudioClip pcm;
    pcm.channels = 1;
    pcm.sample_rate = 48000;
    pcm.samples.resize(4800);
    JAGE_CHECK(p::write_file(e.dir.child("assets/loop.wav"), jage::assets::encode_wav(pcm)));
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(2);
    e.press(e.row("data-asset", "loop.wav"));
    const auto kept = [&] {
        const auto result = e.settled("asset.settings", obj({{"path", j::Value("loop.wav")}}));
        const auto* settings = result.ok ? result.value.find("settings") : nullptr;
        const auto* keep = settings != nullptr ? settings->find("keep_in_memory") : nullptr;
        return keep != nullptr && keep->type() == j::Type::Bool && keep->as_bool();
    };
    auto* toggle = e.find("audio-keep-in-memory");
    JAGE_CHECK(toggle != nullptr && !toggle->checked() && !kept());
    if (toggle == nullptr) return;
    toggle->set_checked(true);
    toggle->on_change(*toggle);
    e.frames(2);
    JAGE_CHECK(kept());
    JAGE_CHECK(e.settled("edit.undo").ok && !kept());
    JAGE_CHECK(!e.settled("asset.settings.set", obj({{"path", j::Value("loop.wav")}, {"field", j::Value("keep_in_memory")}, {"value", j::Value("yes")}})).ok);
}

// The report of a model wound inside out carries a button that turns it; one undo brings the file's own faces back.
JAGE_TEST(project_window, a_model_wound_inside_out_is_turned_from_its_import_report) {
    namespace a = jage::assets;
    const auto quad = [](bool turned) {
        a::Model m;
        a::MeshPrimitive q;
        q.positions = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
        q.normals.assign(4, a::Vec3{0, 0, 1});
        q.indices = turned ? std::vector<std::uint32_t>{0, 2, 1, 0, 3, 2} : std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3};
        m.meshes = {{"Sheet", {q}}};
        m.nodes.resize(1);
        m.nodes[0].name = "Sheet";
        m.nodes[0].mesh = 0;
        m.roots = {0};
        return a::save_glb(m);
    };
    const jage::jobs::ScopedStart pool;
    Editor e("pw-turned-model");
    if (!e.ok) { JAGE_CHECK(false); return; }
    for (const bool turned : {true, false}) JAGE_CHECK(p::write_file(e.dir.child(turned ? "assets/turned.glb" : "assets/right.glb"), quad(turned)));
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(2);
    const auto show = [&](const char* path) { e.press(e.row("data-asset", path)); return e.find("model-turn-faces"); };
    const auto faces = [&] {
        const ed::CommandResult r = e.settled("asset.settings", obj({{"path", j::Value("turned.glb")}}));
        const j::Value* const model = r.ok ? r.value.find("model") : nullptr;
        return model != nullptr ? model->find("faces")->as_string() : std::string();
    };
    JAGE_CHECK(show("right.glb") == nullptr && e.find("model-import-faces") != nullptr);
    ui::Element* levels = e.find("model-import-generate_lods");
    JAGE_CHECK(levels != nullptr && levels->checked());
    if (levels == nullptr) return;
    levels->set_checked(false);
    levels->on_change(*levels);
    e.frames(2);
    const auto report = e.settled("asset.report", obj({{"path", j::Value("right.glb")}}));
    JAGE_CHECK(report.ok && report.value.find("generate_lods") != nullptr && !report.value.find("generate_lods")->as_bool());
    ui::Element* button = show("turned.glb");
    JAGE_CHECK(button != nullptr && faces() == "file");
    if (button == nullptr) return;
    e.still("turned-model");
    // as in a window: the import runs beside the frames, and the report follows it
    e.s.frame_loop = e.s.watch_in_background = e.s.open_world_in_background = true;
    const auto wait_for = [&](bool offered) {
        const jage::test::HangDeadline wait(60);
        while (wait.open() && (e.find("model-turn-faces") != nullptr) != offered) e.frames(1);
        return (e.find("model-turn-faces") != nullptr) == offered;
    };
    button->on_click(*button);
    JAGE_CHECK(faces() == "match_normals" && wait_for(false));
    JAGE_CHECK(e.settled("edit.undo").ok && faces() == "file" && wait_for(true));
    e.s.frame_loop = e.s.watch_in_background = e.s.open_world_in_background = false;
    // Bug: an import that ended after the report was drawn moved the rows of the list alone, and the report stayed as it was.
    JAGE_CHECK(show("right.glb") == nullptr);
    e.frames(4);
    JAGE_CHECK(p::write_file(e.dir.child("assets/right.glb"), quad(true)) && e.s.run("asset.scan").ok);
    const auto reversed = [&] { const auto r = e.s.assets()->find_path("right.glb"); return r != nullptr && r->imported && r->metadata.find("reversed_meshes") != nullptr; };
    for (const jage::test::HangDeadline wait(60); wait.open() && !reversed();) e.frames(1);
    e.frames(8);
    JAGE_CHECK(reversed() && e.s.asset_selection == "right.glb" && e.find("model-turn-faces") != nullptr);
    // and after one that failed the details say why and offer the import again
    JAGE_CHECK(e.find("assets-error") == nullptr && p::write_text(e.dir.child("assets/right.glb"), "no model") && e.s.run("asset.scan").ok);
    const auto failed = [&] { const auto r = e.s.assets()->find_path("right.glb"); return r != nullptr && !r->error.empty(); };
    for (const jage::test::HangDeadline wait(60); wait.open() && !failed();) e.frames(1);
    e.frames(8);
    JAGE_CHECK(failed() && e.find("assets-error") != nullptr && e.find("assets-retry") != nullptr);
}

// Files another program drags over the window are copied into the folder under the pointer; a taken name asks first, the old file goes to the trash.
JAGE_TEST(project_window, files_dropped_from_the_file_manager_are_imported_into_the_folder) {
    Editor e("pw-files", {"art/a.json"});
    const jage::test::TempDir outside("pw-files-outside");
    if (!e.ok) { JAGE_CHECK(false); return; }
    p::set_trash_folder(outside.child("trash"));
    const std::string file = outside.child("note.json");
    JAGE_CHECK(p::write_text(file, "{\"from\": \"outside\"}"));
    const auto drop = [&] {
        p::set_dragged_files({file});
        ui::Element* folder = e.row("data-folder", "art");
        JAGE_CHECK(folder != nullptr);
        if (folder == nullptr) return;
        p::Event ev;
        ev.window = e.app.main_window().window;
        ev.x = Editor::at(*folder).x;
        ev.y = Editor::at(*folder).y;
        for (const p::EventType t : {p::EventType::FileDragMove, p::EventType::FileDrop}) { ev.type = t; e.app.handle_event(ev); e.frames(2); }
    };
    drop();
    const std::string id = e.id("art/note.json");
    JAGE_CHECK(!id.empty() && e.on_disk("art/note.json"));
    // the same name with other content: Yes replaces it, and undo brings the first back
    JAGE_CHECK(p::write_text(file, "{\"from\": \"later\"}"));
    p::clear_dialog_answers();
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Yes});
    drop();
    std::string text;
    JAGE_CHECK(p::dialog_answers_pending() == 0 && p::read_text(p::join(e.dir.path(), "assets/art/note.json"), text) && text.find("later") != std::string::npos);
    JAGE_CHECK(e.settled("edit.undo").ok && p::read_text(p::join(e.dir.path(), "assets/art/note.json"), text) && text.find("outside") != std::string::npos);
    JAGE_CHECK(e.settled("edit.undo").ok && !e.on_disk("art/note.json"));
    p::set_trash_folder({});
}

// Delete goes to the trash, refuses what is in use, and one undo brings the file back under its id; duplicate and new folder undo too.
JAGE_TEST(project_window, delete_duplicate_and_new_folder_are_undone_in_one_step) {
    Editor e("pw-delete", {"a.material.json", "b.material.json"});
    const jage::test::TempDir outside("pw-trash");
    if (!e.ok) { JAGE_CHECK(false); return; }
    p::set_trash_folder(outside.path());
    const std::string a = e.id("a.material.json");
    const ed::CommandResult made = e.s.run("entity.create", obj({{"name", j::Value("Box")}}));
    JAGE_CHECK(made.ok && e.s.run("component.add", obj({{"id", *made.value.find("created")}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"material", j::Value(a)}})}})).ok);
    const ed::CommandResult refused = e.s.run("asset.delete", obj({{"paths", j::Value(j::Array{j::Value("a.material.json")})}}));
    JAGE_CHECK(!refused.ok && refused.value.find("users") != nullptr && e.on_disk("a.material.json"));
    JAGE_CHECK(e.s.run("asset.delete", obj({{"paths", j::Value(j::Array{j::Value("a.material.json"), j::Value("b.material.json")})}, {"force", j::Value(true)}})).ok);
    JAGE_CHECK(!e.on_disk("a.material.json") && !e.on_disk("b.material.json"));
    JAGE_CHECK(e.settled("edit.undo").ok && e.on_disk("b.material.json") && e.id("a.material.json") == a);
    JAGE_CHECK(e.s.run("asset.duplicate", obj({{"paths", j::Value(j::Array{j::Value("a.material.json")})}})).ok && e.on_disk("a 2.material.json") && e.id("a 2.material.json") != a);
    JAGE_CHECK(e.settled("edit.undo").ok && !e.on_disk("a 2.material.json"));
    JAGE_CHECK(e.s.run("asset.folder.new").ok && e.on_disk("New Folder") && e.settled("edit.undo").ok && !e.on_disk("New Folder"));
    p::set_trash_folder({});
}

// A drag that leaves the window hands the selection's files to the system, which copies: the project keeps its own.
JAGE_TEST(project_window, a_drag_out_of_the_window_gives_the_system_the_files_and_the_project_keeps_them) {
    Editor e("pw-out", {"looks/red.material.json", "looks/deep/blue.material.json", "kept/note.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    jage::assets::Image img;
    img.width = img.height = 2;
    img.pixels.assign(16, 200);
    JAGE_CHECK(p::write_file(p::join(e.dir.path(), "assets/wood.png"), jage::assets::encode_png(img)) && e.s.run("asset.scan").ok);
    e.frames(2);
    struct Taken { int calls = 0; std::vector<std::string> files; } taken;
    p::set_file_drag_out([&taken](p::WindowId, const std::vector<std::string>& files, std::string&) { ++taken.calls; taken.files = files; return true; });
    const std::string wood = e.id("wood.png");
    e.press(e.row("data-asset", "wood.png"));
    e.press(e.row("data-asset", "looks/"), false, true);
    ui::Element* from = e.row("data-asset", "wood.png");
    JAGE_CHECK(from != nullptr);
    if (from == nullptr) { p::set_file_drag_out({}); return; }
    p::Event ev;
    ev.window = e.app.main_window().window;
    ev.button = p::MouseButton::Left;
    ev.x = Editor::at(*from).x;
    ev.y = Editor::at(*from).y;
    const auto send = [&](p::EventType type, float x, float y) { ev.type = type; ev.x = x; ev.y = y; e.app.handle_event(ev); e.frames(1); };
    send(p::EventType::MouseMove, ev.x, ev.y);
    send(p::EventType::MouseDown, ev.x, ev.y);
    send(p::EventType::MouseMove, ev.x - 40, ev.y);
    const ui::DragData* data = e.doc().drag().data();
    const std::string assets = p::resolved_path(p::join(e.dir.path(), "assets"));
    JAGE_CHECK(data != nullptr && data->files.size() == 2 && taken.calls == 0);
    // near the edge the drag is still the window's own, past it the system has the files and the ghost is gone
    send(p::EventType::MouseMove, -ui::Drag::kOutside + 2, ev.y);
    JAGE_CHECK(e.doc().drag().data() != nullptr && taken.calls == 0);
    send(p::EventType::MouseMove, -ui::Drag::kOutside - 2, ev.y);
    JAGE_CHECK(e.doc().drag().data() == nullptr && taken.calls == 1 && taken.files.size() == 2);
    if (taken.files.size() == 2) JAGE_CHECK(p::resolved_path(taken.files[0]) == assets + "/wood.png" && p::resolved_path(taken.files[1]) == assets + "/looks" && p::is_directory(taken.files[1]));
    send(p::EventType::MouseUp, -200, ev.y);
    JAGE_CHECK(taken.calls == 1 && e.on_disk("wood.png") && e.on_disk("looks/deep/blue.material.json") && e.id("wood.png") == wood && e.s.project_steps(false) == 0 && e.s.active()->undo->undo_count() == 0);
    p::set_file_drag_out({});
}

// F2 turns the name into a field, the menu makes a folder and deletes after asking; a renamed material keeps its id.
JAGE_TEST(project_window, assets_are_renamed_in_place_and_deleted_from_the_menu) {
    Editor e("pw-rename", {"old.material.json", "other.json"});
    const jage::test::TempDir trash("pw-rename-trash");
    if (!e.ok) { JAGE_CHECK(false); return; }
    p::set_trash_folder(trash.path());
    const std::string id = e.id("old.material.json");
    e.press(e.row("data-asset", "old.material.json"));
    e.key(p::Key::F2);
    JAGE_CHECK(e.doc().focused() != nullptr && e.doc().focused()->name() == "assets-rename");
    e.type("new");  // the name is selected up to its extension
    e.still("rename");
    e.key(p::Key::Enter);
    JAGE_CHECK(e.on_disk("new.material.json") && !e.on_disk("old.material.json") && e.id("new.material.json") == id);
    JAGE_CHECK(e.settled("edit.undo").ok && e.on_disk("old.material.json") && e.id("old.material.json") == id);
    e.frames(2);
    p::clear_dialog_answers();
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Cancel});
    e.choose(e.row("data-asset", "other.json"), "delete");
    JAGE_CHECK(e.on_disk("other.json") && p::dialog_answers_pending() == 0 && p::last_dialog().text.find("assets/other.json") != std::string::npos);
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Ok});
    e.choose(e.row("data-asset", "other.json"), "delete");
    JAGE_CHECK(!e.on_disk("other.json") && e.settled("edit.undo").ok && e.on_disk("other.json"));
    p::set_trash_folder({});
}

// Two files with one id: both rows say so, a notice names them, and its button leads to the choice; a new id takes the notice away.
JAGE_TEST(project_window, two_files_with_one_id_are_marked_and_settled_from_the_notice) {
    Editor e("pw-same-id", {"a.json", "b.json", "c.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    const std::string shared = e.id("a.json"), second = e.id("b.json"), file = p::join(e.dir.path(), "assets.manifest.json");
    e.write("c.json", "{\"uses\": \"" + shared + "\"}");
    JAGE_CHECK(e.s.run("asset.scan").ok && e.find("assets-same-id") == nullptr);
    std::string manifest;
    JAGE_CHECK(p::read_text(file, manifest) && manifest.find(second) != std::string::npos);
    if (manifest.find(second) == std::string::npos) return;
    p::FileInfo saved;
    JAGE_CHECK(p::stat(file, saved) && p::write_text(file, manifest.replace(manifest.find(second), 16, shared)) && p::set_modified_time(file, saved.modified_ns + 2'000'000'000));
    (void)e.s.run("asset.scan");
    const jage::test::HangDeadline wait(60);
    while (e.find("assets-same-id") == nullptr && wait.open()) e.frames(1);
    const auto says = [&](const char* row, const char* other) {
        bool found = false;
        if (ui::Element* r = e.row("data-asset", row); r != nullptr) r->visit([&](ui::Element& x) { found = found || x.text() == std::string("same id as ") + other; });
        return found;
    };
    JAGE_CHECK(says("a.json", "b.json") && says("b.json", "a.json") && !says("c.json", "a.json"));
    ui::Element* notice = e.find("assets-same-id-text");
    JAGE_CHECK(notice != nullptr && notice->text().find("a.json") != std::string::npos && notice->text().find("b.json") != std::string::npos && notice->text().find("not kept") != std::string::npos);
    e.still("same-id");
    e.press(e.find("assets-same-id-settle"));
    while (e.find("assets-new-id-give") == nullptr && wait.open()) e.frames(1);
    ui::Element *first = e.find("assets-new-id-file-a.json"), *picked = e.find("assets-new-id-file-b.json"), *document = e.find("assets-new-id-with-assets/c.json");
    JAGE_CHECK(first != nullptr && !first->checked() && picked != nullptr && picked->checked() && document != nullptr && !document->checked());
    e.still("same-id-choice");
    e.press(document);
    e.press(e.find("assets-new-id-give"));
    while (e.find("assets-same-id") != nullptr && wait.open()) e.frames(1);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(e.dir.path(), "assets/c.json"), text) && e.id("a.json") == shared && e.id("b.json") != shared && text == "{\"uses\": \"" + e.id("b.json") + "\"}");
    JAGE_CHECK(e.find("assets-same-id") == nullptr && e.find("assets-new-id") == nullptr && !says("a.json", "b.json"));
}

// Find References sees ids, paths with their escapes, a markup's links, an atlas's folders and code, and the menu has it.
JAGE_TEST(project_window, references_are_found_by_id_by_path_and_in_code) {
#if defined(_WIN32)
    const char* const quoted = "looks/\xc3\xa4 'b'.json";  // no quotation mark in a name there
#else
    const char* const quoted = "looks/a \\\"b\\\".json";
#endif
    Editor e("pw-users", {"looks/base.json", quoted, "looks/spare.json"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.write("looks/hud & co.uss", ".a { color: red; }");
    e.write("ui/hud.xml", "<UI><Style src=\"../looks/hud &amp; co.uss\"/></UI>");
    e.write("skin.material.json", R"({"note": "a \"quoted\" word", "textures": {"_BaseMap": "looks/base.json"}})");
    e.write("all.spriteatlas.json", R"({"include": ["looks"]})");
    JAGE_CHECK(p::create_directories(p::join(e.dir.path(), "source")) && p::write_text(p::join(e.dir.path(), "source/Game.cs"), "class Game { string Path => \"assets/looks/base.json#part\"; }"));
    JAGE_CHECK(e.s.run("asset.scan").ok);
    const std::string base = e.id("looks/base.json");
    const ed::CommandResult made = e.s.run("entity.create", obj({{"name", j::Value("Box")}}));
    JAGE_CHECK(made.ok && e.s.run("component.add", obj({{"id", *made.value.find("created")}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"material", j::Value(base)}})}})).ok);
    Names users;
    const ed::AssetUsers found = ed::asset_users(e.s, {"looks/base.json"});
    for (const ed::AssetUser& u : found.users) users.push_back(u.user);
    print("users", users);
    JAGE_CHECK((users == Names{"assets/all.spriteatlas.json", "assets/skin.material.json", "scenes/main", "source/Game.cs"}));
    const std::vector<ed::AssetUser> sheet = ed::asset_users(e.s, {"looks/hud & co.uss"}).users;
    JAGE_CHECK(std::ranges::count(sheet, std::string("assets/ui/hud.xml"), &ed::AssetUser::user) == 1);
    e.frames(2);
    ui::Element* row = e.row("data-asset", "skin.material.json");
    JAGE_CHECK(row != nullptr);
    if (row == nullptr) return;
    ui::PointerEvent right = Editor::at(*row);
    right.button = ui::PointerButton::Right;
    e.doc().pointer_down(right);
    e.doc().pointer_up(right);
    e.frames(2);
    for (const char* item : {"references", "copy-path", "rename", "duplicate", "paste", "delete"}) JAGE_CHECK(e.find(std::string("menu-item-") + item) != nullptr);
    // a screen's file has both ways to open it, and any other file has neither
    JAGE_CHECK(e.find("menu-item-open-code") == nullptr && e.find("menu-item-show-game") == nullptr);
    JAGE_CHECK(e.s.run("ui.new", obj({{"name", j::Value("Menu")}})).ok && e.s.run("asset.scan").ok);
    e.s.asset_selection = "ui/Menu.xml";
    ++e.s.asset_reveals;
    e.frames(2);
    for (const auto& [file, shows] : {std::pair<const char*, bool>{"ui/Menu.xml", true}, {"ui/hud.xml", false}}) {
        ui::Element* of = e.row("data-asset", file);
        JAGE_CHECK(of != nullptr);
        if (of == nullptr) return;
        ui::PointerEvent menu = Editor::at(*of);
        menu.button = ui::PointerButton::Right;
        e.doc().pointer_down(menu);
        e.doc().pointer_up(menu);
        e.frames(2);
        const ui::Element* code = e.find("menu-item-open-code");
        const ui::Element* game = e.find("menu-item-show-game");
        JAGE_CHECK(code != nullptr && code->enabled() && game != nullptr && game->enabled() == shows);
        JAGE_CHECK(shows || (game != nullptr && game->attribute("tooltip").find("no UiDocument in this scene uses assets/ui/hud.xml") != std::string::npos));
        e.doc().menu().close();
        e.frames(1);
    }
}

// A model dropped into the Scene view stands on the ground under the pointer; a material dropped on it, on its row and on the Inspector's field is bound; each is one step.
JAGE_TEST(project_window, assets_drop_into_the_scene_the_hierarchy_and_the_inspector) {
    if (!jage::test::require_native_backend("drops into the Scene view")) return;
    Editor e("pw-drop");
    if (!e.ok) { JAGE_CHECK(false); return; }
    e.write("cube.gltf", kCube);
    for (const char* n : {"red", "green", "blue"}) e.write(std::string(n) + ".material.json", std::string(R"({"format":"jage-material","version":2,"name":")") + n + R"(","shader":"Lit","schema":"UrpLitMaterial","properties":{}})");
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.frames(3);
    const std::size_t before = e.s.active()->doc->entity_count();
    ui::Element* view = e.find("viewport-canvas");
    JAGE_CHECK(view != nullptr);
    if (view == nullptr) return;
    // a point below the horizon
    const auto into_view = [&](ui::Element* from, const char* picture) {
        JAGE_CHECK(from != nullptr);
        if (from == nullptr) return;
        const ui::Rect r = e.find("viewport-canvas")->box().world;
        const ui::PointerEvent a = Editor::at(*from);
        ui::PointerEvent b = a;
        b.x = r.x + r.width * 0.5f;
        b.y = r.y + r.height * 0.62f;
        e.doc().pointer_move(a);
        e.doc().pointer_down(a);
        for (int i = 1; i <= 3; ++i) { ui::PointerEvent m = a; m.x += (b.x - a.x) * static_cast<float>(i) / 3; m.y += (b.y - a.y) * static_cast<float>(i) / 3; e.doc().pointer_move(m); e.frames(2); }
        if (picture != nullptr) e.still(picture);
        JAGE_CHECK(e.paint());
        e.doc().pointer_up(b);
        e.frames(3);
    };
    const std::string log = p::join(e.dir.path(), "commands.log");
    e.s.set_command_log(log);
    into_view(e.row("data-asset", "cube.gltf"), "drop-model-preview");
    e.s.set_command_log({});
    JAGE_CHECK(e.s.active()->doc->entity_count() > before);
    const jage::scene::Entity* placed = e.s.active()->doc->find_name("cube");
    JAGE_CHECK(placed != nullptr);
    if (placed == nullptr) return;
    const j::Value* position = placed->components.at("Transform").find("position");
    std::printf("    placed at %s\n", j::write(*position).c_str());
    JAGE_CHECK(std::abs(position->as_array()[1].as_double()) < 0.01 && position->as_array()[2].as_double() < 6);
    e.still("drop-model-placed");
    // the log holds the drop once, under the ids it got: a replay places what stood there
    const std::size_t after = e.s.active()->doc->entity_count();
    const std::string at = j::write(*position), id = placed->id.str();
    std::size_t applied = 0;
    std::string error;
    JAGE_CHECK(e.s.run("edit.undo").ok && e.s.active()->doc->entity_count() == before && e.s.replay(log, applied, error) && e.s.active()->doc->entity_count() == after);
    const jage::scene::Entity* again = e.s.active()->doc->find_name("cube");
    JAGE_CHECK(again != nullptr && again->id.str() == id && j::write(*again->components.at("Transform").find("position")) == at);
    JAGE_CHECK(e.s.run("edit.undo").ok && e.s.active()->doc->entity_count() == before && e.s.run("edit.redo").ok);
    // one that fails takes all back, in the scene and in the log
    const std::string failed_log = p::join(e.dir.path(), "commands-failed.log");
    e.s.set_command_log(failed_log);
    JAGE_CHECK(!e.s.run("asset.place", obj({{"paths", j::Value(j::Array{j::Value("cube.gltf"), j::Value("gone.gltf")})}})).ok);
    std::string recorded;
    JAGE_CHECK(p::read_text(failed_log, recorded) && recorded.empty() && e.s.command_log_text().empty() && e.s.active()->doc->entity_count() == after);
    e.s.set_command_log({});
    // a material on the mesh under the pointer
    const std::string red = e.id("red.material.json"), green = e.id("green.material.json"), blue = e.id("blue.material.json");
    const std::string first = e.material_of("Cube");
    // the view has the cube under the point once it was drawn with it
    const jage::test::HangDeadline loads(60);
    for (bool seen = false; !seen && loads.open();) {
        JAGE_CHECK(e.app.frame(0.016f) && e.paint());
        const ui::Rect r = e.find("viewport-canvas")->box().world;
        jage::player::annotate::Pick3D hit;
        const float k = ed::scene_view(e.s).scale();
        seen = ed::scene_view(e.s).pick_detail(static_cast<std::uint32_t>(r.width * 0.5f * k), static_cast<std::uint32_t>(r.height * 0.62f * k), hit, error) && hit.hit;
    }
    JAGE_CHECK(loads.open());
    into_view(e.row("data-asset", "red.material.json"), "drop-material-scene");
    JAGE_CHECK(e.material_of("Cube") == red);
    JAGE_CHECK(e.s.run("edit.undo").ok && e.material_of("Cube") == first);
    e.frames(2);
    e.drag(e.row("data-asset", "green.material.json"), e.entity_row("Cube"));
    JAGE_CHECK(e.material_of("Cube") == green);
    // the Inspector's field of its type takes it, one of another type does not
    e.press(e.entity_row("Cube"));
    ui::Element *material = nullptr, *mesh = nullptr;
    e.find("panel-inspector")->visit([&](ui::Element& el) { if (el.has_class("jage-asset-field")) { if (el.parent()->name() == "field-MeshRenderer-material") material = &el; if (el.parent()->name() == "field-MeshRenderer-mesh") mesh = &el; } });
    JAGE_CHECK(material != nullptr && mesh != nullptr);
    if (material == nullptr || mesh == nullptr) return;
    const j::Value was = e.s.active()->doc->find_name("Cube")->components.at("MeshRenderer");
    e.drag(e.row("data-asset", "blue.material.json"), mesh);
    JAGE_CHECK(j::write(e.s.active()->doc->find_name("Cube")->components.at("MeshRenderer")) == j::write(was));
    material = nullptr;
    e.find("panel-inspector")->visit([&](ui::Element& el) { if (el.has_class("jage-asset-field") && el.parent()->name() == "field-MeshRenderer-material") material = &el; });
    e.drag(e.row("data-asset", "blue.material.json"), material, "drop-inspector");
    JAGE_CHECK(e.material_of("Cube") == blue && e.s.run("edit.undo").ok && e.material_of("Cube") == green);
    // a model dropped on a Hierarchy row stands below it
    e.frames(2);
    e.drag(e.row("data-asset", "cube.gltf"), e.entity_row("cube"));
    JAGE_CHECK(e.children("cube").size() == 2 && e.s.run("edit.undo").ok && e.children("cube").size() == 1);
}

// Bug: a command made of others that does not record itself left none of its parts in the command log.
JAGE_TEST(project_window, models_placed_beside_the_frames_are_in_the_command_log_under_their_ids) {
    const jage::jobs::ScopedStart pool;
    Editor e("pw-place-log");
    if (!e.ok) { JAGE_CHECK(false); return; }
    for (const char* n : {"first.gltf", "second.gltf"}) e.write(n, kCube);
    JAGE_CHECK(e.s.run("asset.scan").ok);
    const auto place = [&](std::initializer_list<const char*> models) {
        j::Array paths;
        for (const char* m : models) paths.emplace_back(m);
        const ed::CommandResult r = e.settled("asset.place", obj({{"paths", j::Value(std::move(paths))}}));
        std::printf("    %zu models: %s\n", models.size(), r.ok ? "placed" : r.error.c_str());
        return r.ok;
    };
    const std::uint64_t empty = e.s.active()->doc->content_hash();
    const std::string log = p::join(e.dir.path(), "commands.log");
    e.s.frame_loop = e.s.watch_in_background = e.s.open_world_in_background = true;
    e.s.set_command_log(log);
    JAGE_CHECK(place({"first.gltf", "second.gltf"}));
    const std::uint64_t placed = e.s.active()->doc->content_hash();
    JAGE_CHECK(placed != empty && !place({"first.gltf", "second.gltf", "gone.gltf"}) && e.s.active()->doc->content_hash() == placed);
    e.s.set_command_log({});
    e.s.watch_in_background = e.s.open_world_in_background = false;
    std::string text, error;
    JAGE_CHECK(p::read_text(log, text));
    std::size_t applied = 0;
    JAGE_CHECK(e.s.run("edit.undo").ok && e.s.active()->doc->content_hash() == empty);
    JAGE_CHECK(e.s.replay(log, applied, error) && applied >= 2 && e.s.active()->doc->content_hash() == placed);
    std::printf("    %zu entries replayed %s\n%s", applied, error.c_str(), text.c_str());
}

// Left and Right walk the Hierarchy: they fold and unfold, then go to the parent and the first child; with Alt the whole branch.
JAGE_TEST(project_window, left_and_right_fold_hierarchy_rows_and_step_through_them) {
    Editor e("pw-hierarchy-fold");
    if (!e.ok) { JAGE_CHECK(false); return; }
    std::string parent;
    for (const char* n : {"One", "Two", "Three"}) {
        j::Object args{{"name", j::Value(n)}};
        if (!parent.empty()) args.emplace_back("parent", j::Value(parent));
        const ed::CommandResult made = e.s.run("entity.create", j::Value(std::move(args)));
        JAGE_CHECK(made.ok);
        parent = made.value.find("created")->as_string();
    }
    JAGE_CHECK(e.s.run("hierarchy.reveal").ok);
    e.frames(3);
    const auto shown = [&](const char* n) { return e.entity_row(n) != nullptr; };
    const auto primary = [&] { const jage::scene::Entity* x = e.s.active()->doc->find(e.s.primary()); return x != nullptr ? x->name : std::string(); };
    const auto key = [&](p::Key k, bool alt = false) {
        p::Event ev;
        ev.type = p::EventType::KeyDown;
        ev.key = k;
        ev.mods.alt = alt;
        e.app.handle_event(ev);
        e.frames(3);
    };
    e.press(e.entity_row("Two"));
    e.frames(2);
    JAGE_CHECK(shown("Three") && primary() == "Two");
    key(p::Key::Left);
    JAGE_CHECK(!shown("Three") && primary() == "Two");
    key(p::Key::Left);
    JAGE_CHECK(primary() == "One" && shown("Two"));
    key(p::Key::Right);
    JAGE_CHECK(primary() == "Two" && !shown("Three"));
    key(p::Key::Right);
    JAGE_CHECK(primary() == "Two" && shown("Three"));
    key(p::Key::Right);
    JAGE_CHECK(primary() == "Three");
    e.press(e.entity_row("One"));
    key(p::Key::Left, true);
    JAGE_CHECK(!shown("Two"));
    key(p::Key::Right);
    JAGE_CHECK(shown("Two") && !shown("Three"));
    key(p::Key::Right, true);
    JAGE_CHECK(shown("Two") && shown("Three"));
}

// Two entities dragged together go below another, then in front of a sibling, their places in the world kept; the menu renames, copies and pastes.
JAGE_TEST(project_window, hierarchy_rows_are_dragged_renamed_and_pasted) {
    Editor e("pw-hierarchy");
    if (!e.ok) { JAGE_CHECK(false); return; }
    for (const char* n : {"Anchor", "A", "B", "C"}) {
        const ed::CommandResult made = e.s.run("entity.create", obj({{"name", j::Value(n)}}));
        JAGE_CHECK(made.ok && e.s.run("component.add", obj({{"id", *made.value.find("created")}, {"type", j::Value("Transform")}, {"value", obj({{"position", j::Value(j::Array{j::Value(*n == 'A' ? 2.0 : 5.0), j::Value(0.0), j::Value(0.0)})}})}})).ok);
    }
    e.frames(2);
    const Names roots = e.children("");
    e.press(e.entity_row("A"));
    e.press(e.entity_row("B"), false, true);
    JAGE_CHECK(e.s.selection().size() == 2);
    const std::size_t steps = e.s.active()->undo->undo_count();
    e.drag(e.entity_row("B"), e.entity_row("Anchor"), "hierarchy-drag");
    JAGE_CHECK(e.children("Anchor") == Names({"A", "B"}) && e.s.active()->undo->undo_count() == steps + 1);
    const jage::scene::Mat4 world = jage::scene::document_world_matrix(*e.s.active()->doc, e.s.active()->doc->find_name("B")->id);
    JAGE_CHECK(std::abs(world.at(0, 3) - 5) < 1e-4f);
    JAGE_CHECK(e.s.run("edit.undo").ok && e.children("") == roots && e.children("Anchor").empty());
    e.frames(2);
    // the upper edge of a row is in front of it: C goes before A
    ui::Element *from = e.entity_row("C"), *to = e.entity_row("A");
    JAGE_CHECK(from != nullptr && to != nullptr);
    if (from == nullptr || to == nullptr) return;
    ui::PointerEvent a = Editor::at(*from), b = Editor::at(*to);
    b.y = to->box().world.y + 2;
    e.doc().pointer_down(a);
    e.doc().pointer_move(b);
    e.frames(1);
    e.doc().pointer_up(b);
    e.frames(2);
    print("roots", e.children(""));
    Names want = roots;
    want.erase(std::find(want.begin(), want.end(), "C"));
    want.insert(std::find(want.begin(), want.end(), "A"), "C");
    JAGE_CHECK(e.children("") == want && e.s.run("edit.undo").ok && e.children("") == roots);
    e.frames(2);
    e.choose(e.entity_row("A"), "rename");
    JAGE_CHECK(e.doc().focused() != nullptr && e.doc().focused()->name() == "hierarchy-rename");
    e.type("Lamp");
    e.key(p::Key::Enter);
    JAGE_CHECK(e.s.active()->doc->find_name("Lamp") != nullptr && e.s.active()->doc->find_name("A") == nullptr);
    e.choose(e.entity_row("Lamp"), "copy");
    e.choose(e.entity_row("Anchor"), "paste");
    const Names pasted = e.children("");
    JAGE_CHECK(std::count(pasted.begin(), pasted.end(), "Lamp") == 2);
}

// A texture's picture is decoded on a job and comes with a later frame; a large folder binds the rows in sight only, and its scroll decodes nothing on the frame.
// JAGE_PROJECT_WINDOW_ASSETS and JAGE_PROJECT_WINDOW_PIXELS make the folder larger for a measurement; the times are printed, not judged.
JAGE_TEST(project_window, pictures_come_from_jobs_and_a_large_folder_binds_what_is_seen) {
    const auto number = [](const char* name, int fallback) { const char* v = std::getenv(name); return v != nullptr && *v != 0 ? std::atoi(v) : fallback; };
    const int count = number("JAGE_PROJECT_WINDOW_ASSETS", 300), side = number("JAGE_PROJECT_WINDOW_PIXELS", 32);
    Editor e("pw-large");
    if (!e.ok) { JAGE_CHECK(false); return; }
    jage::assets::Image img;
    img.width = img.height = static_cast<std::uint32_t>(side);
    img.pixels.resize(static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4, 255);
    for (int i = 0; i < count; ++i) {
        for (std::size_t p4 = 0; p4 + 3 < img.pixels.size(); p4 += 4) { img.pixels[p4] = static_cast<std::uint8_t>(i); img.pixels[p4 + 1] = static_cast<std::uint8_t>(i >> 8); img.pixels[p4 + 2] = static_cast<std::uint8_t>(p4 >> 6); }
        const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
        JAGE_CHECK(p::create_directories(p::join(e.dir.path(), "assets/tex")) && p::write_file(p::join(e.dir.path(), "assets/tex/t" + std::to_string(i) + ".png"), png));
    }
    const jage::jobs::ScopedStart pool;
    JAGE_CHECK(e.s.run("asset.scan").ok && e.s.run("asset.view", obj({{"folder", j::Value("tex")}})).ok);
    e.s.watch_in_background = true;
    e.frames(2);
    const auto images = std::make_shared<ed::EditorImageProvider>(e.s, false);
    ui::TextureRef ref;
    JAGE_CHECK(!images->resolve("thumb:64:tex/t1.png", ref, nullptr));
    const jage::test::HangDeadline wait(60);
    while (wait.open() && !images->resolve("thumb:64:tex/t1.png", ref, nullptr)) { (void)images->thumbs().pump(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(ref.key != 0 && ref.width == std::min(64u, img.width) && images->take_pending().size() == 1);
    e.app.host().painter().set_image_provider(images);
    const std::uint64_t built = ed::asset_index(e.s).rebuilds();
    for (const bool pictures : {false, true}) {
        JAGE_CHECK(e.s.run("asset.view", obj({{"thumbnails", j::Value(pictures)}})).ok);
        e.frames(3);
        std::vector<double> ms;
        std::size_t most = 0;
        for (int f = 0; f < 240; ++f) {
            ui::Element* list = e.find("assets-list");
            JAGE_CHECK(list != nullptr);
            if (list == nullptr) return;
            const std::int64_t start = p::monotonic_ns();
            ui::PointerEvent wheel;
            wheel.x = list->box().world.x + 40;
            wheel.y = list->box().world.y + 40;
            wheel.wheel_y = f % 120 < 60 ? -200.0f : 200.0f;
            e.doc().pointer_wheel(wheel);
            (void)images->thumbs().pump();
            JAGE_CHECK(e.app.frame(0.016f));
            ui::DrawList drawn;
            e.app.host().painter().paint(e.doc(), drawn);
            (void)images->take_pending();
            ms.push_back(static_cast<double>(p::monotonic_ns() - start) / 1e6);
            if (const ui::Element* rows = e.find("assets-rows")) most = std::max(most, rows->child_count());
        }
        std::sort(ms.begin(), ms.end());
        std::printf("    %d assets, %s: %zu rows bound, frame median %.2f ms, 99%% %.2f ms, worst %.2f ms\n", count, pictures ? "pictures" : "list", most, ms[ms.size() / 2], ms[ms.size() * 99 / 100], ms.back());
        JAGE_CHECK(most > 0 && most < 80);
    }
    JAGE_CHECK(ed::asset_index(e.s).rebuilds() <= built + 1);
    for (const std::int64_t until = p::monotonic_ns() + 5'000'000'000; images->thumbs().busy() && p::monotonic_ns() < until;) { (void)images->thumbs().pump(); p::sleep_ns(1'000'000); }
}

// Dropping a 38-texture folder onto another folder runs the search and move beside the frame; a second move reuses the search cache.
// JAGE_MOVE_BENCH_ASSETS scales the project (e.g. 7652 assets / 7915 files) for acceptance measurements.
JAGE_TEST(project_window, a_drop_move_beside_the_frame_keeps_frames_bounded_and_caches_the_search) {
    const auto number = [](const char* name, int fallback) { const char* v = std::getenv(name); return v != nullptr && *v != 0 ? std::atoi(v) : fallback; };
    const int total_assets = std::max(60, number("JAGE_MOVE_BENCH_ASSETS", 400));
    constexpr int kMovedTextures = 38;
    const int bulk_assets = total_assets - kMovedTextures - 2;  // leave room for drop_dst/keep.json and main fixture
    Editor e("pw-drop-bench");
    if (!e.ok) { JAGE_CHECK(false); return; }
    const std::string root = e.dir.path();
    const std::int64_t aged = p::wall_ns() - 10'000'000'000LL;
    jage::assets::Image img;
    img.width = img.height = 8;
    img.pixels.assign(8 * 8 * 4, 200);
    const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/drop_src")) && p::create_directories(p::join(root, "assets/drop_dst")) &&
               p::create_directories(p::join(root, "assets/bulk")) && p::create_directories(p::join(root, "source")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/drop_dst/keep.json"), "{\"keep\":true}"));
    JAGE_CHECK(p::set_modified_time(p::join(root, "assets/drop_dst/keep.json"), aged));
    for (int i = 0; i < kMovedTextures; ++i) {
        const std::string f = p::join(root, "assets/drop_src/tex_" + std::to_string(i) + ".png");
        JAGE_CHECK(p::write_file(f, png) && p::set_modified_time(f, aged));
    }
    const std::string pad(640, 'x');
    for (int i = 0; i < bulk_assets; ++i) {
        const std::string sub = "assets/bulk/g" + std::to_string(i / 250);
        if (i % 250 == 0) JAGE_CHECK(p::create_directories(p::join(root, sub)));
        const std::string f = p::join(root, sub + "/a" + std::to_string(i) + ".json");
        JAGE_CHECK(p::write_text(f, "{\"kind\":\"prop\",\"index\":" + std::to_string(i) + ",\"notes\":\"" + pad + "\"}") && p::set_modified_time(f, aged));
    }
    const int extra_code = total_assets >= 1000 ? 260 : 20;
    for (int i = 0; i < extra_code; ++i) {
        const std::string f = p::join(root, "source/Script_" + std::to_string(i) + ".cs");
        JAGE_CHECK(p::write_text(f, "public class Script_" + std::to_string(i) + " { public string Tag = \"none\"; }\n") && p::set_modified_time(f, aged));
    }
    JAGE_CHECK(p::set_modified_time(p::join(root, "project.json"), aged) && p::set_modified_time(p::join(root, "scenes/main/scene.json"), aged));
    const jage::jobs::ScopedStart pool;
    JAGE_CHECK(e.s.run("asset.scan").ok);
    e.s.watch_in_background = true;
    e.frames(2);
    {
        e.app.host().painter().fonts().settle();
        ui::DrawList warm;
        e.app.host().painter().paint(e.doc(), warm);
    }

    const auto draw_frame = [&]() -> double {
        const std::int64_t f0 = p::monotonic_ns();
        JAGE_CHECK(e.app.frame(0.016f));
        e.app.host().painter().fonts().settle();
        ui::DrawList drawn;
        e.app.host().painter().paint(e.doc(), drawn);
        return static_cast<double>(p::monotonic_ns() - f0) / 1e6;
    };

    const auto run_drop = [&](const char* from, const char* to, double& worst_ms, double& median_ms, double& drop_ms, double& finish_ms,
                              std::size_t& frame_count, ed::TextSearchStats& stats) {
        std::vector<double> ms;
        ui::Element* src = e.row("data-folder", from);
        ui::Element* dst = e.row("data-folder", to);
        JAGE_CHECK(src != nullptr && dst != nullptr);
        if (src == nullptr || dst == nullptr) return;
        const ui::PointerEvent a = Editor::at(*src), b = Editor::at(*dst);
        e.doc().pointer_move(a);
        e.doc().pointer_down(a);
        for (int i = 1; i <= 4; ++i) {
            ui::PointerEvent m = a;
            m.x += (b.x - a.x) * static_cast<float>(i) / 4;
            m.y += (b.y - a.y) * static_cast<float>(i) / 4;
            e.doc().pointer_move(m);
            ms.push_back(draw_frame());
        }
        {
            const std::int64_t f0 = p::monotonic_ns();
            e.doc().pointer_up(b);
            JAGE_CHECK(e.app.frame(0.016f));
            e.app.host().painter().fonts().settle();
            ui::DrawList drawn;
            e.app.host().painter().paint(e.doc(), drawn);
            drop_ms = static_cast<double>(p::monotonic_ns() - f0) / 1e6;
            ms.push_back(drop_ms);
        }
        const jage::test::HangDeadline wait(120);
        while (wait.open() && !e.s.files_running().empty()) {
            ms.push_back(draw_frame());
            p::sleep_ns(1'000'000);
        }
        finish_ms = draw_frame();
        ms.push_back(finish_ms);
        stats = ed::last_text_search_stats(e.s);
        std::sort(ms.begin(), ms.end());
        worst_ms = ms.empty() ? 0.0 : ms.back();
        median_ms = ms.empty() ? 0.0 : ms[ms.size() / 2];
        frame_count = ms.size();
    };

    int attempt = 0;
    jage::test::timing_bound("editor.project_window drop-move worst frame", jage::test::Bound::AtMost, 33.0, "ms", [&] {
        double worst1 = 0, med1 = 0, drop1 = 0, fin1 = 0, worst2 = 0, med2 = 0, drop2 = 0, fin2 = 0;
        std::size_t frames1 = 0, frames2 = 0;
        ed::TextSearchStats st1, st2;
        if (attempt > 0) e.frames(2);
        run_drop("drop_src", "drop_dst", worst1, med1, drop1, fin1, frames1, st1);
        JAGE_CHECK(e.on_disk("drop_dst/drop_src/tex_0.png") && e.on_disk("drop_dst/drop_src/tex_37.png") && !e.on_disk("drop_src/tex_0.png"));

        // Move the 38-texture folder back to root to exercise the warm search cache.
        std::vector<double> ms2;
        {
            const std::int64_t f0 = p::monotonic_ns();
            const ed::CommandResult m2 = e.s.run("asset.move", obj({{"paths", j::Value(j::Array{j::Value("drop_dst/drop_src")})}, {"to", j::Value("")}}));
            JAGE_CHECK(m2.ok);
            JAGE_CHECK(e.app.frame(0.016f));
            e.app.host().painter().fonts().settle();
            ui::DrawList drawn;
            e.app.host().painter().paint(e.doc(), drawn);
            drop2 = static_cast<double>(p::monotonic_ns() - f0) / 1e6;
            ms2.push_back(drop2);
        }
        const jage::test::HangDeadline wait2(120);
        while (wait2.open() && !e.s.files_running().empty()) {
            ms2.push_back(draw_frame());
            p::sleep_ns(1'000'000);
        }
        fin2 = draw_frame();
        ms2.push_back(fin2);
        st2 = ed::last_text_search_stats(e.s);
        std::sort(ms2.begin(), ms2.end());
        worst2 = ms2.back();
        med2 = ms2[ms2.size() / 2];
        frames2 = ms2.size();

        std::printf("    %d assets (38 textures dropped, try %d): move1 %zu frames median %.2f ms worst %.2f ms (drop %.2f ms, end %.2f ms; search %.2f ms, scanned %llu, read %llu, stamp_hits %llu)\n",
                    total_assets, attempt + 1, frames1, med1, worst1, drop1, fin1, st1.duration_ms, static_cast<unsigned long long>(st1.files_scanned),
                    static_cast<unsigned long long>(st1.files_read), static_cast<unsigned long long>(st1.stamp_hits));
        std::printf("    %d assets (move2 warm cache, try %d): %zu frames median %.2f ms worst %.2f ms (start %.2f ms, end %.2f ms; search %.2f ms, scanned %llu, read %llu, stamp_hits %llu)\n",
                    total_assets, attempt + 1, frames2, med2, worst2, drop2, fin2, st2.duration_ms, static_cast<unsigned long long>(st2.files_scanned),
                    static_cast<unsigned long long>(st2.files_read), static_cast<unsigned long long>(st2.stamp_hits));
        JAGE_CHECK(e.on_disk("drop_src/tex_0.png") && e.on_disk("drop_src/tex_37.png") && !e.on_disk("drop_dst/drop_src/tex_0.png"));
        if (attempt == 0) JAGE_CHECK(st1.files_read >= static_cast<std::uint64_t>(bulk_assets));
        JAGE_CHECK(st2.files_read == 0 && st2.stamp_hits == st2.files_scanned);
        ++attempt;
        return std::max(worst1, worst2);
    });
}

// Models, materials and prefabs render thumbnails off the frame, cache them under a composite content hash, and refresh when a texture changes.
JAGE_TEST(project_window, models_materials_and_prefabs_have_cached_pictures_that_follow_their_textures) {
    Editor e("pw-3d-thumbs");
    if (!e.ok) { JAGE_CHECK(false); return; }
    const auto solid_png = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        jage::assets::Image img;
        img.width = img.height = 16;
        img.pixels.resize(16 * 16 * 4);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = 255; }
        return jage::assets::encode_png(img);
    };
    const std::string tex_full = p::join(e.dir.path(), "assets/textures/albedo.png");
    JAGE_CHECK(p::create_directories(p::join(e.dir.path(), "assets/textures")) && p::write_file(tex_full, solid_png(220, 35, 30)));
    e.write("materials/painted.material.json",
            R"({"format":"jage-material","version":2,"name":"Painted","shader":"Lit","schema":"UrpLitMaterial","properties":{"_BaseColor":[1,1,1,1],"_Metallic":0.0,"_Smoothness":0.4},"textures":{"_BaseMap":"textures/albedo.png"}})");
    e.write("models/crate.mtl", "newmtl Painted\nKd 1 1 1\nmap_Kd ../textures/albedo.png\n");
    e.write("models/crate.obj",
            "mtllib crate.mtl\n"
            "v -0.5 -0.5 0.5\nv 0.5 -0.5 0.5\nv 0.5 0.5 0.5\nv -0.5 0.5 0.5\n"
            "v -0.5 -0.5 -0.5\nv 0.5 -0.5 -0.5\nv 0.5 0.5 -0.5\nv -0.5 0.5 -0.5\n"
            "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
            "usemtl Painted\n"
            "f 1/1 2/2 3/3\nf 1/1 3/3 4/4\nf 6/1 5/2 8/3\nf 6/1 8/3 7/4\n"
            "f 5/1 1/2 4/3\nf 5/1 4/3 8/4\nf 2/1 6/2 7/3\nf 2/1 7/3 3/4\n"
            "f 4/1 3/2 7/3\nf 4/1 7/3 8/4\nf 5/1 6/2 2/3\nf 5/1 2/3 1/4\n");
    JAGE_CHECK(e.s.run("asset.scan").ok);
    const std::string mat_id = e.id("materials/painted.material.json");
    const auto crate_rec = e.s.assets()->find_path("models/crate.obj");
    JAGE_CHECK(!mat_id.empty() && crate_rec != nullptr && !crate_rec->subassets.empty());
    if (crate_rec == nullptr) return;
    std::string mesh_id;
    for (const jage::assets::SubAsset& sub : crate_rec->subassets) if (sub.name.starts_with("mesh:")) { mesh_id = sub.id.str(); break; }
    JAGE_CHECK(!mesh_id.empty());
    const ed::CommandResult ent = e.s.run("entity.create", obj({{"name", j::Value("CrateProp")}}));
    JAGE_CHECK(ent.ok);
    const j::Value eid = *ent.value.find("created");
    JAGE_CHECK(e.s.run("component.add", obj({{"id", eid}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"mesh", j::Value(mesh_id)}, {"material", j::Value(mat_id)}})}})).ok);
    JAGE_CHECK(e.s.run("prefab.create", obj({{"id", eid}, {"name", j::Value("hero")}})).ok);

    const jage::jobs::ScopedStart pool;
    const auto images = std::make_shared<ed::EditorImageProvider>(e.s, false);
    const auto resolve_picture = [&](const std::string& src, ed::EditorImageProvider::Pending& out_pic) -> bool {
        ui::TextureRef ref;
        (void)images->resolve(src, ref, nullptr);
        const jage::test::HangDeadline wait(30);
        while (wait.open()) {
            (void)images->thumbs().pump();
            for (ed::EditorImageProvider::Pending& p : images->take_pending()) {
                if (images->resolve(src, ref, nullptr) && p.key == ref.key && !p.rgba.empty()) { out_pic = std::move(p); return true; }
            }
            if (!images->thumbs().busy()) {
                if (images->resolve(src, ref, nullptr)) {
                    for (ed::EditorImageProvider::Pending& p : images->take_pending()) if (p.key == ref.key && !p.rgba.empty()) { out_pic = std::move(p); return true; }
                }
                break;
            }
            p::sleep_ns(1'000'000);
        }
        return false;
    };
    const auto mean_rgb = [](const ed::EditorImageProvider::Pending& pic) {
        double r = 0, g = 0, b = 0;
        const std::size_t n = pic.rgba.size() / 4;
        for (std::size_t i = 0; i + 3 < pic.rgba.size(); i += 4) { r += pic.rgba[i]; g += pic.rgba[i + 1]; b += pic.rgba[i + 2]; }
        const double inv = n > 0 ? 1.0 / static_cast<double>(n) : 0.0;
        return std::array<double, 3>{r * inv, g * inv, b * inv};
    };
    const auto count_cached_pngs = [&]() {
        std::vector<p::FileInfo> files;
        std::size_t n = 0;
        if (p::list_directory(p::join(e.dir.path(), "cache/thumbnails"), files))
            for (const p::FileInfo& f : files) if (!f.directory && f.name.ends_with(".png")) ++n;
        return n;
    };

    const std::string mat_src = "thumb:64:materials/painted.material.json";
    const std::string mdl_src = "thumb:64:models/crate.obj";
    const std::string pfb_src = "thumb:64:prefab:prefabs/hero";
    ed::EditorImageProvider::Pending mat1, mdl1, pfb1;
    JAGE_CHECK(resolve_picture(mat_src, mat1) && mat1.width == 64 && mat1.height == 64);
    JAGE_CHECK(resolve_picture(mdl_src, mdl1) && mdl1.width == 64 && mdl1.height == 64);
    JAGE_CHECK(resolve_picture(pfb_src, pfb1) && pfb1.width == 64 && pfb1.height == 64);
    const auto m1 = mean_rgb(mat1), d1 = mean_rgb(mdl1), f1 = mean_rgb(pfb1);
    std::printf("    red pass: mat RGB(%.1f,%.1f,%.1f) mdl RGB(%.1f,%.1f,%.1f) prefab RGB(%.1f,%.1f,%.1f)\n",
                m1[0], m1[1], m1[2], d1[0], d1[1], d1[2], f1[0], f1[1], f1[2]);
    JAGE_CHECK(m1[0] > m1[2] + 20.0 && d1[0] > d1[2] + 15.0 && f1[0] > f1[2] + 15.0);
    const std::size_t cached_before = count_cached_pngs();
    JAGE_CHECK(cached_before >= 3);

    // Replace the texture with blue: material, model and prefab thumbnails must all refresh under new cache hashes.
    JAGE_CHECK(p::write_file(tex_full, solid_png(30, 65, 225)) && e.s.run("asset.scan").ok);
    ed::EditorImageProvider::Pending mat2, mdl2, pfb2;
    JAGE_CHECK(resolve_picture(mat_src, mat2) && mat2.key == mat1.key);
    JAGE_CHECK(resolve_picture(mdl_src, mdl2) && mdl2.key == mdl1.key);
    JAGE_CHECK(resolve_picture(pfb_src, pfb2) && pfb2.key == pfb1.key);
    const auto m2 = mean_rgb(mat2), d2 = mean_rgb(mdl2), f2 = mean_rgb(pfb2);
    std::printf("    blue pass: mat RGB(%.1f,%.1f,%.1f) mdl RGB(%.1f,%.1f,%.1f) prefab RGB(%.1f,%.1f,%.1f)\n",
                m2[0], m2[1], m2[2], d2[0], d2[1], d2[2], f2[0], f2[1], f2[2]);
    JAGE_CHECK(m2[2] > m2[0] + 20.0 && d2[2] > d2[0] + 15.0 && f2[2] > f2[0] + 15.0);
    JAGE_CHECK(count_cached_pngs() >= cached_before + 3);

    // Changing a look-affecting model import setting (smoothing_angle) with identical source bytes must produce new cached model and prefab pictures.
    const std::size_t cached_before_settings = count_cached_pngs();
    JAGE_CHECK(e.s.assets()->set_entry_settings(crate_rec->id, obj({{"normals", j::Value("calculate")}, {"smoothing_angle", j::Value(120)}})));
    JAGE_CHECK(e.s.run("asset.scan").ok);
    ed::EditorImageProvider::Pending mdl3, pfb3;
    JAGE_CHECK(resolve_picture(mdl_src, mdl3) && mdl3.key == mdl2.key);
    JAGE_CHECK(resolve_picture(pfb_src, pfb3) && pfb3.key == pfb2.key);
    const auto pixel_diff = [](const ed::EditorImageProvider::Pending& a, const ed::EditorImageProvider::Pending& b) {
        if (a.rgba.size() != b.rgba.size() || a.rgba.empty()) return 0.0;
        double sum = 0.0;
        for (std::size_t i = 0; i < a.rgba.size(); ++i) sum += std::abs(static_cast<int>(a.rgba[i]) - static_cast<int>(b.rgba[i]));
        return sum / static_cast<double>(a.rgba.size());
    };
    const double mdl_diff = pixel_diff(mdl2, mdl3), pfb_diff = pixel_diff(pfb2, pfb3);
    std::printf("    smoothing_angle=120 pass: cached %zu -> %zu, mean channel diff mdl %.2f prefab %.2f\n",
                cached_before_settings, count_cached_pngs(), mdl_diff, pfb_diff);
    JAGE_CHECK(count_cached_pngs() >= cached_before_settings + 2 && mdl_diff > 1.0 && pfb_diff > 1.0);

    // A fresh provider reuses the disk cache immediately.
    const auto warm = std::make_shared<ed::EditorImageProvider>(e.s, true);
    ui::TextureRef r_mat, r_mdl, r_pfb;
    JAGE_CHECK(warm->resolve(mat_src, r_mat, nullptr) && warm->resolve(mdl_src, r_mdl, nullptr) && warm->resolve(pfb_src, r_pfb, nullptr));
    JAGE_CHECK(r_mat.key != 0 && r_mdl.key != 0 && r_pfb.key != 0);

    // An unrelated asset scan bumps db revision without re-uploading unchanged thumbnails.
    e.write("notes.txt", "unrelated");
    JAGE_CHECK(e.s.run("asset.scan").ok);
    ui::TextureRef r_unchanged;
    JAGE_CHECK(images->resolve(mat_src, r_unchanged, nullptr) && r_unchanged.key == mat2.key);
    const jage::test::HangDeadline unchanged_wait(15);
    while (unchanged_wait.open() && images->thumbs().busy()) { (void)images->thumbs().pump(); p::sleep_ns(1000000); }
    JAGE_CHECK(images->take_pending().empty());

    // The Project window in thumbnail mode binds model, material and prefab tiles to thumb: sources.
    e.app.host().painter().set_image_provider(images);
    JAGE_CHECK(e.s.run("asset.view", obj({{"thumbnails", j::Value(true)}})).ok);
    const auto has_tile_src = [&](const std::string& folder, const std::string& suffix) {
        if (!e.s.run("asset.view", obj({{"folder", j::Value(folder)}})).ok) return false;
        e.frames(2);
        const ui::Element* rows = e.find("assets-rows");
        if (rows == nullptr) return false;
        bool found = false;
        std::function<void(const ui::Element&)> walk = [&](const ui::Element& el) {
            if (el.type() == "Image" && el.attribute("src").starts_with("thumb:") && el.attribute("src").ends_with(suffix)) found = true;
            for (const auto& c : el.children()) walk(*c);
        };
        walk(*rows);
        return found;
    };
    JAGE_CHECK(has_tile_src("models", ":models/crate.obj"));
    JAGE_CHECK(has_tile_src("materials", ":materials/painted.material.json"));
    JAGE_CHECK(has_tile_src("#prefabs", ":prefab:prefabs/hero"));

    // A material that fails to parse keeps its type tile visible instead of leaving a blank cell.
    e.write("materials/broken.material.json", "{not valid json");
    JAGE_CHECK(e.s.run("asset.scan").ok && e.s.run("asset.view", obj({{"folder", j::Value("materials")}, {"thumbnails", j::Value(true)}})).ok);
    e.frames(2);
    const jage::test::HangDeadline broken_wait(15);
    while (broken_wait.open() && images->thumbs().busy()) { (void)images->thumbs().pump(); p::sleep_ns(1'000'000); }
    ui::TextureRef broken_ref;
    JAGE_CHECK(!images->resolve("thumb:128:materials/broken.material.json", broken_ref, nullptr));
    const ui::Element* mat_rows = e.find("assets-rows");
    JAGE_CHECK(mat_rows != nullptr);
    if (mat_rows != nullptr) {
        const ui::Element* broken_img = nullptr;
        std::function<void(const ui::Element&)> find_broken = [&](const ui::Element& el) {
            if (el.type() == "Image" && el.attribute("src").ends_with(":materials/broken.material.json")) broken_img = &el;
            for (const auto& c : el.children()) find_broken(*c);
        };
        find_broken(*mat_rows);
        JAGE_CHECK(broken_img != nullptr && broken_img->has_class("jage-thumb-fallback") && static_cast<bool>(broken_img->on_paint));
        e.app.host().painter().fonts().settle();
        ui::DrawList drawn;
        e.app.host().painter().paint(e.doc(), drawn);
        ui::DrawList fallback_only;
        if (broken_img != nullptr && broken_img->on_paint) {
            broken_img->on_paint(*const_cast<ui::Element*>(broken_img), fallback_only, ui::Rect{0, 0, 64, 64});
        }
        JAGE_CHECK(drawn.triangle_count() > 0 && fallback_only.triangle_count() > 0);
    }
}

// Scrolling a large folder of models keeps frame times bounded while pictures render beside the frame, visible tiles first.
JAGE_TEST(project_window, a_large_folder_of_models_binds_visible_rows_and_renders_pictures_beside_the_frame) {
    const auto number = [](const char* name, int fallback) { const char* v = std::getenv(name); return v != nullptr && *v != 0 ? std::atoi(v) : fallback; };
    const int count = number("JAGE_PROJECT_WINDOW_MODELS", 300);
    Editor e("pw-large-models");
    if (!e.ok) { JAGE_CHECK(false); return; }
    JAGE_CHECK(p::create_directories(p::join(e.dir.path(), "assets/models")));
    for (int i = 0; i < count; ++i) {
        const double h = 0.4 + static_cast<double>(i % 7) * 0.08;
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "o M%d\nv -0.5 -%.2f 0.5\nv 0.5 -%.2f 0.5\nv 0.5 %.2f 0.5\nv -0.5 %.2f 0.5\n"
                      "v -0.5 -%.2f -0.5\nv 0.5 -%.2f -0.5\nv 0.5 %.2f -0.5\nv -0.5 %.2f -0.5\n"
                      "f 1 2 3\nf 1 3 4\nf 6 5 8\nf 6 8 7\nf 5 1 4\nf 5 4 8\nf 2 6 7\nf 2 7 3\nf 4 3 7\nf 4 7 8\nf 5 6 2\nf 5 2 1\n",
                      i, h, h, h, h, h, h, h, h);
        JAGE_CHECK(p::write_text(p::join(e.dir.path(), "assets/models/m" + std::to_string(i) + ".obj"), buf));
    }
    const jage::jobs::ScopedStart pool;
    JAGE_CHECK(e.s.run("asset.scan").ok && e.s.run("asset.view", obj({{"folder", j::Value("models")}})).ok);
    e.s.watch_in_background = true;
    e.frames(2);
    const auto images = std::make_shared<ed::EditorImageProvider>(e.s, false);
    ui::TextureRef ref;
    JAGE_CHECK(!images->resolve("thumb:64:models/m1.obj", ref, nullptr));
    const jage::test::HangDeadline wait(60);
    while (wait.open() && !images->resolve("thumb:64:models/m1.obj", ref, nullptr)) { (void)images->thumbs().pump(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(ref.key != 0 && ref.width == 64 && ref.height == 64 && images->take_pending().size() == 1);
    e.app.host().painter().set_image_provider(images);
    e.app.host().painter().fonts().settle();
    const std::uint64_t built = ed::asset_index(e.s).rebuilds();
    for (const bool pictures : {false, true}) {
        JAGE_CHECK(e.s.run("asset.view", obj({{"thumbnails", j::Value(pictures)}})).ok);
        e.frames(3);
        e.app.host().painter().fonts().settle();
        std::vector<double> ms;
        std::size_t most = 0;
        for (int f = 0; f < 240; ++f) {
            ui::Element* list = e.find("assets-list");
            JAGE_CHECK(list != nullptr);
            if (list == nullptr) return;
            const std::int64_t start = p::monotonic_ns();
            ui::PointerEvent wheel;
            wheel.x = list->box().world.x + 40;
            wheel.y = list->box().world.y + 40;
            wheel.wheel_y = f % 120 < 60 ? -200.0f : 200.0f;
            e.doc().pointer_wheel(wheel);
            (void)images->thumbs().pump();
            JAGE_CHECK(e.app.frame(0.016f));
            e.app.host().painter().fonts().settle();
            ui::DrawList drawn;
            e.app.host().painter().paint(e.doc(), drawn);
            (void)images->take_pending();
            ms.push_back(static_cast<double>(p::monotonic_ns() - start) / 1e6);
            if (const ui::Element* rows = e.find("assets-rows")) most = std::max(most, rows->child_count());
        }
        std::sort(ms.begin(), ms.end());
        std::printf("    %d models, %s: %zu rows bound, frame median %.2f ms, 99%% %.2f ms, worst %.2f ms\n",
                    count, pictures ? "pictures" : "list", most, ms[ms.size() / 2], ms[ms.size() * 99 / 100], ms.back());
        JAGE_CHECK(most > 0 && most < 80);
    }
    JAGE_CHECK(ed::asset_index(e.s).rebuilds() <= built + 1);
    for (const std::int64_t until = p::monotonic_ns() + 5'000'000'000; images->thumbs().busy() && p::monotonic_ns() < until;) { (void)images->thumbs().pump(); p::sleep_ns(1'000'000); }
}


// Project window Create menu and context menu create UI document, material, volume profile and sound group, with Inspector selection, undo/redo and validation.
JAGE_TEST(project_window, create_menu_creates_ui_material_volume_profile_and_sound_group) {
    Editor e("pw-create", {"props/keep.txt"});
    if (!e.ok) { JAGE_CHECK(false); return; }
    // + menu holds UI Document, Material, Volume Profile and Sound Group
    e.press(e.find("assets-create"));
    JAGE_CHECK(e.find("assets-new-ui-document") != nullptr);
    JAGE_CHECK(e.find("assets-new-material") != nullptr);
    JAGE_CHECK(e.find("assets-new-volume-profile") != nullptr);
    JAGE_CHECK(e.find("assets-new-sound-group") != nullptr);
    // create a Material from the + menu: written into assets/materials, indexed, selected and shown in the Inspector
    e.press(e.find("assets-new-material"));
    ui::Element* field = e.find("asset-name");
    JAGE_CHECK(field != nullptr && e.find("asset-create") != nullptr);
    if (field != nullptr) {
        field->set_text("Stone");
        if (field->on_text_changed) field->on_text_changed(*field);
        e.frames(2);
        e.press(e.find("asset-create"));
    }
    JAGE_CHECK(e.on_disk("materials/Stone.material.json"));
    const std::string mat_id = e.id("materials/Stone.material.json");
    JAGE_CHECK(!mat_id.empty());
    JAGE_CHECK(e.s.asset_selection == "materials/Stone.material.json");
    JAGE_CHECK(e.s.inspected_material == "materials/Stone.material.json");
    {
        std::string text, error;
        j::Value doc;
        j::ParseError pe;
        jage::renderer::MaterialAsset mat;
        JAGE_CHECK(p::read_text(p::join(e.dir.path(), "assets/materials/Stone.material.json"), text));
        JAGE_CHECK(j::parse(text, doc, pe) && mat.from_json(doc, error) && mat.name == "Stone" && mat.shader == "Lit");
        JAGE_CHECK(e.s.run("material.get", obj({{"path", j::Value("materials/Stone.material.json")}})).ok);
        JAGE_CHECK(e.s.run("material.set", obj({{"path", j::Value("materials/Stone.material.json")}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.35)}})).ok);
        JAGE_CHECK(e.settled("edit.undo").ok);
    }
    // undo removes the untouched material and its empty folder; redo restores it under the same asset id
    JAGE_CHECK(e.settled("edit.undo").ok && !e.on_disk("materials/Stone.material.json") && !e.on_disk("materials"));
    JAGE_CHECK(e.id("materials/Stone.material.json").empty() && e.s.inspected_material.empty());
    JAGE_CHECK(e.settled("edit.redo").ok && e.on_disk("materials/Stone.material.json") && e.id("materials/Stone.material.json") == mat_id);
    // open folder "props", create a Volume Profile from the + menu: lands inside props/ and parses as a VolumeProfile
    JAGE_CHECK(e.s.run("asset.view", obj({{"folder", j::Value("props")}})).ok);
    e.frames(2);
    e.press(e.find("assets-create"));
    e.press(e.find("assets-new-volume-profile"));
    field = e.find("asset-name");
    JAGE_CHECK(field != nullptr);
    if (field != nullptr) {
        field->set_text("Dusk");
        if (field->on_text_changed) field->on_text_changed(*field);
        e.frames(2);
        e.press(e.find("asset-create"));
    }
    JAGE_CHECK(e.on_disk("props/Dusk.volume.json"));
    const std::string vol_id = e.id("props/Dusk.volume.json");
    JAGE_CHECK(!vol_id.empty() && e.s.asset_selection == "props/Dusk.volume.json");
    {
        std::string text, error;
        j::Value doc;
        j::ParseError pe;
        jage::renderer::VolumeProfile vp;
        JAGE_CHECK(p::read_text(p::join(e.dir.path(), "assets/props/Dusk.volume.json"), text));
        JAGE_CHECK(j::parse(text, doc, pe) && vp.from_json(doc, error) && vp.name == "Dusk");
    }
    JAGE_CHECK(e.settled("edit.undo").ok && !e.on_disk("props/Dusk.volume.json"));
    JAGE_CHECK(e.settled("edit.redo").ok && e.on_disk("props/Dusk.volume.json") && e.id("props/Dusk.volume.json") == vol_id);
    // the created volume profile appears in the Volume.profile picker
    {
        const ed::CommandResult pick = e.s.run("inspector.pickers", obj({{"type", j::Value("Volume")}, {"field", j::Value("profile")}}));
        bool found_dusk = false;
        if (pick.ok && pick.value.find("items") != nullptr && pick.value.find("items")->type() == j::Type::Array)
            for (const j::Value& c : pick.value.find("items")->as_array())
                if (const j::Value* v = c.find("value"); v != nullptr && v->type() == j::Type::String && v->as_string() == vol_id) found_dusk = true;
        JAGE_CHECK(found_dusk);
    }
    // at root, create a Sound Group via right-click Create > Sound Group: lands in assets/audio and parses as SoundGroupDesc
    JAGE_CHECK(e.s.run("asset.view", obj({{"folder", j::Value("")}})).ok);
    e.frames(2);
    ui::Element* list = e.find("assets-list");
    JAGE_CHECK(list != nullptr);
    if (list != nullptr) {
        ui::PointerEvent rv = Editor::at(*list);
        rv.button = ui::PointerButton::Right;
        e.doc().pointer_move(rv);
        e.doc().pointer_down(rv);
        e.doc().pointer_up(rv);
        e.frames(2);
        ui::Element* create_sub = e.find("menu-item-create");
        JAGE_CHECK(create_sub != nullptr);
        if (create_sub != nullptr) {
            e.press(create_sub);
            JAGE_CHECK(e.find("menu-item-new-ui-document") != nullptr);
            JAGE_CHECK(e.find("menu-item-new-material") != nullptr);
            JAGE_CHECK(e.find("menu-item-new-volume-profile") != nullptr);
            JAGE_CHECK(e.find("menu-item-new-sound-group") != nullptr);
            e.press(e.find("menu-item-new-sound-group"));
        }
        e.press(e.find("asset-create"));
    }
    JAGE_CHECK(e.on_disk("audio/SoundGroup.soundgroup.json"));
    const std::string sg_id = e.id("audio/SoundGroup.soundgroup.json");
    JAGE_CHECK(!sg_id.empty() && e.s.asset_selection == "audio/SoundGroup.soundgroup.json");
    {
        std::string text, error;
        j::Value doc;
        j::ParseError pe;
        jage::audio::SoundGroupDesc g;
        JAGE_CHECK(p::read_text(p::join(e.dir.path(), "assets/audio/SoundGroup.soundgroup.json"), text));
        JAGE_CHECK(j::parse(text, doc, pe) && jage::audio::group_from_json(doc, e.dir.path(), {}, g, error) && g.id == "SoundGroup");
    }
    JAGE_CHECK(e.settled("edit.undo").ok && !e.on_disk("audio/SoundGroup.soundgroup.json") && !e.on_disk("audio"));
    JAGE_CHECK(e.settled("edit.redo").ok && e.on_disk("audio/SoundGroup.soundgroup.json") && e.id("audio/SoundGroup.soundgroup.json") == sg_id);
    // UI Document from + menu at root creates markup, stylesheet in ui/ and entity
    JAGE_CHECK(e.s.run("asset.view", obj({{"folder", j::Value("")}})).ok);
    e.frames(2);
    e.press(e.find("assets-create"));
    e.press(e.find("assets-new-ui-document"));
    e.press(e.find("ui-create"));
    JAGE_CHECK(e.on_disk("ui/Hud.xml") && e.on_disk("ui/Hud.uss") && e.s.active() != nullptr && e.s.active()->doc->find_name("Hud") != nullptr);
}

// material.new, volume.new and audio.group.new validate names, folders, links, shaders and play mode, classify for MCP and work without an open scene or from the CLI.
JAGE_TEST(project_window, asset_create_commands_validate_undo_and_work_from_cli) {
    for (const char* tool : {"material.new", "volume.new", "audio.group.new"}) {
        JAGE_CHECK(ed::find_editor_command(tool) != nullptr);
        JAGE_CHECK(ed::channel_class(tool) == ed::ChannelClass::Checked);
    }
    for (const char* query : {"New Material", "New Volume Profile", "New Sound Group"}) {
        const auto hits = ed::palette_search(query, 8);
        JAGE_CHECK(!hits.empty() && hits.front().command->title == query);
    }
    const jage::test::TempDir dir("pw-create-cmd", false);
    const jage::test::TempDir outside("pw-create-out", false);
    JAGE_CHECK(p::create_directories(outside.path()));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "create-cmd", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error));
    // works without an open scene and undoes/redoes through the project undo stack
    JAGE_CHECK(s.active() == nullptr);
    const ed::CommandResult m1 = s.run("material.new", obj({{"name", j::Value("Metal")}, {"shader", j::Value("Unlit")}}));
    JAGE_CHECK(m1.ok && m1.value.find("path") != nullptr && m1.value.find("path")->as_string() == "materials/Metal.material.json");
    JAGE_CHECK(m1.value.find("id") != nullptr && !m1.value.find("id")->as_string().empty());
    JAGE_CHECK(s.run("edit.undo").ok && !p::exists(p::join(dir.path(), "assets/materials/Metal.material.json")));
    JAGE_CHECK(s.run("edit.redo").ok && p::exists(p::join(dir.path(), "assets/materials/Metal.material.json")));
    // case-insensitive collision, bad names, unknown shader and path escapes are refused
    JAGE_CHECK(!s.run("material.new", obj({{"name", j::Value("metal")}})).ok);
    JAGE_CHECK(!s.run("material.new", obj({{"name", j::Value("Bad/Name")}})).ok);
    JAGE_CHECK(!s.run("material.new", obj({{"name", j::Value("CON")}})).ok);
    JAGE_CHECK(!s.run("material.new", obj({{"name", j::Value("Ghost")}, {"shader", j::Value("NoSuchShader")}})).ok);
    JAGE_CHECK(!p::exists(p::join(dir.path(), "assets/materials/Ghost.material.json")));
    const bool linked = p::create_directory_link(outside.path(), p::join(dir.path(), "assets/escape"));
    for (const char* cmd : {"material.new", "volume.new", "audio.group.new"}) {
        for (const char* bad_folder : {"../out", "/tmp/jage-abs", "a/../../out"})
            JAGE_CHECK(!s.run(cmd, obj({{"name", j::Value("Bad")}, {"folder", j::Value(bad_folder)}})).ok);
        if (linked) JAGE_CHECK(!s.run(cmd, obj({{"name", j::Value("Bad")}, {"folder", j::Value("escape")}})).ok);
    }
    // bus validation: unknown bus refused, mixer-defined bus accepted
    JAGE_CHECK(!s.run("audio.group.new", obj({{"name", j::Value("BadBus")}, {"bus", j::Value("no_such_bus")}})).ok);
    JAGE_CHECK(!p::exists(p::join(dir.path(), "assets/audio/BadBus.soundgroup.json")));
    JAGE_CHECK(p::create_directories(p::join(dir.path(), "assets/audio")));
    JAGE_CHECK(p::write_text(p::join(dir.path(), "assets/audio/main.mixer.json"), R"({"buses": [{"id": "sfx", "parent": "master", "volume": 1.0}]})"));
    // bus and group_id parameters on audio.group.new
    const ed::CommandResult sg = s.run("audio.group.new", obj({{"name", j::Value("Steps")}, {"bus", j::Value("sfx")}, {"id", j::Value("footsteps.grass")}}));
    JAGE_CHECK(sg.ok && sg.value.find("path") != nullptr && sg.value.find("path")->as_string() == "audio/Steps.soundgroup.json" && sg.value.find("group_id") != nullptr && sg.value.find("group_id")->as_string() == "footsteps.grass");
    {
        std::string text;
        j::Value doc;
        j::ParseError pe;
        jage::audio::SoundGroupDesc g;
        JAGE_CHECK(p::read_text(p::join(dir.path(), "assets/audio/Steps.soundgroup.json"), text));
        JAGE_CHECK(j::parse(text, doc, pe) && jage::audio::group_from_json(doc, dir.path(), {}, g, error) && g.id == "footsteps.grass" && g.params.bus == "sfx");
    }
    // colliding sound group id across folders or on a running audio engine is refused without touching files or the live group
    JAGE_CHECK(p::create_directories(p::join(dir.path(), "assets/audio/sfx")));
    JAGE_CHECK(p::write_text(p::join(dir.path(), "assets/audio/sfx/Footsteps.soundgroup.json"), R"({"id": "Footsteps", "bus": "sfx", "variations": []})"));
    const auto count_soundgroups = [&]() {
        std::size_t n = 0;
        std::vector<p::FileInfo> top, sub;
        if (p::list_directory(p::join(dir.path(), "assets/audio"), top))
            for (const p::FileInfo& f : top) if (!f.directory && f.name.ends_with(".soundgroup.json")) ++n;
        if (p::list_directory(p::join(dir.path(), "assets/audio/sfx"), sub))
            for (const p::FileInfo& f : sub) if (!f.directory && f.name.ends_with(".soundgroup.json")) ++n;
        return n;
    };
    const std::size_t before_files = count_soundgroups();
    JAGE_CHECK(!s.run("audio.group.new", obj({{"name", j::Value("Footsteps")}})).ok);
    JAGE_CHECK(!s.run("audio.group.new", obj({{"name", j::Value("OtherName")}, {"id", j::Value("Footsteps")}})).ok);
    JAGE_CHECK(count_soundgroups() == before_files && !p::exists(p::join(dir.path(), "assets/audio/Footsteps.soundgroup.json")));
    {
        struct StopAudio {
            bool started = false;
            ~StopAudio() { if (started) { jage::audio::engine().reset(); jage::audio::engine().stop(); } }
        } guard;
        jage::audio::EngineDesc ad;
        ad.device = "offline";
        if (!jage::audio::engine().running()) guard.started = jage::audio::engine().start(ad, error);
        JAGE_CHECK(jage::audio::engine().running());
        jage::audio::SoundGroupDesc live;
        live.id = "LiveHero";
        live.params.priority = 77;
        const jage::audio::GroupId live_id = jage::audio::engine().define_group(live);
        JAGE_CHECK(live_id != 0);
        JAGE_CHECK(!s.run("audio.group.new", obj({{"name", j::Value("LiveHero")}})).ok);
        JAGE_CHECK(count_soundgroups() == before_files && !p::exists(p::join(dir.path(), "assets/audio/LiveHero.soundgroup.json")));
        const jage::audio::SoundGroupDesc* kept = jage::audio::engine().group(live_id);
        JAGE_CHECK(kept != nullptr && kept->params.priority == 77);
        // creating, undoing and redoing a fresh group on a running engine works cleanly
        JAGE_CHECK(s.run("audio.group.new", obj({{"name", j::Value("FreshLive")}})).ok && p::exists(p::join(dir.path(), "assets/audio/FreshLive.soundgroup.json")));
        JAGE_CHECK(s.run("edit.undo").ok && !p::exists(p::join(dir.path(), "assets/audio/FreshLive.soundgroup.json")));
        JAGE_CHECK(s.run("edit.redo").ok && p::exists(p::join(dir.path(), "assets/audio/FreshLive.soundgroup.json")));
    }
    // default numbered names when omitted
    const ed::CommandResult v1 = s.run("volume.new");
    const ed::CommandResult v2 = s.run("volume.new");
    JAGE_CHECK(v1.ok && v1.value.find("path") != nullptr && v1.value.find("path")->as_string() == "volumes/VolumeProfile.volume.json");
    JAGE_CHECK(v2.ok && v2.value.find("path") != nullptr && v2.value.find("path")->as_string() == "volumes/VolumeProfile2.volume.json");
    s.shutdown();
    // CLI twin: jage edit material.new / volume.new / audio.group.new
    for (const auto& [cmd, arg, expected] : {
             std::tuple<const char*, const char*, const char*>{"material.new", "name=CliMat", "assets/materials/CliMat.material.json"},
             std::tuple<const char*, const char*, const char*>{"volume.new", "name=CliVol", "assets/volumes/CliVol.volume.json"},
             std::tuple<const char*, const char*, const char*>{"audio.group.new", "name=CliGroup", "assets/audio/CliGroup.soundgroup.json"}}) {
        p::ProcessResult r;
        const std::array<std::string_view, 5> cli_args{"edit", cmd, "--project", dir.path(), arg};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, cli_args, r) && r.exit_code == 0);
        JAGE_CHECK(p::exists(p::join(dir.path(), expected)));
    }
}
