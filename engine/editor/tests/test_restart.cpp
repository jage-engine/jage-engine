// editor.restart: the same editor again, in the same process for whoever waits for it.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>

#include "../src/restart.hpp"
#include "jage/core/json.hpp"
#include "jage/debug/targets.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace j = jage::core::json;

namespace {
std::string read(const std::string& file) { std::string t; (void)p::read_text(file, t); return t; }
// Reads until the whole line of the answer to request `id` is there; log lines may come before it.
bool answered(p::Process& from, std::string& text, int id) {
    const std::string mark = "\"id\":" + std::to_string(id) + ",";
    const jage::test::HangDeadline deadline(120.0);
    while (deadline.open()) {
        if (const std::size_t at = text.find(mark); at != std::string::npos && text.find('\n', at) != std::string::npos) return true;
        if (!from.read(text, 100) && !from.running()) return false;
    }
    return false;
}

// An open headless editor and what an attached agent asks of it.
struct Open {
    jage::test::TempDir dir;
    std::string project, attach, log, out, answer;
    p::Process editor;
    explicit Open(const char* tag) : dir(tag, false), project(p::join(dir.path(), "game")), attach(p::join(dir.path(), "attach.json")), log(p::join(dir.path(), "editor.log")) {}
    ~Open() { if (const std::uint32_t left = pid(); left != 0 && p::process_alive(left)) p::ask_process_to_end(left); }  // a failed check leaves no editor behind
    Open(const Open&) = delete;
    Open& operator=(const Open&) = delete;
    bool start(std::vector<std::string> more = {}) {
        std::vector<std::string> own{"editor", project, "--headless", "--attach", "--attach-file", attach, "--log", log, "--log-stdout", "--mcp-allow-read", dir.path()};
        own.insert(own.end(), more.begin(), more.end());
        const std::vector<std::string_view> args(own.begin(), own.end());
        if (editor.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args) && editor.read_until(out, "jage mcp --attach", 60000)) return true;
        std::printf("    %s\n", out.c_str());
        return false;
    }
    [[nodiscard]] std::uint32_t pid() const { jage::debug::Discovery d; std::string error; return p::exists(attach) && jage::debug::read_discovery(attach, d, error) ? d.pid : 0; }
    bool call(const std::string& tool, const std::string& params) {
        p::Process client;
        const std::string_view args[] = {"mcp", "--attach", attach};
        answer.clear();
        const bool heard = client.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args) && client.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") && client.write("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n") &&
                              client.write("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool + "\",\"arguments\":" + params + "}}\n") && answered(client, answer, 7);
        const bool ok = heard && answer.find("\"isError\":false") != std::string::npos;
        if (ok && tool == "editor.restart") JAGE_CHECK(client.read_until(answer, "this connection ends", 60000));
        client.close_stdin();
        (void)client.wait(30000);
        return ok;
    }
    // the next editor of the same project answers: another process, or the same one never
    bool back(std::uint32_t was) {
        const jage::test::HangDeadline deadline(120.0);
        while (deadline.open()) {
            // the file names the new editor before its first frame, which says that it is back
            if (const std::uint32_t now = pid(); now != 0 && now != was) {
                const std::string said = read(log);
                const std::size_t opened = said.rfind("console log opened by");
                if (opened != std::string::npos && said.find("restarted", opened) != std::string::npos) return true;
            }
            (void)editor.read(out, 50);
        }
        return false;
    }
    int quit() { JAGE_CHECK(call("window.quit", "{}")); return editor.wait(60000); }
};
void make_project(const Open& o) { std::string error; JAGE_CHECK(sc::Project::create(o.project, "game", error)); }
}  // namespace

JAGE_TEST(restart, the_arguments_of_the_next_start_leave_out_what_ran_once) {
    const std::vector<std::string> given{"old", "--size", "1440x900", "--run", "world.open", "{\"world\":\"w\"}", "--attach", "--attach-file", "a.json", "--log", "l.log", "--play", "--started-at", "5", "--jobs", "4", "--restart=x.json"};
    const std::vector<std::string> next = ed::restart_arguments(given, "/new", "1200x800");
    JAGE_CHECK(next == std::vector<std::string>({"editor", "/new", "--attach", "--attach-file", "a.json", "--log", "l.log", "--jobs", "4", "--size", "1200x800"}));
    JAGE_CHECK(ed::restart_arguments(given, "", "") == std::vector<std::string>({"editor", "--size", "1440x900", "--attach", "--attach-file", "a.json", "--log", "l.log", "--jobs", "4"}));
}

