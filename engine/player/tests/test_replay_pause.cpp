#include <atomic>
#include <cstdint>

#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "replay_pause.hpp"

namespace {
namespace d = jage::player::detail;

// Until `done` or the deadline of a hung test.
template <class Done>
void until(const Done& done) {
    for (const jage::test::HangDeadline deadline; !done() && deadline.open();) jage::platform::sleep_ns(1'000'000);
}
}  // namespace

// Bug: the list made beside play went on while play waited for a form of its own, so what was on screen shared the driver's compiler with it.
JAGE_TEST(replay_pause, the_list_waits_for_what_play_had_asked_for_and_not_for_what_it_asks_meanwhile) {
    d::ReplayPause pause;
    std::atomic<std::uint64_t> made{0};
    pause.play_asked(3, 1);
    jage::test::Thread list([&] { for (int i = 0; i < 3 && pause.pass(); ++i) made.fetch_add(1); });
    until([&] { return pause.pauses() == 1 || made.load() != 0; });
    JAGE_CHECK(pause.pauses() == 1 && made.load() == 0);
    // the one it waited for is there and play asked for two more: one of the list goes ahead, the next one waits again
    pause.play_asked(5, 2);
    until([&] { return pause.pauses() == 2 || made.load() > 1; });
    JAGE_CHECK(pause.pauses() == 2 && made.load() == 1);
    pause.play_asked(5, 0);
    list.join();
    JAGE_CHECK(pause.pauses() == 2 && made.load() == 3);
}

// Bug: a world that no camera drew any more kept its last number, so the list stood still and a scene that waits for the pipelines never went on.
JAGE_TEST(replay_pause, what_the_world_holds_out_of_view_holds_the_list_only_after_a_frame_that_drew_the_world) {
    d::ReplayPause pause;
    const jage::rhi::LazyWork drawn{4, 0}, unseen{6, 5};
    pause.play_asked(drawn, unseen, true);
    std::atomic<bool> passed{false};
    jage::test::Thread list([&] { passed.store(pause.pass()); });
    until([&] { return pause.pauses() == 1 || passed.load(); });
    JAGE_CHECK(pause.pauses() == 1 && !passed.load());
    pause.play_asked(drawn, unseen, false);
    until([&] { return passed.load(); });
    JAGE_CHECK(passed.load());
    pause.end();
    list.join();
}

JAGE_TEST(replay_pause, a_worker_that_is_replaced_and_counts_anew_frees_a_list_that_waits) {
    d::ReplayPause pause;
    pause.play_asked(9, 2);
    std::atomic<bool> passed{false};
    jage::test::Thread list([&] { passed.store(pause.pass()); });
    until([&] { return pause.pauses() == 1; });
    JAGE_CHECK(!passed.load());
    pause.play_asked(0, 0);
    until([&] { return passed.load(); });
    JAGE_CHECK(passed.load());
    pause.end();
    list.join();
}

JAGE_TEST(replay_pause, the_end_of_the_run_frees_a_list_that_waits) {
    d::ReplayPause pause;
    pause.play_asked(1, 1);
    std::atomic<bool> passed{true};
    jage::test::Thread list([&] { passed.store(pause.pass()); });
    until([&] { return pause.pauses() == 1; });
    pause.end();
    list.join();
    JAGE_CHECK(!passed.load() && !pause.pass());
    // a host that starts once more counts from the beginning
    pause.begin();
    JAGE_CHECK(pause.pass() && pause.pauses() == 0);
}
