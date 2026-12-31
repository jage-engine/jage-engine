// player.issues (manual 26, "Issues and the exit code"): the run's diagnostics from Warning up as issue lines, counts and the fail level.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "issues.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {

using jage::core::Severity;
using jage::player::FailOn;
using jage::player::IssueCollector;

void emit(IssueCollector& c, Severity s, std::string_view subsystem, std::string_view message, bool listed = true) { c.record({s, subsystem, message, std::source_location::current()}, listed); }

std::vector<std::string> lines(const IssueCollector& c, std::vector<std::string> issues = {}) {
    c.append_to(issues);
    return issues;
}

}  // namespace

JAGE_TEST(issues, a_repeat_is_one_line_in_first_emission_order_and_counted) {
    IssueCollector c;
    emit(c, Severity::Info, "player", "loaded");
    emit(c, Severity::Warning, "audio", "AudioSource clip 7: no such asset");
    emit(c, Severity::Error, "renderer", "a pass failed");
    emit(c, Severity::Warning, "audio", "AudioSource clip 7: no such asset");
    emit(c, Severity::Warning, "audio", "AudioSource clip 7: no such asset");
    emit(c, Severity::Fatal, "core", "out of memory");
    const std::vector<std::string> l = lines(c);
    JAGE_CHECK(l.size() == 3);
    if (l.size() != 3) return;
    JAGE_CHECK(l[0] == "warning audio: AudioSource clip 7: no such asset (x3)");
    JAGE_CHECK(l[1] == "error renderer: a pass failed");
    JAGE_CHECK(l[2] == "fatal core: out of memory");
    JAGE_CHECK(c.warnings() == 3 && c.errors() == 2);
}

JAGE_TEST(issues, game_quit_and_the_diagnostic_threshold_need_no_failure_dialog) {
    using namespace jage::player;
    JAGE_CHECK(!unexpected_exit(0, false));
    JAGE_CHECK(!unexpected_exit(17, true));
    JAGE_CHECK(!unexpected_exit(kFaultExitCode, true));
    JAGE_CHECK(!unexpected_exit(kUncleanExitCode, false));
    JAGE_CHECK(unexpected_exit(kFaultExitCode, false));
}

JAGE_TEST(issues, the_fail_level_decides_from_the_severities) {
    IssueCollector clean, warned, failed;
    emit(clean, Severity::Info, "player", "fine");
    emit(warned, Severity::Warning, "audio", "late");
    emit(failed, Severity::Error, "audio", "gone");
    JAGE_CHECK(!clean.reaches(FailOn::None) && !clean.reaches(FailOn::Error) && !clean.reaches(FailOn::Warning));
    JAGE_CHECK(!warned.reaches(FailOn::None) && !warned.reaches(FailOn::Error) && warned.reaches(FailOn::Warning));
    JAGE_CHECK(!failed.reaches(FailOn::None) && failed.reaches(FailOn::Error) && failed.reaches(FailOn::Warning));
    FailOn level = FailOn::None;
    JAGE_CHECK(jage::player::fail_on_from("warning", level) && level == FailOn::Warning);
    JAGE_CHECK(jage::player::fail_on_from("error", level) && level == FailOn::Error);
    JAGE_CHECK(jage::player::fail_on_from("none", level) && level == FailOn::None);
    JAGE_CHECK(!jage::player::fail_on_from("loud", level) && level == FailOn::None);
    JAGE_CHECK(jage::player::fail_on_name(FailOn::Warning) == "warning");
}

JAGE_TEST(issues, past_64_lines_one_summary_line_and_exact_totals) {
    IssueCollector c;
    for (int i = 0; i < 70; ++i) emit(c, i % 2 == 0 ? Severity::Warning : Severity::Error, "test", "distinct " + std::to_string(i));
    emit(c, Severity::Warning, "test", "distinct 69");
    const std::vector<std::string> l = lines(c);
    JAGE_CHECK(l.size() == IssueCollector::kLines + 1);
    if (l.size() != IssueCollector::kLines + 1) return;
    JAGE_CHECK(l[63] == "error test: distinct 63");
    JAGE_CHECK(l[64] == "7 more diagnostics (4 warnings, 3 errors)");
    JAGE_CHECK(c.warnings() == 36 && c.errors() == 35);
    JAGE_CHECK(sizeof(IssueCollector) >= IssueCollector::kLines * IssueCollector::kLineBytes);  // fixed storage
}

