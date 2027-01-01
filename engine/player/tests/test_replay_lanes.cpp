#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "../src/replay_lanes.hpp"
#include "../src/replay_pause.hpp"
#include "../src/stop_at_exit.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace d = jage::player::detail;
constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::uint64_t kMiB = 1u << 20;

// A machine of 16 cores after `seconds` in which `busy` of them worked all the time.
d::ReplayLook machine(const d::ReplayLook& before, std::int64_t busy, std::uint64_t free_mib = 8192, std::int64_t seconds = 1) {
    d::ReplayLook now = before;
    now.cpu.known = true;
    now.cpu.busy_ns += busy * seconds * kSecond;
    now.cpu.total_ns += 16 * seconds * kSecond;
    now.free_bytes = free_mib * kMiB;
    now.now_ns += seconds * kSecond;
    return now;
}

// Until `done` or the deadline of a hung test, one for all its waits.
template <class Done>
void until(const jage::test::HangDeadline& deadline, const Done& done) {
    while (!done() && deadline.open()) jage::platform::sleep_ns(1'000'000);
}

// A machine whose cores are all free: at the first look after a piece there is room for every lane the driver takes.
d::ReplayLanes::Look free_machine() {
    return [asked = std::make_shared<std::atomic<std::int64_t>>(0)] {
        d::ReplayLook look;
        const std::int64_t n = asked->fetch_add(1);
        look.cpu = {0, 64 * n * kSecond, true};
        look.now_ns = n * kSecond;
        return look;
    };
}
}  // namespace

JAGE_TEST(replay_lanes, the_width_is_what_the_cores_leave_free_beside_the_game_but_one) {
    d::ReplayLook at = machine({}, 0);
    d::ReplayWidth width(14, at);
    JAGE_CHECK(width.lanes() == 1);
    // one lane and a game on two cores: 13 are idle
    width.look(at = machine(at, 3), kSecond);
    JAGE_CHECK(width.lanes() == 13);
    // the game loads on eight cores, seven are the lanes' own and one is idle
    width.look(at = machine(at, 15), kSecond + 7 * kSecond);
    JAGE_CHECK(width.lanes() == 7);
    // every core is the game's and the lanes stand
    width.look(at = machine(at, 16), 8 * kSecond);
    JAGE_CHECK(width.lanes() == 1);
    // no more than the driver compiles at once, and two looks in a row are one
    width.look(at = machine(at, 0), 8 * kSecond);
    JAGE_CHECK(width.lanes() == 14);
    d::ReplayLook soon = at;
    soon.now_ns += kSecond / 100;
    width.look(soon, 8 * kSecond);
    JAGE_CHECK(width.lanes() == 14);
    // the game takes every core while 14 lanes are at work and only wait for one: half of them go at each look
    std::int64_t worked = 8 * kSecond;
    for (const std::uint32_t left : {7u, 3u, 1u, 1u}) {
        worked += width.lanes() * kSecond;
        width.look(at = machine(at, 16), worked);
        JAGE_CHECK(width.lanes() == left);
    }
    // a system that does not count its cores' time
    d::ReplayWidth blind(14, {});
    blind.look({{}, {}, kSecond}, 0);
    JAGE_CHECK(blind.lanes() == 1);
}

JAGE_TEST(replay_lanes, the_width_falls_to_one_while_less_memory_stays_free_than_went) {
    d::ReplayLook at = machine({}, 0, 4096);
    d::ReplayWidth width(14, at);
    width.look(at = machine(at, 1, 3000), kSecond);
    JAGE_CHECK(width.lanes() == 14);
    // the driver's processes grew: 2196 MiB went and 1900 are left
    width.look(at = machine(at, 14, 1900), 14 * kSecond);
    JAGE_CHECK(width.lanes() == 1);
    width.look(at = machine(at, 1, 3500), 15 * kSecond);
    JAGE_CHECK(width.lanes() == 14);
}

JAGE_TEST(replay_lanes, the_pieces_are_made_side_by_side_each_once_and_never_more_than_the_driver_takes) {
    d::ReplayLanes lanes(4, free_machine());
    const jage::test::HangDeadline deadline;
    std::vector<std::atomic<int>> made(40);
    std::atomic<int> at_work{0}, most{0};
    const bool whole = lanes.run(made.size(), [&](std::size_t i) {
        const int now = at_work.fetch_add(1) + 1;
        for (int seen = most.load(); now > seen && !most.compare_exchange_weak(seen, now);) {}
        // the first one is made alone, those after it wait until four are at work
        if (i != 0) until(deadline, [&] { return most.load() >= 4; });
        made[i].fetch_add(1);
        at_work.fetch_sub(1);
    }, [] { return true; });
    bool once = true;
    for (const std::atomic<int>& m : made) once = once && m.load() == 1;
    std::printf("    %zu pieces, at most %d at once, the lanes say %u\n", made.size(), most.load(), lanes.most_at_once());
    JAGE_CHECK(whole && once && most.load() == 4 && lanes.most_at_once() == 4);
    // a machine that says nothing of its cores: one after the other
    d::ReplayLanes single(4, [] { return d::ReplayLook{}; });
    JAGE_CHECK(single.run(6, [&](std::size_t) {}, [] { return true; }) && single.most_at_once() == 1);
}

