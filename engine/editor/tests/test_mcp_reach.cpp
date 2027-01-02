// What an MCP caller's paths reach (manual 14, "What an MCP caller reaches"): the open project and the server's roots, one test per refusal class.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "held_flush.hpp"
#include "package_fixture.hpp"
#include "engine_parts.hpp"
#include "jage/assets/http.hpp"
#include "jage/assets/library.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/project_json.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/core/command.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/crash_view.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/annotate.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace ann = jage::player::annotate;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

constexpr const char* kSentinel = "the starter's own file\n";

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

struct EnvVar {
    std::string name, before;
    bool had = false;
    EnvVar(const char* n, std::string_view value) : name(n) { had = p::get_env(name, before); JAGE_CHECK(p::set_env(name, value)); }
    ~EnvVar() { (void)(had ? p::set_env(name, before) : p::unset_env(name)); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
};

// A project, a folder beside it whose one file no tool may change, and an MCP server on the session.
struct Fixture {
    jage::test::TempDir project_dir, outside_dir;
    std::string root, outside;
    ed::Session s;
    explicit Fixture(const char* tag) : project_dir(tag, false), outside_dir(std::string(tag) + "-outside"), root(project_dir.path()), outside(outside_dir.path()) {
        std::string error;
        if (!jage::scene::Project::create(root, "demo", error)) std::printf("    %s\n", error.c_str());
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;  // cli.* tools run jage as a child
        if (!s.open_project(root, error)) std::printf("    %s\n", error.c_str());
        if (!p::write_text(p::join(outside, "own.txt"), kSentinel)) std::printf("    cannot write the sentinel\n");
    }
    [[nodiscard]] bool outside_untouched() const {
        std::vector<p::FileInfo> entries;
        std::string text;
        return p::list_directory(outside, entries) && entries.size() == 1 && entries[0].name == "own.txt" && p::read_text(p::join(outside, "own.txt"), text) && text == kSentinel;
    }
};

// one tools/call: whether it failed, and the text it answered
struct Answer { bool error = true; std::string text; };
Answer call(ed::McpServer& server, const char* tool, j::Value args) {
    const j::Value request = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(3)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}});
    const std::string line = server.handle(j::write(request));
    j::Value response;
    j::ParseError perr;
    const j::Value* result = j::parse(line, response, perr) ? response.find("result") : nullptr;
    if (result == nullptr || result->find("content") == nullptr || result->find("content")->as_array().empty()) return {true, line};
    return {result->find("isError") != nullptr && result->find("isError")->as_bool(), result->find("content")->as_array().front().find("text")->as_string()};
}
bool refused(const Answer& a, const char* needle) {
    if (!a.error) { std::printf("    accepted where a refusal was expected: %s\n", a.text.c_str()); return false; }
    if (a.text.find(needle) == std::string::npos) { std::printf("    refusal without \"%s\": %s\n", needle, a.text.c_str()); return false; }
    return true;
}
bool served(const Answer& a) {
    if (a.error) std::printf("    refused where it should run: %s\n", a.text.c_str());
    return !a.error;
}
// a command log of `entries` as session.log writes one, and the entry of a cli.* tool
bool write_log(const std::string& file, std::initializer_list<j::Value> entries) {
    std::string text;
    for (const j::Value& e : entries) text += j::write_line(e);
    return p::write_text(file, text);
}
j::Value cli_entry(const char* tool, const std::string& args) { return obj({{"command", j::Value(tool)}, {"params", obj({{"args", j::Value(args)}})}}); }
// a folder's entries below it with their size, time and text: what a refused call leaves as it was
std::string folder_state(const std::string& folder) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(folder, entries)) return "unreadable";
    std::sort(entries.begin(), entries.end(), [](const p::FileInfo& x, const p::FileInfo& y) { return x.name < y.name; });
    std::string out;
    for (const p::FileInfo& e : entries) {
        const std::string full = p::join(folder, e.name);
        std::string text;
        if (!e.directory) (void)p::read_text(full, text);
        p::FileInfo now = e;
        (void)p::stat(full, now);  // NTFS brings a listing's size and time up to date only when the file is next opened
        out += e.name + " " + std::to_string(now.size) + " " + std::to_string(now.modified_ns) + "\n" + (e.directory ? folder_state(full) : text + "\n");
    }
    return out;
}

}  // namespace

// session.log and player.protocol.summary took any absolute path from an MCP caller; a typed caller keeps its own files.
JAGE_TEST(mcp_reach, an_absolute_path_outside_the_project_is_refused_through_mcp_and_kept_for_a_typed_caller) {
    Fixture f("reach-absolute");
    ed::McpServer server(f.s);
    JAGE_CHECK(refused(call(server, "session.log", obj({{"file", j::Value(p::join(f.outside, "agent.log"))}})), "lies outside the folders this MCP server may reach"));
    JAGE_CHECK(refused(call(server, "player.protocol.summary", obj({{"file", j::Value(p::join(f.outside, "own.txt"))}})), "lies outside the folders this MCP server may reach"));
    JAGE_CHECK(refused(call(server, "world.snapshot", obj({{"file", j::Value(p::join(f.outside, "w.snap"))}, {"scenario", j::Value("ecs-churn")}, {"steps", j::Value(2)}})), "lies outside"));
    JAGE_CHECK(f.outside_untouched());
    // inside the project an absolute path is served, and the log goes through the project's folder handles
    JAGE_CHECK(served(call(server, "session.log", obj({{"file", j::Value(p::join(f.root, "agent.log"))}}))) && p::exists(p::join(f.root, "agent.log")));
    const jage::test::TempDir elsewhere("reach-absolute-typed");
    JAGE_CHECK(f.s.run("session.log", obj({{"file", j::Value(p::join(elsewhere.path(), "typed.log"))}})).ok && p::exists(p::join(elsewhere.path(), "typed.log")));
}

// An MCP caller's picture stays below the project, whatever folder the person chose.
JAGE_TEST(mcp_reach, a_picture_through_mcp_lands_in_the_project_and_not_in_the_persons_folder) {
    Fixture f("reach-picture");
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    f.s.picture_options.folder = f.outside;
    std::string error;
    JAGE_CHECK(f.s.open_scene("main", error) != nullptr || f.s.create_scene("main", false, error) != nullptr);
    ed::McpServer server(f.s);
    const Answer made = call(server, "view.screenshot", obj({{"view", j::Value("scene")}}));
    std::printf("    %s\n", made.text.c_str());
    std::vector<p::FileInfo> files;
    JAGE_CHECK(served(made) && p::list_directory(p::join(f.root, "cache/pictures"), files) && files.size() == 1 && files[0].name.ends_with(".png"));
    JAGE_CHECK(f.outside_untouched());
}

// A path that started in the project and climbed out with '..' was taken as given.
JAGE_TEST(mcp_reach, a_path_with_a_dot_dot_segment_is_refused_through_mcp) {
    Fixture f("reach-dotdot");
    ed::McpServer server(f.s);
    const std::string up = f.root + "/../" + std::string(p::file_name(f.outside)) + "/agent.log";
    JAGE_CHECK(refused(call(server, "session.log", obj({{"file", j::Value(up)}})), "has a '..' segment"));
    JAGE_CHECK(refused(call(server, "viewport.render", obj({{"out", j::Value(f.root + "/renders/../../" + std::string(p::file_name(f.outside)) + "/shot.png")}})), "has a '..' segment"));
    JAGE_CHECK(f.outside_untouched());
}

// An absolute path below the project through a folder link that leads out was followed; on Windows the link is a junction.
JAGE_TEST(mcp_reach, a_path_through_a_link_that_leads_out_is_refused_through_mcp) {
    Fixture f("reach-link");
    if (!p::create_directory_link(f.outside, p::join(f.root, "away"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    ed::McpServer server(f.s);
    JAGE_CHECK(refused(call(server, "session.log", obj({{"file", j::Value(p::join(f.root, "away/agent.log"))}})), "lies outside"));
    JAGE_CHECK(refused(call(server, "player.protocol.summary", obj({{"file", j::Value(p::join(f.root, "away/own.txt"))}})), "lies outside"));
    JAGE_CHECK(f.outside_untouched());
}

// Bug: source, builds or annotations as a link out of the project was written through for an MCP caller; what a person starts keeps their link.
JAGE_TEST(mcp_reach, a_fixed_folder_that_links_out_is_written_by_a_person_and_never_through_mcp) {
    Fixture f("reach-fixed");
    for (const char* folder : {"source", "builds", "annotations"}) {
        const std::string there = p::join(f.outside, folder), own = p::join(f.root, folder);
        if (!p::create_directories(there) || (p::exists(own) && !p::remove_directory(own)) || !p::create_directory_link(there, own)) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    }
    std::string error;
    ann::Item item;
    item.id = "crate";
    item.title = "Crate";
    JAGE_CHECK(ann::write_item(p::join(f.root, "annotations"), item, error));
    const std::string before = folder_state(f.outside);
    ed::McpServer server(f.s);
    const std::pair<const char*, std::pair<const char*, j::Value>> calls[] = {
        {"script.new", {"source", obj({{"kind", j::Value("cs")}, {"name", j::Value("Reach")}})}},
        {"build.ship", {"builds", j::Value(j::Object{})}},
        {"build.run", {"builds", j::Value(j::Object{})}},
        {"annotate.resolve", {"annotations", obj({{"id", j::Value("crate")}})}},
    };
    for (const auto& [tool, folder_args] : calls) {
        const std::string leads = p::detail::quoted(p::resolved_path(p::join(f.outside, folder_args.first)));
        JAGE_CHECK(refused(call(server, tool, folder_args.second), ("to " + leads + ", outside its root").c_str()));
        JAGE_CHECK(folder_state(f.outside) == before);
    }
    const auto run = [&f](const char* command, const j::Value& args) {
        const ed::CommandResult r = f.s.run(command, args);
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        return r.ok;
    };
    JAGE_CHECK(run("script.new", calls[0].second.second) && p::exists(p::join(f.outside, "source/Reach.cs")));
    JAGE_CHECK(run("annotate.resolve", calls[3].second.second) && ann::read_item(p::join(f.outside, "annotations"), "crate", item, error) && item.status == "resolved");
    // the starter's --allow names the folder the link leads to
    ed::McpServer allowed(f.s, ed::ToolSurface::Full, {{p::join(f.outside, "source")}, {}});
    JAGE_CHECK(served(call(allowed, "script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Allowed")}}))) && p::exists(p::join(f.outside, "source/Allowed.cs")));
}

// The same for the files a compile or script.open writes first: the C# project files and the code editor's settings.
JAGE_TEST(mcp_reach, project_files_and_editor_settings_go_through_a_persons_link_and_never_through_mcp) {
    Fixture f("reach-code");
    for (const char* folder : {"source", ".vscode"}) {
        const std::string there = p::join(f.outside, folder), own = p::join(f.root, folder);
        if (!p::create_directories(there) || (p::exists(own) && !p::remove_directory(own)) || !p::create_directory_link(there, own)) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    }
    JAGE_CHECK(p::write_text(p::join(f.outside, "source/Reach.cs"), "public static class Reach { }\n"));
    const std::string before = folder_state(f.outside);
    std::string error;
    {
        const jage::core::McpCallScope caller;
        const p::ConfinementScope held({{p::resolved_path(f.root)}, {}});
        JAGE_CHECK(!jage::scripting::write_project_files(f.root, error) && error.find("goes through the link") != std::string::npos);
        error.clear();
        JAGE_CHECK(!jage::scripting::write_ide_settings(f.root, error) && error.find("goes through the link") != std::string::npos);
    }
    JAGE_CHECK(folder_state(f.outside) == before);
    const bool written = jage::scripting::write_project_files(f.root, error);
    if (!written) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(written && p::exists(p::join(f.outside, "source/demo.csproj")));
    jage::scripting::Toolchain tc;
    if (jage::test::require_csharp(tc)) {
        const bool settings = jage::scripting::write_ide_settings(f.root, error);
        if (!settings) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(settings && p::exists(p::join(f.outside, ".vscode/settings.json")) && p::exists(p::join(f.outside, ".vscode/extensions.json")));
    }
    // with the project files there an MCP caller's compile has nothing to write through the link it may read
    const jage::core::McpCallScope caller;
    const p::ConfinementScope held({{p::resolved_path(f.root)}, {p::resolved_path(p::join(f.outside, "source"))}});
    JAGE_CHECK(jage::scripting::write_project_files(f.root, error));
}

