// The log nobody waits for (manual 04, "Log files"): its order, a slow disk, every end of a process and a full disk.
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

#if !defined(_WIN32)
#include <sys/resource.h>
#endif

namespace p = jage::platform;
namespace c = jage::core;

namespace {

constexpr int kLines = 300;

// The writer stands in its write until `go`, at most five seconds.
struct SlowDisk {
    std::atomic<bool> go{false}, inside{false}, gave_up{false};
    SlowDisk() { p::detail::set_append_pause(&hold, this); }
    ~SlowDisk() { p::detail::set_append_pause(nullptr, nullptr); }
    SlowDisk(const SlowDisk&) = delete;
    SlowDisk& operator=(const SlowDisk&) = delete;
    static void hold(void* self, std::string_view) {
        auto& s = *static_cast<SlowDisk*>(self);
        s.inside.store(true);
        for (int i = 0; i < 1000 && !s.go.load() && !s.gave_up.load(); ++i) p::sleep_ns(5'000'000);
        if (!s.go.load()) s.gave_up.store(true);
    }
    void wait_inside() const { while (!inside.load()) p::sleep_ns(1'000'000); }
};

// A write takes a fifth of a second.
void late_write(void* inside, std::string_view) {
    static_cast<std::atomic<bool>*>(inside)->store(true);
    p::sleep_ns(200'000'000);
}

std::string line(int i) { return "[info] test: line " + std::to_string(i) + "\n"; }

std::string all_lines() {
    std::string text;
    for (int i = 0; i < kLines; ++i) text += line(i);
    return text;
}

std::string text_of(const std::string& path) {
    std::string text;
    (void)p::read_text(path, text);
    return text;
}

p::CrashReportStart start_of(std::string folder) {
    return {std::move(folder), p::CrashRole::Game, "play", "-", "0.9.1-dev", std::string(c::build_platform()), "/opt/jage-test"};
}

}  // namespace

// log-child <mode> <folder>: lines into <folder>/player.log on a slow disk, and the end <mode> names while the first write runs
int log_child(std::string_view mode, std::string_view folder) {
#if defined(_WIN32)
    p::quiet_system_error_boxes(p::CrashReports::Off);
#else
    const struct rlimit none{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &none);
#endif
    static p::LogFile& log = *new p::LogFile;  // as a run's own on the stack: no static object's end closes it
    if (!log.open(p::join(folder, "player.log"))) return 3;
#if !defined(_WIN32)
    if (mode == "full") {
        (void)std::signal(SIGXFSZ, SIG_IGN);
        struct rlimit size{};
        (void)::getrlimit(RLIMIT_FSIZE, &size);
        const struct rlimit little{40, size.rlim_max};
        log.add("[info] test: before\n");
        (void)log.finish(p::kLogEndNs);
        (void)::setrlimit(RLIMIT_FSIZE, &little);
        for (int i = 0; i < 5; ++i) log.add("[info] test: a line the disk has no room for\n");
        (void)log.finish(p::kLogEndNs);
        (void)::setrlimit(RLIMIT_FSIZE, &size);
        log.add("[info] test: after\n");
        log.close();
        return 0;
    }
#endif
    static std::atomic<bool> inside{false};
    p::detail::set_append_pause(&late_write, &inside);
    if (mode == "report" && !p::install_crash_report(start_of(p::join(folder, "crashes")))) return 4;
    if (mode == "terminated") {
#if !defined(_WIN32)
        (void)std::signal(SIGTERM, SIG_DFL);
#endif
        if (!p::hold_crash_run(start_of(p::join(folder, "crashes")))) return 5;
    }
    if (mode == "interrupted") {
        (void)std::signal(SIGINT, SIG_DFL);  // a test run in the background passes it on as ignored
        p::install_termination_handler();
    }
    log.add(line(0));
    while (!inside.load()) p::sleep_ns(1'000'000);
    for (int i = 1; i < kLines; ++i) log.add(line(i));
    if (mode == "exit") std::exit(0);
    if (mode == "exit_now") p::exit_now(0);
    if (mode == "fatal") std::abort();
    if (mode == "fault" || mode == "report") p::deliberate_native_fault();
    if (mode == "terminated") (void)std::raise(SIGTERM);
    if (mode == "interrupted") {
        (void)std::raise(SIGINT);
        (void)std::raise(SIGINT);
    }
#if !defined(_WIN32)
    if (mode == "killed") {
        (void)log.finish(p::kLogEndNs);
        log.add("[info] test: too late\n");
        (void)::raise(SIGKILL);
    }
#endif
    return 0;
}

