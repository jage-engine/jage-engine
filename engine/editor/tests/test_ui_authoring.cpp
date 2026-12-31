#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/ui_authoring.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/panel_settings.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string read(const std::string& f) { std::string t; (void)p::read_text(f, t); return t; }

struct Project {
    jage::test::TempDir dir;
    explicit Project(const char* tag) : dir(tag, false) {
        std::string error;
        if (!jage::scene::Project::create(dir.path(), "uiauthoring", error)) std::printf("    %s\n", error.c_str());
    }
    [[nodiscard]] std::string asset(std::string_view path) const { return p::join(p::join(dir.path(), "assets"), path); }
};

bool open(ed::Session& s, const Project& pr) {
    s.autosave_enabled = false;
    std::string error;
    if (s.open_project(pr.dir.path(), error) && s.open_scene("main", error) != nullptr) return true;
    std::printf("    the project did not open: %s\n", error.c_str());
    return false;
}

std::string field_id(const ed::Session& s, const std::string& entity, const char* field) {
    const jage::scene::Entity* e = const_cast<ed::Session&>(s).active()->doc->find(jage::scene::LocalId::parse(entity));
    if (e == nullptr) return {};
    const auto c = e->components.find("UiDocument");
    const j::Value* v = c != e->components.end() ? c->second.find(field) : nullptr;
    return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
}

std::string id_at(ed::Session& s, const char* path) { const auto r = s.assets()->find_path(path); return r != nullptr ? r->id.str() : std::string(); }

// the starter's button, in the accent colour: present when the document draws
std::size_t accent_pixels(const std::vector<std::uint8_t>& rgba) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) n += rgba[i] > 80 && rgba[i] < 150 && rgba[i + 1] > 70 && rgba[i + 1] < 130 && rgba[i + 2] > 220 ? 1 : 0;
    return n;
}
// a click at the element's centre through the window document's pointer path, as a person's click arrives
void click(jage::ui::Document& doc, const jage::ui::Element& e) {
    jage::ui::PointerEvent ev;
    ev.x = e.box().world.x + e.box().world.width * 0.5f;
    ev.y = e.box().world.y + e.box().world.height * 0.5f;
    ev.button = jage::ui::PointerButton::Left;
    doc.pointer_move(ev);
    doc.pointer_down(ev);
    doc.pointer_up(ev);
}

// JAGE_UI_AUTHORING_STILLS names a folder: the flow's editor pictures are written there as PNG (evidence; nothing reads them)
void still(ed::EditorApp& app, const char* name) {
    const char* dir = std::getenv("JAGE_UI_AUTHORING_STILLS");
    if (dir == nullptr || *dir == 0) return;
    std::vector<std::uint8_t> pixels;
    std::string error;
    if (!app.screenshot(pixels, error)) { std::printf("    still %s: %s\n", name, error.c_str()); return; }
    jage::assets::Image img;
    img.width = app.main_window().width;
    img.height = app.main_window().height;
    img.pixels = std::move(pixels);
    const std::string file = p::join(dir, std::string(name) + ".png");
    if (p::write_file(file, jage::assets::encode_png(img))) std::printf("    wrote %s\n", file.c_str());
}
struct PanelView {
    std::unique_ptr<ed::Panel> panel;
    std::unique_ptr<jage::ui::Document> doc;
    void build(ed::Session& s) { doc = std::make_unique<jage::ui::Document>(); panel->build(s, doc->root()); panel->dirty = false; doc->set_size(900, 900); (void)doc->update(); }
    jage::ui::Element* find(std::string_view name) { return doc->root().find(name); }
    bool click(std::string_view name) { jage::ui::Element* e = find(name); if (e == nullptr || !e->on_click) return false; e->on_click(*e); return true; }
    bool type(std::string_view name, std::string_view text) { jage::ui::Element* e = find(name); if (e == nullptr || !e->on_text_changed) return false; e->set_text(text); e->on_text_changed(*e); return true; }
    bool create(ed::Session& s, std::string_view entry) { if (!click("assets-create")) return false; build(s); return click(entry); }
};

// the labels of the Project tab's folder tree in order, and the row a label names
void folder_labels(const jage::ui::Element& e, std::vector<const jage::ui::Element*>& out) {
    if (e.has_class("jage-row__name")) out.push_back(&e);
    for (std::size_t i = 0; i < e.child_count(); ++i) folder_labels(*e.child(i), out);
}
bool open_folder(PanelView& assets, ed::Session& s, std::string_view label) {
    std::vector<const jage::ui::Element*> labels;
    if (const jage::ui::Element* tree = assets.find("assets-folders")) folder_labels(*tree, labels);
    for (const jage::ui::Element* l : labels)
        if (l->text() == label && l->parent() != nullptr && l->parent()->on_click) { l->parent()->on_click(*l->parent()); assets.build(s); return true; }
    return false;
}
bool scan(ed::Session& s) { return s.run("asset.scan").ok; }
}  // namespace

