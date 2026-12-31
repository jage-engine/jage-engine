// The programs the editor starts for a person: through MCP only the configured program on project files, and arguments as given (manual 14,
// "Programs a command starts").
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string read(const std::string& f) { std::string t; (void)p::read_text(f, t); return t; }

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

// every Warning of subsystem "editor" while it lives
struct Warnings {
    static void listen(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "editor") static_cast<Warnings*>(user)->text += std::string(d.message) + "\n";
    }
    Warnings() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
    ~Warnings() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    Warnings(const Warnings&) = delete;
    Warnings& operator=(const Warnings&) = delete;
    std::string text;
};

// one tools/call through the MCP server: whether it failed, and the text it answered
struct Answer { bool error = true; std::string text; };
Answer call(ed::McpServer& server, const char* tool, j::Value args) {
    const j::Value request = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(7)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}});
    const std::string line = server.handle(j::write(request));
    j::Value response;
    j::ParseError perr;
    const j::Value* result = j::parse(line, response, perr) ? response.find("result") : nullptr;
    if (result == nullptr || result->find("content") == nullptr || result->find("content")->as_array().empty()) return {true, line};
    return {result->find("isError") != nullptr && result->find("isError")->as_bool(), result->find("content")->as_array().front().find("text")->as_string()};
}

// a project with the fixture glTF model imported below assets/; its path there
std::string project_with_model(ed::Session& s, const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Tools", error) && s.open_project(root, error));
    const ed::CommandResult imported = s.run("model.import", obj({{"file", j::Value(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.glb"))}, {"place", j::Value(false)}}));
    if (!imported.ok) std::printf("    %s %s\n", error.c_str(), imported.error.c_str());
    JAGE_CHECK(imported.ok && imported.value.find("path") != nullptr);
    return imported.ok && imported.value.find("path") != nullptr ? imported.value.find("path")->as_string() : std::string();
}

// the member `key` of a JSON answer, null when it has none
j::Value member(const std::string& text, const char* key) {
    j::Value v;
    j::ParseError perr;
    return j::parse(text, v, perr) && v.find(key) != nullptr ? *v.find(key) : j::Value();
}

// the text of `file` once `done` holds for it, empty after 60 s
template <class Done>
std::string wait_for(const std::string& file, Done done) {
    const jage::test::HangDeadline wait(60);
    std::string text;
    while (wait.open()) {
        text = read(file);
        if (done(text)) return text;
        p::sleep_ns(100'000'000);
    }
    return {};
}

// the strings Blender's Python reads back from bytes.fromhex('...') in `expr`
std::vector<std::string> hex_texts(const std::string& expr) {
    std::vector<std::string> out;
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t at = expr.find("fromhex('"); at != std::string::npos; at = expr.find("fromhex('", at + 1)) {
        const std::size_t from = at + 9, to = expr.find('\'', from);
        std::string bytes;
        for (std::size_t i = from; to != std::string::npos && i + 1 < to; i += 2) bytes += static_cast<char>(nibble(expr[i]) * 16 + nibble(expr[i + 1]));
        out.push_back(bytes);
    }
    return out;
}

}  // namespace

// Through MCP a program the caller names is refused before anything is written and names itself; the configured Blender and code editor
// start, the system's default application does not. A typed caller's program is still honoured.
JAGE_TEST(tool_starts, through_mcp_a_program_the_caller_names_is_refused_and_the_configured_one_starts) {
    const jage::test::TempDir dir("tool-programs");
    const std::string root = p::join(dir.path(), "game"), calls = p::join(dir.path(), "blender-calls.txt");
    ed::Session s;
    s.autosave_enabled = false;
    const std::string model = project_with_model(s, root);
    ed::McpServer server(s);
    {
        const Warnings seen;
        const Answer named = call(server, "blender.open", obj({{"path", j::Value(model)}, {"blender", j::Value(JAGE_STANDIN_BLENDER)}}));
        if (!named.error) std::printf("    %s\n", named.text.c_str());
        JAGE_CHECK(named.error && named.text.find(JAGE_STANDIN_BLENDER) != std::string::npos && named.text.find("MCP caller") != std::string::npos);
        JAGE_CHECK(!p::exists(p::join(root, ".jage/blender")) && seen.text.find(JAGE_STANDIN_BLENDER) != std::string::npos);
        const std::string sdk = p::join(dir.path(), "sdk");
        const Answer folder = call(server, "device.list", obj({{"sdk", j::Value(sdk)}}));
        JAGE_CHECK(folder.error && folder.text.find("sdk=") != std::string::npos && folder.text.find(sdk) != std::string::npos && folder.text.find("MCP caller") != std::string::npos);
    }
    // typed, the given program is honoured: a missing one is looked for, not refused
    const std::string nowhere = p::join(dir.path(), "nowhere/blender");
    const ed::CommandResult typed = s.run("blender.open", obj({{"path", j::Value(model)}, {"blender", j::Value(nowhere)}}));
    JAGE_CHECK(!typed.ok && typed.error.find(nowhere + " does not exist") != std::string::npos);
    {
        const EnvVar blender("JAGE_BLENDER", JAGE_STANDIN_BLENDER), log("JAGE_STANDIN_BLENDER_CALLS", calls);
        const Answer configured = call(server, "blender.open", obj({{"path", j::Value(model)}}));
        if (configured.error) std::printf("    %s\n", configured.text.c_str());
        JAGE_CHECK(!configured.error && member(configured.text, "launched").type() == j::Type::Bool && member(configured.text, "launched").as_bool());
        JAGE_CHECK(wait_for(calls, [](const std::string& t) { return t.find("open_exchange") != std::string::npos; }).find("--python-expr") != std::string::npos);
    }
    // the code editor of the user's settings opens a project file; the system's default application is refused, also when auto falls back to it
    s.ide_search = ed::IdeSearch{};
    s.ide_search.roots = {p::join(dir.path(), "apps")};
    const std::string program = ed::ide_candidates(s.ide_search, "vscode").front();
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(program))) && p::write_text(program, "") && p::set_executable(program));
    JAGE_CHECK(p::create_directories(p::join(root, "source")) && p::write_text(p::join(root, "source/Mover.hpp"), "#pragma once\n"));
    const j::Value open = obj({{"file", j::Value("source/Mover.hpp")}, {"dry_run", j::Value(true)}});
    const Answer chosen = call(server, "script.open", open);
    JAGE_CHECK(!chosen.error && member(chosen.text, "program").type() == j::Type::String && member(chosen.text, "program").as_string() == program);
    s.ide = "system";
    const Answer by_type = call(server, "script.open", open);
    JAGE_CHECK(by_type.error && by_type.text.find("default application") != std::string::npos);
    s.ide = "auto";
    s.ide_search.roots.clear();
    const Answer fallback = call(server, "script.open", open);
    JAGE_CHECK(fallback.error && fallback.text.find("default application") != std::string::npos);
    JAGE_CHECK(s.run("script.open", open).ok);
}

