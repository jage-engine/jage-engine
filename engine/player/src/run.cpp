// The player's run, its log, the fatal-exit path and a built player's options (manual chapter 26).
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <vector>

#if defined(JAGE_PLAYER_RENDER_TWINS)
#include "jage/video/video.hpp"
#endif
#include "bench_host.hpp"
#include "issues.hpp"
#include "report_session.hpp"
#include "jage/player/fatal.hpp"
#include "options.hpp"
#include "pipeline_identity.hpp"
#include "startup.hpp"
#include "steam_gate.hpp"
#include "jage/ar/report.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/android.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/build/build.hpp"
#include "../../build/src/project_revision.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/capture.hpp"
#include "jage/player/determinism_probe.hpp"
#include "jage/player/reports.hpp"
#include "jage/platform/confine.hpp"
#include "jage/player/screensaver.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/persist/server_exit.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/java_report.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/speech.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "frame_rate_policy.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::player {
namespace {

std::string_view severity_name(core::Severity s) {
    switch (s) {
        case core::Severity::Trace: return "trace";
        case core::Severity::Info: return "info";
        case core::Severity::Warning: return "warning";
        case core::Severity::Error: return "error";
        case core::Severity::Fatal: return "fatal";
    }
    return "info";
}

// The player log: every message from Info up into the file, the run's issues from Warning up, then the console.
struct Log {
    platform::LogFile file;
    IssueCollector* issues = nullptr;
    annotate::DiagnosticsRing* annotate_ring = nullptr;
    core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    std::optional<core::Severity> level;  // --log-level
};

void log_sink(const core::Diagnostic& d, void* user) {
    auto& log = *static_cast<Log*>(user);
    telemetry::record(d);
    if (const auto fn = privacy_hooks().record) fn(d);
    if (log.issues != nullptr) log.issues->record(d, !scripting::emitting_fault());
    if (log.annotate_ring != nullptr) log.annotate_ring->record(d.severity, d.subsystem, d.message);
    if (d.severity >= core::Severity::Info && log.file.is_open()) {
        std::string line = "[" + std::string(severity_name(d.severity)) + "] " + std::string(d.subsystem) + ": " + std::string(d.message) + "\n";
        log.file.add(line);
        if (d.severity == core::Severity::Fatal) (void)log.file.finish(platform::kLogEndNs);  // emit ends the process
    }
#if defined(__ANDROID__)
    if (log.previous != nullptr) log.previous(d, log.previous_user);  // logcat takes every message
#else
    // the sink before this one is the command's own, which shows nothing below Warning but the lines that show at every level
    const bool shows = detail::console_shows(d.severity, d.subsystem, core::in_game_line(), log.level);
    if (log.previous != nullptr && (shows || !log.level)) log.previous(d, log.previous_user);
    if (shows && d.severity < core::Severity::Warning && !detail::always_shown(d.severity, d.subsystem))
        std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
#endif
}

std::string log_folder() {
    const std::string base = bundle_log_base();
    return base.empty() ? platform::persistent_data_path() : platform::role_folder_in(base);
}

std::mutex g_log_override_mutex;
std::string g_log_override;

std::string swap_log_override(std::string next) {
    std::lock_guard<std::mutex> lock(g_log_override_mutex);
    std::string prev = std::move(g_log_override);
    g_log_override = std::move(next);
    return prev;
}

std::string active_log_override() {
    std::lock_guard<std::mutex> lock(g_log_override_mutex);
    return g_log_override;
}

std::string previous_log_for(std::string_view path) {
    const std::string parent(platform::parent_path(path));
    const std::size_t slash = path.find_last_of("/\\");
    const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const std::size_t dot = name.rfind('.');
    const std::string prev_name = (dot != std::string_view::npos && dot > 0)
                                      ? std::string(name.substr(0, dot)) + "-prev" + std::string(name.substr(dot))
                                      : std::string(name) + "-prev";
    return parent.empty() ? prev_name : platform::join(parent, prev_name);
}

// Whether a file that starts with `head` starts with a line as log_sink writes it.
bool starts_like_a_log(std::string_view head) {
    const std::string_view line = head.substr(0, head.find('\n'));
    for (const core::Severity s : {core::Severity::Info, core::Severity::Warning, core::Severity::Error, core::Severity::Fatal})
        if (line.starts_with("[" + std::string(severity_name(s)) + "] ") && line.find(": ") != std::string_view::npos) return true;
    return false;
}

// --log writes a new file, an empty one or an earlier player log, and so does the name the earlier one gets; `error` names anything else.
bool log_override_usable(std::string_view log, std::string& error) {
    const std::string path = platform::absolute_path(log);
    for (const std::string& file : {path, previous_log_for(path)}) {
        if (!platform::exists(file) && !platform::is_link(file)) continue;
        platform::AppendFile look;
        std::string head;
        if (!look.open_existing(file, head, 256)) error = "--log " + path + " is refused: " + file + " is no file this run may write (a folder, a link or a device is none)";
        else if (!head.empty() && !starts_like_a_log(head)) error = "--log " + path + " is refused: " + file + " is no player log and stays as it is; name another file";
        else continue;
        return false;
    }
    return true;
}

class LogScope {
public:
    // a run with `log_override` writes there and leaves the session marker of the role folder alone
    explicit LogScope(IssueCollector* issues = nullptr, bool enable_annotate_ring = false, bool track = false, std::string_view log_override = {}, std::optional<core::Severity> level = {},
                      std::string_view project = {}) {
        reset_fatal();
        log_.level = level;
        if (!log_override.empty()) {
            previous_override_ = swap_log_override(platform::absolute_path(log_override));
            has_override_ = true;
            track = false;
        }
        log_.issues = issues;
        if (enable_annotate_ring) {
            ring_ = std::make_unique<annotate::DiagnosticsRing>(project);
            log_.annotate_ring = ring_.get();
            annotate::set_active_diagnostics_ring(ring_.get());
        }
        log_.previous = core::diagnostic_sink(&log_.previous_user);
        const std::string path = log_path(), previous = previous_log_path();
        (void)platform::create_directories(std::string(platform::parent_path(path)));
        const std::string folder(platform::parent_path(path));
        bool busy = false;
        // a second run of the game beside this one leaves the log before it alone
        if (track) (void)lock_.acquire(platform::join(folder, "jage-session.lock"), &busy);
        const bool kept = !busy && keep_previous_log(path, previous);
        (void)log_.file.open(path);
        scripting::bindings::set_log_paths(log_.file.is_open() ? path : std::string(), kept ? previous : std::string());
        core::set_diagnostic_sink(&log_sink, &log_);
        startup::set_logging(true);
        previous_ = kept ? previous : std::string();
    }
    ~LogScope() {
        startup::set_logging(false);
        scripting::bindings::set_log_paths({}, {});
        core::set_diagnostic_sink(log_.previous, log_.previous_user);
        if (ring_) annotate::set_active_diagnostics_ring(nullptr);
        log_.file.close();
        if (has_override_) (void)swap_log_override(std::move(previous_override_));
    }
    LogScope(const LogScope&) = delete;
    LogScope& operator=(const LogScope&) = delete;
    [[nodiscard]] const std::string& previous() const noexcept { return previous_; }  // the kept log of the run before

private:
    std::unique_ptr<annotate::DiagnosticsRing> ring_;
    platform::FileLock lock_;
    std::string previous_;
    Log log_;
    std::string previous_override_;
    bool has_override_ = false;
};

// What an earlier run of the game left in `crashes` beside its log, and this run's own report (manual 26, "After a crash").
class GameCrashes {
public:
    // `person`: the run is in front of one. `capture`: this run's crash is the game's own, not that of the command that started it.
    GameCrashes(platform::CrashReportStart start, bool person, bool capture, const std::string& previous_log) {
        const std::size_t ended = platform::report_ended_runs(start.folder);
        std::vector<std::string> fresh;
        for (std::string& path : platform::crash_reports(start.folder))
            if (path.ends_with(platform::kCrashReportNew)) fresh.push_back(std::move(path));
        std::string text;
        if (ended != 0 || !fresh.empty()) {
            const std::string& where = fresh.empty() ? previous_log : start.folder;
            text = platform::application_name() + " closed unexpectedly last time. " + (fresh.empty() ? "Log: " : "Record: ") + where +
                "\nDas Spiel wurde beim letzten Mal unerwartet beendet. " + (fresh.empty() ? "Protokoll: " : "Aufzeichnung: ") + where;
            core::emit(core::Severity::Info, "player", text);
        }
        set_previous_notice(std::move(text), ended != 0, person ? std::move(fresh) : std::vector<std::string>());
        if (ended != 0) emit_tail(previous_log);
        if (capture) {
            armed_ = !platform::crash_capture_armed();
            (void)platform::install_crash_report(start);
        }
        if (person) (void)platform::hold_crash_run(start);
    }
    ~GameCrashes() {
        platform::end_crash_run();
        if (armed_) platform::remove_crash_capture();
    }
    GameCrashes(const GameCrashes&) = delete;
    GameCrashes& operator=(const GameCrashes&) = delete;

private:
    static void emit_tail(const std::string& previous_log) {
        platform::MappedFile file;
        if (previous_log.empty() || platform::is_link(previous_log) || !file.open(previous_log) || file.bytes().empty()) return;
        const auto tail = file.bytes().last(std::min<std::size_t>(file.bytes().size(), 16384));
        std::string_view lines(reinterpret_cast<const char*>(tail.data()), tail.size());
        unsigned count = 0;
        for (auto i = lines.size(); i > 0; --i)
            if (lines[i - 1] == '\n' && ++count > 30) { lines.remove_prefix(i); break; }
        const core::GameLineScope own;  // the game's lines are among them
        core::emit(core::Severity::Info, "previous", lines);
    }