// Bug: saving a sheet with a property the engine does not know said nothing in the Console until a screen used the sheet.
JAGE_TEST(ui_authoring, the_console_names_a_line_of_a_saved_sheet_that_has_no_effect) {
    Project pr("ui-import-console");
    JAGE_CHECK(p::create_directories(pr.asset("ui")) && p::write_text(pr.asset("ui/hud.uss"), ".title { font-size: 20px; }\n"));
    ed::Session s;
    JAGE_CHECK(open(s, pr) && scan(s));
    s.poll_assets();
    const auto said = [&] {
        int count = 0;
        for (const ed::ConsoleEntry& e : s.console())
            if (e.subsystem == "assets" && e.message.starts_with("ui/hud.uss")) {
                std::printf("    %s\n", e.message.c_str());
                JAGE_CHECK(e.severity == jage::core::Severity::Warning && e.message == "ui/hud.uss:2: unknown declaration text-glow: 3px");
                JAGE_CHECK(e.file.ends_with("assets/ui/hud.uss") && e.line == 2);  // where a double-click goes
                count += static_cast<int>(e.count);
            }
        return count;
    };
    JAGE_CHECK(said() == 0);
    JAGE_CHECK(p::write_text(pr.asset("ui/hud.uss"), ".title { font-size: 20px; }\n.score { text-glow: 3px; width: 40px; }\n") && scan(s));
    s.poll_assets();
    JAGE_CHECK(said() == 1);
}

JAGE_TEST(ui_authoring, ui_new_writes_both_files_adds_the_entity_and_undo_takes_all_back) {
    Project pr("ui-new");
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    const ed::CommandResult made = s.run("ui.new");
    if (!made.ok) std::printf("    ui.new: %s\n", made.error.c_str());
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    const std::string entity = made.value.find("entity")->as_string();
    JAGE_CHECK(made.value.find("name")->as_string() == "Hud" && made.value.find("markup")->as_string() == "ui/Hud.xml" && made.value.find("stylesheet")->as_string() == "ui/Hud.uss");
    JAGE_CHECK(read(pr.asset("ui/Hud.xml")).find("text=\"Hud\"") != std::string::npos && read(pr.asset("ui/Hud.uss")).find(".button") != std::string::npos);
    // the entity Hud carries a UiDocument naming both files, is selected, and the Game tab is asked to show
    const jage::scene::Entity* e = s.active()->doc->find(jage::scene::LocalId::parse(entity));
    JAGE_CHECK(e != nullptr && e->name == "Hud");
    const std::string markup = id_at(s, "ui/Hud.xml"), sheet = id_at(s, "ui/Hud.uss");
    JAGE_CHECK(!markup.empty() && field_id(s, entity, "markup") == markup && field_id(s, entity, "stylesheet") == sheet);
    JAGE_CHECK(s.primary().str() == entity && s.window_request == "show:game");
    // the next takes the next free name; a taken name and a path are refused, and nothing is written for them
    const ed::CommandResult second = s.run("ui.new");
    JAGE_CHECK(second.ok && second.value.find("name")->as_string() == "Hud2" && p::exists(pr.asset("ui/Hud2.uss")));
    JAGE_CHECK(!s.run("ui.new", obj({{"name", j::Value("Hud")}})).ok && !s.run("ui.new", obj({{"name", j::Value("../x")}})).ok);
    JAGE_CHECK(!s.run("ui.new", obj({{"name", j::Value("Menu")}, {"folder", j::Value("../outside")}})).ok && !p::exists(p::join(pr.dir.path(), "outside")));
    const std::size_t entities = s.active()->doc->entity_count();
    // one undo step each: entity and files go, the folder the first one made goes with the last file
    JAGE_CHECK(s.undo().ok && !p::exists(pr.asset("ui/Hud2.xml")) && !p::exists(pr.asset("ui/Hud2.uss")) && p::exists(pr.asset("ui/Hud.xml")));
    JAGE_CHECK(s.undo().ok && !p::exists(pr.asset("ui/Hud.xml")) && !p::exists(pr.asset("ui/Hud.uss")) && !p::exists(pr.asset("ui")));
    JAGE_CHECK(s.active()->doc->entity_count() == entities - 2 && s.active()->doc->find(jage::scene::LocalId::parse(entity)) == nullptr);
    // redo writes the files back under the ids the component names
    JAGE_CHECK(s.redo().ok && p::exists(pr.asset("ui/Hud.xml")) && id_at(s, "ui/Hud.xml") == markup && field_id(s, entity, "markup") == markup);
    s.shutdown();
}

