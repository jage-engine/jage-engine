// Shaders of a project in a code editor: the workspace files it gets, and the pinned Slang's language server reading a shader through them.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string read(const std::string& f) { std::string t; (void)p::read_text(f, t); return t; }
j::Value read_json(const std::string& f) {
    j::Value v;
    j::ParseError error;
    return j::parse(read(f), v, error) ? v : j::Value(j::Object{});
}
bool write(const std::string& f, std::string_view text) { return p::create_directories(std::string(p::parent_path(f))) && p::write_text(f, text); }
std::vector<std::string> texts(const j::Value* list) {
    std::vector<std::string> out;
    if (list != nullptr && list->type() == j::Type::Array) for (const j::Value& v : list->as_array()) out.push_back(v.as_string());
    return out;
}
bool holds(const std::vector<std::string>& all, std::string_view one) { return std::ranges::find(all, one) != all.end(); }
constexpr std::string_view kExtension = "shader-slang.slang-language-extension";

constexpr std::string_view kShader =
    "import feature;\n"
    "\n"
    "[shader(\"fragment\")]\n"
    "float4 fsMain(FullscreenOut i) : SV_Target {\n"
    "    float4 c = feature_color(i.uv);\n"
    "    float4 d = sample_bindless(gPush.depth, gPush.sampler, i.uv);\n"
    "    return float4(linear_to_srgb(c.rgb) * feature_param(0).rgb, d.r);\n"
    "}\n";

// A new project of a template beside a stand-in code editor that ends at once.
struct Workspace {
    const jage::test::TempDir dir{"shader-editor", false};
    std::string folder;
    ed::Session s;

    explicit Workspace(std::string_view kind, std::string_view ide = "vscode") {
        std::string error;
        const bool made = ed::new_project(dir.child("My game"), "Tinted", kind, error) && s.open_project(dir.child("My game"), error);
        if (!made) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(made);
        s.autosave_enabled = false;
        folder = s.project_folder();
        s.ide = std::string(ide);
        s.ide_search = ed::IdeSearch{};
        s.ide_search.roots = {dir.child("apps")};
        const std::string program = ed::ide_candidates(s.ide_search, ide).front();
        const std::string stem = program.ends_with(".exe") ? program.substr(0, program.size() - 4) : program;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(JAGE_STANDIN_IDE, bytes) && p::create_directories(std::string(p::parent_path(program))) && p::write_file(program, bytes) && p::set_executable(program) &&
                   p::write_text(stem + ".gate", ""));
    }
    [[nodiscard]] std::string at(std::string_view file) const { return p::join(folder, file); }
    ed::CommandResult open(std::string_view file) {
        ed::CommandResult r = s.run("script.open", obj({{"file", j::Value(file)}}));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok);
        return r;
    }
    [[nodiscard]] std::vector<std::string> recommended() const { return texts(read_json(at(".vscode/extensions.json")).find("recommendations")); }
};
}  // namespace

// A team shares the project's files: what a shader adds names no path of a machine and is the same on every one.
JAGE_TEST(shader_editor, the_settings_a_shader_brings_name_no_folder_of_a_machine) {
    std::string first;
    for (const char* kind : {"empty", "2d"}) {
        Workspace w(kind);
        // code beside it would bring the .NET SDK's folder, which the project keeps out of its repository
        for (const char* code : {"source", "tests"}) JAGE_CHECK(!p::exists(w.at(code)) || p::remove_directory(w.at(code)));
        JAGE_CHECK(write(w.at("shaders/tint.slang"), kShader));
        // a link another place of the project left behind leads nowhere
        JAGE_CHECK(p::create_directories(w.at("cache/code")) && p::create_directory_link(w.dir.child("gone"), w.at("cache/code/shaders")));
        (void)w.open("shaders/tint.slang");
        std::string settings;  // the shader's own: the template has screens too
        const j::Value written = read_json(w.at(".vscode/settings.json"));
        for (const auto& [name, value] : written.as_object()) if (name.starts_with("slang.")) settings += name + j::write_line(value);
        JAGE_CHECK(!settings.empty() && settings.find(w.folder) == std::string::npos && settings.find(jage::shaders::engine_library_path()) == std::string::npos);
        JAGE_CHECK(first.empty() || settings == first);
        first = settings;
        JAGE_CHECK(p::exists(w.at("cache/code/shaders/rhi/bindless.slang")) && p::exists(w.at("cache/code/shaders/renderer/post_common.slang")));
        for (const std::string& path : texts(read_json(w.at(".vscode/settings.json")).find("slang.additionalSearchPaths")))
            JAGE_CHECK(path.starts_with("${workspaceFolder}/") && p::is_directory(w.at(path.substr(path.find('/') + 1))));
        const std::string ignored = "\n" + read(w.at(".gitignore"));
        JAGE_CHECK(ignored.find("\ncache/\n") != std::string::npos && ignored.find("\n.vscode/settings.json\n") != std::string::npos);
    }
}