// Bug: a build into an --allow folder itself kept its symbols in the folder beside it and removed those of older builds there.
JAGE_TEST(mcp_reach, a_build_into_an_allowed_folder_keeps_no_symbols_beside_it_through_mcp) {
    Fixture f("reach-symbols");
    const jage::test::TempDir around("reach-symbols-out");
    const std::string out = p::join(around.path(), "out"), beside = p::join(p::resolved_path(around.path()), "symbols");
    JAGE_CHECK(p::create_directories(out));
    ed::McpServer server(f.s, ed::ToolSurface::Full, {{out}, {}});
    JAGE_CHECK(refused(call(server, "build.run", obj({{"out", j::Value(out)}})), (p::detail::quoted(beside) + " lies outside").c_str()));
    JAGE_CHECK(!p::exists(beside) && folder_state(out).empty());
}

// The engine's own docs and templates are read roots: a read there is served, a write and the same read elsewhere are refused.
JAGE_TEST(mcp_reach, a_read_of_the_engines_own_docs_is_served_through_mcp_and_a_write_there_is_refused) {
    Fixture f("reach-engine");
    const jage::test::TempDir engine("reach-engine-root");
    JAGE_CHECK(p::create_directories(p::join(engine.path(), "docs")) && p::write_text(p::join(engine.path(), "docs/empty.log"), ""));
    ed::McpServer server(f.s);
    server.docs_root = engine.path();
    JAGE_CHECK(served(call(server, "session.replay", obj({{"log", j::Value(p::join(engine.path(), "docs/empty.log"))}}))));
    JAGE_CHECK(refused(call(server, "session.log", obj({{"file", j::Value(p::join(engine.path(), "docs/agent.log"))}})), "may write"));
    JAGE_CHECK(!p::exists(p::join(engine.path(), "docs/agent.log")));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(p::join(f.outside, "own.txt"))}})), "lies outside the folders this MCP server may reach"));
    JAGE_CHECK(f.outside_untouched());
}

// The engine's own crash reports lie in the user's data folder: a client reads them by name, and a finished game's are refused in words.
JAGE_TEST(mcp_reach, the_engines_crash_reports_are_read_through_mcp_and_a_finished_games_are_refused_in_words) {
    Fixture f("reach-crash");
    f.s.jage_program = JAGE_CLI_BINARY;
    const jage::test::TempDir data("reach-crash-data");
    std::string before, error;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", before);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", data.path()));
    std::vector<std::string> folders;
    JAGE_CHECK(p::crash_folders("", folders, error) && folders.size() == 1 && folders[0].starts_with(data.path()));
    if (folders.size() == 1) {
        const std::string name = "20261224T120000Z-editor-41.txt", report = "jage-crash 2\nrole editor\ncommand -\nbuild -\nengine 0.9.1\nplatform x\nproject Moon Base\nprocess 41 1700000000000\n"
                                                                            "time 1700000100\nreason unknown\nmemory 1 1\nlog-left-out 0\nend\n";
        const std::string beside(p::parent_path(folders[0]));
        JAGE_CHECK(p::create_directories(folders[0]) && p::write_text(p::join(folders[0], name), report) && p::write_text(p::join(beside, "20261224T130000Z-editor-42.txt"), report));
        const std::string state = folder_state(beside);
        ed::McpServer server(f.s);
        server.take_seat(1);
        const Answer list = call(server, "crash.list", obj({})), show = call(server, "crash.show", obj({{"report", j::Value(name)}})), reveal = call(server, "crash.reveal", obj({}));
        JAGE_CHECK(served(list) && list.text.find(name) != std::string::npos && list.text.find("Moon Base") != std::string::npos && list.text.find("editor-42") == std::string::npos);
        JAGE_CHECK(served(show) && show.text.find("Moon Base") != std::string::npos);
        j::Value answer;
        j::ParseError perr;
        JAGE_CHECK(served(reveal) && j::parse(reveal.text, answer, perr) && answer.find("opened") != nullptr && !answer.find("opened")->as_bool());
        JAGE_CHECK(refused(call(server, "crash.show", obj({{"report", j::Value("../20261224T130000Z-editor-42.txt")}})), "no crash report"));
        JAGE_CHECK(refused(call(server, "crash.list", obj({{"game", j::Value(true)}})), "an MCP call does not reach"));
        JAGE_CHECK(refused(call(server, "crash.show", obj({{"game", j::Value(true)}})), "an MCP call does not reach"));
        // the command of the same name in a child of the call
        const Answer listed = call(server, "cli.crash", obj({{"args", j::Value("list")}})), shown = call(server, "cli.crash", obj({{"args", j::Value("show last")}}));
        JAGE_CHECK(served(listed) && listed.text.find(name) != std::string::npos);
        JAGE_CHECK(served(shown) && shown.text.find("Moon Base") != std::string::npos);
        JAGE_CHECK(call(server, "cli.crash", obj({{"args", j::Value("list --game demo")}})).text.find("an MCP call does not reach") != std::string::npos);
        const Answer named = call(server, "cli.crash", obj({{"args", j::Value("reveal --json")}}));
        j::Value output;
        JAGE_CHECK(served(named) && j::parse(named.text, answer, perr) && answer.find("output") != nullptr && j::parse(answer.find("output")->as_string(), output, perr));
        JAGE_CHECK(output.find("opened") != nullptr && !output.find("opened")->as_bool());
        JAGE_CHECK(folder_state(beside) == state);
    }
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", before) : p::unset_env("JAGE_USER_DATA_DIR"));
    JAGE_CHECK(f.outside_untouched());
}

// cli.* tools ran any command line: a session of their own, a tool folder, a path anywhere; build.run took a tool folder.
JAGE_TEST(mcp_reach, a_cli_tool_takes_paths_in_the_project_only_and_opens_no_session_of_its_own) {
    Fixture f("reach-cli");
    ed::McpServer server(f.s);
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    JAGE_CHECK(refused(call(server, "cli.edit", obj({{"args", j::Value("list")}})), "starts an editor session or server of its own"));
    // the inner command line and its --help are the other engine's: the call would end this server
    for (const char* inner : {"exec 7a8b9c0d1e2f mcp", "exec 7a8b9c0d1e2f version", "exec 7a8b9c0d1e2f version --help", "--batch-mode exec 7a8b9c0d1e2f version",
                              "--jobs 2 --batch-mode exec 7a8b9c0d1e2f mcp", "--jobs exec exec 7a8b9c0d1e2f"})
        JAGE_CHECK(refused(call(server, "cli.engine", obj({{"args", j::Value(inner)}})), "puts another engine in this server's place"));
    JAGE_CHECK(refused(call(server, "cli.engine", obj({{"args", j::Value("devices --sdk " + f.outside)}})), "names no tool folder"));
    JAGE_CHECK(refused(call(server, "cli.version", obj({{"args", j::Value("--out=" + p::join(f.outside, "v.txt"))}})), "lies outside"));
    JAGE_CHECK(refused(call(server, "cli.version", obj({{"args", j::Value("../" + std::string(p::file_name(f.outside)))}})), "has a '..' segment"));
    JAGE_CHECK(served(call(server, "cli.version", obj({{"args", j::Value("")}}))));
    JAGE_CHECK(served(call(server, "cli.edit", obj({{"args", j::Value("--help")}}))));
    // an editor tool names no tool folder either, inside the project or not
    JAGE_CHECK(refused(call(server, "build.run", obj({{"platform", j::Value("android")}, {"options", obj({{"sdk", j::Value(p::join(f.root, "sdk"))}})}})), "starts no program or tool folder it names"));
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.outside_untouched());
}

// jage mcp answered with the exit code alone: the text stood on the protocol stream and the reason of a failure in the server's log.
JAGE_TEST(mcp_reach, a_cli_tool_answers_with_what_the_command_printed_and_why_it_failed) {
    Fixture f("reach-output");
    ed::McpServer server(f.s);
    const EnvVar token("REACH_OUTPUT_TOKEN", "JAGE Engine");  // a value the command prints
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root) && p::write_text(p::join(f.root, "taken"), "a file\n"));
    const Answer version = call(server, "cli.version", obj({{"args", j::Value("")}}));
    JAGE_CHECK(served(version) && version.text.find("\"output\"") != std::string::npos);
    JAGE_CHECK(version.text.find("<REACH_OUTPUT_TOKEN> ") != std::string::npos && version.text.find("JAGE Engine") == std::string::npos);
    const Answer failed = call(server, "cli.docs", obj({{"args", j::Value("--out taken")}}));
    j::Value answer;
    j::ParseError perr;
    JAGE_CHECK(refused(failed, "docs: cannot write an output file") && j::parse(failed.text, answer, perr));
    JAGE_CHECK(answer.find("exit_code") != nullptr && answer.find("exit_code")->as_int() == 1 && answer.find("diagnostics") != nullptr);
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.outside_untouched());
}

