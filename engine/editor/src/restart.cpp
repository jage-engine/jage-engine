// editor.restart: the state one editor leaves for the next, the process that starts it, and the command line's side (manual 14, "Restarting the editor").
#include "restart.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "jage/assets/assets.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/debug/targets.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kKnows = "editor-restart 1";  // --check's answer; another number is another form of the state file
constexpr int kCheckMs = 30000;

std::string text_of(const Value& v, std::string_view key) { const Value* x = v.find(key); return x != nullptr && x->type() == Type::String ? x->as_string() : std::string(); }
bool flag_of(const Value& v, std::string_view key) { const Value* x = v.find(key); return x != nullptr && x->type() == Type::Bool && x->as_bool(); }
std::int64_t whole_of(const Value& v, std::string_view key) { const Value* x = v.find(key); return x != nullptr && x->type() == Type::Int ? x->as_int() : 0; }
std::string hex(std::uint64_t v) { char b[17]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }

int say(std::string_view why) {
    core::emit(core::Severity::Error, "editor-restart", why);
    return 1;
}
}  // namespace

bool write_restart(const std::string& file, const RestartState& s, std::string& error) {
    Array arguments;
    for (const std::string& a : s.arguments) arguments.emplace_back(a);
    const Value v(Object{{"version", Value(1)}, {"engine", Value(s.engine)}, {"previous", Value(s.previous)}, {"arguments", Value(std::move(arguments))}, {"log", Value(s.log)}, {"person", Value(s.person)},
                         {"serial", Value(s.serial)}, {"starter", Value(static_cast<std::int64_t>(s.starter))}, {"view", s.view}});
    if (platform::create_directories(std::string(platform::parent_path(file))) && platform::write_text(file, core::json::write(v) + "\n")) return true;
    error = "cannot write " + file;
    return false;
}

bool read_restart(const std::string& file, RestartState& s, std::string& error) {
    std::string text;
    Value v;
    core::json::ParseError perr;
    if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
    if (!core::json::parse(text, v, perr) || whole_of(v, "version") != 1 || text_of(v, "engine").empty()) { error = file + " holds no restart this engine reads"; return false; }
    s = {};
    s.engine = text_of(v, "engine");
    s.previous = text_of(v, "previous");
    s.log = text_of(v, "log");
    s.person = flag_of(v, "person");
    s.serial = whole_of(v, "serial");
    s.starter = static_cast<std::uint32_t>(whole_of(v, "starter"));
    if (const Value* a = v.find("arguments"); a != nullptr && a->type() == Type::Array) for (const Value& x : a->as_array()) if (x.type() == Type::String) s.arguments.push_back(x.as_string());
    if (const Value* view = v.find("view"); view != nullptr) s.view = *view;
    return true;
}

bool restart_engine(std::string_view given, std::string& program, std::string& error) {
    program = given.empty() ? platform::executable_path() : platform::absolute_path(given);
    if (!given.empty() && platform::is_directory(program)) {
#if defined(_WIN32)
        constexpr std::string_view kPlaces[] = {"bin/jage.exe"};
#else
        constexpr std::string_view kPlaces[] = {"bin/jage", "Contents/Resources/engine/bin/jage"};
#endif
        const std::string folder = program;
        for (const std::string_view place : kPlaces) if (platform::is_regular_file(platform::join(folder, place))) { program = platform::join(folder, place); break; }
        if (program == folder) { error = folder + " holds no engine: it has no bin/jage"; return false; }
    }
    // a caller names one below a folder it may turn a link in: what is checked is what starts
    if (!given.empty() && platform::confined()) {
        const std::string real = platform::resolved_path(program);
        if (real.empty()) { error = "no engine at " + program; return false; }
        program = real;
        const platform::Confinement& held = *platform::confinement();
        std::vector<std::string> written = held.folders;
        written.insert(written.end(), held.game_folders.begin(), held.game_folders.end());
        if (std::string outside; platform::inside_folders(program, written, outside)) { error = program + " lies in a folder an MCP caller may write"; return false; }
    }
    if (!platform::is_regular_file(program)) { error = "no engine at " + program; return false; }
    platform::Process check;
    std::string out;
    const std::string_view args[] = {"editor-restart", "--check"};
    // an engine someone names is that person's program, as caller_program lets it through; this one is the engine's own
    const platform::ProgramClass whose = given.empty() ? platform::ProgramClass::Engine : platform::ProgramClass::UserSetting;
    if (!check.start(whose, program, args, {}, true)) { error = program + " does not start"; return false; }
    check.close_stdin();
    const bool knows = check.read_until(out, std::string(kKnows) + "\n", kCheckMs);
    const int code = check.wait(knows ? kCheckMs : 1000);
    if (knows && code == 0) return true;
    std::string why;
    (void)check.read_stderr(why, 0);
    const bool ended = check.exited();
    check.kill();
    (void)check.wait(1000);
    why.resize(std::min(why.find_last_not_of(" \r\n") + 1, why.size()));
    error = program + (!ended ? " does not answer" : check.term_signal() != 0 ? " does not start: signal " + std::to_string(check.term_signal()) + " ended it" : " does not start, or is too old for a restart (exit code " + std::to_string(code) + ")") +
            (why.empty() ? std::string() : ": " + why);
    return false;
}