// What is on screen comes first: no lane begins another pipeline while one that play asked for is open.
JAGE_TEST(replay_lanes, a_pipeline_that_play_asks_for_holds_every_lane) {
    d::ReplayLanes lanes(4, free_machine());
    d::ReplayPause pause;
    const jage::test::HangDeadline deadline;
    std::atomic<int> begun{0}, at_work{0}, most{0}, at_answer{0};
    std::atomic<bool> open{false};
    // play's own is made once all four lanes stand
    jage::test::Thread play([&] {
        until(deadline, [&] { return open.load() && pause.pauses() >= 4; });
        at_answer.store(begun.load());
        pause.play_asked(1, 0);
    });
    const bool whole = lanes.run(40, [&](std::size_t i) {
        const int now = at_work.fetch_add(1) + 1;
        for (int seen = most.load(); now > seen && !most.compare_exchange_weak(seen, now);) {}
        if (i != 0) until(deadline, [&] { return most.load() >= 4; });
        if (begun.fetch_add(1) + 1 == 20) {
            pause.play_asked(1, 1);
            open.store(true);
        }
        at_work.fetch_sub(1);
    }, [&] { return pause.pass(); });
    play.join();
    std::printf("    %d made, %d begun when play had its own, %llu lanes stood\n", begun.load(), at_answer.load(), static_cast<unsigned long long>(pause.pauses()));
    // beside the one that asked, the three others were through the pause already
    JAGE_CHECK(whole && begun.load() == 40 && pause.pauses() == 4 && at_answer.load() >= 20 && at_answer.load() <= 23);
}

JAGE_TEST(replay_lanes, a_step_that_says_no_ends_the_run_and_the_next_run_begins_anew) {
    d::ReplayLanes lanes(4, free_machine());
    std::atomic<int> made{0};
    JAGE_CHECK(!lanes.run(40, [&](std::size_t) { made.fetch_add(1); }, [&] { return made.load() < 10; }));
    JAGE_CHECK(made.load() >= 10 && made.load() <= 13);
    JAGE_CHECK(lanes.run(5, [&](std::size_t) { made.fetch_add(100); }, [] { return true; }) && made.load() >= 510 && lanes.run(0, [](std::size_t) {}, [] { return true; }));
}

namespace {
std::atomic<bool> g_list_at_work{false};
// Destroyed as the process ends, when every lane must be through.
struct UsedByLanes {
    ~UsedByLanes() {
        if (!g_list_at_work.load()) return;
        std::fputs("FAIL the lanes were at work while the process destroyed what they use\n", stderr);
        std::_Exit(3);
    }
};

// A list without an end and the stop of its lanes. Never destroyed, as a host whose process game code ends.
struct EndlessList {
    std::atomic<bool> cancel{false}, stopping{false};
    std::atomic<int> open{0}, most{0};
    std::atomic<std::uint64_t> first_lane{0};  // the list's own thread
    std::unique_ptr<d::StopAtExit> at_exit;
    std::unique_ptr<jage::test::Thread> list;

    explicit EndlessList(std::int64_t stop_ns, std::function<void(const EndlessList&)> piece = {}) {
        at_exit = std::make_unique<d::StopAtExit>([this, stop_ns] {
            stopping.store(true);
            jage::platform::sleep_ns(stop_ns);
            cancel.store(true);
            list->join();
        });
        list = std::make_unique<jage::test::Thread>([this, piece = std::move(piece)] {
            d::StopAtExit::waited_for();
            first_lane.store(jage::platform::current_thread_id());
            d::ReplayLanes lanes(4, free_machine());
            g_list_at_work.store(true);
            (void)lanes.run(std::size_t{1} << 30, [&](std::size_t) {
                const int now = open.fetch_add(1) + 1;
                for (int seen = most.load(); now > seen && !most.compare_exchange_weak(seen, now);) {}
                jage::platform::sleep_ns(1'000'000);
                if (piece) piece(*this);
                open.fetch_sub(1);
            }, [this] { return !cancel.load(); });
            g_list_at_work.store(false);
        });
    }
    [[nodiscard]] bool lanes_at_work() const {
        const jage::test::HangDeadline deadline;
        until(deadline, [this] { return most.load() >= 2; });
        return most.load() >= 2;
    }
};
}  // namespace

// Each of the three is the only case of its process: what it checks comes after it, at the process's end.
JAGE_TEST(process_end, an_exit_stops_the_lanes_before_a_static_object_goes) {
    int stops = 0;
    {
        const d::StopAtExit ended([&] { ++stops; });
        JAGE_CHECK(stops == 0);
    }
    JAGE_CHECK(stops == 1);
    static const UsedByLanes used;
    static const auto* const endless = new EndlessList(0);
    JAGE_CHECK(endless->lanes_at_work());
}

JAGE_TEST(process_end_beside, an_exit_waits_for_the_stop_of_a_host_that_ends_at_the_same_time) {
    static std::unique_ptr<jage::test::Thread> host;  // the oldest, so joined last
    static const UsedByLanes used;
    static auto* const endless = new EndlessList(300'000'000);
    JAGE_CHECK(endless->lanes_at_work());
    host = std::make_unique<jage::test::Thread>([] { endless->at_exit.reset(); });
    const jage::test::HangDeadline deadline;
    until(deadline, [] { return endless->stopping.load(); });
    JAGE_CHECK(endless->stopping.load());
}

JAGE_TEST(process_end_by_lane, an_exit_that_a_lane_calls_waits_for_no_lane) {
    static std::atomic<bool> called{false};
    static const auto* const endless = new EndlessList(0, [](const EndlessList& list) {
        // not the list's own thread: a system may refuse to let it wait for itself
        if (list.first_lane.load() != jage::platform::current_thread_id() && !called.exchange(true)) std::exit(0);
    });
    JAGE_CHECK(endless->lanes_at_work());
    const jage::test::HangDeadline deadline;
    until(deadline, [] { return false; });
    JAGE_CHECK(false);  // the lane's exit ends the process long before
}
