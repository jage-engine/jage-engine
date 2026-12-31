#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <source_location>
#include <span>
#include <string>
#include <string_view>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"

namespace jage::test {

// A test is a free function registered by name; named suites (or all) run, a failing check exits non-zero.
using TestFn = void (*)();

struct Registration {
    Registration(std::string_view suite, std::string_view name, TestFn fn) noexcept;
};

void check(bool condition, std::string_view expression,
           std::source_location where = std::source_location::current());

int run(int argc, char** argv);
// The stand-ins this main's tests reach devices through, unless ctest named them; `run` allows none where no main names one (manual 01, "Devices in tests").
void device_tools(const char* adb, const char* xcrun);
// Whether this run's arguments select the test (none, its suite, or <suite>.<name>): a suite that prepares its tests' work ahead asks.
[[nodiscard]] bool selected(std::string_view suite, std::string_view name);

// A child mode's end: flushes stdout before main returns (the runtime's own flush at exit loses it now and then on Windows,
// manual 02), an Error through core::emit (on stderr when the main kept core's default sink) when it is refused; returns `rc`.
int finish_child(int rc);
// Runs the registered command `name` with `args` as a child the tests start (2 when none has that name), then finish_child.
int run_command_child(std::string_view name, std::span<const std::string_view> args);

// Installs the harness's diagnostics sink again (it prints into the test log); `run` installs it first.
void install_sink() noexcept;

// Held by a test that provokes Vulkan validation messages or a short push on purpose; any other test that sees one on the rhi channel fails.
struct ValidationMessagesExpected {
    ValidationMessagesExpected() noexcept;
};
// The validation layer messages (Vulkan's and D3D12's) the harness's sink has counted in this process.
[[nodiscard]] std::uint64_t validation_messages_seen() noexcept;

// Timing bounds are asserted unless JAGE_TIMING_ASSERT is 0 (core::timing_asserted: the sanitizer presets, the Windows CI VM): then they are reported.
[[nodiscard]] bool timing_asserted();

// True when the build has the address, thread or undefined-behaviour sanitizer (JAGE_SANITIZED, set by cmake/JageSanitizers.cmake): a long soak or sweep then runs short.
[[nodiscard]] bool sanitized();

// The machine is declared to have a graphics device: macOS (Metal) and Windows (D3D12, WARP at the least) always, elsewhere when
// JAGE_REQUIRE_VULKAN is set and not 0; never while JAGE_RHI_NO_NATIVE_DEVICE=1. Declared and none made: a test fails (manual 01).
[[nodiscard]] bool graphics_device_declared();
// JAGE_REQUIRE_VULKAN is set and not 0 (the night's lavapipe lanes, where a Vulkan device must come up); never while JAGE_RHI_NO_NATIVE_DEVICE=1.
[[nodiscard]] bool vulkan_required();
// Device-bound tests: returns true when `available` holds; otherwise fails on a declared machine with one line saying so, or prints
// "no graphics device: <what> is not checked" and returns false.
[[nodiscard]] bool require_graphics_device(bool available, std::string_view what = "this test",
                                           std::source_location where = std::source_location::current());
template <typename T>
[[nodiscard]] bool require_graphics_device(const std::unique_ptr<T>& ptr, std::string_view what = "this test",
                                           std::source_location where = std::source_location::current()) {
    return require_graphics_device(ptr != nullptr, what, where);
}

// The test checks nothing of what it names here, or not all of it: prints "skipped: <why>", and the summary counts the test as skipped unless it
// failed. A run whose every test was skipped ends with 77, ctest's skip code (manual 01, "Test presets").
void skip(std::string_view why);
// The run has to have the engine's C#: JAGE_REQUIRE_CSHARP set and not 0, as in every ctest entry of a build with C#, or, with the
// variable unset, CI set in a build with C#.
[[nodiscard]] bool csharp_declared();
// C#-bound tests, through the forms of jage/test/csharp.hpp: true when `available` holds; otherwise the test fails where C# is declared and is skipped elsewhere, and false.
[[nodiscard]] bool require_csharp(bool available, std::string_view why, std::source_location where = std::source_location::current());

// The run declares that it may open windows: JAGE_GUI_TESTS=1, which only the GUI job sets (manual 01, "Test windows"). The first
// call prints one line that says which and names the switch; a test that would open a window runs without one when this is false.
[[nodiscard]] bool windows_allowed();

// A scoped temp folder "<temp>/jage-t-<pid>-<seq>-<tag>" removed on every exit; honours JAGE_KEEP_TEST_TEMP=1.
class TempDir {
public:
    explicit TempDir(std::string_view tag, bool create_now = true);
    TempDir(TempDir&& other) noexcept = default;
    TempDir& operator=(TempDir&& other) noexcept = default;
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir();

    [[nodiscard]] const std::string& path() const noexcept JAGE_LIFETIMEBOUND { return dir_.path(); }
    [[nodiscard]] std::string child(std::string_view relative) const { return dir_.child(relative); }
    [[nodiscard]] bool create() { return dir_.create(); }
    [[nodiscard]] bool remove_now() { return dir_.remove_now(); }
private:
    platform::ScopedTempDir dir_;
};

// Windows: runs `fn` on this thread as a standard session of this user holds its token, the process token with Administrators deny-only,
// and true when it ran so; elsewhere false and `fn` does not run. Prints why when the token cannot be made or taken.
[[nodiscard]] bool as_standard_session(const std::function<void()>& fn);
// Runs a program (no shell); true when it exited with `expected_exit`, else prints the command, exit code, signal, peak RSS, elapsed ms and streams.
[[nodiscard]] bool run_process(std::string_view program, std::span<const std::string_view> args,
                               platform::ProcessResult& out, int expected_exit = 0,
                               std::string_view working_directory = {});

// A joinable test thread on the job workers' stack; a refused thread fails a check and `fn` does not run.
class Thread {
public:
    explicit Thread(std::function<void()> fn, std::source_location where = std::source_location::current());
    Thread(Thread&& other) noexcept;
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;
    Thread& operator=(Thread&&) = delete;
    ~Thread();
    void join() noexcept;
    [[nodiscard]] bool started() const noexcept { return started_; }

private:
    std::unique_ptr<std::function<void()>> fn_;
    platform::ThreadHandle handle_;
    bool started_ = false;
};

}  // namespace jage::test

#define JAGE_TEST(suite, name)                                                                \
    static void jage_test_##suite##_##name();                                                 \
    static const ::jage::test::Registration jage_test_reg_##suite##_##name{#suite, #name,     \
                                                                            &jage_test_##suite##_##name}; \
    static void jage_test_##suite##_##name()

#define JAGE_CHECK(expr) ::jage::test::check(static_cast<bool>(expr), #expr)
