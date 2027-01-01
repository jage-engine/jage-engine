#include <chrono>
#include <string>
#include <thread>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/test/test.hpp"

namespace {
constexpr std::int64_t kSleepNs = 40'000'000;

bool sleeps_while_a_worker_records_zones() {
    jage::test::Thread worker([] {
        for (int i = 0; i < 4; ++i) { JAGE_PROFILE_ZONE("worker-job", "test"); }
    });
    std::this_thread::sleep_for(std::chrono::nanoseconds(kSleepNs));
    worker.join();
    return true;
}

bool pushes_short() {
    jage::core::emit(jage::core::Severity::Error, "rhi", std::string(jage::core::kShortPushPrefix) + "40 bytes do not cover the pipeline's push block of 48 bytes");
    return true;
}

bool records_metrics() {
    jage::core::set_probe_metric("backend", "test");
    jage::core::set_probe_metric("floor_bytes", 12345u);
    jage::core::set_probe_metric("floor_bytes", 67890u);
    return true;
}

bool records_nothing() { return true; }

bool fails_silently() { return false; }

bool fails_with_a_reason() {
    jage::core::emit(jage::core::Severity::Error, "test", "reasoned: the image differs");
    return false;
}
std::string g_probe_inside;
bool draws_nothing() {
    g_probe_inside = jage::core::running_probe();
    jage::test::Thread worker([] { jage::core::note_not_drawn("no graphics device: the first reason"); });
    worker.join();
    jage::core::note_not_drawn("the second reason");
    return true;
}
bool lacks_its_data() { return jage::core::probe_lacks("the stored picture", "build the target pictures"); }
std::string g_last_error;
void keep_errors(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Error) g_last_error = std::string(d.subsystem) + ": " + std::string(d.message);
}
}  // namespace

JAGE_TEST(test_scene, a_probe_that_runs_jobs_reports_at_least_the_time_it_slept) {
    const jage::core::Probe probe{"sleeps", "test", &sleeps_while_a_worker_records_zones};
    const jage::core::ProbeRun run = jage::core::run_probe(probe);
    JAGE_CHECK(run.ok);
    JAGE_CHECK(run.ns >= kSleepNs);
}

// A probe whose draw pushed fewer bytes than its pipeline's block draws with stale constants: `jage test-scene` fails it.
JAGE_TEST(test_scene, a_probe_with_a_push_shorter_than_its_block_fails) {
    const jage::test::ValidationMessagesExpected expected;
    const std::uint64_t before = jage::core::short_pushes();
    const jage::core::ProbeRun run = jage::core::run_probe(jage::core::Probe{"short", "test", &pushes_short});
    JAGE_CHECK(!run.ok && jage::core::short_pushes() == before + 1);
}

JAGE_TEST(test_scene, probe_metrics_are_returned_and_cleared_between_runs) {
    jage::core::set_probe_metric("ignored_outside", 99u);
    const jage::core::ProbeRun first = jage::core::run_probe(jage::core::Probe{"metrics", "test", &records_metrics});
    JAGE_CHECK(first.ok && first.metrics.size() == 2);
    JAGE_CHECK(first.metrics[0].key == "backend" && first.metrics[0].is_text && first.metrics[0].text == "test");
    JAGE_CHECK(first.metrics[1].key == "floor_bytes" && !first.metrics[1].is_text && first.metrics[1].value == 67890u);
    const jage::core::ProbeRun second = jage::core::run_probe(jage::core::Probe{"empty", "test", &records_nothing});
    JAGE_CHECK(second.ok && second.metrics.empty());
}

// A probe whose graphics device was not made says so whatever it returns; the note stays in that probe and outside one it is nothing.
JAGE_TEST(test_scene, a_probe_that_got_no_graphics_device_names_the_first_reason) {
    jage::core::note_not_drawn("outside a probe");
    const jage::core::ProbeRun undrawn = jage::core::run_probe(jage::core::Probe{"undrawn", "test", &draws_nothing});
    JAGE_CHECK(undrawn.ok && undrawn.not_drawn == "no graphics device: the first reason");
    JAGE_CHECK(g_probe_inside == "test/undrawn" && jage::core::running_probe().empty());
    const jage::core::ProbeRun next = jage::core::run_probe(jage::core::Probe{"next", "test", &records_nothing});
    JAGE_CHECK(next.ok && next.not_drawn.empty());
}

// The same absent test data: an installed engine ships none, so the probe is skipped; in a build tree the build left it out.
JAGE_TEST(test_scene, a_probe_without_its_test_data_is_skipped_in_an_installed_engine_and_fails_in_a_build_tree) {
    const jage::core::Probe probe{"compares", "test", &lacks_its_data};
    JAGE_CHECK(!jage::core::installed_engine());
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::replace_diagnostic_sink(&keep_errors, nullptr);
    const std::uint64_t errors = jage::core::errors_emitted();
    const jage::core::ProbeRun built = jage::core::run_probe(probe);
    JAGE_CHECK(!built.ok && built.skipped.empty() && jage::core::errors_emitted() == errors + 1);
    JAGE_CHECK(g_last_error == "test: compares: this build tree lacks the stored picture: build the target pictures");
    jage::core::set_installed_engine(true);
    const jage::core::ProbeRun installed = jage::core::run_probe(probe);
    JAGE_CHECK(jage::core::probe_lacks("the stored picture", ""));
    const jage::core::ProbeRun next = jage::core::run_probe(jage::core::Probe{"next", "test", &records_nothing});
    jage::core::set_installed_engine(false);
    jage::core::replace_diagnostic_sink(before, before_user);
    JAGE_CHECK(installed.ok && installed.skipped == "an installed engine does not hold the stored picture" && jage::core::errors_emitted() == errors + 1);
    JAGE_CHECK(next.ok && next.skipped.empty());
}

// A failing probe always leaves an error line: its own, or the runner's naming the silent probe, never both.
JAGE_TEST(test_scene, a_failing_probe_always_prints_a_reason) {
    const std::uint64_t before = jage::core::errors_emitted();
    const jage::core::ProbeRun silent = jage::core::run_probe(jage::core::Probe{"silent", "test", &fails_silently});
    JAGE_CHECK(!silent.ok && jage::core::errors_emitted() == before + 1);
    const jage::core::ProbeRun reasoned = jage::core::run_probe(jage::core::Probe{"reasoned", "test", &fails_with_a_reason});
    JAGE_CHECK(!reasoned.ok && jage::core::errors_emitted() == before + 2);
    const jage::core::ProbeRun passing = jage::core::run_probe(jage::core::Probe{"passing", "test", &records_nothing});
    JAGE_CHECK(passing.ok && jage::core::errors_emitted() == before + 2);
}