// Through MCP a file outside the project never reaches a program: an absolute path and a '..' that climbs out are refused, naming the
// value, and emit a Warning; a typed caller still opens the source file outside.
JAGE_TEST(tool_starts, through_mcp_a_file_outside_the_project_is_refused) {
    const jage::test::TempDir dir("tool-files");
    const std::string root = p::join(dir.path(), "game"), outside = p::join(dir.path(), "outside/Other.cs");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Files", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(outside))) && p::write_text(outside, "class Other {}\n"));
    s.ide_search = ed::IdeSearch{};
    s.ide_search.roots = {p::join(dir.path(), "apps")};
    const std::string program = ed::ide_candidates(s.ide_search, "vscode").front();
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(program))) && p::write_text(program, "") && p::set_executable(program));
    s.install_console_sink();
    ed::McpServer server(s);
    const Warnings seen;
    for (const std::string& given : {outside, std::string("../outside/Other.cs")}) {
        const Answer r = call(server, "script.open", obj({{"file", j::Value(given)}, {"dry_run", j::Value(true)}}));
        if (!r.error) std::printf("    %s opened: %s\n", given.c_str(), r.text.c_str());
        JAGE_CHECK(r.error && r.text.find(given) != std::string::npos && seen.text.find(given) != std::string::npos);
        // the refusal shows once in the console, not again as the command's failure
        std::size_t shown = 0;
        for (const ed::ConsoleEntry& e : s.console()) if (e.message.find(given) != std::string::npos) shown += e.count;
        if (shown != 1) std::printf("    %s shows %zu times in the console\n", given.c_str(), shown);
        JAGE_CHECK(shown == 1);
    }
    {
        // a typed call that fails with the same text afterwards emits nothing, so its own failure line shows
        const ed::CommandResult again = s.run("script.open", obj({{"file", j::Value("../outside/Other.cs")}, {"dry_run", j::Value(true)}}));
        std::size_t lines = 0;
        for (const ed::ConsoleEntry& e : s.console()) if (!again.ok && e.message == "script.open: " + again.error) lines += e.count;
        if (lines != 1) std::printf("    the typed failure shows %zu times in the console\n", lines);
        JAGE_CHECK(!again.ok && lines == 1);
    }
    JAGE_CHECK(!p::exists(p::join(root, "source/Files.csproj")));
    const ed::CommandResult typed = s.run("script.open", obj({{"file", j::Value(outside)}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(typed.ok && typed.value.find("program") != nullptr && typed.value.find("program")->as_string() == program);
}

JAGE_TEST(tool_starts, only_a_configured_launcher_is_offered_and_it_receives_no_arguments) {
    const jage::test::TempDir dir("optional-launcher");
    ed::Session s;
    const auto visible = [&] {
        bool menu = false, palette = false;
        for (const auto& item : ed::menu_items(s, ed::DockLayout{}, "File", {})) if (item.name == "launcher.open") menu = true;
        for (const auto& hit : ed::palette_search("launcher.open")) if (hit.command->name == "launcher.open") palette = true;
        JAGE_CHECK(menu == palette);
        return menu;
    };
    const std::string stem = dir.child("Start Tool");
    const std::string program = stem + (std::string_view(JAGE_STANDIN_IDE).ends_with(".exe") ? ".exe" : "");
    const EnvVar launcher("JAGE_LAUNCHER", program);
    JAGE_CHECK(!visible() && !s.run("launcher.open").ok);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_IDE, bytes) && p::write_file(program, bytes) && p::set_executable(program));
    JAGE_CHECK(p::write_text(stem + ".gate", "") && visible());
    const ed::CommandResult opened = s.run("launcher.open");
    JAGE_CHECK(opened.ok && opened.value.find("program") != nullptr && opened.value.find("program")->as_string() == program);
    if (opened.ok) JAGE_CHECK(wait_for(stem + ".args", [](const std::string& text) { return !text.empty(); }) == "released\n");
}

