#include "jage/core/probes.hpp"

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

namespace jage::core {
namespace {
constinit thread_local std::vector<ProbeMetric>* g_active_metrics = nullptr;
std::atomic<int> g_test_scene_depth{0};
constinit std::atomic<bool> g_installed_engine{false};

struct Running {
    std::string probe, not_drawn, skipped;
    std::string_view subsystem;
};
std::mutex g_running_mutex;
Running& running() {
    static Running r;
    return r;
}
Running set_running(Running next) {
    const std::lock_guard lock(g_running_mutex);
    return std::exchange(running(), std::move(next));
}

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

void note_not_drawn(std::string_view reason) {
    const std::lock_guard lock(g_running_mutex);
    Running& r = running();
    if (!r.probe.empty() && r.not_drawn.empty()) r.not_drawn = reason.empty() ? std::string_view("no graphics device") : reason;
}

std::string running_probe() {
    const std::lock_guard lock(g_running_mutex);
    return running().probe;
}

void set_installed_engine(bool installed) noexcept { g_installed_engine.store(installed, std::memory_order_relaxed); }
bool installed_engine() noexcept { return g_installed_engine.load(std::memory_order_relaxed); }

bool probe_lacks(std::string_view data, std::string_view cure) {
    const bool installed = installed_engine();
    std::string probe;
    std::string_view subsystem;
    {
        const std::lock_guard lock(g_running_mutex);
        Running& r = running();
        probe = r.probe;
        subsystem = r.subsystem;
        if (installed && !probe.empty() && r.skipped.empty()) r.skipped = "an installed engine does not hold " + std::string(data);
    }
    if (!installed) emit(Severity::Error, subsystem.empty() ? std::string_view("core") : subsystem, probe.substr(probe.find('/') + 1) + ": this build tree lacks " + std::string(data) + ": " + std::string(cure));
    return installed;
}

bool in_test_scene() noexcept { return g_test_scene_depth.load(std::memory_order_relaxed) > 0; }

ProbeRun run_probe(const Probe& p) {
    struct Scope { Scope() noexcept { g_test_scene_depth.fetch_add(1, std::memory_order_relaxed); } ~Scope() noexcept { g_test_scene_depth.fetch_sub(1, std::memory_order_relaxed); } } test_scope;
    reset();
    ProbeRun run;
    std::vector<ProbeMetric>* const prev_metrics = g_active_metrics;
    g_active_metrics = &run.metrics;
    Running outer = set_running({.probe = std::string(p.subsystem) + "/" + std::string(p.name), .not_drawn = {}, .skipped = {}, .subsystem = p.subsystem});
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
    Running ended = set_running(std::move(outer));
    run.not_drawn = std::move(ended.not_drawn);
    if (run.ok) run.skipped = std::move(ended.skipped);
    return run;
}

bool timing_asserted() noexcept {
    const char* v = std::getenv("JAGE_TIMING_ASSERT");
    return v == nullptr || std::string_view(v) != "0";
}

}  // namespace jage::core