std::vector<std::string> restart_arguments(std::span<const std::string> given, const std::string& project, const std::string& size) {
    const auto among = [](std::string_view a, std::initializer_list<std::string_view> names) { return std::find(names.begin(), names.end(), a) != names.end(); };
    std::vector<std::string> out{"editor"};
    if (!project.empty()) out.push_back(project);
    for (std::size_t i = 0; i < given.size(); ++i) {
        const std::string& a = given[i];
        const bool valued = i + 1 < given.size();
        if (a == "--run") { i += 2; continue; }
        if (among(a, {"--created-from", "--started-at", "--frames", "--screenshot", "--play-screenshot", "--assembly", "--show"})) { ++i; continue; }
        if (among(a, {"--play", "--layout-dump"}) || a.starts_with("--restart=")) continue;
        if (valued && among(a, {"--size", "--scale", "--attach-file", "--mcp-allow", "--mcp-allow-read", "--log", "--jobs"})) {
            ++i;
            if (a != "--size" || size.empty()) { out.push_back(a); out.push_back(given[i]); }
            continue;
        }
        if (!a.starts_with("--")) continue;  // the project it was started with
        out.push_back(a);
    }
    if (!size.empty()) { out.emplace_back("--size"); out.push_back(size); }
    return out;
}

Value capture_view(Session& s) {
    Object o;
    const scene::Project* const opening = s.project_opening();
    o.emplace_back("project", Value(opening != nullptr ? std::string(opening->folder()) : s.project_folder()));
    const OpenDocument* d = s.active();
    o.emplace_back("active", Value(d != nullptr ? d->name : std::string()));
    Array selected;
    std::string primary;
    if (d != nullptr)
        for (const scene::LocalId id : s.selection())
            if (const scene::Entity* e = d->doc->find(id); e != nullptr) { selected.emplace_back(hex(e->stable)); if (id == s.primary()) primary = hex(e->stable); }
    o.emplace_back("selection", Value(std::move(selected)));
    o.emplace_back("primary", Value(primary));
    if (s.world_editing() != nullptr) {
        Object world{{"world", Value(s.world_editing()->world)}};
        if (const StreamedWorldOptions* w = scene_view(s).world_options(); w != nullptr) {
            const auto whole = [&](const char* key, std::int64_t v) { world.emplace_back(key, Value(v)); };
            whole("activate", w->activate_radius);
            whole("load", w->load_radius);
            whole("commits", w->commits_per_frame);
            whole("lead", w->lead_frames);
            if (w->proxy_radius >= 0) whole("proxy_radius", w->proxy_radius);
        }
        o.emplace_back("world", Value(std::move(world)));
    }
    return Value(std::move(o));
}

void before_open(Session& s, const Value& view) {
    if (const Value* w = view.find("world"); w != nullptr && w->type() == Type::Object) s.reopen_options = *w;
}