    bool armed_ = false;
};

std::string crash_token(std::string_view text) {
    std::string out;
    for (const char c : text.substr(0, 80))
        out += (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '+' || c == '-' ? c : '_';
    return out.empty() ? std::string("-") : out;
}

std::string crash_hex(std::uint64_t value) {
    char text[19];
    const auto end = std::to_chars(text + 2, text + sizeof text, value, 16).ptr;
    text[0] = '0';
    text[1] = 'x';
    return std::string(text, end);
}

std::string crash_json(const platform::CrashRecord& r) {
    core::json::Array modules, frames;
    for (const platform::CrashModule& m : r.modules) modules.emplace_back(core::json::Object{{"name", m.name}, {"id", m.id}});
    for (const platform::CrashFrame& f : r.frames) {
        if (f.module >= 0) frames.emplace_back(core::json::Object{{"module", f.module}, {"offset", crash_hex(f.offset)}});
        else frames.emplace_back(core::json::Object{{"address", crash_hex(f.offset)}});
    }
    std::string text = core::json::write_line(core::json::Object{
        {"version", 1}, {"build", r.build}, {"engine", r.engine}, {"platform", r.platform}, {"time", r.time}, {"signal", r.signal},
        {"number", r.number}, {"code", r.code}, {"address", crash_hex(r.address)},
        {"thread", core::json::Object{{"id", r.thread_id}, {"name", telemetry::scrub(r.thread)}}}, {"modules", std::move(modules)}, {"frames", std::move(frames)}});
    text.pop_back();
    return text;
}

// A verified server build records its own native fault beside its log; its next start reads the record once (manual 26, "Native crash records").
class ServerCrash {
public:
    ServerCrash(bool server, std::string_view build) {
        if (!server || !platform::crash_capture_available()) return;
        const std::string folder = log_folder();  // with --log too: the next start looks here
        (void)platform::create_directories(folder);
        bool busy = false;
        if (folder.empty() || !lock_.acquire(platform::join(folder, "jage-server-crash.lock"), &busy)) {
            core::emit(core::Severity::Warning, "player", busy ? "native crash capture is off: another server process holds this folder's crash record" : "native crash capture is off: its lock did not open");
            return;
        }
        const std::string path = platform::join(folder, "jage-server-crash");
        platform::CrashRecord previous;
        if (platform::take_crash_record(path, previous)) {
            previous_ = crash_json(previous);
            previous_build_ = previous.build;
            core::emit(core::Severity::Info, "player", "the previous run of build " + previous.build + " ended with " + previous.signal + " in thread " + std::to_string(previous.thread_id) + "; Application.PreviousCrash holds its record");
        }
        set_previous_crash(previous_);
        armed_ = platform::install_crash_capture(path, {crash_token(build), crash_token(core::build_commit()), crash_token(core::build_platform())});
        if (!armed_) core::emit(core::Severity::Warning, "player", "native crash capture is off: its signal handlers did not install");
    }
    ~ServerCrash() {
        if (armed_) platform::remove_crash_capture();
    }
    ServerCrash(const ServerCrash&) = delete;
    ServerCrash& operator=(const ServerCrash&) = delete;
    [[nodiscard]] const std::string& previous() const noexcept { return previous_; }
    [[nodiscard]] const std::string& previous_build() const noexcept { return previous_build_; }

private:
    platform::FileLock lock_;
    std::string previous_, previous_build_;
    bool armed_ = false;
};

// A development build ends at the first shader its build did not precompile, naming the request; a shipped one logs it and draws on.
template <bool interactive> void development_miss(const std::string& line, void*) {
    scripting::clr_forget_runtime_files();
    platform::exit_now(fatal_exit("a shader is missing from the game's build", "the build's shader pack has no entry for the request " + line + "; build the game again with jage build, whose shader census asks for what the game draws (manual 28, \"Precompiled shaders\")", 3, interactive));
}

template <typename T> bool number(std::string_view text, T& out) {
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return ec == std::errc() && p == text.data() + text.size();
}

// the report of jage platform through the diagnostics: the player log and the platform's sink (logcat)
void on_other_thread(void (*fn)(void*), void* context) {
    platform::ThreadHandle t;
    if (platform::start_thread_with_stack(platform::ThreadKind::Work, 256 * 1024, fn, context, t)) platform::join_thread(t);
}

// 0, 1 when a check or a cost bound missed, 2 when bounds were given to a development app
int emit_java_report(const Options& options) {
    // the rows in this binary's own table: a row its link dropped would answer the absent stub
    core::emit(core::Severity::Info, "platform", "java: abi java_stats values " + std::to_string(scripting::api().java_stats(nullptr, 0)));
    platform::java::ReportOptions report;
    report.bounds = options.java_bounds;
    report.cost_parts = options.java_cost_parts;
    report.development = platform::development_app();
    const platform::java::Report result = platform::java::device_report(&on_other_thread, report);
    for (const std::string& line : result.lines)
        core::emit(result.failed && (line.find("FAILED") != std::string::npos || result.refused) ? core::Severity::Error : core::Severity::Info, "platform", line);
    return result.refused ? 2 : result.failed ? 1 : 0;
}

// 0, 1 when a check failed: the system voices speak, pause, stop and fail as manual 04 says
int emit_tts_report() {
    // the platform's events between waits: on Android the activity's main thread, which runs the speech listener, waits for them
    const platform::speech::Report result = platform::speech::device_report([](void*) {
        std::vector<platform::Event> events;
        (void)platform::poll_events(events);
    });
    for (const std::string& line : result.lines)
        core::emit(line.find("FAILED") != std::string::npos ? core::Severity::Error : core::Severity::Info, "platform", line);
    core::emit(result.failed ? core::Severity::Error : core::Severity::Info, "platform", result.failed ? "tts report FAILED" : "tts report end");
    return result.failed ? 1 : 0;
}

void emit_platform_report() {
    for (const std::string& line : platform::platform_report()) core::emit(core::Severity::Info, "platform", line);
    core::emit(core::Severity::Info, "platform", "platform report end");
}

bool manifest_is_server(const core::json::Value* manifest) {
    if (manifest == nullptr || manifest->type() != core::json::Type::Object) return false;
    auto is_server_profile = [](const core::json::Value* obj) {
        if (obj == nullptr || obj->type() != core::json::Type::Object) return false;
        const core::json::Value* p = obj->find("profile");
        return p != nullptr && p->type() == core::json::Type::String && p->as_string() == "server";
    };
    const core::json::Value* player = manifest->find("player");
    const core::json::Value* role = player != nullptr && player->type() == core::json::Type::Object ? player->find("role") : nullptr;
    if (role != nullptr && role->type() == core::json::Type::String && role->as_string() == "server") return true;
    return is_server_profile(player) || is_server_profile(manifest->find("identity"));
}

// the modules this player holds, one line each as `jage version` prints them
void print_modules() {
    for (const core::ModuleIdentity& m : core::modules()) std::printf("module %s %s+%s\n", std::string(m.name).c_str(), std::string(m.version).c_str(), std::string(m.commit).c_str());
}

}  // namespace

bool detail::console_shows(core::Severity severity, std::string_view subsystem, bool game_line, std::optional<core::Severity> level) noexcept {
    if (severity == core::Severity::Fatal || always_shown(severity, subsystem)) return true;
    return severity >= level.value_or(game_line ? core::Severity::Info : core::Severity::Warning);
}

std::string detail::identity_line(std::string_view engine_commit, const core::json::Value* manifest) {
    std::string line = "jage " + std::string(engine_commit) + " game ";
    const core::json::Value* id = manifest != nullptr ? manifest->find("identity") : nullptr;
    if (id == nullptr) return line + "none";
    const auto field = [&](const char* key, std::size_t digits) {
        const core::json::Value* v = id->find(key);
        const std::string text = v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string("unknown");
        return text.substr(0, digits);
    };
    return line + field("project", std::string::npos) + " build " + field("build", 12) + " content " + field("content", 12) + " engine " + field("engine", std::string::npos);
}

bool detail::reads_fault_switches(const Options& options) noexcept { return options.manifest.empty() || options.development; }

bool detail::watched(const Options& options) noexcept {
    return options.window && !options.headless && options.frames == 0 && options.fixed_hz == 0 && options.input.empty() && options.screenshot.empty();
}

bool detail::fits_work_area(const Options& options) noexcept {
    return watched(options) && options.width == 0 && options.height == 0 && options.high_dpi && options.host_window == nullptr && !options.cover_displays;
}

platform::WindowDesc detail::game_window(const Options& options) noexcept {
    platform::WindowDesc desc;
    desc.visible = false;  // shown with the first frame
    desc.high_dpi = options.high_dpi;
    desc.system_menu_keys = false;
    desc.click_through = true;
    desc.host = options.host_window;
    desc.cover_displays = options.cover_displays;
    return desc;
}

bool detail::interactive_options(const Options& options, const core::json::Value* manifest) { return watched(options) && windowed_options(options, manifest); }

bool detail::windowed_options(const Options& options, const core::json::Value* manifest) {
    if (!options.window || options.headless || options.server || options.profile == "server") return false;
    if (manifest_is_server(manifest)) return false;
    if (manifest == nullptr && !options.manifest.empty()) {
        if (options.manifest_read != nullptr && options.manifest_read->there) return !(options.manifest_read->parsed && manifest_is_server(&options.manifest_read->head));
        build::ManifestText text;
        build::read_manifest_text(options.manifest, text);
        if (text.parsed && manifest_is_server(&text.head)) return false;
    }
    return true;
}

bool detail::interactive_argv(std::span<const std::string_view> args, const Options* options, const core::json::Value* manifest) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--") break;
        if (a == "--offscreen" || a == "--headless" || a == "--server" || a == "--batch-mode") return false;
        if (a == "--frames" || a == "--fixed-hz" || a == "--input" || a == "--screenshot") return false;
        if (a == "--profile" && i + 1 < args.size() && args[i + 1] == "server") return false;
    }
    if (options != nullptr) return interactive_options(*options, manifest);
    return !manifest_is_server(manifest);
}

std::string bundle_log_base() {
#if defined(__APPLE__)
    // where Console looks; a run given its own data root logs below it
    const std::string exe = platform::normalize(platform::executable_directory());
    if (build::player_layout_directory(exe) != exe && platform::user_data_root_override().empty() && platform::game_data_root_override().empty()) {
        const std::string name = platform::application_name();
        const std::string library(platform::parent_path(platform::parent_path(platform::user_data_directory(name))));
        return platform::join(platform::join(library, "Logs"), name);
    }
#endif
    return {};
}

std::string log_path() {
    if (std::string over = active_log_override(); !over.empty()) return over;
    return platform::join(log_folder(), "player.log");
}

std::string previous_log_path() { return previous_log_for(log_path()); }

bool keep_previous_log(std::string_view path, std::string_view previous) {
    if (!platform::exists(path)) return false;
    (void)platform::remove_file(previous);
    if (platform::rename(path, previous)) return true;
    core::emit(core::Severity::Warning, "player", "the previous log " + std::string(path) + " could not be kept as " + std::string(previous) + ": it is rewritten");
    (void)platform::remove_file(path);
    return false;
}

bool fatal_box_allowed(bool interactive) {
    // never a box that waits for a click where nobody sits: batch mode, CI, headless and offscreen runs, no display, a run a signal ended
    if (!interactive || platform::batch_mode()) return false;
    if (platform::dialog_answers_pending() > 0) return true;
    std::string ci;
    int code = 0;
    return !(platform::get_env("CI", ci) && !ci.empty() && ci != "0") && platform::init() && platform::has_display() && !persist::exit_requested(code);
}

namespace {
int fatal_say(const std::string& text, int code, bool interactive) {
    core::emit(core::Severity::Error, "FatalExit", text);
    if (fatal_box_allowed(interactive)) {
        (void)platform::fatal_message_box(platform::application_name(), text);
        halt_on_mobile();
    }
    return code;
}
int fatal_end(std::string_view english, std::string_view german, std::string_view what, std::string_view detail, int code, bool interactive, std::string_view log_file) {
    const std::string name = platform::application_name();
    const std::string log = log_file.empty() ? log_path() : std::string(log_file);
    const std::string text = name + " " + std::string(english) + ": " + std::string(what) + ".\n\n" + std::string(detail) + "\n\nError code " + std::to_string(code) + ". The log is at " + log +
                             ".\n\n" + name + " " + std::string(german) + ". Fehlercode " + std::to_string(code) + ", das Protokoll liegt unter " + log + ".";
    return fatal_say(text, code, interactive);
}
}  // namespace

int fatal_exit(std::string_view what, std::string_view detail, int code, bool interactive, std::string_view log) {
    return fatal_end("could not start", "konnte nicht starten", what, detail, code, interactive, log);
}

int fatal_no_device(const rhi::DeviceRefusal& refusal, std::string_view detail, int code, bool interactive, std::string_view log) {
    const std::string number = std::to_string(code);
    return fatal_say(refusal.english + "\n\n" + refusal.german + "\n\nError code " + number + " / Fehlercode " + number + ". Log / Protokoll: " + (log.empty() ? log_path() : std::string(log)) + "\n\n" + std::string(detail), code, interactive);
}

int fatal_stop(std::string_view what, std::string_view detail, int code, bool interactive, std::string_view log) {
    return fatal_end("stopped", "wurde beendet", what, detail, code, interactive, log);
}

namespace {

core::json::Value verification_json(const build::VerifyCounters& c, const build::InflateAheadCounters& k, const build::ReadAheadCounters& r) {
    using core::json::Value;
    const auto n = [](std::uint64_t v) { return Value(v); };
    const Value inflate(core::json::Object{{"queued", n(k.queued)}, {"inflated", n(k.inflated)}, {"failed", n(k.failed)}, {"inflated_bytes", n(k.inflated_bytes)}, {"inflate_ns", n(k.inflate_ns)},
                                           {"taken", n(k.taken)}, {"waited", n(k.waited)}, {"wait_ns", n(k.wait_ns)}, {"dropped", n(k.dropped)}, {"on_read", n(k.on_read)}, {"on_read_ns", n(k.on_read_ns)}});
    const Value ahead(core::json::Object{{"ranges", n(r.ranges)}, {"listed_bytes", n(r.listed_bytes)}, {"skipped", n(r.skipped)}, {"read_bytes", n(r.read_bytes)}, {"read_ns", n(r.read_ns)}, {"done", Value(r.done)}});
    return Value(core::json::Object{{"inflate_ahead", inflate}, {"read_ahead", ahead}, {"manifest_bytes", n(c.manifest_bytes)}, {"code_bytes", n(c.code_bytes)}, {"table_bytes", n(c.table_bytes)},
                                    {"pack_bytes", n(c.pack_bytes)}, {"packages", n(c.packages)}, {"package_hash_bytes", n(c.package_hash_bytes)}, {"file_bytes", n(c.file_bytes)}, {"files", n(c.files)},
                                    {"background_bytes", n(c.background_bytes)}, {"background_chunks", n(c.background_chunks)}, {"background_files", n(c.background_files)},
                                    {"background_done", Value(c.background_done)}, {"packs", n(c.packs)}, {"packs_open", n(c.packs_open)}, {"pack_file_bytes", n(c.pack_file_bytes)},
                                    {"pack_region_bytes", n(c.pack_region_bytes)}, {"chunks", n(c.chunks)}});
}

}  // namespace