JAGE_TEST(ui_authoring, undo_leaves_a_file_that_was_edited_since) {
    Project pr("ui-new-edited");
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    JAGE_CHECK(s.run("ui.new", obj({{"name", j::Value("Menu")}})).ok);
    const std::string edited = read(pr.asset("ui/Menu.uss")) + ".mine { color: #ff0000; }\n";
    JAGE_CHECK(p::write_text(pr.asset("ui/Menu.uss"), edited));
    const std::size_t lines = s.console().size();
    JAGE_CHECK(s.undo().ok);
    // the untouched markup goes; the edited sheet stays as it is, and the console says so once
    JAGE_CHECK(!p::exists(pr.asset("ui/Menu.xml")) && read(pr.asset("ui/Menu.uss")) == edited);
    std::size_t kept = 0;
    for (std::size_t i = lines; i < s.console().size(); ++i) kept += s.console()[i].message.find("undo keeps assets/ui/Menu.uss") != std::string::npos ? 1 : 0;
    JAGE_CHECK(kept == 1);
    // redo writes no file over the kept one
    JAGE_CHECK(s.redo().ok && read(pr.asset("ui/Menu.uss")) == edited && p::exists(pr.asset("ui/Menu.xml")));
    s.shutdown();
}

JAGE_TEST(ui_authoring, cli_twin_creates_lists_and_dumps) {
    Project pr("ui-cli");
    const std::string& root = pr.dir.path();
    p::ProcessResult res;
    const std::string_view made[] = {"edit", "ui.new", "--project", root, "--scene", "main", "name=Menu"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, made, res) && res.exit_code == 0);
    JAGE_CHECK(p::exists(pr.asset("ui/Menu.xml")) && p::exists(pr.asset("ui/Menu.uss")));
    std::string entity;
    {
        ed::Session s;
        JAGE_CHECK(open(s, pr));
        if (s.active() == nullptr) return;
        const jage::scene::Entity* menu = s.active()->doc->find_name("Menu");
        JAGE_CHECK(menu != nullptr && menu->components.contains("UiDocument"));
        if (menu == nullptr) return;
        entity = menu->id.str();
        JAGE_CHECK(field_id(s, entity, "markup") == id_at(s, "ui/Menu.xml"));
        // ui.open finds the file the field names and opens it as script.open does
        s.ide = "system";
        const ed::CommandResult opened = s.run("ui.open", obj({{"entity", j::Value(entity)}, {"which", j::Value("stylesheet")}, {"dry_run", j::Value(true)}}));
        JAGE_CHECK(opened.ok && opened.value.find("path")->as_string() == "ui/Menu.uss" && opened.value.find("ide")->as_string() == "system");
        JAGE_CHECK(!s.run("ui.open", obj({{"entity", j::Value(entity)}, {"which", j::Value("panel_settings")}, {"dry_run", j::Value(true)}})).ok);
        // ui.show finds the object from the file its fields name
        for (const char* file : {"ui/Menu.xml", "assets/ui/Menu.uss"}) {
            s.select({});
            s.window_request.clear();
            const ed::CommandResult shown = s.run("ui.show", obj({{"path", j::Value(file)}}));
            JAGE_CHECK(shown.ok && shown.value.find("entity")->as_string() == entity && s.primary() == menu->id && s.window_request == "show:game");
            JAGE_CHECK(s.undo().ok && s.selection().empty());
        }
        JAGE_CHECK(p::write_text(pr.asset("ui/alone.xml"), "<UI/>\n") && s.run("asset.scan").ok);
        const ed::CommandResult alone = s.run("ui.show", obj({{"path", j::Value("ui/alone.xml")}}));
        JAGE_CHECK(!alone.ok && alone.error.find("no UiDocument in this scene uses assets/ui/alone.xml") != std::string::npos);
        s.shutdown();
    }
    const std::string_view sheet[] = {"edit", "ui.stylesheet.new", "--project", root, "name=Extra"};
    const std::string_view panel[] = {"edit", "ui.panel.new", "--project", root, "name=Phone"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, sheet, res) && res.exit_code == 0 && p::exists(pr.asset("ui/Extra.uss")));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, panel, res) && res.exit_code == 0);
    // the command line types name=123 as a number: it is the name 123 all the same
    const std::string_view digits[] = {"edit", "ui.stylesheet.new", "--project", root, "name=123"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, digits, res) && res.exit_code == 0 && p::exists(pr.asset("ui/123.uss")));
    jage::ui::PanelSettingsFile settings;
    std::string error;
    JAGE_CHECK(jage::ui::read_panel_settings(read(pr.asset("ui/Phone.panel.json")), settings, error) && settings.scaling.mode == jage::ui::PanelScaleMode::ScaleWithScreenSize && settings.scaling.reference_width == 1280);
    // every ui command has its MCP class
    for (const char* tool : {"ui.new", "ui.stylesheet.new", "ui.panel.new", "ui.open", "ui.show", "ui.documents", "ui.dump", "ui.reload"}) JAGE_CHECK(ed::channel_class(tool) != ed::ChannelClass::None);
    JAGE_CHECK(ed::channel_class("ui.open") == ed::ChannelClass::Full && ed::channel_class("ui.new") == ed::ChannelClass::Checked);
    if (!jage::test::require_native_backend("the live UI documents")) return;
    // the live documents and a layout come from a frame of the Game View in the CLI's process
    const std::string_view listed[] = {"edit", "ui.documents", "--project", root, "--scene", "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, listed, res) && res.exit_code == 0);
    std::printf("    ui.documents: %.300s\n", res.stdout_text.c_str());
    JAGE_CHECK(res.stdout_text.find("\"markup\": \"ui/Menu.xml\"") != std::string::npos && res.stdout_text.find("\"entity\": \"" + entity + "\"") != std::string::npos);
    const std::string entity_arg = "entity=" + entity;
    const std::string_view dumped[] = {"edit", "ui.dump", "--project", root, "--scene", "main", entity_arg};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, dumped, res) && res.exit_code == 0 && res.stdout_text.find("title") != std::string::npos && res.stdout_text.find("start") != std::string::npos);
    const std::string_view reloaded[] = {"edit", "ui.reload", "--project", root, "--scene", "main", entity_arg};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, reloaded, res) && res.exit_code == 0 && res.stdout_text.find("\"reloaded\": 1") != std::string::npos);
}

