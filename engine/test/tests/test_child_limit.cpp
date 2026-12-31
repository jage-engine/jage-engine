#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace platform = jage::platform;

namespace {
bool child_is(std::string_view role) {
    std::string asked;
    return platform::get_env("JAGE_CHILD_LIMIT_ROLE", asked) && asked == role;
}
}  // namespace

// The program that stands, and the suite that starts it and has a test after it: each only in the run below.
JAGE_TEST(limit_program_child, stands) {
    if (!child_is("suite")) return;
    std::printf("printed before it stood\n");
    platform::sleep_ns(120'000'000'000);
}
JAGE_TEST(limit_suite_child, starts_a_program_that_stands) {
    if (!child_is("suite")) return;
    platform::ProcessResult out;
    const std::string_view args[] = {"limit_program_child"};
    JAGE_CHECK(!jage::test::run_process(platform::executable_path(), args, out, 0) && out.timed_out);
}
JAGE_TEST(limit_suite_child, the_next_test) {
    if (child_is("suite")) std::printf("the next test ran\n");
}

// Bug: a program a test started stood, the job's limit ended both, and the log had neither its name nor its output.
JAGE_TEST(child_limit, a_program_that_stands_is_ended_by_name_with_its_output_and_the_suite_runs_on) {
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_CHILD_LIMIT_ROLE", "suite"}, {"JAGE_TEST_LIMIT_S", "12"}};
    platform::ProcessResult out;
    const std::string_view args[] = {"limit_suite_child"};
    JAGE_CHECK(platform::run_process(platform::ProgramClass::Engine, platform::executable_path(), args, out, {}, env));
    const auto says = [&](std::string_view text) { return out.stdout_text.find(text) != std::string::npos; };
    const bool told = says("FAIL a program still ran after") && says("before the limit of its test (12 s): ") && says(" limit_program_child\n") && says("printed before it stood");
    if (!told || out.exit_code != 1) std::printf("exit %d\n%s%s\n", out.exit_code, out.stdout_text.c_str(), out.stderr_text.c_str());
    JAGE_CHECK(told);
    JAGE_CHECK(out.exit_code == 1 && says("the next test ran") && says("2 tests, 1 failures, 0 skipped"));
}
