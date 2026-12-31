// Code editors: discovery at install locations without PATH, the launch with the project, detached start, script names, the panels.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/code_files.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/console.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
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

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

// a path as the programs of this system write it
std::string native(std::string path) {
#if defined(_WIN32)
    std::replace(path.begin(), path.end(), '/', '\\');
#endif
    return path;
}
#if defined(_WIN32)
constexpr const char* kExe = ".exe";
const std::string kOdd = "it's $(touch pwned); & %PATH% ^!";  // what a file may be called and a shell would read
#else
constexpr const char* kExe = "";
const std::string kOdd = "it's \"q\" $(touch pwned); `touch pwned` & | \\ *";
#endif

// A person whose preferences name a program of their own, with a stand-in VS Code as what Automatic finds and a project in a folder with
// blanks and umlauts.
struct Person {
    jage::test::TempDir dir;
    EnvVar prefs, state, data, terminal;
    std::unique_ptr<ed::Session> s;
    std::string folder, automatic;
    explicit Person(const char* tag)
        : dir(tag), prefs("JAGE_EDITOR_PREFS", p::join(dir.path(), "editor-preferences.json")), state("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")),
          data("JAGE_USER_DATA_DIR", p::join(dir.path(), "data")), terminal("TERMINAL", "") {}
    // a stand-in program of this name; its files stand beside it under this stem
    std::string program(const std::string& name, bool held = false) {
        const std::string stem = p::join(p::join(dir.path(), "own programs"), name);
        JAGE_CHECK(place_standin(stem + kExe) && (held || p::write_text(stem + ".gate", "")));
        return stem;
    }
    // Automatic finds the stand-in alone: a start that fails opens no program of this machine
    void only_stand_ins(ed::Session& session) const {
        session.ide_search.roots = {p::join(dir.path(), "apps")};
        session.ide_search.path.clear();
        session.ide_search.env_choice.clear();
        session.ide_search.opener.clear();
    }
    ed::Session& choose(const std::string& path, const std::string& arguments = {}) {
        j::Value tools = obj({{"code_editor", j::Value("other")}, {"code_editor_path", j::Value(path)}});
        if (!arguments.empty()) tools.set("code_editor_arguments", j::Value(arguments));
        JAGE_CHECK(p::write_text(p::join(dir.path(), "editor-preferences.json"), j::write(obj({{"external_tools", tools}}))));
        const std::string root = p::join(dir.path(), "Spiel für Anna");
        std::string error;
        JAGE_CHECK(p::exists(root) || jage::scene::Project::create(root, "Own", error));
        s = std::make_unique<ed::Session>();
        s->autosave_enabled = false;
        JAGE_CHECK(s->open_project(root, error));
        folder = s->project_folder();
        only_stand_ins(*s);
        automatic = standin_stem(ed::ide_candidates(s->ide_search, "vscode").front());
        JAGE_CHECK((p::exists(automatic + kExe) || place_standin(automatic + kExe)) && p::write_text(automatic + ".gate", ""));
        return *s;
    }
    std::string file(const std::string& name) {
        const std::string path = p::join(folder, "source/" + name);
        JAGE_CHECK(p::create_directories(p::join(folder, "source")) && p::write_text(path, "#pragma once\n"));
        return path;
    }
    ed::CommandResult open(const std::string& name, double line = 0, double column = 0) {
        j::Value given = obj({{"file", j::Value("source/" + name)}});
        if (line > 0) given.set("line", j::Value(line));
        if (column > 0) given.set("column", j::Value(column));
        ed::CommandResult r = s->run("script.open", given);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r;
    }
};
// the list a stand-in was started with, empty after 60 s; one that its gate lets go has written its last then
std::vector<std::string> received(const std::string& stem) {
    const jage::test::HangDeadline wait(60);
    const bool let_go = p::exists(stem + ".gate") && !p::exists(stem + ".fail") && !p::exists(stem + ".terminal");
    while (!(p::exists(stem + ".args") && (!let_go || read(stem + ".args").ends_with("released\n"))) && wait.open()) p::sleep_ns(20'000'000);
    const std::string all = read(stem + ".argv");
    std::vector<std::string> out;
    for (std::size_t at = 0, end = 0; (end = all.find('\0', at)) != std::string::npos; at = end + 1) out.push_back(all.substr(at, end - at));
    return out;
}
bool got(const std::string& stem, const std::vector<std::string>& expected) {
    const std::vector<std::string> list = received(stem);
    if (list == expected) return true;
    std::printf("    %s got %zu arguments, not %zu\n", stem.c_str(), list.size(), expected.size());
    for (const std::string& a : list) std::printf("      %s\n", a.c_str());
    return false;
}
// a text of an answer, empty where the answer has none of that name
std::string text_of(const j::Value& answer, std::string_view key) {
    const j::Value* v = answer.type() == j::Type::Object ? answer.find(key) : nullptr;
    return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
}
std::vector<ed::ConsoleEntry> warnings_naming(const ed::Session& s, std::string_view text) {
    std::vector<ed::ConsoleEntry> out;
    for (const ed::ConsoleEntry& e : s.console()) if (e.severity == jage::core::Severity::Warning && e.message.find(text) != std::string::npos) out.push_back(e);
    return out;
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

// A screen's files open with what VS Code reads about them, in a project without C# too: the schema, the data for stylesheets and the task
// that lists the mistakes. What a person wrote stays, and no path of this machine stands in a file a project shares.
JAGE_TEST(script_ide, a_screen_opens_with_its_schema_its_style_data_and_the_task_that_checks_it) {
    const jage::test::TempDir dir("ide-screen", false);
    const std::string root = p::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Opened", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const std::string folder = s.project_folder(), jage = p::join(dir.path(), "engine/bin/jage");
    const auto at = [&](std::string_view file) { return p::join(folder, file); };
    const auto json = [&](std::string_view file) {
        j::Value v;
        j::ParseError perr;
        JAGE_CHECK(j::parse(read(at(file)), v, perr));
        return v;
    };
    s.jage_program = jage;
    s.ide_search = ed::IdeSearch{};
    s.ide_search.roots = {p::join(dir.path(), "apps")};
    const std::string program = ed::ide_candidates(s.ide_search, "vscode").front(), stem = standin_stem(program);
    JAGE_CHECK(place_standin(program) && p::write_text(stem + ".gate", ""));
    JAGE_CHECK(p::create_directories(at("assets/ui")) && p::create_directories(at(".vscode")));
    JAGE_CHECK(p::write_text(at("assets/ui/new.xml"), "<UI xmlns=\"urn:jage:ui\"/>\n") && p::write_text(at("assets/ui/old [1].xml"), "<!-- <UI xmlns=\"\"> -->\n<UI/>\n") && p::write_text(at("assets/ui/data.xml"), "<rows/>\n") && p::write_text(at("assets/ui/hud.uss"), "\n"));
    JAGE_CHECK(p::write_text(at(".vscode/settings.json"), "{\"files.associations\": {\"*.txt\": \"plaintext\"}, \"xml.catalogs\": [\"mine.xml\"], \"xml.fileAssociations\": [{\"pattern\": \"rows.xml\", \"systemId\": \"rows.xsd\"}, {\"pattern\": \"**/assets/ui/gone.xml\", \"systemId\": \"cache/code/ui/jage-ui-plain.xsd\"}, {\"pattern\": \"**/screens/*.xml\", \"systemId\": \"cache/code/ui/jage-ui-plain.xsd\"}]}\n"));
    JAGE_CHECK(p::write_text(at(".vscode/tasks.json"), "{\"version\": \"2.0.0\", \"tasks\": [{\"label\": \"mine\", \"command\": \"make\"}, {\"label\": \"JAGE: check screens\", \"command\": \"old\", \"group\": \"test\"}]}\n"));
    const auto open = [&](const char* file) { const ed::CommandResult r = s.run("script.open", obj({{"file", j::Value(file)}})); if (!r.ok) std::printf("    %s\n", r.error.c_str()); return r.ok; };
    JAGE_CHECK(open("assets/ui/new.xml"));
    for (const jage::core::CodeFile& f : jage::core::code_files()) {
        std::string text;
        f.write(text);
        JAGE_CHECK(read(at("cache/code/" + std::string(f.path))) == text);
    }
    const j::Value settings = json(".vscode/settings.json"), tasks = json(".vscode/tasks.json");
    bool written = true;
    for (const char* key : {"files.associations", "css.customData", "xml.catalogs", "xml.fileAssociations", "jage.program"}) written = written && settings.find(key) != nullptr;
    JAGE_CHECK(written);
    if (!written) return;
    JAGE_CHECK(settings.find("files.associations")->find("*.uss")->as_string() == "css" && settings.find("files.associations")->find("*.txt") != nullptr);
    JAGE_CHECK(settings.find("css.customData")->as_array().size() == 1 && settings.find("css.customData")->as_array()[0].as_string() == "cache/code/ui/uss.css-data.json");
    JAGE_CHECK(settings.find("xml.catalogs")->as_array().size() == 2 && settings.find("xml.catalogs")->as_array()[1].as_string() == "cache/code/ui/catalog.xml");
    const j::Array& rules = settings.find("xml.fileAssociations")->as_array();
    JAGE_CHECK(rules.size() == 3 && rules[0].find("systemId")->as_string() == "rows.xsd" && rules[1].find("pattern")->as_string() == "**/screens/*.xml" && rules[2].find("pattern")->as_string() == "**/assets/ui/old \\[1\\].xml");
    JAGE_CHECK(settings.find("jage.program")->as_string() == jage && read(at(".vscode/extensions.json")).find("redhat.vscode-xml") != std::string::npos && read(at(".vscode/extensions.json")).find("csharp") == std::string::npos);
    const j::Array& list = tasks.find("tasks")->as_array();
    JAGE_CHECK(list.size() == 2 && list[0].find("command")->as_string() == "make" && list[1].find("command")->as_string() == "${config:jage.program}" && list[1].find("group")->as_string() == "test");
    JAGE_CHECK(list[1].find("problemMatcher") != nullptr && read(at(".vscode/tasks.json")).find(dir.path()) == std::string::npos && read(at(".vscode/extensions.json")).find(dir.path()) == std::string::npos);
    // a second file changes nothing, and a file of ours that somebody broke is made again
    const std::string before = read(at(".vscode/settings.json")) + read(at(".vscode/tasks.json"));
    JAGE_CHECK(p::write_text(at("cache/code/ui/jage-ui.xsd"), "x") && open("assets/ui/hud.uss"));
    JAGE_CHECK(read(at(".vscode/settings.json")) + read(at(".vscode/tasks.json")) == before && read(at("cache/code/ui/jage-ui.xsd")).size() > 1000);
    // settings with comments that hold everything, our rule before a person's, need nothing
    j::Value ordered = settings;
    ordered.set("xml.fileAssociations", j::Value(j::Array{rules[2], rules[0], rules[1]}));
    const auto told = [&](std::string_view file) { return std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.find(std::string(file) + " holds comments") != std::string::npos; }); };
    JAGE_CHECK(p::write_text(at(".vscode/settings.json"), "// mine\n" + j::write(ordered)) && open("assets/ui/hud.uss") && !told("settings.json"));
    JAGE_CHECK(p::write_text(at("assets/ui/older.xml"), "<UI/>\n") && open("assets/ui/hud.uss") && told("settings.json"));
    // tasks.json with comments is left as it is, and the console says so
    JAGE_CHECK(p::write_text(at(".vscode/tasks.json"), "// mine\n{}\n") && open("assets/ui/hud.uss") && read(at(".vscode/tasks.json")) == "// mine\n{}\n");
    JAGE_CHECK(told("tasks.json"));
    // a fault of the C# project stops a script alone: the screen opens, and the console names the fault
    JAGE_CHECK(p::create_directories(at("source")));
    for (const char* file : {"source/One.csproj", "source/Two.csproj"}) JAGE_CHECK(p::write_text(at(file), "<Project/>\n"));
    JAGE_CHECK(p::write_text(at("source/Thing.cs"), "class Thing { }\n"));
    const std::size_t lines = s.console().size();
    JAGE_CHECK(open("assets/ui/new.xml") && !open("source/Thing.cs"));
    JAGE_CHECK(std::any_of(s.console().begin() + static_cast<std::ptrdiff_t>(std::min(lines, s.console().size())), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find(".csproj") != std::string::npos; }));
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