namespace {
bool wants(const Session& s, const Value& view) { return s.has_project() && platform::normalize(s.project_folder()) == platform::normalize(text_of(view, "project")); }
void tell(Session& s, const std::string& what) { s.log(core::Severity::Warning, "editor", "restarted, but " + what); }
}  // namespace

void after_open(Session& s, const Value& view) {
    if (flag_of(view, "played")) tell(s, "Play was stopped and is not started again");
    if (!wants(s, view)) { if (!text_of(view, "project").empty()) tell(s, text_of(view, "project") + " is not open again"); return; }
    s.log(core::Severity::Info, "editor", "restarted: the undo history starts empty, all else is as before");
}

bool finish_view(Session& s, const Value& view) {
    if (!wants(s, view)) return true;
    const Value* world = view.find("world");
    const std::string active = text_of(view, "active");
    const bool in_world = world != nullptr && world->type() == Type::Object;
    if (in_world && s.world_editing() == nullptr && s.opens_world(text_of(*world, "world"))) return false;
    if (in_world && s.world_editing() == nullptr) { tell(s, "the world " + text_of(*world, "world") + " is not open; the Console says why above"); return true; }
    if (active.empty()) return true;
    if (std::string error; in_world ? s.load_scene(active, false, error) == nullptr : s.document(active) == nullptr) {
        tell(s, active + " is not open again" + (error.empty() ? std::string() : ": " + error));
        return true;
    }
    const Value* selection = view.find("selection");
    std::vector<scene::LocalId> ids;
    scene::LocalId primary;
    std::size_t wanted = 0;
    const scene::Document& doc = *s.document(active)->doc;
    const std::vector<scene::LocalId> all = doc.all();
    if (selection != nullptr && selection->type() == Type::Array)
        for (const Value& v : selection->as_array()) {
            ++wanted;
            const std::uint64_t stable = v.type() == Type::String ? std::strtoull(v.as_string().c_str(), nullptr, 16) : 0;
            const auto it = std::ranges::find_if(all, [&](scene::LocalId id) { return doc.find(id)->stable == stable; });
            if (it == all.end()) continue;
            ids.push_back(*it);
            if (v.as_string() == text_of(view, "primary")) primary = *it;
        }
    if (ids.size() != wanted) tell(s, std::to_string(wanted - ids.size()) + " of " + std::to_string(wanted) + " selected objects are gone");
    if (std::ranges::any_of(s.selection(), [&](scene::LocalId id) { return std::ranges::find(ids, id) == ids.end(); })) return true;  // someone selected something else meanwhile
    if (s.active() == nullptr || s.active()->name != active) s.set_active(active);
    s.select(std::move(ids), primary);
    return true;
}

namespace {
struct Ended { bool started = false; int code = 1, signal = 0; };

void note_failure(const RestartState& s, const Ended& e) {
    std::string text = s.engine + (!e.started ? " did not start" : e.signal != 0 ? " was ended by signal " + std::to_string(e.signal) + " before it was up" : " ended with exit code " + std::to_string(e.code) + " before it was up") + ".\n";
    if (!s.log.empty()) text += "Its log: " + s.log + "\n";
    if (s.previous != s.engine) text += "The engine before it: " + s.previous + "\n";
    text += "The project is as it was last saved; what was given up is in its cache, in recovery/kept.";
    (void)say("the editor did not start again. " + text);
    if (s.person) (void)platform::fatal_message_box("JAGE did not start again", text);
}

// The editor as a child: its output goes on where this process's does, a request to end goes to it.
Ended run_child(const RestartState& s, std::span<const std::string_view> args) {
    Ended out;
    platform::Process child;
    if (!child.start(platform::ProgramClass::Engine, s.engine, args)) return out;
    out.started = true;
    child.close_stdin();
    platform::install_termination_handler();
    std::uint32_t asked = platform::termination_count();
    std::string text;
    for (bool open = true; child.running();) {
        if (open) open = child.read(text, 100);
        else (void)child.wait(100);
        if (!text.empty()) { (void)std::fwrite(text.data(), 1, text.size(), stdout); (void)std::fflush(stdout); text.clear(); }
        if (const std::uint32_t now = platform::termination_count(); now != asked) { asked = now; platform::ask_process_to_end(child.pid()); }
    }
    while (child.read(text, 0) && !text.empty()) { (void)std::fwrite(text.data(), 1, text.size(), stdout); text.clear(); }
    (void)std::fflush(stdout);
    platform::restore_termination_handler();
    out.code = child.wait();
    out.signal = child.term_signal();
    return out;
}
}  // namespace

