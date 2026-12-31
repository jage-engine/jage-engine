#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/start_refusal.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/start.hpp"
#include "jage/test/test.hpp"

namespace {
std::string self() { return jage::platform::executable_path(); }  // the runner of this executable, started again
constexpr std::size_t kBlock = 64 * 1024, kBlocks = 4096;
std::uint64_t held_before_the_free = 0;
std::unique_ptr<char[]> above_the_freed;  // keeps the heap's end in place, so no free gives the pages back by itself
}  // namespace

// The test the selection runs by its name.
JAGE_TEST(selection, a_test_named_alone) { JAGE_CHECK(true); }

// <suite>.<name> runs that test alone; one that names no test of an existing suite fails the run and says so.
JAGE_TEST(selection, a_named_test_runs_alone_and_a_missing_one_fails_the_run) {
    jage::platform::ProcessResult out;
    const std::string_view alone[] = {"selection.a_test_named_alone"};
    JAGE_CHECK(jage::test::run_process(self(), alone, out, 0) && out.stdout_text.find("1 tests, 0 failures") != std::string::npos);
    const std::string_view missing[] = {"selection.no_such_test"};
    JAGE_CHECK(jage::test::run_process(self(), missing, out, 1) && out.stdout_text.find("FAIL no test named selection.no_such_test") != std::string::npos);
}

// An argument with dots that is no <suite>.<name> of this executable (a path a main reads, another option) is left alone.
JAGE_TEST(selection, a_path_with_dots_is_no_test_name) {
    jage::platform::ProcessResult out;
    const std::string_view args[] = {"selection.a_test_named_alone", "/Users/someone/work/my.engine/engine/persist/tests/saves", "v1.2.json"};
    JAGE_CHECK(jage::test::run_process(self(), args, out, 0) && out.stdout_text.find("1 tests, 0 failures") != std::string::npos &&
               out.stdout_text.find("no test named") == std::string::npos);
}

// The two tests of the run below: one that finds no C#, one that needs none.
JAGE_TEST(skip_child, without_csharp) {
    std::string asked;
    if (jage::platform::get_env("JAGE_SKIP_CHILD", asked) && asked == "1") (void)jage::test::require_csharp(false, "none on this machine");
}
JAGE_TEST(skip_child, with_nothing_to_find) { JAGE_CHECK(true); }

// Bug: a test that found no C# toolchain said so and counted as passed. It counts as skipped, a run of such tests alone ends with 77, and it fails where C# is declared.
JAGE_TEST(selection, a_skipped_test_is_counted_and_fails_where_csharp_is_declared) {
    namespace platform = jage::platform;
#if defined(JAGE_TEST_CSHARP)
    const bool built = true;
#else
    const bool built = false;
#endif
    const auto ends = [](std::span<const std::string_view> args, const char* required, const char* ci, int exit_code, std::string_view line) {
        const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_SKIP_CHILD", "1"}, {"JAGE_REQUIRE_CSHARP", required}, {"CI", ci}};
        platform::ProcessResult out;
        const bool ran = platform::run_process(platform::ProgramClass::Engine, self(), args, out, {}, env);
        if (out.exit_code != exit_code) std::printf("    exit %d, not %d:\n%s", out.exit_code, exit_code, out.stdout_text.c_str());
        return ran && out.exit_code == exit_code && out.stdout_text.find(line) != std::string::npos;
    };
    const std::string_view suite_args[] = {"skip_child"}, one_args[] = {"skip_child.without_csharp"};
    JAGE_CHECK(ends(one_args, "0", "1", 77, "1 tests, 0 failures, 1 skipped") && ends(one_args, "", "", 77, "    skipped: no C#: none on this machine"));
    JAGE_CHECK(ends(suite_args, "0", "", 0, "2 tests, 0 failures, 1 skipped"));
    JAGE_CHECK(ends(suite_args, "1", "", 1, "2 tests, 1 failures, 0 skipped") && ends(one_args, "1", "", 1, "FAIL no C#: none on this machine"));
    JAGE_CHECK(ends(suite_args, "", "1", built ? 1 : 0, built ? "2 tests, 1 failures, 0 skipped" : "2 tests, 0 failures, 1 skipped"));
}

