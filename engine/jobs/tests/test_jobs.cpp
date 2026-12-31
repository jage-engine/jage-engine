#include "jage/jobs/bench.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace j = jage::jobs;

namespace {
struct Pool {
    Pool() { j::start(); }
    ~Pool() { j::stop(); }
};
}  // namespace

namespace {
// A stable park: no wake pending and at least n parked in one hold of the wake mutex; one read per try, the last returned.
bool all_parked(unsigned n) {
    const std::int64_t until = jage::platform::monotonic_ns() + 10'000'000'000;
    for (;;) {
        const j::ParkState park = j::park_state();
        const bool stable = park.pending == 0 && park.parked >= n;
        if (stable || jage::platform::monotonic_ns() >= until) return stable;
        jage::platform::yield_thread();
    }
}

unsigned size_of(unsigned hardware, unsigned affinity, std::uint32_t quota_millicpus, unsigned requested) {
    j::PoolInputs in;
    in.hardware = hardware;
    in.affinity = affinity;
    in.quota_millicpus = quota_millicpus;
    in.requested = requested;
    return j::pool_size(in);
}
}  // namespace

JAGE_TEST(size, the_pool_takes_the_smallest_cpu_limit_or_the_request) {
    JAGE_CHECK(size_of(28, 0, 0, 0) == 28);
    JAGE_CHECK(size_of(28, 0, 2000, 0) == 2);   // docker --cpus 2 on 28 threads
    JAGE_CHECK(size_of(28, 0, 1500, 0) == 2);   // a quota rounds up
    JAGE_CHECK(size_of(28, 0, 2001, 0) == 3);
    JAGE_CHECK(size_of(28, 4, 0, 0) == 4);      // an affinity mask or a cpuset
    JAGE_CHECK(size_of(28, 4, 6000, 0) == 4);
    JAGE_CHECK(size_of(28, 12, 2500, 0) == 3);
    JAGE_CHECK(size_of(8, 64, 0, 0) == 8);
    JAGE_CHECK(size_of(28, 1, 0, 0) == 2);      // one worker beside the main thread at least
    JAGE_CHECK(size_of(1, 0, 0, 0) == 2);
    JAGE_CHECK(size_of(28, 0, 500, 0) == 2);
    JAGE_CHECK(size_of(28, 0, 2000, 1) == 1);   // a request wins, below the minimum too
    JAGE_CHECK(size_of(4, 2, 1000, 16) == 16);
    JAGE_CHECK(size_of(4096, 0, 0, 0) == j::kMaxWorkers);
}

JAGE_TEST(size, cgroup_and_job_object_limits_read_as_thousandths_of_a_cpu) {
    namespace p = jage::platform;
    JAGE_CHECK(p::cgroup_cpu_max_millicpus("max 100000\n") == 0);
    JAGE_CHECK(p::cgroup_cpu_max_millicpus("200000 100000\n") == 2000);
    JAGE_CHECK(p::cgroup_cpu_max_millicpus("150000 100000") == 1500);
    JAGE_CHECK(p::cgroup_cpu_max_millicpus("1 3") == 334);
    JAGE_CHECK(p::cgroup_cpu_max_millicpus("") == 0 && p::cgroup_cpu_max_millicpus("max") == 0 && p::cgroup_cpu_max_millicpus("100000 0") == 0 && p::cgroup_cpu_max_millicpus("-1 100000") == 0);
    JAGE_CHECK(p::cgroup_cfs_millicpus("-1\n", "100000\n") == 0);
    JAGE_CHECK(p::cgroup_cfs_millicpus("200000\n", "100000\n") == 2000);
    JAGE_CHECK(p::cgroup_cfs_millicpus("50000", "100000") == 500);
    JAGE_CHECK(p::cgroup_cfs_millicpus("x", "100000") == 0 && p::cgroup_cfs_millicpus("100000", "") == 0);
    JAGE_CHECK(p::job_cpu_rate_millicpus(2000, 10) == 2000);  // 20 percent of 10 processors
    JAGE_CHECK(p::job_cpu_rate_millicpus(10000, 28) == 28000 && p::job_cpu_rate_millicpus(1, 4) == 1);
    JAGE_CHECK(p::job_cpu_rate_millicpus(0, 8) == 0 && p::job_cpu_rate_millicpus(10001, 8) == 0);
    JAGE_CHECK(p::cgroup_unified_path("0::/\n") == "/");
    JAGE_CHECK(p::cgroup_unified_path("0::/system.slice/jage.service\n") == "/system.slice/jage.service");
    const std::string_view v1 = "12:pids:/docker/ab\n4:cpu,cpuacct:/docker/ab\n3:cpuset:/docker/ab\n1:name=systemd:/docker/ab\n";
    JAGE_CHECK(p::cgroup_unified_path(v1).empty());
    JAGE_CHECK(p::cgroup_cpu_controller_path(v1) == "/docker/ab");
    JAGE_CHECK(p::cgroup_cpu_controller_path("3:cpuset:/a\n2:cpuacct:/b\n").empty());
    JAGE_CHECK(p::cgroup_cpu_controller_path("5:cpuacct,cpu:/c") == "/c");
    JAGE_CHECK(p::windows_affinity_cpus(0xff, 0xff, 8) == 8);                    // one group, all of it
    JAGE_CHECK(p::windows_affinity_cpus(0x0f, 0xff, 8) == 4);                    // a mask inside it
    JAGE_CHECK(p::windows_affinity_cpus(~0ull, ~0ull, 128) == 0);                // the primary group of two: spans both
    JAGE_CHECK(p::windows_affinity_cpus(0xffff, ~0ull, 128) == 16 && p::windows_affinity_cpus(0, 0, 128) == 0);
    const p::CpuAllowance a = p::cpu_allowance();
    std::printf("    this machine: %u hardware threads, affinity %u, quota %u thousandths of a CPU\n", a.hardware, a.affinity, a.quota_millicpus);
    JAGE_CHECK(a.hardware >= 1);
}

// a fake /proc/self/cgroup and cgroup tree in a temporary folder
JAGE_TEST(size, the_cgroup_walk_takes_the_smallest_quota_of_the_cgroup_and_its_ancestors) {
    namespace p = jage::platform;
    const jage::test::TempDir root_tmp_1("cgroup", false);
    const std::string& root = root_tmp_1.path();
    const auto put = [&](const std::string& rel, std::string_view text) {
        const std::string path = p::join(root, rel);
        return p::create_directories(std::string(p::parent_path(path))) && p::write_text(path, text);
    };
    JAGE_CHECK(put("proc-v2", "0::/a/b\n") && put("fs/a/cpu.max", "150000 100000\n") && put("fs/a/b/cpu.max", "max 100000\n"));
    JAGE_CHECK(p::cgroup_quota_millicpus(p::join(root, "fs"), p::join(root, "proc-v2")) == 1500);  // the quota sits on the parent
    JAGE_CHECK(put("fs/a/b/cpu.max", "300000 100000\n") && p::cgroup_quota_millicpus(p::join(root, "fs"), p::join(root, "proc-v2")) == 1500);
    JAGE_CHECK(put("proc-ns", "0::/\n") && put("ns/cpu.max", "200000 100000\n") && p::cgroup_quota_millicpus(p::join(root, "ns"), p::join(root, "proc-ns")) == 2000);
    JAGE_CHECK(put("proc-v1", "4:cpu,cpuacct:/docker/x\n3:memory:/docker/x\n") && put("v1/cpu,cpuacct/docker/x/cpu.cfs_quota_us", "50000\n") && put("v1/cpu,cpuacct/docker/x/cpu.cfs_period_us", "100000\n"));
    JAGE_CHECK(p::cgroup_quota_millicpus(p::join(root, "v1"), p::join(root, "proc-v1")) == 500);
    JAGE_CHECK(put("v1b/cpu/docker/x/cpu.cfs_quota_us", "-1\n") && put("v1b/cpu/docker/x/cpu.cfs_period_us", "100000\n") && put("v1b/cpu/docker/cpu.cfs_quota_us", "400000\n") && put("v1b/cpu/docker/cpu.cfs_period_us", "100000\n"));
    JAGE_CHECK(p::cgroup_quota_millicpus(p::join(root, "v1b"), p::join(root, "proc-v1")) == 4000);
    JAGE_CHECK(put("proc-hybrid", "0::/u\n4:cpu,cpuacct:/docker/x\n") && p::cgroup_quota_millicpus(p::join(root, "v1"), p::join(root, "proc-hybrid")) == 500);
    JAGE_CHECK(p::cgroup_quota_millicpus(p::join(root, "none"), p::join(root, "proc-v2")) == 0);  // no files under the root
    JAGE_CHECK(p::cgroup_quota_millicpus(p::join(root, "fs"), p::join(root, "no-such-file")) == 0);
    JAGE_CHECK(p::remove_directory(root));
}

