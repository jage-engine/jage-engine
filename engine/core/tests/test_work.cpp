// work (manual 02, "Long work"): what runs, how far it is, and a Cancel that reaches the thread doing it.
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "jage/core/work.hpp"
#include "jage/test/test.hpp"

namespace co = jage::core;

JAGE_TEST(work, a_thread_reports_steps_and_counts_and_hears_the_cancel) {
    JAGE_CHECK(co::running_work().empty());
    std::atomic<int> at{0};
    std::atomic<bool> heard{false};
    const auto until = [&](int value) { while (at.load(std::memory_order_acquire) < value) std::this_thread::yield(); };
    jage::test::Thread worker([&, held = std::make_shared<co::Work>("Import models", true)]() mutable {
        co::Work work = std::move(*held);
        work.step("read", 3, 12);
        at.store(1, std::memory_order_release);
        while (!work.cancelled()) std::this_thread::yield();
        heard.store(true, std::memory_order_release);
        work.step("taken back");
        at.store(2, std::memory_order_release);
        until(3);
    });
    until(1);
    std::vector<co::WorkState> running = co::running_work();
    JAGE_CHECK(running.size() == 1 && running[0].title == "Import models" && running[0].step == "read" && running[0].done == 3 && running[0].total == 12 && running[0].cancellable && !running[0].cancel_asked);
    JAGE_CHECK(!running.empty() && co::cancel_work(running[0].id));
    until(2);
    running = co::running_work();
    JAGE_CHECK(heard.load() && running.size() == 1 && running[0].cancel_asked && running[0].step == "taken back" && running[0].total == 0);
    at.store(3, std::memory_order_release);
    worker.join();
    JAGE_CHECK(co::running_work().empty() && !co::cancel_work(running.empty() ? 0 : running[0].id));
    co::Work own("Save");  // no person can stop it, the one who began it can
    own.cancel();
    JAGE_CHECK(own.cancelled() && co::running_work().size() == 1 && co::running_work()[0].cancel_asked && !co::running_work()[0].cancellable);
}

namespace {
std::atomic<int> g_woken{0};
}  // namespace

// A loop may report every turn: the revision moves with whole percents, and each move wakes the shell once
JAGE_TEST(work, the_revision_moves_with_whole_percents_and_wakes_the_shell) {
    co::set_work_listener([]() noexcept { g_woken.fetch_add(1); });
    {
        co::Work first("Bake"), fixed("Open project");
        JAGE_CHECK(co::running_work().size() == 2 && co::running_work()[0].title == "Open project" && !co::cancel_work(co::running_work()[0].id));
        first.step("chunks", 0, 100000);
        const std::uint64_t before = co::work_revision();
        for (std::uint64_t i = 1; i <= 100000; ++i) first.advance(i);
        JAGE_CHECK(co::work_revision() == before + 100 && co::running_work()[1].done == 100000);
        fixed = std::move(first);  // the one it held ends, the moved one goes on once
        JAGE_CHECK(co::running_work().size() == 1 && co::running_work()[0].title == "Bake");
    }
    JAGE_CHECK(co::running_work().empty() && g_woken.load() > 100);
    co::set_work_listener(nullptr);
    const int woken = g_woken.load();
    { const co::Work quiet("Quiet"); }
    JAGE_CHECK(g_woken.load() == woken);
}
