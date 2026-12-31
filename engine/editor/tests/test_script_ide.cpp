// Code editors: discovery at install locations without PATH, the launch with the project, detached start, script names, the panels.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/console.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string read(const std::string& f) { std::string t; (void)p::read_text(f, t); return t; }

// an empty program file at `path`: enough for discovery, which looks for the file
bool place(const std::string& path) { return p::create_directories(std::string(p::parent_path(path))) && p::write_text(path, "") && p::set_executable(path); }

// the stand-in editor copied to `path`, so the launch runs it from the editor's install location
bool place_standin(const std::string& path) {
    std::vector<std::uint8_t> bytes;
    return p::read_file(JAGE_STANDIN_IDE, bytes) && p::create_directories(std::string(p::parent_path(path))) && p::write_file(path, bytes) && p::set_executable(path);
}
std::string standin_stem(std::string path) { if (path.ends_with(".exe")) path.resize(path.size() - 4); return path; }

// the stand-in's argument file once it holds `lines` lines, empty after 60 s
std::string wait_args(const std::string& stem, std::size_t lines) {
    for (int i = 0; i < 600; ++i) {
        const std::string t = read(stem + ".args");
        if (static_cast<std::size_t>(std::count(t.begin(), t.end(), '\n')) >= lines) return t;
        p::sleep_ns(100'000'000);
    }
    return {};
}

std::string line_of(const std::string& text, std::size_t n) {
    std::size_t at = 0;
    for (std::size_t i = 0; i < n; ++i) {
        at = text.find('\n', at);
        if (at == std::string::npos) return {};
        ++at;
    }
    return at >= text.size() ? std::string() : text.substr(at, text.find('\n', at) - at);
}

struct PanelView {
    std::unique_ptr<ed::Panel> panel;
    std::unique_ptr<jage::ui::Document> doc;
    void build(ed::Session& s) { doc = std::make_unique<jage::ui::Document>(); panel->build(s, doc->root()); panel->dirty = false; doc->set_size(900, 900); (void)doc->update(); }
    jage::ui::Element* find(std::string_view name) { return doc->root().find(name); }
    bool click(std::string_view name) { jage::ui::Element* e = find(name); if (e == nullptr || !e->on_click) return false; e->on_click(*e); return true; }
    bool type(std::string_view name, std::string_view text) { jage::ui::Element* e = find(name); if (e == nullptr || !e->on_text_changed) return false; e->set_text(text); e->on_text_changed(*e); return true; }
};
}  // namespace