JAGE_TEST(size, the_memory_a_process_may_hold_is_the_smallest_limit_above_it_or_the_machines) {
    namespace p = jage::platform;
    const jage::test::TempDir tree("cgroup-memory", false);
    const std::string& root = tree.path();
    const auto put = [&](const std::string& rel, std::string_view text) {
        const std::string path = p::join(root, rel);
        return p::create_directories(std::string(p::parent_path(path))) && p::write_text(path, text);
    };
    const auto limit = [&](const char* fs, const char* proc) { return p::cgroup_memory_limit_bytes(p::join(root, fs), p::join(root, proc)); };
    JAGE_CHECK(put("proc-ns", "0::/\n") && put("ns/memory.max", "25769803776\n") && limit("ns", "proc-ns") == 25769803776u);
    JAGE_CHECK(put("proc-v2", "0::/a/b\n") && put("fs/a/memory.max", "4294967296\n") && put("fs/a/b/memory.max", "max\n") && limit("fs", "proc-v2") == 4294967296u);
    JAGE_CHECK(put("fs/a/b/memory.max", "1073741824\n") && limit("fs", "proc-v2") == 1073741824u);
    // v1: the container sees its own cgroup at the root of the hierarchy, and no limit is a number of 19 digits
    JAGE_CHECK(put("proc-v1", "4:cpu,cpuacct:/docker/x\n3:memory:/docker/x\n") && put("v1/memory/memory.limit_in_bytes", "2147483648\n") && limit("v1", "proc-v1") == 2147483648u);
    JAGE_CHECK(put("v1/memory/memory.limit_in_bytes", "9223372036854771712\n") && limit("v1", "proc-v1") == 0);
    JAGE_CHECK(put("proc-hybrid", "3:memory:/docker/x\n0::/u\n") && put("v1/memory/docker/x/memory.limit_in_bytes", "3221225472\n") && limit("v1", "proc-hybrid") == 3221225472u);
    JAGE_CHECK(put("bad/memory.max", "24g\n") && limit("bad", "proc-ns") == 0 && limit("none", "proc-ns") == 0 && limit("ns", "no-such-file") == 0);
    const p::MemoryAllowance container{std::uint64_t{122} << 30, std::uint64_t{24} << 30}, open{std::uint64_t{122} << 30, 0}, wide{std::uint64_t{16} << 30, std::uint64_t{64} << 30}, unread{0, std::uint64_t{2} << 30};
    JAGE_CHECK(container.limited() && container.bytes() == std::uint64_t{24} << 30 && !open.limited() && open.bytes() == std::uint64_t{122} << 30);
    JAGE_CHECK(!wide.limited() && wide.bytes() == std::uint64_t{16} << 30 && unread.limited() && unread.bytes() == std::uint64_t{2} << 30);
    const p::MemoryAllowance here = p::memory_allowance();
    std::printf("    this process: %llu bytes of memory, limit %llu\n", static_cast<unsigned long long>(here.physical), static_cast<unsigned long long>(here.limit));
    JAGE_CHECK(here.physical == p::physical_memory_bytes() && here.bytes() <= here.physical);
    JAGE_CHECK(p::usable_threads({24, 8, 0}) == 8 && p::usable_threads({24, 8, 1500}) == 2 && p::usable_threads({24, 0, 500}) == 1 && p::usable_threads({0, 0, 0}) == 1 && p::usable_threads({4, 8, 9000}) == 4);
}

JAGE_TEST(size, the_jobs_option_wins_over_jage_jobs_and_invalid_values_keep_the_default) {
    unsigned n = 0;
    JAGE_CHECK(j::parse_worker_count("4", n) && n == 4 && j::parse_worker_count("1024", n) && n == 1024);
    JAGE_CHECK(!j::parse_worker_count("0", n) && !j::parse_worker_count("1025", n) && !j::parse_worker_count("", n) && !j::parse_worker_count("-1", n) && !j::parse_worker_count("3x", n));
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS", "3"));
    j::PoolInputs in = j::pool_inputs();
    JAGE_CHECK(in.requested == 3 && in.requested_by == "JAGE_JOBS");
    JAGE_CHECK(j::pool_text(in).starts_with("pool size 3 from ") && j::pool_text(in).ends_with(", override 3 (JAGE_JOBS)"));
    j::start();
    JAGE_CHECK(j::worker_count() == 3);
    j::stop();
    const std::string_view given[] = {"--jobs", "5", "--frames"};
    std::size_t i = 0;
    JAGE_CHECK(j::take_jobs_option(std::span<const std::string_view>(given), i) && i == 1);
    in = j::pool_inputs();
    JAGE_CHECK(in.requested == 5 && in.requested_by == "--jobs");
    i = 2;
    JAGE_CHECK(!j::take_jobs_option(std::span<const std::string_view>(given), i) && i == 2);
    const std::string_view bad[] = {"--jobs", "--frames", "3"};
    i = 0;
    j::request_workers(0);
    JAGE_CHECK(j::take_jobs_option(std::span<const std::string_view>(bad), i) && i == 0);  // the next option is not taken as the value
    in = j::pool_inputs();
    JAGE_CHECK(in.requested == 3 && in.requested_by == "JAGE_JOBS");
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS", "many"));
    in = j::pool_inputs();
    JAGE_CHECK(in.requested == 0 && in.requested_by.empty() && j::pool_size(in) >= 2);
    JAGE_CHECK(jage::platform::unset_env("JAGE_JOBS"));
}

JAGE_TEST(basic, jobs_run_signal_counters_and_wait_helps) {
    Pool pool;
    JAGE_CHECK(j::started() && j::worker_count() >= 1 && j::current_worker() == 0);
    std::atomic<int> hits{0};
    j::Counter c;
    for (int i = 0; i < 64; ++i) j::run(j::JobDesc{"hit", "test", [&] { hits.fetch_add(1); }, &c});
    j::wait(c);
    JAGE_CHECK(hits.load() == 64 && c.done());
}

// Bug: a job an MCP call queued ran without the call's marks, and one a person queued ran with them where the call's wait helped it.
JAGE_TEST(basic, a_job_runs_with_the_mcp_marks_of_the_thread_that_queued_it) {
    Pool pool;
    const auto held = [] { return jage::core::mcp_call() && jage::platform::confinement() != nullptr; };
    std::atomic<int> call_held{0}, child_held{0}, person_held{0};
    j::Counter person_done, call_done, child_done;
    for (int i = 0; i < 64; ++i) j::run(j::JobDesc{"person", "test", [&] { person_held.fetch_add(held() ? 1 : 0); }, &person_done});
    {
        const jage::core::McpCallScope caller;
        const jage::platform::ConfinementScope children({{jage::platform::current_directory()}, {}});
        for (int i = 0; i < 64; ++i)
            j::run(j::JobDesc{"call", "test", [&] {
                call_held.fetch_add(held() ? 1 : 0);
                j::run(j::JobDesc{"child", "test", [&] { child_held.fetch_add(held() ? 1 : 0); }, &child_done});
            }, &call_done});
        j::wait(call_done);
        j::wait(person_done);
        JAGE_CHECK(held());
    }
    j::wait(child_done);
    std::printf("    held: %d of 64 of the call, %d of 64 it queued, %d of 64 of the person\n", call_held.load(), child_held.load(), person_held.load());
    JAGE_CHECK(call_held.load() == 64 && child_held.load() == 64 && person_held.load() == 0 && !held());
}

// Bug: start() aborted when the system refused a worker thread.
JAGE_TEST(basic, a_refused_worker_thread_leaves_a_smaller_pool_that_runs_every_job) {
    j::detail::fail_worker_starts_from(2);
    const std::uint64_t warnings = jage::core::diagnostic_counts().warning;
    j::start(6);
    j::detail::fail_worker_starts_from(~0u);
    JAGE_CHECK(j::started() && j::worker_count() == 2 && jage::core::diagnostic_counts().warning == warnings + 1);
    std::atomic<int> hits{0};
    j::Counter c;
    for (int i = 0; i < 1000; ++i) j::run(j::JobDesc{"hit", "test", [&] { hits.fetch_add(1); }, &c});
    j::wait(c);
    std::vector<std::atomic<int>> seen(4096);
    j::Counter f;
    j::parallel_for(j::ParallelForDesc{"fill", "test", seen.size(), 0, [&](std::size_t b, std::size_t e) { for (std::size_t k = b; k < e; ++k) seen[k].fetch_add(1); }, &f});
    j::wait(f);
    j::stop();
    JAGE_CHECK(hits.load() == 1000 && c.done() && std::all_of(seen.begin(), seen.end(), [](const std::atomic<int>& v) { return v.load() == 1; }));
    // every thread refused: the main thread alone runs the jobs
    j::detail::fail_worker_starts_from(1);
    j::start(6);
    j::detail::fail_worker_starts_from(~0u);
    j::Counter alone;
    for (int i = 0; i < 100; ++i) j::run(j::JobDesc{"hit", "test", [&] { hits.fetch_add(1); }, &alone});
    j::wait(alone);
    JAGE_CHECK(j::started() && j::worker_count() == 1 && hits.load() == 1100);
    j::stop();
}

