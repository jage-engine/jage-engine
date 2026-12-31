#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jage::platform {

// The process's own native crash record (manual 04, "Native crash records"): macOS arm64 and Linux; elsewhere nothing installs.
[[nodiscard]] bool crash_capture_available() noexcept;

struct CrashIdentity {
    std::string build, engine, platform;  // each [0-9A-Za-z._+-], at most 80 bytes
};

// Arms the handler for the fatal signals; a fault writes `path` once (mode 0600) and the process ends with its signal.
[[nodiscard]] bool install_crash_capture(std::string_view path, const CrashIdentity& identity);
// Disarms it: a handler a runtime chained above it forwards from then on.
void remove_crash_capture() noexcept;
[[nodiscard]] bool crash_capture_armed() noexcept;

struct CrashModule {
    std::string name, id;  // file name; Mach-O UUID or GNU build id in hex, empty when the module has none
};
struct CrashFrame {
    std::int32_t module = -1;  // index into modules; -1: offset is the absolute address
    std::uint64_t offset = 0;  // from the module's load address
};
struct CrashRecord {
    std::string build, engine, platform, signal, thread;
    std::int32_t number = 0, code = 0;
    std::uint64_t address = 0, thread_id = 0, time = 0;
    std::vector<CrashModule> modules;
    std::vector<CrashFrame> frames;
};

// Reads and removes the record at `path`; false without one or for a damaged one, which is removed as well (a link is never followed).
[[nodiscard]] bool take_crash_record(std::string_view path, CrashRecord& out);

// The record people read, of the editor, a game or a command (manual 04, "Crash reports"); the server's CrashRecord above is a contract of its own.
enum class CrashRole : std::uint8_t { Editor, Game, Command };
[[nodiscard]] std::string_view crash_role_name(CrashRole role) noexcept;
struct CrashReportStart {
    std::string folder;  // absolute; made when a report is written, never before
    CrashRole role = CrashRole::Command;
    std::string command, build, engine, platform;  // each [0-9A-Za-z._+-], at most 80 bytes; "-" for none
    std::string engine_folder;                     // named <engine> in the report's lines
};
// macOS and Linux as crash_capture_available, and Windows x64.
[[nodiscard]] bool crash_report_available() noexcept;
// Arms the handler and keeps the last diagnostics for it. A second call takes the capture over: the editor and the player do, after the command that started them.
[[nodiscard]] bool install_crash_report(const CrashReportStart& start);
// The start of one of the engine's own programs: its reports lie in engine_data_directory()/crashes.
[[nodiscard]] CrashReportStart engine_crash_start(CrashRole role, std::string_view command);
// The open project: the report has `name`, else its folder's, and its files read <project>/... in the lines. Empty: none.
void set_crash_project(std::string_view folder, std::string_view name = {});

// The run of an editor or a game in front of a person, held on disk until its orderly end (manual 04, "Ends no handler sees"). False: nothing is held.
[[nodiscard]] bool hold_crash_run(const CrashReportStart& start);
// The held runs of `folder` whose process is gone without an orderly end: each gets a report with the reason `unknown`, unless its crash wrote one.
[[nodiscard]] std::size_t report_ended_runs(std::string_view folder);
// Asked once a frame: true at most once a minute and after a change of the project; the caller then runs note_crash_run beside its frames.
[[nodiscard]] bool crash_run_note_due() noexcept;
// Writes the project, the memory and the time such a report has.
void note_crash_run();
// The orderly end. Exit, exit_now, SIGTERM, SIGINT, SIGHUP and on Windows the end of the session or the console do it themselves.
void end_crash_run() noexcept;

struct CrashLine {
    std::uint64_t age_ms = 0;  // before the end
    std::string severity, subsystem, text;
};
struct CrashReport {
    std::string role, command, project, build, engine, platform, reason, signal, thread;  // reason: fault, abort, or unknown with neither stack nor lines
    std::int32_t number = 0, code = 0;
    std::uint64_t process = 0, process_start_ms = 0;  // one process: the pair is given once
    std::uint64_t address = 0, thread_id = 0, time = 0, memory_free = 0, memory_used = 0, lines_left_out = 0;
    std::vector<CrashModule> modules;
    std::vector<CrashFrame> frames;
    std::vector<CrashLine> lines;  // oldest first
};
inline constexpr std::string_view kCrashReportNew = ".new.txt", kCrashReportSeen = ".txt";
// Reads a report and leaves it where it is; false for a damaged one and a link.
[[nodiscard]] bool read_crash_report(std::string_view path, CrashReport& out);
// The reports of `folder`, newest first, by their names alone.
[[nodiscard]] std::vector<std::string> crash_reports(std::string_view folder);
inline constexpr std::size_t kCrashReportsKept = 20;
// Removes all but the newest `keep` of each role, and what a write that never ended left.
void trim_crash_reports(std::string_view folder, std::size_t keep);

// The module of a code address as a record names it; false when no loaded module holds it.
[[nodiscard]] bool crash_module_of(const void* address, CrashModule& out, std::uint64_t& offset);
// A write through an invalid address on the calling thread, for the development fault switch and the tests.
void deliberate_native_fault() noexcept;

namespace detail {
// A platform thread's alternate signal stack while capture is on, so a stack overflow reaches the handler.
void crash_thread_started() noexcept;
void crash_thread_ending() noexcept;
// Windows: the name a report gives the thread; the other systems are asked for it.
void crash_thread_named(std::string_view name) noexcept;
}  // namespace detail

}  // namespace jage::platform