// With unsaved work the agent decides; without a program that starts nothing closes; whoever waits for the editor waits for the next one too.
JAGE_TEST(restart, an_agent_restarts_the_editor_and_names_what_happens_to_unsaved_work) {
    Open o("restart");
    make_project(o);
    JAGE_CHECK(o.start());
    const std::uint32_t first = o.pid();
    JAGE_CHECK(first != 0 && first == o.editor.pid() && o.call("scene.open", "{\"name\":\"main\"}") && o.call("entity.create", "{\"name\":\"Unsaved\"}"));
    JAGE_CHECK(!o.call("editor.restart", "{}") && o.answer.find("save=true") != std::string::npos && o.answer.find("discard=true") != std::string::npos);
    const std::string broken = p::join(o.dir.path(), "broken");
    JAGE_CHECK(p::write_text(broken, "no program\n"));
    JAGE_CHECK(!o.call("editor.restart", "{\"save\":true,\"engine\":\"" + broken + "\"}") && o.answer.find("this editor stays open") != std::string::npos);
    // a program an agent could have written is not started
    const std::string own = p::join(o.project, "broken");
    JAGE_CHECK(p::write_text(own, "no program\n") && !o.call("editor.restart", "{\"save\":true,\"engine\":\"" + own + "\"}") && o.answer.find("--mcp-allow-read") != std::string::npos);
    // nor is one that would start, when nobody allowed its folder
    JAGE_CHECK(!o.call("editor.restart", "{\"save\":true,\"engine\":\"" JAGE_CLI_BINARY "\"}") && o.answer.find("lies outside the folders") != std::string::npos);
    JAGE_CHECK(o.pid() == first && o.editor.running() && o.call("scene.tree", "{}") && o.answer.find("Unsaved") != std::string::npos);

    JAGE_CHECK(o.call("editor.restart", "{\"save\":true}") && o.back(first));
    const std::uint32_t second = o.pid();
    JAGE_CHECK(o.editor.running() && o.call("scene.tree", "{}") && o.answer.find("Unsaved") != std::string::npos);
    // the log of the first editor goes on
    const std::string log = read(o.log);
    JAGE_CHECK(log.find("the editor restarts with") != std::string::npos && log.find("restarted: ") > log.find("the editor restarts with"));

    // the command line's twin, with work given up, and a wait for the new editor
    JAGE_CHECK(o.call("entity.create", "{\"name\":\"Dropped\"}"));
    const std::string_view twin[] = {"editor-restart", "--attach", o.attach, "--discard", "--wait"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, twin, r) && r.exit_code == 0 && r.stdout_text.find("the editor is back: process ") != std::string::npos);
    if (r.exit_code != 0) std::printf("    %s%s\n", r.stdout_text.c_str(), r.stderr_text.c_str());
    JAGE_CHECK(o.pid() != second && o.call("scene.tree", "{}") && o.answer.find("Unsaved") != std::string::npos && o.answer.find("Dropped") == std::string::npos);
    JAGE_CHECK(o.editor.running() && o.quit() == 0 && !p::exists(o.attach));
}

#if !defined(_WIN32)
j::Value parsed(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }
namespace {
// An engine that is this one behind a script, which can look at what it is started with.
std::string engine_script(const Open& o, const std::string& on_editor) {
    const std::string file = p::join(o.dir.path(), "engine.sh");
    JAGE_CHECK(p::write_text(file, "#!/bin/sh\nset -eu\nif [ \"$1\" = editor ]; then\n" + on_editor + "\nfi\nexec \"" JAGE_CLI_BINARY "\" \"$@\"\n"));
    std::error_code ec;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, ec);
    JAGE_CHECK(!ec);
    return file;
}
}  // namespace