// With one worker (JAGE_JOBS=1 or every worker refused), a foreign thread's fire-and-poll job runs without waiting for worker 0.
JAGE_TEST(basic, a_foreign_threads_job_runs_with_one_worker_without_main_waiting) {
    for (const bool refused : {false, true}) {
        if (refused) {
            j::detail::fail_worker_starts_from(1);
            j::start(4);
            j::detail::fail_worker_starts_from(~0u);
        } else {
            j::start(1);
        }
        JAGE_CHECK(j::started() && j::worker_count() == 1);
        j::Counter c, nested_top;
        std::atomic<bool> ran{false}, nested_ran{false}, nested_during_outer{false};
        std::atomic<unsigned> nested_worker{~0u};
        std::atomic<std::uint64_t> seen_outstanding{0};
        std::thread reader([&] {
            j::run(j::JobDesc{"reader.decode", "test", [&] {
                seen_outstanding.store(j::outstanding(), std::memory_order_release);
                j::JobDesc top{"reader.top", "test", [&] {
                    nested_worker.store(j::current_worker(), std::memory_order_release);
                    nested_ran.store(true, std::memory_order_release);
                }, &nested_top};
                top.top_level = true;
                j::run(std::move(top));
                nested_during_outer.store(nested_ran.load(std::memory_order_acquire), std::memory_order_release);
                ran.store(true, std::memory_order_release);
            }, &c});
        });
        reader.join();
        const std::int64_t t0 = jage::platform::monotonic_ns();
        while (!c.done() && jage::platform::monotonic_ns() - t0 < 2'000'000'000LL) jage::platform::sleep_ns(1'000'000);
        std::printf("    one worker (refused=%d): foreign done=%d ran=%d out=%llu nested_inline=%d\n", refused ? 1 : 0, c.done() ? 1 : 0, ran.load() ? 1 : 0,
                    static_cast<unsigned long long>(seen_outstanding.load(std::memory_order_acquire)), nested_during_outer.load(std::memory_order_acquire) ? 1 : 0);
        JAGE_CHECK(c.done() && ran.load(std::memory_order_acquire));
        JAGE_CHECK(seen_outstanding.load(std::memory_order_acquire) >= 1 && !nested_during_outer.load(std::memory_order_acquire) && !nested_ran.load(std::memory_order_acquire));
        j::wait(nested_top);
        JAGE_CHECK(nested_top.done() && nested_ran.load(std::memory_order_acquire) && nested_worker.load(std::memory_order_acquire) == 0 && j::outstanding() == 0);
        // Background job submitted on worker 0 runs through help_once even when workers were refused (workers.size() > 1, running == 1).
        j::Counter bg;
        std::atomic<bool> bg_ran{false};
        j::JobDesc bd{"bg.one", "test", [&] { bg_ran.store(true, std::memory_order_release); }, &bg};
        bd.background = true;
        j::run(std::move(bd));
        while (!bg.done() && j::help_once()) {}
        JAGE_CHECK(bg.done() && bg_ran.load(std::memory_order_acquire));
        j::stop();
    }
}

JAGE_TEST(basic, dependencies_order_jobs) {
    Pool pool;
    std::atomic<int> stage{0};
    // the dependency holds its worker until the dependent job is submitted, so that its counter is not zero then
    j::Counter first, second;
    std::atomic<bool> second_submitted{false};
    j::run(j::JobDesc{"first", "test", [&] { while (!second_submitted.load()) jage::platform::yield_thread(); int e = 0; stage.compare_exchange_strong(e, 1); }, &first});
    j::run(j::JobDesc{"second", "test", [&] { int e = 1; stage.compare_exchange_strong(e, 2); }, &second, &first});
    second_submitted.store(true);
    j::wait(second);
    JAGE_CHECK(stage.load() == 2);
}

JAGE_TEST(basic, run_before_start_executes_inline) {
    std::atomic<int> hits{0};
    j::Counter c;
    j::run(j::JobDesc{"inline", "test", [&] { hits.fetch_add(1); }, &c});
    JAGE_CHECK(hits.load() == 1 && c.done());
}

JAGE_TEST(basic, scoped_start_stops_only_when_it_started_the_pool) {
    JAGE_CHECK(!j::started());
    {
        const j::ScopedStart outer(2);
        JAGE_CHECK(outer.owned() && j::started() && j::worker_count() == 2);
        {
            const j::ScopedStart inner(4);
            JAGE_CHECK(!inner.owned() && j::started() && j::worker_count() == 2);
        }
        JAGE_CHECK(j::started() && j::worker_count() == 2);
    }
    JAGE_CHECK(!j::started());
}

JAGE_TEST(parallel, parallel_for_covers_every_index_once) {
    Pool pool;
    std::vector<std::atomic<int>> seen(100000);
    j::Counter c;
    j::parallel_for(j::ParallelForDesc{"fill", "test", seen.size(), 0, [&](std::size_t b, std::size_t e) { for (std::size_t i = b; i < e; ++i) seen[i].fetch_add(1); }, &c});
    j::wait(c);
    bool ok = true;
    for (auto& s : seen) ok = ok && s.load() == 1;
    JAGE_CHECK(ok);
}

JAGE_TEST(schedule, access_sets_infer_ordering_and_disjoint_sets_run) {
    Pool pool;
    std::mutex m;
    std::vector<int> order;
    const std::uint64_t pos = 1, vel = 2, hp = 3;
    const std::uint64_t r_vel[] = {vel}, w_pos[] = {pos}, r_pos[] = {pos}, w_hp[] = {hp};
    std::vector<j::SystemDesc> systems;
    systems.push_back(j::SystemDesc{"integrate", "test", j::Access{r_vel, w_pos}, [&] { std::lock_guard l(m); order.push_back(1); }});
    systems.push_back(j::SystemDesc{"render-extract", "test", j::Access{r_pos, {}}, [&] { std::lock_guard l(m); order.push_back(2); }});
    systems.push_back(j::SystemDesc{"damage", "test", j::Access{{}, w_hp}, [&] { std::lock_guard l(m); order.push_back(3); }});
    systems.push_back(j::SystemDesc{"move-again", "test", j::Access{{}, w_pos}, [&] { std::lock_guard l(m); order.push_back(4); }});
    j::Counter phase;
    j::schedule(systems, phase);
    j::wait(phase);
    JAGE_CHECK(order.size() == 4);
    auto index = [&](int v) { for (std::size_t i = 0; i < order.size(); ++i) if (order[i] == v) return i; return std::size_t{99}; };
    JAGE_CHECK(index(1) < index(2));  // reader after the writer of pos
    JAGE_CHECK(index(1) < index(4) && index(2) < index(4));  // a later writer after the earlier reader and writer
}

JAGE_TEST(schedule, top_level_jobs_never_run_inside_a_wait) {
    j::start(1);
    std::atomic<bool> in_j{false};
    bool t_inside_j = true, t_ran = false;
    j::Counter all;
    j::run(j::JobDesc{"J", "test", [&] {
        in_j.store(true);
        j::Counter h;
        j::run(j::JobDesc{"H", "test", [] {}, &h});
        j::run(j::JobDesc{"T", "test", [&] { t_inside_j = in_j.load(); t_ran = true; }, &all, nullptr, true});
        JAGE_CHECK(!j::can_run_top_level());
        j::wait(h);
        in_j.store(false);
    }, &all});
    JAGE_CHECK(j::can_run_top_level());
    j::wait(all);
    JAGE_CHECK(t_ran && !t_inside_j);
    j::stop();

    j::start(4);
    static thread_local int depth = 0;
    std::atomic<int> nested{0}, tops{0};
    j::Counter done;
    for (int i = 0; i < 64; ++i) {
        j::run(j::JobDesc{"top", "test", [&] {
            if (depth != 0) nested.fetch_add(1);
            tops.fetch_add(1);
            ++depth;
            j::Counter c;
            j::parallel_for(j::ParallelForDesc{"inner", "test", 64, 4, [&](std::size_t, std::size_t) {
                ++depth;
                j::Counter k;
                j::run(j::JobDesc{"leaf", "test", [] {}, &k});
                j::wait(k);
                --depth;
            }, &c});
            j::wait(c);
            --depth;
        }, &done, nullptr, true});
    }
    j::wait(done);
    JAGE_CHECK(tops.load() == 64 && nested.load() == 0 && j::outstanding() == 0);
    j::stop();
}

// A background job never runs on the thread that started the pool, even while it waits; with one worker that thread runs it
JAGE_TEST(schedule, background_jobs_stay_off_the_starting_thread) {
    j::start(4);
    const std::thread::id main = std::this_thread::get_id();
    std::atomic<int> on_main{0}, ran{0};
    j::Counter background, work;
    for (int i = 0; i < 16; ++i) {
        j::JobDesc d{"background", "test", [&] { if (std::this_thread::get_id() == main) on_main.fetch_add(1); std::this_thread::sleep_for(std::chrono::milliseconds(2)); ran.fetch_add(1); }, &background};
        d.background = true;
        j::run(std::move(d));
    }
    for (int i = 0; i < 64; ++i) j::run(j::JobDesc{"work", "test", [] { std::this_thread::sleep_for(std::chrono::microseconds(200)); }, &work});
    j::wait(work);
    const int during_work = on_main.load();
    // a wait on the background jobs' own counter may run the ones still queued
    j::wait(background);
    std::printf("    four workers: %d of 16 background jobs on the starting thread while it waited for other work, %d in all\n", during_work, on_main.load());
    JAGE_CHECK(ran.load() == 16 && during_work == 0);
    j::stop();

    j::start(1);
    j::Counter alone;
    bool done = false;
    j::JobDesc d{"background", "test", [&] { done = true; }, &alone};
    d.background = true;
    j::run(std::move(d));
    j::wait(alone);
    JAGE_CHECK(done);
    // a thread outside the pool waiting on a background job runs it itself when no worker may
    std::atomic<bool> foreign_done{false};
    std::thread foreign([&] {
        j::Counter c;
        j::JobDesc f{"background", "test", [&] { foreign_done.store(true); }, &c};
        f.background = true;
        j::run(std::move(f));
        j::wait(c);
    });
    foreign.join();
    JAGE_CHECK(foreign_done.load());
    j::stop();

    // two workers: the starting thread waiting on a background job takes that job, its children run beside it
    j::start(2);
    j::Counter pair;
    std::atomic<int> children{0};
    j::JobDesc p{"background", "test", [&] {
        j::Counter inner;
        j::parallel_for(j::ParallelForDesc{"child", "test", 64, 4, [&](std::size_t, std::size_t) { children.fetch_add(1); }, &inner});
        j::wait(inner);
    }, &pair};
    p.background = true;
    j::run(std::move(p));
    j::wait(pair);
    JAGE_CHECK(children.load() == 16);
    j::stop();

    // stop with background jobs still queued: every one runs and no counter stays open
    j::start(4);
    j::Counter queued;
    std::atomic<int> ran_queued{0};
    for (int i = 0; i < 32; ++i) {
        j::JobDesc q{"background", "test", [&] { std::this_thread::sleep_for(std::chrono::microseconds(500)); ran_queued.fetch_add(1); }, &queued};
        q.background = true;
        j::run(std::move(q));
    }
    j::stop();
    JAGE_CHECK(ran_queued.load() == 32 && queued.done() && j::outstanding() == 0);
}

// What a person waits for runs before the background jobs queued earlier: a clicked object's scene behind a world's derivations.
JAGE_TEST(schedule, a_background_job_ahead_runs_before_the_queued_ones) {
    j::start(2);
    j::Counter all;
    std::atomic<bool> busy{false}, go{false};
    std::mutex m;
    std::vector<int> order;
    j::run({.name = "holds", .subsystem = "test", .fn = [&] { busy = true; while (!go) std::this_thread::yield(); }, .signal = &all, .background = true});
    while (!busy) std::this_thread::yield();
    const auto note = [&](int v) { return [&, v] { const std::lock_guard lock(m); order.push_back(v); }; };
    for (int i = 0; i < 8; ++i) j::run({.name = "queued", .subsystem = "test", .fn = note(i), .signal = &all, .background = true});
    j::run({.name = "ahead", .subsystem = "test", .fn = note(100), .signal = &all, .background = true, .ahead = true});
    go = true;
    while (!all.done()) std::this_thread::yield();
    j::stop();
    JAGE_CHECK(order.size() == 9 && order.front() == 100 && std::is_sorted(order.begin() + 1, order.end()));
}

JAGE_TEST(schedule, nested_phases_keep_the_outer_counters) {
    for (const unsigned workers : {1u, 4u, 0u}) {
        j::start(workers);
        std::mutex m;
        std::vector<int> order;
        const auto note = [&](int v) { std::lock_guard l(m); order.push_back(v); };
        const std::uint64_t a = 1, b = 2;
        const std::uint64_t ids_a[] = {a}, ids_b[] = {b};
        for (int round = 0; round < 50; ++round) {
            order.clear();
            std::vector<j::SystemDesc> outer;
            outer.push_back(j::SystemDesc{"outer-writer", "test", j::Access{{}, ids_a}, [&] {
                note(1);
                std::vector<j::SystemDesc> inner;
                inner.push_back(j::SystemDesc{"inner-writer", "test", j::Access{{}, ids_b}, [&] { note(10); }});
                inner.push_back(j::SystemDesc{"inner-reader", "test", j::Access{ids_b, {}}, [&] { note(11); }});
                inner.push_back(j::SystemDesc{"inner-late-writer", "test", j::Access{{}, ids_b}, [&] { note(12); }});
                j::Counter inner_done;
                j::schedule(inner, inner_done);
                j::wait(inner_done);
                note(2);
            }});
            outer.push_back(j::SystemDesc{"outer-reader", "test", j::Access{ids_a, {}}, [&] { note(3); }});
            outer.push_back(j::SystemDesc{"outer-late-writer", "test", j::Access{ids_b, ids_a}, [&] { note(4); }});
            j::Counter phase;
            j::schedule(outer, phase);
            j::wait(phase);
            JAGE_CHECK(order.size() == 7);
            auto index = [&](int v) { for (std::size_t i = 0; i < order.size(); ++i) if (order[i] == v) return i; return std::size_t{99}; };
            JAGE_CHECK(index(1) < index(10) && index(10) < index(11) && index(11) < index(12) && index(12) < index(2));
            JAGE_CHECK(index(2) < index(3) && index(2) < index(4) && index(3) < index(4));
        }
        JAGE_CHECK(j::outstanding() == 0);
        j::stop();
    }
}

// A managed Task's parallel_for: a thread outside a one-worker pool submits and waits while the only worker waits on that thread.
JAGE_TEST(outside, the_main_thread_moves_to_a_loader_thread_and_back) {
    j::start(4);
    JAGE_CHECK(j::current_worker() == 0);
    j::release_main();
    JAGE_CHECK(j::current_worker() == ~0u);
    std::atomic<int> items{0};
    std::atomic<unsigned> seen{7};
    {
        // the loader is worker 0 while it holds the pool's main thread, and its jobs run on the workers
        jage::test::Thread loader([&] {
            j::adopt_main();
            seen.store(j::current_worker());
            j::Counter c;
            j::parallel_for(j::ParallelForDesc{"loader-for", "test", 256, 4, [&items](std::size_t b, std::size_t e) { items.fetch_add(static_cast<int>(e - b)); }, &c});
            j::wait(c);
            j::release_main();
        });
        // meanwhile this thread is outside the pool and still runs what it submits
        j::Counter c;
        j::parallel_for(j::ParallelForDesc{"outside-for", "test", 64, 4, [&items](std::size_t b, std::size_t e) { items.fetch_add(static_cast<int>(e - b)); }, &c});
        j::wait(c);
        loader.join();
    }
    j::adopt_main();
    JAGE_CHECK(seen.load() == 0 && j::current_worker() == 0 && items.load() == 320);
    j::Counter c;
    j::parallel_for(j::ParallelForDesc{"main-for", "test", 64, 4, [&items](std::size_t b, std::size_t e) { items.fetch_add(static_cast<int>(e - b)); }, &c});
    j::wait(c);
    JAGE_CHECK(items.load() == 384);
    j::stop();
}

JAGE_TEST(outside, old_main_thread_is_foreign_after_pool_restarts_on_another_thread) {
    j::start(2);
    JAGE_CHECK(j::current_worker() == 0);
    std::atomic<bool> stopped{false};
    std::atomic<bool> proceed_start{false};
    std::atomic<bool> started_second{false};
    std::atomic<bool> proceed_stop{false};
    std::atomic<unsigned> second_worker{7};
    jage::test::Thread second([&] {
        j::stop();
        stopped.store(true, std::memory_order_release);
        while (!proceed_start.load(std::memory_order_acquire)) jage::platform::yield_thread();
        j::start(2);
        second_worker.store(j::current_worker(), std::memory_order_release);
        started_second.store(true, std::memory_order_release);
        while (!proceed_stop.load(std::memory_order_acquire)) jage::platform::yield_thread();
        j::stop();
    });
    while (!stopped.load(std::memory_order_acquire)) jage::platform::yield_thread();
    JAGE_CHECK(j::current_worker() == ~0u);
    proceed_start.store(true, std::memory_order_release);
    while (!started_second.load(std::memory_order_acquire)) jage::platform::yield_thread();
    JAGE_CHECK(second_worker.load(std::memory_order_acquire) == 0);
    JAGE_CHECK(j::current_worker() == ~0u);
    proceed_stop.store(true, std::memory_order_release);
    second.join();
    JAGE_CHECK(j::current_worker() == ~0u);
}

JAGE_TEST(outside, a_thread_outside_the_pool_runs_its_own_jobs_while_the_worker_waits_on_it) {
    j::start(1);
    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        std::atomic<int> items{0};
    } sh;
    jage::platform::ThreadHandle t;
    JAGE_CHECK(jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Work, 1 << 20, [](void* arg) {
        auto& s = *static_cast<Shared*>(arg);
        j::Counter c;
        j::parallel_for(j::ParallelForDesc{"task-for", "test", 64, 4, [&s](std::size_t b, std::size_t e) { s.items.fetch_add(static_cast<int>(e - b)); }, &c});
        j::wait(c);
        const std::lock_guard lock(s.m);
        s.done = true;
        s.cv.notify_all();
    }, &sh, t));
    bool finished = false;
    {
        // the worker blocks on the task, as managed code waiting on a Task does, without helping the pool
        std::unique_lock lock(sh.m);
        finished = sh.cv.wait_for(lock, std::chrono::seconds(20), [&] { return sh.done; });
    }
    JAGE_CHECK(finished && sh.items.load() == 64);
    if (finished) jage::platform::join_thread(t);
    else jage::platform::detach_thread(t);
    j::stop();
}