namespace detail {

std::string product_name(std::string_view project, bool* crash_records, std::string* android_data_folder) {
    scene::Project p;
    std::string error;
    if (!p.open(project, error)) return {};
    const core::json::Value* pl = p.settings().find("player");
    if (const core::json::Value* on = pl != nullptr ? pl->find("crash_records") : nullptr; crash_records != nullptr && on != nullptr && on->type() == core::json::Type::Bool) *crash_records = on->as_bool();
    if (const core::json::Value* folder = pl != nullptr ? pl->find("android_data_folder") : nullptr; android_data_folder != nullptr && folder != nullptr && folder->type() == core::json::Type::String) *android_data_folder = folder->as_string();
    return game_name(p);
}

std::string audio_device(const Options& o, bool ci) {
    if (!o.audio_device.empty()) return o.audio_device;
    if (o.fixed_hz != 0 && (o.record_audio || !o.audio_capture.empty())) return "offline";
    if (o.headless) return "offline";  // mixed inside the frame, no device of the system
    return ci || !o.window ? "null" : std::string();
}

bool exact_run(const Options& o) noexcept {
    return o.shader_census || o.fixed_hz != 0 || !o.input.empty() || o.hardware_test || o.headless || o.server || !o.bench_record.empty() || !o.frame_times.empty() || !o.pass_times.empty() || !o.zones.empty();
}

std::string graphics_file(const Options& o, bool bench) {
    if (bench || !o.screenshot.empty() || !o.test_scene_image.empty() || !o.record.empty() || o.shader_census || !o.bench_record.empty()) return {};
    return platform::join(platform::persistent_data_path(), "graphics.json");
}

static std::uint64_t (*g_first_start_clock)(std::uint64_t) = nullptr;
void set_first_start_clock(std::uint64_t (*read)(std::uint64_t chips)) noexcept { g_first_start_clock = read; }
std::uint64_t first_start_gpu_ns(std::uint64_t chips) noexcept { return g_first_start_clock != nullptr ? g_first_start_clock(chips) : chips; }

bool validate_load_options(const Options& o, std::string& error, const ExtraOutputPaths* extra) {
    if (o.headless && (!o.shader_requests.empty() || !o.pipeline_list.empty())) {
        error = "--shader-requests and --pipeline-list are refused with --headless, a run without a graphics device: use --offscreen";
        return false;
    }
    if (!o.device_table.empty() && (!o.shader_census || !o.census_list_only)) {
        error = "--device-table draws nothing, so it needs --shader-census and --list-only";
        return false;
    }
    if (o.census_forms_only && (!o.shader_census || o.pipeline_list.empty())) {
        error = "--forms-only names the forms of a census in <pipeline list>.forms, so it needs --shader-census and --pipeline-list";
        return false;
    }
    if (o.census_ceiling != 0 && !o.shader_census) {
        error = "--pipeline-ceiling bounds a census, so it needs --shader-census";
        return false;
    }
    if (!o.async_loads) return true;
    const char* conflict = nullptr;
    if (o.shader_census) conflict = o.shader_requests.empty() ? "--shader-census" : "--shader-requests";
    else if (extra && !extra->compare_given.empty()) conflict = "--compare";
    else if (extra && !extra->write_reference_given.empty()) conflict = "--write-reference";
    else if (o.server) conflict = "--server";
    if (conflict == nullptr) return true;
    error = std::string("--async-loads cannot be combined with ") + conflict + " because loads can finish on different frames";
    return false;
}

bool validate_bench_options(const Options& o, std::string& error) {
    if (o.opaque_overdraw && (!o.json || o.pass_times.empty() || o.headless)) {
        error = "--opaque-overdraw requires --pass-times and --json with a graphics device";
        return false;
    }
    if (o.hardware_test_consent && !o.hardware_test) {
        error = "--hardware-test-consent requires --hardware-test";
        return false;
    }
    if (o.hardware_test && (o.server || o.headless || o.frames != 0 || !o.tier.empty() || !o.change_tiers.empty() || graphics_file(o).empty())) {
        error = "--hardware-test requires a graphics device, all tiers, player settings and an unlimited frame count";
        return false;
    }
    if (!o.bench_case.empty() && !core::bench_name_valid(o.bench_case)) {
        error = "--bench-case " + o.bench_case + " is not [a-z0-9-]+";
        return false;
    }
    if (o.bench_record.empty()) return true;
    if (o.frames == 0) {
        error = "--bench-record requires --frames N (warm-up plus measured steps)";
        return false;
    }
    if (o.frames > core::kBenchMaxSteps) {
        error = "--bench-record: --frames is at most " + std::to_string(core::kBenchMaxSteps);
        return false;
    }
    if (o.frames <= o.bench_warmup) {
        error = "--bench-record: --frames (" + std::to_string(o.frames) + ") must exceed --bench-warmup (" + std::to_string(o.bench_warmup) + ")";
        return false;
    }
    if (o.fixed_hz == 0) {
        error = "--bench-record requires --fixed-hz N";
        return false;
    }
    return true;
}

namespace {
std::string lower_ascii_ext(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool is_any_absolute(std::string_view p) noexcept {
    return platform::is_absolute(p) || platform::is_absolute(p, platform::PathForm::Windows);
}

std::string given_path(const Options& o, std::string_view option, const std::string& fallback) {
    if (const auto it = o.given_output_paths.find(std::string(option)); it != o.given_output_paths.end() && !it->second.empty()) return it->second;
    return fallback;
}

bool check_path_syntax(std::string_view option, std::string_view given, bool allow_dir, std::string_view required_ext, std::string& error) {
    if (given.empty()) {
        error = std::string(option) + ": path is empty";
        return false;
    }
    const std::string prefix = std::string(option) + " " + std::string(given);
    for (const char c : given) {
        if (static_cast<unsigned char>(c) < 0x20) {
            error = prefix + ": path contains a control character";
            return false;
        }
    }
    if (!allow_dir && (given.back() == '/' || given.back() == '\\')) {
        error = prefix + ": path names a folder, not a file";
        return false;
    }
    if (!required_ext.empty()) {
        const std::string ext = lower_ascii_ext(platform::extension(given));
        if (ext.empty()) {
            error = prefix + ": file path needs the " + std::string(required_ext) + " file ending";
            return false;
        }
        if (ext != required_ext) {
            error = prefix + ": unsupported file ending " + ext + " (expected " + std::string(required_ext) + ")";
            return false;
        }
    }
    return true;
}

bool check_writable_output_file(std::string_view option, std::string_view given, const std::string& resolved, std::string& error) {
    const std::string prefix = std::string(option) + " " + std::string(given);
    if (platform::is_directory(resolved)) {
        error = prefix + ": path is a folder, not a file";
        return false;
    }
    if (const std::string_view parent = platform::parent_path(resolved); !parent.empty()) {
        if (platform::exists(parent)) {
            if (!platform::is_directory(parent)) {
                error = prefix + ": folder " + std::string(parent) + " cannot be created because a file exists at that path";
                return false;
            }
        } else if (!platform::create_directories(parent)) {
            error = prefix + ": folder " + std::string(parent) + " cannot be created";
            return false;
        }
    }
    if (platform::exists(resolved)) {
        if (!platform::writable(resolved)) {
            error = prefix + ": file is not writable";
            return false;
        }
        return true;
    }
    bool existed = false;
    if (!platform::create_exclusive(resolved, {}, &existed, false)) {
        if (!existed || !platform::writable(resolved)) {
            error = prefix + ": file cannot be written";
            return false;
        }
        return true;
    }
    (void)platform::remove_file(resolved);
    return true;
}

bool check_writable_output_dir(std::string_view option, std::string_view given, const std::string& resolved, std::string& error) {
    const std::string prefix = std::string(option) + " " + std::string(given);
    if (platform::exists(resolved)) {
        if (!platform::is_directory(resolved)) {
            error = prefix + ": path is a file, not a folder";
            return false;
        }
    } else if (!platform::create_directories(resolved)) {
        error = prefix + ": folder cannot be created";
        return false;
    }
    const std::string probe = platform::temp_sibling(platform::join(resolved, "probe"));
    bool existed = false;
    if (!platform::create_exclusive(probe, {}, &existed, false)) {
        if (!existed || !platform::writable(resolved)) {
            error = prefix + ": folder is not writable";
            return false;
        }
        return true;
    }
    (void)platform::remove_file(probe);
    return true;
}

bool check_readable_reference(std::string_view option, std::string_view given, const std::string& resolved, std::string& error) {
    const std::string prefix = std::string(option) + " " + std::string(given);
    if (platform::is_directory(resolved)) {
        error = prefix + ": path is a folder, not a PNG file";
        return false;
    }
    auto readable = [](const std::string& p) {
        platform::FileInfo info;
        if (!platform::stat(p, info) || info.directory) return false;
        std::vector<std::uint8_t> bytes;
        return platform::read_file_bounded(p, info.size, bytes);
    };
    if (platform::exists(resolved)) {
        if (!readable(resolved)) {
            error = prefix + ": reference file cannot be read";
            return false;
        }
        return true;
    }
    const std::string_view ext = platform::extension(resolved);
    const std::string stem = resolved.substr(0, resolved.size() - ext.size());
    for (const std::string_view backend : {"metal", "vulkan", "d3d12", "gles", "webgpu"}) {
        const std::string sibling = stem + "." + std::string(backend) + std::string(ext);
        if (platform::exists(sibling)) {
            if (!readable(sibling)) {
                error = prefix + ": reference file " + sibling + " cannot be read";
                return false;
            }
            return true;
        }
    }
    error = prefix + ": reference file does not exist";
    return false;
}
}  // namespace

bool validate_output_options(const Options& o, std::string& error, bool data_path_ready, const ExtraOutputPaths* extra) {
    error.clear();
    struct FileItem {
        std::string_view option;
        std::string given;
        std::string resolved;
        std::string_view ext;
    };
    std::vector<FileItem> files;
    auto add_file = [&](std::string_view opt, const std::string& path, std::string_view ext) {
        if (path.empty()) return;
        files.push_back({opt, given_path(o, opt, path), platform::absolute_path(path), ext});
    };

    // Pass 1: syntax, ending and encoder checks without creating folders or probing disk.
    if (!o.record.empty()) {
        std::string ignored;
        if (capture::validate_record_path(given_path(o, "--record", o.record), "--record", false, ignored, error) != capture::Status::Ok) return false;
    }
    add_file("--screenshot", o.screenshot, ".png");
    if (extra != nullptr && !extra->write_reference_resolved.empty())
        files.push_back({"--write-reference", extra->write_reference_given.empty() ? extra->write_reference_resolved : extra->write_reference_given, extra->write_reference_resolved, ".png"});
    if (extra != nullptr && !extra->compare_resolved.empty()) {
        const std::string g = extra->compare_given.empty() ? extra->compare_resolved : extra->compare_given;
        if (!check_path_syntax("--compare", g, false, ".png", error)) return false;
    }
    add_file("--audio-capture", o.audio_capture, ".wav");
    add_file("--frame-times", o.frame_times, "");
    add_file("--present-times", o.present_times, "");
    if (!o.pass_times.empty() && o.pass_times != "-") add_file("--pass-times", o.pass_times, "");
    add_file("--zones", o.zones, "");
    add_file("--shader-requests", o.shader_requests, "");
    add_file("--pipeline-list", o.pipeline_list, "");
    add_file("--record-loads", o.record_loads, "");
    add_file("--glyph-list", o.glyph_list, "");
    add_file("--test-scene-image", o.test_scene_image, "");
    add_file("--startup-report", o.startup_report, "");
    add_file("--memory", o.memory_report, "");
    add_file("--bench-record", o.bench_record, "");
    if (!o.ar_capture.empty()) {
        if (!check_path_syntax("--ar-capture", given_path(o, "--ar-capture", o.ar_capture), false, "", error)) return false;
    }
    if (!o.run_protocol.empty()) {
        if (!check_path_syntax("--run-protocol", given_path(o, "--run-protocol", o.run_protocol), false, "", error)) return false;
    }
    if (!o.log_file.empty()) {
        if (!check_path_syntax("--log", given_path(o, "--log", o.log_file), false, "", error)) return false;
    }
    if (!o.annotate_dir.empty()) {
        if (!check_path_syntax("--annotate-dir", given_path(o, "--annotate-dir", o.annotate_dir), true, "", error)) return false;
    }
    for (const FileItem& f : files) {
        if (!check_path_syntax(f.option, f.given, false, f.ext, error)) return false;
    }

    // Pass 2: folder creation, writability and reference readability checks.
    if (!o.record.empty()) {
        const std::string g = given_path(o, "--record", o.record);
        if (data_path_ready || is_any_absolute(g)) {
            std::string ignored;
            if (capture::validate_record_path(g, "--record", true, ignored, error) != capture::Status::Ok) return false;
        }
    }
    if (extra != nullptr && !extra->compare_resolved.empty() && extra->compare_resolved != extra->write_reference_resolved) {
        const std::string g = extra->compare_given.empty() ? extra->compare_resolved : extra->compare_given;
        if (!check_readable_reference("--compare", g, extra->compare_resolved, error)) return false;
    }
    for (const FileItem& f : files) {
        if (!check_writable_output_file(f.option, f.given, f.resolved, error)) return false;
    }
    if (!o.ar_capture.empty()) {
        const std::string g = given_path(o, "--ar-capture", o.ar_capture);
#if defined(__ANDROID__) || (defined(JAGE_OS_IOS) && JAGE_OS_IOS)
        if (data_path_ready || is_any_absolute(o.ar_capture)) {
            const std::string r = is_any_absolute(o.ar_capture) ? o.ar_capture : platform::join(platform::shared_data_path(), o.ar_capture);
            if (!check_writable_output_file("--ar-capture", g, r, error)) return false;
        }
#else
        if (!check_writable_output_file("--ar-capture", g, platform::absolute_path(o.ar_capture), error)) return false;
#endif
    }
    if (!o.run_protocol.empty()) {
        const std::string g = given_path(o, "--run-protocol", o.run_protocol);
#if defined(__ANDROID__)
        const bool can_check = data_path_ready || o.run_protocol.starts_with("/");
        const std::string r = o.run_protocol.starts_with("/") ? o.run_protocol : platform::join(platform::persistent_data_path(), o.run_protocol);
#else
        const bool can_check = true;
        const std::string r = platform::absolute_path(o.run_protocol);
#endif
        if (can_check) {
            const std::string prefix = "--run-protocol " + g;
            if (platform::is_directory(r)) {
                error = prefix + ": path is a folder, not a file";
                return false;
            }
            if (const std::string_view parent = platform::parent_path(r); !parent.empty() && !platform::is_directory(parent)) {
                error = prefix + ": parent folder " + std::string(parent) + " does not exist";
                return false;
            }
            if (platform::exists(r)) {
                error = prefix + ": file already exists; use a new file path";
                return false;
            }
            bool existed = false;
            if (!platform::create_exclusive(r, {}, &existed, false)) {
                error = existed ? prefix + ": file already exists; use a new file path" : prefix + ": file cannot be written";
                return false;
            }
            (void)platform::remove_file(r);
        }
    }
    if (!o.log_file.empty()) {
        if (!log_override_usable(o.log_file, error)) return false;
        const std::string g = given_path(o, "--log", o.log_file);
        const std::string r = platform::absolute_path(o.log_file);
        if (!platform::exists(r) && !check_writable_output_file("--log", g, r, error)) return false;
    }
    if (!o.annotate_dir.empty()) {
        const std::string g = given_path(o, "--annotate-dir", o.annotate_dir);
        if (!check_writable_output_dir("--annotate-dir", g, platform::absolute_path(o.annotate_dir), error)) return false;
    }
    return true;
}

bool parse_drawable_scale(std::string_view text, float& out) {
    if (text.empty() || text.find_first_of(" \t\n\r\f\v") != std::string_view::npos) return false;
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr) || !v.is_number() || !platform::valid_drawable_scale(v.as_double())) return false;
    out = static_cast<float>(v.as_double());
    return true;
}

bool parse_safe_insets(std::string_view text, platform::SafeArea& out) {
    float v[4] = {0, 0, 0, 0};
    std::size_t at = 0;
    for (int i = 0; i < 4; ++i) {
        const std::size_t comma = i < 3 ? text.find(',', at) : text.size();
        if (comma == std::string_view::npos) return false;
        double number = 0;
        if (!core::json::read_number(text.substr(at, comma - at), number) || !(number >= 0 && number <= 100000)) return false;
        v[i] = static_cast<float>(number);
        at = comma + 1;
    }
    out = platform::SafeArea{v[3], v[0], v[1], v[2]};
    return true;
}

std::string project_late_input(const core::json::Value* player, bool& out) {
    if (const auto* setting = player ? player->find("late_input") : nullptr) {
        if (setting->type() != core::json::Type::Bool) return "player.late_input takes true or false";
        out = setting->as_bool();
    }
    return {};
}

std::string project_drawable_scale(const core::json::Value* player, float& out) {
    out = 1;
    const core::json::Value* v = player != nullptr ? player->find("drawable_scale") : nullptr;
    if (v == nullptr || v->is_null()) return {};
    if (!v->is_number()) return "player.drawable_scale is not a number: it takes a share of the display's pixels per point from 0.25 to 1, and the run draws at the display's own";
    if (!platform::valid_drawable_scale(v->as_double())) {
        char text[32];
        const auto written = std::to_chars(text, text + sizeof text, v->as_double());
        return "player.drawable_scale is " + std::string(text, written.ptr) + ", outside 0.25 to 1: the run draws at the display's own pixels per point";
    }
    out = static_cast<float>(v->as_double());
    return {};
}

float run_drawable_scale(const Options& options, float project) noexcept { return options.drawable_scale > 0 ? options.drawable_scale : project; }