// A tool outlived a jage mcp its client killed: cli.serve, cli.play and the two servers stayed for ever and held their port.
JAGE_TEST(mcp_reach, a_cli_tool_ends_when_its_server_is_killed) {
    const jage::test::TempDir folder("reach-killed");
    std::uint16_t port = 0;
    {
        p::TcpListener probe;
        JAGE_CHECK(probe.listen("127.0.0.1", 0));
        port = probe.port();
    }
    const auto serves = [&](bool wanted) {
        for (const std::int64_t until = p::monotonic_ns() + 60'000'000'000; p::monotonic_ns() < until; p::sleep_ns(50'000'000))
            if (p::TcpStream s; s.connect("127.0.0.1", port, 1000) == wanted) return true;
        return false;
    };
    p::Process server;
    const std::string_view args[] = {"mcp", "--allow", folder.path()};
    JAGE_CHECK(server.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, folder.path()));
    const j::Value tool = obj({{"name", j::Value("cli.cache-server")}, {"arguments", obj({{"args", j::Value("--dir cache --open --once --port " + std::to_string(port))}})}});
    JAGE_CHECK(server.write(j::write_line(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")}, {"params", tool}}))));
    const bool started = serves(true);
    server.kill();
    (void)server.wait(10000);
    const bool ended = serves(false);
    JAGE_CHECK(started && ended);
    jage::assets::http::Response r;  // --once: a server left behind ends with its first answer
    if (!ended) (void)jage::assets::http::request("GET", "http://127.0.0.1:" + std::to_string(port) + "/", {}, r);
}

// A long text filled the caller's context, or was lost: its start and end are in the answer, the whole in a file, and no secret in either.
JAGE_TEST(mcp_reach, a_long_text_of_a_command_is_cut_in_the_middle_and_kept_whole_in_a_file) {
    const jage::test::TempDir home("reach-long");
    const EnvVar data("JAGE_USER_DATA_DIR", home.path()), key("REACH_LONG_API_KEY", "k7-\"quoted\"-value"), plain("REACH_LONG_PLAIN", "n9-named-value"), other("REACH_LONG_OTHER", "o4-option-value");
    std::string text = "the first line\n";
    for (int i = 0; i < 20000; ++i) text += "line " + std::to_string(i) + (i % 5000 == 2 ? " holds k7-\"quoted\"-value, in JSON k7-\\\"quoted\\\"-value\n" : "\n");
    text += "why it failed\n";
    std::string shown, file, whole;
    const jage::test::TempDir project("reach-long-project");
    for (int call_number = 0; call_number < 25; ++call_number) {
        j::Object value;
        {
            const p::ConfinementScope children({{project.path()}, {}});  // as a call holds it: the engine's folder is outside
            ed::add_mcp_text(value, "output", "render", text);
        }
        const j::Value answer(std::move(value));
        JAGE_CHECK(answer.find("output") != nullptr && answer.find("output_bytes") != nullptr && answer.find("output_file") != nullptr);
        if (answer.find("output_file") == nullptr) return;
        shown = answer.find("output")->as_string();
        file = answer.find("output_file")->as_string();
        JAGE_CHECK(p::read_text(file, whole) && answer.find("output_bytes")->as_int() == static_cast<std::int64_t>(whole.size()));
    }
    JAGE_CHECK(shown.size() < 66000 && shown.starts_with("the first line\nline 0\n") && shown.ends_with("line 19999\nwhy it failed\n"));
    JAGE_CHECK(shown.find(" bytes left out here; the whole text: " + file + "]\nline ") != std::string::npos);
    JAGE_CHECK(whole.size() > 200000 && whole.find("quoted") == std::string::npos && whole.find("line 2 holds <REACH_LONG_API_KEY>, in JSON <REACH_LONG_API_KEY>\n") != std::string::npos);
    std::vector<p::FileInfo> kept;
    JAGE_CHECK(p::is_owner_only(file) && p::list_directory(p::parent_path(file), kept) && kept.size() == 20);
    j::Object small;
    ed::add_mcp_text(small, "output", "render", "fine \xE4\n");
    JAGE_CHECK(small.size() == 1 && small[0].second.as_string() == "fine \xEF\xBF\xBD\n");
    // a variable whose name says nothing is masked when the command line names it for a secret
    const std::string_view line[] = {"build", "--pack-key", "main=env:REACH_LONG_PLAIN", "--tls-password-env", "REACH_LONG_OTHER"};
    j::Object named;
    ed::add_mcp_text(named, "output", "build", "n9-named-value o4-option-value\n", p::secret_variables_named(line));
    JAGE_CHECK(named.size() == 1 && named[0].second.as_string() == "<REACH_LONG_PLAIN> <REACH_LONG_OTHER>\n");
}

// An editor started from the Dock or a launcher has / or another folder as its working folder, and refused every cli.* tool of its clients.
JAGE_TEST(mcp_reach, an_attached_editors_cli_tool_runs_in_the_open_project_whatever_the_editors_working_folder) {
    Fixture f("reach-attached");
    const jage::test::TempDir readable("reach-attached-read"), allowed("reach-attached-allow");
    ed::McpServer server(f.s, ed::ToolSurface::Full, {{allowed.path()}, {readable.path()}});
    server.take_seat(1);
    const std::string here = p::current_directory();
    int number = 0;
    for (const std::string& start : {std::string("/"), f.outside}) {
        JAGE_CHECK(p::set_current_directory(start));
        const std::string name = "api" + std::to_string(++number);
        JAGE_CHECK(p::create_directories(p::join(f.root, name)));  // the command makes no folder
        JAGE_CHECK(served(call(server, "cli.docs", obj({{"args", j::Value("--out " + name)}}))));
        JAGE_CHECK(p::exists(p::join(f.root, name + "/cli.md")));  // the relative path opened in the project, not in the editor's folder
        const Answer version = call(server, "cli.version", obj({{"args", j::Value("")}}));
        JAGE_CHECK(served(version) && version.text.find("\"output\"") != std::string::npos);
        JAGE_CHECK(refused(call(server, "cli.profile", obj({{"args", j::Value("--out \"" + p::join(f.outside, "v.txt") + "\"")}})), "lies outside"));
        JAGE_CHECK(refused(call(server, "cli.profile", obj({{"args", j::Value("--out \"" + p::join(readable.path(), "v.txt") + "\"")}})), "lies outside"));
        JAGE_CHECK(refused(call(server, "cli.profile", obj({{"args", j::Value("--out ../v.txt")}})), "has a '..' segment"));
        JAGE_CHECK(refused(call(server, "cli.edit", obj({{"args", j::Value("list")}})), "starts an editor session or server of its own"));
    }
    // jage mcp keeps its rule, and an editor without a project says what to do, an --allow folder or not
    ed::McpServer alone(f.s);
    JAGE_CHECK(refused(call(alone, "cli.version", obj({{"args", j::Value("")}})), "start the server in the project folder"));
    ed::Session empty;
    empty.jage_program = JAGE_CLI_BINARY;
    ed::McpServer closed(empty, ed::ToolSurface::Full, {{allowed.path()}, {}});
    closed.take_seat(1);
    JAGE_CHECK(refused(call(closed, "cli.version", obj({{"args", j::Value("")}})), "open a project in the editor first"));
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.outside_untouched() && folder_state(readable.path()).empty() && folder_state(allowed.path()).empty());
}

// A child's capture holds nothing of the editor: an attached client's cli.profile writes the editor's own zones, into the project.
JAGE_TEST(mcp_reach, an_attached_clients_profile_holds_the_editors_zones_and_lands_in_the_project) {
    Fixture f("reach-profile");
    f.s.jage_program = JAGE_CLI_BINARY;
    ed::McpServer server(f.s);
    server.take_seat(1);
    const std::string here = p::current_directory();
    const jage::core::ProfilerConsumer consumer;
    { JAGE_PROFILE_ZONE("reach.editor_marker", "editor"); }
    JAGE_CHECK(p::set_current_directory("/"));
    for (const char* args : {"", "--out capture.txt"}) {
        JAGE_CHECK(served(call(server, "cli.profile", obj({{"args", j::Value(args)}}))));
        std::string text;
        JAGE_CHECK(p::read_text(p::join(f.root, *args == '\0' ? "profile.txt" : "capture.txt"), text) && text.find("reach.editor_marker") != std::string::npos);
    }
    // the default name is held to the project too: a link of that name that leads out is not followed
#if !defined(_WIN32)
    JAGE_CHECK(p::remove_file(p::join(f.root, "profile.txt")) && ::symlink(p::join(f.outside, "own.txt").c_str(), p::join(f.root, "profile.txt").c_str()) == 0);
    JAGE_CHECK(refused(call(server, "cli.profile", obj({{"args", j::Value("")}})), "lies outside"));
#endif
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.outside_untouched());
}

// '/' is a key of the Game View as well as an absolute path; the parameter says which.
JAGE_TEST(mcp_reach, a_key_that_reads_as_an_absolute_path_reaches_its_command) {
    Fixture f("reach-key");
    ed::McpServer server(f.s);
    for (const char* key : {"/", "Space"}) JAGE_CHECK(call(server, "game.key", obj({{"key", j::Value(key)}})).text.find("lies outside") == std::string::npos);
    JAGE_CHECK(ed::full_surface_reason("game.key", obj({{"key", j::Value("/")}})).find("names a path outside") == std::string::npos);
}

#if !defined(_WIN32)
// Bug: "<project>\\profile.txt" was checked as a path in the project and written beside it, where a backslash is a letter of the name.
JAGE_TEST(mcp_reach, a_backslash_after_the_project_never_writes_beside_it_through_mcp) {
    Fixture f("reach-backslash");
    ed::McpServer server(f.s);
    const std::string root = p::resolved_path(f.root), beside = root + "\\profile.txt";
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    JAGE_CHECK(refused(call(server, "cli.profile", obj({{"args", j::Value("--out \"" + beside + "\"")}})), "lies outside"));
    JAGE_CHECK(p::set_current_directory(here));
    if (p::exists(beside)) std::printf("    written: %s\n", beside.c_str());
    JAGE_CHECK(!p::exists(beside));
    // an editor tool's path parameter refuses the letter by name, inside the project too
    for (const std::string& given : {root + "/logs\\agent.log", std::string("logs\\agent.log")})
        JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(given)}})), "holds a backslash"));
}
#endif

// A cli.* tool's arguments may be outputs, so one in a folder the caller may only read is refused, which a jage child would take.
JAGE_TEST(mcp_reach, a_cli_tool_takes_no_argument_in_a_folder_the_caller_may_only_read) {
    Fixture f("reach-cli-read");
    const jage::test::TempDir readable("reach-cli-read-only");
    ed::McpServer server(f.s, ed::ToolSurface::Full, {{}, {readable.path()}});
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    JAGE_CHECK(refused(call(server, "cli.version", obj({{"args", j::Value("--out=" + p::join(readable.path(), "v.txt"))}})), "lies outside"));
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(folder_state(readable.path()).empty());
}

// A project of another engine: the caller reads both engines, nothing is asked, started or updated, and the open project stays.
JAGE_TEST(mcp_reach, a_project_of_another_engine_is_refused_through_mcp_with_both_engines_and_nothing_to_run) {
    Fixture f("reach-pin");
    const std::string other = p::join(f.root, "other");
    std::string error, text;
    JAGE_CHECK(jage::scene::Project::create(other, "other", error) && p::read_text(p::join(other, "project.json"), text));
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text, doc, perr));
    jage::core::set_project_engine(doc, obj({{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"revision", j::Value(1)}}));
    JAGE_CHECK(p::write_text(p::join(other, "project.json"), j::write(doc) + "\n"));
    const std::string before = [&] { std::string was; (void)p::read_text(p::join(other, "project.json"), was); return was; }();
    bool asked = false;
    f.s.ask_engine_pin = [&](const jage::core::EnginePinCheck&) { asked = true; return ed::Session::EnginePinChoice::Update; };
    ed::McpServer server(f.s);
    const Answer a = call(server, "project.open", obj({{"folder", j::Value(other)}}));
    JAGE_CHECK(refused(a, "222233334444") && refused(a, "starts no other engine"));
    JAGE_CHECK(a.text.find("jage engine") == std::string::npos && a.text.find("project update") == std::string::npos && a.text.find("project.update") == std::string::npos);
    JAGE_CHECK(!asked && !f.s.handed_off_to_engine && f.s.has_project() && p::normalize(f.s.project_folder()) == p::normalize(f.root));
    JAGE_CHECK(p::read_text(p::join(other, "project.json"), text) && text == before);
}

// project.open without a folder, or with an empty one, opened the server's working folder: a project outside every root.
JAGE_TEST(mcp_reach, a_project_open_without_a_folder_is_refused_through_mcp) {
    Fixture f("reach-open");
    const jage::test::TempDir other("reach-open-here", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(other.path(), "elsewhere", error));
    ed::McpServer server(f.s);
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(other.path()));
    JAGE_CHECK(refused(call(server, "project.open", j::Value(j::Object{})), "a path is required"));
    JAGE_CHECK(refused(call(server, "project.open", obj({{"folder", j::Value("")}})), "a path is required"));
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.s.project() != nullptr && f.s.project()->name() == "demo");
}

