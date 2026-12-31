// The bench session's steady steps allocate nothing (manual 02, "Bench scenes"), counted by the allocation watch.
#include <cstdio>
#include <string>

#include "jage/core/bench.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;
namespace ta = jage::test_alloc;

namespace {

ta::Allocations g_steady;

// eight warm-up steps make every channel; the 64 measured steps after them report the same four names
core::BenchOutcome steady(core::BenchSession& s, const void*, std::string&) {
    s.loaded();
    while (s.begin_step()) {
        if (s.step() == s.setup().warmup) ta::start();
        s.end_step();
        s.counter("draws", 7);
        s.counter("visible", 9);
        s.gpu_pass(s.step(), "shadow", 1000);
        s.gpu_pass(s.step(), "forward", 2000);
    }
    g_steady = ta::stop();
    return core::BenchOutcome::Ran;
}

}  // namespace

JAGE_TEST(bench_alloc, sixty_four_steady_steps_with_reports_allocate_nothing) {
    const core::BenchScene scene{.name = "test/steady", .subsystem = "core", .product = "engine", .summary = "", .steps = 64, .warmup = 8, .run = &steady};
    core::BenchOptions o;
    o.cpu_zones = false;
    o.machine = "m1";
    core::json::Value record;
    std::string error;
    JAGE_CHECK(core::run_bench_scene(scene, o, record, error) == core::BenchOutcome::Ran);
    if (!ta::counts()) {
        std::printf("    %s: skipped\n", ta::not_counted());
        return;
    }
    std::printf("    64 steady steps with four reports each: %llu allocations, %llu bytes\n", static_cast<unsigned long long>(g_steady.count), static_cast<unsigned long long>(g_steady.bytes));
    JAGE_CHECK(g_steady.count == 0);
}