// Camera, selection, world and its loaded area are what they were: each start hands over the same state and the same preferences.
JAGE_TEST(restart, the_world_the_camera_and_the_selection_are_as_before) {
    if (!jage::test::require_native_backend("an open streamed world")) return;
    Open o("restart-world");
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 9;
    sc::WorldReport made;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(o.project, spec, made, error));
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(chunk.load(p::join(o.project, "scenes/world/chunks/001_001"), issues) && chunk.roots().size() > 1);
    // what a restart leaves for the first start: a chunk's scene, open, with two objects of it selected
    const auto stable = [&](std::size_t i) { char text[17]; std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(chunk.find(chunk.roots()[i])->stable)); return std::string(text); };
    ed::RestartState left;
    left.engine = JAGE_CLI_BINARY;
    left.view = parsed("{\"project\":\"" + o.project + "\",\"active\":\"world/001_001\",\"selection\":[\"" + stable(0) + "\",\"" + stable(1) + "\"],\"primary\":\"" + stable(1) +
                       "\",\"world\":{\"world\":\"world\",\"activate\":1,\"load\":3,\"commits\":4}}");
    const std::string state = p::join(o.dir.path(), "left.json");
    JAGE_CHECK(ed::write_restart(state, left, error));
    // each start keeps a copy of the state and of the preferences it finds
    const std::string prefs = [&] { ed::Session s; s.autosave_enabled = false; JAGE_CHECK(s.open_project(o.project, error)); return s.preferences_file(); }();
    const std::string seen = p::join(o.dir.path(), "seen"), engine = engine_script(o, "seen=\"" + seen + "\"\nprefs=\"" + prefs + "\"\nn=$(ls \"$seen\" | wc -l | tr -d ' ')\nfor a in \"$@\"; do case \"$a\" in --restart=*) state=\"${a#--restart=}\"; cp \"${state:?}\" \"${seen:?}/state${n:?}\"; esac; done\ncp \"${prefs:?}\" \"${seen:?}/prefs${n:?}\"");
    JAGE_CHECK(p::create_directories(seen));
    JAGE_CHECK(o.start({"--restart=" + state, "--run", "world.open", "{\"world\":\"world\",\"x\":90,\"y\":12,\"z\":90,\"activate\":1,\"load\":3,\"commits\":4}",
                        "--run", "view.camera", "{\"x\":91.5,\"y\":13.25,\"z\":88,\"yaw\":0.5,\"pitch\":-0.25}", "--run", "tool.rotate", "{}"}));
    for (int turn = 0; turn < 2; ++turn) {
        const std::uint32_t was = o.pid();
        JAGE_CHECK(o.call("editor.restart", "{\"engine\":\"" + engine + "\"}") && o.back(was));
        const jage::test::HangDeadline deadline(60.0);
        while (deadline.open() && (!o.call("world.status", "{}") || o.answer.find("001_001") == std::string::npos)) {}
    }
    const j::Value first = parsed(read(p::join(seen, "state0"))), again = parsed(read(p::join(seen, "state2")));
    const auto view = [](const j::Value& v) { const j::Value* x = v.find("view"); return x != nullptr ? j::write(*x) : std::string("none"); };
    std::printf("    before %s\n    after %s\n", view(first).c_str(), view(again).c_str());
    JAGE_CHECK(view(first) == view(again) && view(first).find("world/001_001") != std::string::npos && first.find("view")->find("selection")->as_array().size() == 2 && first.find("view")->find("world")->find("load")->as_int() == 3);
    const std::string kept = read(p::join(seen, "prefs0"));
    j::Value one = parsed(kept), two = parsed(read(p::join(seen, "prefs2")));
    // what a view was metered at last follows its frames, not the restart
    for (j::Value* v : {&one, &two}) std::erase_if(v->as_object(), [](const auto& member) { return member.first == "exposures"; });
    for (const auto& [key, value] : one.as_object()) if (const j::Value* then = two.find(key); then == nullptr || j::write(*then) != j::write(value)) std::printf("    %s: %s, then %s\n", key.c_str(), j::write(value).c_str(), then != nullptr ? j::write(*then).c_str() : "gone");
    JAGE_CHECK(!kept.empty() && j::write(one) == j::write(two) && kept.find("91.5") != std::string::npos && kept.find("\"rotate\"") != std::string::npos);
    JAGE_CHECK(o.quit() == 0);
}

static std::string program(const Open& o) { jage::debug::Discovery d; std::string error; return jage::debug::read_discovery(o.attach, d, error) ? d.program : std::string(); }