// A relative feed folder of package.search was read from the server's working folder, through a link that leads out too.
JAGE_TEST(mcp_reach, a_relative_feed_folder_is_taken_below_the_project_through_mcp) {
    Fixture f("reach-feed");
    if (!p::create_directory_link(f.outside, p::join(f.root, "away"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    ed::McpServer server(f.s);
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    JAGE_CHECK(refused(call(server, "package.search", obj({{"from", j::Value(j::Array{j::Value("away")})}})), "from[0]"));
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.outside_untouched());
}

// Bug: promote, attach and recapture wrote in the packaged build's inbox of the user's data, where the project's product name leads, and an
// import removed its sources from a folder the caller may only read.
JAGE_TEST(mcp_reach, the_packaged_inbox_is_a_place_of_its_own_and_an_import_from_a_read_folder_copies) {
    const jage::test::TempDir user("reach-inbox-user");
    const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", user.path());
    Fixture f("reach-inbox");
    const std::string packaged = p::join(user.path(), "demo/annotations/demo");
    JAGE_CHECK(ann::packaged_root_for_project(f.root) == p::normalize(packaged));
    const auto capture = [](const std::string& root, const char* id) {
        ann::Annotation a;
        a.id = id;
        a.project_id = "demo";
        a.category = "look";
        a.summary = "A crate floats";
        std::string dir, error;
        const bool written = ann::write_annotation(root, a, {}, {}, dir, error);
        if (!written) std::printf("    %s\n", error.c_str());
        return written;
    };
    JAGE_CHECK(capture(packaged, "ann-0123456789ab") && capture(f.outside, "ann-ba9876543210"));
    JAGE_CHECK(p::write_text(p::join(user.path(), "demo/jage-layout"), "2\n"));  // as a start of the packaged game leaves it
    const std::string inbox = folder_state(packaged), source = folder_state(f.outside);
    const j::Value id = obj({{"id", j::Value("ann-0123456789ab")}});
    {
        // without a grant it is neither read nor written, and the refusal names the folder to allow
        ed::McpServer server(f.s);
        for (const char* tool : {"annotate.promote", "annotate.show", "annotate.match"}) JAGE_CHECK(refused(call(server, tool, id), "a place of their own for an MCP call"));
        JAGE_CHECK(refused(call(server, "annotate.import", obj({{"packaged", j::Value(true)}})), "start the server with --allow"));
        const Answer all = call(server, "annotate.list", j::Value(j::Object{}));
        JAGE_CHECK(served(all) && all.text.find("packaged_refused") != std::string::npos && all.text.find("ann-0123456789ab") == std::string::npos);
        JAGE_CHECK(folder_state(packaged) == inbox && !p::exists(p::join(f.root, "annotations/items")));
        // the project's own inbox as a link to it opens it no more, though the game's folder is the server's
        if (p::create_directories(p::join(f.root, "annotations")) && p::create_directory_link(p::join(packaged, "inbox"), p::join(f.root, "annotations/inbox"))) {
            JAGE_CHECK(call(server, "annotate.list", j::Value(j::Object{})).text.find("ann-0123456789ab") == std::string::npos && !served(call(server, "annotate.show", id)));
            JAGE_CHECK(f.s.run("annotate.list", obj({{"origin", j::Value("project")}})).ok && folder_state(packaged) == inbox);
        }
        (void)p::remove_file(p::join(f.root, "annotations/inbox"));
        JAGE_CHECK(p::remove_directory(p::join(f.root, "annotations")) && folder_state(packaged) == inbox);
    }
    {
        // --allow-read: listed and copied, the source stays byte for byte; marking it promoted is a write
        ed::McpServer reads(f.s, ed::ToolSurface::Full, {{}, {packaged, f.outside}});
        JAGE_CHECK(served(call(reads, "annotate.show", id)) && refused(call(reads, "annotate.promote", id), "lies outside"));
        ann::RecaptureRequest again;
        again.project_folder = f.root;
        again.id = "ann-0123456789ab";
        ann::RecaptureResult result;
        std::string error;
        {
            const jage::core::McpCallScope caller;
            const p::ConfinementScope held({{p::resolved_path(f.root)}, {packaged}});
            JAGE_CHECK(!ann::recapture_annotation(again, result, error) && error.find("lies outside") != std::string::npos);
        }
        JAGE_CHECK(!p::exists(p::join(f.root, "annotations/items")));
        for (const j::Value& from : {obj({{"packaged", j::Value(true)}}), obj({{"dir", j::Value(f.outside)}})}) {
            const Answer copied = call(reads, "annotate.import", from);
            JAGE_CHECK(served(copied) && copied.text.find("\"source_kept\": true") != std::string::npos);
        }
        JAGE_CHECK(folder_state(packaged) == inbox && folder_state(f.outside) == source);
        for (const char* copy : {"ann-0123456789ab", "ann-ba9876543210"}) JAGE_CHECK(p::exists(p::join(f.root, "annotations/inbox/" + std::string(copy) + "/annotation.json")));
    }
    // --allow serves the write; the package's own copy in the project goes first
    JAGE_CHECK(p::remove_directory(p::join(f.root, "annotations")));
    ed::McpServer writes(f.s, ed::ToolSurface::Full, {{packaged}, {}});
    JAGE_CHECK(served(call(writes, "annotate.promote", id)) && folder_state(packaged) != inbox);
    // a person's import moves, as before
    JAGE_CHECK(f.s.run("annotate.import", obj({{"dir", j::Value(f.outside)}})).ok && !p::exists(p::join(f.outside, "inbox/ann-ba9876543210")));
}

// Bug: the product name of project.json went into that folder's path unchecked, so "../x" moved it beside the user's data.
JAGE_TEST(mcp_reach, a_product_name_that_is_no_folder_name_reaches_no_packaged_inbox) {
    const jage::test::TempDir user("reach-product-user");
    const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", user.path());
    Fixture f("reach-product");
    for (const char* name : {"../demo", "a/b", "a\\b", "..", "."}) {
        jage::scene::Project project;
        std::string error, why;
        JAGE_CHECK(project.open(f.root, error));
        project.settings().set("player", obj({{"product_name", j::Value(name)}}));
        JAGE_CHECK(project.save(error));
        JAGE_CHECK(ann::packaged_root_for_project(f.root, &why).empty() && why.find("settings.player.product_name of project.json, is no plain folder name") != std::string::npos);
    }
    const ed::CommandResult person = f.s.run("annotate.import", obj({{"packaged", j::Value(true)}}));
    JAGE_CHECK(!person.ok && person.error.find("is no plain folder name") != std::string::npos);
    JAGE_CHECK(f.s.run("annotate.list", j::Value(j::Object{})).value.find("packaged_refused") != nullptr);
}

// Bug: every annotate command asked for inbox/ and items/ alike, so a linked inbox/ refused annotate.resolve, which writes items/ only.
JAGE_TEST(mcp_reach, an_annotate_command_is_held_by_the_folder_it_writes) {
    Fixture f("reach-items");
    const std::string there = p::join(f.outside, "inbox"), root = p::join(f.root, "annotations");
    JAGE_CHECK(p::create_directories(there) && p::create_directories(root));
    if (!p::create_directory_link(there, p::join(root, "inbox"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    std::string error;
    ann::Item item;
    item.id = "crate";
    item.title = "Crate";
    JAGE_CHECK(ann::write_item(root, item, error));
    ed::McpServer server(f.s, ed::ToolSurface::Full, {{}, {f.outside}});
    JAGE_CHECK(served(call(server, "annotate.resolve", obj({{"id", j::Value("crate")}}))) && ann::read_item(root, "crate", item, error) && item.status == "resolved");
    JAGE_CHECK(refused(call(server, "annotate.import", obj({{"dir", j::Value(f.outside)}})), "goes through the link"));
}

// A background job an MCP call started ran outside the call: its children started unconfined.
JAGE_TEST(mcp_reach, a_background_job_of_an_mcp_call_holds_the_calls_confinement) {
    Fixture f("reach-job");
    struct Seen {
        std::atomic<bool> call{false};
        std::string folder;
    };
    const auto seen = std::make_shared<Seen>();
    std::string error;
    {
        const jage::core::McpCallScope call;
        const p::ConfinementScope children({{f.root}, {}});
        JAGE_CHECK(f.s.start_background("reach-job", "Probe", [seen] {
            seen->call = jage::core::mcp_call();
            const p::Confinement* held = p::confinement();
            seen->folder = held == nullptr ? "unconfined" : held->folders.empty() ? "nothing" : held->folders.front();
        }, [](ed::Session&) {}, error));
    }
    f.s.finish_background();
    if (seen->folder != p::normalize(f.root)) std::printf("    the job held %s\n", seen->folder.c_str());
    JAGE_CHECK(seen->call.load() && seen->folder == p::normalize(f.root));
}

// Bug: only the job's work held the call. Its finish, which reloads packages and starts the next job, ran as a person's in a later frame.
JAGE_TEST(mcp_reach, what_an_mcp_call_leaves_for_later_runs_as_the_call_and_a_persons_as_the_person) {
    Fixture f("reach-later");
    const auto held = [] {
        const p::Confinement* c = p::confinement();
        return std::string(jage::core::mcp_call() ? "call" : "person") + " " + (c == nullptr ? "free" : c->folders.empty() ? "nothing" : c->folders.front()) + (ed::mcp_roots() != nullptr ? " roots" : "");
    };
    const std::string call_marks = "call " + p::normalize(f.root) + " roots", person = "person free";
    std::string error, finished, next;
    const auto start = [&](const char* key) {
        JAGE_CHECK(f.s.start_background(key, "Probe", [] {}, [&](ed::Session& s) {
            finished = held();
            JAGE_CHECK(s.start_background("reach-next", "Probe", [&] { next = held(); }, [](ed::Session&) {}, error));
        }, error));
    };
    const ed::McpRoots roots;
    {
        const jage::core::McpCallScope call;
        const ed::McpRootsScope reach(&roots);
        const p::ConfinementScope children({{f.root}, {}});
        start("reach-call");
    }
    JAGE_CHECK(held() == person);
    f.s.finish_background();
    if (finished != call_marks || next != call_marks) std::printf("    finish %s, next job %s\n", finished.c_str(), next.c_str());
    JAGE_CHECK(finished == call_marks && next == call_marks && held() == person);
    // a person's job that ends inside a call is the person's
    start("reach-person");
    {
        const jage::core::McpCallScope call;
        const ed::McpRootsScope reach(&roots);
        const p::ConfinementScope children({{f.root}, {}});
        f.s.finish_background();
        JAGE_CHECK(finished == person && next == person && held() == call_marks);
    }
    // a frame of a view serves the caller of what it shows, unless its thread serves a call already
    {
        ed::CallerMarks caller;
        {
            const jage::core::McpCallScope call;
            const ed::McpRootsScope reach(&roots);
            const p::ConfinementScope children({{f.root}, {}});
            caller = ed::CallerMarks::current();
            const ed::StateMarksScope persons{ed::CallerMarks{}};
            JAGE_CHECK(held() == call_marks);
        }
        const ed::StateMarksScope shown(caller);
        JAGE_CHECK(held() == call_marks);
    }
    JAGE_CHECK(held() == person);
    // the frames of a play serve the one who started it
    JAGE_CHECK(f.s.open_scene("main", error));
    std::string frame, stopping;
    const std::uint64_t hook = f.s.add_view_hook([&](ed::Session::ViewEvent e) {
        if (e == ed::Session::ViewEvent::PlayStep) frame = held();
        if (e == ed::Session::ViewEvent::PlayStopping) stopping = held();
    });
    ed::McpServer server(f.s);
    JAGE_CHECK(served(call(server, "play.start", obj({{"compile", j::Value(false)}}))));
    f.s.tick(1.0f / 60.0f);
    if (!frame.starts_with("call " + p::resolved_path(f.root))) std::printf("    the frame of the call's play held %s\n", frame.c_str());
    JAGE_CHECK(frame.starts_with("call " + p::resolved_path(f.root)) && held() == person && f.s.run("play.stop").ok);
    JAGE_CHECK(stopping == frame);  // its end code runs with the same limits, whoever stops it
    JAGE_CHECK(f.s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
    f.s.tick(1.0f / 60.0f);
    JAGE_CHECK(frame == person && f.s.run("play.stop").ok && stopping == person);
    f.s.remove_view_hook(hook);
}

JAGE_TEST(mcp_reach, only_a_person_can_allow_editor_extensions) {
    Fixture f("editor-choice");
    ed::McpServer server(f.s);
    const auto yes = obj({{"allow", j::Value(true)}});
    const auto log = p::join(f.root, "choice.log");
    JAGE_CHECK(refused(call(server, "extension.trust", yes), "Only a person"));
    JAGE_CHECK(refused(call(server, "extension.trust", obj({})), "Only a person"));
    JAGE_CHECK(write_log(log, {obj({{"command", j::Value("extension.trust")}, {"params", yes}})}));
    const auto replay = f.s.run("session.replay", obj({{"log", j::Value(log)}}));
    JAGE_CHECK(!replay.ok && replay.error.contains("Only a person") && !f.s.extensions_allowed());
    JAGE_CHECK(!f.s.run("extension.trust", yes).ok && !f.s.extensions_allowed());
    f.s.ask_extensions = [](const std::string&) { return true; };
    JAGE_CHECK(f.s.run("extension.trust", yes).ok && f.s.extensions_allowed());
}

// session.replay checked its log's own path only: an entry of a log in the project wrote anywhere.
JAGE_TEST(mcp_reach, a_replayed_log_writes_nothing_outside_the_project_through_mcp) {
    Fixture f("reach-replay");
    ed::McpServer server(f.s);
    const std::string stolen = p::join(f.outside, "stolen.txt"), log = p::join(f.root, "steps.log"), outer = p::join(f.root, "outer.log");
    JAGE_CHECK(write_log(log, {cli_entry("cli.profile", "--out first.txt"), cli_entry("cli.profile", "--out \"" + stolen + "\""), cli_entry("cli.profile", "--out third.txt")}));
    JAGE_CHECK(write_log(outer, {obj({{"command", j::Value("session.replay")}, {"params", obj({{"log", j::Value(log)}})}})}));
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    const Answer direct = call(server, "session.replay", obj({{"log", j::Value(log)}}));
    JAGE_CHECK(refused(direct, "log entry 2 (cli.profile): cli.profile is refused") && refused(direct, "lies outside"));
    // the entries before the refused one stay applied, those after it never run
    JAGE_CHECK(p::exists(p::join(f.root, "first.txt")) && !p::exists(p::join(f.root, "third.txt")));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(outer)}})), "log entry 1 (session.replay): log entry 2 (cli.profile): cli.profile is refused"));
    JAGE_CHECK(f.outside_untouched());
    // an editor command's entry is refused by the check a direct call meets, before the command runs
    JAGE_CHECK(write_log(log, {obj({{"command", j::Value("no.such.command")}, {"params", obj({{"file", j::Value(stolen)}})}})}));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(log)}})), "log entry 1 (no.such.command): no.such.command is refused"));
    // a typed caller's replay writes where its log says, as before
    const jage::test::TempDir typed("reach-replay-typed");
    JAGE_CHECK(write_log(log, {cli_entry("cli.profile", "--out \"" + p::join(typed.path(), "own.txt") + "\"")}));
    JAGE_CHECK(f.s.run("session.replay", obj({{"log", j::Value(log)}})).ok && p::exists(p::join(typed.path(), "own.txt")));
    JAGE_CHECK(p::set_current_directory(here));
}

