#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <string>
#include <string_view>

#include "jage/core/version.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/test/test.hpp"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <link.h>
#endif

namespace p = jage::platform;

int stl_child(std::string_view type, std::string_view index);

namespace {

#if !defined(_WIN32)
volatile int g_depth_limit = 1 << 30;
struct sigaction g_below{};

[[gnu::noinline]] int deep(int n) {
    volatile char pad[2048];
    pad[0] = static_cast<char>(n);
    if (n > g_depth_limit) return 0;
    return deep(n + 1) + pad[0];
}

// A runtime's handler installed above the capture that forwards every fault, as CoreCLR does for native code.
void runtime_handler(int sig, siginfo_t* info, void* context) {
    if ((g_below.sa_flags & SA_SIGINFO) != 0 && g_below.sa_sigaction != nullptr) g_below.sa_sigaction(sig, info, context);
}

void install_runtime_above() {
    struct sigaction action{};
    action.sa_sigaction = &runtime_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    (void)::sigaction(SIGSEGV, &action, &g_below);
    (void)::sigaction(SIGBUS, &action, nullptr);
}
#endif

bool require(bool ok, std::string_view what, std::source_location where = std::source_location::current()) {
    jage::test::check(ok, what, where);
    return ok;
}
#define CRASH_REQUIRE(expr) \
    if (!require(static_cast<bool>(expr), #expr)) return

bool child(std::string_view mode, const std::string& record, p::ProcessResult& r) {
    const std::string self = p::executable_path();
    const std::string_view args[] = {"crash-child", mode, record};
    return p::run_process(p::ProgramClass::Engine, self, args, r);
}

#if defined(__linux__)
// The child's ending signal within `timeout_ms`; -1 when it was still running and was killed.
int child_signal_within(std::string_view mode, const std::string& record, int timeout_ms) {
    const std::string self = p::executable_path();
    const std::string_view args[] = {"crash-child", mode, record};
    p::Process proc;
    if (!proc.start(p::ProgramClass::Engine, self, args)) return -2;
    (void)proc.wait(timeout_ms);
    if (proc.running()) {
        proc.kill();
        (void)proc.wait();
        return -1;
    }
    return proc.term_signal();
}

std::atomic<bool> g_loader_held{false};

// Holds the loader's lock from another thread for good, as a thread inside dlopen or a dl_iterate_phdr callback would.
void hold_loader(void*) {
    (void)::dl_iterate_phdr([](dl_phdr_info*, std::size_t, void*) -> int {
        g_loader_held.store(true);
        for (;;) {
            const timespec nap{1, 0};
            (void)::nanosleep(&nap, nullptr);
        }
    }, nullptr);
}
#endif

bool fault_signal(int sig) {
#if defined(_WIN32)
    (void)sig;
    return false;
#else
    return sig == SIGSEGV || sig == SIGBUS;
#endif
}

}  // namespace

// crash-child <mode> <record>: installs the capture for <record> and fails as <mode> says
int crash_child(std::string_view mode, std::string_view record) {
#if defined(_WIN32)
    (void)mode;
    (void)record;
    return 2;
#else
    const struct rlimit none{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &none);
    if (!p::install_crash_capture(record, {"build-0123abcd", "engine-test", std::string(jage::core::build_platform())})) return 3;
    if (mode == "main") p::deliberate_native_fault();
    if (mode == "abort") std::abort();
    if (mode == "stl_check") (void)stl_child("vector", "4");
    if (mode == "thread" || mode == "overflow") {
        p::ThreadHandle t;
        auto* fn = mode == "thread" ? +[](void*) { p::set_current_thread_name("jage-crash-test"); p::deliberate_native_fault(); }
                                    : +[](void*) { p::set_current_thread_name("jage-overflow"); (void)deep(0); };
        if (!p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{256} << 10, fn, nullptr, t)) return 4;
        p::join_thread(t);
    }
    if (mode == "chained") {
        install_runtime_above();
        p::deliberate_native_fault();
    }
    if (mode == "disarmed") {
        install_runtime_above();
        p::remove_crash_capture();
        if (p::crash_capture_armed()) return 5;
        p::deliberate_native_fault();
    }
    if (mode == "ignored") {
        p::remove_crash_capture();
        struct sigaction ignore{};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        (void)::sigaction(SIGTRAP, &ignore, nullptr);
        if (!p::install_crash_capture(record, {"build-0123abcd", "engine-test", std::string(jage::core::build_platform())})) return 3;
        (void)::kill(::getpid(), SIGTRAP);
        return p::crash_capture_armed() ? 0 : 6;
    }
#if defined(__linux__)
    if (mode == "loader_held") {
        p::ThreadHandle t;
        if (!p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{256} << 10, &hold_loader, nullptr, t)) return 4;
        while (!g_loader_held.load()) {
            const timespec nap{0, 1'000'000};
            (void)::nanosleep(&nap, nullptr);
        }
        p::deliberate_native_fault();
    }
#endif
    if (mode == "orderly") p::remove_crash_capture();
    return 0;
#endif
}