// The two tests of the run below: one whose assets are not saved, one after it.
JAGE_TEST(save_child, not_saved) {
    struct { bool save() const { std::string how; return !jage::platform::get_env("JAGE_SAVE_CHILD", how) || how != "fails"; } } db;
    JAGE_CHECK(db.save());
    std::printf("    went on\n");
}
JAGE_TEST(save_child, after) { JAGE_CHECK(true); }

// Bug: a test whose assets were not saved went on and crashed far from the cause.
JAGE_TEST(selection, a_test_whose_assets_were_not_saved_ends_the_run_there) {
    namespace platform = jage::platform;
    const std::string_view args[] = {"save_child"};
    const auto run = [&](const char* how, platform::ProcessResult& out) {
        const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_SAVE_CHILD", how}};
        return platform::run_process(platform::ProgramClass::Engine, self(), args, out, {}, env);
    };
    platform::ProcessResult out;
    JAGE_CHECK(run("fails", out) && out.exit_code == 1 && out.stdout_text.find("FAIL db.save() at ") != std::string::npos && out.stdout_text.find("-> stopped: ") != std::string::npos);
    JAGE_CHECK(out.stdout_text.find("went on") == std::string::npos && out.stdout_text.find("save_child.after") == std::string::npos);
    JAGE_CHECK(run("", out) && out.exit_code == 0 && out.stdout_text.find("2 tests, 0 failures") != std::string::npos);
}

// The two tests of the run below: one in which a start is refused and nothing is checked, one after it.
JAGE_TEST(start_child, refused) {
    namespace core = jage::core;
    std::string how;
    if (!jage::platform::get_env("JAGE_START_CHILD", how)) return;
    const auto refuse = [](core::StartKind kind) { core::report_start_refusal(kind, "a stage does not compile"); };
    if (how == "renderer") refuse(core::StartKind::Renderer);
    if (how == "device") refuse(core::StartKind::GraphicsDevice);
    if (how == "thread") { jage::test::Thread t([&] { refuse(core::StartKind::Renderer); }); }
    if (how == "expected" || how == "one_more") {
        const jage::test::StartRefusalExpected expected;
        refuse(core::StartKind::Renderer);
    }
    if (how == "one_more") refuse(core::StartKind::Renderer);
    if (how == "none_came") { const jage::test::StartRefusalExpected expected; }
}
JAGE_TEST(start_child, after) { JAGE_CHECK(true); }

// Bug: a renderer that did not start left its test green when the test returned without a check. A refused start fails the test it happens in,
// on any thread, unless the test expects one; a device's counts where the machine declares a device.
JAGE_TEST(selection, a_refused_start_fails_its_test_unless_the_test_expects_it) {
    namespace platform = jage::platform;
    const auto ends = [](std::string_view how, int exit_code, std::string_view line, const char* hidden = "0") {
        const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_START_CHILD", std::string(how)}, {"JAGE_RHI_NO_NATIVE_DEVICE", hidden}, {"JAGE_REQUIRE_VULKAN", "1"}};
        const std::string_view args[] = {"start_child"};
        platform::ProcessResult out;
        const bool ran = platform::run_process(platform::ProgramClass::Engine, self(), args, out, {}, env);
        const bool as_told = ran && out.exit_code == exit_code && out.stdout_text.find(line) != std::string::npos;
        if (!as_told) std::printf("    %.*s: exit %d, not %d:\n%s", static_cast<int>(how.size()), how.data(), out.exit_code, exit_code, out.stdout_text.c_str());
        return as_told;
    };
    JAGE_CHECK(ends("renderer", 1, "FAIL a renderer did not start: a stage does not compile") && ends("renderer", 1, "2 tests, 1 failures"));
    JAGE_CHECK(ends("thread", 1, "2 tests, 1 failures") && ends("one_more", 1, "2 tests, 1 failures"));
    JAGE_CHECK(ends("expected", 0, "2 tests, 0 failures") && ends("none_came", 1, "FAIL a start was refused while the test expected it"));
    JAGE_CHECK(ends("device", 1, "FAIL a graphics device did not start: a stage does not compile") && ends("device", 0, "2 tests, 0 failures", "1"));
}