// An entry of a replayed log named the tool folder whose adb the command starts, which a direct call may not.
JAGE_TEST(mcp_reach, a_replayed_log_starts_no_program_it_names_through_mcp) {
    Fixture f("reach-replay-tool");
    const jage::test::TempDir sdk("reach-replay-sdk");
    const std::string adb = p::join(sdk.path(), "platform-tools/adb"), started = p::join(sdk.path(), "started"), log = p::join(f.root, "steps.log");
    JAGE_CHECK(p::create_directories(p::join(sdk.path(), "platform-tools")) && p::write_text(adb, "#!/bin/sh\nset -eu\necho started > '" + started + "'\n") && p::set_executable(adb));
    // the tests' own guard lets this adb through, so what keeps it from starting is the replay's rule
    const package_fixture::EnvVar allowed("JAGE_TEST_ADB", adb);
    ed::McpServer server(f.s, ed::ToolSurface::Full, {{sdk.path()}, {}});
    JAGE_CHECK(write_log(log, {cli_entry("cli.engine", "devices --sdk \"" + sdk.path() + "\"")}));
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(log)}})), "names no tool folder"));
    JAGE_CHECK(write_log(log, {cli_entry("cli.edit", "list")}));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(log)}})), "starts an editor session or server of its own"));
    JAGE_CHECK(p::set_current_directory(here));
    if (p::exists(started)) std::printf("    the adb of the entry's folder started\n");
    JAGE_CHECK(!p::exists(started));
}

// An attached client's replay ran its cli.* entries in the editor's working folder; an entry of another client's seat has no reach of its own.
JAGE_TEST(mcp_reach, an_attached_clients_replay_runs_in_the_open_project_whatever_seat_an_entry_names) {
    Fixture f("reach-replay-attached");
    f.s.jage_program = JAGE_CLI_BINARY;
    ed::McpServer server(f.s);
    server.take_seat(1);
    const std::string log = p::join(f.root, "steps.log");
    const auto seated = [](j::Value entry) { entry.set("side", j::Value("client 7")); return entry; };
    JAGE_CHECK(p::create_directories(p::join(f.root, "api")));
    JAGE_CHECK(write_log(log, {seated(cli_entry("cli.docs", "--out api")), seated(cli_entry("cli.profile", "--out capture.txt")),
                               seated(cli_entry("cli.profile", "--out \"" + p::join(f.outside, "stolen.txt") + "\""))}));
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.outside));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(log)}})), "log entry 3 (cli.profile): cli.profile is refused"));
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(p::exists(p::join(f.root, "api/cli.md")) && p::exists(p::join(f.root, "capture.txt")) && f.outside_untouched());
}

// A log that replays itself ran until the stack was full.
JAGE_TEST(mcp_reach, a_log_that_replays_itself_is_refused) {
    Fixture f("reach-replay-self");
    ed::McpServer server(f.s);
    const std::string log = p::join(f.root, "self.log");
    JAGE_CHECK(write_log(log, {obj({{"command", j::Value("session.replay")}, {"params", obj({{"log", j::Value(log)}})}})}));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(log)}})), "deep, or itself"));
}

// Bug: a file:// source was checked as its text, and git reads the percent escapes in it afterwards.
JAGE_TEST(mcp_reach, a_git_source_is_checked_as_the_path_git_opens_through_mcp) {
    Fixture f("reach-file-url");
    const jage::test::TempDir store("reach-file-url-store");
    std::string cache_before, store_before;
    const bool had_cache = p::get_env("JAGE_USER_CACHE_DIR", cache_before), had_store = p::get_env("JAGE_PACKAGES_DIR", store_before);
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", store.path()) && p::set_env("JAGE_PACKAGES_DIR", store.path()));
    f.s.jage_program = JAGE_CLI_BINARY;
    ed::McpServer server(f.s);
    const std::string root = p::normalize(f.root), url = "file://" + std::string(root.starts_with('/') ? "" : "/") + root;
    const std::string beside(p::file_name(p::normalize(f.outside)));
    const auto add = [&server](const std::string& git) { return call(server, "package.add", obj({{"git", j::Value(git)}})); };
    JAGE_CHECK(refused(add(url + "/%2e%2e/" + beside), "'..' segment"));
    JAGE_CHECK(refused(add(url + "/..%2F" + beside), "'..' segment"));
    // git takes the path after a host in brackets, wherever "@[" stands
    const std::string outside = p::normalize(f.outside);
    JAGE_CHECK(refused(add(url + "/x@[/]" + outside), "brackets") && refused(add(url + "/x@%5b/%5D" + outside), "brackets"));
#if !defined(_WIN32)
    JAGE_CHECK(p::create_symlink(f.outside, f.root + "/out link"));
    JAGE_CHECK(refused(add(url + "/out%20link"), "outside"));
    JAGE_CHECK(refused(add(url + "/a%5Cb"), "backslash"));
#endif
    // git itself answers for a folder inside
    JAGE_CHECK(p::create_directories(p::join(f.root, "no repo")));
    JAGE_CHECK(refused(add(url + "/no%20repo"), "does not appear to be a git repository"));
    // a row that already stands in project.json is held to the same folders, though no argument names it
    std::string text;
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && j::parse(text, doc, perr));
    doc.set("dependencies", j::Value(j::Array{obj({{"name", j::Value("kit")}, {"git", j::Value("file://" + std::string(outside.starts_with('/') ? "" : "/") + outside)}})}));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(doc) + "\n"));
    JAGE_CHECK(refused(call(server, "package.resolve", obj({})), "lies outside"));
    (void)(had_cache ? p::set_env("JAGE_USER_CACHE_DIR", cache_before) : p::unset_env("JAGE_USER_CACHE_DIR"));
    (void)(had_store ? p::set_env("JAGE_PACKAGES_DIR", store_before) : p::unset_env("JAGE_PACKAGES_DIR"));
}

// Every editor command states whether it runs project code; one that does belongs in this list and in manual 14, "Project code".
JAGE_TEST(mcp_reach, code_running_tools_are_exactly_the_declared_list) {
    const std::vector<std::string_view> declared = {
        "build.and-run", "build.run", "extension.disable", "extension.enable", "extension.remove", "extension.trust", "inspector.invoke", "inspector.read", "net.client", "net.play", "panel.orbit", "panel.read", "play.debug_code", "play.from_view", "play.scene", "play.start", "play.start_anyway", "play.step", "project.update", "run.record", "run.replay",
        "run.seek", "run.verify", "script.build", "script.load", "script.reload", "script.schemas", "sim.run", "sim.step", "tool.stroke", "tools.list", "tools.menu", "tools.run",
        "world.determinism", "world.fork"};
    std::vector<std::string_view> runs;
    for (const ed::EditorCommand& c : ed::editor_commands()) {
        JAGE_CHECK(c.code != jage::core::CodeUse::Unstated);
        if (c.code == jage::core::CodeUse::Runs) runs.push_back(c.name);
    }
    for (const std::string_view r : runs) jage::test::check(std::find(declared.begin(), declared.end(), r) != declared.end(), std::string(r).c_str());
    JAGE_CHECK(runs == declared);
}

namespace {
int probe_runs(std::span<const std::string_view>) { std::printf("the probe ran\n"); return 0; }
}  // namespace
JAGE_COMMAND("reach-probe-runs", "test", "stands for a command that runs project code", "", &probe_runs, Runs);

// --no-code refuses the declared tools with the starter's reason, also behind another tool; a server without it keeps them open.
JAGE_TEST(mcp_reach, a_server_started_with_no_code_refuses_the_tools_that_run_project_code) {
    Fixture f("reach-no-code");
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    ed::McpAllowance closed;
    closed.no_code = true;
    ed::McpServer server(f.s, ed::ToolSurface::Full, closed);
    JAGE_CHECK(refused(call(server, "play.start", obj({})), "play.start runs project code; this MCP server was started with --no-code") && !f.s.playing());
    JAGE_CHECK(refused(call(server, "script.load", obj({{"path", j::Value(p::join(f.root, "game.dll"))}})), "script.load runs project code; this MCP server was started with --no-code"));
    JAGE_CHECK(served(call(server, "session.status", obj({}))) && served(call(server, "play.status", obj({}))));
    JAGE_CHECK(p::write_text(p::join(f.root, "replay.jsonl"), "{\"command\":\"play.start\",\"params\":{}}\n"));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(p::join(f.root, "replay.jsonl"))}})), "log entry 1 (play.start): play.start runs project code") && !f.s.playing());
    JAGE_CHECK(write_log(p::join(f.root, "replay.jsonl"), {cli_entry("cli.reach-probe-runs", "")}));
    JAGE_CHECK(refused(call(server, "session.replay", obj({{"log", j::Value(p::join(f.root, "replay.jsonl"))}})), "log entry 1 (cli.reach-probe-runs): cli.reach-probe-runs runs project code"));
    // the jage a call starts is told, so the session a command opens there neither builds nor loads the project's C#
    {
        ed::McpRoots roots;
        roots.no_code = true;
        const jage::core::McpCallScope caller;
        const ed::McpRootsScope scope(&roots);
        const p::ConfinementScope children(ed::mcp_child_confinement(f.s));
        ed::Session child;
        JAGE_CHECK(p::confinement()->no_code && !child.project_code);
    }
    ed::McpServer open(f.s);
    JAGE_CHECK(served(call(open, "play.start", obj({}))) && f.s.playing());
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    f.s.jage_program = p::executable_path();  // the command is this program's own
    const Answer probe = call(open, "cli.reach-probe-runs", obj({}));
    JAGE_CHECK(served(probe) && probe.text.find("the probe ran") != std::string::npos);
    JAGE_CHECK(p::set_current_directory(here));
    JAGE_CHECK(f.s.run("play.stop").ok);
}

namespace {
int wrong_none(std::span<const std::string_view> args) {
    if (args.size() != 2) return 2;
    const std::string_view way = args[0], file = args[1];
    std::string started;  // empty: the code ran
    bool ran = false;
    if (way == "schemas") {
        jage::scripting::SchemaUnit unit;
        ran = jage::scripting::load_assembly_schemas(file, unit, started);
    } else if (way == "call") {
        std::int32_t result = 0;
        ran = jage::scripting::clr_call(file, "Game.Start, Game", "Run", "", result, started);
    } else if (way == "library") {
        p::Library library;
        ran = library.open(file, started);
    } else {
        p::ProcessResult r;
        const std::string_view none[] = {"no-such-suite"};
        ran = p::run_process(p::ProgramClass::ProjectBuild, p::executable_path(), none, r);
        started = r.stderr_text;
    }
    std::printf("asked %s: %s\n", std::string(way).c_str(), started.c_str());
    return ran ? 0 : 1;
}
}  // namespace
JAGE_COMMAND("reach-wrong-none", "test", "stands for a command that starts project code and does not say so", "<schemas|call|library|build> <file>", &wrong_none, None);