// A file name and a project folder with shell and Python metacharacters reach the code editor and Blender as they are: one argv entry
// each, no shell, and Blender's Python reads the folders as data
JAGE_TEST(tool_starts, a_file_and_a_folder_with_shell_and_python_metacharacters_reach_the_programs_literally) {
    const jage::test::TempDir dir("tool-literal");
#if defined(_WIN32)
    const std::string odd = "odd it's $(touch pwned); & %PATH% ^!";
#else
    const std::string odd = "odd it's \"q\" $(touch pwned); `touch pwned` & | \\ \n end";
#endif
    const std::string root = p::join(dir.path(), odd), calls = p::join(dir.path(), "blender-calls.txt");
    ed::Session s;
    s.autosave_enabled = false;
    const std::string model = project_with_model(s, root);
    const std::string folder = s.project_folder();
    s.ide_search = ed::IdeSearch{};
    s.ide_search.roots = {p::join(dir.path(), "apps")};
    const std::string program = ed::ide_candidates(s.ide_search, "vscode").front();
    std::string stem = program;
    if (stem.ends_with(".exe")) stem.resize(stem.size() - 4);
    std::vector<std::uint8_t> standin;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_IDE, standin) && p::create_directories(std::string(p::parent_path(program))) && p::write_file(program, standin) && p::set_executable(program));
    JAGE_CHECK(p::write_text(stem + ".gate", ""));
    const std::string file = "source/" + odd.substr(0, odd.find('\n')) + " name.hpp";
    JAGE_CHECK(p::create_directories(p::join(folder, "source")) && p::write_text(p::join(folder, file), "#pragma once\n"));
    const ed::CommandResult opened = s.run("script.open", obj({{"file", j::Value(file)}, {"line", j::Value(3.0)}}));
    if (!opened.ok) std::printf("    %s\n", opened.error.c_str());
    JAGE_CHECK(opened.ok);
    const std::string args = wait_for(stem + ".args", [](const std::string& t) { return t.ends_with("released\n"); });
    JAGE_CHECK(args == folder + "\n--goto\n" + p::join(folder, file) + ":3\nreleased\n");
    {
        const EnvVar blender("JAGE_BLENDER", JAGE_STANDIN_BLENDER), log("JAGE_STANDIN_BLENDER_CALLS", calls);
        const ed::CommandResult r = s.run("blender.open", obj({{"path", j::Value(model)}}));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && r.value.find("exchange") != nullptr);
        const std::string expr = wait_for(calls, [](const std::string& t) { return t.find("open_exchange") != std::string::npos; });
        const std::vector<std::string> data = hex_texts(expr);
        JAGE_CHECK(expr.starts_with("--python-expr\n") && expr.find(odd) == std::string::npos && expr.find("$(") == std::string::npos);
        JAGE_CHECK(data.size() == 2 && r.ok && data.back() == r.value.find("exchange")->as_string() && data.front().ends_with("share/jage/blender"));
    }
    JAGE_CHECK(!p::exists(p::join(dir.path(), "pwned")) && !p::exists(p::join(folder, "pwned")));
    // the names Windows runs as a batch file, which cmd.exe reads again, however they end
    for (const char* batch : {"C:\\tools\\x.bat", "x.CMD", "C:\\t\\x.bat.", "x.bat ", "x.bat. .", "x.bat::$DATA", "x.cmd:s", "C:x.bat"}) JAGE_CHECK(ed::batch_program(batch));
    for (const char* other : {"C:\\tools\\x.exe", "x.bat.exe", "C:\\a.bat\\code.exe", "bat", "C:\\x:bat"}) JAGE_CHECK(!ed::batch_program(other));
}