int run_starter(const std::string& file) {
    // an app the system started has no one waiting: the starter goes once the editor is up, so the app the person sees is the editor
    const bool stays = !platform::started_by_system();
    for (;;) {
        RestartState s;
        std::string error;
        if (!read_restart(file, s, error)) return say(error);
        s.starter = stays ? platform::current_process_id() : 0;
        if (!write_restart(file, s, error)) return say(error);
        std::vector<std::string> own = s.arguments;
        own.push_back("--restart=" + file);
        const std::vector<std::string_view> args(own.begin(), own.end());
        Ended e;
        if (stays) {
            e = run_child(s, args);
        } else if (const std::uint32_t pid = platform::launch_detached(platform::ProgramClass::Engine, s.engine, args); pid != 0) {
            e.started = true;
            while (platform::process_alive(pid) && platform::exists(file)) platform::sleep_ns(100'000'000);
            if (!platform::exists(file)) return 0;
        }
        const int code = e.signal != 0 ? 128 + e.signal : e.code;
        if (!platform::exists(file)) return code;  // it was up, and closed as an editor closes
        RestartState next;
        if (read_restart(file, next, error) && next.serial > s.serial) continue;
        note_failure(s, e);
        (void)platform::remove_file(file);
        return code != 0 ? code : 1;
    }
}

int start_again(const std::string& file) {
    (void)std::fflush(nullptr);
    assets::DerivationCache::remove_process_hold_files();
    const std::string_view args[] = {"editor-restart", "--state", file};
    platform::replace_process(platform::executable_path(), args);
    return run_starter(file);
}