JAGE_TEST(stress, dependencies_released_while_they_finish) {
    Pool pool;
    std::atomic<long> ran{0};
    j::Counter outer;
    for (int t = 0; t < 64; ++t) {
        j::run(j::JobDesc{"spawner", "test", [&] {
                              for (int i = 0; i < 64; ++i) {
                                  auto first = std::make_shared<j::Counter>();
                                  j::Counter done;
                                  j::run(j::JobDesc{"first", "test", [] {}, first.get()});
                                  j::run(j::JobDesc{"second", "test", [&ran, first] { ran.fetch_add(1); }, &done, first.get()});
                                  j::wait(done);
                              }
                          }, &outer});
    }
    j::wait(outer);
    JAGE_CHECK(ran.load() == 64 * 64);
}

// the main thread never helps: only the finishing job's release can start the dependent
JAGE_TEST(stress, the_finishing_job_releases_its_dependents) {
    j::start(4);
    int stuck = 0;
    for (int round = 0; round < 200 && stuck == 0; ++round) {
        j::Counter first, second;
        std::atomic<bool> submitted{false}, ran{false};
        j::run(j::JobDesc{"first", "test", [&] { while (!submitted.load()) jage::platform::yield_thread(); }, &first});
        j::run(j::JobDesc{"second", "test", [&] { ran.store(true); }, &second, &first});
        submitted.store(true);
        const std::int64_t until = jage::platform::monotonic_ns() + 2'000'000'000;
        while (!ran.load() && jage::platform::monotonic_ns() < until) jage::platform::yield_thread();
        if (!ran.load()) ++stuck;
        j::wait(second);  // rescues a stuck dependent, so a failure ends instead of hanging
        j::wait(first);
    }
    JAGE_CHECK(stuck == 0);
    j::stop();
}