// Bug: open_in_ide ran `code` from PATH only, which an editor started from a launcher does not have, and no other editor was found.
JAGE_TEST(script_ide, code_editors_are_found_at_their_install_locations_without_path) {
    const jage::test::TempDir dir("ide-discovery");
    ed::IdeSearch where;
    where.roots = {p::join(dir.path(), "apps")};
    where.opener = p::join(dir.path(), "opener");
    const std::string vscode = ed::ide_candidates(where, "vscode").front(), rider = ed::ide_candidates(where, "rider").front();
    JAGE_CHECK(place(vscode) && place(rider));
    const std::vector<ed::IdeInstall> found = ed::find_ides(where);
    JAGE_CHECK(found.size() == 2 && found[0].id == "vscode" && found[0].program == vscode && found[1].id == "rider" && found[1].program == rider);
    const std::string project = p::join(dir.path(), "game"), csproj = p::join(project, "source/Game.csproj"), file = p::join(project, "source/Mover.cs");
    ed::IdeLaunch l;
    std::string error;
    // VS Code opens the project folder and the file at its line; Rider the game's project and the file
    JAGE_CHECK(ed::ide_launch("auto", where, project, csproj, file, 12, l, error) && l.ide == "vscode" && l.program == vscode);
    JAGE_CHECK((l.args == std::vector<std::string>{project, "--goto", file + ":12"}));
    JAGE_CHECK(ed::ide_launch("rider", where, project, csproj, file, 12, l, error) && l.program == rider && (l.args == std::vector<std::string>{csproj, "--line", "12", file}));
    JAGE_CHECK(!ed::ide_launch("cursor", where, project, csproj, file, 1, l, error) && error.starts_with("Cursor is not installed"));
    JAGE_CHECK(!ed::ide_launch("notepad", where, project, csproj, file, 1, l, error));
    where.env_choice = "rider";
    JAGE_CHECK(ed::ide_launch("auto", where, project, csproj, file, 3, l, error) && l.ide == "rider");
    JAGE_CHECK(ed::ide_launch("system", where, project, csproj, file, 3, l, error) && l.program == where.opener && (l.args == std::vector<std::string>{file}));
    // none installed: auto hands the file to the system's app
    ed::IdeSearch none;
    none.opener = where.opener;
    JAGE_CHECK(ed::find_ides(none).empty() && ed::ide_launch("auto", none, project, csproj, file, 1, l, error) && l.ide == "system");
    // a PATH folder still counts, after the install locations
    ed::IdeSearch on_path;
    on_path.path = {p::join(dir.path(), "bin")};
    JAGE_CHECK(p::create_directories(on_path.path.front()));
    const std::string cursor = ed::ide_candidates(on_path, "cursor").front();
    JAGE_CHECK(place(cursor) && ed::ide_launch("auto", on_path, project, csproj, file, 1, l, error) && l.ide == "cursor" && l.program == cursor);
}

// Review: a relative PATH entry named the editor's working folder, and Visual Studio 2022's folder sorted above VS 2026's "18".
JAGE_TEST(script_ide, relative_path_entries_are_ignored_and_the_newest_version_folder_wins) {
    const jage::test::TempDir dir("ide-versions");
#if defined(_WIN32)
    const std::string value = ".;bin;" + dir.path() + ";node_modules/.bin";
#else
    const std::string value = ".:bin:" + dir.path() + ":node_modules/.bin";
#endif
    JAGE_CHECK((ed::search_path_folders(value) == std::vector<std::string>{dir.path()}));
    JAGE_CHECK(ed::newer_folder("18", "2022") && ed::newer_folder("2022", "2019") && !ed::newer_folder("2019", "18"));
    JAGE_CHECK(ed::newer_folder("JetBrains Rider 2025.10", "JetBrains Rider 2025.9") && !ed::newer_folder("JetBrains Rider 2025.2", "JetBrains Rider 2025.10"));
#if defined(_WIN32)
    ed::IdeSearch where;
    where.roots = {dir.path()};
    const std::string old_vs = p::join(dir.path(), "Microsoft Visual Studio/2022/Community/Common7/IDE/devenv.exe");
    const std::string new_vs = p::join(dir.path(), "Microsoft Visual Studio/18/Community/Common7/IDE/devenv.exe");
    JAGE_CHECK(place(old_vs) && place(new_vs));
    ed::IdeLaunch l;
    std::string error;
    JAGE_CHECK(ed::ide_launch("vs", where, "C:/game", "C:/game/source/Game.csproj", "C:/game/source/Mover.cs", 1, l, error) && l.program == new_vs);
    // the Visual Studio a first open started takes the second file itself
    const std::string root = p::join(dir.path(), "game");
    JAGE_CHECK(jage::scene::Project::create(root, "Reused", error) && p::remove_file(new_vs) && place_standin(new_vs));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    s.ide = "vs";
    s.ide_search = where;
    const std::string stem = standin_stem(new_vs);
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Mover")}})).ok && s.run("script.open", obj({{"file", j::Value("source/Mover.cs")}})).ok);
    JAGE_CHECK(line_of(wait_args(stem, 3), 1) == "/Command");
    JAGE_CHECK(p::remove_file(stem + ".args") && s.run("script.open", obj({{"file", j::Value("source/Mover.cs")}})).ok);
    JAGE_CHECK(line_of(wait_args(stem, 2), 0) == "/Edit");
    JAGE_CHECK(p::write_text(stem + ".gate", ""));
#endif
}