namespace {
// exactly `digits` lower- or upper-case hex digits
bool hex_value(std::string_view text, std::size_t digits, std::uint64_t& out) {
    if (text.size() != digits) return false;
    out = 0;
    for (const char c : text) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        out = out << 4 | static_cast<std::uint64_t>(d);
    }
    return true;
}
}  // namespace

bool parse_option(std::span<const std::string_view> args, std::size_t& i, Options& out, bool& consumed, std::string& error) {
    consumed = true;
    const std::string_view a = args[i];
    const bool has_value = i + 1 < args.size();
    auto value = [&]() -> std::string_view { return args[++i]; };
    auto path = [&]() { return platform::absolute_path(args[++i]); };
    if (a == "+connect_lobby") {
        std::uint64_t id = 0;
        if (!has_value || !number(args[i + 1], id) || !id) { error = "+connect_lobby takes a positive lobby id"; return false; }
        ++i;
        return true;
    }
    if (a == "--accept-code" || a == "--accept-build") {
        const bool build = a == "--accept-build";
        std::uint64_t v = 0;
        if (!has_value || !hex_value(args[i + 1], build ? 12 : 16, v)) { error = std::string(a) + (build ? " takes an engine build of 12 hex digits" : " takes a game code of 16 hex digits"); return false; }
        ++i;
        out.accept.emplace_back(build, v);
        return true;
    }
    if (a.starts_with("-simulate-fatal=")) { out.simulate_fatal = a.substr(16); return true; }
    if (a.starts_with("-simulate-fatal-after=")) {
        double seconds = 0;
        out.simulate_fatal_after = core::json::read_number(a.substr(22), seconds) && seconds >= 0 ? seconds : -1;
        return true;
    }
    if (a == "--offscreen") { out.window = false; return true; }
    if (a == "--cover-displays") { out.cover_displays = true; return true; }
    if (a == "--host-window") {
        if (!has_value || !platform::parse_host_handle(args[i + 1], out.host_window)) { error = "--host-window takes the host view's handle, decimal or 0x hexadecimal"; return false; }
        if (!platform::hosted_windows_supported()) { error = "--host-window: a window on a host view is made on macOS and Windows only"; return false; }
        ++i;
        return true;
    }
    if (a == "--headless") { out.headless = true; out.window = false; return true; }
    if (a == "--serial") { out.pipelined = false; return true; }
    if (a == "--max-speed") { out.max_speed = true; return true; }
    if (a == "--low-dpi") { out.high_dpi = false; return true; }
    if (a == "--fullscreen") { out.fullscreen = true; return true; }
    if (a == "--windowed") { out.fullscreen = false; return true; }
    if (a == "--vsync") {
        if (!has_value) { error = "--vsync takes off, on, or a count from 0 to 4"; return false; }
        const std::string_view v = args[++i];
        std::uint32_t count = 0;
        if (v == "off") { out.vsync = 0; return true; }
        if (v == "on") { out.vsync = 1; return true; }
        if (!number(v, count) || count > 4) { error = "--vsync takes off, on, or a count from 0 to 4"; return false; }
        out.vsync = static_cast<int>(count);
        return true;
    }
    if (a == "--async-loads") { out.async_loads = true; return true; }
    if (a == "--shader-census") { out.shader_census = true; return true; }
    if (a == "--list-only") { out.census_list_only = true; return true; }
    if (a == "--forms-only") { out.census_forms_only = true; return true; }
    if (a == "--pipeline-ceiling") {
        if (!has_value || !number(args[++i], out.census_ceiling) || out.census_ceiling == 0) { error = "--pipeline-ceiling takes a count of 1 or more"; return false; }
        return true;
    }
    if (a == "--json") { out.json = true; return true; }
    if (a == "--long-frames") { out.long_frames = true; return true; }
    if (a == "--frame-summary") { out.frame_summary = true; return true; }
    if (a == "--opaque-overdraw") { out.opaque_overdraw = true; return true; }
    if (a == "--gpu-frame-times") { out.gpu_frame_times = true; return true; }
    if (a == "--hardware-test") { out.hardware_test = true; return true; }
    if (a == "--auto-tier") { out.auto_tier = true; return true; }
    if (a == "--hardware-test-consent") { out.hardware_test_consent = true; return true; }
    if (a == "--net-correction-log") { out.net_correction_log = true; return true; }
    if (a == "--splash") { out.splash = SplashMode::On; return true; }
    if (a == "--no-splash") { out.splash = SplashMode::Off; return true; }
    if (a == "--full-splash") { out.full_splash = true; return true; }
    if (a == "--prewarm" || a == "--no-prewarm") { out.prewarm = out.prewarm_on_software = a == "--prewarm"; return true; }  // the last one counts
    if (a == "--late-input") {
        if (i + 1 >= args.size() || (args[i + 1] != "on" && args[i + 1] != "off")) { error = "--late-input takes on or off"; return false; }
        out.late_input = args[++i] == "on";
        return true;
    }
    if (a == "--frame-rate-policy") {
        if (i + 1 >= args.size()) { error = "--frame-rate-policy takes display, adaptive or half"; return false; }
        FrameRatePolicy p;
        if (!parse_frame_rate_policy(args[i + 1], p)) { error = "--frame-rate-policy takes display, adaptive or half, not " + std::string(args[i + 1]); return false; }
        out.frame_rate_policy = std::string(args[++i]);
        return true;
    }
    if (a == "--native-input") { out.native_input = true; return true; }
    if (((a == "--test-scene" || a == "--test-scene-image") && !renderer::preview_stages.find("reference")) ||
        (a == "--world-stage" && !renderer::preview_views.find("world"))) {
        error = "unknown option " + std::string(a);
        return false;
    }
    if (a == "--test-scene") { out.test_scene = true; return true; }
    if (a == "--validation") { out.validation = true; return true; }
    if (a == "--record-audio") { out.record_audio = true; return true; }
    if (a == "--record-hud") { out.record_hud = true; return true; }
    if (a == "--development") { out.development = true; out.development_flag_set = true; return true; }
    if (a == "--watch") { out.watch = true; return true; }
    if (a == "--annotate-hotkey" && !has_value) { error = "--annotate-hotkey takes none or a shortcut such as F9"; return false; }
    if (a == "--annotate-dir" && (!has_value || args[i + 1].empty())) { error = "--annotate-dir takes a directory path"; return false; }
    if (a == "--set" && !has_value) { error = "--set requires key=value"; return false; }
    if (a == "--log" && (!has_value || args[i + 1].empty())) { error = "--log takes a file path"; return false; }
    if ((a == "--record" || a == "--screenshot" || a == "--audio-capture" || a == "--frame-times" || a == "--present-times" || a == "--pass-times" ||
         a == "--zones" || a == "--run-protocol" || a == "--test-scene-image" || a == "--ar-capture" || a == "--startup-report" || a == "--memory" ||
         a == "--bench-record") && (!has_value || args[i + 1].empty())) {
        error = std::string(a) + " takes a file path";
        return false;
    }
    if (a == "--spawn-hold" && !has_value) { error = spawn_hold_error("--spawn-hold", "a value"); return false; }
    if (a == "--ar-max-exposure-ms" && !has_value) { error = "--ar-max-exposure-ms takes milliseconds from 0 to 1000"; return false; }
    if (a == "--capability-off" && !has_value) { error = "--capability-off takes astc or etc2"; return false; }
    if (a == "--role") {
        platform::ProcessRole role = platform::ProcessRole::Client;
        if (!has_value || !platform::parse_process_role(args[i + 1], role) || role == platform::ProcessRole::Server) {
            error = "--role takes client or host: a dedicated server (jage serve, --server, a server build) writes the server folder";
            return false;
        }
        out.role = std::string(args[++i]);
        return true;
    }
    if (!has_value) { consumed = false; return true; }
    if (a == "--scene") out.scene = std::string(value());
    else if (a == "--project") out.project = path();
    else if (a == "--assembly") out.assemblies.push_back(path());
    else if (a == "--module") out.modules.push_back(path());
    else if (a == "--profile") out.profile = std::string(value());
    else if (a == "--platform-family") out.family = std::string(value());
    else if (a == "--loading-screen" || a == "--cover") {
        const std::string_view frames = value();
        const auto split = frames.find(':');
        auto& range = a == "--cover" ? out.cover : out.loading_screen;
        if (range.second != 0 || split == std::string_view::npos || !number(frames.substr(0, split), range.first) ||
            !number(frames.substr(split + 1), range.second) || range.first >= range.second) {
            error = std::string(a) + " takes one first:last range of game frames with first < last";
            return false;
        }
    }
    else if (a == "--cut-camera") {
        const std::string_view frames = value();
        for (std::size_t from = 0; from <= frames.size();) {
            const std::size_t end = std::min(frames.find(',', from), frames.size());
            const std::string_view item = frames.substr(from, end - from);
            std::uint64_t frame = 0;
            bool digits = !item.empty() && item.size() <= 10;
            for (const char c : item) {
                digits = digits && c >= '0' && c <= '9';
                frame = frame * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (!digits) { error = "--cut-camera takes frame[,frame]: the game frames the frame camera cuts at"; return false; }
            out.cut_frames.push_back(frame);
            from = end + 1;
        }
        std::sort(out.cut_frames.begin(), out.cut_frames.end());
    }
    else if (a == "--change-tier" || a == "--change-key") {
        // tier@frame or key=value@frame, comma separated
        const bool keys = a == "--change-key";
        const std::string_view tiers = value();
        std::size_t from = 0;
        while (from <= tiers.size()) {
            const std::size_t c = tiers.find(',', from);
            const std::string_view item = tiers.substr(from, c == std::string_view::npos ? std::string_view::npos : c - from);
            const std::size_t at = item.find('@');
            std::uint64_t frame = 0;
            bool digits = at != std::string_view::npos && at > 0 && at + 1 < item.size() && item.size() - at <= 10;
            for (std::size_t k = at + 1; digits && k < item.size(); ++k) {
                digits = item[k] >= '0' && item[k] <= '9';
                frame = frame * 10 + static_cast<std::uint64_t>(item[k] - '0');
            }
            if (digits && keys != (item.substr(0, at).find('=') != std::string_view::npos)) digits = false;
            if (!digits && keys) { error = "--change-key takes key=value@frame[,key=value@frame]: a registry key over the running tier at that game frame"; return false; }
            if (!digits) { error = "--change-tier takes tier@frame[,tier@frame]: the quality tier asked for at that game frame"; return false; }
            out.change_tiers.emplace_back(frame, std::string(item.substr(0, at)));
            if (c == std::string_view::npos) break;
            from = c + 1;
        }
    }
    else if (a == "--pacing-trace") {
        std::uint32_t frames = 0;
        if (!number(value(), frames) || frames == 0 || frames > 100000) { error = "--pacing-trace takes a frame count from 1 to 100000"; return false; }
        out.pacing_trace = frames;
    }
    else if (a == "--pacing") {
        const std::string_view v = value();
        if (v != "display" && v != "queue-aware") { error = "--pacing takes display or queue-aware"; return false; }
        out.pacing_queue_aware = v == "queue-aware";
    }
    else if (a == "--tier") {
        out.tier = std::string(value());
        if (out.tier.empty() || out.tier == "auto") { error = "--tier takes a quality tier: low, deck, medium, high or one of the project's"; return false; }
    }
    else if (a == "--render-setting") {
        // <key>=<value>, the value JSON or else a string: a renderer key of project.json over the profile's, for one run
        const std::string_view kv = value();
        const std::size_t eq = kv.find('=');
        if (eq == std::string_view::npos || eq == 0) { error = "--render-setting takes <key>=<value>, a renderer key of project.json"; return false; }
        if (kv.substr(0, eq) == "features") { error = "--render-setting takes no features: the feature list is project.json's"; return false; }
        core::json::Value v;
        core::json::ParseError perr;
        if (!core::json::parse(kv.substr(eq + 1), v, perr)) v = core::json::Value(std::string(kv.substr(eq + 1)));
        core::json::Object one;
        one.emplace_back(std::string(kv.substr(0, eq)), v);
        renderer::RenderSettings probe;
        std::vector<std::string> issues;
        renderer::render_settings_from_json(core::json::Value(std::move(one)), probe, issues);
        if (!issues.empty()) { error = "--render-setting " + std::string(kv) + ": " + issues.front(); return false; }
        out.render_settings.emplace_back(std::string(kv.substr(0, eq)), std::move(v));
    }
    else if (a == "--set") {
        const std::string_view assignment = value();
        const auto equal = assignment.find('=');
        if (equal == std::string_view::npos || equal == 0 || equal + 1 == assignment.size()) { error = "--set requires key=value"; return false; }
        core::json::Value state;
        const auto key = assignment.substr(0, equal);
        if (!renderer::quality_value(key, assignment.substr(equal + 1), state, error)) return false;
        out.quality_keys.set(key, std::move(state));
    }
    else if (a == "--title") out.title = std::string(value());
    else if (a == "--annotate-hotkey") out.annotate_hotkey = std::string(value());
    else if (a == "--annotate-dir") { const std::string_view raw = value(); out.given_output_paths["--annotate-dir"] = std::string(raw); out.annotate_dir = platform::absolute_path(raw); }
    else if (a == "--log") { const std::string_view raw = value(); out.given_output_paths["--log"] = std::string(raw); out.log_file = platform::absolute_path(raw); }
    else if (a == "--log-level") {
        const std::string_view given = value();
        out.log_level.reset();
        for (const core::Severity s : {core::Severity::Trace, core::Severity::Info, core::Severity::Warning, core::Severity::Error}) if (given == severity_name(s)) out.log_level = s;
        if (!out.log_level) { error = "--log-level takes trace, info, warning or error"; return false; }
    }
    else if (a == "--screenshot") { const std::string_view raw = value(); out.given_output_paths["--screenshot"] = std::string(raw); out.screenshot = platform::absolute_path(raw); }
    else if (a == "--input") out.input = path();
    else if (a == "--fail-on") {
        FailOn level = FailOn::None;
        if (!fail_on_from(value(), level)) { error = "--fail-on takes none, error or warning"; return false; }
        out.fail_on = level;
    }
    else if (a == "--run-protocol") { const std::string_view raw = value(); out.given_output_paths["--run-protocol"] = std::string(raw); out.run_protocol = std::string(raw); }
    else if (a == "--protocol-interval") {
        core::json::Value interval;
        core::json::ParseError parse_error;
        const bool valid = core::json::parse(value(), interval, parse_error) && interval.is_number();
        out.protocol_interval = valid ? interval.as_double() : 0;
        if (!valid || !std::isfinite(out.protocol_interval) || out.protocol_interval < 0.001 || out.protocol_interval > 3600) { error = "--protocol-interval takes seconds from 0.001 to 3600"; return false; }
    }
    else if (a == "--frame-times") { const std::string_view raw = value(); out.given_output_paths["--frame-times"] = std::string(raw); out.frame_times = platform::absolute_path(raw); }
    else if (a == "--present-times") { const std::string_view raw = value(); out.given_output_paths["--present-times"] = std::string(raw); out.present_times = std::string(raw); }
    else if (a == "--present") {
        out.present_world = std::string(value());
        if (out.present_world.empty()) { error = "--present takes auto, host, client or a networked world name"; return false; }
    }
    else if (a == "--stream") out.stream_world = std::string(value());
    else if (a == "--content-origin") out.content_origin = std::string(value());
    else if (a == "--spawn-hold") {
        const std::string_view text = value();
        core::json::Value v;
        core::json::ParseError parse_error;
        const bool valid = core::json::parse(text, v, parse_error) && v.is_number();
        out.spawn_hold_seconds = valid ? v.as_double() : 0;
        if (!valid || !spawn_hold_seconds_valid(out.spawn_hold_seconds)) { error = spawn_hold_error("--spawn-hold", text); return false; }
    }
    else if (a == "--stream-read-delay-ms") { if (!number(value(), out.stream_read_delay_ms)) { error = "--stream-read-delay-ms takes milliseconds"; return false; } }
    else if (a == "--test-scene-image") { const std::string_view raw = value(); out.given_output_paths["--test-scene-image"] = std::string(raw); out.test_scene_image = std::string(raw); out.test_scene = true; }
    else if (a == "--world-stage") out.world_stage = std::string(value());
    else if (a == "--device-class") {
        out.device_class = std::string(value());
        rhi::DeviceClass c = rhi::DeviceClass::None;
        if (!rhi::parse_device_class(out.device_class, c)) { error = "--device-class takes vk13-heap, vk13-bounded, vk11, gl32, gl31 or gl30"; return false; }
    }
    else if (a == "--device-table") {
        out.device_table = std::string(value());
        if (out.device_table.empty()) { error = "--device-table takes a built-in name or a .json file from jage rhi-info --table"; return false; }
    }
    else if (a == "--target-limits") {
        out.target_limits = std::string(value());
        rhi::TargetLimits l;
        if (!rhi::parse_target_limits(out.target_limits, l)) { error = "--target-limits takes none, vulkan-core or gles30"; return false; }
    }
    else if (a == "--capability-off") {
        const std::string name(value());
        if (name != "astc" && name != "etc2") { error = "--capability-off takes astc or etc2"; return false; }
        if (std::find(out.capabilities_off.begin(), out.capabilities_off.end(), name) == out.capabilities_off.end()) out.capabilities_off.push_back(name);
    }
    else if (a == "--pass-times") { const std::string_view raw = value(); out.given_output_paths["--pass-times"] = std::string(raw); out.pass_times = std::string(raw); }
    else if (a == "--zones") { const std::string_view raw = value(); out.given_output_paths["--zones"] = std::string(raw); out.zones = std::string(raw); }
    else if (a == "--bench-record") {
        const std::string_view raw = value();
        out.given_output_paths["--bench-record"] = std::string(raw);
        out.bench_record = std::string(raw);
        if (out.bench_record.empty()) { error = "--bench-record takes a file path"; return false; }
    } else if (a == "--bench-case") {
        out.bench_case = std::string(value());
        if (!core::bench_name_valid(out.bench_case)) { error = "--bench-case " + out.bench_case + " is not [a-z0-9-]+"; return false; }
    } else if (a == "--bench-warmup") {
        std::uint32_t w = 0;
        if (!number(value(), w) || w > core::kBenchMaxSteps) { error = "--bench-warmup takes a frame count from 0 to " + std::to_string(core::kBenchMaxSteps); return false; }
        out.bench_warmup = w;
    }
    else if (a == "--ar-background") {
        out.ar_background = std::string(value());
        out.test_scene = true;
        if (out.ar_background != "on" && out.ar_background != "off") { error = "--ar-background takes on or off"; return false; }
    }
    else if (a == "--ar-capture") { const std::string_view raw = value(); out.given_output_paths["--ar-capture"] = std::string(raw); out.ar_capture = std::string(raw); }
    else if (a == "--ar-capture-images") {
        const std::string_view v = value();
        std::uint32_t every = 0;
        if (v == "mapping") out.ar_capture_images = 0, out.ar_capture_mapping = true;
        else if (v == "none") out.ar_capture_images = 0;
        else if (v == "full") out.ar_capture_images = 1;
        else if (v == "half") out.ar_capture_images = 2;
        else if (number(v, every) && every > 0 && every <= 0xFFFFFF) { out.ar_capture_images = 1; out.ar_capture_every = every; }
        else { error = "--ar-capture-images takes none, half, full, a frame interval k (every k-th frame's full image) or mapping"; return false; }
    }
    else if (a == "--ar-focus") {
        const std::string_view v = value();
        if (v == "auto") out.ar_focus = 0;
        else if (v == "fixed") out.ar_focus = 1;
        else { error = "--ar-focus takes auto or fixed"; return false; }
    }
    else if (a == "--ar-max-exposure-ms") {
        const std::string s(value());
        char* end = nullptr;
        const float f = std::strtof(s.c_str(), &end);
        if (s.empty() || end != s.c_str() + s.size() || !std::isfinite(f) || f < 0.0f || f > 1000.0f) {
            error = "--ar-max-exposure-ms takes milliseconds from 0 to 1000";
            return false;
        }
        out.ar_max_exposure_ms = f;
    }
    else if (a == "--ar-camera-image") {
        const std::string_view s = value();
        const std::size_t x = s.find('x');
        if (x == std::string_view::npos || !number(s.substr(0, x), out.ar_camera_image_width) || !number(s.substr(x + 1), out.ar_camera_image_height) ||
            out.ar_camera_image_width == 0 || out.ar_camera_image_height == 0) { error = "--ar-camera-image takes WxH, the CPU image size the camera config is picked by"; return false; }
    }
    else if (a == "--ar-replay" || a == "--ar-markers") {
        (a == "--ar-replay" ? out.ar_replay : out.ar_markers) = std::string(value());
        // both act on the test scene's AR session, which --ar-background makes
        out.test_scene = true;
        if (out.ar_background.empty()) out.ar_background = "on";
    }
    else if (a == "--ar-marker-list") out.ar_marker_list = std::string(value());
    else if (a == "--ar-route") {
        out.ar_route = std::string(value());
        // a route acts on the test scene's AR session too; the run refuses it without --ar-markers
        out.test_scene = true;
        if (out.ar_background.empty()) out.ar_background = "on";
    }
    else if (a == "--ar-marker-budget" || a == "--ar-marker-cost") {
        const std::string v(value());
        char* end = nullptr;
        const float f = std::strtof(v.c_str(), &end);
        const bool budget = a == "--ar-marker-budget";
        if (end == v.c_str() || *end != 0 || !std::isfinite(f) || f < 0 || (budget && (f <= 0 || f > 1))) {
            error = budget ? "--ar-marker-budget takes a share of one core above 0 and at most 1" : "--ar-marker-cost takes nanoseconds per pixel, 0 or more";
            return false;
        }
        (budget ? out.ar_marker_budget : out.ar_marker_cost) = f;
    }
    else if (a == "--ar-marker-legacy") {
        if (!number(value(), out.ar_marker_legacy_ms) || out.ar_marker_legacy_ms == 0) { error = "--ar-marker-legacy takes the scan period in ms, 1 or more"; return false; }
    }
    else if (a == "--startup-report") { const std::string_view raw = value(); out.given_output_paths["--startup-report"] = std::string(raw); out.startup_report = platform::absolute_path(raw); }
    else if (a == "--memory") { const std::string_view raw = value(); out.given_output_paths["--memory"] = std::string(raw); out.memory_report = std::string(raw); }
    else if (a == "--gc") out.gc_profile = std::string(value());
    else if (a == "--audio-device") out.audio_device = std::string(value());
    else if (a == "--audio-capture") { const std::string_view raw = value(); out.given_output_paths["--audio-capture"] = std::string(raw); out.audio_capture = platform::absolute_path(raw); }
    else if (a == "--tts") {
        out.tts = std::string(value());
        if (out.tts != "system" && out.tts != "null") { error = "--tts takes system or null"; return false; }
    }
    else if (a == "--record") { const std::string_view raw = value(); out.given_output_paths["--record"] = std::string(raw); out.record = std::string(raw); }
    else if (a == "--record-fps") {
        const std::string_view v = value();
        const std::size_t slash = v.find('/');
        out.record_fps_den = 1;
        const bool read = slash == std::string_view::npos ? number(v, out.record_fps) : number(v.substr(0, slash), out.record_fps) && number(v.substr(slash + 1), out.record_fps_den);
        if (!read || out.record_fps_den == 0 || out.record_fps_den > 1001 || out.record_fps < out.record_fps_den || out.record_fps > 120u * out.record_fps_den) {
            error = "--record-fps takes 1 to 120 frames a second, whole or as N/D with D up to 1001 (60000/1001)";
            return false;
        }
    }
    else if (a == "--record-seconds") {
        const std::string s(value());
        char* end = nullptr;
        out.record_seconds = std::strtod(s.c_str(), &end);
        if (s.empty() || end != s.c_str() + s.size() || !(out.record_seconds > 0 && out.record_seconds <= 86400)) { error = "--record-seconds takes seconds above 0"; return false; }
    }
    else if (a == "--record-size") {
        const std::string_view s = value();
        const std::size_t x = s.find('x');
        if (x == std::string_view::npos || !number(s.substr(0, x), out.record_width) || !number(s.substr(x + 1), out.record_height)) { error = "--record-size takes WxH"; return false; }
    }
    else if (a == "--frames") { if (!number(value(), out.frames)) { error = "--frames takes a count"; return false; } }
    else if (a == "--fixed-hz") { if (!number(value(), out.fixed_hz) || out.fixed_hz == 0) { error = "--fixed-hz takes a rate above 0"; return false; } }
    else if (a == "--dpi-scale") {
        const std::string s(value());
        char* end = nullptr;
        out.dpi_scale = std::strtof(s.c_str(), &end);
        if (s.empty() || end != s.c_str() + s.size() || !(out.dpi_scale >= 0.5f && out.dpi_scale <= 8.0f)) { error = "--dpi-scale takes pixels per point from 0.5 to 8"; return false; }
    }
    else if (a == "--drawable-scale") {
        if (!parse_drawable_scale(value(), out.drawable_scale)) { error = "--drawable-scale takes a share of the display's pixels per point from 0.25 to 1"; return false; }
    }
    else if (a == "--safe-insets" || a == "--safe-area") {
        platform::SafeArea area;
        if (!parse_safe_insets(value(), area)) { error = std::string(a) + " takes four numbers of 0 or more, top,right,bottom,left in window points"; return false; }
        out.safe_insets = area;
    }
    else if (a == "--frame-budget-ms") {
        const std::string s(value());
        char* end = nullptr;
        out.frame_budget_ms = std::strtod(s.c_str(), &end);
        if (s.empty() || end != s.c_str() + s.size() || !(out.frame_budget_ms > 0.0 && out.frame_budget_ms <= 1000.0)) { error = "--frame-budget-ms takes a positive millisecond budget up to 1000"; return false; }
    }
    else if (a == "--size") {
        const std::string_view s = value();
        const std::size_t x = s.find('x');
        if (x == std::string_view::npos || !number(s.substr(0, x), out.width) || !number(s.substr(x + 1), out.height) || out.width == 0 || out.height == 0) { error = "--size takes WxH"; return false; }
    } else {
        consumed = false;
    }
    return true;
}

std::string built_player_usage() {
    const std::string path = platform::executable_path(), program(platform::file_name(path)), quote = program.find(' ') == std::string::npos ? "" : "\"";
    return "usage: " + quote + program + quote + " [options] [-- <game arguments>]\n"
           "\n"
           "Run options:\n"
           "  -h, --help                         print this help and exit\n"
           "  --batch-mode                       run without dialogs or windows\n"
           "  --offscreen                        render offscreen without a window\n"
           "  --headless                         run without a graphics device or window\n"
           "  --server                           run as a dedicated server (headless, no audio)\n"
           "  --size WxH                         window or offscreen size in pixels\n"
           "  --fullscreen | --windowed          start full screen or in a window\n"
           "  --vsync <off|on|0..4>              wait for the display before each frame\n"
           "  --late-input <on|off>               read input close to the next fixed refresh\n"
           "  --title <text>                     window title override\n"
           "  --low-dpi                          disable high-DPI scaling\n"
           "  --dpi-scale <N>                    simulated DPI scale (0.5 to 8)\n"
           "  --drawable-scale <x>               fraction of display pixels per point (0.25 to 1)\n"
           "  --safe-insets <t,r,b,l>            simulated safe-area insets in window points\n"
           "  --frames <N>                       stop after N frames\n"
           "  --fixed-hz <N>                     step on a fixed clock at N Hz\n"
           "  --async-loads                      load as in play, completion frames can vary\n"
           "  --max-speed                        disable frame-rate pacing\n"
           "  --serial                           run frame recording synchronously\n"
           "  --splash | --no-splash             force the splash screen on or off\n"
           "  --loading-screen first:last        show the loading screen from game frame first to before last\n"
           "  --cover first:last                 let the game cover those frames itself with startup upload budgets\n"
           "  --full-splash                      show the logos to their end, as a built game does\n"
           "  --prewarm                          make the pipelines ahead on a computer without a graphics card too; others do anyway\n"
           "  --no-prewarm                       make no pipelines ahead on any computer; of the two options the last one counts\n"
           "  --scene <name>                     boot scene override\n"
           "  --profile <name>                   runtime profile override\n"
           "  --role <client|host>               the role whose data and log folder the run uses\n"
           "  --tier <name>                      quality tier override\n"
           "  --set <key=value>                  override one quality key\n"
           "  --render-setting <key=value>       override one renderer setting\n"
           "  --jobs <N>                         worker thread count (1 to 1024)\n"
           "\n"
           "Capture, input and audio:\n"
           "  --input <script.json>              drive input, dumps and screenshots from a JSON script\n"
           "  --screenshot <png>                 write the last frame as a PNG\n"
           "  --audio-device <backend>           audio backend (default, null, offline, none)\n"
           "  --audio-capture <wav>              capture mixed audio to a WAV file\n"
           "  --record <mp4>                     record video (--record-size, --record-fps, --record-seconds, --record-audio, --record-hud)\n"
           "\n"
           "Logging and diagnostics:\n"
           "  --log <file>                       write the player log to <file> instead of the user data folder\n"
           "  --log-level <level>                what the console shows of the game and the engine: trace, info, warning or error\n"
           "                                     (default: the game's own lines from info, the engine's from warning)\n"
           "  --fail-on <none|error|warning>     exit 6 when a diagnostic reaches the level\n"
           "  --json                             print the run's report as one JSON object and nothing else\n"
           "  --startup-report <json>            write startup timing and verification report\n"
           "  --memory <json>                    write memory report at run end\n"
           "  --frame-times <csv>                write per-frame CPU and upload timings\n"
           "  --long-frames                      report frames above 1.5 times the median and their causes\n"
           "  --frame-summary                    print frame timing summary\n"
           "  --gpu-frame-times                  collect GPU frame timings\n"
           "  --opaque-overdraw                  count opaque fragments with --pass-times and --json\n"
           "  --pass-times <csv|->               write per-pass GPU timings\n"
           "  --zones <json>                     write profiler zones\n"
           "  --validation                       enable graphics validation layers\n"
           "  --debug                            enable CoreCLR diagnostics (development/server builds)\n"
           "  --console                          attach a console window on Windows\n"
           "  --determinism-probe                run the determinism probe and exit\n"
           "  -- <game arguments>                arguments forwarded to the game\n";
}

std::string packed_input(const std::string& input, const std::string& layout) {
    if (input.empty() || platform::exists(input)) return input;
    std::string rel = platform::normalize(input);
    std::string cwd = platform::normalize(platform::current_directory());
    if (!cwd.empty() && cwd.back() != '/') cwd += '/';
    if (rel.starts_with(cwd)) rel.erase(0, cwd.size());
    const bool absolute = platform::is_absolute(rel) || platform::is_absolute(rel, platform::PathForm::Windows);
    if (absolute || rel.starts_with("..")) return input;
    const std::string packed = platform::join(layout, rel);
    return platform::exists(packed) ? packed : input;
}

}  // namespace detail