JAGE_TEST(issues, a_long_message_is_cut_at_a_utf8_boundary_and_the_stack_stays_in_the_log) {
    IssueCollector c;
    std::string message(IssueCollector::kLineBytes - 13, 'a');  // "warning ui: " and these end one byte before the cut
    for (int i = 0; i < 20; ++i) message += "\xC3\xA4";
    emit(c, Severity::Warning, "ui", message);
    emit(c, Severity::Warning, "ui", message + "b");  // differs past the cut: the same line
    emit(c, Severity::Error, "script", "a task threw: System.Exception: x\r\n   at Game.A()");
    emit(c, Severity::Error, "script", "a task threw: System.Exception: x\n   at Game.B()");  // the same first line, another stack
    emit(c, Severity::Warning, "", "");
    const std::vector<std::string> l = lines(c);
    JAGE_CHECK(l.size() == 3);
    if (l.size() != 3) return;
    JAGE_CHECK(l[0].size() == IssueCollector::kLineBytes - 1 + 5 && l[0].ends_with("a (x2)"));
    JAGE_CHECK(l[1] == "error script: a task threw: System.Exception: x (x2)");
    JAGE_CHECK(l[2] == "warning : ");
}

JAGE_TEST(issues, a_faults_own_error_is_counted_and_gets_no_line) {
    IssueCollector c;
    emit(c, Severity::Error, "script", "tg-throw threw and is stopped: System.InvalidOperationException: boom\n   at TestGame.Thrower.OnUpdate()", false);
    emit(c, Severity::Warning, "audio", "a missing clip");
    const std::vector<std::string> l = lines(c, {"tg-throw threw and is stopped: InvalidOperationException: boom"});
    JAGE_CHECK(l.size() == 2 && l[1] == "warning audio: a missing clip");
    JAGE_CHECK(c.errors() == 1 && c.warnings() == 1 && c.reaches(FailOn::Error));
}

JAGE_TEST(issues, four_threads_record_exact_totals) {
    IssueCollector c;
    constexpr int kEach = 20000;
    std::vector<jage::test::Thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&c, t] {
            for (int i = 0; i < kEach; ++i) emit(c, i % 4 == 0 ? Severity::Error : Severity::Warning, "thread", "message " + std::to_string((t * 7 + i) % 100));
        });
    for (jage::test::Thread& t : threads) t.join();
    JAGE_CHECK(c.warnings() + c.errors() == 4u * kEach);
    JAGE_CHECK(c.errors() == 4u * kEach / 4);
    std::uint64_t listed = 0;
    for (const std::string& line : lines(c)) {
        const std::size_t x = line.rfind(" (x");
        if (line.ends_with(" errors)")) listed += std::stoull(line);
        else listed += x == std::string::npos ? 1 : std::stoull(line.substr(x + 3));
    }
    JAGE_CHECK(listed == 4u * kEach);
}

JAGE_TEST(issues, a_record_costs_under_200_ns) {
    std::vector<std::string> messages;
    for (int i = 0; i < 80; ++i) messages.push_back("AudioSource clip " + std::to_string(1000 + i) + ": the asset is not in the project's manifest, the source stays silent ......");
    jage::test::timing_bound("player.issues one record of a 100 byte warning (1 million over 80 distinct messages)", jage::test::Bound::Below, 200.0, "ns of CPU time (best of 5)", [&] {
        double best = 1e18;
        for (int rep = 0; rep < 5; ++rep) {
            IssueCollector c;
            const std::int64_t t0 = jage::platform::thread_cpu_ns();
            for (int i = 0; i < 1'000'000; ++i) emit(c, Severity::Warning, "audio", messages[static_cast<std::size_t>(i % 80)]);
            const std::int64_t t1 = jage::platform::thread_cpu_ns();
            JAGE_CHECK(c.warnings() == 1'000'000);
            best = std::min(best, static_cast<double>(t1 - t0) / 1e6);
        }
        return best;
    });
}