// Bug: the panel named every new script "New" + kind, so the second one failed with `exists`; script.new now takes the first free name.
JAGE_TEST(script_ide, new_scripts_take_the_first_free_name_and_names_are_checked) {
    const jage::test::TempDir dir("ide-names", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "names", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error));
    ed::CommandResult a = s.run("script.new", obj({{"kind", j::Value("cs")}}));
    const ed::CommandResult b = s.run("script.new", obj({{"kind", j::Value("cpp")}}));
    JAGE_CHECK(a.ok && a.value.find("name")->as_string() == "NewScript" && b.ok && b.value.find("name")->as_string() == "NewScript2");
    JAGE_CHECK(p::exists(p::join(dir.path(), "source/NewScript.cs")) && p::exists(p::join(dir.path(), "source/NewScript2.cpp")));
    // a new C# script says where its help is: the hover documentation and the manual's chapter
    JAGE_CHECK(read(p::join(dir.path(), "source/NewScript.cs")).find("Hover a Jage type or member for its documentation") != std::string::npos);
    JAGE_CHECK(ed::script_name_error("Mover").empty() && !ed::script_name_error("2Fast").empty() && ed::script_name_error("class").find("keyword") != std::string::npos);
    a = s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("struct")}}));
    JAGE_CHECK(!a.ok && a.error.find("keyword") != std::string::npos);
}

// Review: Entity, World, System or a second MoverSystem were accepted; a global type of that name breaks every other script.
JAGE_TEST(script_ide, a_script_name_that_clashes_with_an_engine_type_or_a_declared_type_is_refused) {
    const jage::test::TempDir dir("ide-clash", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "clash", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error));
    for (const char* engine : {"Entity", "World", "System", "Transform"}) {
        const ed::CommandResult r = s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value(engine)}}));
        JAGE_CHECK(!r.ok && r.error.find("is a type of JAGE Engine") != std::string::npos);
    }
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Mover")}})).ok);
    const ed::CommandResult twice = s.run("script.new", obj({{"kind", j::Value("cpp")}, {"name", j::Value("MoverSystem")}}));
    JAGE_CHECK(!twice.ok && twice.error.find("declares MoverSystem already") != std::string::npos);
    // a script in a subfolder counts, by its file and by what it declares
    const std::string sub = p::join(dir.path(), "source/ai");
    JAGE_CHECK(p::create_directories(sub) && p::write_text(p::join(sub, "Brain.cs"), "public sealed class Planner { }\n"));
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Brain")}})).error.find("exists") != std::string::npos);
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Planner")}})).error.find("declares Planner already") != std::string::npos);
    JAGE_CHECK((ed::declared_types("public struct A { } enum B { } class C<T> { } // classy") == std::vector<std::string>{"C", "A", "B"}));
}