JAGE_TEST(shader_editor, what_a_person_wrote_in_the_workspace_files_stays) {
    Workspace w("empty");
    const std::string settings = w.at(".vscode/settings.json"), extensions = w.at(".vscode/extensions.json");
    JAGE_CHECK(write(w.at("assets/tint.slang"), kShader));
    JAGE_CHECK(write(settings, R"({"editor.tabSize": 2, "slang.additionalSearchPaths": ["${workspaceFolder}/mine"], "slang.predefinedMacros": ["MINE", "JAGE_PROFILE_LOW=1"]})"));
    JAGE_CHECK(write(extensions, R"({"recommendations": ["someone.else"], "unwantedRecommendations": ["a.b"]})"));
    (void)w.open("assets/tint.slang");
    const j::Value now = read_json(settings);
    const std::vector<std::string> paths = texts(now.find("slang.additionalSearchPaths")), macros = texts(now.find("slang.predefinedMacros"));
    JAGE_CHECK(now.find("editor.tabSize") != nullptr && now.find("editor.tabSize")->as_int() == 2);
    JAGE_CHECK(paths.size() == 4 && paths[0] == "${workspaceFolder}/mine" && holds(paths, "${workspaceFolder}/cache/code/shaders"));
    // a macro somebody set keeps the value it was given
    JAGE_CHECK(macros.size() > 2 && macros[0] == "MINE" && macros[1] == "JAGE_PROFILE_LOW=1" && std::ranges::count_if(macros, [](const std::string& m) { return m.starts_with("JAGE_PROFILE_LOW"); }) == 1);
    JAGE_CHECK((w.recommended() == std::vector<std::string>{"someone.else", std::string(kExtension)}) && read_json(extensions).find("unwantedRecommendations") != nullptr);
    const std::string once = read(settings);
    (void)w.open("assets/tint.slang");
    JAGE_CHECK(read(settings) == once && w.recommended().size() == 2);

    // comments: the file stays byte for byte, and the Console holds what to set, with the person's own part, until it is there
    const auto warned = [&] {
        std::string last;
        for (const ed::ConsoleEntry& l : w.s.console()) if (l.severity == jage::core::Severity::Warning && l.message.find("settings.json holds comments") != std::string::npos) last = l.message;
        return last;
    };
    const std::string mine = "{\n  // two, as everywhere\n  \"editor.tabSize\": 2, /* \" */\n  \"slang.additionalSearchPaths\": [\"${workspaceFolder}/mine\",],\n}\n";
    JAGE_CHECK(write(settings, mine));
    (void)w.open("assets/tint.slang");
    const std::string told = warned();
    JAGE_CHECK(read(settings) == mine && told.find("${workspaceFolder}/cache/code/shaders/rhi") != std::string::npos && told.find("${workspaceFolder}/mine") != std::string::npos);
    const std::size_t from = told.find("{\"slang"), to = told.rfind('}');
    JAGE_CHECK(from != std::string::npos && to != std::string::npos);
    if (from == std::string::npos || to == std::string::npos) return;
    const std::string added = "{\n  // two, as everywhere\n  \"editor.tabSize\": 2,\n" + told.substr(from + 1, to - from - 1) + ",\n}\n";
    JAGE_CHECK(write(settings, added));
    w.s.clear_console();
    (void)w.open("assets/tint.slang");
    JAGE_CHECK(read(settings) == added && warned().empty());
}

// Rider and Visual Studio open the game's own project with the shader, and find the library in the folder their settings name.
JAGE_TEST(shader_editor, a_shader_opens_with_the_games_project_in_rider) {
    Workspace w("empty", "rider");
    JAGE_CHECK(write(w.at("assets/tint.slang"), kShader) && write(w.at("source/Tinted.csproj"), "<Project />\n"));
    const ed::CommandResult r = w.open("assets/tint.slang");
    const std::vector<std::string> args = texts(r.value.find("args"));
    JAGE_CHECK(args.size() == 4 && args[0] == w.at("source/Tinted.csproj") && args[3] == w.at("assets/tint.slang"));
    JAGE_CHECK(p::exists(w.at("cache/code/shaders/renderer/post_common.slang")) && !p::exists(w.at(".vscode")));
}

