#include "jage/platform/entry.hpp"
#include "jage/test/start.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/registry.hpp"
#include "jage/core/start_refusal.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/memory.hpp"
#include "jage/platform/process.hpp"

namespace jage::test {
namespace {

struct Entry {
    std::string_view suite;
    std::string_view name;
    TestFn fn;
};

std::vector<Entry>& registry() {
    static std::vector<Entry> r;
    return r;
}

constexpr int kSkippedExit = 77;  // the SKIP_RETURN_CODE of the ctest entries
int g_failures = 0;
std::atomic<bool> g_skipped{false};
std::atomic<std::uint64_t> g_validation_messages{0}, g_validation_expected{0};
std::atomic<int> g_refusals_expected{0};  // the StartRefusalExpected objects alive
std::atomic<std::uint64_t> g_refused_starts{0}, g_expected_refusals{0};

void test_sink(const core::Diagnostic& d, void*) {
    static constexpr const char* names[] = {"trace", "info", "warning", "error", "fatal"};
    if (d.subsystem == "rhi" && (d.message.starts_with("vulkan validation:") || d.message.starts_with("d3d12 debug layer:"))) g_validation_messages.fetch_add(1, std::memory_order_relaxed);
    std::printf("    [%s] %.*s: %.*s\n", names[static_cast<int>(d.severity)],
                static_cast<int>(d.subsystem.size()), d.subsystem.data(),
                static_cast<int>(d.message.size()), d.message.data());
}

std::atomic<int> g_ended_children{0};

void print_stream(const char* title, std::string_view text) {
    std::printf("    --- %s ---\n%.*s%s", title, static_cast<int>(text.size()), text.data(), text.empty() || text.back() == '\n' ? "" : "\n");
}

void on_child_ended(std::string_view command, const platform::ProcessResult& out) {
    g_ended_children.fetch_add(1);
    std::string limit, stacks;
    (void)platform::get_env("JAGE_TEST_LIMIT_S", limit);
    std::printf("    FAIL a program still ran after %.1f s and was ended before the limit of its test (%s s): %.*s\n", static_cast<double>(out.ran_ms) / 1000.0, limit.c_str(),
                static_cast<int>(command.size()), command.data());
    print_stream("stdout so far", out.stdout_text);
    print_stream("stderr so far", out.stderr_text);
    if (!out.stacks_file.empty() && platform::read_text(out.stacks_file, stacks)) print_stream("its threads", stacks);
    if (!out.stacks_error.empty()) std::printf("    its stacks: %s\n", out.stacks_error.c_str());
    std::printf("    --- end ---\n");
    for (const std::string& file : {out.stacks_file, out.stacks_dump})
        if (!file.empty()) (void)platform::remove_file(file);
}

// JAGE_TEST_LIMIT_S is the TIMEOUT of the ctest entry (manual 01, "Test limits"): what a test starts ends a minute before it, or a quarter of a short limit
void limit_children() {
    std::string text;
    if (!platform::get_env("JAGE_TEST_LIMIT_S", text)) return;
    const std::int64_t seconds = std::strtoll(text.c_str(), nullptr, 10);
    if (seconds <= 0) return;
    const std::int64_t limit_ns = seconds * 1'000'000'000;
    platform::set_child_deadline(platform::process_start_ns() + limit_ns - std::min<std::int64_t>(60'000'000'000, limit_ns / 4),
                                 platform::join(platform::temp_directory(), "jage-child-stacks-" + std::to_string(platform::current_process_id()) + ".txt"), &on_child_ended);
}

void on_start_refused(core::StartKind kind, std::string_view why) noexcept {
    const bool device = kind == core::StartKind::GraphicsDevice;
    if (device && !graphics_device_declared()) return;  // a machine that declares none may lack one
    if (g_refusals_expected.load() != 0) {
        g_expected_refusals.fetch_add(1);
        return;
    }
    g_refused_starts.fetch_add(1);
    std::printf("    FAIL a %s did not start: %.*s\n", device ? "graphics device" : "renderer", static_cast<int>(why.size()), why.data());
}

}  // namespace

StartRefusalExpected::StartRefusalExpected(std::source_location where) : where_(where), before_(g_expected_refusals.load()) { g_refusals_expected.fetch_add(1); }

StartRefusalExpected::~StartRefusalExpected() {
    g_refusals_expected.fetch_sub(1);
    check(g_expected_refusals.load() != before_, "a start was refused while the test expected it", where_);
}

Registration::Registration(std::string_view suite, std::string_view name, TestFn fn) noexcept {
    registry().push_back(Entry{suite, name, fn});
}

void check(bool condition, std::string_view expression, std::source_location where) {
    if (condition) return;
    ++g_failures;
    std::printf("    FAIL %.*s at %s:%u\n", static_cast<int>(expression.size()), expression.data(),
                where.file_name(), where.line());
    // without its saved assets a test goes on into a crash far from the cause
    if (expression.starts_with("db.save()")) {
        std::printf("    -> stopped: this test needs its saved assets to go on, no later test ran\n");
        std::_Exit(1);
    }
}

namespace {
std::vector<std::string>& run_arguments() {
    static std::vector<std::string> args;
    return args;
}

bool names(std::string_view arg, std::string_view suite, std::string_view name) {
    return arg == suite || (arg.size() == suite.size() + 1 + name.size() && arg.starts_with(suite) && arg[suite.size()] == '.' && arg.ends_with(name));
}

}  // namespace

bool selected(std::string_view suite, std::string_view name) {
    const std::vector<std::string>& args = run_arguments();
    return args.empty() || std::any_of(args.begin(), args.end(), [&](const std::string& a) { return names(a, suite, name); });
}

namespace {
void child_stderr_sink(const core::Diagnostic& d, void*) {
    if (d.severity >= core::Severity::Warning) std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}

// A child whose main kept core's default sink, which prints Fatal alone, gets one that prints Warning and above on stderr.
void ensure_child_sink() noexcept {
    void* user = nullptr;
    const core::DiagnosticSink own = core::diagnostic_sink(&user);
    core::replace_diagnostic_sink(nullptr, nullptr);
    const core::DiagnosticSink fallback = core::diagnostic_sink();
    core::replace_diagnostic_sink(own == fallback ? &child_stderr_sink : own, own == fallback ? nullptr : user);
}
}  // namespace

int finish_child(int rc) {
    const bool flushed = std::fflush(stdout) == 0 && std::ferror(stdout) == 0;
    const int error = errno;
#if defined(_WIN32)
    const unsigned long os_error = static_cast<unsigned long>(_doserrno);
#endif
    if (flushed) return rc;
#if defined(_WIN32)
    const std::string why = "errno " + std::to_string(error) + ", system error " + std::to_string(os_error);
#else
    const std::string why = "errno " + std::to_string(error);
#endif
    ensure_child_sink();
    core::emit(core::Severity::Error, "test", "this child's stdout refused its output (" + why + ")");
    return rc;
}

// a test opens no native dialog unless the run declares windows: a dialog nobody answers holds the test until its timeout
namespace {
void quiet_dialogs() {
    std::string v;
    platform::set_native_dialogs(platform::get_env("JAGE_GUI_TESTS", v) && v == "1");
}
}  // namespace

void device_tools(const char* adb, const char* xcrun) {
    std::string v;
    if (!platform::get_env("JAGE_TEST_ADB", v)) (void)platform::set_env("JAGE_TEST_ADB", adb);
    if (!platform::get_env("JAGE_TEST_XCRUN", v)) (void)platform::set_env("JAGE_TEST_XCRUN", xcrun);
}

int run_command_child(std::string_view name, std::span<const std::string_view> args) {
    quiet_dialogs();
    const core::Command* command = core::find_command(name);
    return finish_child(command != nullptr ? command->fn(args) : 2);
}

namespace {
// JAGE_TEST_PART=<k>/<n>:<suite>,<suite>: every n-th test of each of these suites runs, the suite's name giving the part of its first test
struct CasePart {
    int part = 0, parts = 0;
    std::string suites;  // ",memory,floor,"
};

bool read_case_part(CasePart& out, std::string& value) {
    if (!platform::get_env("JAGE_TEST_PART", value) || value.empty()) return true;
    const std::size_t slash = value.find('/'), colon = value.find(':');
    if (slash == std::string::npos || colon == std::string::npos || colon < slash) return false;
    const auto number = [&](std::size_t from, std::size_t to, int& n) {
        const auto [end, error] = std::from_chars(value.data() + from, value.data() + to, n);
        return error == std::errc() && end == value.data() + to;
    };
    out.suites = "," + value.substr(colon + 1) + ",";
    return number(0, slash, out.part) && number(slash + 1, colon, out.parts) && out.part >= 1 && out.part <= out.parts && out.suites.find(",,") == std::string::npos;
}
}  // namespace

int run(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    platform::quiet_system_error_boxes(platform::CrashReports::Off);
    quiet_dialogs();
    // unbuffered: a hanging test leaves its name and its last lines in the log
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // the schema's read check runs in every test and in the processes a test starts
    (void)platform::set_env("JAGE_SCHEMA_READ_CHECK", "1");
    device_tools("none", "none");
    install_sink();
    core::set_start_refusal_listener(&on_start_refused);
    limit_children();
    for (int i = 1; i < argc; ++i) run_arguments().emplace_back(argv[i]);
    CasePart cut;
    if (std::string value; !read_case_part(cut, value)) {
        std::printf("    FAIL JAGE_TEST_PART is \"%s\", not <k>/<n>:<suite>,<suite>\n", value.c_str());
        return 1;
    }
    std::vector<std::pair<std::string_view, int>> cut_seen;
    int ran = 0, skipped = 0, other_parts = 0;
    // an argument names a suite, or one test as <suite>.<name>
    std::vector<bool> matched(static_cast<std::size_t>(argc > 0 ? argc : 1), false);
    for (const Entry& e : registry()) {
        bool selected = argc < 2, alone = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg = argv[i];
            const bool hit = names(arg, e.suite, e.name);
            if (hit) matched[static_cast<std::size_t>(i)] = true;
            selected = selected || hit;
            alone = alone || (hit && arg != e.suite);
        }
        if (!selected) continue;
        if (!alone && cut.parts != 0 && cut.suites.find("," + std::string(e.suite) + ",") != std::string::npos) {
            auto seen = std::find_if(cut_seen.begin(), cut_seen.end(), [&](const auto& s) { return s.first == e.suite; });
            // else every suite with fewer tests than parts would run in the first parts
            if (seen == cut_seen.end()) seen = cut_seen.insert(cut_seen.end(), {e.suite, static_cast<int>(core::fnv1a64(e.suite) % static_cast<std::uint64_t>(cut.parts))});
            if (seen->second++ % cut.parts != cut.part - 1) {
                ++other_parts;
                continue;
            }
        }
        const int before = g_failures;
        const std::uint64_t messages = g_validation_messages.load(), expected = g_validation_expected.load(), short_pushes = core::short_pushes();
        std::printf("  %.*s.%.*s\n", static_cast<int>(e.suite.size()), e.suite.data(),
                    static_cast<int>(e.name.size()), e.name.data());
        g_skipped = false;
        e.fn();
        ++ran;
        platform::release_free_heap();  // else a suite holds what its largest tests freed until it ends
        if (g_refused_starts.exchange(0) != 0) ++g_failures;  // each printed its line when it happened
        if (g_ended_children.exchange(0) != 0) ++g_failures;
        const std::uint64_t seen = g_validation_messages.load() - messages;
        if (seen != 0 && g_validation_expected.load() == expected) {
            ++g_failures;
            std::printf("    FAIL %llu validation messages during the test\n", static_cast<unsigned long long>(seen));
        }
        const std::uint64_t pushes = core::short_pushes() - short_pushes;
        if (pushes != 0 && g_validation_expected.load() == expected) {
            ++g_failures;
            std::printf("    FAIL %llu pushes shorter than their pipeline's push block during the test\n", static_cast<unsigned long long>(pushes));
        }
        if (g_failures != before) std::printf("    -> failed\n");
        else if (g_skipped) ++skipped;
    }
    // only a <suite>.<name> of one of this executable's suites fails unmatched: a path or another argument is the main's business
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const std::size_t dot = arg.find('.');
        if (matched[static_cast<std::size_t>(i)] || dot == std::string_view::npos) continue;
        const std::string_view suite = arg.substr(0, dot);
        if (std::none_of(registry().begin(), registry().end(), [suite](const Entry& e) { return e.suite == suite; })) continue;
        ++g_failures;
        std::printf("    FAIL no test named %s\n", argv[i]);
    }
    if (const std::size_t problems = core::registry_problems(); problems != 0) {
        ++g_failures;
        std::printf("    FAIL %zu registry problems\n", problems);
    }
    if (other_parts != 0) std::printf("part %d of %d: %d tests belong to the other parts\n", cut.part, cut.parts, other_parts);
    std::printf("%d tests, %d failures, %d skipped\n", ran, g_failures, skipped);
    if (ran + other_parts == 0 || g_failures != 0) return 1;
    return ran != 0 && skipped == ran ? kSkippedExit : 0;
}