// The editor waits for no code editor: script.open returns while the editor's program still runs, after the game's project files exist.
JAGE_TEST(script_ide, script_open_starts_the_editor_detached_with_the_project_and_the_file_at_its_line) {
    const jage::test::TempDir dir("ide-open", false);
    const std::string root = p::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Opened", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const std::string folder = s.project_folder();
    s.ide_search = ed::IdeSearch{};
    s.ide_search.roots = {p::join(dir.path(), "apps")};
    const std::string program = ed::ide_candidates(s.ide_search, "vscode").front(), stem = standin_stem(program);
    JAGE_CHECK(place_standin(program));
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Mover")}})).ok);
    const ed::CommandResult dry = s.run("script.open", obj({{"file", j::Value("source/Mover.cs")}, {"line", j::Value(7.0)}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(dry.ok && dry.value.find("ide")->as_string() == "vscode" && dry.value.find("program")->as_string() == program && !p::exists(stem + ".args"));
    JAGE_CHECK(!p::exists(p::join(folder, "source/Opened.csproj")) && !p::exists(p::join(folder, ".vscode")));
    // a file that is neither the project's nor a source file is no script.open target
    JAGE_CHECK(p::write_text(p::join(dir.path(), "outside.txt"), "x") && !s.run("script.open", obj({{"file", j::Value(p::join(dir.path(), "outside.txt"))}})).ok);
    JAGE_CHECK(p::create_directories(p::join(folder, ".vscode")) && p::write_text(p::join(folder, ".vscode/settings.json"), "{\"editor.tabSize\": 2}\n"));
    // a window writes the project's files on a job and starts the code editor behind them
    s.frame_loop = s.watch_in_background = true;
    ed::CommandResult r = s.run("script.open", obj({{"file", j::Value("source/Mover.cs")}, {"line", j::Value(7.0)}}));
    JAGE_CHECK(r.ok && r.later && !p::exists(stem + ".args"));
    const jage::test::HangDeadline deadline(120.0);
    for (bool over = !r.later; !over && deadline.open();) {
        s.tick(0);
        const auto later = r.later;
        if (ed::CommandResult out; later(s, out)) { r = std::move(out); over = true; }
    }
    s.frame_loop = s.watch_in_background = false;
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && r.value.find("pid") != nullptr);
    // the project files an IDE loads were written before the start
    JAGE_CHECK(p::exists(p::join(folder, "source/Opened.csproj")) && p::exists(p::join(folder, "Directory.Build.props")));
    // VS Code's language server gets the engine's .NET SDK first on its PATH; the user's own settings stay
    jage::scripting::Toolchain tc;
    if (jage::test::require_csharp(tc)) {
        j::Value settings, extensions;
        j::ParseError perr;
        JAGE_CHECK(j::parse(read(p::join(folder, ".vscode/settings.json")), settings, perr) && j::parse(read(p::join(folder, ".vscode/extensions.json")), extensions, perr));
        const j::Value* env = settings.find("dotnet.server.environmentVariables");
        JAGE_CHECK(env != nullptr && env->find("DOTNET_HOST_PATH")->as_string() == tc.dotnet && env->find("PATH")->as_string().starts_with(std::string(p::parent_path(tc.dotnet))));
        JAGE_CHECK(settings.find("editor.tabSize") != nullptr && read(p::join(folder, ".vscode/extensions.json")).find("ms-dotnettools.csdevkit") != std::string::npos);
    }
    const std::string started = wait_args(stem, 3);
    JAGE_CHECK(line_of(started, 0) == folder && line_of(started, 1) == "--goto" && line_of(started, 2) == p::join(folder, "source/Mover.cs") + ":7");
    // still held by its gate: script.open did not wait for it
    JAGE_CHECK(started.find("released") == std::string::npos);
    JAGE_CHECK(p::write_text(stem + ".gate", ""));
    JAGE_CHECK(line_of(wait_args(stem, 4), 3) == "released");
    // the user's choice is stored and a choice not installed is named
    const ed::CommandResult chosen = s.run("script.ide", obj({{"ide", j::Value("rider")}}));
    JAGE_CHECK(chosen.ok && s.ide == "rider" && chosen.value.find("refusal") != nullptr && chosen.value.find("installed")->as_array().size() == 1);
    JAGE_CHECK(!s.run("script.ide", obj({{"ide", j::Value("notepad")}})).ok && s.ide == "rider");
    JAGE_CHECK(s.run("script.ide", obj({{"ide", j::Value("auto")}})).ok && s.ide == "auto");
}

// Bug: without a code editor a script was handed to the system's opener, which has no program for .cs on a fresh machine: nothing opened and
// the console said it did. It opens in the system's text editor, and the console names the program and where the code editor is chosen.
JAGE_TEST(script_ide, a_script_opens_in_the_systems_text_editor_where_the_system_has_no_program_for_it) {
    const jage::test::TempDir dir("ide-text", false);
    const std::string root = p::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Opened", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    s.ide_search = ed::IdeSearch{};
    s.ide_search.opener = p::join(dir.path(), "opener");  // never started: nothing is there
    const std::string script = p::join(s.project_folder(), "source/Bob.cs"), data = p::join(s.project_folder(), "source/data.bin");
    JAGE_CHECK(p::create_directories(p::join(s.project_folder(), "source")) && p::write_text(script, "using Jage;\n") && p::write_text(data, std::string("a\0b", 3)));
    struct Opener {
        std::string asked;
        bool typed = false;
        Opener() {
            p::set_text_opener([this](const std::string& path, bool text_editor, std::string& program) {
                asked += (text_editor ? "editor " : "type ") + std::string(p::file_name(path)) + ";";
                program = text_editor ? "Notepad" : "Code";
                return text_editor || typed;
            });
        }
        ~Opener() { p::set_text_opener({}); }
        Opener(const Opener&) = delete;
        Opener& operator=(const Opener&) = delete;
    } opener;
    const auto said = [&s](std::string_view line) {
        const bool there = std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message == line; });
        if (!there) for (const ed::ConsoleEntry& e : s.console()) std::printf("    %s\n", e.message.c_str());
        return there;
    };
    const j::Value open = obj({{"file", j::Value("source/Bob.cs")}, {"line", j::Value(3.0)}});
    const ed::CommandResult fresh = s.run("script.open", open);
    if (!fresh.ok) std::printf("    %s\n", fresh.error.c_str());
    JAGE_CHECK(fresh.ok && fresh.value.find("ide")->as_string() == "system" && fresh.value.find("opened_in") != nullptr && fresh.value.find("opened_in")->as_string() == "Notepad");
    JAGE_CHECK(opener.asked == "type Bob.cs;editor Bob.cs;");
    JAGE_CHECK(said("opened " + script + " in Notepad, since the system has no program for .cs files; Edit > Code Editor chooses the code editor"));
    opener.asked.clear();
    opener.typed = true;
    const ed::CommandResult typed = s.run("script.open", open);
    JAGE_CHECK(typed.ok && typed.value.find("opened_in") != nullptr && typed.value.find("opened_in")->as_string() == "Code" && opener.asked == "type Bob.cs;");
    JAGE_CHECK(said("opened " + script + " in Code; Edit > Code Editor chooses the code editor"));
    // a file that is no text is the opener's alone, a dry run asks nobody, and an MCP caller stays refused
    opener.asked.clear();
    JAGE_CHECK(!s.run("script.open", obj({{"file", j::Value("source/data.bin")}})).ok && opener.asked.empty());
    JAGE_CHECK(s.run("script.open", obj({{"file", j::Value("source/Bob.cs")}, {"dry_run", j::Value(true)}})).ok && opener.asked.empty());
    {
        const ed::McpCallScope caller;
        const ed::CommandResult refused = s.run("script.open", open);
        JAGE_CHECK(!refused.ok && refused.error.find("never hands a file to the system's default application") != std::string::npos && opener.asked.empty());
    }
}