JAGE_TEST(ui_authoring, an_inspector_edit_shows_in_the_game_view_without_play) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("ui-inspector");
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    JAGE_CHECK(app->init(error) && app->open_project(pr.dir.path(), error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    app->set_size(1280, 800);
    const std::uint64_t warnings = jage::core::diagnostic_counts().warning;
    const ed::CommandResult made = s.run("ui.new");
    JAGE_CHECK(made.ok && app->frame(0.016f) && app->frame(0.016f));
    if (!made.ok) return;
    // the Inspector's look at the new document makes none before the Game view's frame binds the project: no unresolved warning
    JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings);
    ed::GameView& v = ed::game_view(s);
    // ui.new showed the Game tab: Edit Mode draws the new document without Play
    JAGE_CHECK(v.visible() && !s.playing() && v.host() != nullptr);
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(v.render_now(error, &rgba, &w, &h));
    const std::size_t shown = accent_pixels(rgba);
    std::printf("    the starter's button: %zu pixels of %ux%u\n", shown, w, h);
    JAGE_CHECK(shown > 500);
    // the Inspector's visible toggle: the next editor frame redraws the Game view without the document, and with it again
    std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
    bool visible = true;
    const auto edit = [&]() -> double {
        jage::ui::Document doc;
        inspector->build(s, doc.root());
        jage::ui::Element* row = doc.root().find("field-UiDocument-visible");
        jage::ui::Element* toggle = row != nullptr && row->child_count() > 0 ? row->child(row->child_count() - 1) : nullptr;
        if (toggle == nullptr || !toggle->on_change) return 1e9;
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t renders = v.stats().renders;
        visible = !visible;
        toggle->set_checked(visible);
        toggle->on_change(*toggle);
        for (int i = 0; i < 30 && v.stats().renders == renders; ++i) (void)app->frame(0.016f);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::vector<std::uint8_t> now;
        std::uint32_t cw = 0, ch = 0;
        if (v.stats().renders == renders || !v.render_now(error, &now, &cw, &ch) || (accent_pixels(now) > 500) != visible) return 1e9;
        return ms;
    };
    JAGE_CHECK(jage::test::timing_bound("Inspector edit of a UiDocument to the Game view's changed frame", jage::test::Bound::AtMost, 300, "ms", edit));
    if (!visible) (void)edit();
    // the edit drew once; idle frames after it draw nothing (the idle contract of the Edit Mode view)
    for (int i = 0; i < 10; ++i) (void)app->frame(0.016f);
    const std::uint64_t idle = v.stats().renders;
    for (int i = 0; i < 5; ++i) (void)app->frame(0.016f);
    std::printf("    idle frames drew %llu times\n", static_cast<unsigned long long>(v.stats().renders - idle));
    JAGE_CHECK(v.stats().renders == idle);
    // the Inspector names the document's files and its issues
    jage::ui::Document doc;
    inspector->build(s, doc.root());
    JAGE_CHECK(doc.root().find("ui-open-markup") != nullptr && doc.root().find("ui-open-markup")->enabled() && doc.root().find("ui-open-stylesheet")->enabled());
    JAGE_CHECK(doc.root().find("ui-document-state") != nullptr && doc.root().find("ui-document-state")->text() == "no issues");
    // Interact opens the services' input in Edit Mode and keeps the idle contract: no input, no draw; off closes it again
    JAGE_CHECK(s.run("game.configure", obj({{"interact", j::Value(true)}})).ok && s.run("game.status").value.find("interact")->as_bool());
    for (int i = 0; i < 3; ++i) (void)app->frame(0.016f);
    const std::uint64_t before = v.stats().renders;
    for (int i = 0; i < 5; ++i) (void)app->frame(0.016f);
    JAGE_CHECK(v.stats().renders == before && !jage::scripting::bindings::input_closed());
    JAGE_CHECK(s.run("game.configure", obj({{"interact", j::Value(false)}})).ok && !s.run("game.status").value.find("interact")->as_bool());
    JAGE_CHECK(jage::scripting::bindings::input_closed());
    app.reset();
    s.shutdown();
}

