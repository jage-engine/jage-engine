#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/platform_lacks.hpp"

#if defined(_WIN32)
#include <windows.h>
#elif !defined(JAGE_PLATFORM_LACKS_SIGNALS)
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "crash_writer.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

using namespace crash_detail;

constexpr std::string_view kRunning = ".running", kEnded = "ended\n";
constexpr std::int64_t kNoteNs = 60'000'000'000;

struct Run {
    FileLock file;
    CrashReport about;
    std::string path;
};

// never destroyed: the process's exit ends the run
Run& run() {
    static auto* r = new Run();
    return *r;
}
std::mutex& run_gate() {
    static auto* m = new std::mutex();
    return *m;
}

char g_path[1024];
std::atomic<bool> g_held{false}, g_note_due{false};
std::atomic<std::int64_t> g_noted_ns{0};

#if defined(_WIN32)

BOOL WINAPI on_console_end(DWORD) {
    end_crash_run();
    finish_logs();
    return FALSE;  // the next handler, or the system's own end
}
void watch_ends(bool on) {
    static bool watching = false;
    if (on != watching && ::SetConsoleCtrlHandler(&on_console_end, on ? TRUE : FALSE) != 0) watching = on;
}

#elif !defined(JAGE_PLATFORM_LACKS_SIGNALS)

constexpr int kEnds[] = {SIGTERM, SIGINT, SIGHUP};

void on_end(int number) {
    const int error = errno;
    if (g_held.load(std::memory_order_acquire)) (void)::unlink(g_path);
    finish_logs();
    (void)::signal(number, SIG_DFL);
    (void)::raise(number);  // blocked until this returns, then the end the signal always had
    errno = error;
}
// a signal somebody handles or ignores is left alone: its handler ends the program in an orderly way
void watch_ends(bool on) {
    for (const int number : kEnds) {
        struct sigaction now{};
        if (::sigaction(number, nullptr, &now) != 0 || (now.sa_flags & SA_SIGINFO) != 0) continue;
        if (now.sa_handler == (on ? SIG_DFL : &on_end)) (void)::signal(number, on ? &on_end : SIG_DFL);
    }
}

#else

void watch_ends(bool) {}

#endif

// Removes a file this process holds. Its last text tells whoever locks it before it is gone that nothing is left to report.
void let_go(FileLock& file, const std::string& path) {
    (void)file.write_note(kEnded);
#if defined(_WIN32)
    file.release();  // an open file without delete sharing cannot be removed
    (void)remove_file(path);
#else
    (void)remove_file(path);
    file.release();
#endif
}

void end(Run& r) {
    if (!g_held.exchange(false, std::memory_order_acq_rel)) return;
    watch_ends(false);
    let_go(r.file, r.path);
}

void write_note(Run& r) {
    g_note_due.store(false, std::memory_order_relaxed);
    g_noted_ns.store(monotonic_ns(), std::memory_order_relaxed);
    const Memory memory = memory_now();
    r.about.memory_free = memory.free;
    r.about.memory_used = memory.used;
    r.about.project = project_name();
    (void)r.file.write_note(run_text(r.about));
}

constexpr std::int64_t kYoungNs = 60'000'000'000;

// <role>-<process>-<start>.running
bool run_name(std::string_view name, CrashReport& out) {
    if (!name.ends_with(kRunning)) return false;
    name.remove_suffix(kRunning.size());
    const std::size_t second = name.rfind('-'), first = second == std::string_view::npos || second == 0 ? second : name.rfind('-', second - 1);
    if (first == std::string_view::npos || second == 0) return false;
    out.role = name.substr(0, first);
    return (out.role == "editor" || out.role == "game") && number(name.substr(first + 1, second - first - 1), out.process) && number(name.substr(second + 1), out.process_start_ms);
}

// the crash of that process has its report already
bool reported(const std::vector<std::string>& reports, const CrashReport& ended) {
    const std::string end = "-" + std::to_string(ended.process);
    for (const std::string& path : reports) {
        std::string_view name = path;
        name.remove_suffix(name.ends_with(kCrashReportNew) ? kCrashReportNew.size() : kCrashReportSeen.size());
        CrashReport c;
        if (name.ends_with(end) && read_crash_report(path, c) && c.process == ended.process && c.process_start_ms == ended.process_start_ms) return true;
    }
    return false;
}

}  // namespace