// only workers run what four threads outside the pool, the main thread and the jobs push: a lost wake leaves a batch unrun
JAGE_TEST(stress, small_batches_from_several_threads_never_lose_a_wake) {
    j::start(8);
    constexpr int kRounds = 2000;
    std::atomic<long> ran{0};
    std::atomic<int> stuck{0};
    const auto submit_rounds = [&](int seed) {
        const auto settle = [&](j::Counter& c) {
            const std::int64_t until = jage::platform::monotonic_ns() + 5'000'000'000;
            while (!c.done() && jage::platform::monotonic_ns() < until) jage::platform::yield_thread();
            if (!c.done()) stuck.fetch_add(1);
            j::wait(c);
        };
        for (int round = 0; round < kRounds; ++round) {
            j::Counter batch, child;
            const int n = 1 + (round + seed) % 6;
            for (int k = 0; k < n; ++k) j::run(j::JobDesc{"small", "test", [&ran] { ran.fetch_add(1); }, &batch});
            j::run(j::JobDesc{"parent", "test", [&ran, &child] {
                                  ran.fetch_add(1);
                                  j::run(j::JobDesc{"child", "test", [&ran] { ran.fetch_add(1); }, &child});
                              }, &batch});
            settle(batch);
            settle(child);
        }
    };
    const std::int64_t t0 = jage::platform::monotonic_ns();
    std::vector<std::thread> outside;
    for (int t = 1; t <= 4; ++t) outside.emplace_back(submit_rounds, t);
    submit_rounds(0);
    for (auto& t : outside) t.join();
    const double seconds = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e9;
    long expected = 0;
    for (int seed = 0; seed <= 4; ++seed)
        for (int round = 0; round < kRounds; ++round) expected += 1 + (round + seed) % 6 + 2;
    std::printf("    %ld jobs in %d rounds from five threads in %.2f s, %d waits outlived 5 s, %llu wakes\n", ran.load(), kRounds, seconds, stuck.load(), static_cast<unsigned long long>(j::stats().wakes));
    JAGE_CHECK(stuck.load() == 0 && ran.load() == expected);
    JAGE_CHECK(all_parked(7) && j::outstanding() == 0);
    jage::test::hang_guard("2 000 rounds from five threads", seconds, 120.0, "s");
    j::stop();
}

// the push lands while the only worker searches and parks; the main thread does not help
JAGE_TEST(stress, the_epoch_check_catches_a_push_while_the_only_worker_parks) {
    j::start(2);
    int stuck = 0;
    for (int round = 0; round < 2000 && stuck == 0; ++round) {
        std::atomic<bool> ending{false}, ran{false};
        j::Counter first, second;
        j::run(j::JobDesc{"first", "test", [&ending] { ending.store(true); }, &first});
        while (!ending.load()) {}
        for (volatile int k = 0; k < (round % 64) * 16; k = k + 1) {}  // sweeps the push across the worker's way to its park
        j::run(j::JobDesc{"second", "test", [&ran] { ran.store(true); }, &second});
        const std::int64_t until = jage::platform::monotonic_ns() + 2'000'000'000;
        while (!ran.load() && jage::platform::monotonic_ns() < until) jage::platform::yield_thread();
        if (!ran.load()) ++stuck;
        j::wait(second);
        j::wait(first);
    }
    JAGE_CHECK(stuck == 0);
    j::stop();
}

// the owner frees a counter as soon as it reads zero while a job waiting for it is pending
JAGE_TEST(stress, a_counter_is_not_touched_after_it_reaches_zero) {
    j::start(4);
    for (int round = 0; round < 2000; ++round) {
        auto c = std::make_unique<j::Counter>();
        j::Counter d;
        std::atomic<bool> waiter_submitted{false};
        j::run(j::JobDesc{"signaller", "test", [&] { while (!waiter_submitted.load()) jage::platform::yield_thread(); }, c.get()});
        j::run(j::JobDesc{"waiter", "test", [] {}, &d, c.get()});
        waiter_submitted.store(true);
        const std::int64_t until = jage::platform::monotonic_ns() + 10'000'000'000;
        while (!c->done() && jage::platform::monotonic_ns() < until) jage::platform::yield_thread();  // the main thread does not help: a worker runs the signaller
        j::wait(*c);
        c.reset();
        j::wait(d);
    }
    JAGE_CHECK(j::outstanding() == 0);
    j::stop();
}

JAGE_TEST(basic, a_signalled_counter_means_the_job_left_outstanding) {
    j::start(4);
    int late = 0;
    for (int round = 0; round < 100000; ++round) {
        j::Counter c;
        j::run(j::JobDesc{"short", "test", [] {}, &c});
        while (!c.done()) {}
        if (j::outstanding() != 0) ++late;
        j::wait(c);
    }
    std::printf("    %d of 100000 rounds still counted the job in outstanding() after its counter\n", late);
    JAGE_CHECK(late == 0);
    j::stop();
}

JAGE_TEST(idle, workers_park_and_wake_and_spin_when_asked) {
    JAGE_CHECK(j::idle_spin_ns() == j::kDefaultIdleSpinNs && j::kDefaultIdleSpinNs == 0);
    j::start(4);
    const auto wait_parked = [](unsigned n) { return all_parked(n); };
    JAGE_CHECK(wait_parked(3));
    // the main thread does not help: a parked worker has to wake for every job
    std::int64_t worst = 0;
    for (int round = 0; round < 500; ++round) {
        JAGE_CHECK(wait_parked(3));
        std::atomic<bool> done{false};
        j::Counter c;
        const std::int64_t t0 = jage::platform::monotonic_ns();
        j::run(j::JobDesc{"wake", "test", [&] { done.store(true); }, &c});
        while (!done.load()) {}
        worst = std::max(worst, jage::platform::monotonic_ns() - t0);
        j::wait(c);
    }
    std::printf("    a job pushed while every worker is parked starts within %.1f us (worst of 500)\n", static_cast<double>(worst) / 1e3);
    // a lower bound on the park time after the job: holds whatever the scheduler does
    constexpr std::int64_t kSpin = 300'000'000;
    j::set_idle_spin_ns(kSpin);
    JAGE_CHECK(wait_parked(3));
    std::atomic<std::int64_t> ended{0};
    j::Counter c;
    j::run(j::JobDesc{"spin", "test", [&] { ended.store(jage::platform::monotonic_ns()); }, &c});
    while (ended.load() == 0) {}
    JAGE_CHECK(wait_parked(3));
    const std::int64_t awake = jage::platform::monotonic_ns() - ended.load();
    std::printf("    with a 300 ms spin every worker was parked again %.1f ms after the job\n", static_cast<double>(awake) / 1e6);
    JAGE_CHECK(awake >= kSpin);
    j::wait(c);
    j::set_idle_spin_ns(0);
    j::stop();
    JAGE_CHECK(j::idle_spin_ns() == 0);
    j::set_idle_spin_ns(j::kDefaultIdleSpinNs);
}

// A parked pool has no wake pending; a wake left by a batch one worker drained is taken by a parked worker, which parks again: back to 0.
JAGE_TEST(idle, a_parked_pool_has_no_pending_wake) {
    j::start(4);
    JAGE_CHECK(all_parked(3) && j::park_state().pending == 0);
    std::atomic<int> ran{0};
    j::Counter c;
    for (int k = 0; k < 8; ++k) j::run(j::JobDesc{"pending", "test", [&ran] { ran.fetch_add(1); }, &c});
    j::wait(c);
    JAGE_CHECK(ran.load() == 8 && all_parked(3) && j::park_state().pending == 0 && j::park_state().parked == 3);
    j::stop();
}

JAGE_TEST(idle, a_parked_pool_sleeps_and_each_job_wakes_one_worker_at_most) {
    j::start(8);
    JAGE_CHECK(all_parked(7));
    const std::uint64_t asleep = j::stats().wakes;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const std::uint64_t idle = j::stats().wakes - asleep;
    constexpr int kRounds = 200;
    JAGE_CHECK(all_parked(7));
    const std::uint64_t before = j::stats().wakes;
    for (int round = 0; round < kRounds; ++round) {
        std::atomic<int> ran{0};
        j::Counter c;
        for (int k = 0; k < 3; ++k) j::run(j::JobDesc{"wake", "test", [&ran] { ran.fetch_add(1); }, &c});
        while (ran.load() < 3) {}  // the main thread does not help
        j::wait(c);
        JAGE_CHECK(all_parked(7));
    }
    const std::uint64_t woken = j::stats().wakes - before;
    std::printf("    %llu wakes in 200 ms of a parked pool of 8; %llu wakes for %d batches of 3 jobs\n", static_cast<unsigned long long>(idle), static_cast<unsigned long long>(woken), kRounds);
    // a worker that was woken in one round may count in the next: one more at the end
    JAGE_CHECK(idle == 0 && woken >= kRounds && woken <= 3 * kRounds + 1);
    j::stop();
}