JAGE_TEST(crash, a_fault_on_the_main_thread_leaves_one_record_with_its_signal_address_and_module_offsets) {
    if (!p::crash_capture_available()) {
        std::printf("crash: no native capture on this platform\n");
        return;
    }
    const jage::test::TempDir dir("crash-main");
    const std::string record = dir.child("jage-server-crash");
    p::ProcessResult r;
    CRASH_REQUIRE(child("main", record, r));
    JAGE_CHECK(fault_signal(r.signal));
    p::CrashRecord c;
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK(c.build == "build-0123abcd" && c.engine == "engine-test" && c.platform == jage::core::build_platform());
    JAGE_CHECK(c.number == r.signal && (c.signal == "SIGSEGV" || c.signal == "SIGBUS") && c.address == 16 && c.code > 0);
    JAGE_CHECK(c.thread_id != 0 && c.time > 1'700'000'000);
    CRASH_REQUIRE(c.frames.size() >= 3 && c.frames.size() <= 64 && !c.modules.empty() && c.modules.size() <= 24);
    p::CrashModule here;
    std::uint64_t fault_offset = 0;
    CRASH_REQUIRE(p::crash_module_of(reinterpret_cast<const void*>(&p::deliberate_native_fault), here, fault_offset));
    JAGE_CHECK(here.name == p::file_name(p::executable_path()) && !here.id.empty());
    const p::CrashFrame& top = c.frames[0];
    CRASH_REQUIRE(top.module == 0);
    JAGE_CHECK(c.modules[0].name == here.name && c.modules[0].id == here.id);
    JAGE_CHECK(top.offset >= fault_offset && top.offset < fault_offset + 64);
    JAGE_CHECK(c.frames[1].module == 0 && c.frames[1].offset != top.offset);
    JAGE_CHECK(!p::exists(record) && !p::exists(record + ".tmp"));
    JAGE_CHECK(!p::take_crash_record(record, c) && c.frames.empty());
}

JAGE_TEST(crash, a_fault_on_another_thread_names_that_thread_and_a_stack_overflow_is_recorded_on_its_alternate_stack) {
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-thread");
    const std::string record = dir.child("record");
    p::ProcessResult r;
    CRASH_REQUIRE(child("thread", record, r));
    JAGE_CHECK(fault_signal(r.signal));
    p::CrashRecord c;
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK(c.thread.starts_with("jage-crash-test") && c.frames.size() >= 2 && c.frames[0].module == 0);
    CRASH_REQUIRE(child("overflow", record, r));
    JAGE_CHECK(fault_signal(r.signal));
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK(c.thread.starts_with("jage-overflow") && (c.signal == "SIGSEGV" || c.signal == "SIGBUS") && c.frames.size() >= 2);
}

JAGE_TEST(crash, an_abort_and_a_fault_under_a_chained_runtime_handler_leave_one_record_each) {
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-abort");
    const std::string record = dir.child("record");
    p::ProcessResult r;
    CRASH_REQUIRE(child("abort", record, r));
    JAGE_CHECK(r.signal == SIGABRT);
    p::CrashRecord c;
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK(c.signal == "SIGABRT" && c.address == 0 && !c.frames.empty());
    CRASH_REQUIRE(child("chained", record, r));
    JAGE_CHECK(fault_signal(r.signal));
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK(c.address == 16 && c.frames[0].module == 0);
}

// The record of a failed check of the standard library holds the stack down to the code that asked for the element
JAGE_TEST(crash, a_failed_standard_library_check_leaves_a_record_with_the_calling_code) {
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-stl");
    const std::string record = dir.child("record");
    p::ProcessResult r;
    CRASH_REQUIRE(child("stl_check", record, r));
    JAGE_CHECK(r.signal == SIGABRT);
    p::CrashRecord c;
    CRASH_REQUIRE(p::take_crash_record(record, c));
    p::CrashModule here;
    std::uint64_t at = 0;
    CRASH_REQUIRE(p::crash_module_of(reinterpret_cast<const void*>(&stl_child), here, at));
    bool found = false;
    for (const p::CrashFrame& f : c.frames)
        found = found || (f.module >= 0 && c.modules[static_cast<std::size_t>(f.module)].id == here.id && f.offset > at && f.offset < at + 4096);
    JAGE_CHECK(c.signal == "SIGABRT" && found);
}

// A signal sent to the process that its earlier action ignored stays ignored: no record, and the process runs on
JAGE_TEST(crash, a_sent_signal_the_process_ignored_before_stays_ignored) {
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-ignored");
    const std::string record = dir.child("record");
    p::ProcessResult r;
    CRASH_REQUIRE(child("ignored", record, r));
    JAGE_CHECK(r.signal == 0 && r.exit_code == 0 && !p::exists(record) && !p::exists(record + ".tmp"));
}

// Another thread holds the loader's lock: the record without module lookups is on disk, and the bound ends the process
JAGE_TEST(crash, a_fault_while_another_thread_holds_the_loader_lock_ends_within_the_bound) {
#if defined(__linux__)
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-loader");
    const std::string record = dir.child("record");
    const int sig = child_signal_within("loader_held", record, 30000);
    JAGE_CHECK(sig == SIGALRM);
    p::CrashRecord c;
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK((c.signal == "SIGSEGV" || c.signal == "SIGBUS") && c.address == 16 && c.modules.empty());
    JAGE_CHECK(c.frames.size() == 1 && c.frames[0].module == -1 && c.frames[0].offset != 0);
#else
    std::printf("crash: the loader lock is a Linux case; macOS resolves frames from its own image table\n");
#endif
}

JAGE_TEST(crash, an_orderly_end_and_a_disarmed_capture_leave_no_record) {
    if (!p::crash_capture_available()) return;
    const jage::test::TempDir dir("crash-orderly");
    const std::string record = dir.child("record");
    p::ProcessResult r;
    CRASH_REQUIRE(child("orderly", record, r));
    JAGE_CHECK(r.signal == 0 && r.exit_code == 0 && !p::exists(record));
    CRASH_REQUIRE(child("disarmed", record, r));
    JAGE_CHECK(fault_signal(r.signal) && !p::exists(record) && !p::exists(record + ".tmp"));
    p::CrashRecord c;
    JAGE_CHECK(!p::take_crash_record(record, c));
}

JAGE_TEST(crash_record, a_damaged_or_linked_record_is_refused_and_removed) {
    const jage::test::TempDir dir("crash-damaged");
    const std::string record = dir.child("record");
    p::CrashRecord c;
    const std::string valid = "jage-crash 1\nbuild b\nengine e\nplatform x\ntime 5\nsignal 11 SIGSEGV\ncode 1\naddress 0x10\nthread 7 main\n"
                              "module 0 game 0a0b\nframe 0 0x40\nframe -1 0x7f00\nend\n";
    CRASH_REQUIRE(p::write_text(record, valid));
    CRASH_REQUIRE(p::take_crash_record(record, c));
    JAGE_CHECK(c.modules.size() == 1 && c.modules[0].id == "0a0b" && c.frames.size() == 2 && c.frames[1].module == -1 && c.frames[1].offset == 0x7f00);
    JAGE_CHECK(!p::exists(record));
    const std::string_view broken_records[] = {std::string_view(valid).substr(0, valid.size() - 4), "short", "jage-crash 1\nbuild /home/x\n"};
    for (const std::string_view broken : broken_records) {
        CRASH_REQUIRE(p::write_text(record, broken));
        JAGE_CHECK(!p::take_crash_record(record, c) && !p::exists(record));
    }
    std::string extra = valid;
    extra.insert(extra.find("frame -1"), "frame 3 0x1\n");
    CRASH_REQUIRE(p::write_text(record, extra));
    JAGE_CHECK(!p::take_crash_record(record, c) && !p::exists(record));
#if !defined(_WIN32)
    const std::string target = dir.child("target");
    CRASH_REQUIRE(p::write_text(target, valid));
    CRASH_REQUIRE(p::create_symlink(target, record));
    JAGE_CHECK(!p::take_crash_record(record, c) && !p::is_link(record));
    std::string kept;
    JAGE_CHECK(p::read_text(target, kept) && kept == valid);
#endif
}