JAGE_TEST(log_file, a_line_is_handed_over_while_the_disk_stands_and_the_lines_keep_their_order) {
    const jage::test::TempDir dir("log-order");
    const std::string path = p::join(dir.path(), "player.log");
    p::LogFile log;
    JAGE_CHECK(log.open(path));
    SlowDisk disk;
    const std::string longest(200'000, 'x');
    log.add("first\n");
    disk.wait_inside();
    log.add(longest + "\n");
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&log, t] { for (int i = 0; i < kLines; ++i) log.add(std::to_string(t) + " " + std::to_string(i) + "\n"); });
    for (std::thread& t : threads) t.join();
    JAGE_CHECK(!disk.gave_up.load() && text_of(path).empty());  // every line was taken while the first write stood
    disk.go.store(true);
    log.close();
    const std::string text = text_of(path);
    JAGE_CHECK(text.starts_with("first\n" + longest + "\n"));
    int next[4] = {};
    bool ordered = true;
    std::size_t at = 6 + longest.size() + 1;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        const int t = text[at] - '0';
        ordered = ordered && t >= 0 && t < 4 && text.substr(at + 2, end - at - 2) == std::to_string(next[t]++);
        if (!ordered) break;
        at = end + 1;
    }
    JAGE_CHECK(ordered && next[0] == kLines && next[1] == kLines && next[2] == kLines && next[3] == kLines);
}

JAGE_TEST(log_file, every_end_of_a_process_writes_the_lines_that_wait) {
    const bool sanitized = !c::build_sanitizer().empty();
    std::vector<std::string_view> modes{"return", "exit", "exit_now", "interrupted"};
    if (sanitized || p::crash_report_available()) modes.push_back("fault");
    if (!sanitized && p::crash_report_available()) for (const std::string_view m : {"report", "fatal"}) modes.push_back(m);  // a sanitizer leaves abort() to the system
#if !defined(_WIN32)
    modes.push_back("terminated");
#endif
    for (const std::string_view mode : modes) {
        const jage::test::TempDir dir("log-end");
        const std::string self = p::executable_path();
        const std::string_view args[] = {"log-child", mode, dir.path()};
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self, args, r));
        const bool orderly = mode == "return" || mode.starts_with("exit");
        const std::string text = text_of(p::join(dir.path(), "player.log"));
        std::printf("    %.*s: exit %d signal %d, %zu bytes of log\n", static_cast<int>(mode.size()), mode.data(), r.exit_code, r.signal, text.size());
        JAGE_CHECK(orderly == (r.exit_code == 0 && r.signal == 0));
        JAGE_CHECK(text == all_lines());
        if (mode == "report") JAGE_CHECK(p::crash_reports(p::join(dir.path(), "crashes")).size() == 1);
    }
}

#if !defined(_WIN32)
JAGE_TEST(log_file, a_killed_process_leaves_what_was_written_before_and_a_full_disk_is_told) {
    const jage::test::TempDir dir("log-killed");
    const std::string self = p::executable_path();
    const std::string path = p::join(dir.path(), "player.log");
    const std::string_view killed[] = {"log-child", "killed", dir.path()};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self, killed, r) && r.signal == SIGKILL);
    JAGE_CHECK(text_of(path).starts_with(all_lines()));
    JAGE_CHECK(p::remove_file(path));
    const std::string_view full[] = {"log-child", "full", dir.path()};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self, full, r) && r.exit_code == 0);
    const std::string text = text_of(path);
    JAGE_CHECK(text.starts_with("[info] test: before\n") && text.ends_with("\n[warning] log: 5 lines are missing here, the file took none of them\n[info] test: after\n"));
}
#endif

JAGE_TEST(log_file, a_log_that_does_not_open_takes_lines_and_keeps_none) {
    const jage::test::TempDir dir("log-refused");
    p::LogFile log;
    JAGE_CHECK(!log.open(dir.path()) && !log.is_open());
    log.add("lost\n");
    JAGE_CHECK(log.finish(0));
    const std::string path = p::join(dir.path(), "player.log");
    JAGE_CHECK(log.open(path));
    log.add("kept\n");
    log.close();
    JAGE_CHECK(text_of(path) == "kept\n");
}