// the main deque outgrows its array, single children race the last-job steal, four foreign threads push
JAGE_TEST(steal, every_job_runs_exactly_once_under_contention) {
    constexpr std::size_t kMain = 4000, kForeign = 5000, kThreads = 4;
    constexpr std::size_t kTotal = kMain + kMain / 2 + kThreads * kForeign;
    std::vector<std::atomic<std::uint8_t>> ran(kTotal);
    std::atomic<std::uint32_t> sink{0};
    const auto mark = [&](std::size_t id) {
        std::uint32_t x = static_cast<std::uint32_t>(id);
        for (int i = 0; i < 5000; ++i) x = x * 1664525u + 1013904223u;
        sink.fetch_add(x, std::memory_order_relaxed);
        ran[id].fetch_add(1, std::memory_order_relaxed);
    };
    j::start(8);
    j::Counter all;
    std::atomic<bool> go{false};
    std::vector<jage::test::Thread> foreign;
    foreign.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
        foreign.emplace_back([&, t] {
            for (std::size_t i = 0; i < kForeign; ++i) j::run(j::JobDesc{"foreign", "test", [&, id = kMain + kMain / 2 + t * kForeign + i] { mark(id); }, &all});
        });
    for (std::size_t i = 0; i < kMain; ++i)
        j::run(j::JobDesc{"parent", "test", [&, i] {
            while (!go.load(std::memory_order_acquire)) jage::platform::yield_thread();
            mark(i);
            if (i % 2 == 1) j::run(j::JobDesc{"child", "test", [&, id = kMain + i / 2] { mark(id); }, &all});
        }, &all});
    // every other worker steals one parent and holds it on the latch, so the steals happen however loaded the machine is
    const std::uint64_t thieves = j::worker_count() - 1;
    const std::int64_t until = jage::platform::monotonic_ns() + 120'000'000'000;
    while (j::stats().stolen < thieves && jage::platform::monotonic_ns() < until) jage::platform::yield_thread();
    const std::uint64_t stolen_on_the_latch = j::stats().stolen;
    go.store(true, std::memory_order_release);
    for (auto& t : foreign) t.join();
    j::wait(all);
    std::size_t wrong = 0;
    for (const auto& r : ran) wrong += r.load() != 1;
    const j::Stats stats = j::stats();
    std::printf("    %zu jobs, %llu of them stolen, the deque array doubled %llu times\n", kTotal, static_cast<unsigned long long>(stats.stolen), static_cast<unsigned long long>(stats.grown));
    JAGE_CHECK(wrong == 0 && j::outstanding() == 0 && stolen_on_the_latch >= thieves && stats.grown >= 4);
    j::stop();
}

// D19 section 4: 2 ms for a million entities on eight cores, times 2 for shared CI machines (best of 100 rounds there: 0.3 to 1.7 ms)
JAGE_TEST(bench, million_entity_integration_stays_inside_the_decision_bound) {
    constexpr double kBoundMs = 4.0;
    j::BenchOptions options;
    options.rounds = 100;
#ifdef JAGE_JOBS_TEST_SANITIZED
    options.rounds = 4;
#endif
    j::BenchResult r8, r16;
    const auto bench = [&] {
        JAGE_CHECK(j::bench_integration(8, options, r8) && j::bench_integration(16, options, r16));
        for (const j::BenchResult* r : {&r8, &r16})
            std::printf("    bench: %zu entities in %zu chunks, %zu jobs, on %u workers: best %.3f ms, median %.3f ms, one thread %.3f ms, %llu stolen\n", options.entities, r->chunks, r->jobs, r->workers, r->best_ms,
                        r->median_ms, r->serial_ms, static_cast<unsigned long long>(r->stolen));
        JAGE_CHECK(r8.consistent && r16.consistent);
        return r8.best_ms;
    };
#ifndef JAGE_JOBS_TEST_SANITIZED
    if (jage::platform::hardware_threads() >= 8) {
        jage::test::timing_bound("jobs.bench 8 workers", jage::test::Bound::Below, kBoundMs, "ms (the best of the rounds)", bench);
    } else {
        (void)bench();
        std::printf("    %u hardware threads: the 8-worker bound is reported, not asserted\n", jage::platform::hardware_threads());
    }
#else
    (void)bench();
    (void)kBoundMs;
#endif
}

// Bug: stop() in a job, on a worker or on the thread that helps in a wait, freed the worker the job runs on. A second process does each.
JAGE_TEST(exit, a_job_that_stops_its_pool_is_fatal) {
    const std::string_view none[] = {"exit"};
    for (const char* on : {"stop-on-worker", "stop-on-main"}) {
        jage::platform::ProcessResult res;
        JAGE_CHECK(jage::platform::set_env("JAGE_JOBS_EXIT_CHILD", on));
        JAGE_CHECK(!jage::test::run_process(jage::platform::executable_path(), none, res));  // it prints how the child ended
        JAGE_CHECK(res.stdout_text.find("in a job") != std::string::npos && res.stdout_text.find("stopped") == std::string::npos);
        JAGE_CHECK(res.stderr_text.find("fatal: a job stops the pool it runs in") != std::string::npos);
    }
    // a job that ran inline before the pool stood stops the one it started itself
    jage::platform::ProcessResult own;
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS_EXIT_CHILD", "stop-its-own"));
    JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), none, own) && own.exit_code == 0 && own.stdout_text.find("stopped its own pool, ran 2") != std::string::npos);
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS_EXIT_CHILD", ""));
}

// Process exit with the pool running, from main and from a worker; children in main.cpp.
JAGE_TEST(exit, process_exit_with_the_pool_running) {
    const std::string self = jage::platform::executable_path();
    const std::string_view none[] = {"exit"};
    jage::platform::ProcessResult res;
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS_EXIT_CHILD", "main"));
    JAGE_CHECK(jage::test::run_process(self, none, res, 3));
    const std::size_t at = res.stdout_text.find("ran-at-exit ");
    const int ran = at == std::string::npos ? -1 : std::atoi(res.stdout_text.c_str() + at + 12);
    std::printf("    main: %d of 20000 queued jobs ran\n", ran);
    JAGE_CHECK(ran >= 0 && ran < 20000);
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS_EXIT_CHILD", "worker"));
    JAGE_CHECK(jage::test::run_process(self, none, res, 4) && res.stdout_text.find("exit on worker 0\n") == std::string::npos && res.stdout_text.find("exit on worker") != std::string::npos);
    JAGE_CHECK(jage::platform::set_env("JAGE_JOBS_EXIT_CHILD", ""));
}

// A job a confined call queued reads no more than the call; the person's job that the call's thread runs while it waits is not held back.
JAGE_TEST(basic, a_job_runs_under_the_confinement_of_the_thread_that_queued_it) {
    const jage::test::TempDir in("jobs-in"), out("jobs-out");
    const std::string secret = out.child("s.txt");
    JAGE_CHECK(jage::platform::write_text(secret, "s"));
    bool confined = false, open = false;
    const auto reads = [&secret](bool& read) { return [&secret, &read] { std::string text; read = jage::platform::read_text(secret, text); }; };
    const jage::jobs::ScopedStart pool(2);
    jage::jobs::Counter done;
    jage::jobs::run({.fn = reads(open), .signal = &done});
    {
        const jage::platform::ConfinementScope held({{in.path()}, {}});
        jage::jobs::run({.fn = reads(confined), .signal = &done});
        jage::jobs::wait(done);
    }
    JAGE_CHECK(open && !confined);
}

