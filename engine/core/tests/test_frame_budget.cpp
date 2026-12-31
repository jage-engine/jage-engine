#include "jage/core/frame_budget.hpp"

#include <chrono>
#include <thread>

#include "jage/test/test.hpp"

namespace c = jage::core;

// What runs over is paid by the frames after it, and never by more than eight.
JAGE_TEST(frame_budget, a_piece_that_runs_over_is_paid_back_by_the_next_frames) {
    c::FrameBudget b(2);
    b.begin_frame();
    JAGE_CHECK(!b.spent() && b.left_ms() > 1.9);
    { const c::FrameBudget::Use use(b); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    JAGE_CHECK(b.spent() && b.left_ms() == 0);
    b.begin_frame();
    JAGE_CHECK(b.spent());
    { const c::FrameBudget::Use use(b); std::this_thread::sleep_for(std::chrono::milliseconds(60)); }
    int frames = 0;
    while (b.spent() && frames < 20) { b.begin_frame(); ++frames; }
    JAGE_CHECK(frames >= 7 && frames <= 9);
}