// An installed engine ships no headers, so a C++ module made there would never compile.
JAGE_TEST(script_ide, an_installed_engine_offers_no_cpp_script) {
    const jage::test::TempDir dir("ide-kinds", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "kinds", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.cpp_scripts);
    const auto offered = [&] {
        std::string out;
        for (const jage::ui::MenuItem& tools : ed::menu_items(s, ed::DockLayout{}, "Tools", [](std::string_view, const j::Value&) {}))
            if (tools.text == "New Script") for (const jage::ui::MenuItem& i : tools.items) out += i.text + ";";
        PanelView script{ed::make_panel("script"), nullptr};
        script.build(s);
        return out + (script.find("script-new-cpp") != nullptr ? "New cpp" : "") + (script.find("script-new-cs") != nullptr && script.find("script-new-graph") != nullptr ? "" : "a button is missing");
    };
    JAGE_CHECK(offered() == "C# Script;Script Graph;C++ Script;New cpp");
    s.cpp_scripts = false;
    JAGE_CHECK(offered() == "C# Script;Script Graph;");
    const ed::CommandResult r = s.run("script.new", obj({{"kind", j::Value("cpp")}, {"name", j::Value("Mover")}}));
    JAGE_CHECK(!r.ok && r.error.find("make a C# script (cs)") != std::string::npos && !p::exists(p::join(dir.path(), "source/Mover.cpp")));
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Mover")}})).ok);
}