// The Hierarchy's + is a menu; its UI Document entry opens the name row, whose Create makes the document the Game tab then shows.
JAGE_TEST(ui_authoring, the_hierarchy_menu_and_the_name_row_create_a_ui_document) {
    if (!jage::test::require_native_backend("the editor's picture")) return;
    Project pr("ui-menu");
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    JAGE_CHECK(app->init(error) && app->open_project(pr.dir.path(), error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    app->set_size(1600, 900);
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    JAGE_CHECK(frames(2));
    jage::ui::Document& doc = *app->main_window().doc;
    still(*app, "1-editor");
    jage::ui::Element* plus = doc.root().find("hierarchy-create");
    JAGE_CHECK(plus != nullptr);
    if (plus == nullptr) return;
    click(doc, *plus);
    JAGE_CHECK(frames(1));
    jage::ui::Element* entry = doc.root().find("menu-item-ui-document");
    JAGE_CHECK(entry != nullptr && doc.root().find("menu-item-object.create:cube") != nullptr);
    if (entry == nullptr) return;
    still(*app, "2-hierarchy-menu");
    click(doc, *entry);
    JAGE_CHECK(frames(1));
    jage::ui::Element* name = doc.root().find("ui-name");
    JAGE_CHECK(name != nullptr && name->text() == "Hud" && doc.root().find("ui-name-problem")->text() == "assets/ui/Hud.xml, assets/ui/Hud.uss");
    still(*app, "3-name-row");
    jage::ui::Element* create = doc.root().find("ui-create");
    JAGE_CHECK(create != nullptr && create->enabled());
    if (create == nullptr) return;
    click(doc, *create);
    JAGE_CHECK(frames(4));
    const jage::scene::Entity* hud = s.active()->doc->find_name("Hud");
    JAGE_CHECK(hud != nullptr && hud->components.contains("UiDocument") && p::exists(pr.asset("ui/Hud.uss")) && doc.root().find("ui-prompt") == nullptr);
    JAGE_CHECK(ed::game_view(s).visible() && ed::game_view(s).stats().renders > 0 && doc.root().find("ui-open-markup") != nullptr);
    still(*app, "4-created");
    app.reset();
    s.shutdown();
}

// Bug: Interact gave every key to the editor and the game at once: W switched the tool, Delete deleted the selection, search text
// reached the game. Keys and text are the documents' alone while it is on; Escape ends it and releases the hover.
JAGE_TEST(ui_authoring, interact_gives_keys_and_text_to_the_documents_alone) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("ui-interact");
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    JAGE_CHECK(app->init(error) && app->open_project(pr.dir.path(), error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    app->set_size(1280, 800);
    const ed::CommandResult made = s.run("ui.new");
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    JAGE_CHECK(made.ok && frames(3));
    if (!made.ok) return;
    const jage::scene::LocalId hud = jage::scene::LocalId::parse(made.value.find("entity")->as_string());
    ed::GameView& v = ed::game_view(s);
    const JageApi& api = jage::scripting::api();
    char typed[32] = {};
    const auto key = [&](const char* name, bool down) { return s.run("game.key", obj({{"key", j::Value(name)}, {"down", j::Value(down)}})).ok; };
    s.tool = "select";
    JAGE_CHECK(s.run("game.configure", obj({{"interact", j::Value(true)}})).ok && frames(2));
    // W reaches the game and leaves the tool alone
    JAGE_CHECK(key("W", true) && frames(1));
    JAGE_CHECK(api.input_key(api.input_key_named("W", 1), JAGE_INPUT_DOWN) != 0 && s.tool == "select");
    JAGE_CHECK(key("W", false) && frames(1));
    // Delete leaves the selected entity
    const std::size_t entities = s.active()->doc->entity_count();
    JAGE_CHECK(key("Delete", true) && frames(1) && key("Delete", false) && frames(1));
    JAGE_CHECK(s.active()->doc->entity_count() == entities && s.active()->doc->find(hud) != nullptr);
    // a focused editor field gets no text; the game does
    jage::ui::Document& doc = *app->main_window().doc;
    jage::ui::Element* search = doc.root().find("hierarchy-search");
    JAGE_CHECK(search != nullptr);
    if (search != nullptr) {
        doc.focus(search);
        JAGE_CHECK(s.run("game.text", obj({{"text", j::Value("abc")}})).ok && frames(1));
        const std::uint32_t game_text = api.input_text(typed, sizeof typed);
        search = doc.root().find("hierarchy-search");
        JAGE_CHECK(search != nullptr && search->text().empty() && game_text == 3);
        doc.focus(nullptr);
    }
    // the pointer over the starter's button hovers it and draws once; idle frames after it draw nothing
    const std::uint64_t live = ed::ui_document_of(s, hud);
    float bx = 0, by = 0;
    {
        const auto hold = jage::scripting::bindings::lock_services();
        jage::ui::Document* d = jage::scripting::bindings::ui_document(live);
        const jage::ui::Element* start = d != nullptr ? d->root().find("start") : nullptr;
        JAGE_CHECK(start != nullptr);
        if (start != nullptr) { bx = start->box().world.x + start->box().world.width * 0.5f; by = start->box().world.y + start->box().world.height * 0.5f; }
    }
    const std::uint64_t idle = v.stats().renders;
    JAGE_CHECK(s.run("game.pointer", obj({{"x", j::Value(static_cast<double>(bx))}, {"y", j::Value(static_cast<double>(by))}, {"state", j::Value("move")}})).ok && frames(2));
    JAGE_CHECK(v.stats().renders > idle);
    const auto hovered = [&]() -> std::string {
        const auto hold = jage::scripting::bindings::lock_services();
        jage::ui::Document* d = jage::scripting::bindings::ui_document(live);
        return d != nullptr && d->hovered() != nullptr ? d->hovered()->name() : std::string();
    };
    JAGE_CHECK(hovered() == "start");
    JAGE_CHECK(frames(6));
    const std::uint64_t settled = v.stats().renders;
    JAGE_CHECK(frames(5));
    std::printf("    idle frames after the hover drew %llu times\n", static_cast<unsigned long long>(v.stats().renders - settled));
    JAGE_CHECK(v.stats().renders == settled);
    // Escape ends Interact, releases the hover and reaches no editor shortcut
    JAGE_CHECK(key("Escape", true) && frames(1) && key("Escape", false) && frames(1));
    JAGE_CHECK(!v.interact() && hovered().empty() && s.primary() == hud && jage::scripting::bindings::input_closed());
    app.reset();
    s.shutdown();
}

// Bug: the Project tab's Create did nothing in a folder with a space, a dot or an umlaut, and a refusal was never shown.
JAGE_TEST(ui_authoring, the_project_tab_creates_in_folders_with_spaces_dots_and_umlauts) {
    Project pr("ui-folders");
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    JAGE_CHECK(p::create_directories(pr.asset("My Folder")) && p::write_text(pr.asset("My Folder/keep.uss"), ".a { color: #fff; }\n"));
    JAGE_CHECK(p::create_directories(pr.asset("Menüs.v2")) && p::write_text(pr.asset("Menüs.v2/keep.uss"), ".a { color: #fff; }\n"));
    JAGE_CHECK(scan(s));
    PanelView assets{ed::make_panel("assets"), nullptr};
    assets.build(s);
    // Style Sheet in "My Folder", UI Document and Panel Settings in "Menüs.v2"
    JAGE_CHECK(open_folder(assets, s, "My Folder") && assets.create(s, "assets-new-stylesheet"));
    assets.build(s);
    JAGE_CHECK(assets.find("ui-create") != nullptr && assets.find("ui-create")->enabled() && assets.click("ui-create") && p::exists(pr.asset("My Folder/Styles.uss")));
    assets.build(s);
    JAGE_CHECK(open_folder(assets, s, "Menüs.v2") && assets.create(s, "assets-new-ui-document"));
    assets.build(s);
    JAGE_CHECK(assets.click("ui-create") && p::exists(pr.asset("Menüs.v2/Hud.xml")) && p::exists(pr.asset("Menüs.v2/Hud.uss")));
    assets.build(s);
    JAGE_CHECK(open_folder(assets, s, "Menüs.v2") && assets.create(s, "assets-new-panel-settings"));
    assets.build(s);
    JAGE_CHECK(assets.click("ui-create") && p::exists(pr.asset("Menüs.v2/Panel.panel.json")));
    // a refused name names its whole character, in valid UTF-8, and Create stays off
    assets.build(s);
    JAGE_CHECK(open_folder(assets, s, "My Folder") && assets.create(s, "assets-new-stylesheet"));
    assets.build(s);
    JAGE_CHECK(assets.type("ui-name", "Menü"));
    assets.build(s);
    const std::string refused = assets.find("ui-name-problem") != nullptr ? assets.find("ui-name-problem")->text() : std::string();
    std::printf("    refused: %s\n", refused.c_str());
    JAGE_CHECK(refused.find("'ü'") != std::string::npos && jage::core::valid_utf8(refused) && !assets.find("ui-create")->enabled());
    // a refusal of the command itself shows in the row and on the console
    JAGE_CHECK(assets.type("ui-name", "Late"));
    assets.build(s);
    JAGE_CHECK(p::write_text(pr.asset("My Folder/Late.uss"), ".late {}\n"));
    const std::size_t lines = s.console().size();
    JAGE_CHECK(assets.click("ui-create"));
    assets.build(s);
    JAGE_CHECK(assets.find("ui-name-problem") != nullptr && assets.find("ui-name-problem")->text().find("Late.uss exists") != std::string::npos);
    bool logged = false;
    for (std::size_t i = lines; i < s.console().size(); ++i) logged = logged || s.console()[i].message.find("ui.stylesheet.new refused: assets/My Folder/Late.uss exists") != std::string::npos;
    JAGE_CHECK(logged);
    s.shutdown();
}

// Bug: a create followed a link out of the project and answered success with an empty id; an absolute folder was re-rooted.
JAGE_TEST(ui_authoring, every_writer_refuses_a_folder_that_leaves_the_project) {
    Project pr("ui-leave");
    const jage::test::TempDir outside("ui-leave-outside", false);
    JAGE_CHECK(p::create_directories(outside.path()));
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    const bool linked = p::create_directory_link(outside.path(), pr.asset("link"));
    if (!linked) std::printf("    no directory link on this system: the link cases are left out\n");
    for (const char* command : {"ui.new", "ui.stylesheet.new", "ui.panel.new"}) {
        std::vector<std::string> folders = {"../out", "/tmp/jage-ui-abs", "a/../../out"};
        if (linked) folders.emplace_back("link");
        for (const std::string& folder : folders) {
            const ed::CommandResult r = s.run(command, obj({{"name", j::Value("Esc")}, {"folder", j::Value(folder)}}));
            std::printf("    %s folder=%s: %s\n", command, folder.c_str(), r.ok ? "written" : r.error.c_str());
            JAGE_CHECK(!r.ok && !r.error.empty());
        }
    }
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(outside.path(), left) && left.empty() && !p::exists(pr.asset("tmp")));
    s.shutdown();
}

// Bug: the Project tab listed Scripts between Assets and Assets' folders, so they read as Scripts' children.
JAGE_TEST(ui_authoring, the_project_tab_lists_scripts_after_the_assets_folders) {
    Project pr("ui-tree");
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    JAGE_CHECK(s.run("ui.stylesheet.new", obj({{"name", j::Value("Base")}})).ok);
    PanelView assets{ed::make_panel("assets"), nullptr};
    assets.build(s);
    std::vector<const jage::ui::Element*> labels;
    if (const jage::ui::Element* tree = assets.find("assets-folders")) folder_labels(*tree, labels);
    std::string order;
    for (const jage::ui::Element* l : labels) order += (order.empty() ? "" : ",") + l->text();
    std::printf("    folders: %s\n", order.c_str());
    JAGE_CHECK(order.starts_with("All Assets,Assets,") && order.ends_with(",Scripts") && order.find(",ui,") != std::string::npos);
    s.shutdown();
}

// Bug: ui.documents answered the state of the last drawn frame while the Game tab stood behind another tab.
JAGE_TEST(ui_authoring, ui_documents_answers_the_current_state_with_the_game_tab_hidden) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("ui-hidden");
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    JAGE_CHECK(app->init(error) && app->open_project(pr.dir.path(), error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    app->set_size(1280, 800);
    const ed::CommandResult made = s.run("ui.new");
    JAGE_CHECK(made.ok && app->frame(0.016f) && app->frame(0.016f));
    if (!made.ok) return;
    const std::string entity = made.value.find("entity")->as_string();
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app->frame(0.016f) && app->frame(0.016f));
    JAGE_CHECK(!ed::game_view(s).visible() && ed::game_view(s).host() != nullptr);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(entity)}, {"type", j::Value("UiDocument")}, {"field", j::Value("visible")}, {"value", j::Value(false)}})).ok);
    const ed::CommandResult listed = s.run("ui.documents");
    const j::Value* docs = listed.ok ? listed.value.find("documents") : nullptr;
    JAGE_CHECK(docs != nullptr && docs->as_array().size() == 1 && !docs->as_array()[0].find("visible")->as_bool());
    // a document made since stands for ui.dump as well
    const ed::CommandResult second = s.run("ui.new", obj({{"name", j::Value("Pause")}}));
    JAGE_CHECK(second.ok && s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    JAGE_CHECK(second.ok && s.run("ui.dump", obj({{"entity", second.value.find("entity")->as_string()}})).ok);
    app.reset();
    s.shutdown();
}

