#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace {

std::atomic<int> g_ran{0};

void report_at_exit() { std::printf("ran-at-exit %d\n", g_ran.load()); std::fflush(stdout); }

// Child of `jobs.exit`: the pool is stopped inside a job, on a worker or on the main thread that helps, which must end the process.
int stop_child(bool main) {
    jage::jobs::start(main ? 1 : 2);
    std::atomic<bool> ran{false};
    jage::jobs::Counter c;
    jage::jobs::run(jage::jobs::JobDesc{"stops", "test", [&ran] {
        std::printf("in a job on worker %u\n", jage::jobs::current_worker());
        std::fflush(stdout);
        jage::jobs::stop();
        std::printf("stopped\n");
        std::fflush(stdout);
        ran.store(true);
    }, &c});
    if (main) jage::jobs::wait(c);
    while (!ran.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::_Exit(0);
}

// Child of `jobs.exit`: a job that runs inline, as no pool stands, starts one of its own, waits for a job of it and stops it.
int own_pool_child() {
    std::atomic<int> ran{0};
    jage::jobs::run(jage::jobs::JobDesc{"inline", "test", [&ran] {
        jage::jobs::start(2);
        jage::jobs::Counter c;
        jage::jobs::run(jage::jobs::JobDesc{"inside", "test", [&ran] { ran.fetch_add(1); }, &c});
        jage::jobs::wait(c);
        jage::jobs::stop();
        ran.fetch_add(1);
    }});
    std::printf("stopped its own pool, ran %d\n", ran.load());
    std::fflush(stdout);
    std::_Exit(ran.load() == 2 && !jage::jobs::started() ? 0 : 1);
}

// Child of `jobs.exit`: exit(3) from main or exit(4) inside a job on a worker, with 20000 jobs queued.
int exit_child(const std::string& mode) {
    if (mode == "stop-its-own") return own_pool_child();
    if (mode.starts_with("stop-")) return stop_child(mode == "stop-on-main");
    std::atexit(&report_at_exit);  // registered before start: runs after the pool's exit handler
    jage::jobs::start(4);
    if (mode == "worker") {
        // park every spawned worker first, so that the push signals the wake condition variable
        const std::int64_t until = jage::platform::monotonic_ns() + 10'000'000'000;
        while (jage::jobs::parked_workers() + 1 < jage::jobs::worker_count() && jage::platform::monotonic_ns() < until) jage::platform::yield_thread();
        jage::jobs::run(jage::jobs::JobDesc{"exit", "test", [] {
            std::printf("exit on worker %u\n", jage::jobs::current_worker());
            std::fflush(stdout);
            std::exit(4);
        }});
        for (;;) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int i = 0; i < 20000; ++i)
        jage::jobs::run(jage::jobs::JobDesc{"slow", "test", [] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); g_ran.fetch_add(1); }});
    std::printf("queued, ran %d\n", g_ran.load());
    std::fflush(stdout);
    std::exit(3);
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode;
    if (jage::platform::get_env("JAGE_JOBS_EXIT_CHILD", mode) && !mode.empty()) return exit_child(mode);
    return jage::test::run(argc, argv);
}
