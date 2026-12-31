#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/recent_lines.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/stat.h>
#endif

namespace p = jage::platform;
namespace c = jage::core;

int stl_child(std::string_view type, std::string_view index);

namespace {

bool require(bool ok, std::string_view what, std::source_location where = std::source_location::current()) {
    jage::test::check(ok, what, where);
    return ok;
}
#define REPORT_REQUIRE(expr) \
    if (!require(static_cast<bool>(expr), #expr)) return

p::CrashReportStart start_of(std::string folder, p::CrashRole role, std::string command) {
    return {std::move(folder), role, std::move(command), "-", "0.9.1-dev+0123abcd", std::string(c::build_platform()), "/opt/jage-test"};
}

bool child(std::string_view mode, const std::string& folder, p::ProcessResult& r) {
    const std::string self = p::executable_path();
    const std::string_view args[] = {"crash-report-child", mode, folder};
    return p::run_process(p::ProgramClass::Engine, self, args, r);
}

volatile int g_deepest = 1 << 30;
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
int deeper(int n) {
    volatile char pad[2048];
    pad[0] = static_cast<char>(n);
    if (n > g_deepest) return 0;
    return deeper(n + 1) + pad[0];
}

// ended by the fault itself, not by an exit of the handler's own
bool faulted(const p::ProcessResult& r) {
#if defined(_WIN32)
    return static_cast<std::uint32_t>(r.exit_code) == 0xC0000005u;
#else
    return r.signal == SIGSEGV || r.signal == SIGBUS;
#endif
}

constexpr std::string_view kValid = "jage-crash 2\nrole editor\ncommand -\nbuild -\nengine 0.9.1\nplatform macos\nproject Moon Base\nprocess 41 1700000000000\ntime 1700000100\nreason fault\n"
                                    "signal 11 SIGSEGV\ncode 1\naddress 0x10\nthread 7 main\nmemory 4096 8192\nlog-left-out 3\nmodule 0 jage 0a0b\nframe 0 0x40\nframe -1 0x7f00\n"
                                    "log 1500 warning renderer two words\nlog 0 info core \nend\n";

}  // namespace

#if !defined(_WIN32)
// a fault with the stack lost: the unwinder that starts from here may fault itself
[[noreturn]] void fault_without_a_stack() {
#if defined(__aarch64__)
    asm volatile("mov x9, #64\n mov x29, x9\n mov sp, x9\n str xzr, [x9]" ::: "memory");
#elif defined(__x86_64__)
    asm volatile("movq $64, %%rsp\n movq $64, %%rbp\n movq $0, 64" ::: "memory");
#endif
    std::abort();
}
#endif

// crash-report-child <mode> <folder>: reports into <folder>/deep/crashes and fails as <mode> says
int crash_report_child(std::string_view mode, std::string_view folder) {
#if defined(_WIN32)
    p::quiet_system_error_boxes(p::CrashReports::Off);
#else
    const struct rlimit none{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &none);
#endif
    const std::string reports = p::join(folder, "deep/crashes"), project = p::join(folder, "Moon Base");
    if (mode.starts_with("held")) {  // a run in front of a person, and the way it ends
        p::set_crash_project(project);
#if !defined(_WIN32)
        (void)std::signal(SIGHUP, SIG_DFL);  // a test run under nohup passes it on as ignored
#endif
        if (mode == "held_fault" && !p::install_crash_report(start_of(reports, p::CrashRole::Editor, "-"))) return 3;
        if (!p::hold_crash_run(start_of(reports, p::CrashRole::Editor, "-"))) return 4;
        if (mode == "held_exit") std::exit(0);
        if (mode == "held_exit_now") p::exit_now(0);
        if (mode == "held_fault") p::deliberate_native_fault();
#if defined(_WIN32)
        if (mode == "held_stopped") (void)::TerminateProcess(::GetCurrentProcess(), 9);
#else
        if (mode == "held_terminated") (void)::raise(SIGTERM);
        if (mode == "held_hangup") (void)::raise(SIGHUP);
        if (mode == "held_stopped") (void)::raise(SIGKILL);
#endif
        return 0;
    }
    if (mode == "start") {  // one of several starts at once
        std::printf("%zu\n", p::report_ended_runs(reports));
        return 0;
    }
#if defined(__linux__)
    if (mode == "chained")  // the handler that was there first fails itself; macOS runs a fault under a blocked signal for ever, with this report or without
        for (const int sig : {SIGSEGV, SIGBUS}) (void)std::signal(sig, [](int) { p::deliberate_native_fault(); });
#endif
    if (!p::install_crash_report(start_of(reports, p::CrashRole::Command, "play"))) return 3;
    if (mode == "command") std::abort();
    // the editor takes the capture over from the command that started it
    if (!p::install_crash_report(start_of(reports, p::CrashRole::Editor, "-"))) return 4;
    p::set_crash_project(project);
    c::emit(c::Severity::Info, "assets", "reads " + project + "/Assets/Rock.png");
    c::emit(c::Severity::Warning, "assets", "cannot read " + std::string(folder) + "/Other Client/plan.pdf");
    {
        const c::GameLineScope own;
        c::emit(c::Severity::Info, "renderer", "a line the game wrote");
    }
    if (mode == "server") {  // where servers have a record of their own
        if (!p::install_crash_capture(p::join(folder, "server"), {"b", "e", "x"})) return 5;
        if (p::install_crash_report(start_of(reports, p::CrashRole::Command, "play"))) return 6;
    }
    if (mode == "orderly") {
        p::remove_crash_capture();
        return 0;
    }
    if (mode == "overflow") {
        p::ThreadHandle t;
        if (!p::start_thread_with_stack(p::ThreadKind::Service, std::size_t{256} << 10, [](void*) { p::set_current_thread_name("jage-overflow"); (void)deeper(0); }, nullptr, t)) return 7;
        p::join_thread(t);
    }
    if (mode == "stl_check") (void)stl_child("vector", "4");
    if (mode == "at_once") {
        static std::atomic<int> ready{0};
        const auto fault = [] {
            for (ready.fetch_add(1); ready.load() < 4;) {}
            p::deliberate_native_fault();
        };
        std::thread threads[] = {std::thread(fault), std::thread(fault), std::thread(fault), std::thread(fault)};
        for (std::thread& t : threads) t.join();
    }
#if !defined(_WIN32)
    if (mode == "no_stack") fault_without_a_stack();
#endif
    p::deliberate_native_fault();
    return 0;
}

JAGE_TEST(crash_report, a_fault_in_the_editor_leaves_a_report_with_stack_memory_and_the_last_lines_and_ends_by_its_signal) {
    if (!p::crash_report_available()) {
        std::printf("crash_report: no report on this platform\n");
        return;
    }
    const jage::test::TempDir dir("crash-report");
    const std::string folder = dir.child("deep/crashes");
    p::ProcessResult r;
    REPORT_REQUIRE(child("fault", std::string(dir.path()), r));
    JAGE_CHECK(faulted(r));
    const std::vector<std::string> found = p::crash_reports(folder);
    REPORT_REQUIRE(found.size() == 1);
    JAGE_CHECK(found[0].ends_with(p::kCrashReportNew) && found[0].find("Z-editor-") != std::string::npos);
    std::vector<p::FileInfo> all;
    JAGE_CHECK(p::list_directory(folder, all) && all.size() == 1);
#if !defined(_WIN32)
    struct stat st{};
    JAGE_CHECK(::stat(found[0].c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
    p::CrashReport c;
    REPORT_REQUIRE(p::read_crash_report(found[0], c));
    JAGE_CHECK(c.role == "editor" && c.command.empty() && c.project == "Moon Base" && c.build.empty() && c.engine == "0.9.1-dev+0123abcd" && c.platform == jage::core::build_platform());
    JAGE_CHECK(c.reason == "fault" && (c.signal == "SIGSEGV" || c.signal == "SIGBUS") && c.address == 16);
    JAGE_CHECK(c.process != 0 && c.process_start_ms > 1'700'000'000'000 && c.time >= c.process_start_ms / 1000);
    JAGE_CHECK(c.memory_free > (1u << 20) && c.memory_used > (1u << 18));
    REPORT_REQUIRE(c.frames.size() >= 3 && !c.modules.empty() && c.frames[0].module == 0);
    JAGE_CHECK(c.modules[0].name == p::file_name(p::executable_path()) && !c.modules[0].id.empty());
    REPORT_REQUIRE(c.lines.size() == 2 && c.lines_left_out == 1);
    JAGE_CHECK(c.lines[0].severity == "info" && c.lines[0].subsystem == "assets" && c.lines[0].text == "reads <project>/Assets/Rock.png");
    JAGE_CHECK(c.lines[1].severity == "warning" && c.lines[1].text == "cannot read <path>/plan.pdf" && c.lines[0].age_ms >= c.lines[1].age_ms);
    // read as often as asked, and nothing of this person or another folder in the whole file
    std::string text;
    REPORT_REQUIRE(p::read_text(found[0], text));
    JAGE_CHECK(text.find(dir.path()) == std::string::npos && text.find("Other Client") == std::string::npos && text.find("the game wrote") == std::string::npos);
}

JAGE_TEST(crash_report, a_command_that_aborts_names_itself_and_an_orderly_end_leaves_nothing) {
    if (!p::crash_report_available()) return;
    const jage::test::TempDir dir("crash-report-command");
    const std::string folder = dir.child("deep/crashes");
    p::ProcessResult r;
    REPORT_REQUIRE(child("orderly", std::string(dir.path()), r));
    JAGE_CHECK(r.exit_code == 0 && r.signal == 0 && !p::exists(dir.child("deep")));
    REPORT_REQUIRE(child("command", std::string(dir.path()), r));
    JAGE_CHECK(r.signal != 0 || r.exit_code != 0);
    const std::vector<std::string> found = p::crash_reports(folder);
    REPORT_REQUIRE(found.size() == 1);
    p::CrashReport c;
    REPORT_REQUIRE(p::read_crash_report(found[0], c));
    JAGE_CHECK(c.role == "command" && c.command == "play" && c.project.empty() && c.reason == "abort" && c.signal == "SIGABRT" && c.lines.empty());
}

// a thread out of stack still gets its report, and so does the library's own check, whose ending no Windows handler sees
JAGE_TEST(crash_report, a_stack_overflow_and_a_failed_library_check_are_reported_with_the_code_that_ran) {
    if (!p::crash_report_available()) return;
    const jage::test::TempDir dir("crash-report-overflow");
    p::ProcessResult r;
    p::CrashReport c;
    REPORT_REQUIRE(child("overflow", std::string(dir.path()), r));
    std::vector<std::string> found = p::crash_reports(dir.child("deep/crashes"));
    REPORT_REQUIRE(found.size() == 1 && p::read_crash_report(found[0], c));
    JAGE_CHECK(c.thread.starts_with("jage-overflow") && c.signal != "SIGABRT" && c.frames.size() > 32 && c.lines.size() == 2);
    REPORT_REQUIRE(p::remove_file(found[0]));
#if defined(JAGE_STL_CHECKED)
    REPORT_REQUIRE(child("stl_check", std::string(dir.path()), r));
    found = p::crash_reports(dir.child("deep/crashes"));
    REPORT_REQUIRE(found.size() == 1 && p::read_crash_report(found[0], c));
    p::CrashModule here;
    std::uint64_t at = 0;
    REPORT_REQUIRE(p::crash_module_of(reinterpret_cast<const void*>(&stl_child), here, at));
    bool caller = false;
    for (const p::CrashFrame& f : c.frames) caller = caller || (f.module >= 0 && c.modules[static_cast<std::size_t>(f.module)].id == here.id && f.offset > at && f.offset < at + 4096);
    JAGE_CHECK(caller);
#if defined(_WIN32)
    JAGE_CHECK(!c.lines.empty() && c.lines.back().severity == "fatal" && !c.lines.back().text.empty());
#endif
#endif
}

// a second failure on the way: on another thread, in the handler that was there before, in the unwinder
JAGE_TEST(crash_report, a_second_fault_while_the_first_is_written_costs_no_report) {
    if (!p::crash_report_available()) return;
#if defined(_WIN32)
    const std::string_view modes[] = {"at_once"};
#elif defined(__linux__)
    const std::string_view modes[] = {"at_once", "no_stack", "chained"};
#else
    const std::string_view modes[] = {"at_once", "no_stack"};
#endif
    for (const std::string_view mode : modes) {
        const jage::test::TempDir dir("crash-report-second");
        p::ProcessResult r;
        p::CrashReport c;
        REPORT_REQUIRE(child(mode, std::string(dir.path()), r));
        const std::vector<std::string> found = p::crash_reports(dir.child("deep/crashes"));
        const bool one = found.size() == 1 && p::read_crash_report(found[0], c);
        if (!one) std::printf("%.*s: %zu reports\n", static_cast<int>(mode.size()), mode.data(), found.size());
        REPORT_REQUIRE(one);
        JAGE_CHECK(faulted(r) && c.reason == "fault" && !c.frames.empty() && (mode == "no_stack" || (c.address == 16 && c.lines.size() == 2)));
    }
}

// the record of a server is a contract other programs read: it replaces the report, and no report replaces it
JAGE_TEST(crash_report, a_server_capture_takes_over_and_writes_its_own_record_alone) {
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-report-server");
    p::ProcessResult r;
    REPORT_REQUIRE(child("server", std::string(dir.path()), r));
#if !defined(_WIN32)
    JAGE_CHECK(r.signal == SIGSEGV || r.signal == SIGBUS);
#endif
    std::string text;
    REPORT_REQUIRE(p::read_text(dir.child("server"), text));
    JAGE_CHECK(text.starts_with("jage-crash 1\nbuild b\nengine e\nplatform x\ntime ") && text.find("\nlog") == std::string::npos && text.find("\nmemory") == std::string::npos);
    p::CrashRecord c;
    JAGE_CHECK(p::take_crash_record(dir.child("server"), c) && c.address == 16);
    JAGE_CHECK(p::crash_reports(dir.child("deep/crashes")).empty());
}

std::vector<std::string> running(const std::string& folder) {
    std::vector<p::FileInfo> all;
    std::vector<std::string> names;
    (void)p::list_directory(folder, all);
    for (const p::FileInfo& e : all)
        if (e.name.ends_with(".running")) names.push_back(e.name);
    return names;
}

// stopped from outside, out of memory, power: no handler runs, and the next start in front of a person says so once
JAGE_TEST(crash_report, a_run_that_ends_without_an_end_is_reported_once_and_an_orderly_end_never) {
    const jage::test::TempDir dir("crash-report-held");
    const std::string folder = dir.child("deep/crashes");
    p::ProcessResult r;
    for (const std::string_view end : {"held_return", "held_exit", "held_exit_now", "held_terminated", "held_hangup"}) {
        REPORT_REQUIRE(child(end, std::string(dir.path()), r));
        JAGE_CHECK(p::is_directory(folder) && running(folder).empty() && p::report_ended_runs(folder) == 0);
    }
#if !defined(_WIN32)
    JAGE_CHECK(r.signal == SIGHUP);
#endif
    REPORT_REQUIRE(child("held_stopped", std::string(dir.path()), r));
    REPORT_REQUIRE(running(folder).size() == 1 && p::crash_reports(folder).empty());
    const p::CrashReportStart mine = start_of(folder, p::CrashRole::Editor, "-");
    REPORT_REQUIRE(p::report_ended_runs(folder) == 1 && running(folder).empty() && p::hold_crash_run(mine));
    const std::vector<std::string> found = p::crash_reports(folder);
    p::CrashReport c;
    REPORT_REQUIRE(found.size() == 1 && p::read_crash_report(found[0], c));
    JAGE_CHECK(found[0].ends_with(p::kCrashReportNew) && c.role == "editor" && c.reason == "unknown" && c.project == "Moon Base" && c.engine == "0.9.1-dev+0123abcd" && c.build.empty());
    JAGE_CHECK(c.process != 0 && c.process != p::current_process_id() && c.process_start_ms > 1'700'000'000'000 && c.time >= c.process_start_ms / 1000 && c.frames.empty() && c.lines.empty());
    // this run is held: another start beside it leaves it alone and ends its own only
    REPORT_REQUIRE(running(folder).size() == 1);
    REPORT_REQUIRE(child("held_return", std::string(dir.path()), r));
    JAGE_CHECK(running(folder).size() == 1 && p::crash_reports(folder).size() == 1);
    JAGE_CHECK(p::report_ended_runs(folder) == 0 && running(folder).size() == 1 && p::crash_reports(folder).size() == 1);
    p::end_crash_run();
    JAGE_CHECK(running(folder).empty());
    // a file whose text the end cut short still tells who it was
    REPORT_REQUIRE(p::write_text(p::join(folder, "game-77-1700000000000.running"), "jage-run 1\nrole ga"));
    REPORT_REQUIRE(p::write_text(p::join(folder, "game-78-1700000000000.running"), "") && p::set_modified_time(p::join(folder, "game-78-1700000000000.running"), p::wall_ns() - 3'600'000'000'000));
    REPORT_REQUIRE(p::write_text(p::join(folder, "game-79-1700000000000.running"), ""));  // a start beside this one has just made it anew
    REPORT_REQUIRE(p::report_ended_runs(folder) == 2);
    const std::vector<std::string> three = p::crash_reports(folder);
    REPORT_REQUIRE(three.size() == 3);
    int games = 0;
    for (const std::string& path : three) games += p::read_crash_report(path, c) && c.role == "game" && (c.process == 77 || c.process == 78) && c.reason == "unknown" && c.project.empty() ? 1 : 0;
    JAGE_CHECK(games == 2 && running(folder).empty());
}

JAGE_TEST(crash_report, several_starts_at_once_tell_every_ended_run_once) {
    const jage::test::TempDir dir("crash-report-starts");
    const std::string folder = dir.child("deep/crashes"), self = p::executable_path();
    REPORT_REQUIRE(p::create_directories(folder));
    constexpr std::size_t runs = 120;
    for (std::size_t i = 0; i < runs; ++i) {
        const std::string file = p::join(folder, "game-" + std::to_string(1000 + i) + "-1700000000000.running");
        REPORT_REQUIRE(p::write_text(file, i % 2 == 0 ? "" : "jage-run 1\nrole ga") && p::set_modified_time(file, p::wall_ns() - 3'600'000'000'000));
    }
    const std::string root(dir.path());
    const std::string_view args[] = {"crash-report-child", "start", root};
    p::Process starts[3];
    for (p::Process& s : starts) REPORT_REQUIRE(s.start(p::ProgramClass::Engine, self, args));
    std::size_t told = p::report_ended_runs(folder);
    for (p::Process& s : starts) {
        std::string line;
        REPORT_REQUIRE(s.read_until(line, "\n", 60'000));
        told += static_cast<std::size_t>(std::strtoul(line.c_str(), nullptr, 10));
    }
    if (told != runs) std::printf("told %zu of %zu\n", told, runs);
    JAGE_CHECK(told == runs && p::crash_reports(folder).size() == runs && running(folder).empty());
}

JAGE_TEST(crash_report, a_crash_with_a_report_is_not_reported_again_as_an_unknown_end) {
    if (!p::crash_report_available()) return;
    const jage::test::TempDir dir("crash-report-held-fault");
    const std::string folder = dir.child("deep/crashes");
    p::ProcessResult r;
    REPORT_REQUIRE(child("held_fault", std::string(dir.path()), r));
    JAGE_CHECK(faulted(r) && running(folder).size() == 1);
    REPORT_REQUIRE(p::report_ended_runs(folder) == 1);
    const std::vector<std::string> found = p::crash_reports(folder);
    p::CrashReport c;
    REPORT_REQUIRE(found.size() == 1 && p::read_crash_report(found[0], c));
    JAGE_CHECK(c.reason == "fault" && !c.frames.empty() && running(folder).empty());
}

JAGE_TEST(crash_report, a_damaged_report_is_refused_and_the_newest_stay) {
    const jage::test::TempDir dir("crash-report-damaged");
    const std::string path = dir.child("20261224T073105Z-editor-41.new.txt");
    const std::string valid(kValid);
    p::CrashReport c;
    REPORT_REQUIRE(p::write_text(path, valid));
    REPORT_REQUIRE(p::read_crash_report(path, c));
    JAGE_CHECK(p::read_crash_report(path, c) && c.project == "Moon Base" && c.process == 41 && c.memory_free == 4096 && c.memory_used == 8192 && c.lines_left_out == 3);
    JAGE_CHECK(c.lines.size() == 2 && c.lines[0].age_ms == 1500 && c.lines[0].text == "two words" && c.lines[1].text.empty() && c.frames.size() == 2);
    const auto refused = [&](std::string text) {
        const bool gone = p::write_text(path, text) && !p::read_crash_report(path, c) && c.frames.empty();
        if (!gone) std::printf("read: %s\n", text.c_str());
        return gone;
    };
    const auto with = [&](std::string_view from, std::string_view to) {
        std::string text = valid;
        text.replace(text.find(from), from.size(), to);
        return text;
    };
    JAGE_CHECK(refused(valid.substr(0, valid.size() - 4)) && refused("") && refused(with("jage-crash 2", "jage-crash 3")) && refused(with("role editor", "role other")));
    JAGE_CHECK(refused(with("two words", "two \xFF words")) && refused(with("frame 0 0x40", "frame 4 0x40")) && refused(with("warning renderer", "warning ren/derer")) && refused(valid + "x\n") && refused(with("reason fault", "reason unknown")));

    const jage::test::TempDir many("crash-report-many");
    for (int i = 10; i < 34; ++i) JAGE_CHECK(p::write_text(many.child("20261224T0000" + std::to_string(i) + "Z-game-7.txt"), valid));
    JAGE_CHECK(p::write_text(many.child("notes.txt"), "mine") && p::write_text(many.child("20261225T000000Z-editor-9.new.txt"), valid) && p::write_text(many.child("20261223T000000Z-editor-8.txt"), valid));
    p::trim_crash_reports(many.path(), p::kCrashReportsKept);
    const std::vector<std::string> left = p::crash_reports(many.path());
    // of each role: the games' reports take the editor's older one no place
    JAGE_CHECK(left.size() == p::kCrashReportsKept + 2 && p::file_name(left.front()) == "20261225T000000Z-editor-9.new.txt" && p::file_name(left.back()) == "20261223T000000Z-editor-8.txt" && p::exists(many.child("notes.txt")));
}