// Bug: an issue of a <Style src> sheet named the sheet as the markup wrote it, so a click on it opened nothing.
JAGE_TEST(ui_authoring, an_issue_names_the_file_below_assets_it_is_in) {
    if (!jage::test::require_native_backend("the live UI documents")) return;
    Project pr("ui-issues");
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    const ed::CommandResult made = s.run("ui.new", obj({{"name", j::Value("Menu")}}));
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    std::string markup = read(pr.asset("ui/Menu.xml"));
    markup.insert(markup.find('\n') + 1, "  <Style src=\"Broken.uss\"/>\n");
    JAGE_CHECK(p::write_text(pr.asset("ui/Menu.xml"), markup) && p::write_text(pr.asset("ui/Broken.uss"), ".x { color: #fff; } trailing\n") && scan(s));
    JAGE_CHECK(s.run("ui.reload").ok);
    const std::vector<std::string> issues = ed::ui_document_issues(ed::ui_document_of(s, jage::scene::LocalId::parse(made.value.find("entity")->as_string())));
    for (const std::string& i : issues) std::printf("    issue: %s\n", i.c_str());
    bool named = false;
    for (const std::string& i : issues) named = named || i.starts_with("ui/Broken.uss:");
    std::string full, error;
    JAGE_CHECK(named && s.assets()->file("ui/Broken.uss", full, error));
    s.shutdown();
}

