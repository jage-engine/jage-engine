// The CLI command and the test-scene probe of the job system.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/bench.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::jobs {
namespace {

constexpr const char* kUsage = "jobs [info] | jobs bench [--workers <n,n,...>] [--entities <n>] [--batch <chunks>] [--rounds <n>] | jobs tick [--hz <n>] [--seconds <n>] [--batches <n>]";

int cmd_info() {
    const bool own = !started();
    if (own) start();
    // a fresh pool parks its workers a moment after the start
    if (own) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const Stats s = stats();
    std::printf("jobs: %s\n", pool_text(pool_inputs()).c_str());
    std::printf("jobs: %u workers including the main thread, %u hardware threads, worker stack %zu bytes\n", worker_count(), platform::hardware_threads(), static_cast<std::size_t>(platform::kJobWorkerStackBytes));
    const ParkState park = park_state();
    std::printf("jobs: Chase-Lev deque per worker, idle spin %lld ns, %u parked, %u wakes pending, %llu outstanding, %llu taken, %llu stolen, %llu deque growths, %llu wakes, %u waits blocked now, %llu in all\n", static_cast<long long>(idle_spin_ns()), park.parked,
                park.pending, static_cast<unsigned long long>(outstanding()), static_cast<unsigned long long>(s.taken), static_cast<unsigned long long>(s.stolen), static_cast<unsigned long long>(s.grown), static_cast<unsigned long long>(s.wakes),
                park.blocked, static_cast<unsigned long long>(s.blocks));
    if (own) stop();
    return 0;
}

bool parse_number(std::string_view text, std::size_t& out) {
    if (text.empty()) return false;
    std::size_t v = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<std::size_t>(c - '0');
    }
    out = v;
    return true;
}

bool parse_workers(std::string_view text, std::vector<unsigned>& out) {
    out.clear();
    while (!text.empty()) {
        const std::size_t comma = text.find(',');
        std::size_t n = 0;
        if (!parse_number(text.substr(0, comma), n) || n == 0 || n > 1024) return false;
        out.push_back(static_cast<unsigned>(n));
        if (comma == std::string_view::npos) break;
        text.remove_prefix(comma + 1);
    }
    return !out.empty();
}

int cmd_bench(std::span<const std::string_view> args) {
    std::vector<unsigned> workers{8, 16};
    BenchOptions o;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        std::size_t n = 0;
        const bool value = i + 1 < args.size();
        if (args[i] == "--workers" && value && parse_workers(args[i + 1], workers)) continue;
        if (args[i] == "--entities" && value && parse_number(args[i + 1], n) && n > 0) { o.entities = n; continue; }
        if (args[i] == "--batch" && value && parse_number(args[i + 1], n)) { o.batch = n; continue; }
        if (args[i] == "--rounds" && value && parse_number(args[i + 1], n) && n > 0 && n < 100000) { o.rounds = static_cast<unsigned>(n); continue; }
        core::emit(core::Severity::Error, "jobs", kUsage);
        return 2;
    }
    if (started()) {
        core::emit(core::Severity::Error, "jobs", "bench: the pool is running, the bench starts its own");
        return 1;
    }
    for (const unsigned w : workers) {
        BenchResult r;
        if (!bench_integration(w, o, r)) return 1;
        std::printf("jobs-bench: %zu entities in %zu chunks, %zu jobs, on %u workers: best %.3f ms, median %.3f ms, one thread %.3f ms (%.1fx), %llu jobs stolen%s\n", o.entities, r.chunks, r.jobs, r.workers,
                    r.best_ms, r.median_ms, r.serial_ms, r.serial_ms / r.best_ms, static_cast<unsigned long long>(r.stolen), r.consistent ? "" : ", INCONSISTENT RESULT");
        if (!r.consistent) return 1;
    }
    return 0;
}