bool built_player_options(int argc, char** argv, Options& out, std::string& error) {
    // the layout: an installed package's (an APK's assets), beside the executable, or Contents/Resources of the application bundle it runs from
    if (!build::android::mount_package_libraries(error)) { error = "the package's libraries do not open: " + error; return false; }
    out.built_player = true;
    const bool package = !platform::package_roots().layout.empty();
    const std::string exe = build::player_layout_directory(platform::executable_directory());
    const std::string file = platform::join(exe, "player.json");
    std::string text;
    if (!platform::read_text(file, text)) { error = package ? "no player.json in the package's layout " + exe : "no player.json beside " + platform::executable_path(); return false; }
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { error = file + ": " + perr.message; return false; }
    // the key a built game is verified with is the one baked into this player (or a linked game's), never player.json's
    if (out.manifest_key.empty()) out.manifest_key = build::trusted_manifest_key();
    const bool built = v.find("manifest") != nullptr;
    if (built) {
        // a built game: player.json only points at the signed manifest, which names the project, the code and the profile
        out.manifest = platform::normalize(platform::join(exe, "manifest.json"));
        (void)platform::set_env("JAGE_SHADER_LIBRARY", platform::join(exe, "shaders"));
        (void)platform::set_env("JAGE_SHADER_DEPENDENCIES", platform::join(exe, "shader-dependencies"));
        (void)platform::set_env("JAGE_FONT_LIBRARY", platform::join(exe, "fonts"));
        // a CoreCLR build's .NET runtime sits in the layout, which a bundle keeps apart from its executable
        std::string unused;
        if (const std::string dotnet = platform::join(exe, "dotnet"); platform::is_directory(platform::join(dotnet, "host")) && !platform::get_env("JAGE_DOTNET_ROOT", unused)) (void)platform::set_env("JAGE_DOTNET_ROOT", dotnet);
    } else {
        if (out.manifest_key != build::SigningKey::development().public_hex()) { error = file + " names no signed manifest, and this player starts signed builds only"; return false; }
        auto path = [&](const core::json::Value& p) { return platform::normalize(platform::join(exe, p.as_string())); };
        if (const core::json::Value* p = v.find("project")) out.project = path(*p);
        if (const core::json::Value* s = v.find("scene")) out.scene = s->as_string();
        if (const core::json::Value* s = v.find("profile")) out.profile = s->as_string();
        if (const core::json::Value* s = v.find("gc")) out.gc_profile = s->as_string();
        if (const core::json::Value* d = v.find("development"); d != nullptr && d->type() == core::json::Type::Bool) out.development = d->as_bool();
        if (const core::json::Value* list = v.find("assemblies"); list != nullptr && list->type() == core::json::Type::Array) for (const core::json::Value& a : list->as_array()) out.assemblies.push_back(path(a));
        if (const core::json::Value* list = v.find("modules"); list != nullptr && list->type() == core::json::Type::Array) for (const core::json::Value& m : list->as_array()) out.modules.push_back(path(m));
        if (out.project.empty()) { error = file + " names no project folder"; return false; }
        // the development layout carries the shader library and the fonts beside the executable (the .NET runtime in dotnet/)
        std::string unused;
        if (const std::string shaders = platform::join(exe, "shaders"); platform::is_directory(shaders) && !platform::get_env("JAGE_SHADER_LIBRARY", unused)) (void)platform::set_env("JAGE_SHADER_LIBRARY", shaders);
        if (const std::string fonts = platform::join(exe, "fonts"); platform::is_directory(fonts) && !platform::get_env("JAGE_FONT_LIBRARY", unused)) (void)platform::set_env("JAGE_FONT_LIBRARY", fonts);
    }
    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--") break;  // the game's own command line
        if (args[i] == "--batch-mode") { platform::set_batch_mode(true); continue; }
        if (args[i] == "--console") continue;  // taken by main_entry before the first line
        if (jobs::take_jobs_option(args, i)) continue;
        if (args[i] == "--server") { out.headless = out.server = true; out.window = false; continue; }
        if (args[i] == "--debug") { out.debug = true; continue; }
        if (args[i] == "--platform-report") {
            if (i + 1 >= args.size() || (args[i + 1] != "exit" && args[i + 1] != "continue")) { error = "--platform-report takes exit or continue"; return false; }
            out.platform_report = std::string(args[++i]);
            continue;
        }
        if (args[i] == "--java-report") {
            if (i + 1 >= args.size() || (args[i + 1] != "exit" && args[i + 1] != "continue")) { error = "--java-report takes exit or continue"; return false; }
            out.java_report = std::string(args[++i]);
            continue;
        }
        if (args[i] == "--tts-report") {
            if (i + 1 >= args.size() || (args[i + 1] != "exit" && args[i + 1] != "continue")) { error = "--tts-report takes exit or continue"; return false; }
            out.tts_report = std::string(args[++i]);
            continue;
        }
        if (args[i] == "--java-bounds") {
            if (i + 1 >= args.size()) { error = "--java-bounds takes member=<ns>,named=<ns>,resolution=<us>"; return false; }
            if (!platform::java::add_cost_bounds(args[++i], out.java_bounds, error)) return false;
            continue;
        }
        if (args[i] == "--java-cost-parts") { out.java_cost_parts = true; continue; }
        if (args[i] == "--ar-report") {
            std::uint32_t frames = 0;
            const std::string_view count = i + 1 < args.size() ? args[i + 1] : std::string_view();
            if (!number(count, frames) || frames == 0) { error = "--ar-report takes the camera frames to report, 1 or more"; return false; }
            out.ar_report = frames;
            ++i;
            continue;
        }
        if (built && (args[i] == "--assembly" || args[i] == "--module" || args[i] == "--project")) { error = "a built game loads only the project and the code its manifest names: " + std::string(args[i]) + " is refused"; return false; }
        if (built && args[i] == "--development") { error = "a built game's development mode comes from its signed manifest alone: --development is refused"; return false; }
        if (built && args[i] == "--watch") { error = "a built game watches no loose project files: --watch is refused"; return false; }
        bool consumed = false;
        if (!detail::parse_option(args, i, out, consumed, error)) return false;
        if (!consumed) { error = "unknown option " + std::string(args[i]); return false; }
    }
    if (!out.accept.empty() && !out.server) { error = "--accept-code and --accept-build belong to a server: run it with --server"; return false; }
    out.input = detail::packed_input(out.input, exe);
    const bool bounds = out.java_bounds.member_ns >= 0 || out.java_bounds.named_ns >= 0 || out.java_bounds.resolution_us >= 0;
    if ((bounds || out.java_cost_parts) && out.java_report.empty()) { error = std::string(bounds ? "--java-bounds" : "--java-cost-parts") + " belongs to --java-report"; return false; }
    if (!detail::validate_load_options(out, error)) return false;
    if (!detail::validate_bench_options(out, error)) return false;
    if (!detail::validate_output_options(out, error, false)) return false;
    return true;
}