// The first shader comes after VS Code was set up for the scripts: the recommendation follows it.
JAGE_TEST(shader_editor, the_first_shader_of_a_project_brings_its_extension) {
    jage::scripting::Toolchain toolchain;
    if (!jage::test::require_csharp(toolchain)) return;
    Workspace w("empty");
    // a script outside the project's own code gets the C# extensions too
    JAGE_CHECK(write(w.at("tools/Helper.cs"), "public static class Helper { }\n"));
    (void)w.open("tools/Helper.cs");
    JAGE_CHECK(holds(w.recommended(), "ms-dotnettools.csharp"));
    JAGE_CHECK(write(w.at("source/Mover.cs"), "public static class Mover { }\n"));
    (void)w.open("source/Mover.cs");
    JAGE_CHECK(p::exists(w.at(".vscode/extensions.json")) && !holds(w.recommended(), kExtension));
    w.s.frame_loop = w.s.watch_in_background = true;
    JAGE_CHECK(write(w.at("assets/tint.slang"), kShader));
    const jage::test::HangDeadline deadline(120.0);
    while (deadline.open() && !holds(w.recommended(), kExtension)) {
        w.s.poll_assets_in_background();
        w.s.tick(0);
        p::sleep_ns(5'000'000);
    }
    JAGE_CHECK(holds(w.recommended(), kExtension));
    // the same through script.open of a window, which writes the files on a job before the code editor starts
    JAGE_CHECK(p::remove_directory(w.at(".vscode")));
    ed::CommandResult r = w.s.run("script.open", obj({{"file", j::Value("assets/tint.slang")}}));
    JAGE_CHECK(r.ok && r.later);
    const jage::test::HangDeadline opening(120.0);
    for (bool over = !r.later; !over && opening.open();) {
        w.s.tick(0);
        if (ed::CommandResult out; r.later(w.s, out)) { r = std::move(out); over = true; }
    }
    w.s.frame_loop = w.s.watch_in_background = false;
    JAGE_CHECK(r.ok && r.value.find("pid") != nullptr && holds(w.recommended(), kExtension));
}

// An engine that moved or was updated leaves a link that leads nowhere, and a shader can come from the repository: the next opening of the project sees to both.
JAGE_TEST(shader_editor, opening_a_project_leads_its_code_editor_to_this_engine_again) {
    for (const bool code : {true, false}) {
        Workspace w("empty", code ? "vscode" : "rider");
        JAGE_CHECK(write(w.at("shaders/tint.slang"), kShader));
        (void)w.open("shaders/tint.slang");
        const std::string link = w.at("cache/code/shaders"), seen = w.at("cache/code/shaders/rhi/bindless.slang");
        const bool stale = p::exists(seen) && p::remove_link(link) && p::create_directory_link(w.dir.child("old engine"), link) && !p::exists(seen);
        JAGE_CHECK(stale);
        if (!stale) return;
        JAGE_CHECK(!code || write(w.at(".vscode/extensions.json"), "{}\n"));
        ed::Session again;
        std::string error;
        again.autosave_enabled = false;
        again.frame_loop = again.watch_in_background = true;
        JAGE_CHECK(again.open_project(w.folder, error));
        const auto done = [&] { return p::exists(seen) && (!code || holds(w.recommended(), kExtension)); };
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && !done(); p::sleep_ns(5'000'000)) again.tick(0);
        JAGE_CHECK(done() && p::exists(w.at(".vscode")) == code);
        again.frame_loop = again.watch_in_background = false;
    }
}

