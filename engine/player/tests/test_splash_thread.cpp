// player.splash_thread (manual 26, "The splash's thread"): the splash's own thread with a stand-in presenter, a surface loss
// arriving through the pump of its waits as Android's TERM_WINDOW does; and the frame size rule of a window without one.
#include <atomic>
#include <cstdint>
#include <cstdio>

#include "../src/frame_size.hpp"
#include "../src/load_progress.hpp"
#include "../src/stood_frame.hpp"
#include "../src/ui_hold.hpp"
#include "../src/splash_thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace pl = jage::player;

namespace {

// Presents into a surface that only exists between its creation and the loss; a frame that runs while it is gone is counted.
struct StandIn {
    std::atomic<int> in_frame{0};
    std::atomic<std::uint64_t> frames{0};
    std::atomic<bool> surface{true};
    std::atomic<int> frames_without_surface{0}, drops_in_a_frame{0}, drops{0};
    pl::SplashThread thread;
    int losses_to_send = 0;  // the next pump sends this many surface losses
    int pumps = 0;

    static void frame(void* self) {
        StandIn& s = *static_cast<StandIn*>(self);
        s.in_frame.fetch_add(1);
        if (!s.surface.load()) s.frames_without_surface.fetch_add(1);
        jage::platform::sleep_ns(300'000);
        s.frames.fetch_add(1);
        s.in_frame.fetch_sub(1);
    }
    static void drop(void* self) {
        StandIn& s = *static_cast<StandIn*>(self);
        if (s.in_frame.load() != 0) s.drops_in_a_frame.fetch_add(1);
        s.surface.store(false);
        s.drops.fetch_add(1);
    }
    static void pump(void* self) {
        StandIn& s = *static_cast<StandIn*>(self);
        ++s.pumps;
        for (; s.losses_to_send > 0; --s.losses_to_send) s.thread.surface_lost(&StandIn::drop, &s);
    }
};

}  // namespace

// The screen locks while the splash stops (TERM_WINDOW inside stop's pump): the thread is joined once, no frame runs after the
// surface went, and nothing starts it again.
JAGE_TEST(splash_thread, a_surface_loss_while_the_thread_stops_joins_it_once) {
    StandIn s;
    JAGE_CHECK(s.thread.start(&StandIn::frame, &s, false));
    while (s.frames.load() < 3) jage::platform::sleep_ns(200'000);
    s.losses_to_send = 2;  // the second while the first's thread is ended and not joined yet
    s.thread.stop(&StandIn::pump, &s);
    JAGE_CHECK(!s.thread.running() && s.thread.idle() && s.thread.starts() == 1 && s.pumps >= 1);
    JAGE_CHECK(s.drops.load() == 2 && s.drops_in_a_frame.load() == 0 && s.frames_without_surface.load() == 0);
    const std::uint64_t after = s.frames.load();
    jage::platform::sleep_ns(5'000'000);
    JAGE_CHECK(s.frames.load() == after);
    s.thread.stop();  // a second stop has nothing left to join
    JAGE_CHECK(s.thread.starts() == 1);
}

// The screen locks during a lockstep frame of the splash (TERM_WINDOW inside tick's pump): the wait ends, its thread is joined and
// started again after it, and the next ticks present.
JAGE_TEST(splash_thread, a_surface_loss_during_a_tick_restarts_the_thread_after_the_wait) {
    StandIn s;
    JAGE_CHECK(s.thread.start(&StandIn::frame, &s, true));
    s.thread.tick(&StandIn::pump, &s);
    JAGE_CHECK(s.frames.load() == 1);
    s.losses_to_send = 1;
    s.thread.tick(&StandIn::pump, &s);
    JAGE_CHECK(s.drops.load() == 1 && s.drops_in_a_frame.load() == 0 && s.thread.running() && s.thread.starts() == 2);
    // no start from inside a wait: the new thread is the wait's, after it
    s.surface.store(true);
    const std::uint64_t before = s.frames.load();
    for (int i = 0; i < 3; ++i) s.thread.tick(&StandIn::pump, &s);
    JAGE_CHECK(s.frames.load() == before + 3 && s.frames_without_surface.load() == 0);
    s.thread.stop(&StandIn::pump, &s);
    JAGE_CHECK(!s.thread.running() && s.thread.starts() == 2);
}

// A surface loss outside any wait (the main loop's pump) ends the frame in flight before the surface goes and presents again after.
JAGE_TEST(splash_thread, a_surface_loss_outside_a_wait_drops_the_surface_between_frames) {
    StandIn s;
    JAGE_CHECK(s.thread.start(&StandIn::frame, &s, false));
    for (int i = 0; i < 20; ++i) {
        while (s.frames.load() < static_cast<std::uint64_t>(i) + 1) jage::platform::sleep_ns(100'000);
        s.thread.surface_lost(&StandIn::drop, &s);
        JAGE_CHECK(s.thread.running());
        s.surface.store(true);
    }
    JAGE_CHECK(s.drops.load() == 20 && s.drops_in_a_frame.load() == 0 && s.thread.starts() == 21);
    // a start while one runs is refused, and stop joins the last
    JAGE_CHECK(!s.thread.start(&StandIn::frame, &s, false));
    s.thread.stop();
    JAGE_CHECK(s.thread.idle());
}

// A window without a size learns it from its first swapchain image where images have the surface's size (Vulkan), never under the splash.
JAGE_TEST(splash_thread, a_window_without_a_size_takes_the_size_of_its_first_image) {
    using pl::FrameSize;
    static_assert(pl::frame_size(false, 1080, 2408, true, true) == FrameSize::Known);
    static_assert(pl::frame_size(false, 0, 0, true, true) == FrameSize::FromImage);
    static_assert(pl::frame_size(false, 1080, 0, true, true) == FrameSize::FromImage);
    static_assert(pl::frame_size(false, 0, 0, true, false) == FrameSize::Skip);   // a Metal layer of no size has no drawable
    static_assert(pl::frame_size(false, 0, 0, false, true) == FrameSize::Skip);   // under the splash, or offscreen
    static_assert(pl::frame_size(true, 1080, 2408, true, true) == FrameSize::Skip);
    JAGE_CHECK(pl::frame_size(false, 0, 0, true, true) == FrameSize::FromImage);
}

// A release waits for UI images or glyphs on their way, kUiHoldCapMs of wall time at most; then it comes with them still pending.
JAGE_TEST(splash_thread, a_release_waits_for_pending_ui_work_until_its_cap) {
    constexpr std::uint64_t ms = 1000000, cap = pl::kUiHoldCapMs;
    std::printf("    cap %llu ms (product %llu ms, scale %llu); pending at 0, cap - 1 and cap: %s, %s, %s; none pending past the cap: %s\n", static_cast<unsigned long long>(cap),
                static_cast<unsigned long long>(pl::kUiHoldProductCapMs), static_cast<unsigned long long>(pl::kUiHoldSanitizerScale), pl::ui_hold(true, 0) == pl::UiHold::Hold ? "hold" : "release",
                pl::ui_hold(true, (cap - 1) * ms) == pl::UiHold::Hold ? "hold" : "release", pl::ui_hold(true, cap * ms) == pl::UiHold::ReleasePending ? "release pending" : "hold",
                pl::ui_hold(false, 2 * cap * ms) == pl::UiHold::Release ? "release" : "hold");
    // the product's cap is 500 ms; only a sanitizer build scales it
    static_assert(pl::kUiHoldProductCapMs == 500);
#if defined(JAGE_UI_HOLD_THREAD_SANITIZER)
    static_assert(pl::kUiHoldSanitizerScale == 16 && pl::kUiHoldCapMs == 8000);
#elif defined(JAGE_SANITIZED)
    static_assert(pl::kUiHoldSanitizerScale == 8 && pl::kUiHoldCapMs == 4000);
#else
    static_assert(pl::kUiHoldSanitizerScale == 1 && pl::kUiHoldCapMs == 500);
#endif
    JAGE_CHECK(pl::ui_hold(true, 0) == pl::UiHold::Hold && pl::ui_hold(true, (cap - 1) * ms) == pl::UiHold::Hold && pl::ui_hold(true, cap * ms) == pl::UiHold::ReleasePending);
    JAGE_CHECK(pl::ui_hold(false, 0) == pl::UiHold::Release && pl::ui_hold(false, 2 * cap * ms) == pl::UiHold::Release && pl::ui_hold(true, 30 * ms, 20 * ms) == pl::UiHold::ReleasePending);
}

// Bug: the main thread slept to the display's pace after every hidden frame, also when the start waited for nothing but the next one.
JAGE_TEST(splash_thread, a_hidden_frame_that_built_something_is_followed_at_once) {
    constexpr std::int64_t from = 5'000'000'000, slow = 16'666'667;
    static_assert(pl::next_hidden_frame(true, from, 0) == 0 && pl::next_hidden_frame(true, from, slow) == 0);
    JAGE_CHECK(pl::next_hidden_frame(false, from, slow) == from + slow && pl::next_hidden_frame(false, from, 0) == from + pl::kHiddenFrameNs);
}

// Bug: light that came in time under the hidden frames and lacked something again under the cover got the whole time a second time.
JAGE_TEST(splash_thread, a_cover_gives_its_light_the_time_once) {
    constexpr std::uint64_t ms = 1000000, cap = pl::kUiHoldCapMs;
    pl::LightTime t;
    JAGE_CHECK(t.hold(true, (cap - 200) * ms) == pl::UiHold::Hold && t.hold(false, (cap - 200) * ms) == pl::UiHold::Release);
    t.hand_over();
    JAGE_CHECK(t.hold(true, 0) == pl::UiHold::Hold && t.hold(true, 199 * ms) == pl::UiHold::Hold && t.hold(true, 200 * ms) == pl::UiHold::ReleasePending);
    JAGE_CHECK(t.waited == cap * ms && t.hold(false, 0) == pl::UiHold::Release);
}

// The words of the load name the programs a start still has to make, and only while there are some; the bar moves with them.
JAGE_TEST(splash_thread, the_loading_words_name_the_programs_that_are_left) {
    static std::uint64_t made;
    made = 7;
    pl::LoadProgress p([]() noexcept { return made; });
    p.begin(pl::LoadStep::Shaders);
    const double begun = p.fraction();
    made += 40;
    JAGE_CHECK(p.status() == "Preparing shaders" && p.fraction() > begun);
    p.programs(200, 200);
    const double none_made = p.fraction();
    JAGE_CHECK(p.status() == "Preparing shaders, 200 left");
    p.programs(20, 200);
    JAGE_CHECK(p.status() == "Preparing shaders, 20 left" && p.fraction() > none_made + 0.1);
    p.programs(0, 200);
    JAGE_CHECK(p.status() == "Preparing shaders");
    p.begin(pl::LoadStep::Warm);
    p.programs(12, 12);
    JAGE_CHECK(p.status() == "Preparing the first frame, 12 shaders left");
    p.programs(0, 0);
    p.begin(pl::LoadStep::Done);
    JAGE_CHECK(p.status().empty() && p.fraction() == 1.0);
    p.programs(3, 0);
    JAGE_CHECK(p.status() == "Preparing the first frame, 3 shaders left" && p.fraction() == 1.0);
    JAGE_CHECK(p.debugger_words().empty());
    p.waits_for_debugger(4242);
    JAGE_CHECK(p.debugger_words() == "Waiting for a debugger: process 4242");
    p.waits_for_debugger(0);
    JAGE_CHECK(p.debugger_words().empty());
}

// The steps without a count move the line with the time, within their own share; a start with programs to make has room for their objects.
JAGE_TEST(splash_thread, the_loading_line_moves_through_every_step_and_never_past_it) {
    static std::uint64_t made;
    static std::int64_t now;
    made = 0;
    now = 5'000'000'000;
    pl::LoadProgress p([]() noexcept { return made; }, []() noexcept { return now; });
    p.begin(pl::LoadStep::Shaders);
    p.expect(190);
    p.programs(190, 190);
    double last = p.fraction();
    for (int i = 1; i <= 190; ++i) {
        ++made;
        p.programs(static_cast<std::uint64_t>(190 - i), 190);
        JAGE_CHECK(p.fraction() > last + 1e-4);
        last = p.fraction();
    }
    for (const pl::LoadStep s : {pl::LoadStep::Code, pl::LoadStep::Scenes}) {
        p.begin(s);
        const double begun = p.fraction();
        JAGE_CHECK(begun > last);
        last = begun;
        for (int i = 0; i < 40; ++i) {
            now += 100'000'000;
            JAGE_CHECK(p.fraction() > last + 1e-4);
            last = p.fraction();
        }
    }
    p.begin(pl::LoadStep::Warm);
    JAGE_CHECK(p.fraction() > last);
}

// A start's report that is full loses the shortest of its long frames, so the longest is always in it, and the log's line says what it built.
// Bug: the line was a warning for every such frame, so a new game's --fail-on warning went red on a slow machine.
JAGE_TEST(splash_thread, the_longest_frame_of_a_start_is_always_named) {
    constexpr std::int64_t ms = 1'000'000;
    std::vector<pl::StoodFrame> kept;
    for (std::uint64_t f = 1; f <= 6; ++f) pl::keep_longest(kept, {f, static_cast<std::int64_t>(300 + 10 * f) * ms, 0, 0, {}}, 4);
    pl::keep_longest(kept, {39, 30'741 * ms, 40 * ms, 29'000 * ms, {{"mesh upload", 1}, {"shader", 26}}}, 4);
    pl::keep_longest(kept, {40, 260 * ms, 0, 0, {}}, 4);
    JAGE_CHECK(kept.size() == 4 && kept.front().frame == 4 && kept.back().frame == 39);
    JAGE_CHECK(pl::stood_frame_line(kept.back()) == "frame 39 of the start stood 30741 ms, 40 ms of it until the frame before was recorded, 29000 ms of it for the graphics card, built in it: mesh upload=1, shader=26");
    JAGE_CHECK(pl::stood_frame_line(kept.front()) == "frame 4 of the start stood 340 ms");
    JAGE_CHECK(pl::stood_frame_severity(kept.back()) == jage::core::Severity::Info && pl::stood_frame_severity(kept.front()) == jage::core::Severity::Info);
    const pl::StoodFrame made{7, 900 * ms, 0, 0, {{"shader", 2}}, 2, 0}, waited{8, 900 * ms, 0, 0, {}, 0, 1};
    JAGE_CHECK(pl::stood_frame_severity(made) == jage::core::Severity::Warning && pl::stood_frame_line(made) == "frame 7 of the start stood 900 ms, built in it: shader=2; programs it made itself: 2");
    JAGE_CHECK(pl::stood_frame_severity(waited) == jage::core::Severity::Warning && pl::stood_frame_line(waited) == "frame 8 of the start stood 900 ms; waits for loading: 1");
}