// An engine program started inside an MCP call (a jage child of a cli.* tool or a command) serves the MCP caller too; one started outside
// is a typed caller.
JAGE_TEST(tool_starts, an_engine_child_started_inside_an_mcp_call_is_an_mcp_caller_too) {
    const jage::test::TempDir dir("tool-child");
    const std::string marked = p::join(dir.path(), "marked.txt"), typed = p::join(dir.path(), "typed.txt"), handed = p::join(dir.path(), "handed.txt");
    const std::string exe = p::executable_path();
    p::ProcessResult r;
    {
        const ed::McpCallScope mcp;
        const std::string_view args[] = {"mcp-mark", marked};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, exe, args, r) && r.exit_code == 0);
        // a value the starter hands on never loosens the mark
        const std::string_view loose[] = {"mcp-mark", handed};
        const std::pair<std::string, std::string> zero[] = {{"JAGE_MCP_CALLER", "0"}};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, exe, loose, r, {}, zero) && r.exit_code == 0);
    }
    const std::string_view args[] = {"mcp-mark", typed};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, exe, args, r) && r.exit_code == 0);
    if (read(marked) != "mcp\n") std::printf("    the child inside the call took itself as: %s\n", read(marked).c_str());
    JAGE_CHECK(read(marked) == "mcp\n" && read(handed) == "mcp\n" && read(typed) == "typed\n");
}

