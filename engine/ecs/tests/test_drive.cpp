// Worlds driven by job workers (manual chapter 06, "Many worlds").
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

#include <atomic>
#include <memory>
#include <vector>

namespace e = jage::ecs;
namespace j = jage::jobs;

struct DriveMark {
    std::int64_t step = 0;
};
JAGE_COMPONENT(DriveMark, 1) { b.internal(); JAGE_FIELD(step); }

namespace {

// ecs-churn with a host record before every step, hashed after every step.
std::vector<std::uint64_t> churn_with_host_records(std::uint64_t seed, std::uint64_t steps, e::PhaseExecution execution, unsigned* worker_seen = nullptr) {
    const e::Scenario* s = e::find_scenario("ecs-churn");
    std::vector<std::uint64_t> hashes;
    if (s == nullptr) return hashes;
    e::World w;
    const e::WorldDriver driver(w);
    w.set_phase_execution(execution);
    const std::unique_ptr<e::ScenarioRun> run = s->create(w, seed, 300);
    for (std::uint64_t k = 1; k <= steps; ++k) {
        e::CommandBuffer& cb = w.commands();
        const e::Entity mark = cb.create<DriveMark>();
        cb.set(mark, DriveMark{static_cast<std::int64_t>(k)});
        e::step_world(w, *run, k);
        hashes.push_back(e::world_hash(w));
    }
    if (worker_seen != nullptr) *worker_seen = j::current_worker();
    return hashes;
}

// Runs `fn` as a job and waits without helping, so a pool worker (never the main thread) runs it.
template <typename Fn> void on_a_worker(Fn&& fn) {
    std::atomic<bool> done{false};
    j::run(j::JobDesc{"drive-test", "test", [&] { fn(); done.store(true, std::memory_order_release); }});
    while (!done.load(std::memory_order_acquire)) jage::platform::yield_thread();
}

}  // namespace

JAGE_TEST(drive, a_world_driven_by_a_job_worker_hashes_like_the_main_thread) {
    j::start(4);
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    for (const e::PhaseExecution execution : {e::PhaseExecution::Parallel, e::PhaseExecution::Inline, e::PhaseExecution::Auto}) {
        const std::vector<std::uint64_t> main = churn_with_host_records(11, 60, execution);
        std::vector<std::uint64_t> driven;
        unsigned worker = 0;
        on_a_worker([&] { driven = churn_with_host_records(11, 60, execution, &worker); });
        JAGE_CHECK(worker != 0 && worker != ~0u);
        JAGE_CHECK(main.size() == 60 && driven == main);
    }
    // no record landed outside a scope: the driving worker records as the world's main thread
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
    j::stop();
}

// A chunk call's Error goes to its world's error scope, whichever thread runs it.
JAGE_TEST(drive, chunk_errors_go_to_the_world_error_scope) {
    j::start(4);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic&, void*) {}, nullptr);
    e::World w;
    for (int i = 0; i < 12000; ++i) (void)w.create<DriveMark>();
    e::Query q(w, e::QueryDesc{{e::type_id<DriveMark>()}, {}, {}, {}, false});
    std::vector<e::SystemDesc> systems;
    systems.push_back(e::SystemDesc{"err", "test", &q, {e::type_id<DriveMark>()}, [](e::World&, e::ChunkView&, void*) {
        jage::platform::sleep_ns(3'000'000);
        jage::core::emit(jage::core::Severity::Error, "test", "chunk error of world a");
    }, nullptr, {}});
    const std::size_t chunks = q.chunks().size();
    JAGE_CHECK(chunks >= 6);
    w.set_phase_execution(e::PhaseExecution::Parallel);
    jage::core::ThreadErrorScope a;
    w.set_error_scope(&a);
    std::atomic<bool> helping{false}, phase_done{false};
    std::atomic<std::uint64_t> b_errors{~0ull};
    j::Counter other;
    j::run(j::JobDesc{"other-driver", "test", [&] {
        jage::core::ThreadErrorScope b;  // the scope of the run this worker drives
        helping.store(true);
        while (!phase_done.load()) (void)j::help_once();
        b_errors.store(b.errors());
    }, &other});
    while (!helping.load()) jage::platform::yield_thread();
    e::run_systems(w, systems);
    phase_done.store(true);
    j::wait(other);
    JAGE_CHECK(a.errors() == chunks && a.first_error() == "chunk error of world a");
    JAGE_CHECK(b_errors.load() == 0);
    jage::test::install_sink();
    j::stop();
}