#if defined(JAGE_SLANGD)
namespace {
// A language server over its pipes, asked as the Slang extension asks it: the workspace's settings answer its questions, with ${workspaceFolder} put in.
class LanguageServer {
public:
    LanguageServer(const std::string& workspace, const std::string& away) : workspace_(workspace), settings_(read_json(p::join(workspace, ".vscode/settings.json"))) {
        started_ = p::exists(JAGE_SLANGD) && child_.start(p::ProgramClass::Toolchain, JAGE_SLANGD, {}, away);
        if (!started_) { std::printf("    no language server at %s\n", JAGE_SLANGD); return; }
        const j::Value folder = obj({{"uri", j::Value(p::file_url(workspace))}, {"name", j::Value("game")}});
        (void)ask("initialize", obj({{"processId", j::Value()}, {"rootUri", *folder.find("uri")}, {"workspaceFolders", j::Value(j::Array{folder})},
                                     {"capabilities", obj({{"workspace", obj({{"configuration", j::Value(true)}, {"workspaceFolders", j::Value(true)}})}})}}));
        tell("initialized", j::Value(j::Object{}));
    }
    ~LanguageServer() { child_.kill(); }
    [[nodiscard]] bool started() const { return started_; }

    std::string open(const std::string& file) {
        const std::string uri = p::file_url(file);
        tell("textDocument/didOpen", obj({{"textDocument", obj({{"uri", j::Value(uri)}, {"languageId", j::Value("slang")}, {"version", j::Value(1)}, {"text", j::Value(read(file))}})}}));
        return uri;
    }
    // the answer about the place behind `text` in the file, null without one
    j::Value ask_at(const char* method, const std::string& file, std::string_view text) {
        const std::string all = read(file);
        const std::size_t end = all.find(text) + text.size(), line = all.rfind('\n', end - 1);
        const auto row = static_cast<std::int64_t>(std::count(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(end), '\n'));
        const auto column = static_cast<std::int64_t>(line == std::string::npos ? end : end - line - 1);
        return ask(method, obj({{"textDocument", obj({{"uri", j::Value(p::file_url(file))}})}, {"position", obj({{"line", j::Value(row)}, {"character", j::Value(column)}})}}));
    }
    std::vector<std::string> completes(const std::string& file, std::string_view behind) {
        const j::Value answer = ask_at("textDocument/completion", file, behind);
        const j::Value* const items = answer.type() == j::Type::Object ? answer.find("items") : &answer;
        std::vector<std::string> out;
        if (items != nullptr && items->type() == j::Type::Array) for (const j::Value& i : items->as_array()) if (const j::Value* l = i.find("label")) out.push_back(l->as_string());
        return out;
    }
    // what the server said last about each file, by the file's name
    [[nodiscard]] const std::map<std::string, j::Array>& said() const { return said_; }
    [[nodiscard]] j::Array said_of(const std::string& file) const {
        const auto found = said_.find(file);
        return found == said_.end() ? j::Array{} : found->second;
    }
    void wait_for_word_on(const std::string& file) {
        for (j::Value m; deadline_.open() && said_of(file).empty() && next(m);) {}
    }

private:
    void send(j::Value message) {
        message.set("jsonrpc", j::Value("2.0"));
        const std::string body = j::write_line(message);
        (void)child_.write("Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    }
    void tell(const char* method, j::Value params) { send(obj({{"method", j::Value(method)}, {"params", std::move(params)}})); }
    j::Value ask(const char* method, j::Value params) {
        const std::int64_t id = ++asked_;
        send(obj({{"id", j::Value(id)}, {"method", j::Value(method)}, {"params", std::move(params)}}));
        for (j::Value m; deadline_.open() && next(m);)
            if (const j::Value* of = m.find("id"); m.find("method") == nullptr && of != nullptr && of->as_int() == id) return m.find("result") != nullptr ? *m.find("result") : j::Value();
        std::printf("    the server gave no answer to %s\n", method);
        return {};
    }
    j::Value setting(const std::string& name) const {
        // without the search in every folder of the project, the written paths alone lead to the library
        if (name == "slang.searchInAllWorkspaceDirectories") return j::Value(false);
        const j::Value* const found = settings_.find(name);
        if (found == nullptr) return {};
        if (name != "slang.additionalSearchPaths") return *found;
        constexpr std::string_view kFolder = "${workspaceFolder}";
        j::Array out;
        for (std::string path : texts(found)) {
            if (const std::size_t at = path.find(kFolder); at != std::string::npos) path.replace(at, kFolder.size(), workspace_);
            out.emplace_back(std::move(path));
        }
        return j::Value(std::move(out));
    }
    // one message, a question of the server's answered on the way; false when the server is gone or the time is over
    bool next(j::Value& m) {
        std::size_t head = held_.find("\r\n\r\n");
        for (; head == std::string::npos; head = held_.find("\r\n\r\n")) if (!more()) return false;
        const std::size_t length = held_.find("Content-Length: ");
        const std::size_t size = length < head ? std::strtoull(held_.c_str() + length + 16, nullptr, 10) : 0;
        while (held_.size() < head + 4 + size) if (!more()) return false;
        j::ParseError error;
        const bool parsed = j::parse(std::string_view(held_).substr(head + 4, size), m, error);
        held_.erase(0, head + 4 + size);
        if (!parsed) { std::printf("    the server's message is no JSON: %s\n", error.message.c_str()); return false; }
        const j::Value* const method = m.find("method");
        const j::Value* const params = m.find("params");
        if (method == nullptr) return true;
        if (const j::Value* id = m.find("id")) {
            j::Value answer;
            if (const j::Value* items = method->as_string() == "workspace/configuration" && params != nullptr ? params->find("items") : nullptr) {
                j::Array values;
                for (const j::Value& i : items->as_array()) values.push_back(setting(i.find("section")->as_string()));
                answer = j::Value(std::move(values));
            }
            send(obj({{"id", *id}, {"result", std::move(answer)}}));
        } else if (method->as_string() == "textDocument/publishDiagnostics" && params != nullptr) {
            const std::string uri = params->find("uri")->as_string();
            said_[uri.substr(uri.rfind('/') + 1)] = params->find("diagnostics")->as_array();
        }
        return true;
    }
    bool more() { return deadline_.open() && child_.read(held_, 200); }

    std::string workspace_, held_;
    j::Value settings_;
    p::Process child_;
    std::map<std::string, j::Array> said_;
    std::int64_t asked_ = 0;
    bool started_ = false;
    const jage::test::HangDeadline deadline_{120.0};
};

bool is_error(const j::Value& d) { const j::Value* s = d.find("severity"); return s == nullptr || s->as_int() == 1; }
void print(const std::string& file, const j::Array& said) { for (const j::Value& d : said) std::printf("    %s: %s\n", file.c_str(), j::write_line(d).c_str()); }
}  // namespace

// Bug: a .slang file opened in VS Code or Cursor had no completion, and every import of the engine's library was an error there.
JAGE_TEST(shader_editor, a_language_server_reads_a_projects_shader_with_the_engines_library) {
    Workspace w("game");
    const std::string tint = w.at("assets/shaders/tint.slang"), broken = w.at("assets/shaders/broken.slang");
    std::string mistake(kShader);
    mistake.replace(mistake.find("i.uv"), 4, "i.uw");
    JAGE_CHECK(write(tint, kShader) && write(broken, mistake));
    (void)w.open("assets/shaders/tint.slang");
    JAGE_CHECK(holds(w.recommended(), kExtension) && holds(w.recommended(), "ms-dotnettools.csharp") == jage::scripting::clr_available());

    LanguageServer server(w.folder, w.dir.path());
    JAGE_CHECK(server.started());
    if (!server.started()) return;
    (void)server.open(tint);
    const std::vector<std::string> modules = server.completes(tint, "import "), members = server.completes(tint, "feature_color(i.");
    JAGE_CHECK(holds(modules, "feature") && holds(modules, "post_common") && holds(modules, "bindless"));
    JAGE_CHECK(holds(members, "uv") && holds(members, "position"));
    const j::Value hover = server.ask_at("textDocument/hover", tint, "linear_to"), place = server.ask_at("textDocument/definition", tint, "sample_bind");
    JAGE_CHECK(j::write_line(hover).find("linear_to_srgb(float3 c)") != std::string::npos);
    JAGE_CHECK(j::write_line(place).find("rhi/bindless.slang") != std::string::npos);
    // the word on the second file comes with all there is to say about the first
    (void)server.open(broken);
    (void)server.ask_at("textDocument/hover", broken, "linear_to");
    (void)server.ask_at("textDocument/hover", tint, "linear_to");
    server.wait_for_word_on("broken.slang");
    (void)server.ask_at("textDocument/hover", tint, "linear_to");
    const j::Array said = server.said_of("broken.slang");
    JAGE_CHECK(said.size() == 1 && is_error(said[0]) && said[0].find("range")->find("start")->find("line")->as_int() == 4);
    if (said.size() != 1) print("broken.slang", said);
    for (const auto& [file, all] : server.said()) {
        if (file == "broken.slang") continue;
        JAGE_CHECK(all.empty());  // of the library too: a macro it lacks is a warning there
        print(file, all);
    }
}
#endif