// Five tests for the parts below.
JAGE_TEST(selection_parts, one) { JAGE_CHECK(true); }
JAGE_TEST(selection_parts, two) { JAGE_CHECK(true); }
JAGE_TEST(selection_parts, three) { JAGE_CHECK(true); }
JAGE_TEST(selection_parts, four) { JAGE_CHECK(true); }
JAGE_TEST(selection_parts, five) { JAGE_CHECK(true); }

// JAGE_TEST_PART runs each test of a named suite in one part alone, leaves a test named alone whole, and refuses another form.
JAGE_TEST(selection, a_part_runs_every_nth_test_of_the_suites_it_names) {
    namespace platform = jage::platform;
    std::string before;
    const bool had = platform::get_env("JAGE_TEST_PART", before);
    const auto text_of = [](std::string_view part, std::span<const std::string_view> args, int expected) {
        JAGE_CHECK(platform::set_env("JAGE_TEST_PART", part));
        platform::ProcessResult out;
        JAGE_CHECK(jage::test::run_process(self(), args, out, expected));
        return out.stdout_text;
    };
    const auto has = [](const std::string& text, std::string_view what) { return text.find(what) != std::string::npos; };
    const std::string_view suite[] = {"selection_parts", "selection.a_test_named_alone"};
    const std::string first = text_of("1/3:other,selection_parts", suite, 0), second = text_of("2/3:selection_parts", suite, 0), third = text_of("3/3:selection_parts,selection", suite, 0);
    // the name selection_parts puts its first test in part 2
    JAGE_CHECK(has(first, "2 tests, 0 failures") && has(second, "3 tests, 0 failures") && has(third, "3 tests, 0 failures") && has(second, "parts.one\n"));
    JAGE_CHECK(has(first, "part 1 of 3: 4 tests belong to the other parts") && has(third, "part 3 of 3: 3 tests belong to the other parts"));
    for (const std::string_view name : {"parts.one\n", "parts.two\n", "parts.three\n", "parts.four\n", "parts.five\n"})
        JAGE_CHECK(int(has(first, name)) + int(has(second, name)) + int(has(third, name)) == 1);
    const std::string_view alone[] = {"selection_parts.one"};
    JAGE_CHECK(has(text_of("2/3:selection_parts", alone, 0), "1 tests, 0 failures"));
    for (const std::string_view wrong : {"3", "0/3:a", "4/3:a", "1/3", "1/3:", "1/3:a,,b", "x/3:a", "1:a/3"}) JAGE_CHECK(has(text_of(wrong, alone, 1), "FAIL JAGE_TEST_PART is"));
    JAGE_CHECK(had ? platform::set_env("JAGE_TEST_PART", before) : platform::unset_env("JAGE_TEST_PART"));
}

// Two tests of one process: the first frees 256 MB, the second looks at what the process still holds.
JAGE_TEST(freed_child, frees_many_blocks) {
    std::vector<std::unique_ptr<char[]>> blocks(kBlocks);
    for (auto& block : blocks) {
        block = std::make_unique<char[]>(kBlock);
        std::memset(block.get(), 1, kBlock);
    }
    above_the_freed = std::make_unique<char[]>(kBlock);
    held_before_the_free = jage::platform::resident_bytes();
}
JAGE_TEST(freed_child, holds_them_no_longer) {
    const std::uint64_t now = jage::platform::resident_bytes();
#if defined(__APPLE__)
    const bool keeps = true;
#else
    const bool keeps = jage::test::sanitized();
#endif
    if (held_before_the_free == 0 || keeps) return;  // a sanitizer keeps freed blocks to find their late readers, macOS' allocator has no call that returns them
    JAGE_CHECK(held_before_the_free > kBlock * kBlocks);
    JAGE_CHECK(now + kBlock * kBlocks / 2 < held_before_the_free);
}

// What a test frees goes back to the system before the next one, so a suite needs the memory of its largest test and no more.
JAGE_TEST(selection, a_test_leaves_no_freed_memory_to_the_next) {
    jage::platform::ProcessResult out;
    const std::string_view args[] = {"freed_child"};
    JAGE_CHECK(jage::test::run_process(self(), args, out, 0) && out.stdout_text.find("2 tests, 0 failures") != std::string::npos);
}