namespace {
constexpr CommandParam kRestart[] = {{"engine", "string", "another engine to go on with: its jage, its installed folder or a JAGE.app (this one when absent)", false},
                                     {"save", "bool", "save everything first, without a question", false},
                                     {"discard", "bool", "drop the unsaved changes without a question; they are kept", false},
                                     {"overwrite", "bool", "also replace files another program changed since; they are kept", false}};

CommandResult editor_restart(Session& s, const CommandArgs& a) {
    if (!s.restartable) return CommandResult::fail("only an open editor restarts: a window, or jage editor --headless --attach");
    if (a.flag("save") && a.flag("discard")) return CommandResult::fail("save or discard, not both");
    std::string named, program, error;
    if ((!a.str("engine").empty() && !caller_program(s, "engine", a.str("engine"), named, error)) || !restart_engine(named, program, error)) return CommandResult::fail(error + "; this editor stays open");
    const bool person = s.ask_unsaved && !s.unattended() && !a.flag("discard") && !a.flag("save");
    const auto go = [program, person](Session& to, const Closing&) {
        to.restart_with = program;
        if (!person) to.restart = Session::Restart::Settled;
        to.window_request = "quit";
        to.touch("window");
        return CommandResult::success(Value(Object{{"engine", Value(program)}, {"restarting", Value(true)}}));
    };
    const Closing closing{a.flag("discard"), a.flag("overwrite")};
    if (person) return go(s, closing);
    const auto settle = [a, closing, go](Session& to) {
        CommandResult r = settled_first(to, "editor.restart", a, UnsavedScope::Project, {}, closing, GivesUp::First, go);
        if (!r.ok && !closing.discard) r.error += ", or save=true";
        return r;
    };
    return a.flag("save") ? saved_first(s, "editor.restart", a, {.all = true, .overwrite = closing.overwrite}, false, settle) : settle(s);
}

// The command on an open editor: the call, its answer, and with --wait the new editor's hello.
int restart_open(std::string_view target, const Value& params, bool wait) {
    const std::string spec = target.empty() ? default_attach_file() : std::string(target);
    debug::Discovery d;
    debug::Attached peer;
    std::string error;
    if (!debug::resolve_target(spec, debug::discovery_directory(), d, error)) return say("no open editor: " + error);
    if (!debug::attach_to(d, peer, error, kCheckMs)) return say("the attach to " + d.file + " failed: " + error);
    peer.stream.set_timeout(kCheckMs * 4);
    const Value request(Object{{"jsonrpc", Value("2.0")}, {"id", Value(1)}, {"method", Value("tools/call")}, {"params", Value(Object{{"name", Value("editor.restart")}, {"arguments", params}})}});
    if (!peer.stream.send_all(core::json::write_line(request) + "\n")) return say("the editor closed the connection");
    std::uint8_t bytes[4096];
    for (;;) {
        const std::size_t end = peer.rest.find('\n');
        if (end == std::string::npos) {
            const std::ptrdiff_t n = peer.stream.recv_some(bytes);
            if (n <= 0) return say("the editor gave no answer");
            peer.rest.append(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(n));
            continue;
        }
        Value message;
        core::json::ParseError perr;
        const bool read = core::json::parse(std::string_view(peer.rest).substr(0, end), message, perr);
        peer.rest.erase(0, end + 1);
        if (!read || whole_of(message, "id") != 1) continue;
        const Value* result = message.find("result");
        const Value* content = result != nullptr ? result->find("content") : nullptr;
        const std::string text = content != nullptr && content->type() == Type::Array && !content->as_array().empty() ? text_of(content->as_array().front(), "text") : core::json::write_line(message);
        if (result == nullptr || flag_of(*result, "isError")) return say(text);
        core::command_result(text + "\n");
        break;
    }
    if (!wait) return 0;
    // the old editor's files go with it: the first one that answers with another process is the new one
    for (const std::int64_t begin = platform::monotonic_ns(); platform::monotonic_ns() - begin < std::int64_t{10} * 60 * 1'000'000'000; platform::sleep_ns(250'000'000)) {
        const debug::Discovery was = d;
        debug::Discovery now;
        const std::string file = target.empty() || target.ends_with(".json") ? spec : default_attach_file();
        if (!debug::read_discovery(file, now, error) || (now.pid == was.pid && now.token == was.token)) continue;
        if (debug::Attached up; debug::attach_to(now, up, error, kCheckMs)) { core::command_result("the editor is back: process " + std::to_string(now.pid) + "\n"); return 0; }
    }
    return say("the editor did not come back in ten minutes");
}

int cmd_editor_restart(std::span<const std::string_view> args) {
    std::string target;
    Object params;
    bool wait = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool valued = i + 1 < args.size();
        if (a == "--check" && args.size() == 1) { core::command_result(std::string(kKnows) + "\n"); return 0; }
        if (a == "--state" && valued && args.size() == 2) return run_starter(std::string(args[1]));
        if (a == "--save" || a == "--discard" || a == "--overwrite") params.emplace_back(std::string(a.substr(2)), Value(true));
        else if (a == "--wait") wait = true;
        else if (a == "--engine" && valued) params.emplace_back("engine", Value(platform::absolute_path(args[++i])));
        else if (a == "--attach" && valued) target = std::string(args[++i]);
        else { (void)say("unknown argument " + std::string(a) + " (jage help editor-restart)"); return 2; }
    }
    return restart_open(target, Value(std::move(params)), wait);
}
}  // namespace
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("editor.restart", "Restart Editor", "File", "", "closes the editor and starts it again as it is: project, scenes and world, camera, selection, panels and tools; with unsaved work a window asks, an agent names save or discard; engine goes on with another engine", jage::editor::kRestart, &jage::editor::editor_restart, false, false, false, None);
JAGE_COMMAND("editor-restart", "editor", "restart the open editor as it is, or with another engine", "[--attach <pid> | <name> | <discovery json>] [--engine <jage or folder>] [--save | --discard] [--overwrite] [--wait]", &jage::editor::cmd_editor_restart, None,
             {.paths = "attach engine", .flags = "save discard overwrite wait"});
