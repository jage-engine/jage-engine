// CLI twins of the editor: `jage edit`, `jage edit replay`, `jage mcp` and `jage editor`.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/assets/image.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/process.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/time.hpp"
#include "jage/core/profile_stream.hpp"
#include "jage/platform/window.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include <memory>
#include "jage/editor/commands.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/shader_wait.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/player/player.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/process.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/project.hpp"
#include "restart.hpp"
#include "start_window.hpp"
#include "terms_window.hpp"

namespace jage::editor {
namespace {

// Ends the global session's play mode and language server on every return of a command, before static destruction.
struct ShutdownOnReturn {
    Session& session;
    ~ShutdownOnReturn() { session.shutdown(); }
};

// The run in front of a person ends with its command, before another program takes this process.
struct EndRunOnReturn {
    ~EndRunOnReturn() { platform::end_crash_run(); }
};

struct SinkInForce {
    core::DiagnosticSink sink = nullptr;
    void* user = nullptr;
};
SinkInForce sink_in_force() {
    SinkInForce s;
    s.sink = core::diagnostic_sink(&s.user);
    return s;
}

struct ConsoleAndCaller { SinkInForce console, caller; };
void say_to_both(const core::Diagnostic& d, void* user) {
    const ConsoleAndCaller& both = *static_cast<const ConsoleAndCaller*>(user);
    both.console.sink(d, both.console.user);
    both.caller.sink(d, both.caller.user);
}

// The fatal stop of a lost device, said to the console and its log and to the caller, who sees no console of a headless editor.
int stop_on_lost_device(const SinkInForce& caller, const std::string& reason, bool interactive, const std::string& log) {
    ConsoleAndCaller both{sink_in_force(), caller};
    core::replace_diagnostic_sink(&say_to_both, &both);
    const int code = player::fatal_stop("the graphics device was lost", reason, 3, interactive, log);
    core::replace_diagnostic_sink(both.console.sink, both.console.user);
    return code;
}

std::string docs_root_guess() {
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../..", "../../..", "../share/jage"}) { const std::string n = platform::normalize(platform::join(exe, rel)); if (platform::is_directory(platform::join(n, "docs/manual"))) return n; }
    return platform::normalize(platform::join(exe, "../.."));
}

// The log a message names: this session's, else where one is written.
std::string shown_log(const Session& s) { return s.console_log_file().empty() ? platform::join(editor_log_folder(), "editor.log") : s.console_log_file(); }

// A start by double-click has no terminal to read: a person's run says it in a message box too.
int start_failed(const Session& s, bool persons, std::string_view what, const std::string& error) {
    std::printf("%s\n", error.c_str());
    return persons ? player::fatal_exit(what, error, 1, true, shown_log(s)) : 1;
}

// A folder the starter lets MCP callers reach, absolute from the working folder.
std::string allowed_folder(std::string_view folder) { return platform::normalize_as_used(platform::is_absolute(folder) ? std::string(folder) : platform::join(platform::current_directory(), folder)); }
}  // namespace

int open_start_project(EditorApp& app, const Session& s, std::string_view project, bool persons, bool beside) {
    std::string error;
    if (project.empty() || (beside ? app.open_project_beside(project, error) : app.open_project(project, error))) return 0;
    if (s.handed_off_to_engine) return 0;  // the project's own engine has it now
    return start_failed(s, persons, "the project " + std::string(project) + " did not open", error);
}

core::json::Value typed_argument(std::string_view v) {
    core::json::Value value;
    core::json::ParseError perr;
    if (!v.empty() && (v[0] == '{' || v[0] == '[' || v[0] == '"') && core::json::parse(v, value, perr)) return value;
    if (v == "true" || v == "false") return core::json::Value(v == "true");
    if (!v.empty() && v.find_first_not_of("0123456789.+-eE") == std::string_view::npos) {
        double d = 0;
#if defined(__APPLE__)
        // Floating-point from_chars requires macOS 26.
        const std::string text(v);
        char* end = nullptr;
        d = strtod_l(text.c_str(), &end, nullptr);
        const bool number = end == text.data() + text.size();
#else
        const auto first = v.front() == '+' && v.size() > 1 && v[1] != '-' ? v.data() + 1 : v.data();
        const auto result = std::from_chars(first, v.data() + v.size(), d, std::chars_format::general);
        const bool number = result.ec == std::errc() && result.ptr == v.data() + v.size();
#endif
        if (number && std::isfinite(d)) return core::json::Value(d);
    }
    return core::json::Value(v);
}

namespace {
// key=value pairs into a JSON object: numbers and booleans are typed, JSON values start with { [ or "; `stray` is the first argument that is none
core::json::Value params_from(std::span<const std::string_view> args, std::size_t from, std::string& project, std::string& scene, std::string& log, std::string& stray, Session& session) {
    core::json::Object o;
    for (std::size_t i = from; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--trust-extensions") { session.trust_on_open = true; continue; }
        if (a == "--no-extensions") { session.no_extensions = true; continue; }
        if (a == "--project" && i + 1 < args.size()) { project = std::string(args[++i]); continue; }
        if (a == "--scene" && i + 1 < args.size()) { scene = std::string(args[++i]); continue; }
        if (a == "--log" && i + 1 < args.size()) { log = std::string(args[++i]); continue; }
        const std::size_t eq = a.find('=');
        if (eq == std::string_view::npos || a.starts_with("--")) { if (stray.empty()) stray = std::string(a); continue; }
        const std::string key(a.substr(0, eq));
        const std::string_view v = a.substr(eq + 1);
        o.emplace_back(key, typed_argument(v));
    }
    return core::json::Value(std::move(o));
}

// What `jage edit help <command>` and `jage edit <command> --help` print; empty for a name that is no command.
std::string help_of(std::string_view name, const Session* session = nullptr) {
    const EditorCommand* c = session ? find_editor_command(*session, name) : find_editor_command(name);
    if (c == nullptr) return {};
    std::string text = "usage: jage edit " + std::string(c->name) + " [--project <folder>] [--scene <name>] [--log <file>] [key=value]...\n\n" + std::string(c->doc) + "\n";
    for (const CommandParam& p : c->params)
        if (!p.name.empty()) text += "  " + std::string(p.name) + " (" + std::string(p.type) + (p.required ? ", required" : "") + "): " + std::string(p.doc) + "\n";
    return text;
}
std::string edit_help(std::span<const std::string_view> args) { return args.empty() ? std::string() : help_of(args[0]); }

bool terminal_yes(const std::string& question) {
    std::printf("%s [y/N] ", question.c_str());
    std::fflush(stdout);
    char answer[16]{};
    if (!std::fgets(answer, sizeof answer, stdin)) return false;
    const std::string_view reply(answer);
    return reply == "y\n" || reply == "Y\n" || reply == "yes\n";
}

int cmd_edit(std::span<const std::string_view> args) {
    const bool list = args.empty() || args.front() == "list";
    const bool help = args.size() >= 2 && args.front() == "help";
    Session& s = global_session();
    const ShutdownOnReturn shutdown{s};
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string project, scene, log, stray;
    const bool replay = !list && args[0] == "replay";
    core::json::Value params = params_from(args, replay || help ? 2 : 1, project, scene, log, stray, s);
    const bool terminal = !core::mcp_call() && platform::input_is_terminal() && platform::output_is_terminal();
    const bool trust = !list && args.front() == "extension.trust";
    if (trust) {
        if (!terminal || s.trust_on_open) {
            std::printf("Only a person can change editor permissions. Run extension.trust in an interactive terminal without --trust-extensions.\n");
            return 1;
        }
        if (!CommandArgs{params}.flag("allow", true)) s.no_extensions = true;
    }
    if (s.trust_on_open && (project.empty() || s.no_extensions)) {
        core::emit(core::Severity::Error, "editor", "--trust-extensions needs --project and cannot go with --no-extensions");
        return 2;
    }
    if (!stray.empty()) {
        const std::size_t eq = stray.find('=');
        const std::string apart = eq != std::string::npos ? ": write " + stray.substr(0, eq) + " " + stray.substr(eq + 1) : std::string();
        std::printf("refused: %s is no key=value pair%s%s\n", stray.c_str(), apart.c_str(), replay ? "" : ("; jage edit help " + std::string(args[0]) + " lists what it takes").c_str());
        return 2;
    }
    std::string error;
    const bool pin_exempt = !list && !replay && (args[0] == "project.status" || args[0] == "project.update");
    if (!project.empty()) {
        if (pin_exempt) {
            if (params.find("project") == nullptr) params.set("project", core::json::Value(platform::absolute_path(project)));
        } else {
            s.pin_command = "edit";
            if (!s.open_project(project, error)) { std::printf("%s\n", error.c_str()); return 1; }
        }
    }
    if (help) {
        const std::string text = help_of(args[1], &s);
        std::printf("%s", text.empty() ? ("unknown editor command " + std::string(args[1]) + "\n").c_str() : text.c_str());
        return text.empty() ? 2 : 0;
    }
    if (list) {
        for (const EditorCommand& c : editor_commands(s)) std::printf("%-22s %-10s %-20s %s\n", std::string(c.name).c_str(), std::string(c.category).c_str(), std::string(c.shortcut).c_str(), std::string(c.doc).c_str());
        std::printf("usage: jage edit <command> [--project <folder>] [--scene <name>] [--log <file>] [key=value]...\n       jage edit replay <log> --project <folder> [--scene <name>]\n       jage edit help <command> [--project <folder>]\n");
        return args.empty() ? 2 : 0;
    }
    if (!scene.empty() && s.open_scene(scene, error) == nullptr) { std::printf("%s\n", error.c_str()); return 1; }
    if (!log.empty() && !s.set_command_log(log, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (replay) {
        if (args.size() < 2) { std::printf("replay needs a log file\n"); return 2; }
        std::size_t applied = 0;
        if (!s.replay(args[1], applied, error)) { std::printf("%s (after %zu commands)\n", error.c_str(), applied); return 1; }
        if (!s.save_all(error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("replayed %zu commands; active scene hash %s\n", applied, s.active() != nullptr ? std::to_string(s.active()->doc->content_hash()).c_str() : "-");
        return 0;
    }
    if (const auto* c = find_editor_command(s, args[0]); c && c->extension) {
        for (const auto& param : c->params) {
            if (param.type != "string") continue;
            const auto* v = params.find(param.name);
            if (!v || v->type() == core::json::Type::String) continue;
            for (const auto arg : args) {
                if (arg.starts_with(param.name) && arg.substr(param.name.size()).starts_with('=')) {
                    params.set(std::string(param.name), core::json::Value(arg.substr(param.name.size() + 1)));
                    break;
                }
            }
        }
    }
    if (trust && s.has_project()) {
        if (!CommandArgs{params}.flag("allow", true) && !terminal_yes("Turn off editor tools for this folder?\n" + s.extension_question())) return 1;
        s.ask_extensions = [](const std::string& folder) {
            return terminal_yes("Allow the editor folder and installed editor tools whenever you open this project?\n" + folder);
        };
    }
    if (args[0] == "extension.install" && terminal)
        s.ask_editor_author = [](const std::string& identity) {
            return terminal_yes("Compare this fingerprint with the author.\n" + identity + "\nAccept this key for editor packages?");
        };
    const CommandResult r = s.run(args[0], params);
    s.ask_editor_author = {};
    s.ask_extensions = {};
    if (!r.ok) {
        std::printf("refused: %s\n", r.error.c_str());
        if (!s.last_project_save_error().empty()) std::fprintf(stderr, "%s\n", s.last_project_save_error().c_str());
        return 1;
    }
    std::printf("%s\n", core::json::write(r.value).c_str());
    // headless edits persist: the CLI saves what it changed
    if (s.has_project()) {
        if (!s.save_all(error)) {
            std::printf("%s\n", error.c_str());
            if (!s.last_project_save_error().empty()) std::fprintf(stderr, "%s\n", s.last_project_save_error().c_str());
            return 1;
        }
        std::string perr; (void)s.save_preferences(perr);
    }
    return 0;
}

int cmd_mcp(std::span<const std::string_view> args) {
    Session& s = global_session();
    const ShutdownOnReturn shutdown{s};
    s.autosave_enabled = true;
    std::string project, docs = docs_root_guess();
    bool attach = false;
    std::string attach_target;  // --attach [<pid> | <name> | <file>]: the newest editor's file by default
    McpAllowance allowance;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (args[i] == "--allow" && i + 1 < args.size()) allowance.write.push_back(allowed_folder(args[++i]));
        else if (args[i] == "--allow-read" && i + 1 < args.size()) allowance.read.push_back(allowed_folder(args[++i]));
        else if (args[i] == "--trust-extensions") s.trust_on_open = true;
        else if (args[i] == "--no-extensions") s.no_extensions = true;
        else if (args[i] == "--no-code") allowance.no_code = true;
        else if (args[i] == "--docs" && i + 1 < args.size()) docs = std::string(args[++i]);
        else if (args[i] == "--attach") { attach = true; if (i + 1 < args.size() && !args[i + 1].starts_with("--")) attach_target = std::string(args[++i]); }
    }
    std::string error;
    if ((s.trust_on_open && (project.empty() || s.no_extensions || allowance.no_code || attach)) || (s.no_extensions && attach)) {
        core::emit(core::Severity::Error, "editor", "choose extensions on the editor or standalone server, with --project and code enabled for --trust-extensions");
        return 2;
    }
    if (attach && allowance.no_code) {
        core::emit(core::Severity::Error, "editor", "jage mcp --attach serves no tools of its own, so --no-code closes nothing: start the editor with --mcp-no-code");
        return 2;
    }
    if (attach && (!allowance.write.empty() || !allowance.read.empty())) {
        core::emit(core::Severity::Error, "editor", "jage mcp --attach serves no tools of its own, so --allow and --allow-read have nothing to widen: start the editor with --mcp-allow or --mcp-allow-read");
        return 2;
    }
    if (attach) return attach_mcp_stdio(attach_target);
    platform::ProtocolOutput answers;  // before the project opens, whose code may print
    if (!answers.take()) core::emit(core::Severity::Warning, "editor", "jage mcp: standard output could not be kept for the answers alone, so what a tool prints may stand between them");
    if (allowance.no_code) s.project_code = false;
    s.opens_start_scene = true;
    if (!project.empty()) {
        s.pin_command = "mcp";
        if (!s.open_project(platform::absolute_path(project), error)) { std::fprintf(stderr, "%s\n", error.c_str()); return 1; }
    }
    return serve_mcp_stdio(s, answers, docs, std::move(allowance));
}

// jage editor [project] [--headless] [--frames N] [--screenshot file.png] [--size WxH] [--scale N] [--layout-dump] [--show <panel>]... [--run <command> <json>]... [--play [--assembly <dll>]... [--play-screenshot <png>]] [--log <file>] [--log-stdout] [--attach] [--attach-file <json>]
struct EditorArgs {
    std::string project, screenshot, play_screenshot;
    std::vector<std::string> assemblies, shows;
    std::vector<std::pair<std::string, std::string>> runs;  // editor commands run after the project opens, in order
    bool trust = false, no_extensions = false;
    bool headless = false, layout_dump = false, play = false, serve = false, log_stdout = false;
    std::string log_file, attach_file, created_from, restart_file;  // --restart=<file>: what editor.restart left for this editor
    McpAllowance mcp_allowance;  // --mcp-allow, --mcp-allow-read, --mcp-no-code: what the attached clients reach besides the open project
    std::int64_t started_at = 0;  // --started-at: Unix milliseconds of the click that started this editor
    int frames = -1;
    std::uint32_t w = 1440, h = 900;
    bool sized = false;  // --size was given: a window opens in that size, not fitted to the screen
    float scale = 0;  // --scale: pixels per point of a headless screenshot (2 for a Retina capture)
};
EditorArgs parse_editor_args(std::span<const std::string_view> args) {
    EditorArgs e;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--headless") e.headless = true;
        else if (args[i] == "--trust-extensions") e.trust = true;
        else if (args[i] == "--no-extensions") e.no_extensions = true;
        else if (args[i] == "--layout-dump") e.layout_dump = true;
        else if (args[i] == "--frames" && i + 1 < args.size()) e.frames = std::atoi(std::string(args[++i]).c_str());
        else if (args[i] == "--screenshot" && i + 1 < args.size()) e.screenshot = std::string(args[++i]);
        else if (args[i] == "--play") e.play = true;
        else if (args[i] == "--attach") e.serve = true;
        else if (args[i] == "--attach-file" && i + 1 < args.size()) e.attach_file = std::string(args[++i]);
        else if (args[i] == "--mcp-allow" && i + 1 < args.size()) e.mcp_allowance.write.push_back(allowed_folder(args[++i]));
        else if (args[i] == "--mcp-allow-read" && i + 1 < args.size()) e.mcp_allowance.read.push_back(allowed_folder(args[++i]));
        else if (args[i] == "--mcp-no-code") e.mcp_allowance.no_code = true;
        else if (args[i] == "--log" && i + 1 < args.size()) e.log_file = std::string(args[++i]);
        else if (args[i] == "--log-stdout") e.log_stdout = true;
        else if (args[i] == "--show" && i + 1 < args.size()) e.shows.emplace_back(args[++i]);
        else if (args[i] == "--run" && i + 2 < args.size()) { e.runs.emplace_back(std::string(args[i + 1]), std::string(args[i + 2])); i += 2; }
        else if (args[i] == "--assembly" && i + 1 < args.size()) e.assemblies.emplace_back(args[++i]);
        else if (args[i] == "--play-screenshot" && i + 1 < args.size()) e.play_screenshot = std::string(args[++i]);
        else if (args[i] == "--size" && i + 1 < args.size()) { const std::string sz(args[++i]); const std::size_t x = sz.find('x'); if (x != std::string::npos) { e.w = static_cast<std::uint32_t>(std::strtoul(sz.c_str(), nullptr, 10)); e.h = static_cast<std::uint32_t>(std::strtoul(sz.c_str() + x + 1, nullptr, 10)); e.sized = true; } }
        else if (args[i] == "--scale" && i + 1 < args.size()) e.scale = static_cast<float>(std::atof(std::string(args[++i]).c_str()));
        else if (args[i].starts_with("--restart=")) e.restart_file = std::string(args[i].substr(10));
        else if (args[i] == "--created-from" && i + 1 < args.size()) e.created_from = std::string(args[++i]);
        else if (args[i] == "--started-at" && i + 1 < args.size()) e.started_at = std::strtoll(std::string(args[++i]).c_str(), nullptr, 10);
        else if (!args[i].starts_with("--")) e.project = std::string(args[i]);
    }
    return e;
}

// The command line this editor was started with, options main took out included.
std::vector<std::string> given_arguments(std::span<const std::string_view> args) {
    std::vector<std::string> all = platform::process_arguments();
    if (all.size() > 1 && all[1] == "editor") { all.erase(all.begin(), all.begin() + 2); return all; }
    return {args.begin(), args.end()};
}

// What the next editor starts with, written while this one is still open; false without a restart, or when its state cannot be written.
bool leave_restart(Session& s, EditorApp& app, bool headless, const RestartState& came, const std::string& came_file, std::span<const std::string_view> args, std::string& file) {
    RestartState next;
    next.engine = s.restart_with;
    next.previous = platform::executable_path();
    std::string size;
    if (!headless) size = std::to_string(app.main_window().points_width()) + "x" + std::to_string(app.main_window().points_height());
    next.arguments = restart_arguments(given_arguments(args), s.project_folder(), size);
    next.log = s.console_log_file();
    next.person = !headless && !platform::batch_mode();
    next.serial = came.serial + 1;
    next.starter = came.starter;
    const bool played = s.playing();
    if (played) s.stop();  // the selection and the camera of the scenes, not of the game
    next.view = capture_view(s);
    next.view.set("played", core::json::Value(played));
    if (platform::WindowState w; !headless && platform::window_state(app.main_window().window, w)) next.view.set("window", core::json::Value(core::json::Array{core::json::Value(static_cast<std::int64_t>(w.x)), core::json::Value(static_cast<std::int64_t>(w.y))}));
    file = !came_file.empty() ? came_file : platform::join(platform::join(platform::engine_local_data_directory(), "restart"), std::to_string(platform::current_process_id()) + ".json");
    std::string error;
    if (write_restart(file, next, error)) return true;
    s.log(core::Severity::Error, "editor", "the editor closes and does not start again: " + error);
    if (next.person) (void)platform::fatal_message_box("JAGE does not start again", error);
    return false;
}

// The window back where it was, when a display still shows that place.
void place_window(EditorApp& app, const core::json::Value& view) {
    const core::json::Value* at = view.find("window");
    if (at == nullptr || at->type() != core::json::Type::Array || at->as_array().size() != 2) return;
    const auto x = static_cast<std::int32_t>(at->as_array()[0].as_int()), y = static_cast<std::int32_t>(at->as_array()[1].as_int());
    for (const platform::DisplayInfo& d : platform::displays())
        if (x >= d.x && y >= d.y && x < d.x + static_cast<std::int32_t>(d.width) && y < d.y + static_cast<std::int32_t>(d.height)) { platform::set_window_position(app.main_window().window, x, y); return; }
}

int run_editor(std::span<const std::string_view> args, std::string& again) {
    EditorArgs e = parse_editor_args(args);
    RestartState came;
    if (std::string why; !e.restart_file.empty() && !read_restart(e.restart_file, came, why)) { core::emit(core::Severity::Warning, "editor", why); e.restart_file.clear(); }
    const bool restarted = !e.restart_file.empty();
    std::string& project = e.project; std::string& screenshot = e.screenshot; std::string& play_screenshot = e.play_screenshot;
    std::vector<std::string>& assemblies = e.assemblies; std::vector<std::string>& shows = e.shows;
    std::vector<std::pair<std::string, std::string>>& runs = e.runs;
    bool& headless = e.headless; bool& layout_dump = e.layout_dump; bool& play = e.play; const bool serve = e.serve; bool& log_stdout = e.log_stdout;
    std::string& log_file = e.log_file; std::string& attach_file = e.attach_file;
    int& frames = e.frames;
    std::uint32_t& w = e.w; std::uint32_t& h = e.h;
    float& scale = e.scale;
    const bool persons = editor_persons_run(args);
    // before the log and the crash watch: a person who quits here has started nothing
    if (const TermsEnd terms = ask_terms(terms_in_window(args)); terms == TermsEnd::Quit) return 0;
    else if (terms == TermsEnd::Accepted) e.started_at = 0;  // the time of the question is no opening time
    EditorStart start;  // after the question about the terms, which stands alone, and before everything that takes time
    if (persons) start.open(restarted ? &came.view : nullptr);
    if (!screenshot.empty() || layout_dump) headless = headless || !platform::has_display();
    Session& s = global_session();
    s.persons_run = persons;
    s.start_view = persons || (project.empty() && !screenshot.empty());  // a picture without a project shows what a person sees
    // --created-from belongs to the project this start opens, never to one a later command opens
    s.created_from = project.empty() ? std::string() : e.created_from;
    const EndRunOnReturn run;
    const ShutdownOnReturn shutdown{s};  // declared before the app: the app releases the Game View first
    const platform::CrashReportStart crashes = platform::engine_crash_start(platform::CrashRole::Editor, {});
    if (!headless && platform::crash_capture_armed()) (void)platform::install_crash_report(crashes);  // from the command that started it
    if (persons) {
        (void)platform::report_ended_runs(crashes.folder);
        (void)platform::hold_crash_run(crashes);
    }
    const SinkInForce caller = sink_in_force();  // under the command line it writes to stderr
    s.install_console_sink();
    // the console's mirror: a log per session in the user data directory (the previous one kept beside it), stdout on request
    s.console_stdout = log_stdout;
    if (log_file.empty() && (!headless || serve)) (void)s.open_editor_log(editor_log_folder());
    else if (!log_file.empty()) {
        std::string log_error;
        if (!s.open_console_log(log_file, log_error)) {
            if (!restarted) {
                core::replace_diagnostic_sink(caller.sink, caller.user);
                core::emit(core::Severity::Error, "editor", log_error);
                return 1;
            }
            core::emit(core::Severity::Warning, "editor", log_error + "; the restarted editor goes on without it");
        }
    }
    if (!e.created_from.empty() && project.empty()) s.log(core::Severity::Warning, "editor", "--created-from " + e.created_from + " is ignored: no project is named");
    // a click time from the future or older than an hour measures nothing
    const std::int64_t now_ms = platform::wall_ns() / 1000000;
    if (e.started_at > 0 && (e.started_at > now_ms + 5000 || now_ms - e.started_at > std::int64_t{3600} * 1000)) {
        s.log(core::Severity::Warning, "editor", "--started-at " + std::to_string(e.started_at) + " is ignored: it lies in the future or more than an hour back");
        e.started_at = 0;
    }
    s.open_world_in_background = !headless;  // the window paints while the world's files are checked
    if (e.trust && (e.project.empty() || e.no_extensions)) {
        core::emit(core::Severity::Error, "editor", "--trust-extensions needs a project and cannot go with --no-extensions");
        return 2;
    }
    s.trust_on_open = e.trust;
    s.no_extensions = e.no_extensions;
    s.auto_compile_schemas = !headless && !play;  // interactive opens compile C# schemas off-thread before Play
    EditorApp app(s, headless);
    std::string error;
    if (!app.init(error, [&start](ui::HostStart part) { start.step(part == ui::HostStart::Device ? StartStep::Graphics : part == ui::HostStart::Interface ? StartStep::Interface : StartStep::Window); })) {
        if (!app.device_lost().empty()) return stop_on_lost_device(caller, app.device_lost(), !headless, shown_log(s));
        return start_failed(s, persons, "the editor's window did not open", error);
    }
    if (persons) app.look_for_crashes(crashes.folder);
    if (scale > 0) app.set_dpi(scale);  // headless only: a window takes its screen's scale
    if (headless || e.sized) app.set_size(w, h);
    if (restarted) {
        if (!headless) place_window(app, came.view);
        before_open(s, came.view);
    }
    // a window paints while its project is read; what the command line does with the project needs it at once
    const bool beside = !headless && !play && frames <= 0 && runs.empty() && shows.empty() && screenshot.empty() && !layout_dump;
    if (const int failed = open_start_project(app, s, project, persons, beside); failed != 0) return failed;
    const scene::Project* const shown = s.project_opening() != nullptr ? s.project_opening() : s.project();
    start.step(StartStep::Project, shown != nullptr ? shown->title() : std::string());
    bool told = !restarted;
    // the step a program that started this editor measures: from its click to the first frame of the project (manual 14, "Timed steps")
    const std::string started_step = e.created_from.empty() ? "open" : "create";
    bool started_logged = e.started_at <= 0 || project.empty();
    bool scene_logged = started_logged;  // and to the first frame that drew the scene with every awaited asset bound
    for (const std::string& p : shows) (void)s.run("window.show", core::json::Value(core::json::Object{{"panel", core::json::Value(p)}}));
    for (const auto& [name, json] : runs) {
        core::json::Value params;
        core::json::ParseError perr;
        if (!core::json::parse(json, params, perr)) { std::printf("--run %s: the parameters are not JSON\n", name.c_str()); return 2; }
        const Session::AtOnce whole(s);  // the next one and the exit code go by its end
        const CommandResult r = s.run(name, params);
        if (!r.ok) {
            std::printf("--run %s: %s\n", name.c_str(), r.error.c_str());
            if (std::string holder; (headless || platform::batch_mode()) && s.has_unsaved_project(holder)) {
                std::fprintf(stderr, "%s\n", s.unsaved_project_message(holder).c_str());
                s.discard_project_save();
            }
            return 1;
        }
    }
    if (frames < 0) frames = headless && !serve ? 2 : 0;
    if (serve && frames > 0) { std::printf("--attach serves an open editor: it takes no --frames\n"); return 2; }
    // the open editor serves MCP to attached agents (a windowed one always, a headless one with --attach); the full surface only with --attach
    std::unique_ptr<AttachServer> attached;
    if ((!headless || serve) && frames == 0) {
        attached = std::make_unique<AttachServer>(s, docs_root_guess(), attach_file.empty() ? default_attach_file() : attach_file, serve ? ToolSurface::Full : ToolSurface::Channel, e.mcp_allowance);
        if (!attached->start(error)) { s.log(core::Severity::Warning, "editor", "attach: " + error); attached.reset(); }
        else s.log(core::Severity::Info, "editor", "attach: 127.0.0.1:" + std::to_string(attached->port()) + ", jage mcp --attach");
    }
    std::uint64_t play_compile = 0;  // the compile --play waits for while the frames go on (status line, Cancel)
    if (play) {
        // play mode from the command line: the Game View shows it from the first frame (manual 14, "Game view"); named assemblies replace the compile
        const CommandResult r = s.run("play.start", core::json::Value(core::json::Object{{"compile", core::json::Value(assemblies.empty())}}));
        if (!r.ok) { std::printf("%s\n", r.error.c_str()); return 1; }
        if (const core::json::Value* op = r.value.find("operation"); op != nullptr && op->type() == core::json::Type::Int) play_compile = op->as_uint();
    }
    // the assemblies load after the first frame, once the Game View's window is bound (Screen reads its size)
    auto load_assemblies = [&]() {
        for (const std::string& a : assemblies) {
            core::json::Object o;
            o.emplace_back("path", core::json::Value(a));
            o.emplace_back("kind", core::json::Value("cs"));
            const CommandResult l = s.run("script.load", core::json::Value(std::move(o)));
            if (!l.ok) { std::printf("%s\n", l.error.c_str()); return false; }
        }
        return true;
    };
    if (!play_screenshot.empty() && frames <= 0) { std::printf("--play-screenshot needs --frames N: it is the last frame\n"); return 2; }
    double last = static_cast<double>(platform::monotonic_ns()) / 1e9;
    int done = 0;
    const bool interactive = frames == 0 && (!headless || attached != nullptr);
    s.restartable = interactive;
    bool up = !restarted, back = !restarted, pictured = false;
    while (true) {
        // an open editor with nothing changing blocks on the platform's events until input, a wake or its next timer
        if (interactive) if (const double wait = app.idle_wait(); wait > 0) {
            core::profile_point(core::TraceKind::Heartbeat,"Before idle","Window");
            platform::wait_events(wait);
            core::profile_point(core::TraceKind::Heartbeat,"Awake","Window",2);
        }
        const double now = static_cast<double>(platform::monotonic_ns()) / 1e9;
        // the time that passed, also while the loop waited, up to a second; a game steps at most 0.1 s of it (EditorApp::frame)
        const float dt = static_cast<float>(std::min(1.0, now - last));
        last = now;
        const std::int64_t frame_start = platform::monotonic_ns();
        if (!play_screenshot.empty() && done + 1 == frames && game_view(s).host() != nullptr) game_view(s).host()->capture_next_frame();
        if (!app.frame(dt)) break;
        if (headless && !screenshot.empty()) app.fit_game_to_tab();
        if (platform::crash_run_note_due()) {
            jobs::JobDesc d;
            d.name = "crash-run-note";
            d.subsystem = "platform";
            d.background = true;
            d.fn = &platform::note_crash_run;
            jobs::run(std::move(d));
        }
        if (!up) { up = true; (void)platform::remove_file(e.restart_file); }  // the first frame is there: the starter need not watch for it
        if (!pictured) {
            pictured = true;
            std::string window_line, frame_line;
            start.shown(e.started_at, window_line, frame_line);
            for (const std::string& line : {window_line, frame_line}) if (!line.empty()) s.log(core::Severity::Info, "editor", line);
        }
        const bool opening = s.project_opening() != nullptr;
        if (!told && !opening) { told = true; after_open(s, came.view); }
        if (!back && told) back = finish_view(s, came.view);
        if (!started_logged && !opening) {
            started_logged = true;
            char seconds[32];
            std::snprintf(seconds, sizeof(seconds), "%.3f", static_cast<double>(platform::wall_ns() / 1000000 - e.started_at) / 1000.0);
            s.log(core::Severity::Info, "editor", "start: " + started_step + " " + seconds + " s");
        }
        if (!scene_logged && !opening && (scene_view(s).stats().renders > 0 || game_view(s).stats().renders > 0) && scene_view(s).assets_loading() == 0 && game_view(s).assets_loading() == 0) {
            scene_logged = true;
            char seconds[32];
            std::snprintf(seconds, sizeof(seconds), "%.3f", static_cast<double>(platform::wall_ns() / 1000000 - e.started_at) / 1000.0);
            s.log(core::Severity::Info, "editor", "start: scene " + std::string(seconds) + " s");
        }
        if (attached) attached->pump(app.budget());
        platform::pace_frame(frame_start);
        // --frames counts the frames of play mode: a compile's frames come before them, its refusal ends a counted run
        if (play_compile != 0) {
            const int outcome = s.play_build_outcome(play_compile);
            if (outcome == 0) {
                if (headless) platform::sleep_ns(8'000'000);
                continue;
            }
            play_compile = 0;
            if (outcome < 0 && !interactive) { std::printf("%s\n", s.play_refusal().c_str()); return 1; }
        }
        if (play && done == 0 && s.play_ready()) continue;  // a window paints the start's first step before play mode begins
        if (play && done == 0 && !interactive && !s.playing() && !s.play_refusal().empty()) { std::printf("%s\n", s.play_refusal().c_str()); return 1; }
        if (headless && s.background_running("profiler-open")) {
            platform::sleep_ns(8'000'000);
            continue;
        }
        if (headless && !s.profiler_error.empty()) { std::printf("%s\n",s.profiler_error.c_str()); return 1; }
        ++done;
        if (play && done == 1 && s.playing() && !load_assemblies()) return 1;
        if (frames > 0 && done >= frames) break;
        if (headless && frames == 0 && !attached) break;
    }
    if (!app.device_lost().empty()) {
        std::string perr;
        (void)s.save_preferences(perr);
        return stop_on_lost_device(caller, app.device_lost() + (s.recovery_note().empty() ? "" : "\n\n" + s.recovery_note()), !headless, shown_log(s));
    }
    if (!s.restart_with.empty()) {
        s.restart = Session::Restart::Closing;
        const bool waits = restarted && came.starter != 0 && platform::process_alive(came.starter);
        if (std::string file; leave_restart(s, app, headless, came, waits ? e.restart_file : std::string(), args, file)) {
            if (!waits) again = file;
            s.log(core::Severity::Warning, "editor", "the editor restarts with " + s.restart_with + ": this connection ends, and the new editor answers through the same discovery file");
            if (attached) { attached->pump(); attached->announce_restart(file); }
        }
    }
    if (layout_dump) std::printf("%s", app.layout().text().c_str());
    if (!screenshot.empty()) {
        std::vector<std::uint8_t> pixels;
        if (!app.screenshot(pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        assets::Image img;
        img.width = app.main_window().width; img.height = app.main_window().height; img.pixels = std::move(pixels);
        if (!platform::write_file(screenshot, assets::encode_png(img))) { std::printf("cannot write %s\n", screenshot.c_str()); return 1; }
        std::printf("wrote %s\n", screenshot.c_str());
    }
    if (!play_screenshot.empty()) {
        std::vector<std::uint8_t> pixels;
        std::uint32_t pw = 0, ph = 0;
        // the Game View's last frame; a view that drew none (its tab hidden) renders one now
        GameView& game = game_view(s);
        bool waited = false;
        if (s.in_window() && game.host() != nullptr) {
            const core::LoadWait held("what the Game view still lacks, for --play-screenshot");
            for (const std::int64_t until = platform::monotonic_ns() + ShaderWait::kPictureNs; game.lacks().comes && platform::monotonic_ns() < until; waited = true) {
                platform::sleep_ns(1'000'000);
                if (!game.render_now(error, nullptr, nullptr, nullptr, false)) break;
            }
        }
        if (waited || game.host() == nullptr || !game.host()->captured(pixels, pw, ph)) {
            pixels.clear();
            if (!game.render_now(error, &pixels, &pw, &ph)) { std::printf("no Game View frame was captured: %s\n", error.c_str()); return 1; }
        }
        core::json::Object missing;
        say_lacks(s, "game", missing);
        assets::Image img;
        img.width = pw; img.height = ph; img.pixels = std::move(pixels);
        if (!platform::write_file(play_screenshot, assets::encode_png(img))) { std::printf("cannot write %s\n", play_screenshot.c_str()); return 1; }
        std::printf("wrote %s\n", play_screenshot.c_str());
    }
    std::string perr;
    (void)s.save_preferences(perr);
    if (std::string holder; (headless || platform::batch_mode()) && s.has_unsaved_project(holder)) {
        std::fprintf(stderr, "%s\n", s.unsaved_project_message(holder).c_str());
        s.discard_project_save();
        return 1;
    }
    return 0;
}

int cmd_editor(std::span<const std::string_view> args) {
    std::string again;
    const int code = run_editor(args, again);
    if (again.empty()) return code;
    global_session().close_project();  // the new editor opens it: nothing of it stays held here
    return start_again(again);
}

bool probe_editor_headless() {
    platform::ScopedTempDir root_temp("editor-probe");
    const std::string& root = root_temp.path();
    std::string error;
    if (!scene::Project::create(root, "probe", error)) return false;
    Session s;
    s.autosave_enabled = false;
    if (!s.run("project.open", [&] { core::json::Object o; o.emplace_back("folder", core::json::Value(root)); return core::json::Value(std::move(o)); }()).ok) return false;
    if (!s.run("scene.open", [] { core::json::Object o; o.emplace_back("name", core::json::Value("main")); return core::json::Value(std::move(o)); }()).ok) return false;
    const CommandResult c = s.run("entity.create", [] { core::json::Object o; o.emplace_back("name", core::json::Value("Probe")); return core::json::Value(std::move(o)); }());
    const bool ok = c.ok && s.run("edit.undo").ok && s.run("edit.redo").ok && s.run("scene.save").ok && s.active()->doc->entity_count() == 1 && palette_search("undo").size() >= 1;
    if (!ok) return false;
    // a scene UI document in the Game View's Edit Mode: on a device without a native backend both answer and say why in `note`
    const CommandResult hud = s.run("ui.new", [] { core::json::Object o; o.emplace_back("name", core::json::Value("Hud")); return core::json::Value(std::move(o)); }());
    const CommandResult docs = s.run("ui.documents");
    const CommandResult status = s.run("game.status");
    if (!hud.ok || !docs.ok || !status.ok) return false;
    const core::json::Value* list = docs.value.find("documents");
    const core::json::Value* shown = status.value.find("documents");
    const bool live = list != nullptr && list->type() == core::json::Type::Array && list->as_array().size() == 1 && shown != nullptr && shown->as_int() == 1;
    const core::json::Value* mode = status.value.find("mode");
    return mode != nullptr && mode->as_string() == "edit" && (live || docs.value.find("note") != nullptr);
}

}  // namespace

bool editor_persons_run(std::span<const std::string_view> editor_args) {
    const EditorArgs e = parse_editor_args(editor_args);
    // a person's run: none of the flags a script or a test starts the editor with
    std::string batch;
    return !e.headless && e.frames < 0 && e.screenshot.empty() && !e.layout_dump && e.runs.empty() && !e.play && !e.serve && e.attach_file.empty() &&
           !(platform::get_env("JAGE_BATCH", batch) && batch == "1");
}

ToolSurface attach_surface(std::span<const std::string_view> editor_args) { return parse_editor_args(editor_args).serve ? ToolSurface::Full : ToolSurface::Channel; }
}  // namespace jage::editor

JAGE_COMMAND_HELP("edit", "editor", "run an editor command headless against a project, or replay a command log", "<command> [--project <folder>] [--trust-extensions | --no-extensions] [--scene <name>] [--log <file>] [key=value]... | replay <log> --project <folder> [--scene <name>] | help <command> [--project <folder>] | list [--project <folder>]", &jage::editor::cmd_edit, &jage::editor::edit_help, None,
             {.values = "scene", .paths = "project log", .flags = "trust-extensions no-extensions"});
JAGE_COMMAND("editor", "editor", "open the editor on a project (windowed), or run it headless for frames, a layout dump or a screenshot; without a project opens the start view; --mcp-no-code closes the tools declared to run project code for its MCP clients, a list and no sandbox", "[project] [--trust-extensions | --no-extensions] [--headless] [--frames N] [--screenshot <png>] [--size WxH] [--scale N] [--layout-dump] [--show <panel>]... [--run <command> <json>]... [--play [--assembly <dll>]... [--play-screenshot <png>]] [--log <file>] [--log-stdout] [--attach] [--attach-file <json>] [--mcp-allow <folder>]... [--mcp-allow-read <folder>]... [--mcp-no-code] [--created-from <template id>] [--started-at <unix milliseconds>]", &jage::editor::cmd_editor, None,
             {.values = "frames size scale show created-from started-at",
              .paths = "screenshot assembly play-screenshot log attach-file mcp-allow mcp-allow-read",
              .flags = "headless layout-dump play log-stdout attach mcp-no-code trust-extensions no-extensions",
              .group = {"run", 2, 0}});
JAGE_COMMAND("mcp", "editor", "serve the editor commands and the CLI as MCP tools on stdio, or bridge stdio to an open editor; --no-code closes the tools declared to run project code, a list and no sandbox", "[--project <folder>] [--trust-extensions | --no-extensions] [--allow <folder>]... [--allow-read <folder>]... [--no-code] [--docs <root>] [--attach [<pid> | <name> | <discovery json>]]", &jage::editor::cmd_mcp, None,
             {.paths = "project allow allow-read docs", .flags = "no-code attach trust-extensions no-extensions"});
JAGE_TEST_SCENE_PROBE("headless", "editor", &jage::editor::probe_editor_headless);