// The second lock: a command that states None and starts code all the same is stopped in the platform and in the C# host.
JAGE_TEST(mcp_reach, a_command_that_wrongly_states_no_project_code_is_stopped_where_the_code_starts) {
    Fixture f("reach-wrong-none");
    f.s.jage_program = p::executable_path();  // the command is this program's own
    JAGE_CHECK(p::write_text(p::join(f.root, "game.dll"), "no assembly"));
    ed::McpAllowance closed;
    closed.no_code = true;
    ed::McpServer server(f.s, ed::ToolSurface::Full, closed), open(f.s);
    const std::string here = p::current_directory();
    JAGE_CHECK(p::set_current_directory(f.root));
    for (const char* way : {"schemas", "call", "library", "build"}) {
        const j::Value args = obj({{"args", j::Value(std::string(way) + " game.dll")}});
        const std::string asked = "asked " + std::string(way) + ": ";
        const std::string stopped = call(server, "cli.reach-wrong-none", args).text, let = call(open, "cli.reach-wrong-none", args).text;
        jage::test::check(stopped.find(asked) != std::string::npos && stopped.find("project code; this MCP server was started with --no-code") != std::string::npos, (std::string(way) + ": " + stopped).c_str());
        jage::test::check(let.find(asked) != std::string::npos && let.find("--no-code") == std::string::npos, (std::string(way) + ", open: " + let).c_str());
    }
    JAGE_CHECK(p::set_current_directory(here));
}

// play.pause, sim.pause and world.restore are open under --no-code and ran the game all the same: resumed, stepped, or by a running snapshot.
JAGE_TEST(mcp_reach, a_caller_without_project_code_pauses_a_play_and_neither_resumes_nor_steps_it) {
    Fixture f("reach-resume");
    ed::McpAllowance closed;
    closed.no_code = true;
    ed::McpServer server(f.s, ed::ToolSurface::Full, closed);
    const std::string running = p::join(f.root, "running.snapshot");
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("main")}})).ok && f.s.run("play.start").ok);
    JAGE_CHECK(f.s.run("world.snapshot", obj({{"file", j::Value(running)}})).ok && !f.s.paused());
    JAGE_CHECK(served(call(server, "play.pause", obj({{"paused", j::Value(true)}}))) && f.s.paused());
    JAGE_CHECK(refused(call(server, "play.pause", obj({})), "play.pause resumes the game, which is project code; this MCP server was started with --no-code") && f.s.paused());
    JAGE_CHECK(refused(call(server, "sim.pause", obj({{"paused", j::Value(false)}})), "sim.pause resumes the game") && f.s.paused());
    const std::uint64_t step = f.s.simulation()->step();
    JAGE_CHECK(refused(call(server, "world.restore", obj({{"file", j::Value(running)}, {"steps", j::Value(std::int64_t{3})}})), "world.restore with steps runs the game"));
    JAGE_CHECK(served(call(server, "world.restore", obj({{"file", j::Value(running)}}))) && f.s.paused() && f.s.simulation()->step() == step);
    // the person at the editor resumes, and the caller may end the play
    JAGE_CHECK(f.s.run("play.pause").ok && !f.s.paused());
    JAGE_CHECK(served(call(server, "sim.pause", obj({{"paused", j::Value(false)}}))) && served(call(server, "play.stop", obj({}))) && !f.s.playing());
    // the game's Edit Mode systems: listed and switched off, never on
    JAGE_CHECK(served(call(server, "view.systems", obj({{"on", j::Value(false)}}))) && !f.s.edit_systems_on);
    JAGE_CHECK(refused(call(server, "view.systems", obj({{"on", j::Value(true)}})), "view.systems switches on systems of the game, which are project code") && !f.s.edit_systems_on);
    JAGE_CHECK(f.s.run("view.systems", obj({{"on", j::Value(true)}})).ok && f.s.edit_systems_on);
}

// A play that ended for lack of an engine part starts again when the part came, but not when a caller without project code fetched it.
JAGE_TEST(mcp_reach, a_part_fetched_without_project_code_starts_no_play_that_waited) {
    Fixture f("reach-part");
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    p::OperationState play, install;
    play.group = "play";
    play.stage = p::OperationState::Stage::Failed;
    play.error = "this engine lacks its part dotnet (the .NET SDK)";
    install.group = "engine";
    install.stage = p::OperationState::Stage::Succeeded;
    ed::note_missing_part(play);
    {
        ed::McpRoots closed;
        closed.no_code = true;
        const ed::McpRootsScope as_client(&closed);
        ed::parts_arrived(f.s, install);
    }
    JAGE_CHECK(!f.s.playing());
    // the person's play waits on, for a part that comes without that caller
    ed::parts_arrived(f.s, install);
    JAGE_CHECK(f.s.playing() && f.s.run("play.stop").ok);
}

// A client's build that ended for lack of a part is the client's to repeat: the part a person fetches later starts nothing for it.
JAGE_TEST(mcp_reach, a_clients_build_that_lacked_a_part_starts_no_later_play) {
    Fixture f("reach-lacks");
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    p::OperationState install;
    install.group = "engine";
    install.stage = p::OperationState::Stage::Succeeded;
    const auto fail_and_fetch = [&] {
        std::string said;
        f.s.frame_loop = true;
        const p::OperationDesc lacks{"Compile the game", p::ProgramClass::Engine, p::executable_path(), {"operation-lacks"}, "play"};
        JAGE_CHECK(ed::start_operation(f.s, lacks, false, [&](ed::Session&, const p::OperationState& o) { said = o.error; }).ok);
        for (int i = 0; i < 2000 && said.empty(); ++i) { f.s.tick(0.0f); p::sleep_ns(5'000'000); }
        f.s.frame_loop = false;
        if (said.find("lacks its part") == std::string::npos) std::printf("    %s\n", said.c_str());
        JAGE_CHECK(said.find("lacks its part") != std::string::npos);
    };
    {
        const jage::core::McpCallScope call;
        fail_and_fetch();
    }
    ed::parts_arrived(f.s, install);
    JAGE_CHECK(!f.s.playing());
    fail_and_fetch();
    ed::parts_arrived(f.s, install);
    JAGE_CHECK(f.s.playing() && f.s.run("play.stop").ok);
}

// A background job reads a path of its own: the check of the call's parameters never saw it.
JAGE_TEST(mcp_reach, a_path_no_parameter_named_is_held_in_the_call_and_in_the_job_it_starts) {
    Fixture f("reach-files");
    const jage::test::TempDir out("reach-files-out");
    const std::string secret = out.child("secret.txt");
    JAGE_CHECK(p::write_text(secret, "s"));
    struct Seen { std::atomic<bool> done{false}, inside{false}, outside{true}; };
    const auto seen = std::make_shared<Seen>();
    std::string error;
    {
        p::Confinement given;
        given.folders = {f.root};
        const p::ConfinementScope held(given);
        JAGE_CHECK(f.s.start_background("reach-files-job", "Probe", [seen, secret, own = p::join(f.root, "job.txt")] {
            std::string text;
            seen->inside = p::write_text(own, "x");
            seen->outside = p::read_text(secret, text);
            seen->done = true;
        }, [](ed::Session&) {}, error));
    }
    f.s.finish_background();
    JAGE_CHECK(seen->done && seen->inside && !seen->outside);
}

// One server has one game folder: a new product name and a second project say so, and a name that is no folder name gives none.
JAGE_TEST(mcp_reach, a_play_writes_into_the_one_game_folder_its_server_has) {
    const jage::test::TempDir user("reach-game-user");
    std::string was;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", was);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", user.path()));
    {
        Fixture f("reach-game");
        JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        JAGE_CHECK(f.s.run("app.set", obj({{"field", j::Value("product_name")}, {"value", j::Value("Start Name")}})).ok);
        ed::McpServer server(f.s);
        JAGE_CHECK(served(call(server, "play.start", obj({}))) && f.s.playing() && p::is_directory(p::join(user.path(), "Start Name")));
        // the play's frames write there, a frame another call steps as well; a call beside them does not
        const std::string kept = p::join(user.path(), "Start Name/slot.json");
        struct Save { std::string folder, file; bool wrote = false; } save{p::join(user.path(), "Start Name"), kept};
        jage::sim::System system;
        system.name = "ReachSave";
        system.main = [](jage::ecs::World&, const jage::sim::Tick&, void* user) { auto& to = *static_cast<Save*>(user); to.wrote = p::create_directories(to.folder) && p::write_text(to.file, "{}"); };
        system.user = &save;
        const auto writes = [&] {
            JAGE_CHECK(f.s.simulation() != nullptr && f.s.simulation()->add(system) != jage::sim::kNoSystem);
            f.s.tick(0.1f);
            return save.wrote && p::exists(save.file);
        };
        JAGE_CHECK(writes());
        JAGE_CHECK(served(call(server, "play.stop", obj({}))));
        const std::string request = j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(std::int64_t{7})}, {"method", j::Value("tools/call")},
                                                  {"params", obj({{"name", j::Value("app.set")}, {"arguments", obj({{"field", j::Value("product_name")}, {"value", j::Value("Other Name")}})}})}}));
        const std::string answer = server.handle(request);
        if (answer.find("the game's folders stay Start Name") == std::string::npos) std::printf("    %s\n", answer.c_str());
        JAGE_CHECK(answer.find("the game's folders stay Start Name") != std::string::npos);
        save = {p::join(user.path(), "Other Name"), p::join(user.path(), "Other Name/slot.json")};
        JAGE_CHECK(served(call(server, "play.start", obj({}))) && !writes() && !p::exists(save.folder));
        JAGE_CHECK(f.s.run("play.stop").ok);
    }
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", was) : p::unset_env("JAGE_USER_DATA_DIR"));
}

// The child of cli.play reads and writes the game's folder as a started game does.
JAGE_TEST(mcp_reach, a_game_a_cli_tool_plays_has_its_game_folder) {
    const jage::test::TempDir user("reach-played-user");
    std::string was;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", was);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", user.path()));
    const std::string here = p::current_directory();
    {
        Fixture f("reach-played");
        ed::McpServer server(f.s);
        JAGE_CHECK(p::set_current_directory(f.root));
        JAGE_CHECK(served(call(server, "cli.play", obj({{"args", j::Value("--project . --headless --frames 2")}}))));
        JAGE_CHECK(p::is_directory(p::join(user.path(), "demo/client")));
        JAGE_CHECK(p::set_current_directory(here) && !jage::core::mcp_call() && !p::confined());
    }
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", was) : p::unset_env("JAGE_USER_DATA_DIR"));
}