void install_sink() noexcept { core::set_diagnostic_sink(&test_sink, nullptr); }

ValidationMessagesExpected::ValidationMessagesExpected() noexcept { g_validation_expected.fetch_add(1); }
std::uint64_t validation_messages_seen() noexcept { return g_validation_messages.load(); }

bool timing_asserted() { return core::timing_asserted(); }

bool sanitized() {
#if defined(JAGE_SANITIZED)
    return true;
#else
    return false;
#endif
}

namespace {
bool native_devices_hidden() {
    std::string v;
    return platform::get_env("JAGE_RHI_NO_NATIVE_DEVICE", v) && v == "1";
}
} // namespace

bool vulkan_required() {
    std::string v;
    return !native_devices_hidden() && platform::get_env("JAGE_REQUIRE_VULKAN", v) && !v.empty() && v != "0";
}

bool graphics_device_declared() {
    if (native_devices_hidden()) return false;
#if defined(__APPLE__) || defined(_WIN32)
    return true;
#else
    return vulkan_required();
#endif
}

bool require_graphics_device(bool available, std::string_view what, std::source_location where) {
    if (available) return true;
    if (graphics_device_declared()) {
        std::printf("    a graphics device is declared on this machine and none was made\n");
        check(false, "a graphics device is declared on this machine and none was made", where);
    } else {
        std::printf("    no graphics device: %.*s is not checked\n", static_cast<int>(what.size()), what.data());
    }
    return false;
}