namespace {
bool until(const std::function<bool()>& holds, double seconds = 10) {
    const std::int64_t end = jage::platform::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9);
    while (!holds()) {
        if (jage::platform::monotonic_ns() >= end) return false;
        jage::platform::sleep_ns(100'000);
    }
    return true;
}
bool until_hung(const std::function<bool()>& holds) {
    const jage::test::HangDeadline deadline;
    while (!holds() && deadline.open()) jage::platform::sleep_ns(100'000);
    return holds();
}
bool waits_blocked(unsigned n) { return until([n] { return j::park_state().blocked >= n; }); }

// What this thread runs at, a loan included: on macOS its base priority, elsewhere its level.
int runs_at() {
#if defined(__APPLE__)
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    const mach_port_t self = ::mach_thread_self();
    const kern_return_t got = ::thread_info(self, THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count);
    (void)::mach_port_deallocate(::mach_task_self(), self);
    return got == KERN_SUCCESS ? info.pth_priority : 0;
#else
    return jage::platform::current_thread_level();
#endif
}
}  // namespace

JAGE_TEST(wait, a_thread_that_waits_for_a_running_job_sleeps) {
    j::start(2);
    std::atomic<bool> started{false};
    j::Counter c;
    j::run(j::JobDesc{"held", "test", [&started] { started.store(true); jage::platform::sleep_ns(200'000'000); }, &c});
    JAGE_CHECK(until([&started] { return started.load(); }));
    const std::int64_t cpu = jage::platform::thread_cpu_ns(), at = jage::platform::monotonic_ns();
    j::wait(c);
    const double used = static_cast<double>(jage::platform::thread_cpu_ns() - cpu) / 1e6, waited = static_cast<double>(jage::platform::monotonic_ns() - at) / 1e6;
    std::printf("    %.2f ms of processor time in a wait of %.0f ms\n", used, waited);
#if !defined(__EMSCRIPTEN__)  // a wasm module has no processor clock: thread_cpu_ns counts the wall clock there
    jage::test::hang_guard("jobs.wait thread time of a wait that sleeps 200 ms", used, 20, "ms");
#endif
    j::stop();
}

JAGE_TEST(wait, a_blocked_wait_runs_the_job_no_other_thread_is_free_for) {
    j::start(2);
    std::atomic<bool> started{false}, ran{false};
    std::atomic<unsigned> on{~0u};
    bool blocked = false, helped = false;
    j::Counter held, second;
    j::run(j::JobDesc{"holds", "test", [&] {
                          started.store(true);
                          blocked = waits_blocked(1);
                          j::run(j::JobDesc{"second", "test", [&] { on.store(j::current_worker()); ran.store(true); }, &second});
                          helped = until([&ran] { return ran.load(); });
                      }, &held});
    JAGE_CHECK(until([&started] { return started.load(); }));
    j::wait(held);
    j::wait(second);
    JAGE_CHECK(blocked && helped && on.load() == 0);
    JAGE_CHECK(j::park_state().blocked == 0);
    j::stop();
}

JAGE_TEST(wait, a_condition_no_counter_holds_ends_the_wait_when_it_is_woken) {
    j::start(2);
    std::atomic<bool> set{false};
    bool blocked = false;
    j::Counter c;
    j::run(j::JobDesc{"sets", "test", [&] { blocked = waits_blocked(1); set.store(true); j::wake(&set); }, &c, nullptr, false, true});
    j::wait_until(&set, [&set] { return set.load(); });
    j::wait(c);
    JAGE_CHECK(blocked && set.load());
    j::stop();
}

// The frame waits for a background job, which waits for its own child on a second worker: both run at the frame's priority until they end.
JAGE_TEST(wait, a_waiting_thread_lends_its_priority_to_the_jobs_it_waits_for) {
    bool raised = false, child_raised = false, parent_raised = false, child_ran = false;
    int normal = 0, high = 0, after = 0;
    std::thread frame([&] {
        j::start(3);  // first: on Linux a thread takes the priority of the one that starts it
        raised = jage::platform::set_current_thread_priority(jage::platform::ThreadPriority::High);
        high = runs_at();
        j::Counter before, load, later;
        j::run(j::JobDesc{"before", "test", [&normal] { normal = runs_at(); }, &before, nullptr, false, true});
        (void)until([&before] { return before.done(); });
        raised = raised && high > normal;
        std::atomic<bool> load_started{false}, child_started{false};
        j::run(j::JobDesc{"load", "test", [&] {
                              load_started.store(true);
                              j::Counter child;
                              j::run(j::JobDesc{"child", "test", [&] {
                                                    child_started.store(true);
                                                    child_raised = until([&] { return runs_at() >= high; }, raised ? 10 : 0);
                                                }, &child});
                              child_ran = until([&child_started] { return child_started.load(); });
                              j::wait(child);
                              parent_raised = runs_at() >= high;
                          }, &load, nullptr, false, true});
        (void)until([&load_started] { return load_started.load(); });  // on a worker: the wait would run a queued one itself
        j::wait(load);
        j::run(j::JobDesc{"later", "test", [&after] { after = runs_at(); }, &later, nullptr, false, true});
        (void)until([&later] { return later.done(); });
        j::stop();
    });
    frame.join();
    std::printf("    a worker runs at %d, the waiting thread at %d, a worker after the wait at %d\n", normal, high, after);
    JAGE_CHECK(child_ran);
    if (!raised) { std::printf("    the system refuses High here: nothing to lend\n"); return; }
    JAGE_CHECK(child_raised && parent_raised);
    JAGE_CHECK(after == normal);
}

// A worker that waits inside a job at Normal runs a job the frame waits for at High; what it waits for itself stays at Normal.
JAGE_TEST(wait, a_loan_for_another_job_is_not_lent_on) {
    int normal = 0, high = 0, helped_at = 0, child_at = 0;
    bool raised = false, held = false;
    std::thread frame([&] {
        j::start(3);
        raised = jage::platform::set_current_thread_priority(jage::platform::ThreadPriority::High);
        high = runs_at();
        std::atomic<bool> child_started{false}, ready{false}, queued{false}, helping{false}, helped{false};
        j::Counter outer, urgent;
        j::run(j::JobDesc{"outer", "test", [&] {
                              j::Counter child;
                              j::run(j::JobDesc{"child", "test", [&] {
                                                    normal = runs_at();
                                                    child_started.store(true);
                                                    held = until([&] { return helped.load() && waits_blocked(1); }) && !until([&] { return runs_at() > normal; }, 0.2);
                                                    child_at = runs_at();
                                                }, &child});
                              (void)until([&] { return child_started.load(); });
                              ready.store(true);
                              (void)until([&] { return queued.load(); });
                              j::wait(child);
                          }, &outer, nullptr, false, true});
        (void)until([&] { return ready.load(); });
        j::run(j::JobDesc{"urgent", "test", [&] {
                              helping.store(true);
                              (void)until([&] { return runs_at() >= high; }, raised ? 10 : 0);
                              helped_at = runs_at();
                          }, &urgent});
        queued.store(true);
        (void)until([&] { return helping.load(); });
        j::wait(urgent);
        helped.store(true);
        (void)until([&] { return outer.done(); });
        j::stop();
    });
    frame.join();
    std::printf("    Normal %d, High %d: the urgent job ran at %d, the child of the job that helped with it at %d\n", normal, high, helped_at, child_at);
    if (!raised || high <= normal) { std::printf("    the system refuses High here: nothing to lend\n"); return; }
    JAGE_CHECK(helped_at >= high && held && child_at == normal);
}

// Two threads wait for one job, the second at a higher priority: it runs at the higher one.
JAGE_TEST(wait, the_highest_of_two_waiters_counts) {
    int normal = 0, high = 0, at = 0;
    bool raised = false;
    j::start(2);
    j::Counter shared;
    std::atomic<bool> started{false}, first{false};
    j::run(j::JobDesc{"shared", "test", [&] {
                          normal = runs_at();
                          started.store(true);
                          first.store(waits_blocked(1));
                          (void)waits_blocked(2);
                          (void)until([&] { return runs_at() > normal; }, raised ? 10 : 0);
                          at = runs_at();
                      }, &shared});
    (void)until([&started] { return started.load(); });
    std::thread frame([&] {
        (void)until([&first] { return first.load(); });
        raised = jage::platform::set_current_thread_priority(jage::platform::ThreadPriority::High);
        high = runs_at();
        j::wait(shared);
    });
    j::wait(shared);
    frame.join();
    j::stop();
    if (!raised || high <= normal) { std::printf("    the system refuses High here: nothing to lend\n"); return; }
    JAGE_CHECK(at >= high);
}

// The pool stops while a thread outside it waits for a job that is queued for nobody else.
JAGE_TEST(wait, a_blocked_wait_ends_when_the_pool_stops) {
    j::start(2);
    std::atomic<bool> go{false}, began{false};
    std::atomic<int> ended{0};
    j::Counter held;
    j::run(j::JobDesc{"held", "test", [&] { began.store(true); (void)until([&go] { return go.load(); }); }, &held, nullptr, false, true});
    JAGE_CHECK(until([&] { return began.load(); }));  // on the worker, or the wait outside the pool takes it
    std::thread outside([&] { j::wait(held); ++ended; });
    std::thread condition([&] { j::wait_until(&go, [&go] { return go.load(); }); ++ended; });
    JAGE_CHECK(waits_blocked(2));
    std::thread later([&go] { jage::platform::sleep_ns(20'000'000); go.store(true); });  // while stop() joins the worker that runs it
    j::stop();
    later.join();
    outside.join();
    condition.join();
    JAGE_CHECK(ended.load() == 2);
}

// The pool stops while a worker's job waits, in a way the pool does not see, for what needs a queued job: a thread outside the pool that
// waits for one queued before the stop or released after it began, or that job itself for either. Each ends without another worker.
JAGE_TEST(wait, a_pool_that_stops_runs_what_a_workers_job_waits_for) {
    enum class Way { Queued, Released, Itself, ItselfReleased };
    for (const Way way : {Way::Queued, Way::Released, Way::Itself, Way::ItselfReleased}) {
        const bool released = way == Way::Released || way == Way::ItselfReleased, itself = way == Way::Itself || way == Way::ItselfReleased;
        j::start(released ? 3 : 2);
        std::atomic<bool> busy{!released}, queued{false}, reached{false}, ended{false};
        j::Counter all, before, behind;
        if (released) {
            j::run(j::JobDesc{"before", "test", [&] {
                                  busy.store(true);
                                  while (j::started()) jage::platform::sleep_ns(100'000);
                                  jage::platform::sleep_ns(50'000'000);  // stop() has run what was queued
                              }, &before});
            JAGE_CHECK(until([&] { return busy.load(); }));
        }
        j::run(j::JobDesc{"holds", "test", [&] {
                              j::run(j::JobDesc{"behind", "test", [] {}, &behind, released ? &before : nullptr});
                              queued.store(true);
                              ended.store(until_hung([&] { return itself ? behind.done() : reached.load(); }));
                          }, &all});
        JAGE_CHECK(until([&] { return queued.load(); }));
        std::thread outside([&] {
            if (itself) return;
            j::wait(behind);
            reached.store(true);
        });
        JAGE_CHECK(itself || waits_blocked(1));
        j::stop();
        outside.join();
        JAGE_CHECK(ended.load() && behind.done() && all.done());
    }
}

// Three waits sleep and one is woken for a background job's child it does not run: its wait ends with another job or without any and its
// job goes on, or the other job lasts until the child has run. The main thread, slow to wake, may not run the child; the third wait may.
JAGE_TEST(stress, a_wait_that_ends_passes_on_the_job_it_was_woken_for) {
#if defined(JAGE_JOBS_TEST_SANITIZED)
    constexpr int kRounds = 300;
#else
    constexpr int kRounds = 3000;
#endif
    int lost = 0, rounds = 0;
    std::thread frame([&] {
        j::start(4);
        (void)jage::platform::set_current_thread_priority(jage::platform::ThreadPriority::Low);
        for (; rounds < kRounds && lost == 0; ++rounds) {
            std::atomic<bool> third_in{false}, child_ran{false}, other_ran{false}, over{false};
            std::atomic<std::int64_t> other_queued{0};
            enum class Other { Ends, Lasts, None };
            const Other kind = static_cast<Other>(rounds % 3);
            j::Counter all, jobs;
            j::run(j::JobDesc{"third", "test", [&] { third_in.store(true); j::wait_until(&child_ran, [&] { return child_ran.load(); }); }, &all});
            (void)until([&] { return third_in.load() && waits_blocked(1); });
            j::run(j::JobDesc{"first", "test", [&] {
                                  j::wait_until(&other_ran, [&] { return other_ran.load(); });
                                  if (kind != Other::Lasts) (void)until([&] { return child_ran.load(); });  // its thread is busy and looks for no other job
                              }, &all});
            (void)waits_blocked(2);
            j::run(j::JobDesc{"queues", "test", [&, delay = rounds % 16 * 1000] {
                                  while (other_queued.load() == 0) {}
                                  while (jage::platform::monotonic_ns() < other_queued.load() + delay) {}
                                  j::run(j::JobDesc{"child", "test", [&] { child_ran.store(true); j::wake(&child_ran); }, &jobs});
                                  if (kind == Other::None) { other_ran.store(true); j::wake(&other_ran); }
                                  if (!until_hung([&] { return child_ran.load(); })) { ++lost; child_ran.store(true); j::wake(&child_ran); }
                                  over.store(true);
                                  j::wake(&over);
                              }, &all, nullptr, false, true});
            std::thread other([&] {
                (void)waits_blocked(3);
                if (kind != Other::None) j::run(j::JobDesc{"other", "test", [&] {
                                      other_ran.store(true);
                                      j::wake(&other_ran);
                                      if (kind == Other::Lasts) (void)until_hung([&] { return child_ran.load(); });
                                  }, &jobs});
                other_queued.store(jage::platform::monotonic_ns());
            });
            j::wait_until(&over, [&] { return over.load(); });
            other.join();
            j::wait(all);
            j::wait(jobs);
        }
        j::stop();
    });
    frame.join();
    std::printf("    %d rounds, %d jobs left lying beside a wait that may run them\n", rounds, lost);
    JAGE_CHECK(lost == 0);
}

// The other worker queues a job only the waiting thread can run, at delays swept across the end of its short look and its way to sleep.
JAGE_TEST(stress, a_job_queued_while_a_wait_goes_to_sleep_is_run) {
#if defined(JAGE_JOBS_TEST_SANITIZED)
    constexpr int kRounds = 1000;
#else
    constexpr int kRounds = 6000;
#endif
    j::start(2);
    const std::uint64_t blocks = j::stats().blocks;
    int missed = 0;
    for (int round = 0; round < kRounds && missed == 0; ++round) {
        std::atomic<std::int64_t> from{0};
        std::atomic<bool> started{false}, ran{false};
        j::Counter held, second;
        j::run(j::JobDesc{"holds", "test", [&] {
                              started.store(true);
                              while (from.load() == 0) {}
                              const std::int64_t at = from.load() + static_cast<std::int64_t>(round) * 30'000 / kRounds;
                              while (jage::platform::monotonic_ns() < at) {}
                              j::run(j::JobDesc{"second", "test", [&ran] { ran.store(true); }, &second});
                              for (const jage::test::HangDeadline deadline; !ran.load() && deadline.open();) {}
                              if (!ran.load()) ++missed;
                          }, &held});
        while (!started.load()) {}
        from.store(jage::platform::monotonic_ns());
        j::wait(held);
        j::wait(second);
    }
    std::printf("    %d jobs queued on a wait's way to sleep, %llu waits blocked, %d jobs slept past\n", kRounds, static_cast<unsigned long long>(j::stats().blocks - blocks), missed);
    JAGE_CHECK(missed == 0);
    j::stop();
}

// Waits that end while a job is queued, jobs queued while a wait goes to sleep, and waits inside jobs, at delays around the short look.
JAGE_TEST(stress, blocked_waits_never_lose_a_wake) {
#if defined(JAGE_JOBS_TEST_SANITIZED)
    constexpr int kRounds = 400;
#else
    constexpr int kRounds = 1500;
#endif
    j::start(4);
    const std::uint64_t blocks = j::stats().blocks;
    std::atomic<long> ran{0}, moved{0};
    std::atomic<bool> over{false};
    std::thread watch([&] {
        long last = -1;
        for (int still = 0; !over.load(); ) {
            jage::platform::sleep_ns(100'000'000);
            const long now = moved.load();
            still = now == last ? still + 1 : 0;
            last = now;
            if (still < 300) continue;
            std::printf("    no round ended for 30 s after %ld: a wake was lost\n", now);
            std::fflush(stdout);
            std::_Exit(3);
        }
    });
    const auto rounds = [&](unsigned seed) {
        std::uint32_t r = seed * 2654435761u + 1;
        const auto pause = [&r] {
            r = r * 1664525u + 1013904223u;
            return static_cast<std::int64_t>((r >> 16) % 60) * 1000;
        };
        for (int round = 0; round < kRounds; ++round) {
            j::Counter first, all;
            const std::int64_t a = pause(), b = pause(), c = pause();
            j::run(j::JobDesc{"first", "test", [&ran, a] { jage::platform::sleep_ns(a); ran.fetch_add(1); }, &first});
            for (int k = 0; k < 2; ++k)
                j::run(j::JobDesc{"nested", "test", [&ran, b, c, k] {
                                      j::Counter inner;
                                      for (int i = 0; i < 2; ++i) j::run(j::JobDesc{"inner", "test", [&ran, c, i] { jage::platform::sleep_ns(i == 0 ? c : 0); ran.fetch_add(1); }, &inner});
                                      jage::platform::sleep_ns(k == 0 ? b : 0);
                                      j::wait(inner);
                                      ran.fetch_add(1);
                                  }, &all, k == 0 ? &first : nullptr});
            j::wait(all);
            moved.fetch_add(1);
        }
    };
    std::vector<std::thread> outside;
    for (unsigned t = 1; t <= 3; ++t) outside.emplace_back(rounds, t);
    rounds(0);
    for (auto& t : outside) t.join();
    over.store(true);
    watch.join();
    std::printf("    %ld jobs in %d rounds from four threads, %llu waits blocked\n", ran.load(), kRounds, static_cast<unsigned long long>(j::stats().blocks - blocks));
    JAGE_CHECK(ran.load() == 4L * kRounds * 7 && j::park_state().blocked == 0 && j::outstanding() == 0);
    j::stop();
}

// A job submitted before a project's folder closed makes nothing below it, nor do its own jobs; one that wrote before holds the end up.
JAGE_TEST(wait, a_job_older_than_the_closing_of_a_folder_writes_nothing_below_it) {
    namespace p = jage::platform;
    const jage::test::TempDir dir("closed-folder");
    const std::string root = dir.child("game"), beside = dir.child("game-2");
    JAGE_CHECK(p::create_directories(root) && p::create_directories(beside));
    const Pool pool;
    const jage::test::HangDeadline wait(60);
    std::atomic<bool> go{false}, wrote{false}, writer_ended{false};
    std::atomic<int> refused{0};
    j::Counter old, child, late;
    auto open = std::make_unique<p::OpenFolder>(root);
    j::run({.name = "writer", .fn = [&] {
        JAGE_CHECK(p::write_text(p::join(root, "first"), "1"));
        wrote = true;
        while (p::write_text(p::join(root, "first"), "2") && wait.open()) p::sleep_ns(1'000'000);
        p::sleep_ns(20'000'000);
        writer_ended = true;
    }, .signal = &old, .background = true});
    const auto tries = [&] {
        if (!p::write_text(p::join(root, "late"), "x") && !p::create_directories(p::join(root, "cache/late")) && !p::remove_file(p::join(root, "first"))) ++refused;
        JAGE_CHECK(p::closed_to_this_job(p::join(root, "late")) && !p::closed_to_this_job(beside) && p::write_text(p::join(beside, "late"), "x"));
    };
    j::run({.name = "old", .fn = [&] {
        while (!go && wait.open()) p::sleep_ns(1'000'000);
        tries();
        j::run({.name = "old's own", .fn = tries, .signal = &child});
    }, .signal = &old, .background = true});
    while (!wrote && wait.open()) p::sleep_ns(1'000'000);
    open.reset();  // waits for the writer alone
    JAGE_CHECK(writer_ended && !go && !p::closed_to_this_job(root) && p::write_text(p::join(root, "own"), "x"));
    go = true;
    j::wait(old);
    j::wait(child);
    j::run({.name = "newer", .fn = [&] { JAGE_CHECK(p::write_text(p::join(root, "newer"), "x")); }, .signal = &late});
    j::wait(late);
    JAGE_CHECK(refused == 2 && wait.open() && p::exists(p::join(root, "first")) && p::exists(p::join(root, "newer")) && !p::exists(p::join(root, "late")) && !p::exists(p::join(root, "cache")));
}