// The launcher of a game's editor: its child stays one process over a restart, ends with the last editor's code, and an attached agent goes on in the new editor.
JAGE_TEST(restart, a_launcher_keeps_its_child_and_an_agent_its_session) {
    if (!jage::test::require_native_backend("an open streamed world")) return;
    Open o("restart-launcher");
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    sc::WorldReport made;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(o.project, spec, made, error));
    const std::string script = p::join(o.dir.path(), "launch.sh"), code = p::join(o.dir.path(), "code"), child = p::join(o.dir.path(), "child");
    JAGE_CHECK(p::write_text(script, "set -eu\ncode=0\n\"$@\" & child=$!\necho \"$child\" > \"" + child + "\"\nwait \"$child\" || code=$?\necho \"$code\" > \"" + code + "\"\n"));
    const std::vector<std::string_view> args{script, JAGE_CLI_BINARY, "editor", o.project, "--size", "1440x900", "--run", "world.open", "{\"world\":\"world\",\"x\":90,\"y\":12,\"z\":90,\"activate\":1,\"load\":2}",
                                             "--run", "view.camera", "{\"x\":10,\"y\":20,\"z\":30}", "--run", "view.camera", "{\"x\":41.5,\"y\":13.25,\"z\":88}", "--attach", "--attach-file", o.attach, "--log", o.log, "--log-stdout", "--headless", "--mcp-allow-read", o.dir.path()};
    JAGE_CHECK(o.editor.start(p::ProgramClass::Toolchain, "/bin/sh", args) && o.editor.read_until(o.out, "jage mcp --attach", 60000));
    const std::uint32_t first = o.pid();
    const auto child_pid = static_cast<std::uint32_t>(std::strtoul(read(child).c_str(), nullptr, 10));
    JAGE_CHECK(first != 0 && child_pid == first && p::exists(program(o)));
    std::error_code ec;
    JAGE_CHECK(std::filesystem::equivalent(program(o), JAGE_CLI_BINARY, ec));

    p::Process agent;
    std::string heard;
    const std::string_view attach[] = {"mcp", "--attach", o.attach};
    const auto ask = [&](int id, const std::string& tool, const std::string& params) {
        heard.clear();
        return agent.write("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool + "\",\"arguments\":" + params + "}}\n") &&
               answered(agent, heard, id) && heard.find("\"isError\":false") != std::string::npos;
    };
    JAGE_CHECK(agent.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, attach) && agent.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"));
    std::uint32_t was = first;
    for (int turn = 0; turn < 2; ++turn) {
        JAGE_CHECK(ask(11 + turn * 10, "editor.restart", "{}"));
        // asked at once, answered by the editor that comes: the camera as the person left it, not as the start set it, and the open world
        const std::string before = heard;
        JAGE_CHECK(ask(12 + turn * 10, "view.camera", "{}") && heard.find("41.5") != std::string::npos);
        JAGE_CHECK((before + heard).find("notifications/jage") == std::string::npos && heard.find("jage-bridge") == std::string::npos);
        JAGE_CHECK(ask(13 + turn * 10, "world.status", "{}"));
        const std::uint32_t now = o.pid();
        JAGE_CHECK(now != 0 && now != was && now != child_pid && p::process_alive(child_pid) && !p::exists(code));
        was = now;
    }
    // the last editor's end is the child's end, with its code, and the agent's
    const std::string coded = engine_script(o, "\"" JAGE_CLI_BINARY "\" \"$@\" || true\nexit 5");
    JAGE_CHECK(ask(30, "editor.restart", "{\"engine\":\"" + coded + "\"}") && ask(31, "world.status", "{}") && o.pid() != was && p::process_alive(child_pid));
    JAGE_CHECK(ask(32, "window.quit", "{}") && o.editor.wait(60000) == 0 && read(code) == "5\n" && !p::exists(o.attach) && agent.wait(60000) == 0);
}

// An engine that answers the check and ends before its window is there: the reason, the exit code, and a project another editor opens.
JAGE_TEST(restart, an_engine_that_ends_before_it_is_up_is_named_and_lets_the_project_go) {
    Open o("restart-fails");
    make_project(o);
    const std::string script = p::join(o.dir.path(), "launch.sh"), errors = p::join(o.dir.path(), "errors"), code = p::join(o.dir.path(), "code");
    // as a launcher does: the editor is its child, and it goes on when the editor ends
    JAGE_CHECK(p::write_text(script, "set -eu\ncode=0\n\"$@\" 2> \"" + errors + "\" || code=$?\necho \"$code\" > \"" + code + "\"\n"));
    const std::vector<std::string_view> args{script, JAGE_CLI_BINARY, "editor", o.project, "--headless", "--attach", "--attach-file", o.attach, "--log", o.log, "--log-stdout", "--mcp-allow-read", o.dir.path()};
    JAGE_CHECK(o.editor.start(p::ProgramClass::Toolchain, "/bin/sh", args) && o.editor.read_until(o.out, "jage mcp --attach", 60000));
    const std::uint32_t was = o.pid();
    JAGE_CHECK(o.call("editor.restart", "{}") && o.back(was) && !p::exists(code));
    // named through a link of the project, which an agent could turn after the check: the start takes the engine that was checked
    const std::string next = p::join(o.dir.path(), "next"), link = p::join(o.project, "l"), made = engine_script(o, "exit 7");
    std::error_code ec;
    JAGE_CHECK(p::create_directories(next) && p::create_directory_link(next, link));
    std::filesystem::rename(made, p::join(next, "engine.sh"), ec);
    JAGE_CHECK(!ec && o.call("editor.restart", "{\"engine\":\"" + p::join(link, "engine.sh") + "\"}") && o.editor.wait(60000) == 0 && read(code) == "7\n");
    std::printf("    %s", read(errors).c_str());
    JAGE_CHECK(read(errors).find("/next/engine.sh ended with exit code 7 before it was up") != std::string::npos && read(errors).find("recovery/kept") != std::string::npos);
    ed::Session s;
    std::string error;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(o.project, error) && s.recoverable().empty());
}
#endif