// The system's default application never gets a file its system runs as a program, from a typed caller either: each system's list holds
// whatever system runs the test, and the host's own type, also behind a link, is refused before anything starts while a document is not
JAGE_TEST(tool_starts, the_default_application_never_gets_a_file_the_system_runs_as_a_program) {
    using ed::OpenerSystem;
    for (const char* runs : {"C:\\p\\Tool.PS1", "a.vbs", "a.js", "a.hta", "Link.LNK", "site.url", "a.exe", "a.lnk.", "a.url::$DATA", "a.scr", "a.msi", "a.py",
                             "a.pyw", "a.pyz", "a.pyzw", "help.chm", "a.diagcab", "a.theme", "a.themepack", "a.deskthemepack", "doc.txt:evil.lnk"})
        JAGE_CHECK(!ed::program_type(runs, OpenerSystem::Windows).empty());
    JAGE_CHECK(ed::program_type("a.foo", OpenerSystem::Windows, ".COM;.EXE;.FOO") == ".foo" && ed::program_type("a.foo", OpenerSystem::Windows).empty());
    for (const char* runs : {"Game.app", "/p/Game.APP/", "run.command", "x.tool", "s.terminal", "w.webloc", "a.scpt", "a.workflow", "a.pkg", "a.py", "a.term"})
        JAGE_CHECK(!ed::program_type(runs, OpenerSystem::MacOS).empty());
    for (const char* runs : {"/p/game.desktop", "setup.exe", "a.msi", "a.com", "a.bat", "a.jar", "Tool.AppImage"})
        JAGE_CHECK(!ed::program_type(runs, OpenerSystem::Linux).empty());
    JAGE_CHECK(ed::program_type("/p/game.desktop", OpenerSystem::Linux) == ".desktop" && ed::program_type("run.command", OpenerSystem::Linux).empty());
    for (const OpenerSystem host : {OpenerSystem::Windows, OpenerSystem::MacOS, OpenerSystem::Linux})
        for (const char* document : {"a.png", "notes.txt", "a.app.png", "source/Mover.cs", "a", "a.desktop.md", ".gitignore"})
            JAGE_CHECK(ed::program_type(document, host).empty());
    const jage::test::TempDir dir("tool-runs");
    const std::string root = p::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Runs", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
#if defined(_WIN32)
    const std::string runs = "assets/site.url";
#elif defined(__APPLE__)
    const std::string runs = "assets/run.command";
#else
    const std::string runs = "assets/game.desktop";
#endif
    const std::string full = p::join(root, runs), document = p::join(root, "assets/notes.txt");
    JAGE_CHECK(p::create_directories(p::join(root, "assets")) && p::write_text(full, "exit 0\n") && p::write_text(document, "notes\n"));
    const Warnings seen;
    const auto opener = [](const std::string& file) { return ed::ToolStart{"the system's default application", {}, ed::ToolProgram::DefaultApp, {}, {file}}; };
    const std::string why = ed::tool_start_refusal(s, opener(full));
    if (why.empty()) std::printf("    %s would be handed to the default application\n", full.c_str());
    JAGE_CHECK(!why.empty() && why.find(full) != std::string::npos && seen.text.find(full) != std::string::npos);
    JAGE_CHECK(ed::tool_start_refusal(s, opener(document)).empty());
#if !defined(_WIN32)
    const std::string picture = p::join(root, "assets/picture.png");
    JAGE_CHECK(p::create_symlink(p::file_name(full), picture) && !ed::tool_start_refusal(s, opener(picture)).empty());
#endif
    s.ide = "system";
    const ed::CommandResult typed = s.run("script.open", obj({{"file", j::Value(runs)}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(!typed.ok && typed.error.find("runs as a program") != std::string::npos);
    JAGE_CHECK(s.run("script.open", obj({{"file", j::Value("assets/notes.txt")}, {"dry_run", j::Value(true)}})).ok);
}

// A file with the executable bit and no suffix, or with a #! line, is a program to the macOS and Linux openers; a folder and a file of a known
// suffix with the bit still open
JAGE_TEST(tool_starts, the_default_application_never_gets_a_file_with_the_executable_bit) {
#if defined(_WIN32)
    std::printf("    Windows keeps no executable bit: the suffix list holds there\n");
#else
    const jage::test::TempDir dir("tool-exec");
    const std::string root = p::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Exec", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    const std::string tool = p::join(root, "assets/tool"), readme = p::join(root, "assets/readme"), script = p::join(root, "assets/build.sh");
    const std::string picture = p::join(root, "assets/picture.png");
    JAGE_CHECK(p::create_directories(p::join(root, "assets")) && p::write_text(tool, "exit 0\n") && p::set_executable(tool) && p::write_text(readme, "read me\n"));
    JAGE_CHECK(p::write_text(script, "#!/bin/sh\nset -eu\nexit 0\n") && p::set_executable(script) && p::write_text(picture, "\x89PNG\r\n") && p::set_executable(picture));
    const auto opener = [](const std::string& file) { return ed::ToolStart{"the system's default application", {}, ed::ToolProgram::DefaultApp, {}, {file}}; };
    const std::string why = ed::tool_start_refusal(s, opener(tool));
    if (why.empty()) std::printf("    %s would be handed to the default application\n", tool.c_str());
    JAGE_CHECK(!why.empty() && why.find("executable bit") != std::string::npos);
    JAGE_CHECK(ed::tool_start_refusal(s, opener(readme)).empty() && ed::tool_start_refusal(s, opener(p::join(root, "assets"))).empty());
    // with a suffix it opens by its type, as every file of an exFAT, FAT, NTFS or SMB volume has the bit; a #! line makes it a script again
    const std::string by_line = ed::tool_start_refusal(s, opener(script));
    JAGE_CHECK(by_line.find("#! line") != std::string::npos);
    const std::string by_type = ed::tool_start_refusal(s, opener(picture));
    if (!by_type.empty()) std::printf("    %s\n", by_type.c_str());
    JAGE_CHECK(by_type.empty());
#endif
}