// A code editor nobody listed could not be chosen: the person's own program gets its line of arguments as a list, each placeholder filled in.
JAGE_TEST(script_ide, a_program_of_the_persons_own_gets_exactly_the_arguments_of_its_line) {
    Person me("ide-own");
    const std::string editor = me.program("Mein Editor"), odd = "Übung " + kOdd + ".hpp";
    ed::Session& s = me.choose(editor + kExe, R"x({project} "{file}:{line}:{column}" "" "+call cursor({line}, {column})" "say ""hi""" C:\dir\ "ends in \" --at={file})x");
    const std::string file = me.file(odd);
    const bool started = me.open(odd, 7, 3).ok;
    JAGE_CHECK(started);
    if (!started) return;
    JAGE_CHECK(got(editor, {native(me.folder), native(file) + ":7:3", "", "+call cursor(7, 3)", "say \"hi\"", "C:\\dir\\", "ends in \\", "--at=" + native(file)}));
    JAGE_CHECK(!p::exists(me.automatic + ".args") && warnings_naming(s, "Mein Editor").empty());
    // no line and no column is the start of the file
    JAGE_CHECK(p::remove_file(editor + ".args") && me.open(odd).ok);
    JAGE_CHECK(got(editor, {native(me.folder), native(file) + ":1:1", "", "+call cursor(1, 1)", "say \"hi\"", "C:\\dir\\", "ends in \\", "--at=" + native(file)}));
    // a line of the console opens at its column, and its button names the program
    JAGE_CHECK(p::remove_file(editor + ".args"));
    const std::string broken = me.file("Broken.hpp");
    s.log(jage::core::Severity::Error, "script", broken + "(5,9): error CS0103: no such name");
    const std::uint64_t sequence = s.console().back().sequence;
    PanelView console{ed::make_panel("console"), nullptr};
    console.build(s);
    const jage::ui::Element* row = console.find("console-entry-" + std::to_string(sequence));
    JAGE_CHECK(row != nullptr && row->child_count() > 4 && row->child(4)->attribute("tooltip") == "Open in Mein Editor");
    JAGE_CHECK(s.run("console.open", obj({{"sequence", j::Value(static_cast<std::int64_t>(sequence))}})).ok);
    const std::vector<std::string> at = received(editor);
    JAGE_CHECK(at.size() == 8 && at[1] == native(broken) + ":5:9");
}

// Without a project the folder of the file stands for it, and a program whose name is known needs no line from the person.
JAGE_TEST(script_ide, a_known_program_gets_the_arguments_of_its_name_also_without_a_project) {
    Person me("ide-known");
    const std::string zed = me.program("zed");
    ed::Session& s = me.choose(zed + kExe);
    const std::string file = me.file("Jäger.hpp");
    const ed::CommandResult dry = s.run("script.open", obj({{"file", j::Value("source/Jäger.hpp")}, {"line", j::Value(4.0)}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(dry.ok && text_of(dry.value, "name") == "Zed" && text_of(dry.value, "program") == zed + kExe && !p::exists(zed + ".args"));
    {
        const jage::core::McpCallScope client;
        const ed::CommandResult told = s.run("script.open", obj({{"file", j::Value("source/Jäger.hpp")}, {"dry_run", j::Value(true)}}));
        JAGE_CHECK(told.ok && text_of(told.value, "name") == "Zed" && told.value.find("program") == nullptr && told.value.find("args") == nullptr);
    }
    JAGE_CHECK(me.open("Jäger.hpp", 4, 2).ok && got(zed, {native(me.folder), native(file) + ":4:2"}));
    JAGE_CHECK(std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message == "opened " + file + ":4 in Zed"; }));
    const ed::CommandResult shown = s.run("script.ide");
    const j::Value* program = shown.value.find("program");
    JAGE_CHECK(shown.ok && program != nullptr && text_of(*program, "name") == "Zed" && text_of(*program, "path") == zed + kExe && text_of(*program, "arguments") == "{project} {file}:{line}:{column}");
    ed::Session alone;
    me.only_stand_ins(alone);
    JAGE_CHECK(p::remove_file(zed + ".args") && alone.run("script.open", obj({{"file", j::Value(file)}})).ok && got(zed, {native(std::string(p::parent_path(file))), native(file) + ":1:1"}));
}

// A portable VS Code or a Rider somewhere else is that editor: its own arguments, and the project files it loads.
JAGE_TEST(script_ide, an_own_path_of_a_known_editor_is_that_editor_with_its_project_files) {
    Person me("ide-portable");
    const std::string code = me.program("Code"), rider = me.program("rider64");
    {
        ed::Session& s = me.choose(code + kExe);
        JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Mover")}})).ok);
        const ed::CommandResult r = me.open("Mover.cs", 3);
        JAGE_CHECK(r.ok && text_of(r.value, "ide") == "vscode" && text_of(r.value, "name") == "Visual Studio Code" && got(code, {me.folder, "--goto", p::join(me.folder, "source/Mover.cs") + ":3"}));
        JAGE_CHECK(p::exists(p::join(me.folder, "source/Own.csproj")));
        jage::scripting::Toolchain tc;
        if (jage::test::require_csharp(tc)) JAGE_CHECK(p::exists(p::join(me.folder, ".vscode/settings.json")));
    }
    me.choose(rider + kExe);
    const ed::CommandResult r = me.open("Mover.cs", 3, 5);
    JAGE_CHECK(r.ok && text_of(r.value, "ide") == "rider" && got(rider, {p::join(me.folder, "source/Own.csproj"), "--line", "3", "--column", "5", p::join(me.folder, "source/Mover.cs")}));
}

// What an editor reads of a project goes by what the program is, also for the one that opens the file after the person's own failed.
JAGE_TEST(script_ide, the_editor_a_program_is_gets_the_files_it_reads_of_a_project) {
    Person me("ide-files");
    const std::string zed = me.program("zed"), code = me.program("Code");
    me.choose(zed + kExe);
    const std::string file = me.file("Tint.slang"), workspace = p::join(me.folder, ".vscode/extensions.json");
    const auto recommended = [&] { return read(workspace).find("shader-slang") != std::string::npos; };
    JAGE_CHECK(me.open("Tint.slang").ok && p::exists(p::join(me.folder, "cache/code/shaders")) && !p::exists(workspace));
    me.choose(code + kExe);
    JAGE_CHECK(me.open("Tint.slang").ok && recommended() && p::remove_file(workspace));
    JAGE_CHECK(p::write_text(zed + ".fail", ""));
    ed::Session& s = me.choose(zed + kExe);
    s.frame_loop = s.watch_in_background = true;
    ed::CommandResult r = me.open("Tint.slang", 2);
    const jage::test::HangDeadline wait(120);
    for (bool over = !r.later; !over && wait.open(); p::sleep_ns(5'000'000)) {
        s.tick(0);
        if (ed::CommandResult out; r.later(s, out)) { r = std::move(out); over = true; }
    }
    JAGE_CHECK(r.ok && text_of(r.value, "name") == "Zed" && !p::exists(workspace));
    for (; r.ok && !p::exists(me.automatic + ".args") && wait.open(); p::sleep_ns(5'000'000)) s.tick(0);
    s.frame_loop = s.watch_in_background = false;
    JAGE_CHECK(warnings_naming(s, zed).size() == 1 && got(me.automatic, {me.folder, "--goto", file + ":2"}) && recommended());
}

// A program without a window opens in the system's terminal, which is told no name of the project: a name that reads as a command stays a name.
JAGE_TEST(script_ide, a_program_for_a_terminal_opens_in_it_and_no_file_name_is_a_command_there) {
    Person me("ide-terminal");
    const std::string nvim = me.program("nvim"), odd = "-rf " + kOdd + " ü.hpp";
    ed::Session& s = me.choose(nvim + kExe);
    const std::string file = me.file(odd);
#if defined(_WIN32)
    // the start opens a console window, so the plan alone is looked at
    const ed::CommandResult plan = s.run("script.open", obj({{"file", j::Value("source/" + odd)}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(plan.ok && text_of(plan.value, "name") == "Neovim" && text_of(plan.value, "terminal") == "(a console window)");
#else
    const std::string terminal = me.program("xterm");
    JAGE_CHECK(p::write_text(terminal + ".terminal", ""));
    s.ide_search.path = {std::string(p::parent_path(terminal))};
    s.ide_search.opener = terminal;
    const ed::CommandResult r = me.open(odd, 7, 3);
    JAGE_CHECK(r.ok && text_of(r.value, "terminal") == terminal);
    if (!r.ok) return;
    JAGE_CHECK(got(nvim, {"+call cursor(7, 3)", file}) && p::resolved_path(read(nvim + ".folder")) == p::resolved_path(me.folder));
    const std::vector<std::string> told = received(terminal);
    JAGE_CHECK(!told.empty() && told.back().starts_with(p::join(me.dir.path(), "data")) && told.back().ends_with(".command") && !p::exists(told.back()));
    for (const std::string& a : told) JAGE_CHECK(a.find("hpp") == std::string::npos && a.find("Spiel") == std::string::npos);
    JAGE_CHECK(!p::exists(p::join(me.folder, "pwned")) && !p::exists(p::join(me.dir.path(), "pwned")) && !p::exists("pwned") && !p::exists(me.automatic + ".args"));
    // it is the program that fails here, its terminal ends well
    JAGE_CHECK(p::write_text(nvim + ".fail", ""));
    s.frame_loop = true;
    JAGE_CHECK(me.open(odd, 7).ok && warnings_naming(s, nvim).empty());
    for (const jage::test::HangDeadline wait(60); warnings_naming(s, nvim).empty() && wait.open(); p::sleep_ns(5'000'000)) s.tick(0);
    s.frame_loop = false;
    JAGE_CHECK(got(me.automatic, {me.folder, "--goto", file + ":7"}) && p::remove_file(me.automatic + ".args"));
    const std::vector<ed::ConsoleEntry> failed = warnings_naming(s, nvim);
    JAGE_CHECK(failed.size() == 1 && failed.front().message.find("exit code 7") != std::string::npos);
    // a system without a terminal: the file opens with Automatic, and the console says why
    s.ide_search.path.clear();
    s.ide_search.opener.clear();
    JAGE_CHECK(me.open(odd, 7).ok && got(me.automatic, {me.folder, "--goto", file + ":7"}));
    JAGE_CHECK(warnings_naming(s, "no terminal was found").size() == 1);
#endif
}

// A program that is gone, or that ends at once with an error, is one line of the console with its path and the way to the setting, and the file opens.
JAGE_TEST(script_ide, a_program_that_is_gone_or_ends_at_once_leaves_the_file_to_automatic) {
    Person me("ide-gone");
    const std::string gone = p::join(me.dir.path(), "own programs/gone") + kExe;
    ed::Session& first = me.choose(gone);
    const std::string file = me.file("Mover.hpp");
    const ed::CommandResult dry = first.run("script.open", obj({{"file", j::Value("source/Mover.hpp")}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(dry.ok && text_of(dry.value, "ide") == "vscode" && text_of(dry.value, "note").find(gone) != std::string::npos);
    JAGE_CHECK(warnings_naming(first, gone).empty() && !p::exists(me.automatic + ".args"));
    JAGE_CHECK(me.open("Mover.hpp", 7).ok && got(me.automatic, {me.folder, "--goto", file + ":7"}));
    const std::vector<ed::ConsoleEntry> said = warnings_naming(first, gone);
    JAGE_CHECK(said.size() == 1 && said.front().count == 1);
    if (said.empty()) return;
    PanelView console{ed::make_panel("console"), nullptr};
    console.build(first);
    jage::ui::Element* row = console.find("console-entry-" + std::to_string(said.front().sequence));
    jage::ui::Element* setting = row != nullptr && row->child_count() > 7 ? row->child(7) : nullptr;
    JAGE_CHECK(setting != nullptr && setting->on_click != nullptr);
    if (setting == nullptr || !setting->on_click) return;
    setting->on_click(*setting);
    JAGE_CHECK(first.window_request == "show:preferences" && text_of(first.run("prefs.open").value, "page") == "tools");

    // it starts and ends with 7: without frames the call hears it, asked again where this machine was too slow
    const std::string failing = me.program("failing");
    JAGE_CHECK(p::write_text(failing + ".fail", "") && p::remove_file(me.automatic + ".args"));
    ed::Session& second = me.choose(failing + kExe);
    ed::CommandResult r = me.open("Mover.hpp", 7);
    for (const jage::test::HangDeadline wait(60); r.ok && text_of(r.value, "note").empty() && wait.open();) r = me.open("Mover.hpp", 7);
    JAGE_CHECK(r.ok && text_of(r.value, "ide") == "vscode" && text_of(r.value, "note").find("exit code 7") != std::string::npos);
    JAGE_CHECK(got(me.automatic, {me.folder, "--goto", file + ":7"}) && warnings_naming(second, failing).size() == 1);

    // in a window the frames after the start hear it
    JAGE_CHECK(p::remove_file(me.automatic + ".args"));
    ed::Session& third = me.choose(failing + kExe);
    third.frame_loop = true;
    JAGE_CHECK(me.open("Mover.hpp", 7).ok && warnings_naming(third, failing).empty());
    for (const jage::test::HangDeadline wait(60); warnings_naming(third, failing).empty() && wait.open(); p::sleep_ns(5'000'000)) third.tick(0);
    JAGE_CHECK(got(me.automatic, {me.folder, "--goto", file + ":7"}) && warnings_naming(third, failing).size() == 1);
    third.frame_loop = false;
}