int run(const Options& options, Report* report) {
    std::string error;
    const int code = detail::run_with_bench(options, nullptr, report, error);
    if (report != nullptr) {
        report->exit_code = code;
        if (code != 0 && report->failure.empty()) report->failure = std::move(error);
    }
    return code;
}

int detail::run_with_bench(const Options& options, core::BenchSession* external_bench, Report* report, std::string& out_error) {
    const platform::CallMarksScope as_player(platform::CallMarks::current().of_play());  // a run an MCP server makes in its own process saves as the game
    // the application settings a run changes come back afterwards (an MCP server or the test scene plays in process)
    struct Restore {
        std::string name = platform::application_name(), data = platform::data_path();
        int vsync = platform::vsync_count(), rate = platform::target_frame_rate();
        platform::FramePacing pacing = platform::frame_pacing();
        platform::ProcessRole role = platform::process_role(), heir = platform::layout_heir();
        std::string precompiled = shaders::precompiled_directory();
        std::string project_root = shaders::project_root();
        bool profiler = core::profiler_always();
        bool loose = false;
        bool runtime_assembly = false;
        ~Restore() {
            if (runtime_assembly) scripting::set_runtime_assembly({});
            if (loose) platform::set_loose_data_path({});
            shaders::set_precompiled_directory(precompiled);
            shaders::set_project_root(project_root);
            shaders::set_miss_handler(nullptr, nullptr);
            core::set_profiler_always(profiler);
            platform::set_android_data_folder({});
            platform::set_application_name(name);
            platform::set_process_role(role);
            platform::set_layout_heir(heir);
            platform::set_data_path(data);
            platform::set_vsync_count(vsync);
            platform::set_target_frame_rate(rate);
            platform::set_frame_pacing(pacing);
        }
    } restore;
    platform::set_frame_pacing(options.pacing_queue_aware ? platform::FramePacing::QueueAware : platform::FramePacing::Display);
    platform::set_pacing_trace(options.pacing_trace);
    // a built game records no profiler data and allocates no ring until its manifest says development or a consumer attaches (manual 26, "Memory of a built player")
    // --zones and --bench-record read the profiler, so they record as in a development build (manual 02, "Consumers")
    if (external_bench == nullptr && !options.manifest.empty() && options.zones.empty() && options.bench_record.empty()) core::set_profiler_always(false);
    // build.loose files lie in the build folder beside the content mount, not in it (manual 28, "A build")
    if (!options.manifest.empty()) {
        platform::set_loose_data_path(platform::parent_path(options.manifest));
        restore.loose = true;
    }
    // a built game: the signed manifest names the project, the code and the profile (manual 28, "Verified as read")
    startup::begin_run();
    // this run's game code is set again: by the manifest, the host or the first assembly (manual 27, "Protocol version")
    scripting::clear_running_code();
    // the built game's identity is the manifest's alone: none until a signed manifest names it (manual 28, "The game's identity")
    core::set_game_identity({});
    // a server's --accept-code and --accept-build reach every server world it makes, set once before the first; any other run empties them
    {
        std::vector<replication::AcceptedVersion> accept;
        if (options.server)
            for (const auto& [build, value] : options.accept) accept.push_back({build ? replication::VersionPart::Build : replication::VersionPart::Code, value});
        replication::set_serve_accept(accept);
    }
    // --net-correction-log: every client world of this run logs its corrections (manual 27, "Correction attribution")
    replication::set_correction_log(options.net_correction_log);
    Options opts = options;
    bool interactive = detail::interactive_options(opts), windowed = detail::windowed_options(opts);
    build::Content content;
    std::string content_error;
    std::string steam_error;
    bool content_ok = true;
    build::GameSetup setup;
    detail::SteamGateInput steam_input;
    detail::SteamGateSession steam_session;
    if (!options.manifest.empty()) {
        const std::string installs = platform::confined() ? platform::join(platform::process_temp_directory(), "installs") : platform::join(platform::engine_data_directory(), "installs");
        // the manifest's signature first; what the first frame reads comes through mounts that check every read against it
        content_ok = content.begin_game(platform::parent_path(options.manifest), options.manifest_key, installs, setup, content_error, options.manifest_read.get());
        if (content_ok) {
            content.read_ahead();
            opts.project = setup.project;
            const auto* identity = content.manifest().find("identity");
            const auto* version = identity != nullptr ? identity->find("version") : nullptr;
            opts.project_version = version != nullptr ? version->as_string() : std::string();
            const auto* storefront = identity != nullptr ? identity->find("storefront") : nullptr;
            opts.storefront = storefront != nullptr && storefront->type() == core::json::Type::String ? storefront->as_string() : std::string();
            const auto* player_settings = content.manifest().find("player");
            const auto* store_settings = player_settings != nullptr ? player_settings->find("store_settings") : nullptr;
            opts.store_settings = store_settings != nullptr ? core::json::write(*store_settings) : std::string();
            opts.profile = setup.profile;
            opts.family = setup.family;
            opts.built_stencil = setup.stencil;
            opts.start_gate = setup.start_gate;
            opts.shader_pack_key = detail::shader_pack_key(content.manifest(), build::kShaderPack);
            opts.gles_pack_key = detail::shader_pack_key(content.manifest(), build::kShaderPackGles);
            opts.built_flipped_materials = setup.flipped_materials;
            // a server build is a dedicated server with or without --server (manual 28, "A build")
            if (setup.server) {
                opts.server = opts.headless = true;
                opts.window = false;
            }
            interactive = detail::interactive_options(opts, &content.manifest());
            windowed = detail::windowed_options(opts, &content.manifest());
            // only the signed manifest makes a built game a development build (Application.IsDebugBuild)
            opts.development = setup.development;
            if (opts.development) {
                if (const auto* rev = content.manifest().find("project_commit"); rev && rev->type() == core::json::Type::String) opts.project_commit = rev->as_string();
                if (const auto* dirty = content.manifest().find("project_dirty"); dirty && dirty->type() == core::json::Type::Bool) opts.project_dirty = dirty->as_bool();
            }
            platform::set_fault_switches(detail::reads_fault_switches(opts));
            if (opts.development) core::set_profiler_always(true);
            steam_input.configured_app_id = setup.steam_app_id;
            steam_input.development = opts.development;
            steam_input.server = opts.server;
            steam_input.shader_census = opts.shader_census;
            steam_input.window = opts.window;
            steam_input.platform = std::string(platform::platform_name(platform::adapter().platform));
            steam_input.executable_dir = platform::executable_directory();
            steam_input.layout_dir = std::string(platform::parent_path(options.manifest));
            steam_input.working_dir = platform::current_directory();
            (void)detail::check_steam_app_id_environment(steam_input, steam_error);
            content.mount(opts.project);
            content.set_failure_handler([interactive](const std::string& what) {
                scripting::clr_forget_runtime_files();
                platform::exit_now(fatal_exit("the game's files are damaged", what, 3, interactive));
            });
            // the report's counters at the start's marks; after the first game frame a paced thread checks the packs' chunks and the files no read reached
            startup::set_sampler([&content] { return verification_json(content.counters(), content.inflate_ahead_counters(), content.read_ahead_counters()); });
            startup::set_check_counter([&content] { const build::VerifyCounters c = content.counters(); return startup::ContentChecks{c.packages, c.background_chunks}; });
            startup::on_mark("first_game_frame", [&content] {
                content.end_read_ahead();
                content.end_inflate_ahead();
                content.start_background_check();
            });
            opts.inflate_ahead = [&content](std::string_view format) {
                content.read_ahead_textures(format);
                content.inflate_ahead(format.empty() ? std::string(build::kSpritePack) : assets::texture_format_pack(format), assets::sprite_table_of_texture_table(assets::active_texture_table()));
            };
            // the shaders jage build precompiled answer before the user cache; a development build ends at a request they miss
            shaders::set_precompiled_directory(platform::join(opts.project, "cache/shaders"));
            if (opts.development) shaders::set_miss_handler(interactive ? &development_miss<true> : &development_miss<false>, nullptr);
            // every pack opens and code and data are hashed off the first frame's way, before the device opens and any code is named or loaded
            opts.before_code = [&content, &setup, &restore, &steam_input, &steam_session](Options& o, std::string& error) {
                startup::mark("content_check_started");
                const bool verified = content.finish_game(setup, error);
                startup::mark("content_verified");
                if (!verified) { error = "the game's files did not verify: " + error; return false; }
                o.present_texture_formats = content.present_texture_formats();
                steam_input.native_libraries = setup.native_libraries;
                if (!detail::check_steam_client_init(steam_input, steam_session, error)) return false;
                o.assemblies = setup.assemblies;
                o.modules = setup.modules;
                o.game_library = setup.game_library;
                // the signed manifest names the game's code before any unit loads: modules, assemblies, the library and a static game alike
                (void)scripting::set_running_code(setup.code, "this build's game code");
                scripting::set_package_closure(setup.packages);
                core::set_game_identity({setup.build, setup.content, setup.code_id()});
                if (!setup.runtime_assembly.empty()) {
                    scripting::set_runtime_assembly(setup.runtime_assembly);
                    restore.runtime_assembly = true;
                }
                return true;
            };
        }
        startup::mark("manifest_verified");
    }
    if (!opts.project.empty()) shaders::set_project_root(opts.project);  // the game's shaders read below its project (manual 07, "Shader roots")
    bool crash_records = true;
    std::string data_folder;
    const std::string product = content_ok ? detail::product_name(opts.project, &crash_records, &data_folder) : std::string();
    platform::set_android_data_folder(data_folder);
    if (!product.empty()) {
        std::string refusal;
        platform::process_plays();
        if (const std::string name = platform::confined_game_name(product, refusal); !name.empty()) platform::set_application_name(name);
        else core::emit(core::Severity::Error, "player", refusal);
    }
    if (opts.server && !opts.role.empty()) {
        const std::string msg = "--role " + opts.role + " is refused: a dedicated server writes the server folder (manual 04, \"Role folders\")";
        out_error = msg;
        core::emit(core::Severity::Error, "player", msg);
        if (report != nullptr) {
            report->failure = msg;
            report->exit_code = 2;
        }
        return 2;
    }
    // the run's own folder below the product's data before anything writes there: a server, a host and clients of one game never share one
    platform::set_process_role(opts.server ? platform::ProcessRole::Server : opts.role == "host" ? platform::ProcessRole::Host : platform::ProcessRole::Client);
    // a server build's data was the server's; anywhere else the saves from before role folders are the player's
    platform::set_layout_heir(content_ok && setup.server ? platform::ProcessRole::Server : platform::ProcessRole::Client);
    if (!platform::claim_role_folder(bundle_log_base())) {
        const std::string msg = "every " + std::string(platform::process_role_name(platform::process_role())) + " folder of " + platform::application_name() + " is held by another process";
        out_error = msg;
        if (report != nullptr) {
            report->failure = msg;
            report->exit_code = 2;
        }
        return 2;
    }
    if (std::string output_error; !detail::validate_output_options(opts, output_error, true)) {
        out_error = output_error;
        core::emit(core::Severity::Error, "player", output_error);
        if (report != nullptr) {
            report->failure = output_error;
            report->exit_code = 2;
        }
        return 2;
    }
    if (platform::bundle_has_storage_attributes()) (void)platform::apply_bundle_storage_attributes(platform::persistent_data_path(), platform::temporary_cache_path());
    IssueCollector issues;  // outlives the log's sink, which records into it
    const bool desktop_client = !opts.server && !product.empty() &&
                                (core::build_platform().starts_with("macos-") || core::build_platform().starts_with("linux-") || core::build_platform().starts_with("windows-"));
    LogScope log(&issues, opts.development && !opts.server, desktop_client, opts.log_file, opts.log_level, opts.project);
    std::optional<GameCrashes> crashes;
    if (desktop_client && crash_records) {
        const bool built = !options.manifest.empty(), person = windowed && !platform::batch_mode();
        platform::CrashReportStart start = platform::engine_crash_start(platform::CrashRole::Game, built ? "" : "play");
        start.folder = platform::join(platform::parent_path(log_path()), "crashes");
        if (!setup.build.empty()) start.build = crash_token(setup.build);
        platform::set_crash_project(opts.project, product);
        crashes.emplace(std::move(start), person, (built || person) && core::build_sanitizer().empty(), log.previous());
    }
    // the command that started this run armed its own
    if (!crash_records) platform::remove_crash_capture();
    // the signed manifest's role alone: a client build run with --server records nothing and reads no record
    const ServerCrash crash(content_ok && setup.server, setup.build);
    if ((!opts.development || !JAGE_PLAYER_ANNOTATE_OVERLAY) && (!opts.annotate_hotkey.empty() || !opts.annotate_dir.empty())) {
        const std::string msg = !JAGE_PLAYER_ANNOTATE_OVERLAY
                                    ? "annotations overlay was compiled out with -DJAGE_ANNOTATE_OVERLAY=OFF"
                                    : "annotations are disabled in a release player";
        out_error = msg;
        core::emit(core::Severity::Error, "player", msg);
        if (report != nullptr) {
            report->failure = msg;
            report->exit_code = 2;
        }
        return 2;
    }
    // the report of jage platform through the diagnostics (logcat on Android), before anything of the game can fail
    if (!options.platform_report.empty()) {
        emit_platform_report();
        if (options.platform_report == "exit") return 0;
    }
    // the Java calls' device report (manual 26, "The Java report"), framework classes only
    int java_code = 0;
    if (!options.java_report.empty()) {
        java_code = emit_java_report(options);
        if (options.java_report == "exit" || java_code == 2) return java_code;
    }
    // the system voices' device report (manual 26, "The speech report")
    int tts_code = 0;
    if (!options.tts_report.empty()) {
        tts_code = emit_tts_report();
        if (options.tts_report == "exit") return tts_code;
    }
    // an AR session reported frame by frame through the diagnostics, then the end (manual 40, "The session report")
    if (options.ar_report > 0) {
        ar::ReportOptions session;
        session.frames = options.ar_report;
        session.config.focus = options.ar_focus == 1 ? ar::FocusMode::Fixed : ar::FocusMode::Auto;
        session.config.max_exposure_ns = options.ar_max_exposure_ms > 0.0f
                                             ? core::saturate_cast<std::int64_t>(std::round(static_cast<double>(options.ar_max_exposure_ms) * 1e6))
                                             : 0;
        if (options.ar_camera_image_width != 0) session.config.camera = {options.ar_camera_image_width, options.ar_camera_image_height, 30, ar::Facing::Back, ar::CameraMatch::Image};
        session.pump = [](void*) {
            std::vector<platform::Event> events;
            (void)platform::poll_events(events);
            for (const platform::Event& e : events)
                if (e.type == platform::EventType::Quit) return false;
            return true;
        };
        ar::ReportResult result;
        return ar::run_report(session, result) == ar::Status::Ok ? 0 : 1;
    }
    struct PrivacySession {
        bool enabled;
        ~PrivacySession() { if (enabled && privacy_hooks().finish) privacy_hooks().finish(); }
    } privacy{!opts.server && content_ok && !product.empty()};
    if (privacy.enabled && privacy_hooks().start) privacy_hooks().start(opts.project);
    if (!opts.development) opts.simulate_fatal.clear();
    if (!opts.simulate_fatal.empty()) {
        const auto failure = describe_fatal(opts.simulate_fatal);
        if (failure.code < 0 || opts.simulate_fatal_after < 0) {
            if (report) report->exit_code = 2;
            return fatal_exit("invalid simulated failure", opts.simulate_fatal, 2, interactive);
        }
        if (opts.simulate_fatal_after == 0) {
            explain(failure, interactive);
            if (report) report->exit_code = failure.code;
            return failure.code;
        }
    }
    if (!content_ok) {
        if (report != nullptr) report->failure = content_error;
        return fatal_exit("the game's files did not verify", content_error, 3, interactive);
    }
    if (!steam_error.empty()) {
        if (report != nullptr) report->failure = steam_error;
        return fatal_exit("Steam app id check failed", steam_error, 3, interactive);
    }
    if (!options.manifest.empty()) core::emit(core::Severity::Info, "player", content.identity() + (content.development_signed() ? " (development signed)" : "") + (content.development_build() ? " (development build)" : ""));
    const bool own_jobs = !jobs::started();
    if (own_jobs) {
        std::string diag_error;
        if (!scripting::prepare_clr_diagnostics(diag_error)) {
            out_error = diag_error;
            if (report != nullptr) {
                report->failure = diag_error;
                report->exit_code = 3;
            }
            return external_bench != nullptr ? 1 : fatal_exit("the game did not start", diag_error, 3, interactive);
        }
        // GC environment-only knobs (DOTNET_GCgen0size, NativeAOT DOTNET_gcServer) are set before any thread exists (manual 22)
        const scripting::GcProfile* gc = opts.gc_profile.empty() ? &scripting::default_gc_profile() : scripting::find_gc_profile(opts.gc_profile);
        if (gc != nullptr) (void)scripting::apply_gc_environment(*gc);
        jobs::start();
        core::emit(core::Severity::Info, "jobs", jobs::pool_text(jobs::pool_inputs()) + "; " + std::to_string(jobs::worker_count()) + " threads running");
    }
    const telemetry::Session reports(opts.server, setup.build, crash.previous(), crash.previous_build());
    struct Census {
        bool on;
        explicit Census(const std::string& file) : on(!file.empty()) { if (on) shaders::set_request_log(file); }
        ~Census() { if (on) shaders::set_request_log(""); }
        Census(const Census&) = delete;
        Census& operator=(const Census&) = delete;
    } census(options.shader_requests);
    int code = 0;
    std::uint64_t faults_reported = 0;
    bool game_quit = false;
    FailOn fail_on = FailOn::None;
    bool refused_start = false;
    bool show_refusal_box = false;
    std::string refusal_title, refusal_text;
    {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (opts.manifest.empty() && opts.development && !opts.server) {
            const auto revision = build::detail::project_revision(opts.project);
            opts.project_commit = revision.commit;
            opts.project_dirty = revision.dirty;
        }
#endif
        Host host(opts);
        if (external_bench != nullptr) detail::attach_bench(host, external_bench);
        std::string error;
        const auto start_failed = [&](std::string_view what, const std::string& why) {
            const rhi::DeviceRefusal& refusal = host.report().device_refusal;
            return refusal.empty() ? fatal_exit(what, why, 3, interactive) : fatal_no_device(refusal, why, 3, interactive);
        };
        if (!host.start(error)) {
            if (steam_session.handed_over) {
                error.clear();
            } else if (host.report().start_refused) {
                refused_start = true;
                out_error = host.report().start_refused_text;
                code = host.report().exit_code;
                refusal_text = host.report().start_refused_text;
                refusal_title = host.report().start_refused_title.empty()
                                    ? (product.empty() ? platform::application_name() : product)
                                    : host.report().start_refused_title;
                if (!refusal_text.empty()) {
                    core::emit(code == 0 ? core::Severity::Info : core::Severity::Error, "player", refusal_title + ": " + refusal_text);
                } else {
                    core::emit(core::Severity::Info, "player", "start refused with exit code " + std::to_string(code));
                }
                show_refusal_box = host.report().start_refused_show_box && fatal_box_allowed(interactive);
            } else if (host.report().code_failed || (host.report().option_refused && opts.development)) {
                out_error = error;
                code = 2;
            } else {
                out_error = error;
                code = external_bench != nullptr ? 1 : start_failed(product.empty() ? "the project did not open" : "the game did not start", error);
            }
        } else {
            code = host.run();
            if (steam_session.handed_over) code = 0;  // a start with a window loads in its first frames
            // a fatal exit asked for in the run's last frame has had no frame of its own
            if (const FatalError fatal = pending_fatal(); code == 0 && fatal.code > 0 && !options.server) {
                if (!fatal_was_explained()) explain(fatal, false);
                code = fatal.code;
            }
            if (!host.report().failure.empty() && !steam_session.handed_over) {
                out_error = host.report().failure;
                // a compile error and a refused option end jage play as before the window opened: their lines and exit 2, no box
                if (host.report().code_failed || (host.report().option_refused && options.development)) code = 2;
                else code = external_bench != nullptr ? 1 : start_failed("the game did not start", host.report().failure);
            }
            if (!host.report().device_lost.empty()) {
                out_error = host.report().device_lost;
                code = external_bench != nullptr ? 1 : fatal_stop("the graphics device was lost", host.report().device_lost, 3, interactive);
            }
            if (!options.screenshot.empty()) {
                std::vector<std::uint8_t> rgba;
                std::uint32_t w = 0, h = 0;
                if (!host.captured(rgba, w, h)) {
                    core::emit(core::Severity::Error, "player", "no frame was captured for " + options.screenshot);
                    code = code == 0 ? 1 : code;
                } else {
                    if (const std::string lacks = detail::unfinished_picture(options.screenshot, host.report().frames, host.report().play_worker_jobs_unfinished); !lacks.empty() && !host.captured_splash())
                        core::emit(core::Severity::Warning, "player", lacks);
                    assets::Image img;
                    img.width = w;
                    img.height = h;
                    img.format = assets::PixelFormat::RGBA8;
                    img.pixels = std::move(rgba);
                    if (!platform::write_file(options.screenshot, assets::encode_png(img))) {
                        core::emit(core::Severity::Error, "player", "cannot write " + options.screenshot);
                        code = code == 0 ? 1 : code;
                    }
                }
            }
        }
        Report r = host.report();
        game_quit = r.game_quit;
        if (r.failure.empty() && !error.empty()) r.failure = error;
        if (steam_session.handed_over) {
            r.failure.clear();
            r.exit_code = 0;
            core::emit(core::Severity::Info, "player", "started outside Steam: Steam starts the game again");
        }
        fail_on = r.fail_on;
        faults_reported = scripting::script_faults().count;
        if (options.validation) {
            const rhi::ValidationCount v = rhi::validation_count_in_process();
            r.validation_devices = v.devices;
            r.validation_messages = v.messages;
        }
        if (!options.manifest.empty()) r.build = content.identity();
        r.product = product;
        r.startup = startup::events();
        startup::sample("end");
        r.verification = startup::samples();
        startup::end_run();
        if (!options.startup_report.empty() && !platform::write_text(options.startup_report, core::json::write(startup::report_json(r)) + "\n")) {
            core::emit(core::Severity::Error, "player", "the startup report did not write to " + options.startup_report);
            code = code == 0 ? 1 : code;
        }
        if (!options.memory_report.empty() && !platform::write_text(options.memory_report, core::json::write(detail::memory_report_json(r)) + "\n")) {
            core::emit(core::Severity::Error, "player", "the memory report did not write to " + options.memory_report);
            code = code == 0 ? 1 : code;
        }
        if (report != nullptr) *report = std::move(r);
        if (refused_start) {
            const bool box_shown = show_refusal_box && platform::fatal_message_box(refusal_title, refusal_text);
            // Non-zero refusals already reached stderr via Severity::Error; print directly only when quiet or without a box.
            if (!box_shown && !refusal_text.empty() && code == 0) {
                std::fprintf(stderr, "%s\n", refusal_text.c_str());
                std::fflush(stderr);
            }
        }
    }
    // the game's teardown (OnDestroy as its code unloads) ran with the host's end, after the report
    if (const scripting::ScriptFaults faults = scripting::script_faults(); faults.count > faults_reported) {
        if (code == 0) code = kFaultExitCode;
        if (report != nullptr) {
            constexpr std::string_view kMore = " more faults of game code";
            std::erase_if(report->issues, [&](const std::string& i) { return i.ends_with(kMore); });
            for (std::size_t i = static_cast<std::size_t>(std::min<std::uint64_t>(faults_reported, faults.first.size())); i < faults.first.size(); ++i) report->issues.push_back(faults.first[i]);
            if (faults.count > faults.first.size()) report->issues.push_back(std::to_string(faults.count - faults.first.size()) + std::string(kMore));
        }
        core::emit(core::Severity::Info, "player", std::to_string(faults.count - faults_reported) + " faults of game code in its teardown: the run ends with exit code " + std::to_string(code));
    }
    // every diagnostic from Warning up is an issue; one at or above the fail level turns a clean end into exit code 6
    if (report != nullptr) {
        issues.append_to(report->issues);
        report->warnings = issues.warnings();
        report->errors = issues.errors();
    }
    if (code == 0 && issues.reaches(fail_on)) {
        code = kUncleanExitCode;
        core::emit(core::Severity::Info, "player", std::to_string(issues.warnings()) + " warnings and " + std::to_string(issues.errors()) + " errors at the fail level " + std::string(fail_on_name(fail_on)) + ": the run ends with exit code " + std::to_string(code));
    }
    if (java_code != 0 && code == 0) code = 1;  // --java-report continue: the game ran, the report's miss still fails the run
    if (tts_code != 0 && code == 0) code = 1;  // --tts-report continue as --java-report continue
    if (unexpected_exit(code, game_quit) && windowed && external_bench == nullptr && out_error.empty() && pending_fatal().code < 0)
        code = fatal_stop("the game ended unexpectedly", "Restart the game. Starte das Spiel neu.", code, interactive);
    if (report != nullptr) report->exit_code = code;
    if (own_jobs) jobs::stop();
    return code;
}