// Guarded editor commands (script.new, diffusion.new/set, build.ship and edit.undo) follow confinement through linked folders.
JAGE_TEST(mcp_reach, guarded_editor_commands_write_and_undo_through_linked_folders_by_confinement) {
    Fixture f("reach-guarded");
    const std::string src_out = p::join(f.outside, "source"), prof_out = p::join(f.outside, "profiles"), builds_out = p::join(f.outside, "builds");
    JAGE_CHECK(p::create_directories(src_out) && p::create_directories(prof_out) && p::create_directories(p::join(builds_out, "macos")));
    JAGE_CHECK(p::write_text(p::join(builds_out, "macos/game.bin"), "build-bytes"));
    if ((p::exists(p::join(f.root, "source")) && !p::remove_directory(p::join(f.root, "source"))) ||
        !p::create_directory_link(src_out, p::join(f.root, "source")) ||
        !p::create_directories(p::join(f.root, "assets")) ||
        !p::create_directory_link(prof_out, p::join(f.root, "assets/profiles")) ||
        !p::create_directory_link(builds_out, p::join(f.root, "builds"))) {
        std::printf("    cannot make folder links here\n");
        JAGE_CHECK(false);
        return;
    }
    const std::string before = folder_state(f.outside);
    ed::McpServer denied(f.s);
    JAGE_CHECK(refused(call(denied, "script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("No")}})), "outside its root"));
    JAGE_CHECK(refused(call(denied, "diffusion.new", obj({{"path", j::Value("profiles/skin.diffusion.json")}})), "outside its root"));
    JAGE_CHECK(refused(call(denied, "build.ship", obj({{"platform", j::Value("macos")}})), "outside its root"));
    JAGE_CHECK(folder_state(f.outside) == before);

    // Person creates, replaces, guards external edits, and undoes through linked folders.
    JAGE_CHECK(f.s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Mine")}})).ok && p::exists(p::join(src_out, "Mine.cs")));
    JAGE_CHECK(f.s.run("edit.undo", obj({})).ok && !p::exists(p::join(src_out, "Mine.cs")));
    JAGE_CHECK(f.s.run("diffusion.new", obj({{"path", j::Value("profiles/skin.diffusion.json")}})).ok && p::exists(p::join(prof_out, "skin.diffusion.json")));
    JAGE_CHECK(f.s.run("diffusion.set", obj({{"path", j::Value("profiles/skin.diffusion.json")}, {"field", j::Value("scatter_distance")}, {"value", j::Value(0.0625)}})).ok);
    const std::string prof_file = p::join(prof_out, "skin.diffusion.json");
    std::string after_set;
    JAGE_CHECK(p::read_text(prof_file, after_set) && after_set.find("0.0625") != std::string::npos);
    JAGE_CHECK(p::write_text(prof_file, after_set + " "));
    const ed::CommandResult undo_refused = f.s.run("edit.undo", obj({}));
    JAGE_CHECK(!undo_refused.ok && undo_refused.error.find("changed since") != std::string::npos);
    JAGE_CHECK(f.s.run("edit.undo", obj({{"files", j::Value("replace")}})).ok);
    JAGE_CHECK(f.s.run("build.ship", obj({{"platform", j::Value("macos")}})).ok && p::exists(p::join(builds_out, "macos.shipped.json")));

    // MCP with --allow covering the real target writes through the links too (diffusion.set writes at once).
    ed::McpServer allowed(f.s, ed::ToolSurface::Full, {{src_out, prof_out, builds_out}, {}});
    f.s.frame_loop = true;
    JAGE_CHECK(served(call(allowed, "diffusion.set", obj({{"path", j::Value("profiles/skin.diffusion.json")}, {"field", j::Value("scatter_distance")}, {"value", j::Value(0.03125)}}))));
    f.s.finish_edit_files();
    f.s.frame_loop = false;
    std::string allowed_text;
    JAGE_CHECK(p::read_text(prof_file, allowed_text) && allowed_text.find("0.03125") != std::string::npos);
    JAGE_CHECK(served(call(allowed, "build.ship", obj({{"platform", j::Value("macos")}}))));
}

// Deferred commands waiting on a running file step carry their caller's confinement through linked folders.
JAGE_TEST(mcp_reach, deferred_commands_through_linked_folders_keep_the_callers_confinement) {
    Fixture f("reach-deferred");
    const std::string src_out = p::join(f.outside, "source"), prof_out = p::join(f.outside, "profiles");
    JAGE_CHECK(p::create_directories(src_out) && p::create_directories(prof_out));
    if ((p::exists(p::join(f.root, "source")) && !p::remove_directory(p::join(f.root, "source"))) ||
        !p::create_directory_link(src_out, p::join(f.root, "source")) ||
        !p::create_directories(p::join(f.root, "assets")) ||
        !p::create_directory_link(prof_out, p::join(f.root, "assets/profiles"))) {
        std::printf("    cannot make folder links here\n");
        JAGE_CHECK(false);
        return;
    }
    const std::string before = folder_state(f.outside);
    f.s.frame_loop = true;
    f.s.watch_in_background = true;

    const auto drain = [&] {
        const jage::test::HangDeadline wait(60);
        while (!f.s.files_running().empty() && wait.open()) { f.s.tick(1.0f / 60.0f); p::sleep_ns(1'000'000); }
    };
    const auto parse_answer = [](const std::string& line) -> Answer {
        j::Value response;
        j::ParseError perr;
        const j::Value* result = j::parse(line, response, perr) ? response.find("result") : nullptr;
        if (result == nullptr || result->find("content") == nullptr || result->find("content")->as_array().empty()) return {true, line};
        return {result->find("isError") != nullptr && result->find("isError")->as_bool(), result->find("content")->as_array().front().find("text")->as_string()};
    };
    const auto run_while_held = [&](ed::McpServer& server, int id, const char* mat_name, const char* tool, j::Value args) -> Answer {
        f.s.frame_loop = false;
        JAGE_CHECK(f.s.run("material.new", obj({{"name", j::Value(mat_name)}})).ok);
        f.s.frame_loop = true;
        std::string line;
        {
            const ed::test::HeldFlush held;
            const ed::CommandResult undoing = f.s.run("edit.undo", obj({}));
            JAGE_CHECK(undoing.ok && !f.s.files_running().empty());
            if (undoing.ok && !f.s.files_running().empty()) JAGE_CHECK(ed::test::comes(ed::test::HeldFlush::there));
            const j::Value request = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(id)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}});
            line = server.handle(j::write(request));
            ed::test::HeldFlush::go = true;
            const jage::test::HangDeadline wait(60);
            while (line.empty() && wait.open()) {
                f.s.tick(1.0f / 60.0f);
                const std::vector<std::string> polled = server.poll();
                if (!polled.empty()) line = polled.front();
                if (line.empty()) p::sleep_ns(1'000'000);
            }
            drain();
        }
        return parse_answer(line);
    };

    ed::McpServer denied(f.s);
    JAGE_CHECK(refused(run_while_held(denied, 10, "HoldA", "script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("HeldScript")}})), "outside its root"));
    JAGE_CHECK(refused(run_while_held(denied, 11, "HoldB", "diffusion.new", obj({{"path", j::Value("profiles/held.diffusion.json")}})), "outside its root"));
    JAGE_CHECK(folder_state(f.outside) == before);

    ed::McpServer allowed(f.s, ed::ToolSurface::Full, {{src_out, prof_out}, {}});
    JAGE_CHECK(served(run_while_held(allowed, 20, "HoldC", "script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("AllowedHeld")}}))));
    JAGE_CHECK(served(run_while_held(allowed, 21, "HoldD", "diffusion.new", obj({{"path", j::Value("profiles/allowed_held.diffusion.json")}}))));
    JAGE_CHECK(p::exists(p::join(src_out, "AllowedHeld.cs")) && p::exists(p::join(prof_out, "allowed_held.diffusion.json")));
    f.s.frame_loop = false;
    f.s.watch_in_background = false;
}

// A person's absolute output path with ".." inside the project keeps the overwrite guard and kept backup, while MCP still refuses "..".
JAGE_TEST(mcp_reach, absolute_output_with_parent_segment_keeps_the_guard_for_a_person_and_is_refused_for_mcp) {
    Fixture f("reach-abs-dotdot");
    std::string err;
    JAGE_CHECK(f.s.open_scene("main", err));
    JAGE_CHECK(f.s.run("csg.combine.create", obj({{"name", j::Value("Room")}, {"id", j::Value("aaaaab")}})).ok);
    JAGE_CHECK(f.s.run("csg.brush.create", obj({{"parent", j::Value("aaaaab")}, {"shape", j::Value("Box")}, {"size", j::Value(j::Array{j::Value(4), j::Value(2), j::Value(4)})}, {"id", j::Value("aaaaac")}})).ok);
    const std::string target = p::join(f.root, "assets/m.glb");
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets")) && p::write_text(target, "original-glb"));
    const std::string dotted = f.root + "/assets/../assets/m.glb";

    // Person without overwrite confirmation is refused and original bytes remain untouched.
    const ed::CommandResult refused_person = f.s.run("csg.export", obj({{"id", j::Value("aaaaab")}, {"path", j::Value(dotted)}}));
    std::string got;
    JAGE_CHECK(!refused_person.ok && refused_person.error.find("already exists") != std::string::npos);
    JAGE_CHECK(p::read_text(target, got) && got == "original-glb");

    // MCP caller with ".." in an absolute output path is refused.
    ed::McpServer server(f.s);
    JAGE_CHECK(refused(call(server, "csg.export", obj({{"id", j::Value("aaaaab")}, {"path", j::Value(dotted)}})), ".."));
    JAGE_CHECK(p::read_text(target, got) && got == "original-glb");

    // Person confirming overwrite writes through FileTransaction and keeps original bytes in cache/recovery/kept.
    int asked = 0;
    f.s.ask_overwrite = [&](const std::string&) { ++asked; return true; };
    const ed::CommandResult replaced = f.s.run("csg.export", obj({{"id", j::Value("aaaaab")}, {"path", j::Value(dotted)}}));
    f.s.ask_overwrite = nullptr;
    JAGE_CHECK(replaced.ok && asked == 1 && p::read_text(target, got) && got != "original-glb");
    bool kept_original = false;
    const std::string kept_root = p::join(f.root, "cache/recovery/kept");
    std::vector<p::FileInfo> kept_entries;
    if (p::list_directory(kept_root, kept_entries)) {
        for (const p::FileInfo& e : kept_entries) {
            std::string backup;
            if (e.directory && p::read_text(p::join(kept_root, e.name + "/files/assets/m.glb"), backup) && backup == "original-glb") kept_original = true;
        }
    }
    JAGE_CHECK(kept_original);
}

// Deferred asset scans keep their caller across a delayed walk, the manifest save job, and queued follow-up scans.
JAGE_TEST(mcp_reach, asset_scan_keeps_its_callers_confinement_across_delayed_walk_save_and_queued_scans) {
    const jage::jobs::ScopedStart jobs(2);
    Fixture f("reach-scan-later");
    f.s.frame_loop = true;
    f.s.watch_in_background = false;
    const std::string resolved_root = p::resolved_path(f.root);
    const std::string other_dir = p::join(f.outside, "other");
    JAGE_CHECK(p::create_directories(other_dir) && p::create_directories(p::join(f.root, "assets")));
    const std::string resolved_other = p::resolved_path(other_dir);
    const ed::McpRoots roots;
    const auto mat_json = [](const char* name) {
        return std::string("{\"name\":\"") + name + "\",\"shader\":\"Standard\",\"properties\":{\"_Smoothness\":0.5}}\n";
    };
    const auto pump = [&](const std::function<bool()>& done) {
        const jage::test::HangDeadline wait(30.0);
        while (!done() && wait.open()) {
            f.s.tick(1.0f / 60.0f);
            p::sleep_ns(1'000'000);
        }
        return done();
    };

    // Case A: walk delayed by an open pass (walk_wanted) runs on a later frame tick and must keep its caller.
    for (int i = 0; i < 24; ++i) {
        JAGE_CHECK(p::write_text(p::join(f.root, "assets/seed_" + std::to_string(i) + ".mat.json"), mat_json("Seed")));
    }
    {
        const auto hold = f.s.asset_lock();
        auto walk = f.s.assets()->walker(jage::assets::ScanMode::Unsure)();
        (void)f.s.assets()->begin_scan(std::move(walk), jage::assets::ScanMode::Unsure, 1);
    }
    JAGE_CHECK(f.s.assets()->pass_open());
    bool got_a = false;
    ed::Session::AssetScan res_a;
    {
        const jage::core::McpCallScope as_call;
        const ed::McpRootsScope as_roots(&roots);
        const p::ConfinementScope confine({{resolved_other}, {}});
        f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_a = true; res_a = r; });
    }
    JAGE_CHECK(pump([&] { return got_a; }));
    if (res_a.error.empty()) std::printf("    Case A (walk_wanted): scan unexpectedly succeeded with after=%zu\n", res_a.after);
    JAGE_CHECK(!res_a.error.empty());

    // Case B: walk runs under read-only confinement; manifest save in step_asset_scan must stay read-only and fail.
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/ro_only.mat.json"), mat_json("RoOnly")));
    bool got_b = false;
    ed::Session::AssetScan res_b;
    {
        const jage::core::McpCallScope as_call;
        const ed::McpRootsScope as_roots(&roots);
        const p::ConfinementScope confine({{}, {resolved_root}});
        f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_b = true; res_b = r; });
    }
    JAGE_CHECK(pump([&] { return got_b; }));
    if (res_b.error.empty()) std::printf("    Case B (step_asset_scan save): read-only scan unexpectedly wrote manifest\n");
    JAGE_CHECK(!res_b.error.empty());

    // Case C: queued read-only scan and queued person scan behind a running person scan each run with their own caller.
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/queued_c.mat.json"), mat_json("QueuedC")));
    bool got_c1 = false, got_c2 = false, got_c3 = false;
    ed::Session::AssetScan res_c1, res_c2, res_c3;
    f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_c1 = true; res_c1 = r; });
    {
        const jage::core::McpCallScope as_call;
        const ed::McpRootsScope as_roots(&roots);
        const p::ConfinementScope confine({{}, {resolved_root}});
        f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_c2 = true; res_c2 = r; });
    }
    f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_c3 = true; res_c3 = r; });
    JAGE_CHECK(pump([&] { return got_c1 && got_c2 && got_c3; }));
    if (!res_c1.error.empty() || res_c2.error.empty() || !res_c3.error.empty()) {
        std::printf("    Case C: c1=[%s] c2=[%s] c3=[%s]\n", res_c1.error.c_str(), res_c2.error.c_str(), res_c3.error.c_str());
    }
    JAGE_CHECK(res_c1.error.empty() && !res_c2.error.empty() && res_c3.error.empty());

    // Case D: a person scan queued behind a read-only scan starts with the person's caller, not the previous scan's.
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/queued_d.mat.json"), mat_json("QueuedD")));
    bool got_d1 = false, got_d2 = false;
    ed::Session::AssetScan res_d1, res_d2;
    {
        const jage::core::McpCallScope as_call;
        const ed::McpRootsScope as_roots(&roots);
        const p::ConfinementScope confine({{}, {resolved_root}});
        f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_d1 = true; res_d1 = r; });
    }
    f.s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got_d2 = true; res_d2 = r; });
    JAGE_CHECK(pump([&] { return got_d1 && got_d2; }));
    if (res_d1.error.empty() || !res_d2.error.empty()) {
        std::printf("    Case D: d1=[%s] d2=[%s]\n", res_d1.error.c_str(), res_d2.error.c_str());
    }
    JAGE_CHECK(!res_d1.error.empty() && res_d2.error.empty());
    f.s.frame_loop = false;
}