// A paced loop with one small parallel-for per tick: the pool's idle cost, read with the OS's own tools (manual 05)
int cmd_tick(std::span<const std::string_view> args) {
    std::size_t hz = 30, seconds = 10, batches = 4;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        std::size_t n = 0;
        const bool value = i + 1 < args.size() && parse_number(args[i + 1], n) && n > 0;
        if (args[i] == "--hz" && value && n <= 1000) { hz = n; continue; }
        if (args[i] == "--seconds" && value && n <= 86400) { seconds = n; continue; }
        if (args[i] == "--batches" && value && n <= 4096) { batches = n; continue; }
        core::emit(core::Severity::Error, "jobs", kUsage);
        return 2;
    }
    const bool own = !started();
    if (own) start();
    const Stats before = stats();
    const std::int64_t period = 1'000'000'000 / static_cast<std::int64_t>(hz);
    const std::uint64_t ticks = static_cast<std::uint64_t>(hz) * seconds;
    std::atomic<std::uint64_t> items{0};
    std::int64_t next = platform::monotonic_ns();
    for (std::uint64_t t = 0; t < ticks; ++t) {
        Counter done;
        parallel_for(ParallelForDesc{"jobs-tick", "jobs", batches * 64, 64, [&items](std::size_t b, std::size_t e) { items.fetch_add(e - b, std::memory_order_relaxed); }, &done});
        wait(done);
        next += period;
        if (const std::int64_t now = platform::monotonic_ns(); next > now) platform::sleep_ns(next - now);
    }
    const Stats after = stats();
    const unsigned helpers = worker_count() > 1 ? worker_count() - 1 : 1;
    const double per_worker_second = static_cast<double>(after.wakes - before.wakes) / static_cast<double>(helpers) / static_cast<double>(seconds);
    std::printf("jobs-tick: %llu ticks at %zu Hz, %zu jobs each, %u workers including the main thread: %llu jobs taken by a worker, %llu wakes (%.1f per worker and second)%s\n", static_cast<unsigned long long>(ticks), hz, batches,
                worker_count(), static_cast<unsigned long long>(after.taken - before.taken), static_cast<unsigned long long>(after.wakes - before.wakes), per_worker_second,
                items.load() == ticks * batches * 64 ? "" : ", ITEMS LOST");
    if (own) stop();
    return items.load() == ticks * batches * 64 ? 0 : 1;
}

int cmd_jobs(std::span<const std::string_view> args) {
    if (args.empty() || (args[0] == "info" && args.size() == 1)) return cmd_info();
    if (args[0] == "bench") return cmd_bench(args.subspan(1));
    if (args[0] == "tick") return cmd_tick(args.subspan(1));
    core::emit(core::Severity::Error, "jobs", kUsage);
    return 2;
}

// Two chained jobs: the second one's zone names the counter the first one's zone signals, and both carry a worker index.
bool probe_dependency_edges() {
    const bool own = !started();
    if (own) start(4);
    core::reset();
    Counter first, second;
    std::atomic<bool> second_queued{false};
    run(JobDesc{"probe-first", "jobs", [&] { while (!second_queued.load()) platform::sleep_ns(10'000); }, &first});
    run(JobDesc{"probe-second", "jobs", [] {}, &second, &first});
    second_queued.store(true);
    wait(second);
    std::uint64_t signalled = 0, waited = 0;
    bool workers_set = true;
    for (const auto profile_snapshot = core::capture(); const core::Zone& z : profile_snapshot.zones) {
        if (z.name == "probe-first") signalled = z.signal;
        if (z.name == "probe-second") waited = z.dependency;
        if ((z.name == "probe-first" || z.name == "probe-second") && z.worker >= worker_count()) workers_set = false;
    }
    if (own) stop();
    return signalled != 0 && waited == signalled && workers_set;
}

}  // namespace
}  // namespace jage::jobs

JAGE_COMMAND("jobs", "jobs", "show the job system (the pool size and its inputs, workers, deques, steals, wakes), run the one-million-entity integration bench, or tick a paced loop for the idle cost", "[info] | bench [--workers <n,n,...>] [--entities <n>] [--batch <chunks>] [--rounds <n>] | tick [--hz <n>] [--seconds <n>] [--batches <n>]", &jage::jobs::cmd_jobs, None,
             {.values = "workers entities batch rounds hz seconds batches"});
JAGE_TEST_SCENE_PROBE("dependency-edges", "jobs", &jage::jobs::probe_dependency_edges);
