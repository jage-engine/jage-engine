#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/registry.hpp"

namespace jage::core {

// Test-scene probes: `jage test-scene --headless` runs every subsystem probe and writes a JSON report (manual 02).
using ProbeFn = bool (*)();

struct Probe {
    std::string_view name;
    std::string_view subsystem;
    ProbeFn fn;
};

extern Registry<Probe> probe_registry;

[[nodiscard]] std::span<const Probe> probes() noexcept;  // sorted by subsystem, then name

struct ProbeMetric {
    std::string key;
    std::uint64_t value = 0;
    std::string text;
    bool is_text = false;
};

// Records a named figure on the currently running probe's report record (ignored outside run_probe).
void set_probe_metric(std::string_view key, std::uint64_t value);
void set_probe_metric(std::string_view key, std::string_view value);

struct ProbeRun {
    bool ok = false;  // the probe's own answer; it proves nothing beside a not_drawn
    std::int64_t ns = 0;  // the probe's wall time on the calling thread's clock, whatever the jobs it ran recorded
    std::vector<ProbeMetric> metrics;
    std::string not_drawn;  // why the probe got no graphics device, empty when it asked for none or got each one
    std::string skipped;    // the test data the probe needs and an installed engine does not hold, empty when it ran
};
[[nodiscard]] ProbeRun run_probe(const Probe& p);  // resets the profiler, runs the probe in a "probe" zone and times it
// A graphics device the running probe asked for was not made; its first reason counts, outside run_probe none does. Any thread.
void note_not_drawn(std::string_view reason);
[[nodiscard]] std::string running_probe();  // "<subsystem>/<name>", empty outside run_probe
// Whether this program is an installed engine, which holds no test data; the build library says so at the program's start, a build tree until then.
void set_installed_engine(bool installed) noexcept;
[[nodiscard]] bool installed_engine() noexcept;
// The running probe's test data is not there and it returns this answer: true in an installed engine, where it is skipped; false in a build tree, with an error that says `cure`.
[[nodiscard]] bool probe_lacks(std::string_view data, std::string_view cure);
// True while a probe is executing inside run_probe (jage test-scene).
[[nodiscard]] bool in_test_scene() noexcept;

// Timing bounds of probes and tests are asserted unless JAGE_TIMING_ASSERT is 0 (the sanitizer presets, the Windows CI VM): then they are reported.
[[nodiscard]] bool timing_asserted() noexcept;

}  // namespace jage::core

#define JAGE_TEST_SCENE_PROBE(name, subsystem, fn) \
    JAGE_REGISTER(::jage::core::probe_registry, ::jage::core::Probe{name, subsystem, fn})