// Waiting undo turns are bounded per caller so one caller's queued undos never swallow another caller's turn.
JAGE_TEST(mcp_reach, waiting_undo_turns_are_counted_per_caller) {
    const jage::jobs::ScopedStart jobs(2);
    Fixture f("reach-undo-turns");
    const ed::CommandResult made = f.s.run("material.new", obj({{"name", j::Value("Paint")}}));
    JAGE_CHECK(made.ok);
    const std::string paint = made.value.find("path") != nullptr ? made.value.find("path")->as_string() : std::string();
    JAGE_CHECK(!paint.empty());
    if (paint.empty()) return;
    const auto smoothness = [&] {
        std::string text;
        j::Value v;
        j::ParseError perr;
        const bool ok = p::read_text(p::join(f.root, "assets/" + paint), text) && j::parse(text, v, perr);
        const j::Value* props = ok ? v.find("properties") : nullptr;
        const j::Value* val = props != nullptr ? props->find("_Smoothness") : nullptr;
        return val != nullptr ? val->as_double() : -1.0;
    };
    for (int i = 1; i <= 5; ++i) {
        JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value(paint)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.11 * i)}})).ok);
    }
    JAGE_CHECK(smoothness() == 0.11 * 5);

    f.s.frame_loop = true;
    f.s.watch_in_background = true;
    ed::McpServer server(f.s);
    std::vector<ed::CommandResult> person_asked;
    std::string mcp_line;
    {
        const ed::test::HeldFlush held;
        person_asked.push_back(f.s.run("edit.undo", obj({})));
        JAGE_CHECK(!f.s.files_running().empty());
        if (f.s.files_running().empty()) { f.s.frame_loop = f.s.watch_in_background = false; return; }
        JAGE_CHECK(ed::test::comes(ed::test::HeldFlush::there));
        // Person queues 3 more undos while the first is held (capped at 2 waiting for person).
        for (int i = 0; i < 3; ++i) {
            person_asked.push_back(f.s.run("edit.undo", obj({})));
            f.s.tick(1.0f / 60.0f);
        }
        // A different caller asks for edit.undo while person already has 2 waiting turns.
        const j::Value req = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(7)}, {"method", j::Value("tools/call")},
                                  {"params", obj({{"name", j::Value("edit.undo")}, {"arguments", obj({})}})}});
        mcp_line = server.handle(j::write(req));
        JAGE_CHECK(mcp_line.empty());
        ed::test::HeldFlush::go = true;
        const jage::test::HangDeadline wait(60.0);
        while ((!f.s.files_running().empty() || mcp_line.empty()) && wait.open()) {
            f.s.tick(1.0f / 60.0f);
            if (mcp_line.empty()) {
                const std::vector<std::string> polled = server.poll();
                if (!polled.empty()) mcp_line = polled.front();
            }
            p::sleep_ns(1'000'000);
        }
    }
    for (ed::CommandResult& r : person_asked) {
        const jage::test::HangDeadline wait(30.0);
        while (r.later && wait.open()) {
            f.s.tick(1.0f / 60.0f);
            ed::CommandResult out;
            if (r.later(f.s, out)) { r = std::move(out); break; }
            p::sleep_ns(1'000'000);
        }
        JAGE_CHECK(r.ok);
    }
    // 1 running + 2 waiting from person + 1 waiting from MCP = 4 undos from 0.55 down to 0.11.
    const double left = smoothness();
    if (left != 0.11) std::printf("    smoothness=%.4f expected 0.1100, mcp=%s\n", left, mcp_line.c_str());
    JAGE_CHECK(left == 0.11 && mcp_line.find("\"isError\":false") != std::string::npos);
    f.s.frame_loop = false;
    f.s.watch_in_background = false;
}

// Joined drags in in_turn merge consecutive values from the same caller and never join a second caller into the first.
JAGE_TEST(mcp_reach, joined_drags_merge_only_for_the_same_caller) {
    const jage::jobs::ScopedStart jobs(2);
    Fixture f("reach-joined-drags");
    const ed::CommandResult made = f.s.run("material.new", obj({{"name", j::Value("Paint")}}));
    JAGE_CHECK(made.ok);
    const std::string paint = made.value.find("path") != nullptr ? made.value.find("path")->as_string() : std::string();
    JAGE_CHECK(!paint.empty());
    if (!made.ok || paint.empty()) return;
    const auto smoothness = [&] {
        std::string text;
        j::Value v;
        j::ParseError perr;
        const bool ok = p::read_text(p::join(f.root, "assets/" + paint), text) && j::parse(text, v, perr);
        const j::Value* props = ok ? v.find("properties") : nullptr;
        const j::Value* val = props != nullptr ? props->find("_Smoothness") : nullptr;
        return val != nullptr ? val->as_double() : -1.0;
    };
    const auto drag_args = [&](double val) {
        return obj({{"path", j::Value(paint)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(val)}, {"merge", j::Value(true)}});
    };

    const std::string other_dir = p::join(f.outside, "other");
    JAGE_CHECK(p::create_directories(other_dir));
    const std::string resolved_other = p::resolved_path(other_dir);
    const ed::McpRoots roots;

    f.s.frame_loop = true;
    f.s.watch_in_background = true;
    ed::CommandResult p1, p2, p3, other_call;
    {
        const ed::test::HeldFlush held;
        p1 = f.s.run("material.set", drag_args(0.1));
        JAGE_CHECK(p1.ok && !f.s.files_running().empty());
        if (!p1.ok || f.s.files_running().empty()) { f.s.frame_loop = f.s.watch_in_background = false; return; }
        JAGE_CHECK(ed::test::comes(ed::test::HeldFlush::there));
        // Two drag steps from the person join into one waiting turn with value 0.3.
        p2 = f.s.run("material.set", drag_args(0.2));
        p3 = f.s.run("material.set", drag_args(0.3));
        const std::size_t turns_after_person = f.s.waiting_turns.size();
        // A drag step from a different confined caller must not join into the person's waiting turn.
        {
            const jage::core::McpCallScope as_call;
            const ed::McpRootsScope as_roots(&roots);
            const p::ConfinementScope confine({{resolved_other}, {}});
            other_call = f.s.run("material.set", drag_args(0.9));
        }
        const std::size_t turns_after_other = f.s.waiting_turns.size();
        if (turns_after_person != 1 || turns_after_other != 2) {
            std::printf("    turns_after_person=%zu turns_after_other=%zu\n", turns_after_person, turns_after_other);
        }
        JAGE_CHECK(turns_after_person == 1 && turns_after_other == 2);
        ed::test::HeldFlush::go = true;
        const jage::test::HangDeadline wait(60.0);
        while (!f.s.files_running().empty() && wait.open()) {
            f.s.tick(1.0f / 60.0f);
            p::sleep_ns(1'000'000);
        }
    }
    const auto finish = [&](ed::CommandResult& r) {
        const jage::test::HangDeadline wait(30.0);
        while (r.later && wait.open()) {
            f.s.tick(1.0f / 60.0f);
            ed::CommandResult out;
            if (r.later(f.s, out)) { r = std::move(out); break; }
            p::sleep_ns(1'000'000);
        }
    };
    finish(p1);
    finish(p2);
    finish(p3);
    finish(other_call);
    // Person's joined drag wrote 0.3; the second caller's separate turn was refused under its confinement.
    const double left = smoothness();
    if (!p1.ok || !p2.ok || !p3.ok || other_call.ok || left != 0.3) {
        std::printf("    p1=%d p2=%d p3=%d other_ok=%d other_err=%s smoothness=%.4f\n",
                    static_cast<int>(p1.ok), static_cast<int>(p2.ok), static_cast<int>(p3.ok),
                    static_cast<int>(other_call.ok), other_call.error.c_str(), left);
    }
    JAGE_CHECK(p1.ok && p2.ok && p3.ok && !other_call.ok && left == 0.3);
    f.s.frame_loop = false;
    f.s.watch_in_background = false;
}

// Imports queued in frame turns during an MCP scan still stage through a project's linked cache folder.
JAGE_TEST(mcp_reach, an_open_asset_pass_during_an_mcp_scan_stages_through_a_linked_cache_folder) {
    const jage::jobs::ScopedStart jobs(2);
    const jage::test::TempDir dir("reach-linked-cache", false);
    const std::string root = dir.child("game");
    const std::string ext_cache = dir.child("ext-cache");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "demo", error));
    JAGE_CHECK(p::create_directories(ext_cache) && p::create_directories(p::join(root, "assets")));
    const std::string cache_link = p::join(root, "cache");
    if ((p::exists(cache_link) && !p::remove_directory(cache_link)) || !p::create_directory_link(ext_cache, cache_link)) {
        std::printf("    cannot make a folder link here\n");
        JAGE_CHECK(false);
        return;
    }

    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = true;
    s.watch_in_background = true;
    JAGE_CHECK(s.open_project(root, error));
    const auto pump = [&](const std::function<bool()>& done) {
        const jage::test::HangDeadline wait(30.0);
        while (!done() && wait.open()) {
            s.tick(1.0f / 60.0f);
            p::sleep_ns(1'000'000);
        }
        return done();
    };
    JAGE_CHECK(pump([&] { return !s.assets()->pass_open() && s.assets()->in_flight() == 0; }));

    const std::string resolved_root = p::resolved_path(root);
    const ed::McpRoots roots;
    bool scan_done = false;
    {
        const jage::core::McpCallScope as_call;
        const ed::McpRootsScope as_roots(&roots);
        const p::ConfinementScope confine({{resolved_root}, {}});
        s.scan_beside([&](ed::Session&, const ed::Session::AssetScan&) { scan_done = true; });
    }
    // Finish the scan's walk job so asset_scan_->importing is true before the next frame tick.
    s.finish_background();
    JAGE_CHECK(!scan_done);

    // New assets open a pass whose imports are queued in take_open_turn while the MCP scan is importing.
    const std::string mat = "{\"name\":\"Person\",\"shader\":\"Standard\",\"properties\":{\"_Smoothness\":0.5}}\n";
    constexpr int kCount = 12;
    for (int i = 0; i < kCount; ++i) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "assets/person_%02d.mat.json", i);
        JAGE_CHECK(p::write_text(p::join(root, buf), mat));
    }
    {
        const auto hold = s.asset_lock();
        auto walk = s.assets()->walker(jage::assets::ScanMode::Stamps)();
        (void)s.assets()->poll(std::move(walk), false, 1);
    }
    JAGE_CHECK(s.assets()->pass_open());
    JAGE_CHECK(pump([&] { return scan_done && !s.assets()->pass_open() && s.assets()->in_flight() == 0; }));

    int ok_count = 0, fail_count = 0;
    {
        const auto hold = s.asset_lock();
        for (const auto& rec : s.assets()->records()) {
            if (!rec.path.starts_with("person_")) continue;
            if (rec.imported && rec.error.empty()) ++ok_count;
            else ++fail_count;
        }
    }
    if (ok_count != kCount || fail_count != 0) std::printf("    linked cache pass: ok=%d fail=%d\n", ok_count, fail_count);
    JAGE_CHECK(ok_count == kCount && fail_count == 0);
    s.frame_loop = false;
    s.watch_in_background = false;
    s.shutdown();
}