// A style sheet leads to the object that shows it also where the markup or a theme names it: the live documents know, and no file is read for a menu's row.
JAGE_TEST(ui_authoring, a_sheet_of_the_markup_or_of_a_theme_leads_to_its_object) {
    if (!jage::test::require_native_backend("the live UI documents")) return;
    Project pr("ui-show");
    ed::Session s;
    JAGE_CHECK(open(s, pr));
    if (s.active() == nullptr) return;
    const ed::CommandResult made = s.run("ui.new", obj({{"name", j::Value("Menu")}}));
    JAGE_CHECK(made.ok && s.run("ui.panel.new", obj({{"name", j::Value("Phone")}})).ok);
    if (!made.ok) return;
    const std::string entity = made.value.find("entity")->as_string();
    std::string markup = read(pr.asset("ui/Menu.xml"));
    markup.insert(markup.find('\n') + 1, "  <Style src=\"named.uss\"/>\n");
    for (const auto& [file, text] : {std::pair<const char*, std::string>{"ui/Menu.xml", markup}, {"ui/named.uss", ".a { color: red; }\n"}, {"ui/skin.uss", ".b { color: red; }\n"}, {"ui/alone.uss", ".c { color: red; }\n"},
                                     {"ui/theme.json", "{\"format\": \"jage-ui-theme\", \"version\": 1, \"stylesheets\": [\"ui/skin.uss\"]}\n"}})
        JAGE_CHECK(p::write_text(pr.asset(file), text));
    JAGE_CHECK(scan(s));
    j::Value panel;
    j::ParseError perr;
    JAGE_CHECK(j::parse(read(pr.asset("ui/Phone.panel.json")), panel, perr));
    panel.set("theme", j::Value(id_at(s, "ui/theme.json")));
    JAGE_CHECK(p::write_text(pr.asset("ui/Phone.panel.json"), j::write(panel) + "\n") && scan(s));
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(entity)}, {"type", j::Value("UiDocument")}, {"field", j::Value("panel_settings")}, {"value", j::Value(id_at(s, "ui/Phone.panel.json"))}})).ok);
    std::string why;
    bool unsure = false;
    JAGE_CHECK(!ed::ui_document_using(s, "ui/named.uss", why, unsure).valid() && unsure);  // no frame of the Game view yet
    for (const char* file : {"ui/named.uss", "ui/skin.uss"}) {
        s.select({});
        const ed::CommandResult shown = s.run("ui.show", obj({{"path", j::Value(file)}}));
        if (!shown.ok) std::printf("    %s\n", shown.error.c_str());
        JAGE_CHECK(shown.ok && shown.value.find("entity")->as_string() == entity && s.window_request == "show:game");
        JAGE_CHECK(ed::ui_document_using(s, file, why, unsure).str() == entity && !unsure);
    }
    const ed::CommandResult alone = s.run("ui.show", obj({{"path", j::Value("ui/alone.uss")}}));
    JAGE_CHECK(!alone.ok && alone.error == "no UiDocument in this scene uses assets/ui/alone.uss");
    s.shutdown();
}