void detail::end_census(int code) noexcept {
    std::fflush(stdout);
    std::fflush(stderr);
    assets::DerivationCache::remove_process_hold_files();
    scripting::clr_forget_runtime_files();
    platform::progress_done(code);
    platform::exit_now(code);
}

#if !defined(__ANDROID__)
namespace {
// stderr, and the debugger's output for a Windows player, which has no console unless --console asks for one
void stderr_sink(const core::Diagnostic& d, void*) {
    if (d.severity < core::Severity::Warning) return;
    std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
#if defined(_WIN32)
    platform::debugger_output(std::string(d.subsystem) + ": " + std::string(d.message));
#endif
}

bool console_asked(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--") return false;
        if (a == "--console") return true;
    }
    return false;
}
}  // namespace
#endif

bool accepts_intent_arguments(std::string_view trusted_manifest_key) { return trusted_manifest_key == build::SigningKey::development().public_hex(); }

int main_entry(int argc, char** argv, std::string_view static_name, JageModuleEntryFn entry, JageModuleExitFn exit, JageStartGateFn start_gate) {
    platform::quiet_system_error_boxes(platform::CrashReports::Keep);
    startup::mark("main");
#if !defined(__ANDROID__)
    if (console_asked(argc, argv)) (void)platform::attach_console();
    core::set_diagnostic_sink(&stderr_sink, nullptr);  // Android's platform layer has put logcat there
#endif
    bool json_requested = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--") break;
        if (arg == "--json") json_requested = true;
#if defined(JAGE_PLAYER_RENDER_TWINS)
        if (arg == "--video-probe" && accepts_intent_arguments(build::trusted_manifest_key())) {
            const auto layout = build::player_layout_directory(platform::executable_directory());
            const auto result = jage::video::verify(platform::join(layout, "60.mp4"), jage::video::Verify::Device);
            core::emit(result.held ? core::Severity::Info : core::Severity::Error, "video", result.figures);
            return result.held ? 0 : 1;
        }
#endif
        if (arg == "--help" || arg == "-h") {
            std::fputs(detail::built_player_usage().c_str(), stdout);
            std::fflush(stdout);
            return 0;
        }
        if (arg == "--determinism-probe") {
            const DeterminismProbeReport rep = run_determinism_probe();
            for (const DeterminismProbeEntry& e : rep.entries) {
                if (e.ok) std::printf("determinism: %s hash %s\n", e.group.c_str(), ecs::hash_text(e.hash).c_str());
                else core::emit(core::Severity::Error, "player", "determinism: " + e.group + " FAILED (" + e.error + ")");
            }
            std::fflush(stdout);
            return rep.ok ? 0 : 1;
        }
    }
    // a <Name>.scr started with Windows' words: the settings dialog ends here, a full or preview run reads no player option
    screensaver::Request saver;
    screensaver::Settings saver_settings;
    if (int saver_exit = 0; screensaver::start(argc, argv, saver, saver_settings, saver_exit)) return saver_exit;
    const bool saver_run = saver.mode == screensaver::Mode::Full || saver.mode == screensaver::Mode::Preview;
    if (!saver_run) screensaver::mark_application(argc, argv);
    char* program_only[] = {argv[0], nullptr};
    Options o;
    std::string error;
    const bool options_read = built_player_options(saver_run ? 1 : argc, saver_run ? program_only : argv, o, error);
    if (options_read && saver_run) screensaver::apply(saver, saver_settings, o);
    startup::mark("options");
    // one read of the manifest for the console's line and for the start, which takes it (manual 26, "Startup")
    o.manifest_read = std::make_shared<build::ManifestText>();
    if (!o.manifest.empty()) build::read_manifest_text(o.manifest, *o.manifest_read);
    // every console of a built player starts with what it runs
    if (!(options_read ? o.json : json_requested)) {
        std::printf("%s\n", detail::identity_line(core::build_commit(), o.manifest_read->parsed ? &o.manifest_read->head : nullptr).c_str());
        print_modules();
    }
    const bool notes = !o.json && (o.frame_summary || o.pacing_trace != 0);
    if (notes) for (const std::string& line : platform::take_console_notes()) std::printf("%s\n", line.c_str());
    std::fflush(stdout);
    if (!options_read) {
        (void)platform::claim_role_folder(bundle_log_base());
        std::vector<std::string_view> args;
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        std::string early_log = o.log_file;
        if (early_log.empty()) {
            for (std::size_t i = 0; i + 1 < args.size(); ++i) {
                if (args[i] == "--") break;
                if (args[i] == "--log" && !args[i + 1].empty()) { early_log = platform::absolute_path(args[i + 1]); break; }
            }
        }
        if (std::string refusal; !early_log.empty() && !log_override_usable(early_log, refusal)) {
            core::emit(core::Severity::Error, "player", refusal);
            early_log.clear();
        }
        const LogScope log(nullptr, false, false, early_log);  // the box names the log: the message is in it
        // a layout that does not read still gives the report it was asked for
        for (std::size_t i = 0; i + 1 < args.size(); ++i) {
            if (args[i] == "--") break;
            if (args[i] == "--platform-report") { emit_platform_report(); break; }
        }
        // check --offscreen, --headless, --server and the build's server role before deciding on a modal box (manual 28)
        if (!o.manifest_read->parsed) build::read_manifest_text(platform::join(build::player_layout_directory(platform::executable_directory()), "manifest.json"), *o.manifest_read);
        return fatal_exit("the player is not set up", error, 2, detail::interactive_argv(args, &o, o.manifest_read->parsed ? &o.manifest_read->head : nullptr));
    }
    if (entry != nullptr) {
        o.static_name = std::string(static_name);
        o.static_entry = entry;
        o.static_exit = exit;
        o.static_start_gate = start_gate;
        // GC environment-only knobs reach NativeAOT through the environment, set before the job pool starts
        const scripting::GcProfile* gc = o.gc_profile.empty() ? &scripting::default_gc_profile() : scripting::find_gc_profile(o.gc_profile);
        if (gc != nullptr) (void)scripting::apply_gc_environment(*gc);
    }
    scripting::set_clr_diagnostics(o.debug);
    o.ends_process = o.shader_census;
    Report r;
    const int code = run(o, &r);
    if (o.json) {
        platform::set_pacing_trace(0);
        std::printf("%s\n", core::json::write(detail::report_json(r)).c_str());
        if (o.ends_process) detail::end_census(code);
        std::fflush(stdout);
        return code;
    }
    if (o.platform_report == "exit") std::printf("platform report, exit %d\n", code);
    else if (o.java_report == "exit") std::printf("java report, exit %d\n", code);
    else if (o.tts_report == "exit") std::printf("tts report, exit %d\n", code);
    else std::printf("played %llu frames on %s at %ux%u, %llu steps, world %s, exit %d\n", static_cast<unsigned long long>(r.frames), r.backend.c_str(), r.width, r.height,
                     static_cast<unsigned long long>(r.steps), ecs::hash_text(r.world_hash).c_str(), code);
    if (o.platform_report != "exit" && !r.gpu_pause_line.empty()) std::printf("%s\n", r.gpu_pause_line.c_str());
    if (o.platform_report != "exit" && !r.long_frames.is_null()) std::printf("%s\n", r.long_frames.find("verdict")->as_string().c_str());
    if (r.async_loads) std::printf("loads: as in play\n");
    if (o.platform_report != "exit" && !r.frame_summary_line.empty()) std::printf("%s\n", r.frame_summary_line.c_str());
    if (o.platform_report != "exit" && o.frame_summary && r.streaming.active) std::printf("streamed world %s: %s\n", r.streaming.world.c_str(), r.streaming.summary().c_str());
    if (o.platform_report != "exit" && !r.frame_rate_line.empty()) std::printf("%s\n", r.frame_rate_line.c_str());
    if (o.platform_report != "exit" && !r.pass_summary_lines.empty()) std::printf("%s", r.pass_summary_lines.c_str());
    if (notes) for (const std::string& line : platform::take_console_notes()) std::printf("%s\n", line.c_str());
    for (const std::string& line : platform::pacing_trace_lines()) std::printf("%s\n", line.c_str());
    platform::set_pacing_trace(0);
    if (o.validation) std::printf("validation: the layer on %u devices, %llu messages\n", r.validation_devices, static_cast<unsigned long long>(r.validation_messages));
    if (o.ends_process) detail::end_census(code);
    std::fflush(stdout);  // the C runtime's flush when a Windows process ends is lost now and then
    return code;
}

}  // namespace jage::player