void skip(std::string_view why) {
    if (!g_skipped.exchange(true)) std::printf("    skipped: %.*s\n", static_cast<int>(why.size()), why.data());
}

bool csharp_declared() {
    std::string v;
    if (platform::get_env("JAGE_REQUIRE_CSHARP", v) && !v.empty()) return v != "0";
#if defined(JAGE_TEST_CSHARP)
    return platform::get_env("CI", v) && !v.empty() && v != "0" && v != "false";
#else
    return false;
#endif
}

bool require_csharp(bool available, std::string_view why, std::source_location where) {
    if (available) return true;
    const std::string line = "no C#: " + std::string(why);
    if (csharp_declared()) check(false, line, where);
    else skip(line);
    return false;
}

bool windows_allowed() {
    std::string v;
    const bool allowed = platform::get_env("JAGE_GUI_TESTS", v) && v == "1";
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        std::printf(allowed ? "windows: JAGE_GUI_TESTS=1 declares that this run may open windows\n"
                            : "windows: offscreen, no window opens: JAGE_GUI_TESTS is not 1 (only the GUI job sets it)\n");
    return allowed;
}

TempDir::TempDir(std::string_view tag, bool create_now) : dir_(tag, create_now, "jage-t-", false) {}

TempDir::~TempDir() {
    std::string keep;
    if (!dir_.path().empty() && platform::exists(dir_.path()) && platform::get_env("JAGE_KEEP_TEST_TEMP", keep) && keep == "1")
        std::printf("    kept temp dir: %s\n", dir_.path().c_str());
}

