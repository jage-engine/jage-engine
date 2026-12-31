#include "jage/core/probes.hpp"

#include <atomic>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

namespace jage::core {
namespace {
constinit thread_local std::vector<ProbeMetric>* g_active_metrics = nullptr;
std::atomic<int> g_test_scene_depth{0};

void record_metric(ProbeMetric metric) {
    if (g_active_metrics == nullptr || metric.key.empty()) return;
    for (ProbeMetric& existing : *g_active_metrics) {
        if (existing.key == metric.key) {
            existing = std::move(metric);
            return;
        }
    }
    g_active_metrics->push_back(std::move(metric));
}
}  // namespace

constinit Registry<Probe> probe_registry{"probes", "core", [](const Probe& p) noexcept { return p.name; },
                                        [](const Probe& p) noexcept { return p.subsystem; }};

std::span<const Probe> probes() noexcept { return probe_registry.all(); }

void set_probe_metric(std::string_view key, std::uint64_t value) {
    record_metric(ProbeMetric{std::string(key), value, {}, false});
}

void set_probe_metric(std::string_view key, std::string_view value) {
    record_metric(ProbeMetric{std::string(key), 0, std::string(value), true});
}

bool in_test_scene() noexcept { return g_test_scene_depth.load(std::memory_order_relaxed) > 0; }

ProbeRun run_probe(const Probe& p) {
    struct Scope { Scope() noexcept { g_test_scene_depth.fetch_add(1, std::memory_order_relaxed); } ~Scope() noexcept { g_test_scene_depth.fetch_sub(1, std::memory_order_relaxed); } } test_scope;
    reset();
    ProbeRun run;
    std::vector<ProbeMetric>* const prev_metrics = g_active_metrics;
    g_active_metrics = &run.metrics;
    const Nanoseconds start = now();
    {
        JAGE_PROFILE_ZONE("probe", "test-scene");
        const std::uint64_t pushes = short_pushes();
        const std::uint64_t errors = errors_emitted();
        run.ok = p.fn();
        if (const std::uint64_t refused = short_pushes() - pushes; refused != 0) {
            emit(Severity::Error, p.subsystem, std::string(p.name) + ": " + std::to_string(refused) + " pushes shorter than their pipeline's push block");
            run.ok = false;
        }
        if (!run.ok && errors_emitted() == errors) emit(Severity::Error, p.subsystem, std::string(p.name) + ": the probe failed and emitted no error that names why");
    }
    run.ns = now() - start;
    g_active_metrics = prev_metrics;
    return run;
}

bool timing_asserted() noexcept {
    const char* v = std::getenv("JAGE_TIMING_ASSERT");
    return v == nullptr || std::string_view(v) != "0";
}

}  // namespace jage::core