// The Script panel and the Asset Browser: the name prompt, Create opens the code editor, a double click on a script opens it again.
JAGE_TEST(script_ide, the_panels_prompt_for_a_name_and_a_double_click_opens_the_script) {
    const jage::test::TempDir dir("ide-panels", false);
    const std::string root = p::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Panels", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const std::string folder = s.project_folder();
    s.ide_search = ed::IdeSearch{};
    s.ide_search.roots = {p::join(dir.path(), "apps")};
    const std::string program = ed::ide_candidates(s.ide_search, "vscode").front(), stem = standin_stem(program);
    JAGE_CHECK(place_standin(program) && p::write_text(stem + ".gate", ""));
    PanelView script{ed::make_panel("script"), nullptr};
    script.build(s);
    JAGE_CHECK(script.click("script-new-cs"));
    script.build(s);
    JAGE_CHECK(script.find("script-name") != nullptr && script.find("script-name")->text() == "NewScript" && script.find("script-create")->enabled());
    JAGE_CHECK(script.type("script-name", "class"));
    script.build(s);
    JAGE_CHECK(!script.find("script-create")->enabled() && script.find("script-name-problem")->text().find("keyword") != std::string::npos);
    JAGE_CHECK(script.type("script-name", "Mover"));
    script.build(s);
    JAGE_CHECK(script.click("script-create") && p::exists(p::join(folder, "source/Mover.cs")));
    JAGE_CHECK(line_of(wait_args(stem, 4), 2) == p::join(folder, "source/Mover.cs") + ":1");
    script.build(s);
    JAGE_CHECK(script.find("script-prompt") == nullptr && script.find("script-file-Mover.cs") != nullptr);
    // one click selects, the second within half a second opens
    JAGE_CHECK(p::remove_file(stem + ".args") && script.click("script-file-Mover.cs") && !p::exists(stem + ".args"));
    script.build(s);
    JAGE_CHECK(script.click("script-file-Mover.cs") && script.click("script-file-Mover.cs"));
    JAGE_CHECK(line_of(wait_args(stem, 4), 2) == p::join(folder, "source/Mover.cs") + ":1");
    // the Asset Browser's New Script and its Scripts folder
    PanelView assets{ed::make_panel("assets"), nullptr};
    assets.build(s);
    JAGE_CHECK(assets.click("assets-create"));
    assets.build(s);
    JAGE_CHECK(assets.click("assets-new-script"));
    assets.build(s);
    JAGE_CHECK(assets.find("script-name") != nullptr && assets.find("script-name")->text() == "NewScript" && assets.type("script-name", "Spinner"));
    assets.build(s);
    JAGE_CHECK(p::remove_file(stem + ".args") && assets.click("script-create") && p::exists(p::join(folder, "source/Spinner.cs")));
    JAGE_CHECK(line_of(wait_args(stem, 4), 2) == p::join(folder, "source/Spinner.cs") + ":1");
    assets.build(s);
    JAGE_CHECK(assets.find("assets-script-Spinner.cs") != nullptr && assets.find("assets-script-Mover.cs") != nullptr);
    JAGE_CHECK(p::remove_file(stem + ".args") && assets.click("assets-script-Mover.cs") && assets.click("assets-script-Mover.cs"));
    JAGE_CHECK(line_of(wait_args(stem, 4), 2) == p::join(folder, "source/Mover.cs") + ":1");
}