bool run_process(std::string_view program, std::span<const std::string_view> args, platform::ProcessResult& out,
                 int expected_exit, std::string_view working_directory) {
    const bool started = platform::run_process(platform::ProgramClass::Engine, program, args, out, working_directory);
    const double peak_mib = static_cast<double>(out.peak_resident_bytes) / (1024.0 * 1024.0);
    if (out.timed_out) return false;  // on_child_ended printed it
    if (started && out.exit_code == expected_exit) return true;
    std::string command(program);
    for (const std::string_view a : args) {
        command += ' ';
        command += a;
    }
    if (!started) {
        std::printf("    command did not start: %s\n", command.c_str());
        std::fflush(stdout);
        return false;
    }
    if (out.signal != 0) {
        std::printf("    command exited %d (killed by signal %d, peak RSS %.1f MiB, %lld ms), expected %d: %s\n",
                    out.exit_code, out.signal, peak_mib, static_cast<long long>(out.ran_ms), expected_exit, command.c_str());
    } else {
        std::printf("    command exited %d (peak RSS %.1f MiB, %lld ms), expected %d: %s\n",
                    out.exit_code, peak_mib, static_cast<long long>(out.ran_ms), expected_exit, command.c_str());
    }
    print_stream("stdout", out.stdout_text);
    print_stream("stderr", out.stderr_text);
    std::printf("    --- end ---\n");
    std::fflush(stdout);
    return false;
}

Thread::Thread(std::function<void()> fn, std::source_location where) : fn_(std::make_unique<std::function<void()>>(std::move(fn))) {
    started_ = platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* f) { (*static_cast<std::function<void()>*>(f))(); }, fn_.get(), handle_);
    check(started_, "the platform started the test thread", where);
}

Thread::Thread(Thread&& other) noexcept : fn_(std::move(other.fn_)), handle_(other.handle_), started_(other.started_) {
    other.handle_ = platform::ThreadHandle{};
    other.started_ = false;
}

Thread::~Thread() { join(); }

void Thread::join() noexcept { platform::join_thread(handle_); }

}  // namespace jage::test