void crash_detail::note_due() noexcept { g_note_due.store(true, std::memory_order_relaxed); }

std::size_t report_ended_runs(std::string_view folder) {
    std::vector<FileInfo> entries;
    std::size_t count = 0;
    if (!list_directory(folder, entries)) return 0;
    std::vector<std::string> reports;
    bool listed = false;
    for (const FileInfo& e : entries) {
        CrashReport ended;
        if (e.directory || e.link || !run_name(e.name, ended)) continue;
        const std::string path = join(folder, e.name);
        FileLock file;
        std::string text;
        if (!file.acquire(path)) continue;  // held: that run goes on
        // only a file that was empty before lost its text to a power cut; a young one a start beside this one has just made anew
        FileInfo now;
        const std::int64_t age = wall_ns() - e.modified_ns;
        const bool same = stat(path, now) && now.modified_ns == e.modified_ns && !(age >= 0 && age < kYoungNs);
        if (FileLock::read_note(path, text) && text != kEnded && (!text.empty() || same)) {
            ++count;
            CrashReport noted;
            if (parse_run(text, noted) && noted.role == ended.role && noted.process == ended.process && noted.process_start_ms == ended.process_start_ms) ended = std::move(noted);
            ended.time = static_cast<std::uint64_t>(e.modified_ns / 1'000'000'000);
            if (!std::exchange(listed, true)) reports = crash_reports(folder);
            if (!reported(reports, ended)) {
                const std::string report = ended_text(ended);
                char name[128];
                Writer w{name, sizeof name};
                report_file_name(w, static_cast<std::int64_t>(ended.time), ended.role, ended.process);
                if (!create_private(join(folder, std::string_view(name, w.size)), {reinterpret_cast<const std::uint8_t*>(report.data()), report.size()}))
                    core::emit(core::Severity::Warning, "platform", "the report of a run that ended without an end of its own cannot be written into " + std::string(folder));
            }
        }
        let_go(file, path);
    }
    return count;
}

bool hold_crash_run(const CrashReportStart& start) {
    if (start.role == CrashRole::Command || !fits(start, sizeof g_path - 64)) return false;
    const std::lock_guard lock(run_gate());
    Run& r = run();
    end(r);
    if (!create_private_directories(start.folder) && !create_directories(start.folder)) return false;
    r.about = {};
    r.about.role = crash_role_name(start.role);
    r.about.command = start.command == "-" ? std::string() : start.command;
    r.about.build = start.build == "-" ? std::string() : start.build;
    r.about.engine = start.engine;
    r.about.platform = start.platform;
    r.about.process = current_process_id();
    r.about.process_start_ms = process_start_ms();
    r.path = join(start.folder, r.about.role + "-" + std::to_string(r.about.process) + "-" + std::to_string(r.about.process_start_ms) + std::string(kRunning));
    if (!r.file.acquire(r.path)) return false;
    std::memcpy(g_path, r.path.c_str(), r.path.size() + 1);
    write_note(r);
    static const bool exits = [] { add_exit_cleanup(&end_crash_run); return std::atexit(&end_crash_run) == 0; }();
    (void)exits;
    g_held.store(true, std::memory_order_release);
    watch_ends(true);
    return true;
}

bool crash_run_note_due() noexcept {
    if (!g_held.load(std::memory_order_acquire)) return false;
    const std::int64_t now = monotonic_ns();
    if (!g_note_due.exchange(false, std::memory_order_relaxed) && now - g_noted_ns.load(std::memory_order_relaxed) < kNoteNs) return false;
    g_noted_ns.store(now, std::memory_order_relaxed);
    return true;
}

void note_crash_run() {
    const std::lock_guard lock(run_gate());
    if (g_held.load(std::memory_order_relaxed)) write_note(run());
}

void end_crash_run() noexcept {
    const std::lock_guard lock(run_gate());
    end(run());
}

}  // namespace jage::platform
